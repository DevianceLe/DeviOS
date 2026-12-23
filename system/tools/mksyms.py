#!/usr/bin/env python3
"""mksyms.py -- the kernel's symbol table (kernel/ksyms_data.c, table v2
"KSY2") and the second link pass.

  mksyms.py --placeholder kernel/ksyms_data.c
      an empty table (the first build links against it)
  mksyms.py --gen kernel/kernel.elf kernel/ksyms_data.c
      the table for every function and data object of kernel.elf
  mksyms.py --postlink --kdir kernel --ld LD --cc CC --cflags "..." --objs "..."
      the Makefile's R3_POSTLINK: runs after the kernel.elf
      link.  Makes the table from that link (pass 1), compiles it, links
      again (pass 2) and checks that no symbol moved and that the table in
      kernel.elf is exactly the one for kernel.elf's own symbols; repeats
      (at most 4 links) until it is.  The table sits in its own section
      .ksyms, which linker.ld puts last in .data (.bss is at a fixed
      address), so its size moves nothing but __image_end.
      While kernel/desktop.o calls net_poll() but not kloop_step() (the
      desktop.o with net_poll/ps2_idle renamed to debug_bridge_poll/
      debug_bridge_idle (kernel/debug.c), so the main loop runs kloop.
  mksyms.py --dump kernel/kernel.elf
      print the function view decoded from the table linked into kernel.elf
      (address, size, name: what backtraces use), one line per function
  mksyms.py --dump kernel/kernel.elf --all
      print every v2 entry in key order: kind (F function / O object, G
      global / L local, A ambiguous), address, size, key

Format and rules: see the top of kernel/ksyms.c.  dvmake's `ksyms` built-in
compares them.  The table must stay <= 1 MiB (LIMIT).
"""
import argparse
import os
import shlex
import struct
import subprocess
import sys

BASE = 0x100000
MAGIC = 0x3259534B             # "KSY2"
HDR = 64
LIMIT = 1024 * 1024
MAXKEY = 255
K_FUNC, K_OBJ, K_LOCAL, K_AMBIG = 1, 2, 4, 8
BLOB = b"ksyms_blob"
BRIDGE = (("net_poll", "debug_bridge_poll"), ("ps2_idle", "debug_bridge_idle"))

