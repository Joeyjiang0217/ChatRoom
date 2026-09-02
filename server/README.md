# myim — a C++17 microservice backend for an instant messenger

Written from scratch on brpc + protobuf for RPC, etcd for service registration
and discovery, spdlog for logging and gflags for configuration. Each service is
an independent process that registers itself and is reached only through
discovery — no caller anywhere contains a hardcoded address.

| Service | Port | What it does | State |
| --- | --- | --- | --- |
| [`file/`](file/) | 10002 | stores and retrieves binary blobs by server-minted id | on-disk |
| [`speech/`](speech/) | 10001 | converts an utterance to text via a third-party ASR API | **none** |
| [`message/`](message/) | 10003 | persists chat messages and answers history and search | MySQL + Elasticsearch |
| [`transmit/`](transmit/) | 10004 | authorizes a send, assembles the message, queues it | **none** |
| [`user/`](user/) | 10005 | identity, authentication, profile and user search | MySQL + Redis + Elasticsearch |
| [`friend/`](friend/) | 10006 | relationships, friend requests and the conversations they create | MySQL |
| [`gateway/`](gateway/) | 9000 / 9001 | the only process clients talk to: HTTP in, WebSocket out | in memory |

The set is an instructive one. `file` owns data and cannot be scaled by
simply adding processes; `speech` owns nothing, yet cannot be scaled by adding
processes either — because its ceiling is a quota that lives upstream; and
`message` is the first with *two* entry points, two stores that must agree, and
a dependency of its own, which is where ordering and failure classification stop
being theoretical; and `transmit` owns nothing at all, yet is the only service
whose single RPC has a side effect — which turns out to decide almost everything
about it; and `user` is the only service that holds identity, which makes it the
one dependency every other service has and the only one where a bug is a
security bug rather than a correctness bug; and `gateway` is the only one that
holds a client CONNECTION — the one kind of state that cannot be handed to
another instance, and so the only thing here that stops the set being scaled by
simply adding processes.

---

## file — blob storage

Four RPCs: single and batch variants of upload and download.

**Server-generated ids.** `file_id` is a server-minted UUID that doubles as the
on-disk filename. Callers never supply a path component, which removes the
path-traversal class of bug entirely rather than filtering for it, and makes
collisions impossible. Ids are validated against an allow-list on the download
path, because there the id is untrusted caller input.

**No database.** Blobs live on the filesystem; there is no metadata table. Since
`file_id` *is* the filename, no id-to-path mapping is needed. Original filenames
are echoed back but never persisted — retaining them is the caller's job.

**Two-level hash sharding.** Files are stored at `data/<xx>/<yy>/<file_id>` using
the first four hex characters of the id. A single flat directory degrades badly
on lookup, `readdir` and backup once it holds hundreds of thousands of entries.

**Atomic batches.** If any file in a batch fails, the files already written are
removed before returning the error. Without rollback, a failed batch would leave
orphans that no caller can ever reference or reclaim.

**Untrusted caller metadata.** The reported `file_size` is measured from the
bytes actually persisted, not from the caller's declared value.

**Container choice mirrors caller knowledge.** Batch download returns
`map<file_id, data>` because the caller already holds the ids and can look each
one up in O(1). Batch upload returns `repeated` because no id exists yet, so
results can only correspond by position.

---

## speech — recognition through a metered third party

One RPC. The business logic is three steps; everything interesting is about
living with a dependency that is **rate limited, billed per call and not always
correct**.

**The upstream quota sets the ceiling, not the hardware.** The free tier allows
5 concurrent calls. So the service guards it with two independent gates — a
semaphore for calls *in flight* and a token bucket for calls *per second*.
Pinning only one lets the other drift with upstream latency (in-flight ≈ QPS ×
latency). Rejections are immediate: queueing would only convert a rejection into
a timeout and stampede the upstream on recovery.

**Load shedding is a business error, never an RPC error.** An RPC-level failure
makes the framework retry on a different node, but every node draws on the same
upstream allowance, so that spreads load instead of shedding it — with brpc's
default of three retries and no backoff, throttling would amplify traffic. The
rule: *would this failure go away on another machine?* If not, it is an error
code.

**Failures are classified by whether the upstream may already have been
billed.** A rejected credential means the request never ran, so it is refreshed
once and retried exactly once. A timeout means the outcome is *unknown* — it may
have completed and been charged with only the reply lost — so it is never
retried automatically. Two upstream errors that both read as "over limit" get
opposite treatment: a concurrency limit is worth retrying later, an exhausted
daily quota is not.

**Audio is validated locally first.** The upstream would reject the same
payloads, but only after a public-internet round trip and one unit of a finite
quota. Duration is the actual limit (60s), and bytes only become seconds once
the sample rate is known — which is why `sample_rate` is part of the contract
rather than assumed.

**The contract carries domain concepts, never vendor codes.** `language` is an
enum of this system's own; the vendor's model ids live in one mapping function.
Swapping vendors means writing one more `IAsrClient` — the proto, the business
logic, the throttle and every test stay as they are.

**The vendor SDK is vendored verbatim and never patched.** Its known defects —
a credential cache whose expiry check is dead code, an uninitialized field read
on every call, unsynchronized token access, a user-identifier field wrongly
populated with the API key, and a missing `curl_global_init` — are all worked
around in the adapter layer. See [`third/README.md`](third/README.md).

