#!/usr/bin/env python3
"""body.py FILE NAME... : the function bodies (definitions with '{', never prototypes)."""
import re,sys
L=open(sys.argv[1]).read().split('\n')
for name in sys.argv[2:]:
    pat=re.compile(r'(^|[^A-Za-z0-9_])'+re.escape(name)+r'\s*(\(|\[|=)')
    got=False
    for i,l in enumerate(L):
        if not l or l[0] in ' \t#/*}' or not pat.search(l): continue
        j=i
        while j<len(L) and '{' not in L[j] and not L[j].rstrip().endswith(';'): j+=1
        if j>=len(L) or '{' not in L[j]: continue
        s=i
        while s>0 and L[s-1] and L[s-1][0] not in ' \t#}/' and not L[s-1].rstrip().endswith((';','}')): s-=1
        depth=0
        while j<len(L):
            depth+=L[j].count('{')-L[j].count('}')
            if depth==0: break
            j+=1
        print('\n'.join(L[s:j+1])); print(); got=True; break
    if not got: sys.stderr.write('body: %s not found\n'%name)
