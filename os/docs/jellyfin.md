# Jellyfin

Jellyfin is a media server: it serves your films and series to every screen in the house through a web page. DeviOS can run it through the
[Linux layer](linux-programs.md). This document is for people who want a DeviOS computer to be their media server, and for developers who want to know what
the Linux layer needed for it.

The package `app-jellyfin` holds only DeviOS's part: a small service, `dv-jellyfin`, that keeps Jellyfin running, and a Start menu entry. Jellyfin itself,
its web page, its FFmpeg and .NET 10 come from Alpine Linux's catalog when you install the package ([packages-alpine.md](packages-alpine.md)).

## Using it

1. Install it: Software > Programs > **Jellyfin**, or in a Terminal:

   ```
   pkg install app-jellyfin
   ```

   The package names Alpine's `jellyfin` and `jellyfin-web` (`apk:` in its `depends`), and the updater's daemon fetches them from the catalog with what they
   need: `jellyfin-ffmpeg` and .NET 10 (`aspnetcore10-runtime`). That is about 150 MB the first time.
2. The service starts by itself as soon as all of Alpine's parts are there, and from then on with every start of DeviOS.
3. Open Start menu > **Jellyfin**. It opens `http://127.0.0.1:8096/` in your default browser. Other devices in the house reach it at
   `http://THIS-COMPUTER:8096/`. Jellyfin's own first-start wizard asks for an account and your libraries.

| Command | What it does |
|---|---|
| `dv-jellyfin on` | switches Jellyfin on (the default once the package is in) |
| `dv-jellyfin off` | stops Jellyfin and keeps it off, also after a restart |
| `dv-jellyfin status` | how it goes: off, waiting for Alpine's parts, waiting for a folder, running, restarting |

**`/etc/devios/jellyfin.conf`:**

```
ON=1
NEED=/media/films /media/series
```

`ON=0` keeps it off; with no file it is on. `NEED=` names folders that must exist and not be empty before Jellyfin starts: the drives with your media. This
is what Linux's `RequiresMountsFor` does. A library scan of a drive that has not come up yet would mark everything on it as missing.

**Media on NTFS drives:** DeviOS mounts NTFS read-only unless you allow writing in Settings. Jellyfin only needs to read the media. With "save artwork and
NFO files into media folders" off (Jellyfin's default) it never writes there. Its own state is on DeviOS's ext4 drive.

## How it runs