---

## message — persistence, history and search

Four read RPCs plus a RabbitMQ consumer. The asymmetry between those two entry
points drives most of the design: **a read RPC has a caller waiting, so a
failure can be returned; the consumer has no caller at all.** Its only channel
back to the world is the acknowledgement, which is why the write path answers
with a three-state verdict instead of a bool.

**Ack, requeue and dead-letter are three different answers.** `Ok` acknowledges.
`Retry` requeues once — and the AMQP `redelivered` flag is the retry budget, so
the second attempt dead-letters instead of looping. `Reject` dead-letters
immediately, because the defect is in the message and every redelivery
reproduces it. Acknowledging unconditionally would make every storage failure a
silent data loss; requeueing unconditionally would let one malformed message
block the single-threaded consumer forever.

**Failures are classified before anyone decides what to do about them.** A
`catch (...) { return false; }` collapses "the database is busy, try in 50ms",
"this row can never be written" and "the schema is wrong" into one bit, and it
does so before the code that has to choose between retrying, dead-lettering and
stopping. So the data layer returns `Ok / Duplicate / Retry / Reject /
Systemic`. A duplicate key is not a failure at all — it is what makes
at-least-once redelivery idempotent. Five consecutive `Systemic` verdicts abort
the process, because a schema mismatch fails identically for every message:
retrying spins forever and dead-lettering quietly pours a day of production data
into the DLQ.

**Retry mechanism matched to fault duration.** Millisecond faults (a deadlock, a
connection the server reaped after `wait_timeout`) are retried in-process with a
0/50/150ms backoff; anything that outlives that is handed back to the broker.
The local budget stays far below the AMQP heartbeat interval, because it sleeps
on the event-loop thread.

**MySQL first, Elasticsearch second — ordering is the only tool available.**
There is no transaction spanning the two stores, so the rule is: write what
cannot be rebuilt, then what can. An indexing failure is therefore a repairable
degradation rather than a lost message, and it is recorded in an
`index_backlog` table — a countable work item a repair job can drain and
monitoring can alert on, instead of one log line nobody greps for.

**Keyset pagination on a composite key.** Timestamps have one-second resolution
and a busy group produces several messages per second, so ordering by time alone
is not a total order: `<` skips every message sharing the cursor's second and
`<=` returns them twice. The cursor is `(create_time, message_id)`, matching the
composite index exactly, so a reader scrolling backwards through a conversation
that is still growing at the tail sees neither gaps nor duplicates — which
`OFFSET` cannot promise.

**Responses carry ids, never attachment bytes.** A page of twenty image messages
is 4.5KB; inlining the images would make it about 40MB, held twice in memory,
once per concurrent request. Measured in the test suite.

**Authorization is here because it can only be here.** The gateway authenticates
— it knows *who* the caller is — but it does not know who belongs to which
conversation, so it cannot decide whether this user may read this session. Every
read checks membership and fails closed, and the refusal is deliberately vague
so a caller cannot enumerate which session ids exist.

**Upstream failure degrades, and stops costing.** Sender profiles come from the
user service; when it is unreachable the messages are returned anyway with
`partial = true`, because the messages are this service's own data and only the
display names are missing. Degrading is only half of it, though: each degraded
read still paid a full connect-and-timeout on an RPC worker. A circuit breaker
turns that into a nanosecond after the third consecutive **transport** failure.
Business-level errors deliberately do not count — the round trip worked, so
there is nothing piling up, and tripping on them would let one malformed request
disable a healthy dependency for everybody.

**Startup gates differ by dependency kind.** MySQL is probed and the process
refuses to start without it, because a consumer that cannot store anything just
spins the queue while looking healthy from outside. Elasticsearch is the
opposite call: it holds derived data, so an outage must not cost persistence —
the service starts, indexing is suspended (writing anyway would let ES
auto-create the index with a guessed mapping that cannot be corrected without
reindexing), text goes to the backlog, and the next message after a 30s cooldown
retries the index creation until it succeeds. The user service is no gate at
all. Registration happens last, because it announces "I can serve now".

**Shutdown is ordered, and SIGTERM had to be turned on to get it.** Withdraw
from etcd → pause so watchers stop routing here → stop consuming and *join* the
event-loop thread → then stop and drain the RPC server. The join is the part
that matters: the consumer callback points at a service object the brpc server
owns and deletes, so without it a message can be dispatched into freed memory,
and whether that happens depends on nothing more than the order two members are
declared in. And brpc's `--graceful_quit_on_sigterm` defaults to **false**, so
every one of these services would have been terminated outright by
`docker stop` — the ordered shutdown would only ever have run under a human
pressing Ctrl-C. Verified under ASan with traffic in flight.

⚠️ `message` was written before the user service existed, against nothing but
the proto contract and etcd, and its own tests still stand up a scriptable stub in
that place. `handover_check` is the proof the claim held: it drives this service
against the REAL user service with the stub unregistered, and nothing on this side
changed. `chat_session_member` is the same story a second time — the friend service
now owns and writes it, and exposes `GetSessionMembers` to replace the direct read
here, which is still marked with a `TODO` rather than done (see the friend section
for why not yet).

---

