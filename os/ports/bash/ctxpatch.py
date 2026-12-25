#!/usr/bin/env python3
"""ctxpatch.py -- apply a context diff (`diff -c`, the format of GNU bash's
official patches, "apply with patch -p0") to a source tree.

The PC this project runs on has no `patch` program, so this does the one job
needed: strict application of bash's context diffs.  Every hunk must match the
tree exactly (old lines and context, whitespace included) at its stated line or
within 50 lines of it; otherwise nothing is written and it exits 1.

    python3 -I ctxpatch.py TREE PATCHFILE [PATCHFILE...]

Prints one line per patched file.  Run it from outside TREE (the tree is
untrusted data; nothing in it is executed).
"""
import os
import re
import sys

HDR_OLD = re.compile(r"^\*\*\* (\S+)")
HDR_NEW = re.compile(r"^--- (\S+)")
HUNK_OLD = re.compile(r"^\*\*\* (\d+)(?:,(\d+))? \*\*\*\*$")
HUNK_NEW = re.compile(r"^--- (\d+)(?:,(\d+))? ----$")


def parse(text):
    """-> [(path, [hunk...])], hunk = (old_start, old_lines, new_lines); each
    line list holds (tag, text) with tag in ' ', '!', '-', '+'."""
    lines = text.split("\n")
    files = []
    i = 0
    while i < len(lines):
        m = HDR_OLD.match(lines[i])
        if m and i + 1 < len(lines) and HDR_NEW.match(lines[i + 1]) and not HUNK_OLD.match(lines[i]):
            path = HDR_NEW.match(lines[i + 1]).group(1)
            i += 2
            hunks = []
            while i < len(lines) and lines[i].startswith("***************"):
                i += 1
                mo = HUNK_OLD.match(lines[i])
                if not mo:
                    raise SystemExit("ctxpatch: bad hunk header: %r" % lines[i])
                o_start = int(mo.group(1))
                o_end = int(mo.group(2) or mo.group(1))
                i += 1
                old = []
                while not HUNK_NEW.match(lines[i]):
                    old.append((lines[i][0], lines[i][2:]))
                    i += 1
                mn = HUNK_NEW.match(lines[i])
                n_start = int(mn.group(1))
                n_end = int(mn.group(2) or mn.group(1))
                i += 1
                new = []
                want = n_end - n_start + 1 if n_end >= n_start else 0
                # the new section is present unless it only repeats context
                while i < len(lines) and len(new) < want and lines[i][:2] in ("  ", "! ", "+ ", "- "):
                    new.append((lines[i][0], lines[i][2:]))
                    i += 1
                if o_end - o_start + 1 != len(old) and old:
                    raise SystemExit("ctxpatch: %s: old section length mismatch at %d" % (path, o_start))
                hunks.append((o_start, old, new))
            files.append((path, hunks))
            continue
        i += 1
    return files


def build(old, new):
    """The old and new line lists of a hunk (one section may be omitted when it
    is only context plus deletions / additions)."""
    if not old:  # only additions: old = new without '+'
        a = [t for g, t in new if g != "+"]
        b = [t for g, t in new]
        return a, b
    if not new:  # only deletions: new = old without '-'
        a = [t for g, t in old]
        b = [t for g, t in old if g != "-"]
        return a, b
    return [t for g, t in old], [t for g, t in new]


def apply_file(tree, path, hunks):
    full = os.path.normpath(os.path.join(tree, path))
    if not full.startswith(os.path.normpath(tree) + os.sep):
        raise SystemExit("ctxpatch: path leaves the tree: " + path)
    with open(full, "r", encoding="latin-1", newline="") as f:
        content = f.read()
    trailing = content.endswith("\n")
    lines = content.split("\n")
    if trailing:
        lines.pop()
    delta = 0
    for o_start, old, new in hunks:
        a, b = build(old, new)
        want = o_start - 1 + delta
        pos = None
        for off in range(0, 51):
            for cand in (want - off, want + off):
                if 0 <= cand <= len(lines) - len(a) and lines[cand:cand + len(a)] == a:
                    pos = cand
                    break
            if pos is not None:
                break
        if pos is None:
            raise SystemExit("ctxpatch: %s: hunk at line %d does not match" % (path, o_start))
        lines[pos:pos + len(a)] = b
        delta += len(b) - len(a) + (pos - want)
    return full, "\n".join(lines) + ("\n" if trailing else "")


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    tree = sys.argv[1]
    for pf in sys.argv[2:]:
        with open(pf, "r", encoding="latin-1") as f:
            files = parse(f.read())
        if not files:
            raise SystemExit("ctxpatch: no context diff in " + pf)
        results = [apply_file(tree, p, h) for p, h in files]   # all or nothing per patch file
        for full, text in results:
            with open(full, "w", encoding="latin-1", newline="") as f:
                f.write(text)
        print("%s: %s" % (os.path.basename(pf), " ".join(p for p, _ in files)))


if __name__ == "__main__":
    main()
