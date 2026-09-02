# ChatRoom

An instant messenger built as a C++17 microservice backend with a Qt 6 desktop client.

Seven independent server processes register themselves in etcd and talk to each
other over brpc; a gateway is the only one clients reach, exposing thirty HTTP
routes and pushing five kinds of event down a WebSocket. The whole stack runs
from one `docker compose up`.

```
  Qt 6 desktop client
        |  HTTP  :9000   (protobuf bodies, Bearer session)
        |  WS    :9001   (server push)
        v
  +-----------+
  |  gateway  |  30 routes - 5 event types - holds the connections
  +-----+-----+
        | brpc, addresses resolved through etcd
        v
  user - friend - message - transmit - file - speech
        |
  MySQL - Redis - RabbitMQ - Elasticsearch - disk
```

- **Backend** — [`server/`](server/) · per-service design notes in [`server/README.md`](server/README.md)
- **Client** — [`client/`](client/) · see [`client/README.md`](client/README.md)
- **Client-facing API contract** — [`server/docs/frontend-api.md`](server/docs/frontend-api.md)

---

## 1. Components

Nothing here is a framework the project was built *inside*. Each entry was added
because a specific problem needed it, and the notes below say which problem.

### Communication and service topology

| Component | Why it is here |
| --- | --- |
| **protobuf** | The wire format everywhere — between services *and* in the HTTP body the client sends. One schema, one code generator, no hand-written parsing on either side. Field numbers make the contract additive: a server can add a field without breaking an older client. |
| **brpc** | The RPC framework between services. Chosen over raw sockets for connection pooling, timeouts, retry policy and a built-in status page. Its defaults matter and are set deliberately — `max_retry=3` is why message ids must be idempotent, and `--graceful_quit_on_sigterm` defaults to *false*, so it is turned on explicitly or `docker stop` would kill every service outright. |
| **etcd** (etcd-cpp-apiv3) | Service registration and discovery. Providers write `service/instance -> host:port` under a lease; consumers watch the prefix and keep a live channel set. **No caller anywhere contains a hardcoded service address.** Wrapped in [`common/etcd.hpp`](server/common/etcd.hpp) and [`common/channel.hpp`](server/common/channel.hpp), which also round-robins across instances. |
| **cpp-httplib** (vendored, header-only) | The gateway's HTTP server. Only the gateway needs it, because it is the only process a client talks to. |
| **websocketpp** (on Boost.Asio) | The gateway's WebSocket server. HTTP cannot push, and five of the system's events are pushes. |

### Storage

| Component | Why it is here |
| --- | --- |
| **MySQL** | The authoritative record: accounts, relationships, friend applications, conversations, memberships, messages. Anything that must survive a restart and cannot be rebuilt. |
| **ODB** | The ORM over MySQL. The schema is generated from annotated C++ headers ([`server/odb/`](server/odb/)), so the table definition and the type the code uses cannot drift apart. |
| **Redis** (redis-plus-plus) | Login sessions and SMS rate-limit counters. Both are short-lived and both want a TTL, which is exactly what a durable store is bad at. Only the user service touches it — every other service asks over RPC. |
| **Elasticsearch** (elasticlient + cpr) | Full-text search, in two places: message history search, and fuzzy user search for "add a friend". A `LIKE` scan on a relational column is the reason to accept a second store. It holds **derived** data only, so losing it degrades search but loses nothing. |
| **RabbitMQ** (AMQP-CPP over libev) | Decouples sending a message from persisting it. The sender gets an answer as soon as the message is assembled and queued; storage happens on the consumer side, so a slow database backs up in the queue instead of in the user's chat window. |
| **Filesystem** | Avatars and message attachments, stored by the file service under a two-level hash shard. No metadata table — the server-minted id *is* the filename. |

### Cross-cutting