## transmit — the synchronous half of sending

One RPC. It takes "who, which session, what content" and answers "here is the
finished message, and here is who should receive it", then publishes the message
for `message` to persist. It does not deliver (the gateway holds the WebSocket
connections), does not persist, and does not touch attachments.

**It is the only service on the synchronous path with a side effect**, and
almost everything below follows from that.

**An idempotency key has to come from outside the retry boundary.** The RPC
mints an id and publishes, so a lost response is the one case that cannot be
made to disappear: the caller genuinely cannot tell "not done" from "done, but I
did not hear back". The remedy is to make a repeat harmless, which requires the
repeat to be *recognisable*. A key minted inside the handler cannot do that —
brpc's channels retry by default (`max_retry=3`, and the retry list includes
`ECONNRESET`, `EEOF` and `ELOGOFF`, precisely the "probably finished, answer
lost" cases), so a retry re-enters the handler and mints a *different* id. The
UNIQUE constraint on `message_id` that implements idempotency downstream would
then never once be consulted. So the client supplies a stable `client_msg_id`
and the id is **derived**: `sha256(session ‖ sender ‖ client_msg_id)`, truncated
to 128 bits. A resend computes the same id, the existing constraint fires, and
the storage service needed no change at all — no schema migration, no dedupe
table. The authenticated sender is in the hash for safety rather than
uniqueness: `client_msg_id` is attacker-controlled, and an id derived from it
alone would let a client squat on any message id it liked.

**One query, two answers.** A session's membership says both who may post and
who should receive. The reference implementation runs exactly that query and
uses only the delivery half, so any logged-in user who learns a
`chat_session_id` can post into a group they do not belong to — persisted, and
pushed to every real member.

**"Cannot check" is not "not a member".** The reference member lookup catches its
exception and returns an empty vector, indistinguishable from an empty session,
and nothing downstream looks: a database blip becomes `success=true` with an
empty delivery list. The sender is told the message went out, it is persisted,
and no recipient is notified — at a 100% success rate with no error logged. Here
the lookup is three-state, and the two failures reach the client with different
wording because the correct client behaviour is opposite: a denial must not be
retried, an outage must.

**No call to the user service, deliberately.** The reference implementation
fetches the sender's profile here and *fails the whole send* when that service
is unreachable — a decorative dependency given a veto. But the fix is not to
degrade it, it is to remove it: `message` persists only the `user_id` and its
read path re-resolves profiles in a batch, so a name fetched here would be used
for exactly one push and then discarded. Doing it in both places also produces
two answers — rename yourself and the live push shows the old name while a
refresh shows the new one. Enrichment belongs at one point, and the read path is
the one that cannot be skipped. The service therefore has no callee at all, and
the highest-QPS path in the system makes no cross-service call.

**The clock is read on the first line of the handler**, before any I/O. Anything
between "the request arrived" and "the clock was read" is variable delay that
can invert two messages relative to their arrival order; the reference
implementation reads it after a full round trip to the user service. Timestamps
are milliseconds — seconds are too coarse for the one case users notice, their
own consecutive messages a few hundred milliseconds apart. This does not make
ordering *correct*: whether two messages sort correctly depends on their real
interval against `max(resolution, clock skew)`, and going to milliseconds
retires the first term while leaving the second. What the system does and does
not guarantee is written down in `message.proto` rather than left to be
inferred.

**Being a producer reverses two things** relative to the consumer side. An
unreachable broker is a hard startup gate here (a consumer with no broker simply
has no work; a producer accepts messages, pushes them to whoever is online and
stores none of them). And shutdown stops the RPC server *before* the queue
client, not after, because every in-flight request still has a publish ahead of
it.

**Publishing happens on the event-loop thread, not in the handler.** AMQP-CPP is
single-threaded by design: publishing writes frames into one shared output
buffer while that same loop thread parses incoming frames on the same
connection. brpc dispatches RPCs across several workers, so calling the channel
straight from the handler produced an interleaved, malformed AMQP stream — the
broker closed the channel and *every* subsequent publish returned false. Not a
crash and not a corrupt message: a service that quietly stops producing after
the first burst of concurrency, permanently. So `publish()` only enqueues and
wakes the loop (`ev_async_send`, the one libev call that is thread-safe), and
the channel is touched from exactly one thread. The queue is bounded, because an
unbounded one turns a broker outage into an out-of-memory kill. The same header
was safe for `message` only because a consumer's callbacks already run on the
loop thread — the same wrapper, used from the other end, had a different
threading contract.

⚠️ `publish` returning true means the message was accepted for publishing and
will be marked persistent — not that the broker has it. That last gap needs
publisher confirms, which are not implemented.

---

## user — identity, authentication and profile

The only holder of identity in the system. Every other service stores a
`user_id` as a foreign key and no profile data of its own, so this is the single
row that changes when someone renames themselves — and the single service whose
availability every authenticated request depends on.

Three stores, each for a different reason. **MySQL** holds the authoritative
account. **Redis** holds sessions and the SMS rate-limit counters, because both
are short-lived and neither belongs in a durable store. **Elasticsearch** holds a
derived, searchable copy of the public fields, because a fuzzy nickname search
against a relational column is a table scan.

