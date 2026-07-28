# myim — a C++17 microservice backend for an instant messenger

Written from scratch on brpc + protobuf for RPC, etcd for service registration
and discovery, spdlog for logging and gflags for configuration. Each service is
an independent process that registers itself and is reached only through
discovery — no caller anywhere contains a hardcoded address.

| Service | Port | What it does | State |
| --- | --- | --- | --- |
| [`file/`](file/) | 10002 | stores and retrieves binary blobs by server-minted id | on-disk |
| [`speech/`](speech/) | 10001 | converts an utterance to text via a third-party ASR API | **none** |

The two make an instructive pair: one owns data and cannot be scaled by simply
adding processes; the other owns nothing, yet cannot be scaled by adding
processes either — because its ceiling is a quota that lives upstream.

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

## Layout

```
proto/                    service contracts
common/utils.hpp          id generation and validation, binary-safe file I/O
common/logger.hpp         spdlog wrapper with file:line macros
common/etcd.hpp           Registry (provider side) and Discovery (caller side)
common/channel.hpp        channel pool with round-robin client-side balancing
third/aip-cpp-sdk/        vendored third-party SDK (not my code)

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
```

Both services keep their handler layer free of etcd, so the request path can be
exercised without service discovery involved. When something breaks, that
separation immediately narrows down where.

## Build

Requires cmake ≥ 3.16, protoc, brpc, etcd-cpp-apiv3, cpprest, spdlog, gflags,
gtest, leveldb, libcurl and jsoncpp.

```bash
cmake -S . -B build && cmake --build build -j$(nproc)
```

Notes: the Ubuntu spdlog package defines `SPDLOG_FMT_EXTERNAL`, so builds must
link `libfmt`; curl and jsoncpp are resolved through their CMake package configs
rather than hardcoded library paths. Both are handled in `CMakeLists.txt`.

## Run

Requires a reachable etcd (default `http://127.0.0.1:2379`).

```bash
./build/file_server   --listen_port=10002 --storage_path=./data/
./build/speech_server --listen_port=10001 --secret_file=./secret.txt
```

`secret.txt` holds three lines — app id, api key, secret key — and is
git-ignored. Credentials never appear in source or in a committed config, and
the server verifies them at startup: wrong keys abort the process instead of
surfacing on someone's first request.

Multiple instances register independently and callers balance across them:

```bash
./build/file_server --listen_port=10003 --storage_path=./data/ \
                    --instance_name=/file_service/instance-2 \
                    --access_host=127.0.0.1:10003
```

⚠️ For `file`, instances must share storage — see Limitations. For `speech`, the
throttle is **per process**, so N instances multiply the effective upstream
concurrency by N; divide `--max_inflight` and `--max_qps` accordingly.

## Test

Three tiers per service, plus one manual smoke test.

```bash
# tier 1 — local, no network at all
./build/file_unit_test
./build/speech_unit_test

# tier 2 — real RPC, no service discovery (speech uses a fake upstream)
./build/file_direct_server &  ./build/file_direct_client
./build/speech_direct_server --max_inflight=2 --fake_latency_ms=200 &
./build/speech_direct_client

# tier 3 — service discovery + full matrix
./build/file_client --storage_path=./data/
./build/speech_direct_server --with_etcd --listen_port=10001 \
      --access_host=127.0.0.1:10001 --instance_name=/speech_service/instance-1 \
      --max_inflight=2 --fake_latency_ms=150 &
./build/speech_client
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
under `--gtest_filter`.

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