| Component | Why it is here |
| --- | --- |
| **spdlog** | Logging, wrapped in [`common/logger.hpp`](server/common/logger.hpp) so every line carries `file:line`. |
| **gflags** | Configuration. Every service starts from a `--flagfile=`, so deployment changes a conf file rather than a rebuild. |
| **gtest** | Tests, organised in three tiers (see below). |
| **OpenSSL** | Four distinct jobs: PBKDF2-HMAC-SHA256 for password hashing, `RAND_bytes` for session ids, SHA-256 for the derived message id, and HMAC for signing SMS requests. |
| **CMake** | Build. One tree; every target is prefixed with its service name so they coexist. |
| **Docker Compose** | One-command deployment: twelve long-running containers (five infrastructure + seven services) plus a one-shot schema job. |

### Third-party cloud

| Component | Why it is here |
| --- | --- |
| **Baidu speech recognition** | Voice-message transcription. The vendor SDK is [vendored verbatim and never patched](server/third/) — its defects are worked around in an adapter layer, so the SDK can be replaced wholesale. |
| **Alibaba Cloud SMS** (dypnsapi) | Phone verification codes. ⚠️ Deliberately **without the vendor SDK**: `libalibabacloud-sdk-core.so` is built against one jsoncpp and linked against another, and Elasticsearch's client needs the other one — loading two ABI-incompatible copies of `Json::Value` into one process is not survivable. [`common/sms.hpp`](server/common/sms.hpp) therefore speaks plain HTTPS over libcurl and signs with OpenSSL HMAC. One fewer dependency, and it links. |

---

## 2. The services and what each one does

Seven processes. Six expose a brpc service; the gateway exposes none, because it
is the translation layer between the client's protocols and everyone else's.

| Service | Port | Responsible for | Interfaces |
| --- | --- | --- | --- |
| [`gateway`](server/gateway/) | 9000 / 9001 | The only entry point clients see: authentication, routing, and server push | 30 HTTP routes, 5 event types |
| [`user`](server/user/) | 10005 | Accounts, login, sessions and profiles | 14 RPCs |
| [`friend`](server/friend/) | 10006 | Relationships, friend requests, and the conversations they create | 10 RPCs |
| [`message`](server/message/) | 10003 | Storing chat messages, and history and search over them | 4 RPCs + a queue consumer |
| [`transmit`](server/transmit/) | 10004 | Deciding who a message goes to, and handing it off to be stored | 1 RPC |
| [`file`](server/file/) | 10002 | Storing and serving avatars and message attachments | 5 RPCs |
| [`speech`](server/speech/) | 10001 | Turning a voice clip into text | 1 RPC |

---

### `gateway` — the only door in

Clients speak HTTP and WebSocket; every service behind it speaks brpc. The
gateway is the translator, and the only process that knows a client exists.

**What it does**

1. **Terminates the client protocols** — an HTTP server for request/response
   business, and a WebSocket server for anything the server needs to say first.
2. **Authenticates every request.** Login returns a session id; every later
   request carries it as `Authorization: Bearer <session_id>`. The gateway
   resolves it with the user service, and rejects anything unauthenticated
   except register, login and verification-code requests.
3. **Injects the caller's identity.** Whatever user id a client puts in the body
   is overwritten with the one the session resolved to, on every authenticated
   route.
4. **Routes 30 endpoints to six services** and translates the answer back into an
   HTTP status plus a protobuf body.
5. **Pushes five kinds of event** to whoever is online:

   | Event | Fires when |
   | --- | --- |
   | `FRIEND_ADD_APPLY` | somebody applies to add you |
   | `FRIEND_ADD_PROCESS` | your friend request was accepted or refused |
   | `FRIEND_REMOVE` | somebody removed you |
   | `CHAT_SESSION_CREATE` | you were put into a new conversation |
   | `CHAT_MESSAGE` | a new message arrived in a conversation you are in |

6. **Manages the connections** — one live socket per user, re-validating each
   one's session on a timer so a revoked login stops receiving pushes.

> Design notes — one shared implementation for all 30 routes, compile-time
> identity injection, HTTP status codes that carry the failure class:
> [`server/README.md`](server/README.md).

---

### `user` — who everybody is

The only service that holds identity. Every other service stores a `user_id` as a
foreign key and no profile data of its own, so this is the single row that
changes when someone renames themselves.