**Fourteen RPCs, and none of them takes a `user_id` from the caller.** Every
authenticated call carries a `session_id`, and the service resolves it to a user
itself. Accepting a caller-supplied id is not a shortcut, it is the absence of
authentication: it would let anyone able to reach the port rewrite any profile.
Authorization — *may this user do X* — is deliberately elsewhere, in the gateway
and each business service, because permission rules are a property of the
business and not of identity.

`AuthenticateSession` exists so the gateway never reads this service's Redis
directly. Session storage is an implementation detail; the moment a second
service reads those keys it stops being one.

**Passwords** are stored as PBKDF2-HMAC-SHA256 over a random salt, in a
self-describing form (`pbkdf2-sha256$iterations$salt$digest`) so the cost can be
raised later without a schema change or a flag day. Verification is constant
time, and a row with no stored hash — every phone-registered account — has no
password that can match, rather than one that matches the empty string.

**Session ids** come from `RAND_bytes`, not from the project's `uuid()`. That
function is right for naming a message or a file, where the only requirement is
that two ids differ; it is built from `mt19937` plus a process counter, and both
halves are disqualifying for something a client presents as proof.

**Phone verification is delegated to the provider.** The Alibaba Cloud
number-verification API generates the code, binds it to the number, expires it
and checks it; this service never sees or stores one. That removes a class of
bug rather than avoiding it — with no local `code_id` there is nothing to
mismatch against a phone number. A Redis counter caps requests per number before
the provider is called, because the provider's own throttle only engages after
the message has been sent and paid for.

⚠️ **The vendor C++ SDK is not used, and cannot be.**
`libalibabacloud-sdk-core.so` declares `DT_NEEDED libjsoncpp.so.19` (1.8.4) yet
references `Json::Value::operator=(Json::Value&&)`, a symbol only
`libjsoncpp.so.25` (1.9.5) exports — it was built against one jsoncpp and linked
against another. `libelasticlient.so` needs 1.8.4, so linking both into this
service fails outright, and forcing 1.9.5 loads two ABI-incompatible definitions
of the same type into one process. The SDK contributed request signing and an
HTTP call; libcurl and OpenSSL, both already linked, do the same in about sixty
lines and one fewer dependency.

**MySQL is the truth and Elasticsearch is derived**, so their failures are not
handled alike. A MySQL failure fails the RPC — the change did not happen. An
Elasticsearch failure does not — the change *did* happen, so the row is
committed, the caller is told so, and the user id goes into
`user_index_backlog` for a repair loop to drain. Failing the call instead leaves
an account that exists, is loginable, is unsearchable forever, and answers
"username already taken" to every retry.

**Startup gates are graded by what the dependency costs.** MySQL unreachable →
refuse to start; it holds the only copy of every account. Redis unreachable →
refuse to start; twelve of fourteen RPCs need a session and sessions fail
closed, so the instance would register itself as healthy and reject everything.
Elasticsearch unreachable → start anyway with indexing paused and a repair loop
retrying, because search degrading is not the same as the service being wrong —
and writing regardless would be worse than not writing, since the first document
auto-creates the index with a guessed mapping that cannot be altered afterwards.

**A new login evicts the previous session** rather than refusing, which is both
what users of single-session chat apps expect and the only version of the rule
that cannot wedge. The eviction is a Lua script, so two simultaneous logins
cannot both observe "nobody is logged in" and both mint a session.

⚠️ `username` is a credential and is deliberately absent from the search index.
Phone numbers are indexed — so that someone who knows a number can find its
owner — but never returned in search results, because a phone number is itself a
login credential here.

---

## friend — relationships and the conversations they create

Owns four tables — `relation`, `friend_apply`, `chat_session`,
`chat_session_member` — and no profile data at all. Every response it produces is
its own rows plus one batch call to the user service and, for conversation
previews, one to the message service. It is the first service here with **two**
upstreams, and the first whose own answer is worthless without someone else's.

**Ten RPCs, none of which takes a `user_id` from the caller.** It keeps no
session state: every request resolves its `session_id` through the user service.
That costs one extra round trip per request and means this service can serve
nothing while the user service is unreachable — a deliberate trade, because the
alternative (trusting a caller-supplied id, as the reference does) lets anyone
who can reach the port enumerate any group's members, delete anyone's friends and
read any user's conversation list.

★ **Accepting a friend request is one transaction over four tables.** It settles
the application, writes both directions of the relationship, ensures the pair's
session exists and adds both memberships — or does none of it. The reference does
this in four separate transactions and *deletes* the application first, so a
failure part way leaves two people who are friends with no conversation to talk
in, and a retry answers "no such friend request" although the first attempt
succeeded.

★ **`chat_session.pair_key` makes "one conversation per pair" a database
invariant.** For a single chat it holds the two member ids sorted and joined, and
it is UNIQUE, so two people accepting each other's simultaneous requests derive
the same key and exactly one session can exist. Three things follow: the race
cannot produce a duplicate; finding a pair's session is one point lookup instead
of a three-table join; and the peer of a conversation is derivable from the
session row itself, so rendering a conversation list needs no second query
against the member table. NULL for groups — never `""`, because a unique index
permits many NULLs and only one empty string.

**Applications are settled, not deleted.** The row carries a status, so the
transition is observable and the RPC is idempotent through the `event_id` the
client already holds — a key from outside the retry boundary, the same property
the transmit service's derived message id provides. Retrying an accept after a
reject reports that it is rejected, rather than silently believing the retry won.

