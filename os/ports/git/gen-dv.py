#!/usr/bin/env python3
"""gen-dv.py -- DeviOS: git 2.56.1's object list in dvmake terms.

  python3 -I ports/git/gen-dv.py GIT-SOURCE-DIR > ports/git/git-lists.dv

Reads git's own Makefile (through `make -s`, with the knobs below: no Rust, no
OpenSSL, no curl, no expat, no gettext, no sockets yet, git's regex) and writes
the sources the OS compiles (ports/git/git.dv).  The OS's build needs no PC
tool; this only writes the list that is committed.
"""
import subprocess
import sys

KNOBS = ["NO_RUST=1", "NO_OPENSSL=1", "NO_CURL=1", "NO_EXPAT=1", "NO_GETTEXT=1", "NO_TCLTK=1", "NO_PERL=1",
         "NO_PYTHON=1", "NO_REGEX=NeedsStartEnd", "NO_UNIX_SOCKETS=1", "FSMONITOR_DAEMON_BACKEND=",
         "FSMONITOR_OS_SETTINGS="]


def var(src, name):
    r = subprocess.run(["make", "-s", "-C", src, "-f", "Makefile", "-f", "/dev/stdin", "dvprint"] + KNOBS,
                       input=("dvprint:\n\t@echo $(%s)\n" % name).encode(), capture_output=True, check=True)
    return r.stdout.decode().split()


def main():
    src = sys.argv[1]
    objs = var(src, "LIB_OBJS") + var(src, "COMPAT_OBJS")
    builtins = var(src, "BUILTIN_OBJS")
    w = sys.stdout.write
    w("# git-lists.dv -- DeviOS: git 2.56.1's sources, made by ports/git/gen-dv.py\n"
      "# from git's Makefile.  Do not edit; rerun it.\n\n")
    for name, items in (("GIT_LIB_C", [o[:-2] + ".c" for o in objs if o != "compat/regex/regex.o"]),
                        ("GIT_BUILTIN_C", [o[:-2] + ".c" for o in builtins])):
        w("%s = \\\n    %s\n" % (name, " \\\n    ".join(items)))


if __name__ == "__main__":
    main()
