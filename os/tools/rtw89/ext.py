#!/usr/bin/env python3
"""ext.py FILE NAME... : print the top-level definitions (functions, structs,
const tables, macros) named NAME from a Linux C file, in the order given."""
import re,sys
src=open(sys.argv[1]).read().split('\n')
def find(name):
    pat=re.compile(r'(^|[^A-Za-z0-9_])'+re.escape(name)+r'(\s*\(|\s*\[|\s*=|\s*\{|$)')
    for i,l in enumerate(src):
        if not l or l[0] in ' \t#/*}': continue
        if not pat.search(l): continue
        if l.rstrip().endswith(';') and '(' in l and '=' not in l: continue  # prototype
        # walk back over decl lines (return type on previous line)
        s=i
        while s>0 and src[s-1] and src[s-1][0] not in ' \t#}/' and not src[s-1].rstrip().endswith(';') and not src[s-1].rstrip().endswith('}'):
            s-=1
        # forward to the end: first line starting with '}' at col 0 after an opening brace
        j=i; depth=0; opened=False
        while j<len(src):
            for ch in src[j]:
                if ch=='{': depth+=1; opened=True
                elif ch=='}': depth-=1
            if opened and depth==0: break
            if not opened and src[j].rstrip().endswith(';'): break
            j+=1
        return '\n'.join(src[s:j+1])
    return None
for n in sys.argv[2:]:
    if n.startswith('#'):
        m=[l for l in src if re.match(r'#define\s+'+re.escape(n[1:])+r'\b',l)]
        print('\n'.join(m)); continue
    t=find(n)
    if t is None: sys.stderr.write('ext: %s not found\n'%n); continue
    print(t); print()
