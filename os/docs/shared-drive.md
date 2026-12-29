# DeviOS beside another system on one drive

DeviOS can share a SATA drive with another system, for example Linux: it adds two partitions of its own and a menu entry, and leaves the rest
of the drive alone. A DeviOS on a shared drive starts by UEFI only, from the other system's start menu. This page is for you if you want to keep
the system you have and try DeviOS on the same drive. For an NVMe drive see [nvme-root.md](nvme-root.md); for the other ways to install,
[installing.md](installing.md).

> This changes the partition table of a drive that has your files on it. **Make a backup first.** Every step is made so that a power cut leaves
> the other system startable, but that was tried with test drives, not with yours.

## What it needs

- a SATA drive with 512-byte sectors,
- at least 17.3 GB on it that are **not in any partition**, in one piece (64 MiB for DeviOS's boot partition and 16 GiB for its root). Make
  another partition smaller first, with the other system's own tools,
- two free entries in the partition table, MBR or GPT,
- the EFI partition **on the same drive**, with systemd-boot as the start menu,
- Secure Boot off.

## Install it

1. Build the medium that asks: `make ask-image` makes `devios-ask.img` ([building.md](building.md)). It starts by a BIOS, or by UEFI from memory:
   `tools/mkmemdiskimg.sh devios-ask.img devios-ask-ram.img` makes the small form for that, and [`boot/efi/README.md`](../boot/efi/README.md) says
   how to start it with `options ram=`.
2. Start the computer from it. It shows the drives with model, size and serial number, and what lies on each. Choose one.
3. Press **B** for "beside what is there", then **Y** to confirm. (**W** takes the whole drive instead and wants the word **ERASE**.) Nothing is
   written before that.
4. When it is done, restart and choose DeviOS in the start menu.

The installer adds two partitions, the file `EFI/DeviOS/devios.efi` and the menu entry `loader/entries/devios.conf`. Nothing else changes.

Check `loader/loader.conf` afterwards: if it has no `default` line, systemd-boot may take DeviOS's entry as the default by its sorting.
`default linux.conf` (or whatever your system's entry is called) keeps the other system the default. [`boot/efi/README.md`](../boot/efi/README.md)
has more about the menu.

**To take DeviOS away again,** remove the two files from the EFI partition and the two partitions with the other system's partition program.

## What lies where

| | A drive of its own | A shared drive |
|---|---|---|
| Boot area | the first 65536 sectors | a partition of 64 MiB, anywhere: the same sectors at the same numbers, counted from its start |
| Its first sector | the MBR | the identity (`struct area_id`, [`kernel/bootarea.h`](../kernel/bootarea.h)) |
| Root | partition 1, from sector 65536 | another partition of the same drive, ext4 |
| Partition table | MBR, DeviOS's | the other system's, MBR or GPT; two entries are DeviOS's |
| Started by | BIOS or `devios.efi` | `devios.efi` only |

- **Partition types:** the boot partition is MBR type `DA` ("Non-FS data"), GPT type `44564F53-4152-4541-B007-0DE710500001`. The root is `83`, or GPT's
  "Linux filesystem".
- **The identity** holds whether it is finished, a UUID of its own, the root's ext4 UUID, the drive's number (the MBR signature or the GPT disk GUID),
  the sector it was made for, a signature for the menu entry's `disk=`, and a checksum.
- **When it counts:** the type fits, the checksum is right, it names this drive and this very sector, stage 2's marks are there, no partition overlaps
  it, exactly one partition of the drive has the root's UUID, and no second drive has the same. If anything else is the case, DeviOS does not start
  from it, or does not write to it, and says which check failed.

## How it works

- [`boot/efi/main.c`](../boot/efi/main.c) reads the partition table itself (the firmware's own list can follow old marks of an ISO or an old GPT), finds
  both partitions and tells the kernel: a flag in the boot information and `struct area_info`.
- **The core writes to DeviOS's own two partitions and nowhere else on that drive.** `foreign()` in [`kernel/blk.c`](../kernel/blk.c) is that rule;
  `blk_write` and `blk_allow_write` ask it. The drive is found by the identity instead of the MBR, and the root by its first sector (none when two
  drives have it). Other partitions of that drive can be mounted for reading only.
- [`kernel/bootdev.h`](../kernel/bootdev.h) gives the updater and the crash handler the boot partition as a device; the block layer adds its start and
  refuses what lies past its end.
- `/proc/bootslot` has a line `area /dev/PART` on such a drive.

### The installer

- [`user/install/beside.c`](../user/install/beside.c) makes the new table, [`fatadd.c`](../user/install/fatadd.c) puts the two files on a FAT32 or FAT16 EFI
  partition, and [`dv_install.c`](../user/install/dv_install.c) has the screen.
- The medium is an ordinary image whose flag file `/etc/devios/autoinstall` has the line `choose=1`, and which carries `/boot/devios.efi`.
- **`install.ko` holds the chosen drive:** it is found by model and serial number, never by its letter, and two drives alike are refused. A write
  outside the places that were named before (DeviOS's two partitions, the table's sectors, the EFI partition) does not get to the drive, whoever asks.

**The order, and what a cut leaves:**

1. The boot partition's place is emptied and gets an unfinished identity and copies of the old and the new table.
2. The table is written. An MBR is one sector. Of a GPT the copy at the end is written first, then the one in front, so one of the two is always
   whole, and the firmware and Linux take that one.
3. The root and its files, read back and compared.
4. The kernel, then the finished identity.
5. The start menu's two files, last.

Cut off anywhere, the other system starts as before, and the same choice again goes on from there (a GPT that was cut in half is put back first).

## Limits

- SATA only. An NVMe drive is taken whole, or DeviOS goes into the place of one of its partitions: [nvme-root.md](nvme-root.md).
- The EFI partition has to be on the same drive.
- If the drive's number changes (Windows does that when two drives have the same one), DeviOS says that it was made for another drive and does not
  start. Another program that moves DeviOS's partitions does the same.
- `devios.efi` on the EFI partition of a SATA drive is not updated by DeviOS. Replace it by hand with one that is not older than the kernel on the drive.
- The firmware's own choice of a default entry (`bootctl set-default`) and Secure Boot cannot be seen from DeviOS.
