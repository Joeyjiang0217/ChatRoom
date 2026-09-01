#!/bin/bash
# Create one symlink per entry in lib-aliases.txt, run once at image build time.
#
# An alias exists when a library asks for a name that no runtime package
# installs -- libcpr.so.1 was built against the unversioned `libcurl.so`, which
# only ever came from the -dev package, while the runtime package installs
# libcurl.so.4. scripts/stage.sh finds these by walking DT_NEEDED and writes
# "<asked-for name> <actual SONAME>" per line.
#
# ⚠️ Two traps, both of which produce the identical "cannot open shared object
# file" error with the file apparently sitting right there:
#
#   The link target must be ABSOLUTE. A link at /im/lib/libcurl.so pointing at
#   the bare string "libcurl.so.4" resolves relative to /im/lib, and the real
#   library is in /lib/x86_64-linux-gnu. It dangles.
#
#   ldconfig cannot help, because its cache is keyed by SONAME: it opens
#   /im/lib/libcurl.so, reads libcurl.so.4 out of it, and files the entry under
#   that name. The alias is unrepresentable in the cache. Only a directory
#   search by file name finds it, which is why the image also sets
#   LD_LIBRARY_PATH=/im/lib.
set -euo pipefail

manifest=${1:-/im/lib-aliases.txt}
[[ -s $manifest ]] || { echo "no library aliases needed"; exit 0; }

# ⚠️ Read the cache ONCE into a variable rather than piping `ldconfig -p` into
# awk per alias. awk with an early `exit` closes the pipe while ldconfig is
# still writing, ldconfig dies of SIGPIPE, and under `set -o pipefail` that is
# a failed command -- so the image build stops with exit code 141 and no
# message at all about aliases.
cache=$(ldconfig -p)

while read -r name target; do
    [[ -n ${name:-} ]] || continue
    path=$(awk -v n="$target" '$1 == n { print $NF; exit }' <<< "$cache")
    if [[ -z $path ]]; then
        echo "alias $name -> $target: $target is not in this image" >&2
        exit 1
    fi
    ln -sfn "$path" "/im/lib/$name"
    echo "alias $name -> $path"
done < "$manifest"
