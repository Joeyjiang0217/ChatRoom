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

# Part I — The backend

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
    M->>M: index in Elasticsearch (derived -- on failure, to the backlog)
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

## 4. Running the backend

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

---

# Part II — The desktop client

A Qt 6 client for the backend above: thirty routes, five push events, four kinds
of message, and a UI that switches between English and Chinese without a restart.
Its own copy of this half lives in [`client/README.md`](client/README.md).

![sign in](client/docs/screenshots/02-sign-in.png)

## 6. What is in the client

The interesting part of a chat client is not the window. It is the layer underneath: the
protocol, the state that has to stay consistent while messages arrive unprompted, and the
caches that keep it cheap.

| Layer | What it does | Where |
| --- | --- | --- |
| **Protocol** | 30 protobuf-over-HTTP routes, the push socket, bearer sessions, keyset paging, two-step upload, per-route timeout and retry policy | [`network/netclient.h`](client/network/netclient.h) |
| **State** | Profile, friends, conversations, messages, plus the file and transcription caches | [`model/datacenter.h`](client/model/datacenter.h) |
| **Wire types** | The protobuf messages translated into something the widgets can hold | [`model/data.h`](client/model/data.h) |
| **Audio** | PCM resampling, channel mixing and sample-format conversion for voice messages | [`pcmconvert.h`](client/pcmconvert.h) |
| **Localisation** | Runtime language switch; Chinese is the source, English is a `.ts` | [`language.h`](client/language.h), [`i18n/`](client/i18n/) |
| **UI** | The widget layer: conversation list, message area, dialogs | `*widget.cpp`, `messageshowarea.cpp` |
| **Console programs** | An end-to-end protocol driver and a numeric PCM test, neither of which needs a window | [`demo/`](client/demo/) |

`chatclient_core` is a **static library with no widgets in it**, so the protocol can be
driven and tested without a GUI at all — which is what [`demo/main.cpp`](client/demo/main.cpp)
does.

* * *

## 7. Screens

### Signing in

Username and password, or a phone number and an SMS code. Registration takes an optional
nickname; leaving it blank uses the username. The gateway's address is editable from this
screen, so one binary can point at a local deployment or a remote one.

| Sign in | Register |
| --- | --- |
| ![sign in](client/docs/screenshots/02-sign-in.png) | ![register](client/docs/screenshots/01-register.png) |

| By phone | Register by phone |
| --- | --- |
| ![phone sign in](client/docs/screenshots/05-phone-sign-in.png) | ![phone register](client/docs/screenshots/06-phone-register.png) |

### Profile

Nickname, signature, avatar and bound phone number. Each row edits in place: the pencil
turns the label into a field and itself into a submit button.

| My profile | Editing a field |
| --- | --- |
| ![profile](client/docs/screenshots/03-profile.png) | ![profile edit](client/docs/screenshots/04-profile-edit.png) |

### Friends

Search by nickname, phone or user id, send a request, and handle the ones that arrive.
Requests that came in while you were offline are waiting in the third tab.

| Search and apply | Requests waiting |
| --- | --- |
| ![user search](client/docs/screenshots/07-user-search.png) | ![friend requests](client/docs/screenshots/09-friend-requests.png) |

| Sending a request | Friend list |
| --- | --- |
| ![friend request](client/docs/screenshots/08-friend-request.png) | ![friend list](client/docs/screenshots/20-friend-list.png) |

Accepting a request is what creates the conversation — the backend does it in one
transaction, so there is never a friendship without a conversation to use it in.

### Conversations

The list shows every conversation with its last message as a preview and an unread count.
Opening one loads the most recent messages; the rest pages in on demand.

| Conversation list | Recent messages |
| --- | --- |
| ![session list](client/docs/screenshots/11-session-list.png) | ![recent messages](client/docs/screenshots/14-recent-messages.png) |

Groups need at least three people. Picking members from the friend list creates the
conversation and pushes everyone in it a notification.

| Choosing members | Group conversation |
| --- | --- |
| ![create group](client/docs/screenshots/18-create-group.png) | ![group chat](client/docs/screenshots/19-group-chat.png) |

### Messages

Four kinds: text, image, file and voice. Attachments are uploaded to the file service
first and the message carries only the resulting id, which is why a page of image messages
costs kilobytes rather than megabytes.

![message types](client/docs/screenshots/12-message-types.png)

Enter sends and Ctrl+Enter starts a new line — with the IME's composition state respected,
so committing a candidate never sends the message half-typed.

