#!/usr/bin/env python3
"""inl.py DIR NAME... : find each function's definition in DIR's .h then .c files;
prints the static inline ones (from headers) to stdout, and on stderr where each is."""
import re,sys,os
D=sys.argv[1]
files=sorted(f for f in os.listdir(D) if f.endswith('.h'))+sorted(f for f in os.listdir(D) if f.endswith('.c'))
src={f:open(os.path.join(D,f)).read().split('\n') for f in files}
def find(name):
    pat=re.compile(r'(^|[^A-Za-z0-9_])'+re.escape(name)+r'\s*\(')
    for f in files:
        L=src[f]
        for i,l in enumerate(L):
            if not l or l[0] in ' \t#/*}': continue
            if not pat.search(l): continue
            if l.rstrip().endswith(';'): continue
            s=i
            while s>0 and L[s-1] and L[s-1][0] not in ' \t#}/' and not L[s-1].rstrip().endswith((';','}')): s-=1
            j=i; depth=0; opened=False
            while j<len(L):
                depth+=L[j].count('{')-L[j].count('}')
                if '{' in L[j]: opened=True
                if opened and depth==0: break
                if not opened and L[j].rstrip().endswith(';'): break
                j+=1
            if not opened: continue
            return f,'\n'.join(L[s:j+1])
    return None,None
for n in sys.argv[2:]:
    f,t=find(n)
    sys.stderr.write('%s:%s%s\n'%(n,f,' inline' if t and 'inline' in t.split('(')[0] else ''))
    if t and f.endswith('.h'): print(t); print()
