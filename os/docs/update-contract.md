# Your own update feed

DeviOS updates itself from an update feed: a few signed files on a plain web server. There is no update server behind DeviOS, and an image you
build from this repository carries no update key, so out of the box it never looks for updates. This page is for you if you want your own
computers to update from builds you make: how to make a key pair, what the feed holds, what the updater checks, and how an update reaches the
programs it changes. How the updater behaves on the computer is in [updater.md](updater.md); packages in [packages.md](packages.md).

## In short

1. Make a key pair. The private key stays with you; the public key goes into every DeviOS that should trust your feed.
2. Build DeviOS, and put its files on a web server as `files/<sha256>`, with a manifest `latest.json` that lists them.
3. Sign `latest.json`. Each computer checks the signature, the size and the SHA-256 of every file, and applies what changed.

## 1. The key pair

The signature is ECDSA on the curve P-256 with SHA-256. With OpenSSL:

```bash
openssl ecparam -name prime256v1 -genkey -noout -out update-signing-key.pem   # private: keep it safe, never in a repository
openssl ec -in update-signing-key.pem -pubout -out update-key.pem             # public
```

The public key (PEM, SubjectPublicKeyInfo) belongs at `/etc/devios/update-key.pem`:

- for every image you build from now on, copy it to `data/etc/devios/update-key.pem` before `make image` (`data/` goes onto the disk as it is);
- on a computer that is installed already, copy it to `/etc/devios/update-key.pem` as root.

The same key also vouches for the add-ons: an installed DeviOS loads an add-on only when the signed list of its release names it with its SHA-256.
Until the first update from your feed the installer's own list (`/var/lib/devios/update-files.txt`) counts instead. Keep the private key: without it
you cannot publish to computers that trust the public one.

## 2. Telling a computer where the feed is

`/etc/devios/update.conf`, one `key=value` a line:

```
url=http://my-server:8010/updates/
```

Without `url=` the updater asks the network's gateway on port 8010 (`http://<gateway>:8010/updates/`). `update.url=` in `/etc/devios/cmdline` and
`devios-update --url URL` (one run) do the same. The other lines of the file (`auto=`, `restart=`, `apps=`, `pause=`) are in [updater.md](updater.md).

## 3. What the feed holds

Plain HTTP, read only. Any web server that serves files will do (`python3 -m http.server` in the folder above `updates/` is enough to try it).

| Path below the feed's URL | Content |
|---|---|
| `latest.json` | the newest build's manifest (section 4) |
| `latest.json.sig` | its signature (section 5) |
| `files/<sha256>` | each file's bytes, named by its SHA-256 in 64 lowercase hex digits |
| `builds/<id>.json`, `builds/<id>.json.sig` | optional: older builds, for going back |
| `builds/index.txt` | optional: the builds the feed still has, newest first, one a line: `<id> <number> <built>`. Lines that begin with `#` count for nothing. Not signed: only the ids are used, and each build is checked by its own signed manifest |

The updater asks for `latest-full.json` first and takes `latest.json` when that is missing, so a simple feed needs only `latest.json`.

Answers need a `Content-Length`. An unknown path should get 404.

**Smaller downloads**, all optional; an updater works without them, and the files themselves stay the same:

| Path | Content |
|---|---|
| `latest.json.sha256`, `builds/<id>.json.sha256` | `<sha256> <size>` of the manifest's bytes: when it names the manifest the computer has, nothing more is fetched |
| `latest.json.gz`, `builds/<id>.json.gz` | the manifest, gzipped |
| `files/<sha256>.gz` | a file, gzipped; the manifest entry's `"gz": <size>` says it is there |
| `files/<new>.from-<old>` | a gzipped delta that turns the file `<old>` into `<new>`; the entry's `"delta": [{"from": "<old>", "size": n}]` lists them (at most 8). The format is described at `dd_unpack` in [`kernel/update.c`](../kernel/update.c) |