| Saving a received file | Voice → text |
| --- | --- |
| ![file download](client/docs/screenshots/16-file-download.png) | ![speech to text](client/docs/screenshots/17-speech-to-text.png) |

A voice bubble shows its duration and a wave icon. Right-clicking offers **Convert to
text**; the transcript appears in its own box under the bubble and is **cached locally**,
so asking twice does not spend the recognition quota twice.

### History and search

Two ways to look backwards: a time range, and a keyword. Keyword search is served by
Elasticsearch on the backend, so it is a real full-text search rather than a `LIKE` scan.

| By time range | By keyword |
| --- | --- |
| ![history by time](client/docs/screenshots/13-history-by-time.png) | ![keyword search](client/docs/screenshots/15-keyword-search.png) |

### Language

The whole UI switches between English and Chinese at runtime, from the button at the
bottom of the rail. The choice is remembered, so it survives a restart.

![chinese ui](client/docs/screenshots/21-language-zh.png)

* * *

## 8. Client features

- 🔐 **Two ways in** — username and password, or phone number and SMS code, with
  registration for both.
- 👤 **Editable profile** — nickname, signature, avatar and bound phone, each edited in
  place.
- 🔎 **User search** by nickname, phone number or user id.
- 🤝 **Friend requests** — send, list what is pending, accept or decline; accepting
  creates the conversation.
- 💬 **One-to-one and group conversations**, with last-message previews and unread counts.
- ✉️ **Four message kinds** — text, image, file and voice.
- 📎 **Attachments by reference** — uploaded to the file service first, carried as an id,
  saved anywhere on click.
- 🎙️ **Voice messages** with duration, playback and on-demand transcription.
- 🕑 **History by time range** and 🔍 **full-text keyword search**.
- 🔔 **Live push** over a WebSocket: new messages, friend requests, request outcomes,
  removals, and new conversations.
- 🌐 **English / Chinese at runtime**, remembered across restarts.
- 🖧 **Configurable gateway address** from the sign-in screen.

* * *

## 9. Client tech stack

| | |
| --- | --- |
| **Language** | C++17 |
| **UI** | Qt 6.8 Widgets |
| **Transport** | Qt Network (HTTP), Qt WebSockets (push) |
| **Serialisation** | QtProtobuf, generated from [`server/proto/`](server/proto/) at build time |
| **Audio** | Qt Multimedia — `QAudioSource` capture, `QAudioSink` playback, conversion in [`pcmconvert.h`](client/pcmconvert.h) |
| **Localisation** | Qt Linguist (`lupdate` / `lrelease`); the `.qm` is compiled into the binary as a resource |
| **Build** | CMake 3.16+, `qt_add_protobuf`, `qt_add_lrelease` |
| **Tests** | CTest — a numeric PCM test needing no server and no audio hardware |

⚠️ The `.proto` files are read **straight out of `../server/proto/`** rather than copied
here. `gateway.proto` is the route table and `notify.proto` is the push contract, so the
client and the server have to be reading the same file. A copy drifts: the server
renumbers a field, the copy does not follow, everything still compiles, and the only
symptom is wrong data on the wire.

* * *

## 10. Client architecture

```
client/
├── network/netclient.{h,cpp}     protocol: 30 routes, push socket, upload, retry policy
├── model/
│   ├── data.h                    wire types -> app types
│   └── datacenter.{h,cpp}        state, signals, file + transcription caches
├── pcmconvert.h                  header-only PCM conversion (dependency-free, testable)
├── language.{h,cpp}              runtime language switch
├── i18n/chatclient_en.ts         English translation of the Chinese source strings
├── mainwidget.{h,cpp,ui}         the shell: rail, conversation list, message area
├── messageshowarea.{h,cpp}       message bubbles: text, image, file, voice
├── messageeditarea.{h,cpp}       composer, attachment buttons, Enter / Ctrl+Enter
├── soundrecorder.{h,cpp}         capture and playback
├── *widget.cpp / *dialog.cpp     profile, user detail, group detail, add friend, history
├── demo/main.cpp                 console end-to-end driver
└── demo/pcm_test.cpp             numeric test for the conversion
```

Data flows one way, and the UI never talks to the network:

```
Widget  ──calls──▶  DataCenter  ──calls──▶  NetClient  ──HTTP/WS──▶  gateway
   ▲                     │
   └──── Qt signal ──────┘
```

