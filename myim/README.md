# myim — File Storage Microservice

A from-scratch C++17 microservice that stores and retrieves binary blobs for an
instant-messaging backend. Built on brpc + protobuf for RPC, etcd for service
registration and discovery, spdlog for logging and gflags for configuration.

## What it does

Four RPCs, single and batch variants of upload and download:

| RPC | Purpose |
| --- | --- |
| `PutSingleFile` | store one blob, return a server-generated `file_id` |
| `PutMultiFile`  | store many blobs in one round trip |
| `GetSingleFile` | fetch one blob by `file_id` |
| `GetMultiFile`  | fetch many blobs, keyed by `file_id` |

The service is deliberately narrow: it maps `file_id -> bytes` and knows nothing
about users, messages or sessions. Callers own everything else, including the
original filename.

## Design decisions worth calling out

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

**`bytes`, not `string`.** protobuf validates `string` fields as UTF-8, which
would corrupt or reject arbitrary binary content.

**Container choice mirrors caller knowledge.** Batch download returns
`map<file_id, data>` because the caller already holds the ids and can look each
one up in O(1). Batch upload returns `repeated` because no id exists yet, so
results can only correspond by position.

## Layout

```
proto/file.proto          service contract
common/utils.hpp          id generation and validation, binary-safe file I/O
common/logger.hpp         spdlog wrapper with file:line macros
common/etcd.hpp           Registry (provider side) and Discovery (caller side)
common/channel.hpp        channel pool with round-robin client-side balancing
file/source/file_service.hpp   the four RPC handlers
file/source/file_server.hpp    server plus builder (assembly and validation)
file/source/file_server.cc     entry point
file/test/unit_test.cc         local unit tests, no network
file/test/direct_server.cc     brpc-only server, no service discovery
file/test/direct_client.cc     hardcoded-address client for core-path checks
file/test/file_client.cc       discovery-based gtest integration matrix
```

`file_service.hpp` intentionally does not depend on etcd, so the request path can
be exercised without service discovery involved. When something breaks, that
separation immediately narrows down where.

## Build

Requires cmake ≥ 3.16, protoc, brpc, etcd-cpp-apiv3, cpprest, spdlog, gflags,
gtest and leveldb.

```bash
mkdir -p build && cd build
cmake .. && make -j$(nproc)
```

Note: the Ubuntu spdlog package defines `SPDLOG_FMT_EXTERNAL`, so builds must
link `libfmt`; this is already handled in `CMakeLists.txt`.

## Run

Requires a reachable etcd (default `http://127.0.0.1:2379`).

```bash
./file_server --listen_port=10002 --storage_path=./data/
```

Multiple instances register independently and callers balance across them:

```bash
./file_server --listen_port=10003 --storage_path=./data/ \
              --instance_name=/file_service/instance-2 \
              --access_host=127.0.0.1:10003
```

Note that instances must share storage for this to be correct — see Limitations.

## Test

```bash
./unit_test                                   # local, no network needed
./direct_server --port=10005 & ./direct_client --server=127.0.0.1:10005
./file_client --storage_path=./data/           # discovery + full matrix
```

The integration matrix covers byte-exact round trips over binary payloads
containing NUL bytes, `request_id` echoing, rejection of caller-declared sizes,
batch map lookups, empty batches, seven path-traversal payloads, unknown ids,
empty content, the size cap, batch rollback verified by counting files on disk,
a 9MB near-limit transfer, and 80 concurrent uploads checked for id collisions.

No test shares state with another: each uploads what it needs and reads it back,
so any case can run alone or in any order under `--gtest_filter`.

## Limitations

- **Storage is node-local.** Two instances with separate storage directories will
  fail to serve each other's files. Horizontal scaling requires shared storage
  or an object store behind the service.
- **Writes are not idempotent.** A client retry after a timeout stores a second
  copy. Deduplicating would mean treating `request_id` as an idempotency key.
- **No content deduplication, no resumable uploads**, and a fixed 10MB cap.
