"""stubs.py OUT.c UNDEFINED HEADER... -- a function for every name in the file UNDEFINED (one a line) that says it is not
supported: what NVIDIA's core could ask of another system or for another card, and does not for ours.

Each logs its name once (nv_stub_said), so a run on a real card shows what is missing.  The answer depends on the type in
NVIDIA's headers: a status says "not supported", a number, a truth or an address is 0."""
import re, sys
out, und, heads = sys.argv[1], sys.argv[2], sys.argv[3:]
text = " ".join(re.sub(r"/\*.*?\*/|//[^\n]*", " ", open(h, errors="replace").read(), flags=re.S) for h in heads)
ans = {"NV_STATUS": "0x56", "libspdm_return_t": "0x80010001", "NvlStatus": "-7", "void": None}
names = [l.strip() for l in open(und) if l.strip()]
lines, unknown = [], []
for n in names:
    m = re.search(r"([\w]+)\s*(\**)\s*(?:NV_API_CALL\s+|LIBSPDM_\w+\s+)*\b" + re.escape(n) + r"\s*\(", text)
    ty = (m[1] if m else "") + (m[2] if m else "")
    if ty == "NV_API_CALL":
        m = re.search(r"([\w]+)\s*(\**)\s*NV_API_CALL\s*(\**)\s*" + re.escape(n) + r"\s*\(", text)
        ty = m[1] + m[2] + m[3] if m else ""
    if not ty:
        unknown.append(n)
    a = ans.get(ty, "0")
    t, r = ("void", "") if a is None else ("long", " return %s;" % a)
    lines.append('%s %s(void); %s %s(void) { static char s; if (!s) { s = 1; nv_stub_said("%s"); }%s }' % (t, n, t, n, n, r))
open(out, "w").write("/* made by tools/nvidia/stubs.py */\n#include \"debug.h\"\nstatic void nv_stub_said(const char *n) "
                     "{ klog(KLOG_NOTICE, \"nvidia: %s is not there (the core asked for it)\\n\", n); }\n" + "\n".join(lines) + "\n")
print("stubs: %d functions, %d without a type in the headers%s" % (len(names), len(unknown), ": " + " ".join(unknown[:12]) if unknown else ""))
