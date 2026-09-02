#!/usr/bin/env bash
# Bring the whole system up from a built tree, in the order the pieces need.
#
#     deploy/scripts/up.sh              # generate, stage, build, start
#     deploy/scripts/up.sh --no-build   # just restart what is already built
#
# There is no wrapper script inside the containers waiting on ports: start
# order is expressed as compose health checks, so this only has to get the
# inputs right and then hand over.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$here"
docker="docker"
sudo -n true 2>/dev/null && ! id -nG | grep -qw docker && docker="sudo -n docker"

build=1
[[ ${1:-} == --no-build ]] && build=0

# ⚠️ Host setting, not a container one, and Elasticsearch will not start
# without it: it memory-maps a lot of files and the default limit is far below
# what it asks for. The courseware never mentions it.
want=262144
have=$(sysctl -n vm.max_map_count)
if (( have < want )); then
    echo "## raising vm.max_map_count from $have to $want (Elasticsearch needs it)"
    sudo -n sysctl -w vm.max_map_count=$want >/dev/null
fi

echo "## 1/4  configs and credentials"
./scripts/make-conf.sh

echo "## 2/4  schema"
./scripts/make-sql.sh

if (( build )); then
    echo "## 3/4  staging binaries and building images"
    ./scripts/stage.sh
    $docker build -t myim-runtime:22.04 -f Dockerfile.runtime . >/dev/null
    $docker compose build
else
    echo "## 3/4  skipped (--no-build)"
fi

echo "## 4/4  starting"
$docker compose up -d --wait --wait-timeout 300

echo
$docker compose ps --format '{{.Service}}\t{{.Status}}' | sort
echo
echo "gateway:  http://127.0.0.1:9000   ws://127.0.0.1:9001"
echo "registry: $docker compose exec etcd etcdctl get --prefix /service"
