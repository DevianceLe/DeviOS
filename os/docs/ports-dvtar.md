# dvtar: DeviOS's own tar, gzip and xz

`dvtar` unpacks and packs tar archives, also gzip- and xz-compressed ones, and checks their SHA-256 first. DeviOS's build uses it to unpack
the upstream tarballs of the ports ([ports.md](ports.md)), so that no outside tool is needed. It is written from the format specifications,
with no code taken from elsewhere. You can use it in a terminal like any other command; this page is its manual and a short description of
its source.

## Using it

    dvtar -x -f FILE [-C DIR] [--sha256 HEX] [--strip-components N] [-v]     unpack
    dvtar -t -f FILE [--sha256 HEX] [-v]                                      list
    dvtar --sha256 HEX -f FILE                                                only check the SHA-256
    dvtar -c -f OUT.tar [-C DIR] [-v] PATH...                                 pack (ustar)

```bash
dvtar -x -f Python-3.15.3.tar.xz -C build/ports --sha256 <the sum from ports/sources.txt>
dvtar -t -v -f backup.tar.gz
dvtar -c -f notes.tar -C ~ Notes
```

- `FILE` may be `-` for the standard input, except with `--sha256`.
- Old-style first arguments (`xvf`, `-xJf`) work; `z`, `J` and `a` are accepted and ignored. What kind of input it is always comes from its
  first bytes: gzip, xz or plain tar.
- **With `--sha256`, nothing is written unless the sum matches.** A mismatch exits with 2 before anything happens; even `-C DIR` is not made.
- Any other error prints one line, `dvtar: FILE: ...`, and exits with 1.

## What it reads and writes

| Format | What is covered |
|---|---|
| gzip | the full header (extra field, name, comment, header CRC), CRC32 and size per member, several members one after another, trailing zeros. Inflate does stored, fixed and dynamic blocks; broken codes and distances before the start are errors |
| xz | stream header and footer, block headers and the index (both checked), padding, several streams; the checks none, CRC32, CRC64 and SHA-256, all verified; LZMA2 over an LZMA decoder with dictionaries up to 1536 MiB; the filters LZMA2, delta and x86 BCJ, also chained |
| tar | ustar (with the prefix field), GNU (long names), pax `x` records (path, link path, size, mtime; `g` is ignored), v7, base-256 numbers, signed and unsigned header checksums |
| writing | ustar, with pax records for long names and big files |

When it unpacks:

- Directories and files get their mode and modification time.
- Absolute paths, `..` parts and unsafe hard-link targets are refused (exit 1).
- Files are created exclusively; an existing file is removed first, so a symbolic link already in the folder is never followed.
- Symbolic links are made last, so nothing is ever written through a link from the archive itself.
- A hard or symbolic link that the file system refuses becomes a copy of its target.
- Devices and FIFOs are skipped with a note.

## How it is built

| File | What it has |
|---|---|
| `ports/tools/dvtar.c` | the command line, the tar reader and writer |
| `ports/tools/dv_gz.c` | inflate and gzip |
| `ports/tools/dv_xz.c` | the xz container, LZMA2 and LZMA, the delta and x86 BCJ filters |
| `ports/tools/dv_hash.c` | CRC32, CRC64, SHA-256 |
| `ports/tools/dvtar.h` | what they share |
| `ports/tools/rt_host.c` | the runtime over the C library, for the PC build |

dvtar is a toolchain program like `as` and `ld`: it is written against `compiler/rt.h` alone, and in DeviOS `compiler/runtime.c` gives it the
system calls (files, directories, links, `lstat`, modification times, directory listing). It keeps to the plain part of the dialect (no
floating point, no VLAs), so that an older compiler can build it.

```bash
make ports/tools/dvtar.bin      # the DeviOS program, /usr/bin/dvtar
make ports/tools/dvtar-host     # the same source on the PC, over the C library
```

In DeviOS, `build.dv` builds it twice with the other tools ([selfbuild.md](selfbuild.md)) and installs it as `/usr/bin/dvtar`. Its source
list is sorted, so `make` and `dvmake` link the objects in the same order.

## Limits

- No bzip2, zstd or the old `.lzma` format (a clear "not supported" error).
- No GNU sparse or multi-volume entries (refused).
- Only the x86 BCJ filter; the ARM, ARM64, PowerPC, IA-64, SPARC and RISC-V ones are refused.
- A symbolic link's own modification time is not set.
- Compiled by DeviOS's compiler, LZMA is slower than a gcc `-O2` build, which is fine for the sizes of the ports.
