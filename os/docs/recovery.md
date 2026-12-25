# Recovery mode

A full-screen, keyboard-only-usable Recovery screen in the teal look, for when DeviOS does not start as it
should. Nothing in it erases the drive or the owner's files; every step that changes something asks once.

## The parts

| Part | What it does |
|---|---|
| `kernel/recovery.c` (core, small) | Counts starts that never reached the desktop, reads the F8 key and the one-shot flag, picks the mode (normal, recovery, safe), says which add-ons may load, starts the recovery program |
| `dv-recovery` (`user/recovery/`, package `pkg-recovery`) | The screen itself, on `/dev/fb` and `/dev/input` (no compositor, no shell); has the updater's code inside, so it checks signatures by itself; also `dv-recovery check|repair|back|status|...` in a terminal |
| The kept set `/var/lib/devios/recovery/kept-<abi>/` | The last add-ons (Linux layer, USB, network), network programs, font and `dv-recovery` that had a good start, with their own signed manifest. No update writes there; `dv-recovery --keep` (a boot job) renews it after a good start, only from files that match the signed manifest |

## Ways in

1. **F8** at start, tapped or held, until the desktop shows. The boot animation says "F8: Recovery".
2. **Start menu > Restart > Restart into Recovery**, and Settings > Power. They write `/var/lib/devios/recovery/want` and restart.
3. **By itself** after 3 starts in a row without a working desktop (compositor and shell up for 10 s), and at once
   when the compositor or the shell cannot be started in a running system.

The counter is `/var/lib/devios/recovery/starts`. It goes back to 0 when the desktop has worked for 10 s
and when the Recovery screen shows (so a restart from there gets three tries again).

## What is broken, and how Recovery still comes up

| Broken | Way through |
|---|---|
| Compositor, shell, a shared library, the session | Not used: `dv-recovery` is static and draws on `/dev/fb` itself |
| Graphics driver, sound, sensors, any other add-on | Not loaded: Recovery loads only the Linux layer, disk, USB, keyboard and network; the picture stays on the start-up display mode |
| Newest `linux.ko`, network or USB add-on | The kept set is loaded first; what it lacks comes from the installed set |
| `net.ko`, installed and kept | Recovery opens and works without a network; repair then says there is none |
| `dv-recovery` itself | The kernel starts the kept copy when the installed one ends or does not draw in 10 s |
| Package list, installed manifest | The program checks the signature; if it fails it takes the feed's copy, the previous version's or the kept one |
| Font | The built-in face |
| All of the above | The text rescue screen, as before |

**Not survived:** a *confirmed* kernel that dies before it can read the drive (the USB stick is the way then), and a
damaged `update-key.pem` (the kernel then trusts no add-on; `check` reports it).

## The entries

- **Start DeviOS normally**: a restart, the only way that brings every add-on back in order.
- **Go back to the previous version**: files, package list and kernel together, names the build. The version left behind is
  kept in the same form (`previous/` is swapped, not emptied), so the same entry then says "Go forward again to ...".
  An interrupted run continues where it stopped. The kernel goes through a slot try like any new one.
- **Start without my own changes** (only there when the owner changed DeviOS with DeviBuilder): every file is DeviOS's own again, the core
  too, from `/var/lib/devios/own/orig` with no network; the changes' source stays with DeviBuilder. `dv-recovery own-back` in a terminal. How: `docs/keeper.md`.
- **Safe start**: once. The same add-ons as Recovery, default look, no saved session, no boot jobs.
- **Check and repair**: every file of the installed release against the signed manifest. Broken or missing ones come from the
  kept set, else from the feed; a file is put in place only if its SHA-256 is the manifest's. Settings files the owner
  changed are left alone. What was replaced is kept in `recovery/replaced/`.
- **Check the drive** (ext4 drives only): e2fsck looks at the drive DeviOS runs from while nothing may write to it, and repairs it after a question.
- **Moving this drive to ext4**: no entry. `dv-recovery next ext4` asks for it; the next start of Recovery does it by itself and restarts.
- **Reset settings**: look, saved session and network, each on its own. Moved to `recovery/old-settings/`, not deleted. Never `/home`.
- **What went wrong**: the last crash report and last failed start in plain words; L shows the log.
- **Terminal**: the text rescue shell; `exit` returns. **Restart**, **Shut down**.

## Its log

- A Recovery session's log is in `/var/lib/devios/recovery/log.txt`, the three before it in `log.1.txt` to `log.3.txt` (mode 600). A small
  process of `dv-recovery` writes it once a second, through the Terminal too, until the restart ends it.

## Limits

- F8 pressed late, when the drivers are in already, changes no driver that was loaded. If the newest `net.ko` or
  `linux.ko` is the broken part, choose Restart into Recovery (or press F8 earlier) and the kept ones are used.
- Files of Alpine packages are not in DeviOS's signed manifest, so check and repair do not look at them.
- Repair needs the network for files the kept set lacks.
- A new core gets one try. If the owner asked for Recovery during it, a restart from there gives it another one. If Recovery
  opened because the new core never showed its desktop, the try has failed: any restart brings the old version back.
