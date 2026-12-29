# DeviOS on an NVMe drive

DeviOS can live on an NVMe drive and start from it: on a whole drive, or in the place of one partition beside another system. It starts by UEFI
only, with Secure Boot off, and wants a drive with 512-byte sectors and at least 18 GB. This page says how to install it there, how DeviOS knows
which NVMe drive is its own, and the way back when a start fails. The other ways to install are in [installing.md](installing.md).

**Every other NVMe drive stays read-only**, whatever system is on it ([nvme.md](nvme.md)).

## Install it

> **This erases the drive or the partition you choose.** Make a backup first.

### With the medium that asks

`make ask-image`, as in [shared-drive.md](shared-drive.md). It offers NVMe drives too, whole only: a new GPT with an EFI partition of its own (260 MiB,
with `EFI/BOOT/BOOTX64.EFI` and `EFI/DeviOS/devios.efi`), DeviOS's boot partition (64 MiB) and the root (ext4). A whole drive wants the word **ERASE**.

### By hand, in the Terminal

Start DeviOS from `devios.img` (from memory or from a stick, not from a drive), open the Terminal and:

1. `modload /lib/modules/*/install.ko` (it loads only when DeviOS did not start from a drive).
2. `dv-install --hand` lists the NVMe drives as `MODEL|SERIAL` and stops.
3. `dv-install --hand --drive 'MODEL|SERIAL'` shows the partitions on that drive and asks. Only the word `ERASE` goes on and takes the whole drive;
   anything else stops.

Then restart and let the firmware start from that drive.

- The drive has to be named by model **and** serial number. A number from the list, a name like `nvme0n1`, a part of the name, or two drives with
  the same name are refused.
- What is installed is what the computer was started with. `--also DIR` adds files from a folder over it, laid out as on the drive
  (`DIR/boot/kernel.bin`, `DIR/lib/modules/...`); they must be **of the same build** as each other.
- When the install is cut off, the drive does not start; the same command again (started from memory again) finishes it.

### In the place of one partition

```
dv-install --hand --drive 'MODEL|SERIAL' --partition PARTUUID
```

gives up only that partition; the others stay. Step 3 shows the PARTUUIDs before it asks; on Linux `lsblk -o NAME,PARTUUID` shows them too. The partition
must have at least 17.3 GB: 64 MiB for the boot partition and 16 GiB for the root. This works on a SATA drive as well.

The new entries go into the table in one write, the copy at the end of a GPT first, then the one in front, so there is always a whole table.
**The EFI partition is not written, not one sector of it.** Put these files there first, from the other system (here with systemd-boot):

```
loader/entries/devios-drive.conf     title DeviOS
                                     efi /EFI/DeviOS/devios.efi
                                     options else-ram=\EFI\DeviOS\devios.img
EFI/DeviOS/devios.efi                from `make efi`
EFI/DeviOS/devios.img                `make image`, then tools/mkmemdiskimg.sh devios.img devios-ram.img
```

A second entry with `options ram=\EFI\DeviOS\devios.img` starts DeviOS from memory, which is where you run `dv-install --hand` from. `default devios-drive.conf`
in `loader/loader.conf` makes DeviOS the default ([`boot/efi/README.md`](../boot/efi/README.md)).

**`else-ram=` is the way back:** when no drive has a DeviOS that can start (none yet, an install that was cut off, both kernels damaged),
`devios.efi` says why and starts that file from memory instead, with nobody at the screen. So the same entry is right before, during and after
the install.

### The first start is a try

The installer arms the new kernel for one try. With no desktop after 90 seconds the computer restarts, and `devios.efi` takes the way back
(`else-ram=`) instead of the same kernel again. 60 seconds after the first desktop the kernel confirms itself. After a failed first start the drive
is left alone at every start; a menu entry without `else-ram=` starts it all the same. What went wrong is in `/var/log/devios-crash.txt` after the
next good start.

## Which drive is DeviOS's

`nvme.ko` never writes to a drive, with one exception ([`kernel/addons/disk/nvme_own.c`](../kernel/addons/disk/nvme_own.c)):

1. `devios.efi` found DeviOS on a drive, and the firmware's device path says it is an NVMe drive (`AREA_BUS_NVME` in
   [`kernel/bootarea.h`](../kernel/bootarea.h)). In every other start (SATA, network, memory) this file does nothing.