A changed file comes as a delta when the installed file's SHA-256 is one of its `from`s, else gzipped, else whole. Whatever way it came, it counts only when
its size and SHA-256 are the signed manifest's; any trouble falls back to the next way.

## 4. The manifest

```json
{
  "format": 1,
  "build": "8b1e91d5c3",
  "number": 12,
  "built": "2027-01-05 10:49:31",
  "notes": ["What changed", "..."],
  "files": [
    {"path": "/boot/kernel.bin", "size": 987136, "sha256": "...", "kind": "kernel"},
    {"path": "/usr/bin/dv-files", "size": 412000, "sha256": "...", "kind": "program"},
    {"path": "/usr/share/fonts/NotoSans-Regular.ttf", "size": 556216, "sha256": "...", "kind": "data"}
  ],
  "src": null
}
```

| Field | |
|---|---|
| `format` | 1 |
| `build` | the build's id: letters and digits, the same id `/etc/devios-release` holds (`build=<id>`). `tools/mkimage.py` uses the first 10 hex digits of the kernel's SHA-256 |
| `number` | optional: a build number for people ("Build 12"); `point` optionally adds a point release ("Build 12.1") |
| `built` | when, as text |
| `notes` | lines for "what is new" in Software |
| `files` | **every** file of the release, at the path it has on the installed system: absolute, sorted, each once |
| `src` | `{"size": n, "sha256": "..."}` of `/usr/src/devios.tar`, DeviOS's source for a rebuild on the computer (`devios-update --from-source`), or `null` |

`kind` says how a file is applied:

| kind | Files | How |
|---|---|---|
| `kernel` | `/boot/kernel.bin` | written into the other kernel slot, then a restart ([core-slots.md](core-slots.md)) |
| `boot` | `/boot/mbr.bin`, `/boot/stage2-disk.bin` | the boot code, then a restart |
| `release` | `/etc/devios-release` | written last, after everything else went in |
| `program` | the programs and commands (`/usr/bin/...`, `/bin/...`) | replaced at once; a program that runs is restarted (section 7) |
| `data` | everything else: add-ons (`.ko`), libraries, fonts, pictures, settings files | replaced at once |

A manifest may also carry packages: `"release": N`, `"pkg_format": 1` and `"packages": [{"name", "version", "kind", "manifest", "size"}]`, where `manifest`
is the SHA-256 of the package's own manifest, served as `files/<sha256>` like any file. Each entry of a package manifest must equal the release's `files`
entry of the same path, so the one signature on `latest.json` covers everything. With packages a computer keeps the packages you removed removed, and
add-ons and apps are swapped one package at a time; without them every file is simply brought to the manifest's state.
[packages.md](packages.md) describes the package files, and build.dv's step `packages` writes their manifests.

## 5. The signature

`latest.json.sig` is the ECDSA P-256 signature, with SHA-256, of `latest.json`'s exact bytes, DER-encoded as OpenSSL writes it:

```bash
openssl dgst -sha256 -sign update-signing-key.pem -out latest.json.sig latest.json
```

Sign every `builds/<id>.json` the same way. Change nothing in a manifest after signing it, not even a line break.

## 6. Making a feed from an image

The files of a release are exactly the files of the image. This script reads them out of an image made by `make image` (without `--install` or `--ask`)
with the readers of [`tools/mkmanifest.py`](../tools/mkmanifest.py), and writes a feed folder:

```python
#!/usr/bin/env python3
# mkfeed.py IMAGE FEED BUILD-ID  -- run from the os/ folder
import hashlib, json, os, sys, time
sys.path.insert(0, 'tools'); import mkmanifest as mm
img, feed, build = sys.argv[1:4]
os.makedirs(feed + '/files', exist_ok=True)
files = []
with open(img, 'rb') as f:
    for path, size, off in mm.read_manifest(img):
        if path.endswith('/') or path == '/etc/devios/autoinstall': continue
        f.seek((mm.DATA_LBA + off) * 512); data = f.read(size)
        sha = hashlib.sha256(data).hexdigest()
        open(f'{feed}/files/{sha}', 'wb').write(data)
        kind = ('kernel' if path == '/boot/kernel.bin' else
                'boot' if path in ('/boot/mbr.bin', '/boot/stage2-disk.bin') else
                'release' if path == '/etc/devios-release' else
                'program' if path.startswith(('/usr/bin/', '/bin/')) else 'data')
        files.append({'path': path, 'size': size, 'sha256': sha, 'kind': kind})
man = {'format': 1, 'build': build, 'built': time.strftime('%Y-%m-%d %H:%M:%S'), 'notes': [],
       'files': sorted(files, key=lambda e: e['path']), 'src': None}
open(feed + '/latest.json', 'w').write(json.dumps(man, indent=1) + '\n')
```

```bash
python3 mkfeed.py devios.img feed/updates "$(grep -o 'build=.*' build/image/devios.img/devios-release | cut -d= -f2)"
openssl dgst -sha256 -sign update-signing-key.pem -out feed/updates/latest.json.sig feed/updates/latest.json
cd feed && python3 -m http.server 8010
```

`/etc/devios-release` in the image holds the build id that `tools/mkimage.py` chose; give the manifest the same one. Keep the files of older builds in
`files/` for as long as a computer may still go back to them.

## 7. What the updater does with it

1. **Check:** fetch `latest-full.json` or `latest.json` and its signature, check the signature against `/etc/devios/update-key.pem`, and compare the build
   with `/etc/devios-release`. A build older than the installed one is refused unless it is asked for by name (`devios-update --to ID`, or going back).
2. **Fetch** only the files whose SHA-256 differs from the installed list, into `/var/cache/devios-update/`, each checked for its size and SHA-256.
3. **Apply:** each file goes to a temporary name and is renamed over the old one. Files the new release lacks are removed, except below `/home` and
   `/etc/devios/update.conf`. A settings file you changed is kept. A kernel goes into the other slot. Last, `/etc/devios-release` and the installed list.
   A journal (`/var/lib/dvpkg/apply/`) lets a start that finds a run cut off finish it first; after three tries everything goes back as it was.
4. **Restart what changed:**
   - a program that the update changed restarts right after its files are in, through the session manager, so its windows come back
     ([session.md](session.md)). A program with work that is not saved waits until it is saved or closed (the toolkit's `ui_app_set_unsaved()`, or a window
     title that begins with `*`);
   - an add-on is reloaded while the computer runs where it can be ([addons.md](addons.md));
   - the compositor and the shell take over once nobody has touched the computer for two minutes and no open program has unsaved work;
   - a new kernel or boot code needs a restart of the computer. By default it comes by itself when nobody has used the computer for two minutes, nothing
     runs that it would cut off (a virtual machine, an installation, a copy), and a notice was on the screen for a minute. With `restart=offer` it is only
     offered, and offered again every hour.

**The checks, once more:** a manifest whose signature does not verify is refused; a file whose size or SHA-256 differs from the manifest is refused; a
manifest that is not format 1, has no build id, no files, or a path that is not absolute and plain is refused.

## 8. Log lines

| When | Line |
|---|---|
| a check | `update: check <url> latest <id> installed <id>` |
| a new build | `update: available <id> files <n> fetch <bytes>` |
| fetched | `update: fetched <n> files <bytes> bytes in <ms> ms`, and `update: transferred ...` (how much came by delta, gzipped or whole) |
| applied | `update: applied <id> changed <n> removed <k> restart <yes\|no\|pending>` |
| the restart | `update: restart offered for <id>`, `update: restarting into <id>` |
| a failure | `update: FAILED <reason>` (a bad signature is a failure) |

`devios-update --status` shows the installed build, the feed and the state.

## Limits

- Plain HTTP: the signature, not the line, protects the files. Anybody on the way can see which build you fetch.
- No key, no updates: a computer without `/etc/devios/update-key.pem` never asks a server.
- The updater's manifest may be at most 4 MiB.
- There is no tool in this repository that publishes a feed for you; the script above is the smallest one that works.
