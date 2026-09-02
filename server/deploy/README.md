# Deployment

Twelve containers: five pieces of middleware and seven services. The only ports
on the host are the gateway's **9000** (HTTP) and **9001** (WebSocket) — the two
addresses a client is configured with. Everything else talks over the compose
network by service name.

There are **two ways in**, and they exist for different people.

### If you just want to run it

```bash
docker compose -f docker-compose.published.yml --env-file conf.demo/env up -d --wait
curl -sI http://127.0.0.1:9000/service/user/login   # the gateway is up
```

Nothing is compiled and nothing is configured. It pulls two multi-architecture
images from GHCR and runs **unchanged on x86-64 Linux, arm64 Linux and an Apple
Silicon Mac** — `docker pull` resolves the right architecture and you never say
which you are on.

★ All seven services are **one image**. `ghcr.io/joeyjiang0217/myim:latest`
contains all seven binaries and the schema; the compose file gives each
container the same `image:` and a different `command:`. One tag is the whole
backend. (The second image is Elasticsearch plus the IK Chinese analyser, which
no published Elasticsearch image has.)

The speech service is behind a `--profile speech` because it is the only one
that cannot start without a third-party credential. Everything else works
without it; its route answers 503, which is what the gateway does for any
absent service.

### If you are developing it

```bash
deploy/scripts/up.sh
```

Builds from the binaries in `server/build/`, using your own
`server/<svc>/<svc>.conf` for credentials. Much faster to iterate on, and
**architecture-locked to this machine** — see *Two build paths* below.

---

## What runs

| | image | published | memory cap |
|---|---|---|---|
| `etcd` | `quay.io/coreos/etcd:v3.5.9` | — | 128 MB |
| `mysql` | `mysql:8.0.39` | — | 512 MB |
| `redis` | `redis:7.2-alpine` | — | 128 MB |
| `rabbitmq` | `rabbitmq:3.13-management` | — | 512 MB |
| `elasticsearch` | built, `7.17.21` + analysis-ik | — | 1 GB |
| `file` | built | — | 192 MB |
| `speech` | built | — | 192 MB |
| `transmit` | built | — | 192 MB |
| `user` | built | — | 256 MB |
| `friend` | built | — | 256 MB |
| `message` | built | — | 256 MB |
| `gateway` | built | **9000, 9001** | 256 MB |

Measured idle: ~530 MB total across all twelve.

---

## Four things this does differently, and why

**Nothing but the gateway is published.** Containers reach each other by compose
DNS — `mysql`, `etcd`, `user` — which resolves inside this network and nowhere
else. The consequence worth having: this stack coexists with a natively
installed MySQL, Redis, RabbitMQ and Elasticsearch on the same machine, so
development against those keeps working while this is up. Verified by running
the end-to-end suite against the containers and finding the host database
untouched.

**Start order is a health check, not a port scan.** MySQL opens 3306 while it is
still executing its init scripts, and Elasticsearch answers on 9200 while its
cluster is still red — so a `nc -z` loop reports ready too early. Each
dependency has a real readiness probe and `condition: service_healthy`. That
removes the entrypoint wrapper script and the mounted `nc` binary entirely; the
services' own health checks use bash's `/dev/tcp`, so nothing is added to an
image for them.

**Everything has a memory cap, and Elasticsearch's heap is pinned separately.**
ES 7 sizes its heap at half of *physical* memory, which it reads from the host
and not from the container limit — an unpinned ES on this 8 GB machine asks for
4 GB and gets killed. `mem_limit` is the ceiling; `-Xmx512m` is what stops it
walking into the ceiling.

**Configs are generated, never hand-written.** `scripts/make-conf.sh` takes the
developer's own `server/<svc>/<svc>.conf` — credentials, timeouts, limits, all of
it — and rewrites only the addresses. A limit tuned during development is the
limit that ships, and there is no second copy of a password to drift.

---

## Two build paths, and why both exist

| | `Dockerfile.service` (+ `scripts/stage.sh`) | `Dockerfile.build` |
|---|---|---|
| compiles | on your host | **inside the image** |
| needs | `server/build/*_server` to exist | only the source tree |
| build time | ~1 min | ~40 min cold, ~5 min warm |
| architectures | **only the host's** | any, natively |
| used by | `scripts/up.sh` | `.github/workflows/images.yml` |

