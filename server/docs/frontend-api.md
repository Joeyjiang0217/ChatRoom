# ChatRoom (`myim`) — Frontend API Reference

_Last updated: 2026-09-01. Version: 30 HTTP routes + 5 WebSocket push kinds; session-in-a-header credentials, server-side identity injection, keyset pagination, and single-connection-per-user event delivery._

> ## 🚨 Read this first — this is **binary protobuf over HTTP**, not JSON and not GraphQL
>
> Every request body and every response body is a **serialized protobuf message**, sent
> with `Content-Type: application/x-protobuf`. There is no JSON representation of this
> API and no schema introspection endpoint.
>
> Practical consequences for the frontend, in order of how much they will cost you:
>
> - **You need a protobuf runtime in the browser** and generated code from
>   [`server/proto/*.proto`](../proto/). `JSON.stringify` / `res.json()` will not work
>   anywhere. See [The protobuf foot-gun](#the-protobuf-foot-gun).
> - **Every route is `POST`**, including reads. There are no `GET` endpoints.
> - **The credential is an HTTP header** (`Authorization: Bearer <login_session_id>`),
>   never a body field — even though many request messages *contain* a `session_id`
>   field. The gateway fills that field in for you.
> - **A `200` does not mean success.** `200` means the route ran; the body's `success`
>   boolean says whether the business succeeded. You must check both. See
>   [Status codes vs. the body](#status-codes-vs-the-body).
> - **Lists use keyset cursors, not opaque page tokens**, and an empty page is *not*
>   the signal that you reached the end. See [Pagination](#pagination--keyset-cursors).
>
> [`server/proto/gateway.proto`](../proto/gateway.proto) is the canonical route table and
> [`server/proto/notify.proto`](../proto/notify.proto) is the canonical push contract.
> This document is their human-readable companion; where they disagree, the `.proto`
> files win.

The backend is seven microservices, but a client only ever talks to **one** of them — the
**gateway** — over two ports: HTTP for requests, WebSocket for server-pushed events.
Nothing else is reachable from outside.

---

> ## ⚠️ Authorization model: one session in a header, identity injected server-side
>
> **A login session is the only credential.** `POST /service/user/username_login` (or
> `phone_login`) returns a `login_session_id`. Send it as
> `Authorization: Bearer <login_session_id>` on every non-public route. There are no
> API keys, no refresh tokens and no JWTs — the session id is an opaque server-side
> handle, and the server is the only thing that can interpret it.
>
> **Five routes are public**, and only these five:
> `get_phone_verify_code`, `username_register`, `username_login`, `phone_register`,
> `phone_login`. The other **25 require a session**; without one they answer `401`.
>
> **A client-supplied identity is always overwritten.** Many request messages carry a
> `user_id` or a `session_id` field. Do **not** try to use them to act as somebody else
> — the gateway resolves the session to a user id and *writes that id into the field*
> before forwarding. A `user_id` you put there is discarded. This is not a check you can
> fail; it is a field you do not control.
>
> Two conventions exist behind the gateway and it speaks both, which is why the field
> differs per route:
>
> | Request field | Which services | What the gateway does |
> | --- | --- | --- |
> | `session_id` | user, friend | passes your session through untouched (they resolve it themselves) |
> | `user_id` | message storage, message transmit, file, speech | writes the id it resolved; your value is ignored |
>
> **A new login invalidates the previous session for that account.** There is no
> "already logged in elsewhere" error — logging in on a second device silently kills the
> first device's session. Combined with one-WebSocket-per-user (below), **this system
> does not support multiple simultaneous devices.**
>
> **`logout` exists and you should call it.** `POST /service/user/logout` revokes the
> session server-side; it also causes the user's WebSocket to be dropped on the next
> sweep.
>
> **Sessions expire.** They slide their expiry when *used*, so an app that is open but
> idle can still expire — except that a live WebSocket keeps it alive (the gateway
> re-resolves every connected session periodically, which doubles as a keep-alive).
> Treat `401` on any route as "session is gone, return to the login screen".
>
> **Do not encode "the server let me, so it is allowed" into the client.** Treat `401`
> and a `success: false` body as normal, handleable outcomes rather than bugs.

---

## Identity & the session id

- **`user_id`** is the server-assigned account id. You get your own from
  `UserLoginRsp` → (via `get_user_info`) `UserInfo.user_id`, or from the WebSocket
  handshake response `ClientAuthRsp.user_id`.
- **`login_session_id`** is your credential. Store it the way you would store a
  bearer token; it is not a JWT and contains no readable claims.
- **The only legitimate source of *somebody else's* id** is a list response — a friend
  list, a chat session member list, a notification payload. Never construct one.
- **`request_id`** is a client-supplied correlation id echoed back in the response and
  carried into any WebSocket push the request causes. Send one per request (a UUID is
  fine); it is what lets a user quote an id from a bug report and have it match a
  server log line.
  - ⚠️ It is validated: **at most 64 bytes and no control characters**. A value that is
    empty, over-long, or contains a control character is silently **replaced** by a
    server-generated UUID — so a request id you never see again means yours was rejected.

---

## Connecting

Two endpoints, two ports. Everything else in the system is unreachable from a client.

| | |
| --- | --- |
| **HTTP endpoint** | `http://<gateway-host>:9000` — one `POST` per route, path selects the operation |
| **WebSocket endpoint** | `ws://<gateway-host>:9001/` — server-pushed events only |
| **Method** | `POST`, for every route without exception, including reads |
| **Auth** | `Authorization: Bearer <login_session_id>` (25 of 30 routes) |
| **Content-Type** | `application/x-protobuf` (request **and** response) |
| **Max request body** | **16 MiB** — larger gets `413` |

Ports are configurable (`--http_port` / `--websocket_port`); 9000/9001 are the defaults
and are what [`deploy/docker-compose.yml`](../deploy/docker-compose.yml) publishes.

> **⚠️ There is no TLS.** The gateway speaks plain HTTP and plain WebSocket, so the
> session id crosses the network in the clear. Do not ship this to real users without
> terminating TLS in front of it. See [Not available yet](#not-available-yet).

### Required headers

```
Content-Type: application/x-protobuf
Authorization: Bearer <login_session_id>     # omit on the 5 public routes
```

### Timeouts you will observe

| | Default | Applies to |
| --- | --- | --- |
| Request/response timeout | 30 s | the gateway's own HTTP read/write |
| Upstream RPC budget | 3 s | 28 routes |
| Upstream RPC budget (slow) | **30 s** | `file/*` and `speech/*` — they move megabytes or wait on a third-party API |
| WebSocket handshake deadline | 10 s | a socket that has not authenticated is closed |
| WebSocket server ping | 60 s | answer it, or your connection is closed |
| Session re-resolve sweep | 300 s | how quickly a revoked session loses its socket |

---

## The protobuf foot-gun

This is the equivalent of "the one encoding mistake everybody makes". Three parts:

**1. Generate client code from the `.proto` files.** They live in
[`server/proto/`](../proto/). With `protobufjs`:

```bash
npx pbjs -t static-module -w es6 -o src/gen/proto.js \
    proto/base.proto proto/user.proto proto/friend.proto \
    proto/message.proto proto/transmit.proto proto/file.proto \
    proto/speech.proto proto/notify.proto proto/gateway.proto
npx pbts -o src/gen/proto.d.ts src/gen/proto.js
```

`gateway.proto` defines `ClientAuthReq` / `ClientAuthRsp` and nothing else — the route
table in it is comments. The request/response messages live in the per-service files.

**2. Send bytes, not JSON.** `fetch` must be given a `Uint8Array` body, and the response
must be read with `arrayBuffer()`.

```ts
// ✅ correct
const bytes = UserLoginReq.encode({ requestId, username, password }).finish();
const res = await fetch(url, {
  method: 'POST',
  headers: { 'Content-Type': 'application/x-protobuf' },
  body: bytes,
});
const rsp = UserLoginRsp.decode(new Uint8Array(await res.arrayBuffer()));

// ❌ wrong — there is no JSON on this API, in either direction
body: JSON.stringify({ username, password });
const rsp = await res.json();
```

**3. Decode the response even when the status is not 200.** The body is **always** an
instance of that route's response message — on `400`, `401`, `413` and `503` too. That
is deliberate: one parser per route, never a second one for errors. So decode first,
then decide.

> ⚠️ **`int64` fields do not survive as JS numbers.** `timestamp`, `sent_at_ms` and
> `create_time` are `int64`. protobufjs returns them as `Long` objects by default;
> configure your generator for `long: String` or `long: Number`, or convert explicitly.
> Silently truncating a millisecond timestamp is the classic version of this bug.

---

## Status codes vs. the body

**Two independent signals, and you need both.**

| HTTP | Meaning | What the body is |
| --- | --- | --- |
| **200** | the route ran | the response message; check `success` |
| **400** | the body is not a valid instance of this route's request message | the response message, `success: false` |
| **401** | session missing, malformed, expired or revoked | the response message, `success: false` |
| **404** | no such route | — |
| **413** | body over 16 MiB | the response message, `success: false` |
| **503** | a service this route needs is unreachable | the response message, `success: false` |

The rule of thumb for a client:

```ts
if (res.status === 401) return toLoginScreen();
if (res.status === 503) return retryLater();      // transient: a service is down
if (res.status === 413) return tooLargeError();
const rsp = Rsp.decode(new Uint8Array(await res.arrayBuffer()));
if (!rsp.success) return showBusinessError(rsp.errmsg);   // still a 200 in most cases
```

★ **A business refusal is a `200`.** "Already friends", "no such user", "wrong password"
— nothing went wrong at the protocol level, so the status stays `200` and only
`success` is `false`. Do not treat non-`200` as "the operation failed" or `200` as "the
operation succeeded"; they answer different questions.

⚠️ **`errmsg` is for humans and logs, not for control flow.** Do not branch on its text;
it is not part of the contract.

---

## Pagination — keyset cursors

All paginated lists use a **keyset ("seek") cursor**, not an offset and not an opaque
token:

```protobuf
message ListCursor {
    int64  create_time = 1;
    string id          = 2;   // peer_id / chat_session_id / event_id, per list
}
```

- Request: `size` is **required**, `cursor` is **unset for the first page**.
- ⚠️ **The maximum differs per service, and so does what happens when you exceed it.**
  This bites: a client that sends 100 everywhere gets empty friend/session/apply/member
  lists and no obvious reason why.

  | Service | Routes | Max | Over the max |
  | --- | --- | --- | --- |
  | **friend** | `get_friend_list`, `get_chat_session_list`, `get_pending_friend_events`, `get_chat_session_member` | **50** | ❌ **rejected** — `200` + `success: false`, `errmsg: invalid page size` |
  | **message** | `get_recent`, `get_history`, `search_history` | **100** | ✅ **clamped** silently (`size <= 0` ⇒ default 20) |

  Source: `friend/source/friend_policy.hpp` `validPageSize()` (a predicate, hence a
  refusal) versus `message/source/message_policy.hpp` `clampPageSize()`.
  **Safe everywhere: 50 or less.**
- Response: `next_cursor` is **set when more pages exist** and **absent on the last
  page**. Pass it back verbatim as the next request's `cursor`.

> ⚠️ **An empty page is not the end of the list, and a full page is not "more to come".**
> The only end-of-list signal is `next_cursor` being absent. Keep paging until it is.

Why keyset rather than offset: chat history is appended at the tail at high frequency
while the reader scrolls backwards from the tail, so an `OFFSET` drifts under them and
they see duplicates and gaps.

### Degradation — the `partial` flag

Some list responses carry a `partial` boolean. It means **the ids were read but the
decorations could not be fetched** — e.g. a friend list whose profile lookup failed.
You still get the rows, with ids present and profile fields empty.

Render them, and show that something is missing; do **not** treat `partial: true` as an
error and discard the page. A conversation list that renders without nicknames beats no
conversation list — but only if the user is told.

★ It also disambiguates an otherwise ambiguous absence: a conversation with **no last
message** is either empty or has a preview the backend could not fetch. `partial` is the
only way to tell, so a client that ignores it will render "no messages yet" on a busy
conversation during an outage.

---

## Operations

30 HTTP routes. `Auth` is `public` (no header) or `session`. `Retry` says whether the
route is **safe for the gateway to retry** internally — it is also a good guide to
whether *you* may safely resend after a timeout. `Notify` marks the routes that cause
WebSocket pushes to other users.

### Detailed example — `POST /service/user/username_login`

```protobuf
message UserLoginReq {
    string request_id = 1;
    string username   = 2;
    string password   = 3;
}
message UserLoginRsp {
    string request_id       = 1;
    bool   success          = 2;
    string errmsg           = 3;
    string login_session_id = 4;   // ← your credential from here on
}
```

```ts
const req = UserLoginReq.encode({
  requestId: crypto.randomUUID(),
  username: 'alice',
  password: 'correct horse battery staple',
}).finish();

const res = await fetch(`${BASE}/service/user/username_login`, {
  method: 'POST',
  headers: { 'Content-Type': 'application/x-protobuf' },
  body: req,
});

const rsp = UserLoginRsp.decode(new Uint8Array(await res.arrayBuffer()));
if (!rsp.success) throw new Error(rsp.errmsg);
session = rsp.loginSessionId;          // send as: Authorization: Bearer <session>
```

★ **A successful login invalidates the account's previous session.** That is by design
— it is what stops a revoked session sitting on a socket receiving another device's
messages — and it is why there is no "already logged in elsewhere" error to handle.

### User service — 11 routes

| Path | Request → Response | Auth | Retry |
| --- | --- | --- | --- |
| `/service/user/get_phone_verify_code` | `PhoneVerifyCodeReq` → `Rsp` | public | never — **sends an SMS**, a resend costs the user a second message |
| `/service/user/username_register` | `UserRegisterReq` → `Rsp` | public | never |
| `/service/user/username_login` | `UserLoginReq` → `Rsp` | public | never |
| `/service/user/phone_register` | `PhoneRegisterReq` → `Rsp` | public | never |
| `/service/user/phone_login` | `PhoneLoginReq` → `Rsp` | public | never |
| `/service/user/logout` | `LogoutReq` → `Rsp` | session | never |
| `/service/user/get_user_info` | `GetUserInfoReq` → `Rsp` | session | allowed |
| `/service/user/set_avatar` | `SetUserAvatarReq` → `Rsp` | session | never |
| `/service/user/set_nickname` | `SetUserNicknameReq` → `Rsp` | session | never |
| `/service/user/set_description` | `SetUserDescriptionReq` → `Rsp` | session | never |
| `/service/user/set_phone` | `SetUserPhoneNumberReq` → `Rsp` | session | never |

`UserInfo` is the profile shape used everywhere:

```protobuf
message UserInfo {
    string user_id     = 1;
    string nickname    = 2;
    string description = 3;
    string phone       = 4;
    string avatar_id   = 5;   // a FILE id — fetch the bytes from the file service
}
```

⚠️ `avatar_id` is a file id, not a URL. Fetch it through
`/service/file/get_single_file`.

> **SMS may be unavailable.** The phone routes depend on a third-party SMS provider. If
> it is not configured or is down they answer "unavailable" rather than "your code is
> wrong" — the two are deliberately distinguishable. In the published demo deployment
> SMS is **not** configured, so username/password registration is the working path
> there. See [`deploy/README.md`](../deploy/README.md).

### Friend service — 9 routes

| Path | Request → Response | Auth | Retry | Notify |
| --- | --- | --- | --- | --- |
| `/service/friend/get_friend_list` | `GetFriendListReq` → `Rsp` | session | allowed | |
| `/service/friend/search_friend` | `FriendSearchReq` → `Rsp` | session | allowed | |
| `/service/friend/get_pending_friend_events` | `GetPendingFriendEventListReq` → `Rsp` | session | allowed | |
| `/service/friend/get_chat_session_list` | `GetChatSessionListReq` → `Rsp` | session | allowed | |
| `/service/friend/get_chat_session_member` | `GetChatSessionMemberReq` → `Rsp` | session | allowed | |
| `/service/friend/add_friend_apply` | `FriendAddReq` → `Rsp` | session | never | ✅ |
| `/service/friend/add_friend_process` | `FriendAddProcessReq` → `Rsp` | session | never | ✅ |
| `/service/friend/remove_friend` | `FriendRemoveReq` → `Rsp` | session | never | ✅ |
| `/service/friend/create_chat_session` | `ChatSessionCreateReq` → `Rsp` | session | never | ✅ |

**Accepting a friend request creates a conversation.** `add_friend_process` with
`agreed: true` atomically makes the two users friends *and* creates the single chat
session between them; the response carries the new `chat_session_id`. Both parties get a
`CHAT_SESSION_CREATE` push — **named differently for each of them**, because a
one-to-one conversation is displayed as *the other person*.

**`add_friend_process` is idempotent through `event_id`.** Resending it reports what the
application was *actually* settled to, not what your call asked for. So a retry after a
timeout is safe and truthful: if the other side rejected in between, you learn
`agreed: false` rather than believing your accept won.

**Removing a friend keeps the conversation.** The history stays readable; only the
relationship ends.

**Search returns the existing relation.** `search_friend` does not filter out people who
are already your friends — it annotates them, so searching a friend's nickname finds
them.

`ChatSessionInfo` is the conversation shape used by both `get_chat_session_list` and the
`CHAT_SESSION_CREATE` push (defined in [`friend.proto`](../proto/friend.proto)):

```protobuf
enum SessionKind { SINGLE = 0; GROUP = 1; }

message ChatSessionInfo {
    string      chat_session_id = 1;
    SessionKind kind            = 2;
    string      name            = 3;   // group name, or the PEER's nickname
    string      avatar_id       = 4;   // group avatar, or the peer's
    string      peer_id         = 5;   // SINGLE only
    // ... plus the most recent message, for the preview line
}
```

★ For a `SINGLE` session, `name` and `avatar_id` are **filled in per recipient** — the
same conversation is called "Bob" for Alice and "Alice" for Bob. Do not cache one
user's view of a session and reuse it for another.

⚠️ An **absent** last-message preview means either "the conversation is empty" **or**
"the message service could not be reached". `partial` on the response is what
distinguishes them — see [Degradation](#degradation--the-partial-flag).

### Message storage — 3 routes

| Path | Request → Response | Auth | Retry |
| --- | --- | --- | --- |
| `/service/message_storage/get_recent` | `GetRecentMsgReq` → `Rsp` | session | allowed |
| `/service/message_storage/get_history` | `GetHistoryMsgReq` → `Rsp` | session | allowed |
| `/service/message_storage/search_history` | `MsgSearchReq` → `Rsp` | session | allowed |

These are the **authoritative** source for messages. A WebSocket push is a latency
optimisation, never a source of truth — see [Resync](#resync-after-a-reconnect).

```protobuf
message MessageInfo {
    string         message_id      = 1;
    string         chat_session_id = 2;
    int64          timestamp       = 3;   // milliseconds since epoch
    UserInfo       sender          = 4;
    MessageContent content         = 5;
}
message MessageContent {
    oneof body {
        TextMessage   text   = 1;
        ImageMessage  image  = 2;
        FileMessage   file   = 3;
        SpeechMessage speech = 4;
    }
}
```

⚠️ Switch on the `body` **oneof**, not on a separate type field — the two cannot
disagree because both come from the same place.

### Message transmit — 1 route

| Path | Request → Response | Auth | Retry | Notify |
| --- | --- | --- | --- | --- |
| `/service/message_transmit/new_message` | `NewMessageReq` → **`GetTransmitTargetRsp`** | session | **never** | ✅ |

This is how you **send** a message. Note the asymmetric response type name.

```protobuf
message NewMessageReq {
    string         request_id      = 1;
    string         user_id         = 2;   // ← written by the gateway; do not set
    string         chat_session_id = 3;
    string         client_msg_id   = 4;   // ★ YOUR idempotency key
    MessageContent content         = 5;   // content only — id/timestamp/sender are server-set
}
```

> ### ★ `client_msg_id` — the one field the client genuinely must get right
>
> Sending a message has a side effect (it mints a message id and publishes to a queue),
> and a side effect plus a lost response is the one case a distributed system cannot
> make disappear: you cannot tell "not sent" from "sent, but I did not hear back".
>
> **Generate `client_msg_id` once, when the user hits send, and keep it byte-identical
> across every resend of that same message.** A UUID stored with the pending outbox row
> is the intended shape. The server uses it to recognise a repeat, so a retry delivers
> the message once instead of twice.
>
> ⚠️ **Do not regenerate it on retry.** A fresh id on the second attempt is a *different
> message* as far as the server is concerned, and the user's contact sees it twice.
>
> An empty `client_msg_id` is accepted for compatibility — the message then gets a
> random id and simply has **no** idempotency protection.

The gateway never retries this route internally, for the same reason.

### File service — 5 routes

| Path | Request → Response | Auth | Retry | |
| --- | --- | --- | --- | --- |
| `/service/file/prepare_upload` | `PrepareUploadReq` → `Rsp` | session | allowed | reserve an id before uploading |
| `/service/file/put_single_file` | `PutSingleFileReq` → `Rsp` | session | never |
| `/service/file/put_multi_file` | `PutMultiFileReq` → `Rsp` | session | never |
| `/service/file/get_single_file` | `GetSingleFileReq` → `Rsp` | session | allowed |
| `/service/file/get_multi_file` | `GetMultiFileReq` → `Rsp` | session | allowed |

**Upload is two steps**, so an oversized file fails before you spend the bandwidth and
a retry cannot store the same bytes twice:

```
1. prepare_upload { file_size }                     -> { file_id }
2. put_single_file { file_data: { file_name, file_size, file_content, file_id } }
                                                    -> { file_info: { file_id, ... } }
3. use file_id as avatar_id / in an ImageMessage / FileMessage
```

★ **Why the pre-allocated id matters: it is what makes a retry idempotent.** Resending
step 2 after a lost response writes the same path, so the file exists once. Pass the id
from step 1 through unchanged, exactly as you would a `client_msg_id`.

`FileUploadData.file_id` may also be left **empty**, which means "generate one" — a
single-shot upload with no `prepare_upload` still works, it just has no idempotency
protection (a retry stores the bytes twice under two ids). Fine for an avatar; not fine
for a resumable uploader.

⚠️ A supplied `file_id` is validated against a strict allow-list (fixed length, dashes
at fixed offsets, lowercase hex elsewhere). Anything else — including a path-traversal
payload — is refused with `malformed file id` and nothing is written. Only pass ids you
got from `prepare_upload`.

File bytes travel **inside the protobuf body**, so the gateway's 16 MiB body limit is
the hard ceiling for one request; the file service has its own (lower) per-file limit
and will explain it better than a `413` would.

⚠️ These routes get the **30 s** upstream budget rather than 3 s. Set your client
timeout accordingly.

### Speech service — 1 route

| Path | Request → Response | Auth | Retry |
| --- | --- | --- | --- |
| `/service/speech/recognition` | `SpeechRecognitionReq` → `Rsp` | session | never |

Speech-to-text for a voice message, via a third-party provider. **30 s** budget.

⚠️ This is the one service most likely to be absent in a given deployment (it needs a
vendor credential). When it is, this route answers `503` and **the other 29 keep
working** — that is the designed behaviour, not a degraded state to hide. In the
published demo deployment it is behind an opt-in profile and therefore normally off.

---

## WebSocket — server-pushed events

```
ws://<gateway-host>:9001/
```

A separate port from HTTP on purpose: the two have opposite connection lifetimes (one
request each, versus one connection per logged-in user for hours), so they are
load-balanced and scaled differently.

### The handshake

**The client sends exactly one message, ever.** Everything after that flows
server → client.

```
1. connect
2. client  -> server : ClientAuthReq  { request_id, session_id }   (serialized protobuf)
3. server  -> client : ClientAuthRsp  { request_id, success, errmsg, user_id }
4. on success the socket is registered as that user's;
   on failure the gateway CLOSES it
```

```protobuf
message ClientAuthReq  { string request_id = 1; string session_id = 2; }
message ClientAuthRsp  { string request_id = 1; bool success = 2;
                         string errmsg = 3; string user_id = 4; }
```

★ **Wait for `ClientAuthRsp` before treating the socket as usable.** You get an explicit
answer — you do not have to guess. `user_id` is echoed back so you can confirm which
account the socket belongs to without decoding your own session id (empty on failure).

⚠️ **Authenticate within 10 s of connecting** or the gateway reaps the socket.

### One connection per user

When a second connection authenticates as a user who already has one, **the older
connection is closed**. This mirrors the login rule, and the cost is explicit:
**multiple simultaneous devices are not supported.**

For your client this means: a socket closing unexpectedly may mean *the user signed in
somewhere else*, not that the network failed. Reconnect, but if the new socket is also
evicted immediately, stop looping.

### Keep-alive

- The **server sends WebSocket pings** (default every 60 s). Any compliant client
  library answers them automatically; if yours does not, a missing pong gets your
  connection closed.
- The gateway **re-resolves every connected session** on a timer (default 300 s). This
  does two jobs: it drops sockets whose session was revoked or expired, and it keeps an
  idle-but-connected user's session alive.
- ⚠️ After `logout`, expect the socket to be dropped — within one sweep at the latest.

### The five push kinds

Every push is a `NotifyMessage` envelope:

```protobuf
message NotifyMessage {
    NotifyType type       = 1;
    int64      sent_at_ms = 2;   // when the GATEWAY sent it (not the event's own time)
    string     request_id = 3;   // carried from the HTTP request that caused it
    oneof payload {
        NotifyFriendAddApply   friend_add_apply   = 4;
        NotifyFriendAddProcess friend_add_process = 5;
        NotifyFriendRemove     friend_remove      = 6;
        NotifyNewChatSession   new_chat_session   = 7;
        NotifyNewMessage       new_message        = 8;
    }
}
```

| `type` | Payload | Carries | Triggered by |
| --- | --- | --- | --- |
| `FRIEND_ADD_APPLY` = 1 | `NotifyFriendAddApply` | applicant's full `UserInfo` + `event_id` | someone's `add_friend_apply` |
| `FRIEND_ADD_PROCESS` = 2 | `NotifyFriendAddProcess` | `agreed` + respondent's `UserInfo` | the other side's `add_friend_process` |
| `FRIEND_REMOVE` = 3 | `NotifyFriendRemove` | **only** `peer_id` | someone's `remove_friend` |
| `CHAT_SESSION_CREATE` = 4 | `NotifyNewChatSession` | `ChatSessionInfo` | `create_chat_session`, or an accepted friend request |
| `CHAT_MESSAGE` = 5 | `NotifyNewMessage` | `MessageInfo` — but ⚠️ **`sender` holds only `user_id`** | someone's `new_message` |

- `NOTIFY_UNKNOWN = 0` is reserved so that an unset field can never be mistaken for a
  real event. **Ignore unknown types rather than crashing** — that is what the reserved
  zero is for.
- `FRIEND_ADD_APPLY` carries the applicant's whole profile, so that push does not turn
  into a round trip that can fail on its own.

> ### ⚠️ Not every push is decorated — and `CHAT_MESSAGE` is the one that surprises people
>
> | Push | Profile data | |
> | --- | --- | --- |
> | `FRIEND_ADD_APPLY` | ✅ full `UserInfo` | the gateway fetches it |
> | `FRIEND_ADD_PROCESS` | ✅ full `UserInfo` | the gateway fetches it |
> | `CHAT_SESSION_CREATE` | ✅ `name` / `avatar_id`, **per recipient** | the gateway fills it |
> | `FRIEND_REMOVE` | ❌ `peer_id` only | you already hold that peer's profile |
> | **`CHAT_MESSAGE`** | ❌ **`message.sender` holds ONLY `user_id`** | see below |
>
> A live-pushed message looks like this — no `nickname`, no `avatar_id`:
>
> ```
> sender { user_id: "8627f73f-c0f5edc6-0000" }
> ```
>
> whereas the **same message read back** through `get_recent` / `get_history` has a fully
> populated `sender`, because the message storage service hydrates profiles in a batch on
> the read path. **So a client that renders pushes directly shows a blank name and a
> default avatar for live messages while history looks correct** — which reads like "it
> broke when I changed my avatar" and is neither about avatars nor a regression.
>
> **This is deliberate, and the reason is worth knowing because it tells you what to do
> instead.** The transmit service has no user-service channel at all: sending is the
> highest-QPS path in the system and it is kept free of cross-service calls, and more
> importantly enrichment happens at **exactly one** point. If the sender's name were
> stamped in at send time, renaming yourself would make the live push carry the **old**
> name while a refresh carried the new one — trading a visibly blank field for an
> invisibly stale one.
>
> **✅ What a client should do: resolve `sender.user_id` against your own local cache**
> and fill in only the fields the server left empty, never overwriting one it sent. In
> practice you already have the profile — from your own identity, the friend list, the
> chat-session member list, or a pending friend request. A sensible fallback for a
> genuinely unknown id is a placeholder derived from the id itself rather than a blank.
>
> ⚠️ The one case where you really may not know the sender is a **group** message from a
> member who is not your friend and whose member list you have not fetched. Treat an
> unresolvable sender id as a trigger to fetch `get_chat_session_member` once for that
> session and re-render — that is one fetch **per session**, not per message.
- `FRIEND_REMOVE` carries only an id, deliberately: you already hold that peer's
  profile, and fetching one to announce that a relationship ended would make the
  announcement depend on the user service being up.
- `sent_at_ms` is the *push's* time, not the event's — use it to tell a live event from
  one that arrived late, and to make delivery lag visible.

### ⚠️ Delivery is best-effort — this is a contract, not a bug

**A push is dropped, silently and permanently, if the recipient has no live connection
at that instant.** There is no queue, no retry and no acknowledgement.

#### Resync after a reconnect

The design leans on every event having an authoritative **pull** counterpart. After any
reconnect, resync rather than assuming you missed nothing:

| Event | Pull counterpart |
| --- | --- |
| friend request arrived / settled | `get_pending_friend_events`, `get_friend_list` |
| new message | `get_recent` / `get_history` |
| new conversation | `get_chat_session_list` |

⚠️ **Two of the five have no pull counterpart at all.** "You were removed as a friend"
and "a group was created with you in it" are only observable as the **absence or
presence of a row** on the next pull. If you need them to be reliable, diff the list
you fetch on reconnect against the one you had. This is a known gap in the backend, not
something a client can fully paper over.

⚠️ **The sender does not get a push for their own message.** The gateway drops you from
the recipient list. Render your own sent messages from the `new_message` response, not
from the socket.

---

## Error handling

```ts
async function call<Req, Rsp>(
  path: string, reqBytes: Uint8Array, decode: (b: Uint8Array) => Rsp,
  session?: string,
): Promise<Rsp> {
  const headers: Record<string, string> = {
    'Content-Type': 'application/x-protobuf',
  };
  if (session) headers.Authorization = `Bearer ${session}`;

  const res = await fetch(BASE + path, { method: 'POST', headers, body: reqBytes });

  // The body is this route's response message whatever the status — decode first.
  const rsp = res.status === 404
    ? null
    : decode(new Uint8Array(await res.arrayBuffer()));

  switch (res.status) {
    case 200: return rsp!;                       // check rsp.success at the call site
    case 401: throw new SessionExpired(rsp);     // -> login screen
    case 503: throw new Unavailable(rsp);        // -> transient, retry later
    case 413: throw new TooLarge(rsp);
    case 400: throw new BadRequest(rsp);         // a client bug: wrong message type
    default:  throw new Error(`unexpected status ${res.status}`);
  }
}
```

| Situation | How it shows up | What the client should do |
| --- | --- | --- |
| Wrong password, already friends, no such user | `200` + `success: false` | show `errmsg`; not an error state |
| Session expired or revoked | `401` | discard the session, return to login |
| A service is down | `503` | retry with backoff; the rest of the app still works |
| Body too big | `413` | shrink or split (for files, `prepare_upload` catches this earlier) |
| Wrong message type for the path | `400` | a client bug — you encoded the wrong message |
| Partial list | `200`, `success: true`, `partial: true` | render the rows, show that decorations are missing |
| Socket closed right after connecting | `ClientAuthRsp.success: false`, then close | bad/expired session, or evicted by a newer login |

---

## Not available yet

Documented so you do not design around something that is not there:

- **No TLS.** Plain HTTP and plain WebSocket; the session id crosses the network in the
  clear. Terminate TLS in front of the gateway before any real deployment.
- **No multi-device.** One WebSocket per user; a second login evicts the first session
  and a second socket closes the first socket.
- **No offline event queue.** Pushes for a disconnected user are dropped; two of the five
  event kinds have no pull counterpart to resync from (above).
- **No rate limiting.** The gateway is the only place per-client limiting could live, and
  none is implemented.
- **No server-side push acknowledgement, ordering guarantee, or read receipts.**
- **No `/health` endpoint** for a load balancer, and no structured access log.
- **No horizontal scaling of the gateway.** It holds the connection table in process
  memory, so a notification can only be delivered by the instance holding that socket.
  Assume exactly one gateway.
- **No captcha** on registration or login (`get_random_verify_code` does not exist).
- **No dedicated "get friend profile" route** — a friend's profile is a profile; use
  `/service/user/get_user_info`.

---

## See also

| | |
| --- | --- |
| [`proto/gateway.proto`](../proto/gateway.proto) | canonical route table + the WebSocket handshake messages |
| [`proto/notify.proto`](../proto/notify.proto) | canonical push contract |
| [`proto/`](../proto/) | all request/response messages |
| [`README.md`](../README.md) | what each service owns and why |
| [`deploy/README.md`](../deploy/README.md) | running the whole backend locally (`docker compose up`) |
| [`gateway/test/gateway_client.cc`](../gateway/test/gateway_client.cc) | a working client that knows only the gateway's address — 13 end-to-end cases covering login, friends, messages, files and the socket |
