#!/bin/bash
# Split the built binaries' dependencies into "apt installs it" and "must be
# copied", and write both answers out for the runtime stage to consume.
#
# ★ This is the same walk as scripts/stage.sh, deliberately -- see the long
# comment there for why it is a DT_NEEDED walk by NAME and not `ldd`. The
# difference is where it runs: stage.sh runs on the developer's host and is
# therefore locked to that host's architecture, while this runs INSIDE the build
# stage, where dpkg and the binaries agree about the architecture by
# construction. That is the whole reason a multi-arch image is possible at all.
set -euo pipefail

out=${1:-/out}
mkdir -p "$out/bin" "$out/lib"

search_dirs="/lib/$(gcc -dumpmachine) /usr/lib/$(gcc -dumpmachine) /usr/local/lib /lib /usr/lib"
needed_of() { objdump -p "$1" 2>/dev/null | awk '/^ *NEEDED/ { print $2 }'; }
soname_of() { objdump -p "$1" 2>/dev/null | awk '/^ *SONAME/ { print $2 }'; }
resolve()   { local n=$1 d; for d in $search_dirs; do [[ -e $d/$n ]] && { echo "$d/$n"; return; }; done; }
# dpkg records /lib/<triplet>/... while readlink -f reports /usr/lib/<triplet>/...
# because /lib is a symlink to /usr/lib. Asking about only one form answers "no
# package owns libc.so.6" and the loop below then copies libc into the image.
owner_pkg() {
    local c
    for c in "$1" "$2" "${1#/usr}" "${2#/usr}"; do
        [[ -n $c ]] || continue
        dpkg -S "$c" 2>/dev/null | head -1 | cut -d: -f1 && return 0
    done
    return 1
}

packages=$(mktemp); aliases=$(mktemp)
declare -A seen=()
queue=""
for bin in "${@:2}"; do
    cp -L "$bin" "$out/bin/"
    queue+=" $(needed_of "$bin")"
done

while [[ -n ${queue// } ]]; do
    next=""
    for name in $queue; do
        [[ -n ${seen[$name]:-} ]] && continue
        seen[$name]=1
        path=$(resolve "$name") || true
        [[ -n ${path:-} ]] || { echo "!! unresolved: $name" >&2; continue; }
        real=$(readlink -f "$path")
        next+=" $(needed_of "$real")"
        if pkg=$(owner_pkg "$real" "$path") && [[ -n $pkg ]]; then
            echo "$pkg" >> "$packages"
            son=$(soname_of "$real")
            [[ -n $son && $son != "$name" ]] && echo "$name $son" >> "$aliases"
        else
            cp -L "$real" "$out/lib/$name"
        fi
    done
    queue=$next
done

# ca-certificates: the speech and user services call Baidu and Alibaba over
# HTTPS, and a scratch Ubuntu image has no root store -- which fails as a
# certificate error that reads like the vendor's fault.
{ echo "ca-certificates"; sort -u "$packages"; } > "$out/runtime-packages.txt"
sort -u "$aliases" > "$out/lib-aliases.txt"

echo "runtime packages: $(wc -l < "$out/runtime-packages.txt")"
echo "private libs:     $(ls "$out/lib" | wc -l)"
echo "aliases:          $(grep -c . "$out/lib-aliases.txt" || true)"
