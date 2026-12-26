# DeviOS beside another system on one drive

DeviOS can share a SATA drive with another system. It then starts by UEFI only, from the other system's start menu. An NVMe drive is taken whole, or DeviOS goes into the place of one of its
partitions: [nvme-root.md](nvme-root.md).

> This changes the partition table of a drive that has your files on it. **Make a backup first.** Every step is made so that a power cut leaves the other system startable, but that
> was tried with test drives, not with yours.

## Install it

1. `make ask-image` makes `devios-ask.img`. It starts by a BIOS, or by UEFI from memory: `tools/mkmemdiskimg.sh devios-ask.img devios-ask-ram.img` makes the small form for that
   ([boot/efi/README.md](../boot/efi/README.md)).
2. It shows the drives with model, size and serial number, and what lies on each. Choose one.
3. Press **B** for "beside what is there", or **W** for the whole drive. Beside asks once more (**Y**); a whole drive wants the word **ERASE**. Nothing is written before that.

What "beside" needs:

- a SATA drive with 512-byte sectors, with at least 17.3 GB **not in any partition**, in one piece (make another partition smaller first, with the other system's own tools),
- two free entries in the partition table, MBR or GPT,
- the EFI partition **on the same drive**, with systemd-boot as the start menu,
- Secure Boot off.

The installer adds two partitions, the file `EFI/DeviOS/devios.efi` and the menu entry `loader/entries/devios.conf`. **To take DeviOS away again,** remove these four things.

## What lies where

| | A drive of its own | A shared drive |
|---|---|---|
| Boot area | the first 65536 sectors | a partition of 64 MiB, anywhere: the same sectors at the same numbers, counted from its start |
| Its first sector | the MBR | the identity (`struct area_id`, `kernel/bootarea.h`) |
| Root | partition 1 | another partition of the same drive, ext4 |
| Partition table | MBR, DeviOS's | the other system's; two entries are DeviOS's |
| Started by | BIOS or `devios.efi` | `devios.efi` only |

- **Types:** boot partition: MBR type `DA`, GPT `44564F53-4152-4541-B007-0DE710500001`. Root: `83`, or GPT's "Linux filesystem".
- **The identity** holds a UUID of its own, the root's UUID, the drive's number and the sector it was made for, and a checksum. If one of them does not fit, or a second drive has the same,
  DeviOS does not start from it, or does not write to it, and says which check failed.

## Who does what

- `boot/efi/main.c` reads the table, finds both partitions and tells the kernel (`struct area_info`).
- **The core writes to DeviOS's own two partitions and nowhere else on that drive** (`foreign()` in `blk.c`). Other partitions can be mounted for reading.
- `user/install/beside.c` makes the new table, `fatadd.c` puts the two files on the EFI partition, `dv_install.c` has the screen.
- **`install.ko` holds the chosen drive:** it is found by model and serial number, and a write outside the places that were named before does not get to it.

**The order, and what a cut leaves:** the boot partition's place gets an unfinished identity and copies of the old and the new table; then the table is written (of a GPT the copy at the end first,
so that one of the two is always whole); the root and its files, read back; the kernel; the identity; the start menu last. Cut off anywhere, the other system starts as before, and the same
choice again goes on from there.

## Limits

- If the drive's number changes (Windows does that when two drives have the same one), DeviOS says that it was made for another drive and does not start.
- `devios.efi` on the EFI partition is not updated by DeviOS.
- The firmware's own choice of a default entry (`bootctl set-default`) and Secure Boot cannot be seen from DeviOS.
