#!/usr/bin/env python3
"""closure.py FILE ROOT... : the top-level definitions of FILE that ROOT uses,
recursively, printed in file order (functions, static tables, DECLARE macros)."""
import re,sys
src=open(sys.argv[1]).read()
lines=src.split('\n')
# split into top-level chunks
chunks=[]; i=0; n=len(lines)
while i<n:
    l=lines[i]
    if not l.strip() or l.startswith('#include') or l.startswith('//') :
        i+=1; continue
    if l.startswith('/*'):
        while '*/' not in lines[i]: i+=1
        i+=1; continue
    s=i; depth=0; opened=False
    if l.startswith('#'):
        while lines[i].rstrip().endswith('\\') and i+1<n: i+=1
        chunks.append('\n'.join(lines[s:i+1])); i+=1; continue
    while i<n:
        for ch in lines[i]:
            if ch=='{': depth+=1; opened=True
            elif ch=='}': depth-=1
        if opened and depth==0: break
        if not opened and lines[i].rstrip().endswith(';'): break
        if not opened and lines[i].startswith('#') and not lines[i].rstrip().endswith('\\'): break
        i+=1
    chunks.append('\n'.join(lines[s:i+1])); i+=1
ident=re.compile(r'[A-Za-z_]\w*')
defs={}
for k,c in enumerate(chunks):
    head=c.split('{')[0] if '{' in c else c
    m=re.match(r'#define\s+(\w+)',c)
    if m: defs.setdefault(m.group(1),[]).append(k); continue
    m=re.match(r'\s*(\w+)\((\w+)\)\s*;',c)   # RTW89_DECLARE_RFK_TBL(x);
    if m: defs.setdefault(m.group(2)+'_tbl',[]).append(k); continue
    if re.search(r'\)\s*;\s*$',head) and '{' not in c: continue  # prototype
    names=re.findall(r'(\w+)\s*(?:\(|\[|=)',head)
    if names: defs.setdefault(names[0] if '(' in head and not '=' in head.split('(')[0] else names[0],[]).append(k)
keep=set(); work=list(sys.argv[2:])
while work:
    w=work.pop()
    for k in defs.get(w,[]):
        if k in keep: continue
        keep.add(k)
        for t in set(ident.findall(re.sub(r'/\*.*?\*/','',chunks[k],flags=re.S))):
            if t in defs: work.append(t)
missing=[r for r in sys.argv[2:] if r not in defs]
if missing: sys.stderr.write('closure: not found %s\n'%missing)
print('\n\n'.join(chunks[k] for k in sorted(keep)))