2. `nvme.ko` brings up all NVMe drives before the root is looked for, and only reads: the GPT's header and entries with their checksums, DeviOS's entry
   at the sector that was handed over, the identity in it, and the root's ext4 UUID.
3. **Exactly one** drive fits: it is marked as the boot drive, and the block layer lets DeviOS write to its own two partitions there, as on a SATA
   drive. With none or two, no drive is marked, the kernel finds no root and writes nothing.

`devios.efi` itself writes to the drive it chose, before any kernel runs: one sector when a new kernel is tried, and a line of text about the start.
With two copies of the drive in sight it stops and writes nothing. Once DeviOS runs from an NVMe drive, a drive that is plugged in later is not
taken as a root, so **a copy of the drive is just another drive**.

## The driver comes with the kernel

The kernel needs `nvme.ko` before it can read the drive, and `kernel.bin` is the same for every computer. So each kernel slot has the driver beside its
kernel ([`kernel/bootextra.h`](../kernel/bootextra.h)):

| In the slot | |
|---|---|
| sector 0 | `kernel.bin`, at most 14 MiB here |
| sector 28672 | the header: name, length, checksum, and the length and checksum of the kernel it belongs to |
| sector 28673 | `nvme.ko` |

- `devios.efi` checks both and adds the driver to the kernel's own add-ons in memory. If it is missing, damaged or another kernel's, the slot counts as
  damaged and the other one starts.
- [`bootslot.c`](../kernel/addons/update/bootslot.c) writes it with every kernel, from `/lib/modules/<the new kernel's ABI>/nvme.ko`; without a usable one
  the kernel is not written at all.
- An update with a new `nvme.ko` and the same core puts the kernel with the new driver into the other slot, for one try. The quick core swap is refused,
  because that kernel would have no driver; the computer restarts instead.

## Who vouches for the add-ons

An installed DeviOS loads an add-on only when a list names it with its SHA-256 ([update-contract.md](update-contract.md)). After an install by hand, the
installer's own list (`/var/lib/devios/update-files.txt`) counts until the first update from your feed; after that the signed list of the release.

- **An add-on of your own**, one that is in no release (a driver for your graphics card, say): `/etc/devios/addons.json` with `addons.json.sig`, signed
  with your feed's key, for paths that end in `.ko` only:
  `{"format":1,"build":"NAME","files":[{"path":"/usr/share/x/y.ko","size":N,"sha256":"...","kind":"data"}]}`. The path is the one given to the loader.
  No update writes this file or takes it away. It counts from the next start, or at once after `devios-update --check`.
- **A kernel or `nvme.ko` from before the start from NVMe** is refused before a slot is written, and Recovery does not offer to go forward to one.
- **The way back keeps its add-ons:** when nothing vouches for the running kernel's kept add-ons, it gets the new release's (same ABI, signed) before a new
  kernel is written.
- **A drive whose add-ons nothing vouches for** is mended from a start from memory:
  [`tools/install/mend/modlist.py`](../tools/install/mend/modlist.py) makes the list out of the build's own tree, you sign it, and
  [`tools/install/mend/mend.c`](../tools/install/mend/mend.c) (its first lines say how to build and use it) opens the drive's root for one command.

## A new devios.efi

With the package `boot-efi` installed, an update that brings a new `/boot/devios.efi` also puts it into `EFI/DeviOS/devios.efi` on the EFI partition of
the NVMe drive this start came from. It writes only that file,
only when exactly one EFI partition fits, and in an order in which a power cut leaves a whole program. `nvmeinfo efi` says what is there;
`nvmeinfo efi back` puts the one before back. `pkg remove boot-efi` keeps the program as it is. It acts at the next start; no restart is offered for it.

Still by hand: `EFI/BOOT/BOOTX64.EFI` on a drive that is DeviOS's alone, and `devios.img`. Start the computer from another system, mount the EFI
partition, and replace them with a build's files that are not older than the kernel on the drive.

## Limits

- 512-byte sectors only. One NVMe drive with DeviOS in a computer; with two that both could start, `devios.efi` takes the one it lies on.
- A kernel that starts and then hangs much later is covered only for a new kernel (one try, then the one before), and by Recovery after three starts that
  did not last ([recovery.md](recovery.md)).
- Every wait of `nvme.ko` has an end. `nvme.ko` gives a drive up after three resets in a row; when DeviOS lives on it, every program that needs a file then
  ends with an error until the restart.
