#!/usr/bin/env python3
"""pack.py IMGDIR OUT.html -- one file with everything: the page, the machine, DeviOS
pack.py --add BASEDIR NEWDIR OUT.bin -- what turns BASEDIR's disk into NEWDIR's (the Doom add-on)"""
import base64, lzma, os, re, struct, sys
D = os.path.dirname(os.path.abspath(__file__))
def pk(b):
    best = None
    for lc, pb in ((3, 2), (4, 0), (3, 0), (0, 2)):
        x = lzma.compress(b, format=lzma.FORMAT_ALONE, filters=[{'id': lzma.FILTER_LZMA1, 'preset': 9 | lzma.PRESET_EXTREME, 'lc': lc, 'lp': 0 if lc else 2, 'pb': pb, 'dict_size': 1 << 24, 'nice_len': 273}])
        if best is None or len(x) < len(best): best = x
    return best[:5] + struct.pack('<Q', len(b)) + best[13:]
def slim(s):   # comments and indentation only: nothing that could change what the code does
    s = re.sub(r'^\s*/\*.*?\*/\s*$', '', s, flags=re.S | re.M); return '\n'.join(l.strip() for l in s.split('\n') if l.strip() and l.strip() != "'use strict';")
def delta(a, b):   # runs of 512-byte pieces: taken from the old disk, or new
    at = {a[i:i + 512]: i // 512 for i in range(len(a) - 512, -1, -512)}; ops = []; new = []
    for i in range(0, len(b), 512):
        s = b[i:i + 512]; o = i // 512; l = ops[-1] if ops else None
        if l and l[1] != 0xffffffff and a[(l[1] + l[0]) * 512:][:512] == s: l[0] += 1; continue
        j = at.get(s, 0xffffffff)
        if j == 0xffffffff:
            new.append(s)
            if l and l[1] == j: l[0] += 1; continue
        ops.append([1, j])
    h = 0x811c9dc5
    for x in a: h = (h ^ x) * 0x01000193 & 0xffffffff
    return struct.pack('<III', len(ops), len(b), h) + b''.join(struct.pack('<II', *o) for o in ops) + b''.join(new)
if __name__ == '__main__':
    if sys.argv[1] == '--add':
        a, b = (open(d + '/rdisk.bin', 'rb').read() for d in sys.argv[2:4]); d = delta(a, b); p = pk(d); open(sys.argv[4], 'wb').write(p); print(f'{sys.argv[4]}: {len(p)} bytes, {len(d)} unpacked'); sys.exit()
    img, out = sys.argv[1:3]
    k = open(img + '/kernel.bin', 'rb').read(); r = open(img + '/rdisk.bin', 'rb').read(); p = pk(struct.pack('<I', len(k)) + k + r)
    code = "'use strict';\n" + '\n'.join(slim(open(f'{D}/{f}').read()) for f in 'cpu.js machine.js devices.js net.js lzma.js site.js worker.js'.split()); assert '</script' not in code
    h = open(D + '/page.html').read().replace('@PACK@', base64.b64encode(p).decode()).replace('@CODE@', code); open(out, 'w').write(h)
    n = os.path.getsize(out); print(f'{out}: {n} bytes ({n / 1048576:.2f} MB): system {len(p)}, code {len(code)}'); sys.exit(n > 2 * 1048576)