**Removing a friend keeps the conversation.** The message service authorizes
history reads by membership, so deleting the membership rows — what the reference
does — makes the whole conversation unreadable rather than merely closed. The
relationship ends; the record of it stays.

**Lists degrade rather than fail.** Friends and conversations come from this
service's own tables and are always returned; a profile or preview that could not
be fetched leaves the id in place and sets `partial=true`. The reference fails the
entire call, so one slow profile lookup blanks the user's conversation list. Each
page costs exactly one profile call and one preview call — `GetSessionsLastMsg`,
the batch RPC added while building the message service, has its first caller
here; the reference asks for the last message of each session one at a time.

⚠️ `GetSessionMembers` is the migration target for
`common/session_member_table.hpp`. The message and transmit services still read
`chat_session_member` directly, deliberately: switching them is a behavioural
change to two services that are already tested and green, and it buys nothing
until service-to-service authentication exists. What *is* proven today is that the
hand-over holds in the direction that matters — `friend_client` creates a session
here, sends a message into it through the transmit service, and reads it back as
a preview, which only works if the rows this service writes are the rows that
service reads.

---

## gateway — the edge

The only process a client connects to, and the only one that does not expose a
brpc service: clients speak HTTP and WebSocket, everything behind it speaks brpc.
Thirty HTTP routes forwarded to six services, and five kinds of event pushed back
down a socket. It owns no data at all — and yet it is the only stateful process
here, because it holds the connections.

**Thirty routes, one implementation.** Parse the body, resolve the credential,
overwrite the identity, forward, answer, push. Every route is those six steps, so
they are written once and parameterised on the stub, the request and the
response. The reference writes them out thirty times, and the copies differ:
some check the session, some do not; most set no timeout. Repetition there is not
a style problem, it is thirty independent chances to forget something that review
cannot see.

★ **Identity injection is decided at compile time.** Two conventions exist in
these contracts — `user` and `friend` resolve a `session_id` themselves, while
`message`, `transmit`, `file` and `speech` take a `user_id` the gateway has
already resolved. Rather than a per-route table that can disagree with the
`.proto`, the gateway sets whichever of the two fields the request type *has*,
using `if constexpr`. A client-supplied value in either is overwritten on every
authenticated route, and a route that forgets to do it cannot be written.

★ **The credential is an HTTP header, not a body field.** `Authorization: Bearer
<session_id>`. The reference puts it in the request message, which does not work
uniformly — `GetRecentMsgReq` and `NewMessageReq` have no session field, because
they were designed to be called by a gateway that had already resolved one — and
which means a body cannot be logged or replayed without carrying a live
credential with it.

**HTTP status codes carry the class of failure; the body carries the business
outcome.** 400 for a body that is not this route's message, 401 for a session
problem, 413 over the limit, 503 for a service that could not be reached, and 200
for everything the route actually ran — including "already friends". The
reference answers 200 to all of them, so a client cannot implement "log in again"
or "retry later" without matching error strings, and an operator cannot tell a
broken deploy from a busy day without decoding bodies.

★ **One connection per user, and the eviction ordering that follows.** A second
socket authenticating as the same user closes the first, mirroring the user
service, where a new login invalidates the previous session. The subtle part is
the ordering: the evicted socket's close handler runs *after* the new binding
exists, so unbinding by user id would unregister the live connection and the user
would stop receiving anything while apparently connected. `unbind` removes a
handle only if the user still points at it.

★ **A socket does not refresh the session that authorised it.** A login session
slides its expiry when it is *used*, and a WebSocket sitting there uses nothing.
Every live connection's session is therefore re-resolved on a timer, which does
two jobs with one call: it drops sockets whose session was revoked or expired,
and it keeps an idle-but-connected user's session alive. Sockets that never
authenticate at all are reaped on a shorter deadline — otherwise an
unauthenticated connection costs nothing to open and is never reclaimed.

**No startup gate, and this is the strongest case in the set for having none.**
Six dependencies; refusing to start until all six are visible would make the
gateway the last thing that can come up and the first thing one missing service
takes down. A service that is not there yields 503 on the routes that need it
while the rest keep working — which an end-to-end test asserts by simply not
starting the speech service.

**Notifications are best effort, by contract.** A recipient with no live socket
is skipped: no queue, no retry, no acknowledgement. Every event has an
authoritative pull counterpart, so a reconnecting client resyncs rather than
assuming it missed nothing — except for two of the five, which is a real gap and
is written down rather than papered over.

⚠️ **The connection registry is why this process cannot be scaled by adding
instances.** A notification can only be delivered by the instance holding the
recipient's socket. Everything else here is stateless forwarding.

---

## Layout

