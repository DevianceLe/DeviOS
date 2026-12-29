# DeviOS on ext4

A new install of DeviOS puts its root on ext4. XFS stays supported: a drive that an older DeviOS installed with XFS keeps working, and nothing
changes it by itself. This page says what a new drive looks like, how DeviOS starts from it, how Recovery checks it, and how an XFS drive can
become ext4 where it is.

## A new drive

[`kernel/mkfs_ext4.c`](../kernel/mkfs_ext4.c) formats it, in the installer and as the command `mkfs.ext4`. The result is what `mke2fs -t ext4` of
e2fsprogs 1.47 makes, without `resize_inode`, `orphan_file` and `metadata_csum_seed`:

- 4 KiB blocks, 256-byte inodes, extents, `64bit`, `flex_bg` (16 groups), `metadata_csum`, `sparse_super`;
- a journal of at most 256 MiB, the volume name "devios", 1% (at most 1 GiB) kept for root.

Block 0 is emptied first and the superblock written last, so a power cut in between leaves no file system rather than half of one. The journal is
zeros afterwards. The inode tables are **not** zeroed: each group's descriptor says how much of its table was never used, as `mke2fs` does with
`lazy_itable_init`, and Linux zeroes them later by itself.

- A new install, and "erase and install": ext4. An installed drive that the installer only brings up to date keeps the file system it has.
- `ext4.ko` lies in `kernel.bin` beside `xfs.ko`, because the root needs it before a file can be read. There is no separate package for it.

## Starting from it

- At start the kernel looks at the drive and mounts what is there. The log says `vfs: root is ext4 /dev/sda1` and
  `vfs: mounted /dev/sda1 on / type ext4`.
- **An ext4 root that cannot be mounted for writing is mounted read-only, and Recovery opens and says so.** Asked for read-only, `ext4.ko` goes on
  without a broken journal or group description. With a broken superblock whose copy does not agree it cannot; the repair then needs another
  computer or the install medium.
- Shutting down freezes every file system: `ext4.ko` empties its journal and marks the drive clean, as an unmount does.
- The magic number programs see (`df`, `stat -f`) is ext4's, 0xEF53.

## Recovery: "Check the drive"

On an ext4 drive Recovery has the entry **Check the drive**; in a terminal it is `dv-recovery drive` to check and `dv-recovery drive repair` to repair
([recovery.md](recovery.md)).

- The checker is Alpine Linux's own `e2fsck` with the libraries it needs, unchanged, in `/usr/lib/drive-check/` (package `drive-check`). It runs from a
  copy in memory and needs no network.
- Before it looks, everything waiting is written out and the drive is held read-only. After a check that changed nothing, writing goes on. **After a
  repair nothing can be written until the restart**, because the driver still has the old state in memory.
- It asks before it repairs. When `e2fsck` ends with status 12 (it may not repair and cannot go on), that counts as damage found.
- **These files are not in this repository** (they are someone else's programs). An image you build yourself has no drive check, and Recovery does not
  show the entry. To add it, put Alpine's `e2fsck` 1.47 and its libraries (from the packages e2fsprogs, e2fsprogs-libs, libcom_err, libblkid, libuuid,
  libeconf and musl, for x86_64) into `data/usr/lib/drive-check/` before you build: `e2fsck`, `ld-musl-x86_64.so.1`, `libext2fs.so.2`,
  `libcom_err.so.2`, `libe2p.so.2`, `libblkid.so.1`, `libuuid.so.1`, `libeconf.so.0` ([`user/recovery/rec_drive.c`](../user/recovery/rec_drive.c) lists them).
- XFS has no such check in DeviOS: the entry is not there on an XFS drive. `xfs_repair` needs a drive that is not mounted, so another computer.

## An XFS drive today

**Nothing happens to it by itself.** It stays XFS and starts from XFS. You decide whether it changes; there are two ways.

### A: copy, install anew, copy back

1. Copy everything to a second drive or another computer, with checksums, and compare the copy.
2. Install DeviOS anew: that erases the drive and makes ext4.
3. Copy back `/home`, `/etc/devios`, `/var/lib/devios` and your own programs.

Every file is there twice until step 2; from then on the copy is the only one, so read it back before.

### B: on the same drive, `dv-recovery next ext4`

As root in the Terminal:

```
dv-recovery next ext4
reboot
```

It needs nobody after that. `dv-recovery next normal` takes the request back before the restart.

**It refuses**, with a sentence, and nothing has changed, when the drive is not XFS; when the running kernel was live-patched, is on its first start, or
is not the one the drive starts with; when its bundle has no `ext4.ko`; when an update runs or waits for a restart; when a virtual machine runs; when the
drive check's files are missing; or when `drive-to-ext4 look` says no. When files lie where ext4 needs the room, it names each one: copy it and put the
copy in its place (`cp -p F F.new && mv F.new F`), then ask again. When it can be done, the kernel also goes into the other kernel slot, without a try,
so that both slots can start from ext4.

