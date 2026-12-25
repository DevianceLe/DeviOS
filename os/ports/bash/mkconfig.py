#!/usr/bin/env python3
"""mkconfig.py -- make bash's config.h (or buildconf.h) without running configure.

bash's configure is a shell script; DeviOS had no shell able to run it when
bash was first built, so config.h is generated from bash's own template
(config.h.in, written by autoheader) and a table of values, exactly the way
configure's config.status does it:

  * `#undef NAME`        -> `#define NAME VALUE` when NAME is in the table,
                            else `/* #undef NAME */`
  * `#define NAME ...`   -> `#define NAME VALUE` when NAME is in the table,
                            `/* #undef NAME */` when the table says `!NAME`,
                            else the template's line unchanged
  * every other line is copied.

    python3 -I mkconfig.py TEMPLATE TABLE OUT
    python3 -I mkconfig.py --subset TEMPLATE TABLE OUT   (buildconf.h: table symbols the template lacks are skipped)
    python3 -I mkconfig.py --table-from CONFIG_H TEMPLATE > TABLE   (a table that reproduces CONFIG_H)

TABLE: one symbol per line, `NAME VALUE...` (`NAME` alone = defined empty),
`!NAME` = undefined even if the template defines it; `#` starts a comment
line.  A symbol the template does not have is an error (catches typos).
"""
import re
import sys

UNDEF = re.compile(r"^#undef ([A-Za-z_][A-Za-z0-9_]*)\s*$")
DEFINE = re.compile(r"^#define ([A-Za-z_][A-Za-z0-9_]*)(?:[ \t](.*))?$")
OUT_UNDEF = re.compile(r"^/\* #undef ([A-Za-z_][A-Za-z0-9_]*) \*/$")


def read_table(path):
    vals, off = {}, set()
    with open(path) as f:
        for ln, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            if line.startswith("!"):
                off.add(line[1:].strip())
                continue
            name, _, value = line.partition(" ")
            if name in vals and vals[name] != value.strip():
                raise SystemExit("mkconfig: %s:%d: %s twice, with different values" % (path, ln, name))
            vals[name] = value.strip()
    return vals, off


def template_names(lines):
    names = set()
    for line in lines:
        m = UNDEF.match(line) or DEFINE.match(line)
        if m:
            names.add(m.group(1))
    return names


def generate(template, table, subset=False):
    with open(template) as f:
        lines = f.read().split("\n")
    vals, off = read_table(table)
    known = template_names(lines)
    bad = sorted((set(vals) | off) - known)
    if bad and not subset:
        raise SystemExit("mkconfig: not in %s: %s" % (template, " ".join(bad)))
    base = template.replace("\\", "/").rsplit("/", 1)[-1]
    out = ["/* %s.  Generated from %s by ports/bash/mkconfig.py (DeviOS), not by configure.  */"
           % (base[:-3] if base.endswith(".in") else base, base)]
    for line in lines:
        m = UNDEF.match(line)
        if m:
            n = m.group(1)
            out.append("#define %s %s" % (n, vals[n]) if n in vals else "/* #undef %s */" % n)
            continue
        m = DEFINE.match(line)
        if m and (m.group(1) in vals or m.group(1) in off):
            n = m.group(1)
            if n in off:
                out.append("/* #undef %s */" % n)
            else:
                out.append(("#define %s %s" % (n, vals[n])).rstrip() if vals[n] != "" else "#define %s" % n)
            continue
        out.append(line)
    return "\n".join(out)


def table_from(config_h, template):
    """The table that turns TEMPLATE into CONFIG_H (one line per symbol that
    differs from the template's own default)."""
    with open(template) as f:
        tl = f.read().split("\n")
    tdef = {}
    for line in tl:
        m = DEFINE.match(line)
        if m:
            tdef[m.group(1)] = (m.group(2) or "").strip()
    known = template_names(tl)
    rows = []
    with open(config_h) as f:
        for line in f:
            line = line.rstrip("\n")
            m = DEFINE.match(line)
            if m and m.group(1) in known:
                n, v = m.group(1), (m.group(2) or "").strip()
                row = "%s %s" % (n, v) if v else n
                if tdef.get(n) != v and row not in rows:
                    rows.append(row)
                continue
            m = OUT_UNDEF.match(line)
            if m and m.group(1) in tdef and "!" + m.group(1) not in rows:
                rows.append("!" + m.group(1))
    return "\n".join(rows) + "\n"


def main():
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == "--table-from":
        sys.stdout.write(table_from(a[1], a[2]))
        return
    subset = bool(a) and a[0] == "--subset"
    if subset:
        a = a[1:]
    if len(a) != 3:
        raise SystemExit(__doc__)
    text = generate(a[0], a[1], subset)
    with open(a[2], "w") as f:
        f.write(text)


if __name__ == "__main__":
    main()
