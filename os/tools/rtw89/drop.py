#!/usr/bin/env python3
"""drop.py FILE NAME... : remove the named top-level definitions from FILE (in place)."""
import re,sys
f=sys.argv[1]; names=set(sys.argv[2:])
lines=open(f).read().split('\n')
out=[]; i=0; n=len(lines); hit=set()
while i<n:
    l=lines[i]
    m=None
    if l and l[0] not in ' \t#/*}':
        for nm in names:
            if re.search(r'(^|[^A-Za-z0-9_])'+re.escape(nm)+r'\s*(\(|\[|=|\{)',l) and not l.rstrip().endswith(';'):
                m=nm; break
    if m:
        # take back the return-type line(s) already emitted
        while out and out[-1] and out[-1][0] not in ' \t#}/' and not out[-1].rstrip().endswith((';','}','*/')): out.pop()
        depth=0; opened=False
        while i<n:
            depth+=lines[i].count('{')-lines[i].count('}')
            if '{' in lines[i]: opened=True
            if opened and depth==0: break
            i+=1
        i+=1
        if i<n and lines[i].startswith('EXPORT_SYMBOL'): i+=1
        hit.add(m); continue
    out.append(l); i+=1
open(f,'w').write('\n'.join(out))
miss=names-hit
if miss: sys.stderr.write('drop: not found %s\n'%sorted(miss))