**The next start** goes straight to Recovery's page "Moving this drive to ext4" (keys and the mouse do nothing there):

1. The request is removed, and that is written, so it cannot run twice.
2. Nothing may write to the drive any more.
3. Every file as it lies on the drive goes into a list in memory: checksum, size, mode, owner, links, device, the three times. It is read through a second
   mount of the drive that begins with empty caches. Of `/swapfile` only size, mode and times.
4. `drive-to-ext4 look`, then `turn`, then `e2fsck -fn`, all from memory.
5. The new file system is mounted read-only beside it by the `ext4.ko` that will have it as its root, and every file is compared with the list. Nothing has
   written to it yet.
6. All right: it restarts into ext4. Anything wrong: `back`, `look` once more to see that the XFS is sound, the reason on the screen for a minute, and it
   restarts into XFS.

**If the power goes** in steps 1 to 4, the computer starts from XFS as before (in the last moment of `turn`: from ext4). In steps 5 and 6 it starts from
ext4 with every file; only the comparison did not finish. If Recovery's program is ended, the kernel starts it again and it goes back to XFS. The power
button counts as a power cut here.

**How it went** is one line in the log of the next start (`recovery: move: ...`, with counts and times and no file names), and
`/var/lib/devios/recovery/move-ext4.txt` with the reason, the names of files that differed and the log of that Recovery start. While no driver may
write, that note goes straight into the blocks of a file made before, which lie in the same place in both file systems.

### drive-to-ext4

[`user/install/to_ext4.c`](../user/install/to_ext4.c), installed as `/usr/lib/devios/drive-to-ext4` (package `pkg-recovery`). It is not a shell command and
does not start on a drive that is mounted for writing.

```
drive-to-ext4 look  DEV    can it be done? Writes nothing
drive-to-ext4 build DEV    writes everything of the new file system into blocks XFS has free; the drive is still XFS
drive-to-ext4 turn  DEV    build, read all of it back, then one write of one 4 KiB block makes it ext4
drive-to-ext4 back  DEV    that block as it was: XFS again, as long as nothing wrote to the ext4
```

- The files' bytes stay where they are; only what says where they lie is written anew, into free space. On an 8 GB disk it writes about 26 MiB.
- Until the last write the drive is a sound XFS. The switch is one write of one block, which also carries the old XFS start inside it. The head of the
  file explains each step and why no step can lose a file.
- It refuses instead of guessing: extended attributes, shared blocks (reflink), a journal with changes in it, damage of any kind, names that do not add up.
- ext4 needs a few fixed places (three blocks for every 8 GiB). If a file's data lies there, `look` names the file, which has to be copied and renamed over
  itself first. If something of XFS's own lies there (an inode, a tree, the log), it cannot be done on that drive. Blocks of `/swapfile` there are simply
  moved.
- The new file system keeps its first group descriptors at the start (`meta_bg`) and has one second superblock (`sparse_super2`). Linux and `e2fsck`
  know both.

**The computer has to run this release's kernel first, from a start and not from a live patch.** An older kernel cannot start from an ext4 drive;
`dv-recovery next ext4` checks that.

## For developers

| Where | What |
|---|---|
| [`kernel/vfs.c`](../kernel/vfs.c) | finds the root's file system instead of assuming one, and tells a file system's add-on "opened", "closed", "frozen", "fsync" and "check disk" |
| [`kernel/recovery.c`](../kernel/recovery.c) | opens Recovery when the root can only be read |
| [`kernel/addons/disk/ext4.c`](../kernel/addons/disk/ext4.c) | the driver |
| [`kernel/mkfs_ext4.c`](../kernel/mkfs_ext4.c) | the formatter, in the installer and as `mkfs.ext4` |
| [`user/recovery/rec_drive.c`](../user/recovery/rec_drive.c), [`rec_move.c`](../user/recovery/rec_move.c) | the drive check and the move in Recovery |
| [`user/install/to_ext4.c`](../user/install/to_ext4.c) | `drive-to-ext4` |

`/proc/devctl` takes `drive-ro on` (in Recovery only): what waits is written and the root becomes read-only. Never write `drive-ro off` after `turn`: the
XFS driver still has the old drive in memory.

## Limits

- No check of an XFS drive in DeviOS.
- A repair leaves the drive read-only until the restart.
- An ext4 drive is not offered a build older than the one that brought ext4, and does not take one: its kernel could not start from the drive.
- The move to ext4 was tried on fast virtual drives, not on a real hard disk.
