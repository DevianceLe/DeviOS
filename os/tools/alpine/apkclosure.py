#!/usr/bin/env python3
"""apkclosure.py -- the dependency closure of Alpine packages, read from APKINDEX files
(apk's own resolution, simplified: D: dependencies through names and p: provides,
provider_priority k: for virtual names, then install_if i: packages whose conditions
the closure meets).  Nothing is downloaded: give it extracted APKINDEX files.
  apkclosure.py INDEX [INDEX...] -- PKG [PKG...]           closure of each PKG, overlap, union
  apkclosure.py INDEX [INDEX...] -- PKG [PKG...] --list    also every package: repo name version size
  apkclosure.py INDEX [INDEX...] --grep WORD               packages whose name or description has WORD
Sizes: S: (the .apk download) and I: (installed), in MB of 10^6 bytes.
"""
import re
import sys


def parse(paths):
    pk = {}
    for path in paths:
        repo = path.rstrip("/").split("/")[-2] if "/" in path else path
        cur = {}
        with open(path, encoding="utf-8", errors="replace") as f:
            for ln in f.read().split("\n") + [""]:
                if not ln:
                    if "P" in cur:
                        cur["repo"] = repo
                        pk.setdefault(cur["P"], cur)
                    cur = {}
                elif len(ln) > 2 and ln[1] == ":":
                    cur[ln[0]] = ln[2:]
    prov = {}
    for p in pk.values():
        for t in p.get("p", "").split():
            prov.setdefault(key(t), []).append(p)
    return pk, prov


def key(tok):
    return re.split(r"[<>=~]", tok, maxsplit=1)[0]


def provider(k, pk, prov, chosen):
    if k in pk:
        return pk[k]
    c = prov.get(k, [])
    if not c:
        return None
    for p in c:
        if p["P"] in chosen:
            return p
    return sorted(c, key=lambda p: (-int(p.get("k", "0") or 0), p["P"]))[0]


def closure(roots, pk, prov):
    chosen, missing, todo = {}, set(), list(roots)
    while True:
        while todo:
            k = todo.pop()
            p = provider(k, pk, prov, chosen)
            if not p:
                missing.add(k)
                continue
            if p["P"] in chosen:
                continue
            chosen[p["P"]] = p
            todo += [key(t) for t in p.get("D", "").split() if not t.startswith("!")]
        have = set(chosen)
        for p in chosen.values():
            have.update(key(t) for t in p.get("p", "").split())
        added = [p["P"] for p in pk.values() if p.get("i") and p["P"] not in chosen
                 and all(key(t) in have for t in p["i"].split())]
        if not added:
            return chosen, missing
        todo += added


def mb(n):
    return "%.1f" % (n / 1e6)


def sizes(ps):
    return sum(int(p.get("S", 0)) for p in ps), sum(int(p.get("I", 0)) for p in ps)


def main():
    a = sys.argv[1:]
    if "--grep" in a:
        i = a.index("--grep")
        pk, _ = parse(a[:i])
        w = a[i + 1].lower()
        for p in sorted(pk.values(), key=lambda p: p["P"]):
            if w in p["P"].lower() or w in p.get("T", "").lower():
                print(p["repo"], p["P"], p["V"], mb(int(p.get("S", 0))), "MB:", p.get("T", ""))
        return
    lst = "--list" in a
    a = [x for x in a if x != "--list"]
    i = a.index("--")
    pk, prov = parse(a[:i])
    roots = a[i + 1:]
    sets = {}
    for r in roots:
        if r not in pk:
            print("%s: not in these indexes" % r)
            continue
        c, miss = closure([r], pk, prov)
        sets[r] = c
        s, inst = sizes(c.values())
        print("%s %s: %d packages, download %s MB, installed %s MB%s" % (
            r, pk[r]["V"], len(c), mb(s), mb(inst), ("; unresolved: " + " ".join(sorted(miss))) if miss else ""))
    names = list(sets)
    if len(names) > 1:
        union = {}
        for c in sets.values():
            union.update(c)
        for n in names:
            others = set()
            for m in names:
                if m != n:
                    others |= set(sets[m])
            own = [sets[n][x] for x in sets[n] if x not in others]
            s, inst = sizes(own)
            print("  only %s: %d packages, %s MB download" % (n, len(own), mb(s)))
        shared = [union[x] for x in union if sum(x in sets[n] for n in names) > 1]
        s, inst = sizes(shared)
        print("  shared by two or more: %d packages, %s MB download" % (len(shared), mb(s)))
        s, inst = sizes(union.values())
        print("union: %d packages, download %s MB, installed %s MB" % (len(union), mb(s), mb(inst)))
    if lst:
        union = {}
        for c in sets.values():
            union.update(c)
        for n in sorted(union):
            p = union[n]
            used = ",".join(r for r in names if n in sets[r])
            print("%s %s %s %s %s" % (p["repo"], n, p["V"], p.get("S", 0), used))


if __name__ == "__main__":
    main()