| Part | What |
|---|---|
| [`pkg/app-jellyfin.pkg`](../pkg/app-jellyfin.pkg) | the package, never installed by default |
| `/usr/bin/dv-jellyfin` ([`user/jellyfin/jf_main.c`](../user/jellyfin/jf_main.c), [`mk/jellyfin.mk`](../mk/jellyfin.mk)) | the service, a boot job (`boot-jobs.d/jellyfin`). It waits until Alpine's files are there and every `NEED=` folder is ready, then starts `/usr/lib/jellyfin/jellyfin`. It starts Jellyfin again after it ends (5 s, longer after runs shorter than two minutes). To stop: SIGTERM, 30 s, then SIGKILL. A new version of the service takes over without stopping Jellyfin. When the package is removed it stops Jellyfin; the state stays |
| folders | `--datadir /var/lib/jellyfin` (its config in `/var/lib/jellyfin/config`), `--cachedir /var/cache/jellyfin`, `--logdir /var/log/jellyfin`, `--webdir /usr/share/webapps/jellyfin-web`, `--ffmpeg /usr/lib/jellyfin-ffmpeg/ffmpeg`. These are the folders Jellyfin uses on Linux, so an existing installation's state can be copied over as it is |
| environment | `TMPDIR=/var/cache/jellyfin/tmp` (DeviOS's `/tmp` is a small memory file system), `DOTNET_EnableDiagnostics=0`, `DOTNET_CLI_TELEMETRY_OPTOUT=1` |
| logs | what Jellyfin prints goes to `/var/log/jellyfin/console.log` (5 MB, then the old one is `console.log.1`), with Jellyfin's own logs beside it. The kernel log gets only `jellyfin: started`, `ended` and `stopped` lines, because Jellyfin's output contains the names of films and people |
| user | Jellyfin runs as root, like DeviOS's other services. It reads the media and writes only its own folders |
| state file | `/run/dv-jellyfin.state` (what `status` shows) |

## What the Linux layer needed for it

| Where | What |
|---|---|
| core (`kernel/proc.h`, `proc.c`) and `linux.ko` | **8192 open files a program instead of 256.** .NET keeps every assembly it loaded open; Jellyfin reached file 255 and failed to load the next assembly. Files above 256 live in blocks of 256 that a process gets when it needs them, so `struct proc` keeps its layout and the change could go in as a live patch. `RLIMIT_NOFILE` reports soft 1024 (the size of `select`'s `fd_set`) and hard 8192 |
| `linux.ko` ([`ux_netlink.c`](../kernel/addons/linux/ux_netlink.c), [`ux_sock.c`](../kernel/addons/linux/ux_sock.c)) | **`AF_NETLINK` / `NETLINK_ROUTE`**: dumps of interfaces, addresses and the default route, which musl's `getifaddrs` and `if_nameindex` use. Without it .NET saw no network interface. Fenced programs still get `EAFNOSUPPORT` |
| `linux.ko` | **`/sys/devices/system/node`** (one node with every CPU). Without it libnuma, used by x265, found no node, and x265 encoded without its thread pool |

Seen and left as they are: `mknod` is missing (only .NET's debugger pipes want it; `DOTNET_EnableDiagnostics=0` turns those off); `inotify` gives no
events, so Jellyfin's "real time monitoring" sees nothing and new files arrive with the scheduled library scan; `copy_file_range` is missing (.NET falls
back).

## Moving an existing Jellyfin from Linux

Because the folders are the same, the state of a Jellyfin on Linux can move over:

1. Install `app-jellyfin` and run `dv-jellyfin off`, so it does not start an empty server first.
2. **Make the media appear at the same paths** as on Linux, for example with symbolic links from the old mount points to where DeviOS mounts the drives.
   Then every path in Jellyfin's database stays right. Put those paths in `NEED=`.
3. **Stop Jellyfin on Linux** (`systemctl stop jellyfin`), so the database is consistent, and copy `/var/lib/jellyfin` to DeviOS's `/var/lib/jellyfin`
   (over the network, or through a drive). The cache can stay behind.
4. **Turn hardware acceleration off** in `config/encoding.xml` before the first start: `<HardwareAccelerationType>none</HardwareAccelerationType>` and
   `EnableHardwareEncoding` false. DeviOS has no VAAPI or QSV (below). The FFmpeg path comes from the command line.
5. `dv-jellyfin on`. A newer Jellyfin migrates an older database by itself and keeps a backup in `data/SQLiteBackups`. Try it on a copy first if you can.
6. Sign in, look at a few films and series (watched marks, "continue watching"), and run a library scan. With the same paths, nothing is added twice.

Keep the Linux copy until you are happy: going back is `systemctl start jellyfin` there.

## Limits and known problems

- **Transcoding runs on the processor only** (x264, x265). A six-core processor manages a few 1080p H.264 transcodes at once; 4K HEVC sources are heavy.
- **No hardware transcoding.** For VAAPI or QSV on Intel graphics DeviOS would need a render node with i915's interface (the [Intel driver](intel-driver.md)
  drives only the display today): buffer objects, contexts, `execbuffer2` on the video engines, the GuC/HuC firmware, fences, and dma-buf so FFmpeg can
  hand frames between decode, scaling and encode. On top of that, Alpine's `intel-media-driver`, `libva` and `onevpl-intel-gpu`. None of it exists yet.
- New files appear with the scheduled scan, not at once (no `inotify` events).
- It has been tried with a small test library only.
