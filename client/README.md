# ChatClient

A Qt 6 desktop client for the [`server/`](../server/) microservice backend — protobuf over
HTTP for requests, a WebSocket for everything the server needs to say first.

Thirty routes, five push events, four kinds of message, and a UI that switches between
English and Chinese without a restart.

![sign in](docs/screenshots/02-sign-in.png)

* * *

## What is in here

The interesting part of a chat client is not the window. It is the layer underneath: the
protocol, the state that has to stay consistent while messages arrive unprompted, and the
caches that keep it cheap.

| Layer | What it does | Where |
| --- | --- | --- |
| **Protocol** | 30 protobuf-over-HTTP routes, the push socket, bearer sessions, keyset paging, two-step upload, per-route timeout and retry policy | [`network/netclient.h`](network/netclient.h) |
| **State** | Profile, friends, conversations, messages, plus the file and transcription caches | [`model/datacenter.h`](model/datacenter.h) |
| **Wire types** | The protobuf messages translated into something the widgets can hold | [`model/data.h`](model/data.h) |
| **Audio** | PCM resampling, channel mixing and sample-format conversion for voice messages | [`pcmconvert.h`](pcmconvert.h) |
| **Localisation** | Runtime language switch; Chinese is the source, English is a `.ts` | [`language.h`](language.h), [`i18n/`](i18n/) |
| **UI** | The widget layer: conversation list, message area, dialogs | `*widget.cpp`, `messageshowarea.cpp` |
| **Console programs** | An end-to-end protocol driver and a numeric PCM test, neither of which needs a window | [`demo/`](demo/) |

`chatclient_core` is a **static library with no widgets in it**, so the protocol can be
driven and tested without a GUI at all — which is what [`demo/main.cpp`](demo/main.cpp)
does.

* * *

## Screens

### Signing in

Username and password, or a phone number and an SMS code. Registration takes an optional
nickname; leaving it blank uses the username. The gateway's address is editable from this
screen, so one binary can point at a local deployment or a remote one.

| Sign in | Register |
| --- | --- |
| ![sign in](docs/screenshots/02-sign-in.png) | ![register](docs/screenshots/01-register.png) |

| By phone | Register by phone |
| --- | --- |
| ![phone sign in](docs/screenshots/05-phone-sign-in.png) | ![phone register](docs/screenshots/06-phone-register.png) |

### Profile

Nickname, signature, avatar and bound phone number. Each row edits in place: the pencil
turns the label into a field and itself into a submit button.

| My profile | Editing a field |
| --- | --- |
| ![profile](docs/screenshots/03-profile.png) | ![profile edit](docs/screenshots/04-profile-edit.png) |

### Friends

Search by nickname, phone or user id, send a request, and handle the ones that arrive.
Requests that came in while you were offline are waiting in the third tab.

| Search and apply | Requests waiting |
| --- | --- |
| ![user search](docs/screenshots/07-user-search.png) | ![friend requests](docs/screenshots/09-friend-requests.png) |

| Sending a request | Friend list |
| --- | --- |
| ![friend request](docs/screenshots/08-friend-request.png) | ![friend list](docs/screenshots/20-friend-list.png) |

Accepting a request is what creates the conversation — the backend does it in one
transaction, so there is never a friendship without a conversation to use it in.

### Conversations

The list shows every conversation with its last message as a preview and an unread count.
Opening one loads the most recent messages; the rest pages in on demand.

| Conversation list | Recent messages |
| --- | --- |
| ![session list](docs/screenshots/11-session-list.png) | ![recent messages](docs/screenshots/14-recent-messages.png) |

Groups need at least three people. Picking members from the friend list creates the
conversation and pushes everyone in it a notification.

| Choosing members | Group conversation |
| --- | --- |
| ![create group](docs/screenshots/18-create-group.png) | ![group chat](docs/screenshots/19-group-chat.png) |

### Messages

Four kinds: text, image, file and voice. Attachments are uploaded to the file service
first and the message carries only the resulting id, which is why a page of image messages
costs kilobytes rather than megabytes.

![message types](docs/screenshots/12-message-types.png)

Enter sends and Ctrl+Enter starts a new line — with the IME's composition state respected,
so committing a candidate never sends the message half-typed.

| Saving a received file | Voice → text |
| --- | --- |
| ![file download](docs/screenshots/16-file-download.png) | ![speech to text](docs/screenshots/17-speech-to-text.png) |

A voice bubble shows its duration and a wave icon. Right-clicking offers **Convert to
text**; the transcript appears in its own box under the bubble and is **cached locally**,
so asking twice does not spend the recognition quota twice.

### History and search

Two ways to look backwards: a time range, and a keyword. Keyword search is served by
Elasticsearch on the backend, so it is a real full-text search rather than a `LIKE` scan.

| By time range | By keyword |
| --- | --- |
| ![history by time](docs/screenshots/13-history-by-time.png) | ![keyword search](docs/screenshots/15-keyword-search.png) |

### Language

The whole UI switches between English and Chinese at runtime, from the button at the
bottom of the rail. The choice is remembered, so it survives a restart.

![chinese ui](docs/screenshots/21-language-zh.png)

* * *

## Features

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

## Tech stack

| | |
| --- | --- |
| **Language** | C++17 |
| **UI** | Qt 6.8 Widgets |
| **Transport** | Qt Network (HTTP), Qt WebSockets (push) |
| **Serialisation** | QtProtobuf, generated from [`server/proto/`](../server/proto/) at build time |
| **Audio** | Qt Multimedia — `QAudioSource` capture, `QAudioSink` playback, conversion in [`pcmconvert.h`](pcmconvert.h) |
| **Localisation** | Qt Linguist (`lupdate` / `lrelease`); the `.qm` is compiled into the binary as a resource |
| **Build** | CMake 3.16+, `qt_add_protobuf`, `qt_add_lrelease` |
| **Tests** | CTest — a numeric PCM test needing no server and no audio hardware |

⚠️ The `.proto` files are read **straight out of `../server/proto/`** rather than copied
here. `gateway.proto` is the route table and `notify.proto` is the push contract, so the
client and the server have to be reading the same file. A copy drifts: the server
renumbers a field, the copy does not follow, everything still compiles, and the only
symptom is wrong data on the wire.

* * *

## Architecture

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

## Getting started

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

## Things about this protocol that cost time to learn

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

## Attribution

The networking, model, audio-conversion and localisation code is written for this backend.
It started from a course project's client, but that client targeted a different contract —
session id in the body rather than a bearer header, second-resolution timestamps, file
bytes inline in messages, a `message_type` field instead of a oneof, friend requests
settled by user id rather than `event_id`, no pagination — so all of it was rewritten.

The widget layer follows that project's layout, changed where the two backends disagree:
the image captcha is gone (the route does not exist here), registration gained a nickname
field, the session moved into an HTTP header, and HTTP status codes now carry the class of
failure. It is included here so the repository builds and runs as one piece.