`DataCenter` is the only thing that holds state and the only thing that emits change
signals. A widget asks it for something and then waits for a signal — which is what makes
a pushed message and a requested one take exactly the same path into the UI.

* * *

## 11. Building and running the client

**1. Start the backend.** From the repository root:

```bash
cd server/deploy && docker compose up -d
```

**2. Install the prerequisites.** Qt 6.8+ with Widgets, Network, WebSockets, Protobuf,
Multimedia and LinguistTools, and **`protoc` on `PATH`** — Qt's `qt_add_protobuf` drives
an external `protoc`, and `qtprotobufgen` is only a plugin for it. Binaries are on the
[protobuf releases page](https://github.com/protocolbuffers/protobuf/releases). If it is
missing, CMake says so directly rather than failing somewhere unactionable.

**3. Configure and build.** It has to be built inside this repository, next to `server/`.

```bash
cmake -S client -B build-client -DCMAKE_PREFIX_PATH="<your Qt>/6.8.3/msvc2022_64"
```

```bash
cmake --build build-client --config Release
```

**4. Run `ChatClient`**, then set the gateway's host from the button at the bottom of the
sign-in window. HTTP is port 9000 and the WebSocket is 9001; only the host is
configurable.

**5. Or drive the protocol without a window.**

```bash
./build-client/chat_demo 192.168.1.64 alice hunter2
```

```bash
ctest --test-dir build-client
```

* * *

## 12. Things about this protocol that cost time to learn

None of these are guessable from the message definitions, and each one fails quietly.

**Page size means different things to different services.** `friend` (friends, sessions,
applies, members) caps at **50** and *refuses* anything larger with `invalid page size`;
`message` (recent, history, search) caps at **100** and silently *clamps*. Sending 100
everywhere leaves all four friend-service lists empty with no obvious cause. See
`FRIEND_PAGE_SIZE` / `MSG_PAGE_SIZE`.

**The only end-of-list signal is `next_cursor` being absent.** An empty page is not the
end, and a full page does not mean there is more.

**The HTTP status and the body's `success` answer different questions.** A wrong password,
an existing friendship and an unknown user are all `200` with `success: false`. And
`400/401/413/503` still carry the route's response message, so the body must be decoded
rather than discarded because `QNetworkReply::error()` was non-zero.

**A live push carries less than the same message read back.** `CHAT_MESSAGE` holds only
`sender.user_id` — no nickname, no avatar — because the transmit service has no
user-service channel, while `get_recent` hydrates profiles on the read path. A client that
renders pushes directly shows a blank name and a default avatar for live messages while
history looks correct, which reads like an avatar bug and is not one. The fix is
`DataCenter::completeUserInfo()`: resolve the id locally, fill only empty fields, and for
an unresolvable group sender fetch that session's member list once.

**The sender gets no push for their own message.** The gateway drops you from the
recipient list, so a sent message is rendered from the `new_message` response.

**Two ids must stay stable across retries.** `client_msg_id` for a send, and the `file_id`
from `prepare_upload` for an upload. Both exist because a side effect plus a lost response
is the one case that cannot be made to disappear; regenerating either one turns a retry
into a second message or a second file.

**Pushes are best-effort.** An event delivered while you are offline is dropped silently
and permanently, so every reconnect re-pulls (`resyncAfterReconnect`). Two of the five
event kinds have no pull counterpart at all.

**`partial: true` is not an error.** It means the rows arrived but their decorations did
not. Render them and say something is missing. It also disambiguates a session with no
last message: genuinely empty, or a preview the backend could not fetch.

**Voice is always 16 kHz mono Int16.** `SpeechMessage` carries no sample rate, so a
receiving client cannot discover it — every client has to agree on one value, and the
recording side resamples. That is what `pcmconvert.h` is for; a common Realtek microphone
only offers 48000 Hz stereo Float.

* * *

## 13. Attribution

The networking, model, audio-conversion and localisation code is written for this backend.
It started from a course project's client, but that client targeted a different contract —
session id in the body rather than a bearer header, second-resolution timestamps, file
bytes inline in messages, a `message_type` field instead of a oneof, friend requests
settled by user id rather than `event_id`, no pagination — so all of it was rewritten.

The widget layer follows that project's layout, changed where the two backends disagree:
the image captcha is gone (the route does not exist here), registration gained a nickname
field, the session moved into an HTTP header, and HTTP status codes now carry the class of
failure. It is included here so the repository builds and runs as one piece.
