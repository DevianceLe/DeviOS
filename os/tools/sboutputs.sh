#!/bin/sh
# tools/sboutputs.sh OUT REPO=DISK... -- write a self-build outputs list
# (one line per file, "<repo path> <size>
# <sha256> <disk path>", disk path "-" for a file the disk does not get).
# Used by `make selfbuild-bootstrap`.
set -e
out=$1; shift
mkdir -p "$(dirname "$out")"
: > "$out.tmp"
for p in "$@"; do
    rel=${p%%=*}; disk=${p#*=}
    if [ ! -f "$rel" ]; then echo "sboutputs: $rel is missing" >&2; rm -f "$out.tmp"; exit 1; fi
    echo "$rel $(stat -c %s "$rel") $(sha256sum "$rel" | cut -d' ' -f1) $disk" >> "$out.tmp"
done
mv "$out.tmp" "$out"
