# The updater: Software and devios-update

DeviOS updates itself, its programs and its kernel from an update feed that you run yourself ([update-contract.md](update-contract.md)). This page
is about the computer's side: the Software app, the `devios-update` command, the settings, going back to an earlier build, and when the computer
restarts. Without a feed and a key it does nothing: an image built from this repository never asks a server.

## Using it

- **Software** (Start menu) shows the installed build, what is new, and the button to update. Its history page lists every update and offers
  **Go back** to an earlier build. Settings > Updates has the same in short, and the switches below.
- A new build shows a notice and a mark on the taskbar's update button (not on the Simple desktop). By default it is fetched and installed by
  itself; you can keep working meanwhile.
- **The terminal:**

```
devios-update                 look for a newer build (the same as --check)
devios-update --apply         download and install the newest build; with --restart, restart right after it
devios-update --to ID         install build ID from the feed, also an older one
devios-update --builds        the builds this computer can go to
devios-update --rollback      go back to the build before the last update
devios-update --restart       restart now to finish an update
devios-update --status        the installed build, the feed, the state; while it works: "Now: <what> (<n>% of all)"
devios-update --auto on|off   automatic updates on or off
devios-update --pause day|week|off    no automatic update for that long
devios-update --check-files [--repair]   compare DeviOS's files with the signed list; --repair fetches the damaged ones again
devios-update --from-source   rebuild DeviOS here from its source (devios-rebuild), when the feed carries it
devios-update --url URL       use this feed for this run
```

## Settings

`/etc/devios/update.conf`, one `key=value` a line. Software and Settings write it too, and keep every other line as it is.

| Line | Default | |
|---|---|---|
| `url=` | the gateway, port 8010 | the feed ([update-contract.md](update-contract.md)) |
| `auto=1` or `auto=0` | 1 | automatic mode: look at start and about every two minutes while the network is up, fetch and install. With 0 Software still says when there is a new build, and waits for you |
| `restart=auto` or `restart=offer` | auto | whether a restart that an update needs comes by itself at a quiet moment, or is only offered |
| `apps=now` or `apps=wait` | now | "Restart apps right away after an update": programs that changed restart at once, or take their new files at their next start |
| `pause=<UNIX time>` | none | automatic mode neither looks nor fetches nor installs until then; "Update now" still works. More than 35 days ahead counts as no pause (a clock that jumped) |

`/etc/devios/cmdline` can hold `update.url=`, `update.auto=0|1` and `update.restart=offer`, and the timing knobs `update.every_s=` (115),
`update.restart_idle_s=` (120) and `update.remind_s=` (3600).

## When things restart

- **A program that an update changed** restarts right after its files are in, through the session manager, and its windows come back where the
  session can restore them ([session.md](session.md)). A program with work that is not saved waits: one that called the toolkit's
  `ui_app_set_unsaved(1)` (the Editor does), or one whose window title begins with `*` or `●` or has `[modified]`. It restarts within 3 seconds of the
  work being saved or the window closed.
- **The compositor** takes over once nobody has touched the computer for two minutes and no open program has unsaved work: the programs close the
  usual way, the new compositor starts, and they open again.
- **A new kernel or boot code** needs a restart of the computer. With `restart=auto` it comes when nobody has touched the computer for two minutes,
  nothing runs that it would cut off, and a notice was on the screen for a minute. A key, the mouse, "Not now", or something that begins calls it off
  until the next quiet time. With `restart=offer` it is only offered: one notice for each build, and the taskbar's button; it is offered again after an
  hour.
- **What holds a restart:** a program that plays or records sound; a command in the foreground of a Terminal; an installation, removal or copy; a disk
  or the network busy in the last minute; programs using half a processor or more; a full-screen window; a window whose title says it is not saved; a
  virtual machine. A program that has been busy without a break for hours stops counting, so one stuck program cannot keep an update away for ever.
  While a virtual machine runs, the restart is never done by itself, only offered. The whole list is at the head of
  [`user/software/sw_hold.c`](../user/software/sw_hold.c).
