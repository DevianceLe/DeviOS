# DeviOS (package dev-debug): gdb's defaults on DeviOS, loaded at every start (gdb loads each file in this folder).
# - No hardware watchpoints: DeviOS gives programs no debug registers; gdb's own (software) watchpoints work.
# - Programs start without a shell in between: DeviOS's own small /bin/sh is not what gdb expects there.  A
# ~/.gdbinit can set them back.
import gdb

for _c in ("set can-use-hw-watchpoints 0", "set startup-with-shell off"):
    try:
        gdb.execute(_c, to_string=True)
    except Exception:
        pass
