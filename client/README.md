# client — the client side of the myim protocol

A Qt 6 / C++17 library that speaks the [`myim/`](../myim/) gateway's client-facing
contract, plus two console programs that exercise it. No GUI: the interesting parts of
a chat client are not visual, and they are easier to see and to verify without a window
in the way.

Everything here was written against [`myim/docs/frontend-api.md`](../myim/docs/frontend-api.md)
and verified against a running deployment.

## What is in it

| | |
| --- | --- |
| [`network/netclient.h`](network/netclient.h) | The protocol client: 30 protobuf-over-HTTP routes, the WebSocket push channel, bearer sessions, keyset paging, two-step upload, per-route retry policy |
| [`model/data.h`](model/data.h) | The wire types translated into something the app can hold |
| [`model/datacenter.h`](model/datacenter.h) | Client-side state: profile, friends, sessions, messages, and the caches that keep them cheap |
| [`pcmconvert.h`](pcmconvert.h) | Raw PCM resampling / channel mixing / sample-format conversion for voice messages |
| [`demo/main.cpp`](demo/main.cpp) | Console program: log in, list friends and sessions, open the push socket, optionally send a message |
| [`demo/pcm_test.cpp`](demo/pcm_test.cpp) | Numeric test for the conversion, needing no server and no audio hardware |

## Build

Needs **Qt 6.8+** (Widgets, Network, WebSockets, Protobuf, Multimedia) and **`protoc`
on `PATH`** — Qt's `qt_add_protobuf` drives an external protoc, and `qtprotobufgen` is
only a plugin for it. Grab one from
[protobuf releases](https://github.com/protocolbuffers/protobuf/releases); if it is
missing, CMake says so directly instead of failing somewhere unactionable.

```bash
cmake -S client -B build -DCMAKE_PREFIX_PATH=<your Qt>
cmake --build build
ctest --test-dir build          # runs the PCM conversion test
```

```bash
./build/chat_demo 192.168.1.64 alice hunter2
```

⚠️ It has to be built inside this repository. The `.proto` files are read from
`../myim/proto/` rather than copied here: `gateway.proto` is the route table and
`notify.proto` is the push contract, so client and server must read the same file. A
copy drifts — the server renumbers a field, the copy does not follow, everything still
compiles, and the only symptom is wrong data on the wire.

## Things about this protocol that cost time to learn

None of these are guessable from the message definitions, and each one fails quietly.

**Page size means different things to different services.** `friend` (friends,
sessions, applies, members) caps at **50** and *refuses* anything larger with
`invalid page size`; `message` (recent, history, search) caps at **100** and silently
*clamps*. Sending 100 everywhere leaves all four friend-service lists empty with no
obvious cause. See `FRIEND_PAGE_SIZE` / `MSG_PAGE_SIZE`.

**The only end-of-list signal is `next_cursor` being absent.** An empty page is not the
end, and a full page does not mean there is more.

**The HTTP status and the body's `success` answer different questions.** A wrong
password, an existing friendship and an unknown user are all `200` with
`success: false`. And `400/401/413/503` still carry the route's response message, so
the body must be decoded rather than discarded because `QNetworkReply::error()` was
non-zero.

**A live push carries less than the same message read back.** `CHAT_MESSAGE` holds only
`sender.user_id` — no nickname, no avatar — because the transmit service has no
user-service channel, while `get_recent` hydrates profiles on the read path. A client
that renders pushes directly shows a blank name and a default avatar for live messages
while history looks correct, which reads like an avatar bug and is not one. The fix is
`DataCenter::completeUserInfo()`: resolve the id locally, fill only empty fields, and
for an unresolvable group sender fetch that session's member list once.

**The sender gets no push for their own message.** The gateway drops you from the
recipient list, so a sent message is rendered from the `new_message` response.

**Two ids must stay stable across retries.** `client_msg_id` for a send, and the
`file_id` from `prepare_upload` for an upload. Both exist because a side effect plus a
lost response is the one case that cannot be made to disappear; regenerating either one
turns a retry into a second message or a second file.

**Pushes are best-effort.** An event delivered while you are offline is dropped
silently and permanently, so every reconnect re-pulls (`resyncAfterReconnect`). Two of
the five event kinds have no pull counterpart at all.

**`partial: true` is not an error.** It means the rows arrived but their decorations
did not. Render them and say something is missing. It also disambiguates a session with
no last message: genuinely empty, or a preview the backend could not fetch.

**Voice is always 16 kHz mono Int16.** `SpeechMessage` carries no sample rate, so a
receiving client cannot discover it — every client has to agree on one value, and the
recording side resamples. That is what `pcmconvert.h` is for; a common Realtek
microphone only offers 48000 Hz stereo Float.

## Attribution

The networking, model and audio-conversion code here is written for this backend. It
started from a course project's client, but that client targeted a different contract
(session id in the body rather than a bearer header, second-resolution timestamps,
file bytes inline in messages, a `message_type` field instead of a oneof, friend
requests settled by user id rather than `event_id`, no pagination), so all of it was
rewritten. The GUI layer of that course project is not part of this repository.