```
proto/                    service contracts
odb/                      ODB-mapped persistent objects (message, membership, backlog,
                          user, relation, friend_apply, chat_session)
common/utils.hpp          id generation and validation, binary-safe file I/O
common/logger.hpp         spdlog wrapper with file:line macros
common/etcd.hpp           Registry (provider side) and Discovery (caller side)
common/channel.hpp        channel pool with round-robin client-side balancing
common/mysql.hpp          connection factory, error classification, retry policy
common/es.hpp             index creation, idempotent upsert, bounded search
common/mq.hpp             AMQP client: durable topology, persistent publishes,
                          consumer with ack / requeue / dead-letter
common/text_policy.hpp    UTF-8 validation, code-point length, session-id shape --
                          the primitives user and friend both build rules on
common/session_member_table.hpp  chat_session_member, read by two services
                          (the friend service writes it; GetSessionMembers replaces this)
common/message_limits.hpp        size limits the producer and consumer must share
common/consume_result.hpp the three-state verdict, split out so policy code
                          needs no AMQP linkage
common/breaker.hpp        circuit breaker with an injectable clock
third/aip-cpp-sdk/        vendored third-party SDK (not my code)

gateway/source/gateway_policy.hpp   pure rules: routes, status mapping, and WHO gets
                                    told what when an event happens
gateway/source/connection_registry.hpp  uid <-> socket, one connection per user
gateway/source/gateway_upstream.hpp  ONE generic RPC call for all thirty routes,
                                    plus compile-time identity injection
gateway/source/notifier.hpp         the seam between "who to tell" and "write bytes"
gateway/source/http_gateway.hpp     the thirty routes
gateway/source/ws_gateway.hpp       handshake, eviction, session sweep, push
gateway/source/gateway_server.{hpp,cc}  assembly and lifecycle (no etcd registration)
gateway/test/                       unit / stubbed-services / real-client tiers
third/include/httplib.h             vendored, header-only (not my code)

friend/source/friend_policy.hpp     pure rules: pair key, member-list normalisation
friend/source/friend_store.hpp      one class of OPERATIONS over four tables, one
                                    transaction each
friend/source/friend_upstream.hpp   the two upstream clients, each behind a breaker
friend/source/friend_service.hpp    10 RPC handlers
friend/source/friend_server.{hpp,cc} server, builder, startup gate, shutdown order
friend/test/                        unit / direct (stubbed upstreams) / discovery tiers

file/source/file_service.hpp        the four RPC handlers
file/source/file_server.{hpp,cc}    server, builder, entry point
file/test/                          unit / direct / discovery test tiers

speech/source/asr_client.hpp            the vendor seam (IAsrClient)
speech/source/audio.hpp                 format, rate and duration validation
speech/source/upstream_error.hpp        vendor codes -> this system's taxonomy
speech/source/token_cache.hpp           credential cache, single-flight refresh
speech/source/throttled_asr_client.hpp  quota guard (decorator)
speech/source/baidu_asr_client.{hpp,cc} the one place the vendor SDK exists
speech/source/fake_asr_client.hpp       scriptable stand-in used by tests
speech/source/speech_service.hpp        the RPC handler
speech/source/speech_server.{hpp,cc}    server, builder, entry point
speech/test/                            unit / direct / discovery / smoke tiers

message/source/message_policy.hpp       pure decisions: validation, paging, cursors
message/source/message_index.hpp        the Elasticsearch mapping, in one place
message/source/message_table.hpp        DAO for the three tables (parameterised only)
message/source/message_service.hpp      4 RPCs + the queue consumer
message/source/message_server.{hpp,cc}  server, builder, startup gate, shutdown order
message/test/fake_user_service.hpp      scriptable stand-in for the absent user service
message/test/                           unit / direct / discovery tiers
```

Every service keeps its handler layer free of etcd, so the request path can be
exercised without service discovery involved. When something breaks, that
separation immediately narrows down where. `message` goes one step further and
factors its *decisions* — is this message poison, how many rows may this request
ask for, which side of the cursor is this row on — into pure functions with no
database, no clock and no network, so the questions most worth testing
exhaustively can be tested without standing up three servers.

## Build

Requires cmake ≥ 3.16, protoc, brpc, etcd-cpp-apiv3, cpprest, spdlog, gflags,
gtest, leveldb, libcurl and jsoncpp; `message` additionally needs ODB (compiler
+ runtime + MySQL backend), libmysqlclient, elasticlient/cpr and AMQP-CPP with
libev.

```bash
cmake -S . -B build && cmake --build build -j$(nproc)
```

Notes: the Ubuntu spdlog package defines `SPDLOG_FMT_EXTERNAL`, so builds must
link `libfmt`; curl is resolved through its CMake package config rather than a
hardcoded library path. Two more, both explained where they are worked around in
`CMakeLists.txt`: Ubuntu 22.04's libmysqlclient-dev 8.0.46 ships a `mysql.h`
that uses `enum net_async_status` without including the header defining it, so
every ODB-generated translation unit needs it force-included; and this machine
has two jsoncpp installations, of which only the older one is ABI-compatible
with the locally built `libelasticlient.so`, so that target links plain
`jsoncpp` rather than the `JsonCpp::JsonCpp` import used by `speech`.

## Run

Requires a reachable etcd (default `http://127.0.0.1:2379`).

```bash
./build/file_server    --listen_port=10002 --storage_path=./data/
./build/speech_server  --listen_port=10001 --secret_file=./secret.txt
./build/message_server  --flagfile=../message/message.conf
./build/transmit_server --flagfile=../transmit/transmit.conf
./build/user_server     --flagfile=../user/user.conf
./build/friend_server   --flagfile=../friend/friend.conf
```