# ------------------------------------------------------------------ the ELF
class Elf:
    """the section headers and the symbol table of an ELF64 file"""

    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = d = f.read()
        if d[:4] != b"\x7fELF" or d[4] != 2 or d[5] != 1:
            raise SystemExit("mksyms: %s is not a little-endian ELF64 file" % path)
        shoff, = struct.unpack_from("<Q", d, 40)
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", d, 58)
        self.secs = []
        for i in range(shnum):
            name, typ, flags, addr, off, size, link = struct.unpack_from("<IIQQQQI", d, shoff + i * shentsize)
            self.secs.append([name, typ, flags, addr, off, size, link])
        stroff = self.secs[shstrndx][4]
        for s in self.secs:
            s[0] = self.cstr(stroff + s[0])
        self.syms = []
        for s in self.secs:
            if s[1] == 2:                                   # SHT_SYMTAB
                strs = self.secs[s[6]][4]
                for k in range(s[5] // 24):
                    nm, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", d, s[4] + k * 24)
                    self.syms.append((self.cstr(strs + nm), info, shndx, value, size))
                break

    def cstr(self, off):
        return self.data[off:self.data.index(b"\0", off)]

    def section(self, name):
        for i, s in enumerate(self.secs):
            if s[0] == name:
                return i
        return 0

class Sym:
    __slots__ = ("idx", "key", "plain", "addr", "esize", "size", "shndx", "kind", "score")

def symbols(e):
    """every named symbol of an allocated section: functions are the ones in
    .text, the rest are objects; a local's key is "<file>:<name>" with the
    file from the STT_FILE symbol before it"""
    text = e.section(b".text")
    out = []
    cur = b""
    for idx, (name, info, shndx, value, size) in enumerate(e.syms):
        typ, bind = info & 15, info >> 4
        if idx == 0:
            continue
        if typ == 4:                                        # STT_FILE
            cur = name.rsplit(b"/", 1)[-1]
            continue
        if typ > 2 or not name or shndx == 0 or shndx >= 0xFF00 or shndx >= len(e.secs):
            continue
        if not e.secs[shndx][2] & 2:                        # SHF_ALLOC
            continue
        s = Sym()
        s.idx, s.addr, s.esize, s.shndx, s.size = idx, value, size, shndx, 0
        s.kind = K_FUNC if shndx == text else K_OBJ
        if bind == 0:
            s.kind |= K_LOCAL
            key = cur + b":" + name if cur else name
        else:
            key = name
        s.key = key[:MAXKEY]
        s.plain = s.key.split(b":", 1)[1] if (s.kind & K_LOCAL) and b":" in s.key else s.key
        s.score = (4 if bind else 0) + (0 if b"." in s.plain else 2) + (1 if size else 0)
        out.append(s)
    return out

def best_per_address(rows):
    """rows sorted by (addr, plain, idx): the best of each address (the
    global, dot-free, sized name; the first of equals)"""
    best = []
    for s in rows:
        if best and best[-1].addr == s.addr:
            if s.score > best[-1].score:
                best[-1] = s
        else:
            best.append(s)
    return best

def layout(e, blob_len=None):
    """(syms in key order, the address index as key indices, nfunc); with
    blob_len, as if ksyms_blob were blob_len bytes long"""
    text = e.section(b".text")
    if not text:
        raise SystemExit("mksyms: no .text section")
    t0 = e.secs[text][3]
    t1 = t0 + e.secs[text][5]
    secend = {i: s[3] + s[5] for i, s in enumerate(e.secs)}
    syms = symbols(e)
    # the table describes the image it is linked into: ksyms_blob's size is
    # this table's length, and what follows it in its section moves with it
    blob = [s for s in syms if s.key == BLOB and not s.kind & K_LOCAL]
    if blob_len is not None and blob:
        blob, length = blob[0], blob_len
        end = blob.addr + blob.esize
        for s in syms:
            if s.shndx == blob.shndx and s.addr >= end and s is not blob:
                s.addr += length - blob.esize
        secend[blob.shndx] += length - blob.esize
        blob.esize = length
    order = lambda s: (s.addr, s.plain, s.idx)
    # functions: one per address in .text, sized as before (no size, or one
    # past the next function + 64: up to the next function; at least 1);
    # every alias at that address gets the same size
    funcs = best_per_address(sorted((s for s in syms if s.kind & K_FUNC and t0 <= s.addr < t1), key=order))
    fsize = {}
    for i, b in enumerate(funcs):
        nxt = funcs[i + 1].addr if i + 1 < len(funcs) else t1
        size = b.esize
        if size == 0 or b.addr + size > nxt + 64:
            size = nxt - b.addr
        fsize[b.addr] = max(size, 1)
    # objects: their ELF size; none: up to the next object of the section
    # (or the section's end; 0 at or past it)
    starts = {}
    for s in syms:
        if s.kind & K_OBJ:
            starts.setdefault(s.shndx, set()).add(s.addr)
    nexts = {}
    for sh, st in starts.items():
        st = sorted(st)
        for i, a in enumerate(st):
            nexts[(sh, a)] = st[i + 1] if i + 1 < len(st) else secend[sh]
    for s in syms:
        if s.kind & K_FUNC:
            s.size = fsize.get(s.addr, 0)
        elif s.esize:
            s.size = s.esize
        else:
            s.size = max(nexts[(s.shndx, s.addr)] - s.addr, 0)
    objs = best_per_address(sorted((s for s in syms if s.kind & K_OBJ), key=order))
    # key order; a key that occurs more than once is ambiguous
    syms.sort(key=lambda s: (s.key, s.addr, s.idx))
    for i, s in enumerate(syms):
        if (i and syms[i - 1].key == s.key) or (i + 1 < len(syms) and syms[i + 1].key == s.key):
            s.kind |= K_AMBIG
    pos = {id(s): i for i, s in enumerate(syms)}
    return syms, [pos[id(s)] for s in funcs + objs], len(funcs)

def encode(syms, byaddr, nfunc):
    n = len(syms)
    names = bytearray()
    restarts = []
    prev = b""
    for i, s in enumerate(syms):
        if i % 16 == 0:
            restarts.append(len(names))
            shared = 0
        else:
            shared = 0
            while shared < min(len(prev), len(s.key)) and prev[shared] == s.key[shared]:
                shared += 1
        suf = s.key[shared:]
        names += bytes([shared, len(suf)]) + suf
        prev = s.key
    offs_off = HDR
    sizes_off = offs_off + 4 * n
    addr_off = sizes_off + 4 * n
    rst_off = addr_off + 4 * len(byaddr)
    kinds_off = rst_off + 4 * len(restarts)
    names_off = kinds_off + n
    total = names_off + len(names)
    pad = (-total) % 16
    total += pad
    nobj = sum(1 for s in syms if s.kind & K_OBJ)
    nloc = sum(1 for s in syms if s.kind & K_LOCAL)
    namb = sum(1 for s in syms if s.kind & K_AMBIG)
    hdr = struct.pack("<16I", MAGIC, HDR, total, BASE, n, len(byaddr), nfunc, offs_off, sizes_off, kinds_off,
                      addr_off, rst_off, names_off, nobj, nloc, namb)
    body = b"".join(struct.pack("<I", (s.addr - BASE) & 0xFFFFFFFF) for s in syms)
    body += b"".join(struct.pack("<I", min(s.size, 0xFFFFFFFF)) for s in syms)
    body += b"".join(struct.pack("<I", i) for i in byaddr)
    body += b"".join(struct.pack("<I", r) for r in restarts)
    body += bytes(s.kind for s in syms)
    return hdr + body + bytes(names) + b"\0" * pad

def table(e, predict=True):
    """(the table's bytes, the symbols in key order, nfunc) for ELF e"""
    syms, byaddr, nfunc = layout(e)
    data = encode(syms, byaddr, nfunc)
    blob = [s for s in syms if s.key == BLOB and not s.kind & K_LOCAL]
    if predict and blob and blob[0].esize != len(data):
        syms, byaddr, nfunc = layout(e, len(data))
        data2 = encode(syms, byaddr, nfunc)
        assert len(data2) == len(data)
        data = data2
    return data, syms, nfunc

def ambiguous(syms):
    keys = []
    for s in syms:
        if s.kind & K_AMBIG and (not keys or keys[-1] != s.key):
            keys.append(s.key)
    return [k.decode("latin-1") for k in keys]

def warn_ambiguous(syms):
    keys = ambiguous(syms)
    if keys:
        print("ksyms: warning: %d ambiguous key%s, left out of name lookup: %s" %
              (len(keys), "" if len(keys) == 1 else "s", " ".join(keys)), file=sys.stderr)

def summary(syms, nfunc):
    return "ksyms: %d keys: %d functions (%d addresses), %d objects, %d local, %d ambiguous" % (
        len(syms), sum(1 for s in syms if s.kind & K_FUNC), nfunc, sum(1 for s in syms if s.kind & K_OBJ),
        sum(1 for s in syms if s.kind & K_LOCAL), len(ambiguous(syms)))

def write_c(path, data, note):
    lines = ["/* ksyms_data.c -- GENERATED by tools/mksyms.py (%s); do not edit." % note,
             " * The kernel's symbol table (v2): see kernel/ksyms.c.  %d bytes. */" % len(data),
             "#include <stdint.h>",
             "const uint8_t ksyms_blob[%d] __attribute__((section(\".ksyms\"), aligned(16))) = {" % max(len(data), 1)]
    for i in range(0, len(data), 24):
        lines.append("    " + ",".join("0x%02x" % b for b in data[i:i + 24]) + ",")
    lines.append("};")
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(tmp, path)

def placeholder():
    return struct.pack("<16I", MAGIC, HDR, HDR, BASE, 0, 0, 0, HDR, HDR, HDR, HDR, HDR, HDR, 0, 0, 0)

def linked_blob(elf):
    """the bytes of ksyms_blob as linked into elf (a path or an Elf)"""
    e = elf if isinstance(elf, Elf) else Elf(elf)
    for name, info, shndx, value, size in e.syms:
        if name == BLOB and info >> 4 and 0 < shndx < len(e.secs):
            for s in e.secs:
                if s[1] == 1 and s[3] <= value < s[3] + s[5]:   # PROGBITS
                    return e.data[s[4] + value - s[3]: s[4] + value - s[3] + size]
    return None

def all_symbols(elf):
    out = {}
    for line in subprocess.run(["nm", "--defined-only", elf], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        p = line.split()
        # the core, linker.ld) move with the table too; absolute, so not in it
        if len(p) == 3 and p[2] not in ("__image_end", "ksyms_blob", "__bootmods", "__load_end"):
            out[(p[2], p[1])] = int(p[0], 16)
    return out

def decode_all(data):
    """[(kind, addr, size, key)] in key order, and the address index"""
    (magic, hdr, total, base, n, naddr, nfunc, offs_off, sizes_off, kinds_off, addr_off, rst_off,
     names_off, nobj, nloc, namb) = struct.unpack_from("<16I", data, 0)
    if magic != MAGIC:
        raise SystemExit("mksyms: the linked table is not a v2 table (magic 0x%08x)" % magic)
    offs = struct.unpack_from("<%dI" % n, data, offs_off)
    sizes = struct.unpack_from("<%dI" % n, data, sizes_off)
    byaddr = struct.unpack_from("<%dI" % naddr, data, addr_off)
    out = []
    p = names_off
    prev = b""
    for i in range(n):
        shared, sl = data[p], data[p + 1]
        key = prev[:shared] + data[p + 2:p + 2 + sl]
        out.append((data[kinds_off + i], base + offs[i], sizes[i], key.decode("latin-1")))
        prev = key
        p += 2 + sl
    return out, byaddr, nfunc

def decode(data):
    """the function view: [(addr, size, name)] by address, as backtraces see it"""
    ents, byaddr, nfunc = decode_all(data)
    out = []
    for k in byaddr[:nfunc]:
        kind, addr, size, key = ents[k]
        out.append((addr, size, key.split(":", 1)[1] if kind & K_LOCAL and ":" in key else key))
    return out

def functions(elf):
    """[(addr, size, name)]: the function view of elf's own symbols"""
    data, syms, nfunc = table(Elf(elf))
    return decode(data)

def kind_str(k):
    return ("F" if k & K_FUNC else "O") + ("L" if k & K_LOCAL else "G") + ("A" if k & K_AMBIG else "")

def postlink(a):
    kdir = a.kdir
    elf = os.path.join(kdir, "kernel.elf")
    objs = a.objs.split()
    run = lambda argv: subprocess.run(argv, cwd=kdir, check=True)
    desk = os.path.join(kdir, "desktop.o")
    bridge = False
    if "desktop.o" in objs and os.path.exists(desk):
        und = {l.split()[-1] for l in subprocess.run(["nm", "-u", desk], capture_output=True, text=True,
                                                     check=True).stdout.splitlines()}
        bridge = "net_poll" in und and "kloop_step" not in und
    if bridge:
        argv = ["objcopy"]
        for old, new in BRIDGE:
            argv += ["--redefine-sym", "%s=%s" % (old, new)]
        run(argv + ["desktop.o", "desktop-bridge.o"])
        objs = ["desktop-bridge.o" if o == "desktop.o" else o for o in objs]
    ld = shlex.split(a.ld) + ["-m", "elf_x86_64", "-T", "linker.ld"] + objs + ["-o", "kernel.elf"]
    cc = shlex.split(a.cc) + shlex.split(a.cflags) + ["-c", "ksyms_data.c", "-o", "ksyms_data.o"]

    prev_syms = all_symbols(elf)
    links = 1
    relinked = False
    # a ksyms_data.c of the older format (a tree built before ksyms v2: the
    # table in .data.ksyms, in the middle of .data) is linked once more: the
    # first relink then moves .data by design, so it is not compared
    try:
        with open(os.path.join(kdir, "ksyms_data.c"), errors="replace") as f:
            stale = 'section(".ksyms")' not in f.read(4096)
    except OSError:
        stale = False
    while True:
        e = Elf(elf)
        want, syms, nfunc = table(e)
        have = linked_blob(e)
        if len(want) > LIMIT:
            sys.exit("mksyms: the symbol table is %d bytes (limit %d)" % (len(want), LIMIT))
        if have == want and (relinked or not bridge):
            break
        if links >= 4:
            sys.exit("mksyms: the symbol table did not settle after %d links" % links)
        if have != want:
            write_c(os.path.join(kdir, "ksyms_data.c"), want, "from kernel.elf link %d" % links)
            run(cc)
        run(ld)
        links += 1
        relinked = True
        cur = all_symbols(elf)
        moved = [k for k in cur if k in prev_syms and cur[k] != prev_syms[k]]
        if stale and links == 2:
            moved = []
        if moved:
            sys.exit("mksyms: symbols moved between link passes (the table must be the last thing in .data: "
                     "linker.ld's *(.ksyms)): %s" % ", ".join(k[0] for k in moved[:8]))
        prev_syms = cur
    # final checks: the linked table is kernel.elf's own, read without
    # predicting anything (ksyms_blob really has the table's size), and its
    # function view is kernel.elf's functions
    e = Elf(elf)
    if table(e, predict=False)[0] != have:
        sys.exit("mksyms: the linked table does not match kernel.elf")
    warn_ambiguous(syms)
    print("%s; table %d bytes, %d link%s%s" % (summary(syms, nfunc), len(want), links, "s" if links > 1 else "",
                                              ", main-loop bridge on (desktop.o has no kloop_step yet)" if bridge
                                              else ""))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--placeholder")
    ap.add_argument("--gen", nargs=2)
    ap.add_argument("--dump")
    ap.add_argument("--all", action="store_true", help="with --dump: every v2 entry (kind, address, size, key)")
    ap.add_argument("--postlink", action="store_true")
    ap.add_argument("--kdir", default="kernel")
    ap.add_argument("--ld", default="ld")
    ap.add_argument("--cc", default="gcc")
    ap.add_argument("--cflags", default="")
    ap.add_argument("--objs", default="")
    a = ap.parse_args()
    if a.placeholder:
        write_c(a.placeholder, placeholder(), "placeholder")
    elif a.gen:
        data, syms, _ = table(Elf(a.gen[0]))
        if len(data) > LIMIT:
            sys.exit("mksyms: the symbol table is %d bytes (limit %d)" % (len(data), LIMIT))
        warn_ambiguous(syms)
        write_c(a.gen[1], data, "from " + a.gen[0])
    elif a.dump:
        data = linked_blob(a.dump)
        if data is None:
            sys.exit("mksyms: no ksyms_blob in " + a.dump)
        if a.all:
            ents, byaddr, nfunc = decode_all(data)
            for kind, addr, size, key in ents:
                print("%-3s %016x %8d %s" % (kind_str(kind), addr, size, key))
        else:
            for addr, size, name in decode(data):
                print("%016x %5d %s" % (addr, size, name))
    elif a.postlink:
        postlink(a)
    else:
        ap.print_help()
        return 2
    return 0

if __name__ == "__main__":
    sys.exit(main())