- The restart always goes through the normal shutdown, with its sound.

## Going back

"Go back", `devios-update --to ID` and `--rollback` install an earlier build's signed manifest, with these differences from an update:

- the updater's own program is the very last file, and it is all or nothing: a part that does not go in brings everything back;
- over another kernel nothing that runs is started again; it all comes with the restart, and the kernel gets one try in its slot like any new one. If
  that fails, the build you left comes back whole;
- when the kernel that goes in is the one that runs (a newer one was waiting for its first start), that one is taken back and no restart is needed;
- afterwards automatic mode leaves alone every build up to the one that was the newest then (`/var/lib/dvpkg/stay.txt`). "Update now" goes there all the
  same;
- a part you had added that the older build does not have is noted in `/var/lib/dvpkg/again.txt` and comes back with the next build that has it.
  `/home`, changed settings in `/etc` and the programs you installed from the catalog stay.

The build you leave is kept on the computer, so going forward again needs no server. Recovery has the same entry ([recovery.md](recovery.md)).

**A kernel that did not start:** the kernel reports `try-failed <id>`, and the updater takes that build back only when the slot block on the drive says
the same ([core-slots.md](core-slots.md)).

## Other behaviour

- **A run that was cut off** (power, crash): the journal `/var/lib/dvpkg/apply/` exists from the moment all files of a release are here until all of it is
  written. A start that finds it finishes that run first, without the network if it can; after three tries everything goes back as it was. Nothing
  else is installed meanwhile.
- **The check of the files** compares every file of the installed build with its signed list, in a process of its own that rests longer than it works.
  Files below `/etc` that have content are yours, not damage. The repair takes a good copy from this computer when there is one, else it fetches that
  file.
- **The server is away:** the state in Software stays what it was; `/var/lib/dvpkg/away.txt` notes since when. A server that answers nonsense is a
  failure.
- **Amounts** are bytes over the network: a file that comes as a delta or gzipped counts with that size, one that is on the computer already with 0.
- **A DeviOS that runs from its image** (not installed) applies an update in memory and leaves the boot code alone; a restart forgets it.

## Files on the computer

| Path | |
|---|---|
| `/etc/devios/update-key.pem` | the feed's public key |
| `/etc/devios/update.conf` | the settings above |
| `/etc/devios-release` | the installed build: `build=`, and with packages `release=` and `core=` |
| `/var/lib/devios/update-files.txt` | the installed files: `<path> <size> <sha256>`, written by the installer and kept current |
| `/var/lib/dvpkg/` | packages: `feed.json` and `.sig` (the last release applied), `installed/`, `state.json`, `previous/` (the build before), `history.txt`, the journal `apply/` |
| `/var/cache/devios-update/` | downloads |

## How it is built

| Part | Where |
|---|---|
| The updater: check, fetch, apply, signatures, devios-update | [`kernel/update.c`](../kernel/update.c) (despite its folder it runs in a program) |
| Packages, going back, the order of applying | [`lib/pkg/pkg.c`](../lib/pkg/pkg.c) |
| The daemon and the Software app, `dv-software` | [`user/software/`](../user/software/sw_main.c): `sw_back.c` going back, `sw_hold.c` when to restart, `sw_check.c` the file check, `sw_live.c` what an update can swap while the computer runs |
| The add-on loader's trust check in the kernel | [`kernel/modtrust.c`](../kernel/modtrust.c): the same manifest and signature code, built small |
| The kernel's side of slots and live swaps | [`kernel/addons/update/`](../kernel/addons/update/bootslot.c) ([core-slots.md](core-slots.md), [core-swap.md](core-swap.md)) |

`dv-software --daemon` runs for the whole session and does the automatic mode; Software's window and `devios-update` talk to it. Recovery has the same
code inside, so it can check and repair without the desktop.

## Limits

- Plain HTTP; the signature protects the files, not the line.
- One level of "previous" per package; older builds need the feed.
- Files of Alpine packages are not in DeviOS's signed list, so the file check does not look at them ([packages-alpine.md](packages-alpine.md)).