Start order does not matter. Nothing here gates its own startup on another
service being present: discovery is eventually consistent, so requiring a
neighbour at boot would turn a few seconds of ordering into a crash loop and make
deployment order a hard constraint between services. A service that cannot yet
reach a dependency answers "temporarily unavailable" for as long as that is true.

`secret.txt` holds three lines — app id, api key, secret key — and is
git-ignored. Credentials never appear in source or in a committed config, and
the server verifies them at startup: wrong keys abort the process instead of
surfacing on someone's first request.

`message`, `transmit`, `user` and `friend` each take their configuration from a
git-ignored flagfile (copy the matching `*.conf.example`). `message` needs MySQL,
Elasticsearch and RabbitMQ as well as etcd; `user` needs MySQL, Redis and
Elasticsearch; `friend` needs MySQL only, and reaches the user and message
services through discovery. A flagfile
rather than flags, because argv is world-readable through `ps`; and a flagfile
rather than defaults in the source, because a password committed once is
committed forever.

Multiple instances register independently and callers balance across them:

```bash
./build/file_server --listen_port=10003 --storage_path=./data/ \
                    --instance_name=/file_service/instance-2 \
                    --access_host=127.0.0.1:10003
```

⚠️ For `file`, instances must share storage — see Limitations. For `speech`, the
throttle is **per process**, so N instances multiply the effective upstream
concurrency by N; divide `--max_inflight` and `--max_qps` accordingly.

## Schema

ODB generates the DDL next to the code it generates, one file per persistent
object. It is applied by hand rather than by the service at startup: a process
that creates its own tables is a process that can create the *wrong* tables on a
version mismatch, silently, on whichever instance restarts first.

```
mysql -u chat_im -p chat_im < build/generated/message.sql
mysql -u chat_im -p chat_im < build/generated/chat_session_member.sql
mysql -u chat_im -p chat_im < build/generated/index_backlog.sql
mysql -u chat_im -p chat_im < build/generated/user.sql
mysql -u chat_im -p chat_im < build/generated/user_index_backlog.sql
mysql -u chat_im -p chat_im < build/generated/relation.sql
mysql -u chat_im -p chat_im < build/generated/friend_apply.sql
mysql -u chat_im -p chat_im < build/generated/chat_session.sql
```

⚠️ Each file begins with `DROP TABLE IF EXISTS`, so this creates a schema, it
does not migrate one. Every service probes its tables at startup and refuses to
run if they are missing, which turns "the schema was never applied" into a
failure at boot rather than an error on the first request that needed it.

---

## Test

Three tiers per service, plus one manual smoke test.

```bash
# tier 1 — local, no network at all
./build/file_unit_test
./build/speech_unit_test
./build/message_unit_test
./build/transmit_unit_test

./build/friend_unit_test

# tier 2 — real RPC, no service discovery (speech uses a fake upstream)
./build/file_direct_server &  ./build/file_direct_client
./build/speech_direct_server --max_inflight=2 --fake_latency_ms=200 &
./build/speech_direct_client
# message tier 2 is one binary: it drives the service in-process against real
# MySQL / Elasticsearch / RabbitMQ, so a failure here is unambiguously this
# service and not how it found its upstream.
cd build && ./message_direct_test --flagfile=../message/test.conf
# transmit tier 2 stands up its own CONSUMER on a private queue per case. The
# service is a producer, so its entire output is a message handed to a broker --
# asserting only "the RPC returned success" would leave the actual product
# untested, and that is exactly the claim the reference implementation got wrong.
cd build && ./transmit_direct_test --flagfile=../message/test.conf

# user tier 2 drives the service in-process against real MySQL, Redis and
# Elasticsearch, and re-reads its own log file afterwards to assert no
# clear-text password was ever written to it.
cd build && ./user_direct_test --flagfile=../message/test.conf

# friend tier 2 drives the service in-process against real MySQL, with BOTH of
# its upstreams stubbed as real brpc servers reached through the real client code
# -- the discovery callbacks are driven by hand instead of by etcd. Faking the
# clients instead would leave its two hardest properties untested: one batched
# call per page, and degradation rather than failure when a decoration is
# unavailable.
cd build && ./friend_direct_test --flagfile=../friend/friend.conf

# tier 3 — service discovery + full matrix
./build/file_client --storage_path=./data/
./build/speech_direct_server --with_etcd --listen_port=10001 \
      --access_host=127.0.0.1:10001 --instance_name=/speech_service/instance-1 \
      --max_inflight=2 --fake_latency_ms=150 &
./build/speech_client
# message tier 3 needs the server running; the client is given no address for
# it, starts and kills the user-service stub itself, and publishes through the
# real broker.
cd build && ./message_server --flagfile=../message/message.conf &
cd build && ./message_client --flagfile=../message/test.conf
# transmit tier 3 needs BOTH servers, because it tests the seam between them:
# transmit RPC -> RabbitMQ -> storage service -> readable via GetRecentMsg.
# Neither service's own suite can cover that -- they have to agree on the
# exchange, the routing key, the durability flags, the dead-letter arguments and
# the envelope schema, most of which are fixed at declaration time.
cd build && ./transmit_server --flagfile=../transmit/transmit.conf &
cd build && ./transmit_client --flagfile=../message/test.conf

# user tier 3 needs the server running. The client contains no address at all
# and forks second, disposable instances of its own -- one to assert that
# requests are actually spread over the registered instances, one to measure how
# fast a stopping instance is withdrawn from the registry.
cd build && ./user_server --flagfile=../user/user.conf &
cd build && ./user_client

# friend tier 3 needs FOUR servers, because the case worth having crosses all of
# them: the friend service creates a session, the transmit service authorizes a
# send into it by reading the membership rows the friend service wrote, the
# message service stores the message, and the friend service reads it back as the
# conversation preview. That is the borrowed-table hand-over, tested in the
# direction that matters, and no single service's own suite can cover it.
cd build && ./user_server     --flagfile=../user/user.conf     &
cd build && ./message_server  --flagfile=../message/message.conf &
cd build && ./transmit_server --flagfile=../transmit/transmit.conf &
cd build && ./friend_server   --flagfile=../friend/friend.conf  &
cd build && ./friend_client   --flagfile=../friend/friend.conf

# Contract handover. The message service was built and tested against a STUB of
# GetMultiUserInfo long before the user service existed; this is the check that
# the real one satisfies the same contract, with no change on the message side.
# Needs both servers running and the message suite's stub absent -- it asserts
# the sender profile carries the real account's nickname, which a stub cannot
# produce.
cd build && ./user_server --flagfile=../user/user.conf &
cd build && ./message_server --flagfile=../message/message.conf &
cd build && ./handover_check --flagfile=../message/test.conf

# The real SMS provider is never touched by any automated test. This one sends a
# real message and needs a person holding the phone:
cd build && ./sms_manual_check --flagfile=../user/user.conf
cd build && ./sms_manual_check --flagfile=../user/user.conf --code=<received>
```

