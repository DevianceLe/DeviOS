# NVMe drives

The add-on `nvme` drives NVMe drives (PCI class 01 08 02). It reads them all, and writes to one only when DeviOS lives on it
or when you allow it. This page is for you if you have an NVMe drive in a DeviOS computer, want to install DeviOS on one, or
want to change the driver. How DeviOS is installed on an NVMe drive is in [nvme-root](nvme-root.md).

It is our own code, written after the NVM Express base specification. It has run on a few drives and in QEMU.

## Using it

The package `mod-nvme` is not installed by default (an installation on an NVMe drive brings it). On another computer:

```
pkg install mod-nvme     # it loads by itself
dmesg | grep nvme        # found, ready in N ms, the names it gave
nvmeinfo                 # the drives, their health, what this start did with them
nvmeinfo test            # reads only: the first look at a real drive (about 8 s)
```

`nvmeinfo test [DISK] [SECONDS]` reads both ends of the drive, both copies of the partition table (checked by their
checksums), and up to 400 places of 1 MB each, once in one piece and once in small pieces into awkward buffers. It measures
the speed and shows the drive's own count of write commands before and after, so you can see that nothing was written. It
ends with "all good", or the line that is BAD.

**Names.** `nvme0n1` for the drive, `nvme0n1p1` for its partitions (major 259).

**What you see in Files.** A partition (or a whole drive) that holds ext4 is mounted **read only** at `/media/<name>`, so
Files shows it under its device name. Partitions with another file system (btrfs, LUKS, LVM, the EFI partition) are not
shown. NTFS partitions are handled by the NTFS add-on like on any other drive.

### Settings

In `/etc/devios/cmdline`:

| Setting | What it does |
|---|---|
| `nvme.mount=0` | no ext4 partition is mounted by itself |
| `nvme.timeout_ms=N` | how long a command may take before the controller is reset (default 30000; 200 to 120000) |
| `nvme.irq=0` | no interrupt: the driver only polls |
| `modules.blacklist=nvme` | the add-on is not loaded at all |

## Nothing is written unless allowed

Every disk in DeviOS starts read only, and `blk_write` and `blk_flush` pass only when the write gate is open for that disk
(`BLK_WRITABLE`, opened only by `blk_allow_write` in `../kernel/blk.c`). `nvme.ko` checks the flag once more itself. For an
NVMe drive the gate opens only:

- when DeviOS was started by UEFI from that very NVMe drive ([nvme-root](nvme-root.md)): its own two partitions;
- for one NTFS partition whose writing you allowed in Settings > Storage, never the whole drive;
- for a whole data drive you gave to DeviOS in Settings > Storage (never one with an EFI partition, Windows' recovery
  partition, an active MBR partition or a DeviOS installation);
- for QEMU's own test drives, named on QEMU's command line.

Everything else is refused, `mount -o rw`, `mkfs` and `swapon` included, and the log says `blk: write refused on ...`.
A crash report goes only to a drive DeviOS started from. The driver knows no command that changes a drive for good: no
format, no trim, no write zeroes, no firmware update, no feature with the "save" bit.

## How it works

`../kernel/addons/disk/nvme.c`; its head explains the design.

- **One queue pair** for reading and writing, 64 deep, plus the admin pair. The kernel issues commands under its big lock,
  so more pairs would carry no more. A call is cut into commands of at most 512 KiB (less when the drive's MDTS says so),
  which all run at once; many tasks can have commands running at the same time. A task sleeps while its commands run;
  whoever looks first takes finished ones off the completion queue: the waiting task, the interrupt (one MSI-X or MSI
  vector), or the next sender.
- **By the book:** MDTS, the doorbell stride, the ready time (CAP.TO, CRTO), 4 KiB pages. No host memory buffer: drives
  without memory of their own work without it (random reads over a large area are slower), and a drive writing into the
  computer's memory on its own account is not wanted when an add-on can be replaced or crash.
- **4096-byte sectors.** The block layer knows 512-byte sectors only. A drive formatted with 4096-byte sectors is shown with
  512-byte ones: what is not a whole sector of the drive goes through a bounce buffer (a write reads the sector first), as
  does a buffer that is not 4-byte aligned. The partition code finds a GPT that counts in 4096-byte sectors. An MBR on such
  a drive is not translated.
- **Trouble.** Start-up runs in a task of its own, so a drive that never gets ready holds up nothing. A command that takes
  longer than `nvme.timeout_ms`: the controller is switched off (which ends every command it had; if it does not even
  switch off, its bus mastering is taken away), started again, and the call is tried once more. Three such resets with
  nothing read in between, a controller that does not come back, or registers that read all ones: the drive is given up,
  every call fails at once (`nvme0: ... given up`), and its names go as soon as nothing is mounted from it. The computer
  goes on.
- **The mounts** of ext4 partitions go by themselves when the add-on is replaced or the drive is given up, unless a file is
  open on them. The ext4 add-on keeps a mount busy, so a new ext4 add-on takes over at the next start.
- **Names** are given by the core (`blk.c`, `part.c`); with an older core the add-on still works, but the drive is called
  `sdX`.

| File | What it is |
|---|---|
| `../kernel/addons/disk/nvme.c` | the driver: queues, commands, sectors, trouble, the read-only mounts |
| `../kernel/addons/disk/nvme_own.c` | the one way a drive becomes DeviOS's own: a UEFI start from it ([nvme-root](nvme-root.md)) |
| `../kernel/addons/disk/nvme_info.c` | the command `nvmeinfo` |
| `../kernel/blk.h` | the write gate and its rules |
| `../pkg/mod-nvme.pkg` | the package |

## Limits

- One queue pair: fast enough for a desktop, not for a server.
- No trim, so a DeviOS root on NVMe never tells the drive which blocks are free.
- Starting DeviOS from an NVMe drive needs UEFI (`devios.efi`); the BIOS start knows only SATA and IDE.
- Read speed through the file systems is limited by their read-ahead and by the cost of a system call (30 to 45 µs), not
  by the drive: large reads reach about 2 GB/s in QEMU, small 4 KB reads far less.
