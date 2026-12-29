#!/usr/bin/env python3
"""mkhw.py: write rtw89_hw.h from the structs taken out of Linux's headers
(structs.h, structs2.h, big.h, ci.h in the scratch dir given as argv[1]),
ordered so that a struct comes before any struct that embeds it."""
import re,sys
S=sys.argv[1]; OUT=sys.argv[2]
def blocks(t):
    out=[];cur=[];depth=0
    for l in t.split('\n'):
        if not cur and not l.strip(): continue
        cur.append(l)
        depth+=l.count('{')-l.count('}')
        if depth==0 and (l.rstrip().endswith(';')):
            out.append('\n'.join(cur)); cur=[]
    return out
allb=[]
for f in ('structs2.h','structs.h','big.h','ci.h'):
    allb+=blocks(open(S+'/'+f).read())
drop={'rtw89_hal','rtw89_rx_phy_ppdu','rtw89_fw_info','rtw89_pci_dma_ring_dup'}
named={}
for b in allb:
    m=re.match(r'(struct|union) (\w+)',b)
    if not m or m.group(2) in drop or m.group(2) in named: continue
    if m.group(2)=='rtw89_fw_element_hdr':
        b=re.sub(r'(\} __packed reg2;).*?(\} __packed u;)',r'\1\n\t\2',b,flags=re.S)
    named[m.group(2)]=b
def deps(b):
    body=b[b.index('{')+1:]
    return set(n for n in re.findall(r'(?:struct|union) (\w+)\s+(?!\*)[\w\[\]]',body) if n in named)
order=[];done=set()
def visit(n,stack=()):
    if n in done or n in stack: return
    for d in sorted(deps(named[n])): visit(d,stack+(n,))
    done.add(n); order.append(n)
for n in named: visit(n)
body='\n\n'.join(named[n] for n in order)
dev=open(OUT.replace('rtw89_hw.h','rtw89_dev.h')).read()
names=sorted(set(re.findall(r'struct (rtw89_\w+|cfg80211_\w+|ieee80211_\w+|pci_dev|sk_buff|__rtw89_\w+)',body+dev)))
hdr='''/* rtw89_hw.h -- the rtw89 port's structs: Linux v7.3 drivers/net/wireless/realtek/rtw89/
 * core.h, mac.h, pci.h, fw.h, phy.h, txrx.h (GPL-2.0 OR BSD-3-Clause, Copyright(c) Realtek
 * Corporation), copied unchanged except rtw89_fw_element_hdr (only the common and reg2 forms);
 * the big state structs are trimmed in rtw89_dev.h.  The names and enums come from
 * rtw89_defs.h (generated).  Written by tools/rtw89/mkhw.py.  Included by rtw89.c. */
#ifndef RTW89_HW_H
#define RTW89_HW_H
#include "rtw89_defs.h"

'''+''.join('struct %s;\n'%n for n in names)+'\n'+body+'\n\n#include "rtw89_dev.h"\n#endif /* RTW89_HW_H */\n'
open(OUT,'w').write(hdr)
print(len(order),'structs')
