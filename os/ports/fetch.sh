#!/bin/bash
# fetch.sh -- downloads the sources of the ported programs (musl, zlib, Python, git, bash) into ports/dl/, from the
# addresses in ports/sources.txt, and checks the SHA-256 of each.  Only DeviOS's own build (build.dv) uses them.
set -eu
cd "$(dirname "$0")"; mkdir -p dl
while read -r file sum size url; do
    case $file in ''|\#*) continue;; esac
    if [ ! -f "dl/$file" ] || ! echo "$sum  dl/$file" | sha256sum -c --quiet - 2>/dev/null; then
        echo "$url"; curl -fL --proto '=https' -o "dl/$file.part" "$url"
        echo "$sum  dl/$file.part" | sha256sum -c --quiet - || { echo "$file is not the file it should be" >&2; rm -f "dl/$file.part"; exit 1; }
        mv "dl/$file.part" "dl/$file"
    fi
done < sources.txt
echo "all there"