**No automated test ever calls the paid upstream.** The speech suite runs
against a fake, which also makes failure modes that are nearly impossible to
provoke for real — expired credentials, rate limiting, silence, timeouts — one
line of setup each. Even the throttle is tested this way: it is a decorator, so
it can be wrapped around the fake instead of around a live API.

The single binary that does make a real call is manual and deliberate:

```bash
./build/speech_smoke --secret_file=./secret.txt --audio_file=./16k.pcm
```

Test audio is synthesized in code (silence, tones, WAV containers) rather than
committed, so boundary durations are expressible and no sample file is needed.

No test shares state with another, so any case can run alone or in any order
under `--gtest_filter`. For `message` that means every case mints its own
session id and cleans up after itself, since the three backing stores are shared
and persistent.

The shutdown ordering is checked under AddressSanitizer, with RPCs and queue
deliveries in flight at the moment the signal arrives:

```bash
cmake -S . -B build-asan -DCMAKE_CXX_FLAGS="-fsanitize=address -g" \
                         -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address"
cmake --build build-asan -j$(nproc) --target message_server
ASAN_OPTIONS=detect_leaks=0 ./build-asan/message_server --flagfile=../message/message.conf
# then, under load: kill -TERM <pid>
```

## Limitations

**file**

- **Storage is node-local.** Two instances with separate storage directories will
  fail to serve each other's files. Horizontal scaling requires shared storage
  or an object store behind the service.
- **Writes are not idempotent.** A client retry after a timeout stores a second
  copy. Deduplicating would mean treating `request_id` as an idempotency key.
- **No content deduplication, no resumable uploads**, and a fixed 10MB cap.

**speech**

- **The throttle is per process.** Correct multi-instance behaviour needs a
  shared limiter (a Redis token bucket), which would give an otherwise
  dependency-free service a new dependency — a trade-off deliberately not taken
  here.
- **Recognition results are not persisted.** Transcribing the same utterance
  twice costs twice; caching them against the message record would reduce it to
  once, at the price of a schema change.
- **The upstream call is synchronous**, so it occupies an RPC worker for its full
  duration. Issuing it asynchronously and completing the RPC later would remove
  that, at the cost of a more intricate control flow.
- **Timeouts are never retried**, by design: the upstream may already have been
  billed. Callers decide.

**message**

- **The user service does not exist here.** Sender enrichment is exercised
  against a stub; the contract and the discovery path are real, the
  implementation behind them is not.
- **`chat_session_member` is read directly**, though it belongs to the friend
  service. Two services sharing a table is precisely the coupling microservices
  are meant to avoid — it is a deliberate loan until that service exists, marked
  with a `TODO` at the one place it is used.
- **The index backlog is recorded but not drained.** The repair job that would
  consume it, and the reindex-from-MySQL path behind it, are not written.
- **One retry, not a counted budget.** AMQP's `redelivered` says only "this may
  have been delivered before", so the queue-level retry is effectively one
  attempt. An exact count needs an application-maintained header or a quorum
  queue's `x-delivery-count`.
- **`GetSessionsLastMsg` still issues one small indexed query per session**
  inside a single transaction. That is a very different cost from one RPC per
  session, which is what it replaced, but collapsing it fully needs a window
  function and therefore a native query or an ODB view.
- **Publishing is not confirmed.** The MQ client returns true once the frames
  are handed to the local AMQP library, which is not the same as the broker
  having accepted them; that needs publisher confirms.
- **The breaker is per process**, like the speech throttle: N instances mean N
  independent opinions about whether the upstream is healthy.
