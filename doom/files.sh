#!/bin/sh
# files.sh OUTDIR DV-DOOM DOOM1.WAD -- the Doom add-on's files, for mkimg.py
set -e; here=$(dirname "$0"); o=$1; mkdir -p "$o/usr/bin" "$o/usr/share/games/doom" "$o/usr/share/applications"
cp "$2" "$o/usr/bin/dv-doom"; chmod 755 "$o/usr/bin/dv-doom"; cp "$3" "$o/usr/share/games/doom/doom1.wad"; cp "$here/doom.desktop" "$o/usr/share/applications/"
for n in 48 128; do d="$o/usr/share/icons/hicolor/${n}x$n/apps"; mkdir -p "$d"; cp "$here/doom-$n.png" "$d/doom.png"; done
