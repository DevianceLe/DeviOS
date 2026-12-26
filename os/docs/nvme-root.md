# DeviOS on an NVMe drive

DeviOS can live on an NVMe drive and start from it: on a whole drive, or in the place of one partition beside another system. It starts by UEFI only, with Secure Boot off, and wants 512-byte
sectors and at least 18 GB. It runs that way on one real computer.

**All other NVMe drives stay read-only**, whatever system is on them ([nvme.md](nvme.md)).

## Install it

> **This erases the drive or the partition you choose.** Make a backup first.

**With a medium that asks:** `make ask-image`, as in [shared-drive.md](shared-drive.md). It offers NVMe drives too, whole only.

**By hand,** in a DeviOS that was started from `devios.img` and not from a drive, in the Terminal:

1. `modload /lib/modules/*/install.ko`
2. `dv-install --hand` lists the NVMe drives as `MODEL|SERIAL` and stops.
3. `dv-install --hand --drive 'MODEL|SERIAL'` shows the partitions on that drive and asks. Only the word `ERASE` goes on, and takes the whole drive; anything else stops.

Then restart and let the firmware start from that drive. The drive has to be named by model and serial number: a number from the list, a name like nvme0n1 or a part of the name is refused.
When the install is cut off, the drive does not start; the same again finishes it.

### In the place of one partition

`dv-install --hand --drive 'MODEL|SERIAL' --partition PARTUUID` gives up only that partition. Step 3 shows the UUIDs before it asks; on Linux it is `lsblk -o NAME,PARTUUID`. The partition has to have at
least 17.3 GB: 64 MiB for the boot partition and 16 GiB for the root. **The EFI partition is not written.** Put these files there before, from the other system (here with systemd-boot):

    loader/entries/devios-drive.conf     title DeviOS
                                         efi /EFI/DeviOS/devios.efi
                                         options else-ram=\EFI\DeviOS\devios.img
    EFI/DeviOS/devios.efi                make efi
    EFI/DeviOS/devios.img                make image, then tools/mkmemdiskimg.sh devios.img devios-ram.img

**`else-ram=` is the way back:** when no drive has a DeviOS that can start (none yet, an install that was cut off, both kernels damaged), `devios.efi` says why and starts that file from memory
instead. So the same entry is right before, during and after the install.

**The first start from the drive is a try.** Without a desktop after 90 seconds the computer restarts, and `devios.efi` takes the way back. 60 seconds after the first desktop the kernel confirms itself.

## Which drive is ours

`nvme.ko` never writes to a drive, with one exception (`kernel/addons/disk/nvme_own.c`):

1. `devios.efi` found DeviOS on a drive and the firmware says that it is an NVMe drive (`AREA_BUS_NVME` in `kernel/bootarea.h`).
2. `nvme.ko` looks at all NVMe drives, only reading: the partition table with its checksums, the boot partition's identity, the root's UUID.
3. **Exactly one** drive fits: then DeviOS may write to its own two partitions there. With none or two, the kernel finds no root and writes nothing.

`devios.efi` writes to the drive that it chose, before any kernel runs: one sector when a new kernel is tried, and a line of text about the start. A copy of the drive that is plugged in later is just
another drive.

## The driver comes with the kernel

The kernel needs `nvme.ko` before it can read the drive. So each kernel slot has it beside its kernel (`kernel/bootextra.h`):

| In the slot | |
|---|---|
| sector 0 | `kernel.bin`, at most 14 MiB here |
| sector 28672 | the header: name, length, checksum, and the length and checksum of the kernel that it belongs to |
| sector 28673 | `nvme.ko` |

- `devios.efi` checks both and adds the driver to the kernel's own add-ons in memory. If it is missing, damaged or another kernel's, the other slot starts.
- `bootslot.c` writes it with every kernel; without a usable `nvme.ko` the kernel is not written.
- An update with a new `nvme.ko` and the same core goes into the other slot too, for one try. The quick core swap is refused, because that kernel would have no driver.

## Who vouches for the add-ons

An installed DeviOS loads an add-on only when a signed list names it with its SHA-256. After an install by hand the installer's own list counts until the first update from
[your feed](update-contract.md).

- **An add-on of your own**, one that is in no release: `/etc/devios/addons.json` with `addons.json.sig`, signed with the feed's key, only for paths that end in `.ko`:
  `{"format":1,"build":"NAME","files":[{"path":"/usr/share/x/y.ko","size":N,"sha256":"...","kind":"data"}]}`. No update writes it or takes it away.
- **A release from before the start from NVMe** is refused before a slot is written.
- **A drive whose add-ons nothing vouches for** is mended from a start from memory: `tools/install/mend/modlist.py` makes the list, you sign it, and `tools/install/mend/mend.c` (its first lines say how) opens the
  drive's root for one command.

## Limits

- One NVMe drive with DeviOS in a computer.
- `devios.efi` on the EFI partition is not updated by DeviOS. Replace it from another system, with one that is not older than the kernel on the drive.
- A kernel that starts and hangs much later is covered by Recovery after three starts that did not last.
- `nvme.ko` gives a drive up after three resets in a row. When DeviOS lives on it, every program that needs a file then ends with an error until the restart.
