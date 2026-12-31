#!/usr/bin/env python3
"""alpinepkg.py -- DeviOS packages (the format) from verified Alpine apks. Alpine's files at
Alpine's own paths (requests.md: the layout), in two packages so that
Telegram and Flare reuse the libraries later:
  alpine-base   (lib)  every package of the app's closure except the app itself
  app-<APP>     (app)  the app's own apk, plus DeviOS's Start-menu entry
  alpinepkg.py TREE CACHE --app firefox [--app telegram-desktop ...] [--store DIR] [--extra PKG...]
  (Firefox: --extra font-opensans adwaita-fonts-sans adwaita-fonts-mono)
  (--app prismlauncher adds java-common, java-21, java-25 and app-prismlauncher.
   What only they need goes in them: alpine-base stays as Firefox and Telegram want it.)
CACHE is the checked mirror (.../alpine/v3.25 with {main,community}/x86_64/; run
apkverify.py on it first).  Writes:
  TREE/pkg/alpine-files.txt   "<disk path> <size> <sha256> <mode> <apk>": the release tool's list of Alpine bytes (STORE/<sha256>)
  to put in the release
  STORE/<sha256>              the bytes (default build/alpine/store)
DeviOS's package format has no symlinks, so a symlink becomes a copy only where
it is needed: a library name some ELF file asks for (DT_NEEDED) or is
(DT_SONAME), or a small (<= 1 MiB) non-library file.  Development and
compatibility names are left out (libLLVM alone would be three more 189 MB
copies), and so is a real library file nobody names (libfoo.so.1.2.3) when a
kept link (libfoo.so.1) carries its bytes: no library is installed twice.  Left out too.
"""
import argparse
import hashlib
import io
import os
import posixpath
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import apkclosure  # noqa: E402

PROVIDED = {"busybox", "busybox-binsh", "alpine-baselayout", "alpine-baselayout-data", "alpine-release",
            "alpine-keys", "apk-tools", "ca-certificates", "ca-certificates-bundle", "openrc", "ifupdown-ng",
            "musl-dev"}
REFUSED = ("/dev/", "/proc/", "/tmp/", "/mnt/", "/media/", "/var/lib/devios/", "/var/cache/devios-update/")
BIG = 0                 # any size: no library is installed twice
SMALL = 1 << 20


# the Alpine apps DeviOS packages: apk name -> DeviOS package, app id, program, Start-menu entry, summary
APPS = {
    "firefox": ("app-firefox", "firefox", "/usr/lib/firefox/firefox", "firefox",
                "Firefox: the web browser (Mozilla Firefox %s, from Alpine)"),
    "telegram-desktop": ("app-telegram", "telegram", "/usr/bin/Telegram", "org.telegram.desktop",
                         "Telegram: the messenger (Telegram Desktop %s, from Alpine)"),
    "flare": ("app-flare", "flare", "/usr/bin/flare", "de.schmidhuberj.Flare",
              "Flare: a Signal client (Flare %s, from Alpine)"),
}
# an app whose own needs stay out of alpine-base.  roots: what its closure starts from (both Javas
# answer prismlauncher's "java-jre"); groups: the packages it is split into, by apk (every other apk: the app's
# own package): name -> (kind, summary, depends, apks); skip: apks only their install scripts use
ADDON = {
    "prismlauncher": {
        "pkg": ("app-prismlauncher", "org.prismlauncher.PrismLauncher", "/usr/bin/prism", "org.prismlauncher.PrismLauncher",
                "Prism Launcher: play Minecraft with your own account (Prism Launcher %s, from Alpine)"),
        "depends": "core alpine-base java-21 java-25",
        "roots": ["openjdk21-jre", "openjdk25-jre", "prismlauncher", "glfw", "openal-soft-libs", "gcompat"],
        "groups": {
            "java-common": ("lib", "What both Java versions share: the java command", "core alpine-base",
                            ["java-common", "java-cacerts", "giflib"]),
            "java-21": ("lib", "Java 21 (OpenJDK %s, from Alpine): for Minecraft 1.20.5 to 1.21",
                        "core alpine-base java-common", ["openjdk21-jre-headless", "openjdk21-jre"]),
            "java-25": ("lib", "Java 25 (OpenJDK %s, from Alpine): for Minecraft 26.1 and later",
                        "core alpine-base java-common", ["openjdk25-jre-headless", "openjdk25-jre"]),
        },
        "skip": {"p11-kit-trust", "java-cacerts", "java-common"},
        "keep": {"libgcompat.so.0", "ld-linux-x86-64.so.2", "libcrypt.so.1", "libresolv.so.2",  # glibc-built game libraries ask
                 "libglfw.so.3"},                                                                  # the launcher's settings name it
    },
}
CA_BUNDLE = "etc/ssl/certs/ca-certificates.crt"
SCHEMAS = "/usr/share/glib-2.0/schemas/"


