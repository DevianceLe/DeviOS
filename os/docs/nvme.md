# NVMe drives (nvme.ko, package mod-nvme)

`kernel/addons/disk/nvme.c`; its head says how it works. `nvme_info.c` is its command `nvmeinfo`. Our own code, by the book: MDTS, doorbell stride, ready time
(CAP.TO, CRTO), 4 KiB pages, one queue pair of up to 64, no memory of the computer's for the drive, nothing with a "save" bit.

**Names.** `nvme0n1`, `nvme0n1p1` (major 259). The core gives them (blk.c, part.c, disk_int.h: small enough for a live patch, the ABI
hash stays). With a core that lacks the change the add-on works too, but the drive is called `sdb` .

**4096-byte sectors.** blk.h stays at 512; the add-on cuts and joins. part.c finds a GPT that counts in 4096-byte sectors.
An MBR table on such a drive is not translated.

## Nothing writes to it unasked

One exception: a drive that DeviOS lives on and was started from by UEFI ([nvme-root.md](nvme-root.md)). In every other start all of this holds.

- `blk_write` and `blk_flush` pass only when the disk is BLK_WRITABLE; nvme.ko checks that once more itself.
- `blk_allow_write` is the only place that opens it. For an NVMe drive every rule of blk.h fails: it is never the start drive (blk.c does
  not even compare its signature: a cloned drive has the same), never the installer's target (AHCI only), never removable. What is
  left is rule 4: QEMU's own drive, named on QEMU's fw_cfg.
- Who asks: the root's mount, crash reports, the boot area and slots, network boot once (all: the start drive); the installer; swap
  (own file, or a removable disk); mkfs (BLKROSET); `mount -o rw`. Tried from a shell on both test drives: write to the device,
  mkfs.xfs, swapon, mount -o rw. All refused, QEMU counted no write, no flush, no trim, the images stayed the same.
- A crash report cannot go there: nvme.ko's panic_write asks for the start drive too.
- **`mount -o rw` is refused too.** Writing by the owner's own act needs a new rule in `blk_allow_write`; there is none.
  Whoever changes `blk_install_target` (ext4 as the root, other installers) must leave BLK_BUS_NVME out.

## What is on it

A partition (or a whole drive) that holds ext4 is mounted read-only at `/media/<name>`, so Files shows it
(under its device name). `nvme.mount=0` on the command line turns that off. ext4.ko keeps the mount busy: a new ext4.ko takes over at the
next start. Partitions with another file system (btrfs, LUKS, LVM, the EFI partition) are not shown.

## The first try on the real drive

1. ext4.ko is a part of the start image, so a drive with ext4 is mounted (read-only) as soon as it is there; `nvme.mount=0` on the command line if nothing
shall be mounted at the first try. Then
   `pkg install mod-nvme` (not a default package); it loads by itself. `dmesg | grep nvme`: found, ready in N ms, names.
2. `nvmeinfo`: what it is, its health.
3. `nvmeinfo test`, 8 s: the ends, both copies of the partition table by their checksums, up to 400 places of 1 MB each read in one piece and
   in small ones into awkward buffers, speed, and the drive's own count of write commands before and after. "all good", or the line that is BAD.
4. If it does not get ready: the computer goes on, `nvme0: ... given up` says why. `modules.blacklist=nvme` keeps it out.
