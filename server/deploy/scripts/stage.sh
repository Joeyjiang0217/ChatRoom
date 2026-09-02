#!/usr/bin/env bash
# Collect everything a service image needs into deploy/stage/<service>/.
#
# The image is a RUNTIME environment, not a build environment: it holds the
# binary and the shared objects that binary opens, and nothing else. Which is
# why this script exists at all -- the alternative is an image with a compiler,
# brpc, protobuf and ODB in it, roughly a gigabyte to ship a 100 MB executable.
#
# ★★ It walks DT_NEEDED itself instead of parsing `ldd`, and that is not
# fastidiousness. `ldd` lists loaded OBJECTS, deduplicated by file; a dependency
# graph names LIBRARIES, and two names can be one file. libcpr.so.1 asks for
# `libcurl.so` -- the unversioned development symlink, because whoever built it
# linked it that way -- while everything else asks for `libcurl.so.4`. Both
# resolve to libcurl.so.4.7.0 on this machine, so ldd reports the file once,
# under the versioned name, and the unversioned name never appears in its
# output at all. Copy what ldd printed into a container and two of the seven
# services die at startup with
#
#     error while loading shared libraries: libcurl.so: cannot open shared
#     object file
#
# because the runtime package ships libcurl.so.4 and only the -dev package ever
# shipped the bare libcurl.so. The courseware's recipe is precisely
# `ldd | awk | cp`, so it has this hole; it does not fall in only because it
# copies the -dev symlink along with everything else in one indiscriminate
# sweep of the host's library directory.
#
# ★ Two further differences from that recipe:
#
#   1. Libraries owned by a Debian package are NOT copied. apt installs them in
#      the runtime base image instead (runtime-packages.txt, also generated
#      here). Copying them means writing the host's libc, libssl and libstdc++
#      over the base image's own, which works exactly as long as host and image
#      are the same Ubuntu release and fails confusingly afterwards.
#
#   2. What IS copied goes to /im/lib, not to /usr/lib/x86_64-linux-gnu, so a
#      private library cannot shadow a system one by accident.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
myim=$(dirname "$here")
build=${BUILD_DIR:-$myim/build}
services="file speech user friend message transmit gateway"

[[ -d $build ]] || { echo "no build directory at $build -- build the project first" >&2; exit 1; }

search_dirs="/lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu /usr/local/lib /lib /usr/lib"

needed_of() { objdump -p "$1" 2>/dev/null | awk '/^ *NEEDED/ { print $2 }'; }
# ⚠️ dpkg records these files under /lib/x86_64-linux-gnu, while readlink -f
# reports /usr/lib/x86_64-linux-gnu, because /lib is a symlink to /usr/lib on
# this release. Asking dpkg about only the resolved path says "no package owns
# libc.so.6" -- and then the loop below cheerfully copies the host's libc into
# the image, which is the one thing this script exists to avoid.
owner_pkg() {
    local c
    for c in "$1" "$2" "${1#/usr}" "${2#/usr}"; do
        [[ -n $c ]] || continue
        dpkg -S "$c" 2>/dev/null | head -1 | cut -d: -f1 && return 0
    done
    return 1
}
soname_of() { objdump -p "$1" 2>/dev/null | awk '/^ *SONAME/ { print $2 }'; }
resolve()   { local n=$1 d; for d in $search_dirs; do [[ -e $d/$n ]] && { echo "$d/$n"; return; }; done; }

packages_tmp=$(mktemp); trap 'rm -f "$packages_tmp"' EXIT
staged=0

for svc in $services; do
    bin=$build/${svc}_server
    [[ -x $bin ]] || { echo "!! missing $bin -- skipping $svc" >&2; continue; }

    dest=$here/stage/$svc
    rm -rf "$dest"; mkdir -p "$dest/bin" "$dest/lib"
    cp -L "$bin" "$dest/bin/"

    # Breadth-first over DT_NEEDED, by NAME. Every distinct name the loader will
    # be asked for gets its own visit, even when two names are one file.
    declare -A seen=(); queue=$(needed_of "$bin")
    copied=0; aliases=""; missing=""

    while [[ -n $queue ]]; do
        next=""
        for name in $queue; do
            [[ -n ${seen[$name]:-} ]] && continue
            seen[$name]=1

            path=$(resolve "$name")
            if [[ -z $path ]]; then missing+=" $name"; continue; fi
            real=$(readlink -f "$path")
            next+=" $(needed_of "$real")"

            if pkg=$(owner_pkg "$real" "$path") && [[ -n $pkg ]]; then
                # The distro provides the file. Record the package that will
                # install it in the image -- of the REAL file, since a -dev
                # package owning the symlink is not what we want installed.
                echo "$pkg" >> "$packages_tmp"
                # ...but if the name we were asked for is not the name that
                # package installs, the image will not have it. This is the
                # libcurl.so case. One symlink, created in /im/lib so nothing
                # under /usr is touched.
                son=$(soname_of "$real")
                [[ -n $son && $son != "$name" ]] && aliases+="$name $son"$'\n'
            else
                # Built from source on this machine, owned by no package, so it
                # has to travel with the binary. Stored under the name that was
                # ASKED for, which is the name the loader will look up.
                cp -L "$real" "$dest/lib/$name"
                copied=$((copied + 1))
            fi
        done
        queue=$next
    done

    printf "%b" "$aliases" | sort -u > "$dest/lib-aliases.txt"
    printf "  %-9s %2d private libs, %d aliases, %s%s\n" \
        "$svc" "$copied" "$(grep -c . "$dest/lib-aliases.txt" || true)" \
        "$(du -sh "$dest" | cut -f1)" \
        "${missing:+  !! UNRESOLVED:$missing}"
    staged=$((staged + 1))
    unset seen
done

# Derived from the same walk, so it cannot drift from what the binaries need.
# ca-certificates is the one addition: the speech and user services call Baidu
# and Alibaba over HTTPS, and a scratch Ubuntu image has no root store -- which
# fails as a certificate error that reads like the vendor's fault.
{ echo "ca-certificates"; sort -u "$packages_tmp"; } > "$here/runtime-packages.txt"
echo "staged $staged services; $(wc -l < "$here/runtime-packages.txt") runtime packages"