★ The first one cannot be made multi-architecture, and this is worth being
precise about: it `COPY`s an ELF binary that was compiled on the host. Running
`buildx --platform linux/arm64` against it produces an image *labelled* arm64
and *filled with* x86-64 binaries, which dies at `exec` with `exec format
error`. **Cross-building an image is not cross-compiling a binary.** The second
one runs the compiler inside the image, so the same command produces both.

Building from source also removed two latent ABI hazards that the host build had
been carrying, and arm64 forced both:

* **One OpenSSL.** The dev machine has a hand-placed `libmysqlclient-21.so`
  (owned by no package, non-standard SONAME) needing OpenSSL 1.1, alongside the
  distro's OpenSSL 3 — two in one process. The image uses the distro
  `libmysqlclient21`, which links OpenSSL 3, and 1.1 disappears. It had to:
  Ubuntu 22.04 arm64 has no `libssl1.1` at all.
* **One jsoncpp.** elasticlient bundles its own cpr and jsoncpp as submodules;
  told `USE_ALL_SYSTEM_LIBS=ON` it uses the distro's 1.9.5, so the 1.8.4 that
  was sitting next to it is gone.

ODB is deliberately **not** built from source: Ubuntu packages the compiler and
runtime at 2.4.0, and 2.4.0 generates all 32 files from `server/odb/*.hxx` without
complaint. That removed the one dependency whose compiler is a GCC plugin.

## Files

| | |
|---|---|
| `docker-compose.yml` | the whole topology, built locally (developer) |
| `docker-compose.published.yml` | the same topology from GHCR images (everyone else) |
| `docker-compose.e2e.yml` | overrides for running `build/gateway_client` against the stack |
| `Dockerfile.build` | the reproducible, multi-arch build: compiles inside the image |
| `conf.demo/` | committed, secret-free configs for the published stack |
| `Dockerfile.runtime` | shared base: the 44 runtime packages, `im` user, `/im` tree |
| `Dockerfile.service` | one file for all seven services |
| `Dockerfile.elasticsearch` | ES plus the IK Chinese analyzer plugin |
| `scripts/up.sh` | generate → stage → build → start |
| `scripts/stage.sh` | walks `DT_NEEDED`, splits apt-provided from private libs |
| `scripts/make-conf.sh` | generates `conf/*.conf` and `.env` |
| `scripts/make-sql.sh` | assembles `sql/10-schema.sql` from ODB output |
| `scripts/make-demo-conf.sh` | derives `conf.demo/` from `conf/` by stripping every secret |
| `collect-runtime.sh` | the same DT_NEEDED walk as `stage.sh`, run inside the build stage |
| `link-aliases.sh` | runs at image build; see the comment in it before touching |

Generated and **not** committed: `conf/`, `.env`, `stage/`, `logs/`,
`secrets/`.

---

## Running the end-to-end suite against it

```bash
docker compose -f docker-compose.yml -f docker-compose.e2e.yml up -d
docker compose stop speech     # one case is about a service being absent
../build/gateway_client        # 13 tests, host-side, over real HTTP + WebSocket
docker compose up -d           # back to production config
```

## Secrets

`.env` and `conf/*.conf` are generated from the developer's local configs and
are gitignored, as those are. The one credential with no config file of its own
is the speech vendor's key, in `secrets/speech/secret.txt`; it is **mounted**,
never `COPY`ed, because a secret written into an image layer stays in that layer
after a later one deletes it.

## Known gaps

Analysed, not done: no TLS anywhere (the gateway speaks HTTP, so session ids
cross the network in clear); one replica of each service, and the gateway cannot
have more than one because it holds the connections; no metrics, no log
shipping, and no `/health` endpoint on the gateway for a load balancer to use;
`restart: unless-stopped` will restart a service that is crash-looping without
anything noticing.

The demo credentials in `conf.demo/` are fixed strings in a public repository.
That is acceptable **only** because `docker-compose.published.yml` publishes no
port but the gateway's, so nothing outside the compose network can reach MySQL
or RabbitMQ. It stops being acceptable the moment someone adds a port mapping.