def put(store, data):
    sha = hashlib.sha256(data).hexdigest()
    sp = os.path.join(store, sha)
    if not os.path.exists(sp):
        with open(sp + ".tmp", "wb") as f:
            f.write(data)
        os.replace(sp + ".tmp", sp)
    return sha


def java_cacerts(pem, store):
    """what Alpine's java-cacerts trigger writes (p11-kit's java-cacerts format): a JKS key store with DeviOS's own
    root certificates, password "changeit".  Always the same bytes for the same bundle."""
    import base64
    import re
    import struct
    ders = [base64.b64decode(m) for m in re.findall(
        r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", open(pem).read(), re.S)]
    utf = lambda x: struct.pack(">H", len(x)) + x
    b = struct.pack(">III", 0xFEEDFEED, 2, len(ders))
    for d in ders:
        b += struct.pack(">I", 2) + utf(b"ca-" + hashlib.sha256(d).hexdigest()[:24].encode())
        b += struct.pack(">Q", 1262304000000) + utf(b"X.509") + struct.pack(">I", len(d)) + d
    b += hashlib.sha1("changeit".encode("utf-16-be") + b"Mighty Aphrodite" + b).digest()
    log("java cacerts: %d root certificates from data/%s" % (len(ders), CA_BUNDLE))
    return {"size": len(b), "sha": put(store, b), "mode": "0644", "apk": ""}


def read_apks(chosen, names, cache, store):
    """(files, links, sym_owner) of the named apks; every file's bytes go in the store"""
    files, links, sym_owner = {}, {}, {}
    for n in names:
        p = chosen[n]
        path = os.path.join(cache, p["repo"], "x86_64", "%s-%s.apk" % (n, p["V"]))
        if not os.path.exists(path):        # an install_if pair across apps (libheif-openjpeg): outside the
            log("left out apk %s: not in the approved, verified download" % n)   # approved set, optional
            continue
        t = tarfile.open(path, "r:gz")
        hard = []
        for m in t:
            if m.name.startswith("."):
                continue
            disk = "/" + m.name
            if m.isreg():
                data = t.extractfile(m).read()
                files[disk] = {"size": len(data), "sha": put(store, data),
                               "mode": "0755" if m.mode & 0o111 else "0644", "apk": n}
            elif m.issym():
                links[disk] = m.linkname
                sym_owner[disk] = n
            elif m.islnk():
                hard.append((disk, "/" + m.linkname, n))
        for disk, target, n2 in hard:
            if target in files:
                files[disk] = dict(files[target], apk=n2)
    return files, links, sym_owner


def compile_schemas(files, store):
    """what Alpine's glib trigger writes at install time: gschemas.compiled from every schema of the set
    (GTK4 apps stop without it); compiled on the PC, kept in the store, shipped in alpine-base"""
    src = sorted(d for d in files if d.startswith(SCHEMAS) and d.endswith((".gschema.xml", ".gschema.override")))
    if not src:
        return None
    with tempfile.TemporaryDirectory() as td:
        for d in src:
            shutil.copyfile(os.path.join(store, files[d]["sha"]), os.path.join(td, posixpath.basename(d)))
        subprocess.run(["glib-compile-schemas", "--strict", td], check=True)
        data = open(os.path.join(td, "gschemas.compiled"), "rb").read()
    sha = hashlib.sha256(data).hexdigest()
    sp = os.path.join(store, sha)
    if not os.path.exists(sp):
        with open(sp + ".tmp", "wb") as f:
            f.write(data)
        os.replace(sp + ".tmp", sp)
    log("gschemas.compiled from %d schema files" % len(src))
    return {"size": len(data), "sha": sha, "mode": "0644", "apk": "glib"}


def log(*a):
    print("alpinepkg:", *a, flush=True)


def index_files(cache, td):
    out = []
    for r in ("main", "community"):
        t = tarfile.open(os.path.join(cache, r, "x86_64", "APKINDEX.tar.gz"), "r:gz")
        p = os.path.join(td, r, "APKINDEX")   # apkclosure names the repo by the parent folder
        os.makedirs(os.path.dirname(p))
        with open(p, "wb") as f:
            f.write(t.extractfile("APKINDEX").read())
        out.append(p)
    return out


def elf_names(path):
    """(soname, [needed]) of an ELF file, or None"""
    with open(path, "rb") as f:
        if f.read(4) != b"\x7fELF":
            return None
    r = subprocess.run(["readelf", "-dlW", path], capture_output=True, text=True)
    so, need = None, []
    for ln in r.stdout.splitlines():
        if "Requesting program interpreter:" in ln:      # ld-musl: its SONAME is libc.musl's, but programs name it
            need.append(posixpath.basename(ln.split(":", 1)[1].strip().rstrip("]")))
        if "(NEEDED)" in ln:
            need.append(ln.split("[", 1)[1].rstrip("]"))
        elif "(SONAME)" in ln:
            so = ln.split("[", 1)[1].rstrip("]")
    return so, need


def devios_paths(tree, skip):
    own = set()
    for root, dirs, names in os.walk(os.path.join(tree, "data")):
        for n in names:
            own.add("/" + os.path.relpath(os.path.join(root, n), os.path.join(tree, "data")))
    for fn in os.listdir(os.path.join(tree, "pkg")):
        if not fn.endswith(".pkg") or fn[:-4] in skip:
            continue
        txt = open(os.path.join(tree, "pkg", fn)).read().replace("\\\n", " ")
        for ln in txt.splitlines():
            if ln.split("=", 1)[0].strip() == "files":
                own.update(w.split("=", 1)[0] for w in ln.split("=", 1)[1].split() if w.startswith("/"))
    mo = os.path.join(tree, "kernel", "mod", "outputs.txt")
    if os.path.exists(mo):
        own.update(ln.split()[1] for ln in open(mo) if len(ln.split()) == 2)
    return own


def addon_files(a, ad, app, pk, prov, chosen, base, base_links, own):
    """the files of an add-on app that alpine-base and the other apps do not have, by DeviOS package"""
    got, missing = apkclosure.closure(ad["roots"], pk, prov)
    if missing:
        sys.exit("alpinepkg: unresolved: " + " ".join(sorted(missing)))
    names = sorted(n for n in got if n not in chosen and n not in PROVIDED and n not in ad["skip"])
    log("%s: %d packages in the closure, %d of them new: %s" % (app, len(got), len(names), " ".join(names)))
    files, links, owner = read_apks(got, names, a.cache, a.store)
    needed = set(ad["keep"])
    for disk, f in files.items():
        if ".so" in disk or "/bin/" in disk:
            e = elf_names(os.path.join(a.store, f["sha"]))
            if e:
                needed.update([e[0]] if e[0] else [])
                needed.update(e[1])
    aim = lambda d: posixpath.normpath(posixpath.join(posixpath.dirname(d), links[d]))
    out, carried = dict(files), set()
    for disk in sorted(links):              # as above: a link becomes a copy only where something asks for its name
        tgt = aim(disk)
        for _ in range(8):
            tgt = aim(tgt) if tgt in links else tgt
        name = posixpath.basename(disk)
        if name == "cacerts":
            out[disk] = dict(java_cacerts(os.path.join(a.tree, "data", CA_BUNDLE), a.store), apk=owner[disk])
        elif "/legal/" in disk:
            log("left out %s: the same text as %s" % (disk, links[disk]))
        elif tgt in files and (name in needed if ".so" in name else files[tgt]["size"] <= SMALL):
            out[disk] = dict(files[tgt], apk=owner[disk])
            carried.add(tgt)
        else:
            log("left out %s: a link to %s nothing asks for" % (disk, links[disk]))
    for disk in sorted(out):
        why = None
        if disk in carried and ".so" in disk and posixpath.basename(disk) not in needed:
            why = "a real file nothing names; a kept link carries it"
        elif disk in own or disk in base:
            why = "DeviOS or alpine-base ships this path"
        elif disk.startswith(REFUSED) or any(c in disk for c in " \t=\\\"'") or "//" in disk:
            why = "a path the updater or .pkg syntax refuses"
        if why:
            log("left out %s: %s" % (disk, why))
            del out[disk]
    group = {n: g for g, v in ad["groups"].items() for n in v[3]}
    res = {g: {} for g in list(ad["groups"]) + [ad["pkg"][0]]}
    for d, f in out.items():
        res[group.get(f["apk"], ad["pkg"][0])][d] = f
    for g, fl in res.items():
        log("%s: %d files, %.1f MB" % (g, len(fl), sum(f["size"] for f in fl.values()) / 1e6))
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tree")
    ap.add_argument("cache")
    ap.add_argument("--app", action="append", choices=sorted(list(APPS) + list(ADDON)),
                    help="an app to package (repeat it; alpine-base holds what all of them need)")
    ap.add_argument("--store", default="build/alpine/store")
    ap.add_argument("--extra", nargs="*", default=[], help="more packages for alpine-base (fonts: Alpine's "
                    "firefox depends on none, and DeviOS's own font is not one fontconfig reads)")
    a = ap.parse_args()
    a.app = a.app or ["firefox"]
    addon = [x for x in a.app if x in ADDON]
    a.app = [x for x in a.app if x in APPS]
    with tempfile.TemporaryDirectory() as td:
        pk, prov = apkclosure.parse(index_files(a.cache, td))
    chosen, missing = apkclosure.closure(a.app + a.extra, pk, prov)
    if missing:
        sys.exit("alpinepkg: unresolved: " + " ".join(sorted(missing)))
    names = sorted(n for n in chosen if n not in PROVIDED)
    log("%s: %d packages in the closure, %d after DeviOS's provided set" % (" ".join(a.app), len(chosen), len(names)))
    os.makedirs(a.store, exist_ok=True)
    files, links, sym_owner = read_apks(chosen, names, a.cache, a.store)
    # who names which libraries
    needed, soname_of = set(), {}
    for disk, f in files.items():
        if ".so" in disk or "/bin/" in disk or any(disk.startswith("/usr/lib/" + x + "/") for x in a.app):
            e = elf_names(os.path.join(a.store, f["sha"]))
            if e:
                if e[0]:
                    needed.add(e[0])
                    soname_of[disk] = e[0]
                needed.update(e[1])

    def final(p, depth=0):
        if p in links and depth < 16:
            t = links[p]
            return final(t if t.startswith("/") else posixpath.normpath(posixpath.join(posixpath.dirname(p), t)), depth + 1)
        return p

    kept, dropped = {}, []
    for disk in sorted(links):
        tgt = final(disk)
        base = posixpath.basename(disk)
        if tgt not in files:
            dropped.append((disk, "points at a directory or nothing (%s)" % links[disk]))
        elif ".so" in base and base not in needed:
            dropped.append((disk, "a library name nothing asks for"))
        elif ".so" in base and posixpath.dirname(disk) not in ("/lib", "/usr/lib") and \
                any(d + "/" + base in files or d + "/" + base in links for d in ("/lib", "/usr/lib")):
            dropped.append((disk, "the loader finds this name in /lib or /usr/lib"))
        elif ".so" not in base and files[tgt]["size"] > SMALL:
            dropped.append((disk, "a large non-library link"))
        else:
            kept[disk] = dict(files[tgt], apk=sym_owner[disk])
    carried = {final(d) for d in kept}
    for disk in sorted(files):
        f, base = files[disk], posixpath.basename(disk)
        if (disk in carried and ".so" in base and f["size"] > BIG and base not in needed
                and not any(disk.startswith("/usr/lib/" + x + "/") for x in a.app)):
            dropped.append((disk, "a real file nothing names; a kept link carries it"))
            del files[disk]
    files.update(kept)
    gs = compile_schemas(files, a.store)
    if gs:
        files[SCHEMAS + "gschemas.compiled"] = gs
    mine = {"alpine-base"} | {APPS[x][0] for x in a.app}
    for x in addon:
        mine |= {ADDON[x]["pkg"][0]} | set(ADDON[x]["groups"])
    own = devios_paths(a.tree, mine)
    for disk in sorted(files):
        if disk in own:
            dropped.append((disk, "DeviOS ships this path"))
        elif disk.startswith(REFUSED) or any(c in disk for c in " \t=\\\"'") or "//" in disk:
            dropped.append((disk, "a path the updater or .pkg syntax refuses"))
        else:
            continue
        del files[disk]
    for disk, why in dropped:
        log("left out %s: %s" % (disk, why))
    base_f = sorted(d for d in files if files[d]["apk"] not in a.app)
    app_f = {x: sorted(d for d in files if files[d]["apk"] == x) for x in a.app}
    size = lambda fl: sum(files[d]["size"] for d in fl)
    log("alpine-base: %d files, %.1f MB; %s; %d links kept as copies, %d paths left out" % (
        len(base_f), size(base_f) / 1e6, "; ".join("%s: %d files, %.1f MB" % (APPS[x][0], len(app_f[x]),
        size(app_f[x]) / 1e6) for x in a.app), len(kept), len(dropped)))
    more = {}                               # DeviOS package -> its files
    for x in addon:
        more.update(addon_files(a, ADDON[x], x, pk, prov, chosen, files, links, own))
    listed = os.path.join(a.tree, "pkg", "alpine-files.txt")
    with open(listed) as f:                 # Debian's libraries of app-discord (tools/discord/mkpkg.py), the fonts (fontpkg.py), dev-gnu's musl-dev (gnupkg.py),
        # mesa-nvk's NVK (nvkpkg.py), lib-vulkan-intel's anv (vkpkg.py) and the NVIDIA add-ons stay
        debian = [ln for ln in f if " debian/" in ln or " fonts/" in ln or " gnu/" in ln or " nvk/" in ln or " vk/" in ln or " devios/" in ln]
    with open(listed, "w") as f:
        f.write("# pkg/alpine-files.txt -- written by tools/alpine/alpinepkg.py: the Alpine bytes of\n"
                "# alpine-base and %s (<disk path> <size> <sha256> <mode> <apk>); the deployer puts\n"
                "# %s/<sha256> in the release for each (pkg/*.pkg list them as @deployer)\n" % (
                    " ".join([APPS[x][0] for x in a.app] + sorted(more)), a.store))
        every = dict(files)
        for fl in more.values():
            every.update(fl)
        for d in sorted(every):
            x = every[d]
            f.write("%s %d %s %s %s\n" % (d, x["size"], x["sha"], x["mode"], x["apk"]))
        f.writelines(debian)

    def pkgfile(name, kind, summary, depends, app, exe, extra, fl):
        body = ["# pkg/%s.pkg -- written by tools/alpine/alpinepkg.py from Alpine v3.25 (verified apks);" % name,
                "# its Alpine files come from the deployer (pkg/alpine-files.txt), at Alpine's own paths.",
                "name     = " + name, "kind     = " + kind, "summary  = " + summary, "section  = " +
                ("Apps" if kind == "app" else "System"), "required = 0", "default  = 0", "depends  = " + depends]
        if app:
            body.append("app      = " + app)
            body.append("exec     = " + exe)
        ent = extra + ["%s=@deployer" % d for d in fl]
        body.append("files    = " + " \\\n           ".join(ent))
        with open(os.path.join(a.tree, "pkg", name + ".pkg"), "w") as f:
            f.write("\n".join(body) + "\n")

    pkgfile("alpine-base", "lib", "Alpine Linux v3.25 libraries and data for Alpine apps (musl, GTK, Mesa, ffmpeg, fonts)",
            "core", None, None, [], base_f)
    for x in a.app:
        name, app, exe, dname, summary = APPS[x]
        desk = "/usr/share/applications/%s.desktop" % dname
        extra = ["%s=data%s" % (desk, desk)] if os.path.exists(os.path.join(a.tree, "data" + desk)) else []
        if x == "firefox":      # firefox-one: the add-on "DeviOS links", its prefs and its native messaging host's manifest
            for top in ("/usr/lib/firefox/browser/extensions", "/usr/lib/firefox/browser/defaults/preferences",
                        "/usr/lib/mozilla/native-messaging-hosts"):
                for dp, _, fs in sorted(os.walk(os.path.join(a.tree, "data" + top))):
                    for fn in sorted(fs):
                        d = os.path.join(dp, fn)[len(os.path.join(a.tree, "data")):]
                        extra.append("%s=data%s" % (d, d))
        pkgfile(name, "app", summary % pk[x]["V"].split("-")[0], "core alpine-base", app, exe, extra, app_f[x])
    for x in addon:
        ad = ADDON[x]
        for g, (kind, summary, dep, apks) in ad["groups"].items():
            v = next((pk[n]["V"].split("_")[0] for n in apks if n.startswith("openjdk")), "")
            ent = ["/usr/bin/java=data/usr/bin/java"] if g == "java-common" else []
            pkgfile(g, kind, summary % v if "%s" in summary else summary, dep, None, None, ent, sorted(more[g]))
        name, app, exe, dname, summary = ad["pkg"]
        ent = ["/%s=data/%s" % (p, p) for p in ("usr/bin/prism", "usr/share/PrismLauncher/devios.cfg", "usr/share/PrismLauncher/bin/xdg-open",
                                                "usr/share/applications/%s.desktop" % dname)]
        pkgfile(name, "app", summary % pk[x]["V"].split("-")[0], ad["depends"], app, exe, ent, sorted(more[name]))


if __name__ == "__main__":
    main()