**What it does**

1. **Registration** — by username and password, or by phone number and SMS code.
2. **Login** — by username and password, or by phone number and SMS code.
3. **SMS verification codes** — issue a code to a phone number, rate-limited.
4. **Logout.**
5. **Session authentication** — resolve a session id to a user. This is what the
   gateway calls on every authenticated request, and the reason no other service
   ever reads the session store directly.
6. **Profile read** — one user, or a batch of users in one call (which is how
   friend lists and message lists get their names and avatars).
7. **Profile write** — nickname, signature, avatar, bound phone number.
8. **User search** — fuzzy search by nickname or phone, for "add a friend".

> Design notes — no RPC accepts a caller-supplied `user_id`, PBKDF2 password
> storage, `RAND_bytes` session ids: [`server/README.md`](server/README.md).

---

### `friend` — who knows whom, and where they talk

Owns the social graph and the conversations that come out of it: `relation`,
`friend_apply`, `chat_session` and `chat_session_member`. Holds no profile data —
it fills names and avatars in by asking the user service.

**What it does**

1. **Friend list** — everyone you are friends with, decorated with their profiles.
2. **User search** — find someone to add.
3. **Send a friend request.**
4. **Pending request list** — what arrived while you were offline.
5. **Handle a friend request** — accept or refuse. Accepting also creates the
   one-to-one conversation and puts both people in it.
6. **Remove a friend.**
7. **Conversation list** — every conversation you belong to, one-to-one and
   group, each with its last message as a preview.
8. **Create a group conversation.**
9. **Conversation member list** — who is in a group.
10. **Membership lookup for other services** — the authoritative answer to "who
    is in this conversation", used by `transmit` and `message` to decide whether
    a caller may post or read.

> Design notes — accepting a request is one transaction over four tables, and
> decoration is batched one call per page: [`server/README.md`](server/README.md).

---

### `message` — what was said, and finding it again

Stores every chat message and answers every question about the past.

**What it does**

1. **Store messages** — text, image, file and voice. Fed by a RabbitMQ queue
   rather than by a direct call, so sending stays fast when storage is slow.
2. **Recent messages** — the last N in a conversation, which is what a client
   loads when a chat window opens.
3. **History by time range** — everything sent between two timestamps.
4. **Keyword search** — full-text search across a conversation's history.
5. **Last message per conversation** — the previews the conversation list shows,
   answered for many conversations in one call.

Every read is authorized against conversation membership first, and sender names
and avatars are filled in from the user service.

> Design notes — three-state acknowledgement on the consumer, MySQL-then-
> Elasticsearch ordering, keyset pagination on `(create_time, message_id)`:
> [`server/README.md`](server/README.md).

---

### `transmit` — where a message is going

One job: take "who, which conversation, what content" and answer "here is the
finished message, and here is the list of people who should receive it". It does
not deliver (the gateway holds the sockets) and does not store (the message
service does).

**What it does**

1. **Authorizes the send** — is this user actually in this conversation?
2. **Assembles the message** — mints its id, stamps the time, attaches the
   sender's profile.
3. **Works out the recipients** — reads the conversation's membership, which is
   both who may post and who should be notified.
4. **Hands the message off for storage** by publishing it to RabbitMQ.
5. **Returns the recipient list to the gateway**, which is what turns one send
   into N pushes.

> Design notes — the message id is *derived* from a client-supplied key
> (`sha256(session ‖ sender ‖ client_msg_id)`) so that an RPC retry cannot
> produce a duplicate: [`server/README.md`](server/README.md).

---

### `file` — avatars and attachments

Binary storage. Everything that is not text: profile pictures, and the image,
file and voice payloads that messages refer to.

**What it does**

1. **Reserve an upload** — returns the id the file will have, before the bytes
   are sent, so a retry re-uses the same id instead of storing a second copy.
2. **Upload a single file.**
3. **Upload several files at once** — atomically: if one fails, none are kept.
4. **Download a single file** — used by clients to fetch an attachment, and
   internally to fetch an avatar.
