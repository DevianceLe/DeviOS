# Recovery

Recovery is a full-screen page for the moments when DeviOS does not start as it should. It can go back to the previous version, check and
repair DeviOS's files and the drive, reset settings, and open a terminal. Nothing in it erases the drive or your files, and every step that
changes something asks once first. It is there on an installed DeviOS; a DeviOS that runs from its image has nothing to repair.

## Getting there

1. **F8** while the computer starts, tapped or held, until the desktop shows. The boot animation says "F8: Recovery".
2. **Start menu > Restart > Restart into Recovery**, or Settings > Power. Both write a one-time request and restart.
3. **By itself** after three starts in a row that never reached a working desktop (the compositor and the shell up for 10 seconds), and at once
   when the compositor or the shell cannot be started in a running system.

The count of unfinished starts goes back to 0 when the desktop has worked for 10 seconds, and when Recovery shows, so a restart from there gets
three tries again.

The keyboard works everywhere: Up and Down choose, Enter opens, Esc goes back. The mouse works too.

## The entries

| Entry | What it does |
|---|---|
| **Start DeviOS normally** | Restarts. It is the only way that brings every add-on back in its proper order. |
| **Go back to the previous version** | Files, package list and kernel together, and it names the build. The version you leave is kept, so the same entry then says "Go forward again". A run that was cut off goes on where it stopped. The kernel gets one try in its slot like any new one ([core-slots.md](core-slots.md)). |
| **Safe start** | Once: the same few add-ons as Recovery, the default look, no saved session, no boot jobs. |
| **Check and repair DeviOS** | Every file of the installed release against its signed list. A broken or missing one comes from Recovery's kept copies, or else from the update feed, and only when its SHA-256 is the list's. Settings files you changed are left alone. What was replaced is kept in `/var/lib/devios/recovery/replaced/`. |
| **Check the drive** | ext4 drives only: `e2fsck` looks at the drive DeviOS runs from while nothing may write to it, and repairs it after a question ([ext4-root.md](ext4-root.md)). |
| **Undo all DeviBuilder changes to DeviOS** | Only there when you changed DeviOS with DeviBuilder: every part becomes DeviOS's own again, with no network ([keeper.md](keeper.md)). The apps you made stay. |
| **Reset settings** | The look, the saved session and the network, each on its own. The old files are moved to `/var/lib/devios/recovery/old-settings/`, not deleted. `/home` is never touched. |
| **What went wrong** | The last crash and the last start that failed, in plain words. **L** shows the log. |
| **Terminal** | The text rescue shell; `exit` comes back. |
| **Restart**, **Shut down** | |

### In a terminal

The same work, without the screen:

```
dv-recovery status                 the installed build, and whether you can go back or forward
dv-recovery check | repair         check DeviOS's files, or check and repair them
dv-recovery drive [repair]         check the drive (ext4), or check and repair it
dv-recovery back                   go back to the previous version (or forward again)
dv-recovery wrong                  what went wrong
dv-recovery reset look|session|network
dv-recovery next recovery|safe|normal|ext4    what the next start does
dv-recovery own                    DeviBuilder's changes to DeviOS
dv-recovery own-back [--list|--yes]           undo them
```

`dv-recovery next ext4` asks for the move of an XFS drive to ext4 at the next start ([ext4-root.md](ext4-root.md)); `next normal` takes such a
request back.

## How it still comes up when something is broken

| Broken | The way through |
|---|---|
| The compositor, the shell, a shared library, the session | Not used: `dv-recovery` is a static program that draws on `/dev/fb` itself and reads `/dev/input` |
| The graphics driver, sound, sensors, any other add-on | Not loaded: Recovery loads only the Linux layer, the disk, USB, the keyboard and the network; the picture stays in the mode the firmware set |
| The newest `linux.ko`, network or USB add-on | The kept set (below) is loaded first; what it lacks comes from the installed set |
| The network add-on, installed and kept | Recovery opens and works without a network; repairs that need the feed say there is none |
| `dv-recovery` itself | The kernel starts the kept copy when the installed one ends or draws nothing for 10 seconds |
| The package list or the installed list | The signature is checked; when it fails, the feed's copy, the previous version's or the kept one is used |
| The font | The kernel's own face |
| A new kernel that panics or hangs | The kernel slots go back to the old one and Recovery says what happened. A new kernel on its one try that shows no desktop within 90 seconds is given up by itself: the computer restarts into the old one |
| All of the above | The text rescue screen |

**Not survived:** a kernel that was already confirmed and dies before it can read the drive (start from a USB stick or the network then), and a
damaged `/etc/devios/update-key.pem` when you run your own feed (the kernel then trusts no add-on; `dv-recovery check` says so).

## How it works

| Part | What it does |
|---|---|
| [`kernel/recovery.c`](../kernel/recovery.c), in the core | Counts the starts that never reached the desktop, reads F8 and the one-time request, picks the mode (normal, safe or Recovery), says which add-ons may load, and starts the Recovery program and, if needed, its kept copy. All of this is decided before the Linux layer is loaded, so it has to be in the core. |
| `dv-recovery` ([`user/recovery/`](../user/recovery/rec_main.c), package `pkg-recovery`) | The screen and every repair. It has the updater's code inside, so it checks signatures by itself. |
| The kept set, `/var/lib/devios/recovery/kept-<abi>/` | The last add-ons (Linux layer, USB, network), network programs, font and `dv-recovery` that had a good start, with their own signed list. No update writes there; `dv-recovery --keep`, a boot job, renews it after a good start, only from files that match the signed list. |

Files in `/var/lib/devios/recovery/`:

| File | |
|---|---|
| `want` | the one-time request ("recovery" or "safe"), read and deleted by the core |
| `starts` | `starts=N stage=S build=B`: unfinished starts in a row, this one included |
| `failed` | that line of the last start that did not finish |
| `log.txt`, `log.1.txt` to `log.3.txt` | the log of this Recovery session and the three before (mode 600), written once a second until the restart |

Going back keeps the version it leaves (`/var/lib/dvpkg/previous/` is swapped, not emptied), so it can always be undone. The code is in
[`lib/pkg/pkg.c`](../lib/pkg/pkg.c), which despite its folder is the updater that runs in Software and in Recovery
([updater.md](updater.md)).

Log lines: `recovery: normal start (N unfinished before it)`, `recovery: safe start`, `recovery: wanted (why)`, `recovery: F8`,
`recovery: starting PATH`, `recovery: screen up`, `recovery: the desktop works`.

## Limits

- F8 pressed late, when the drivers are in already, changes no driver that was loaded. If the newest network add-on or `linux.ko` is the broken
  part, choose Restart into Recovery, or press F8 earlier, so that the kept ones are used.
- The core's own list of add-ons for Recovery is older than the Intel I219 network card. `dv-recovery` loads that one itself, and it is in the
  kept set; a safe start runs no program that early, so a computer with an I219 has no network in a safe start.
- Files of Alpine packages are not in DeviOS's signed list, so check and repair do not look at them.
- Repair needs the network for files the kept set lacks.
- A new kernel gets one try. If you asked for Recovery during that try, a restart from there gives it another one. If Recovery opened because
  the new kernel never showed its desktop, the try has failed and any restart brings the old version back.
- If `dv-recovery` and its kept copy both cannot run, the log stays in memory only, and nothing is written to the drive.