5. **Download several files at once** — which is how a friend list fetches
   twenty avatars in one round trip instead of twenty.

Messages never carry file bytes, only file ids, which is why a page of image
messages is kilobytes rather than megabytes.

> Design notes — server-minted ids that double as filenames, two-level hash
> sharding, atomic batches: [`server/README.md`](server/README.md).

---

### `speech` — voice to text

One job: take a voice clip and return what was said, by calling a third-party
recognition API.

**What it does**

1. **Transcribe an utterance** — takes the audio, its format, sample rate and
   language, and returns text.
2. **Validates the audio first** — format, sample rate and duration are checked
   locally, so an oversized clip does not spend a public round trip and one unit
   of a paid quota just to be rejected.
3. **Rate-limits itself to the upstream's allowance** — the free tier permits a
   handful of concurrent calls, so the service refuses excess work immediately
   rather than queueing it.

> Design notes — two independent throttle gates, load shedding as a business
> error rather than an RPC error, and failure classification by whether the
> upstream may already have been billed: [`server/README.md`](server/README.md).

---

## 3. How they work together

Four flows worth following end to end. Every arrow between two services is a brpc
call whose address came from etcd, never from a config file.

### Logging in, and what every later request looks like

The user service is the only holder of identity, so every other service's
authorization ultimately traces back to one call here.

```mermaid
sequenceDiagram
    autonumber
    participant C as Client
    participant G as gateway
    participant U as user
    participant DB as MySQL
    participant R as Redis

    C->>G: POST /service/user/username_login
    G->>U: UserLogin
    U->>DB: verify password hash
    DB-->>U: account
    U->>R: store session, with a TTL
    U-->>G: session_id
    G-->>C: 200 + session_id

    Note over C,R: every authenticated request from now on

    C->>G: POST /service/... (Authorization: Bearer session_id)
    G->>U: AuthenticateSession
    U->>R: look up, refresh the TTL
    U-->>G: user_id
    G->>G: overwrite the identity field in the request body
    G->>G: forward to the service that owns the route
```

Step 12 is the point of the design: whatever user id the client put in the body is
replaced, so a client cannot act as anyone but itself no matter what it sends.

### Sending a message

The most representative path in the system — it is the one place where the
answer to the user and the durability of the data are deliberately decoupled.

```mermaid
sequenceDiagram
    autonumber
    participant A as Sender
    participant G as gateway
    participant T as transmit
    participant Q as RabbitMQ
    participant M as message
    participant B as Recipients

    A->>G: new_message (conversation, content, client_msg_id)
    G->>G: Bearer -> user_id
    G->>T: GetTransmitTarget
    T->>T: is the sender in this conversation?
    T->>T: build the message, derive its id from client_msg_id
    T->>Q: publish
    T-->>G: the message + who should receive it
    G-->>A: 200 — accepted
    G->>B: WebSocket push: CHAT_MESSAGE
    Q->>M: deliver
    M->>M: write to MySQL (authoritative)
    M->>M: index in Elasticsearch (derived; on failure, backlog)
```

Two things follow from the shape:

- **The sender is answered at step 8, before the message is stored.** Storage
  happening afterwards is what keeps a slow database out of the chat window.
- **The queue guarantees at-least-once delivery**, so step 10 can happen twice.
  That is safe only because the id at step 5 is derived from a key the *client*
  supplied — a retry computes the same id and the unique constraint absorbs it.

An attachment does not travel this path. The client uploads it to `file` first
and sends a message carrying the resulting `file_id`.

### Adding a friend, which creates the conversation

The one flow that crosses the most services, and the reason `chat_session_member`
is the seam the whole system meets at.

```mermaid
sequenceDiagram
    autonumber
    participant A as User A
    participant G as gateway
    participant F as friend
    participant U as user
    participant B as User B

    A->>G: search_friend("bob")
    G->>U: UserSearch
    U-->>G: candidates
    G-->>A: results

    A->>G: add_friend_apply(B)
    G->>F: FriendAdd
    F->>F: write the pending application
    F-->>G: event_id
    G->>B: WebSocket push: FRIEND_ADD_APPLY

    B->>G: add_friend_process(event_id, accept)
    G->>F: FriendAddProcess
    Note over F: ONE transaction over four tables:<br/>settle the application,<br/>write both directions of the relationship,<br/>create the conversation,<br/>add both memberships
    F-->>G: session_id
    G->>A: WebSocket push: FRIEND_ADD_PROCESS
    G->>A: WebSocket push: CHAT_SESSION_CREATE
    G->>B: WebSocket push: CHAT_SESSION_CREATE
```

If that transaction were four separate ones, a failure part way through would
leave two people who are friends with no conversation to talk in — and a retry
would answer "no such friend request", because the first attempt already consumed
it.

### Sending a voice message, then reading it as text

Four services in one user gesture, and a good illustration of why messages carry
ids rather than bytes.

```mermaid
sequenceDiagram
    autonumber
    participant C as Client
    participant G as gateway
    participant F as file
    participant T as transmit
    participant S as speech

    C->>G: prepare_upload
    G->>F: PrepareUpload
    F-->>G: file_id (minted by the server)
    G-->>C: file_id
    C->>G: put_single_file(file_id, audio bytes)
    G->>F: PutSingleFile

    C->>G: new_message(voice message carrying file_id)
    G->>T: GetTransmitTarget
    Note over T: the message references the clip,<br/>it never contains it

    Note over C,S: later, when someone taps "convert to text"
    C->>G: speech/recognition(audio bytes, format, sample rate)
    G->>S: SpeechRecognition
    S->>S: validate locally, then take a throttle slot
    S-->>G: transcript
    G-->>C: transcript
```

Step 3 is what makes an upload retry safe: the id exists before the bytes do, so
resending the same bytes overwrites one file instead of creating a second.

### Where the moving parts pay off

| Property | What provides it |
| --- | --- |
| No hardcoded addresses anywhere | etcd registration + watch, `common/channel.hpp` |
| A retried send cannot duplicate a message | derived id in `transmit` + unique constraint in `message` |
| A storage failure is not silent data loss | three-state acknowledgement in the `message` consumer |
| One slow dependency does not stall the edge | circuit breaker + `partial` degradation |
| A client cannot act as another user | identity overwritten at the gateway on every authenticated route |
| A quota-limited upstream is not stampeded | semaphore + token bucket, shedding as a business error |
| A missing service does not take the system down | no startup gate at the gateway; 503 on the affected routes only |

---

## 4. Build and run

```bash
cd server/deploy
docker compose up -d
```

Twelve containers: etcd, MySQL, Redis, RabbitMQ, Elasticsearch and the seven
services, plus a one-shot job that applies the schema. The gateway publishes
`9000` (HTTP) and `9001` (WebSocket).

Building from source, per-service configuration, the SQL schema and the test
suites are documented in [`server/README.md`](server/README.md).

Tests are organised so each tier isolates a different kind of failure:

| Tier | What it proves |
| --- | --- |
| 1 | Pure logic, no network at all |
| 2 | Real RPC against real stores, no service discovery — a failure is *this* service |
| 3 | Full discovery and a multi-service matrix, including cross-service seams no single suite can cover |

---

## 5. Known limitations

Written down rather than papered over. The full list is in
[`server/README.md`](server/README.md); the ones that shape the architecture:

- **The gateway cannot be scaled by adding instances.** It holds client sockets,
  and a notification can only be delivered by the instance holding one.
- **`file` storage is node-local.** Two instances with separate directories cannot
  serve each other's files; scaling needs shared storage or an object store.
- **The circuit breaker and the speech throttle are per process.** N instances mean
  N independent opinions about upstream health and N separate quotas.
- **Publishing to RabbitMQ is not confirmed.** The client returns true once the
  frames reach the local AMQP library, which is not the broker having accepted
  them; that needs publisher confirms.
- **The Elasticsearch index backlog is recorded but not drained.** The repair job
  that would consume it is not written.
- **Two of the five push events have no pull counterpart**, so a client that was
  offline when they fired cannot resync them.
