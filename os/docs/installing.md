# Installing DeviOS

You can try DeviOS without installing it: [building.md](building.md) says how to start the image in QEMU, where nothing you change is kept. This
guide is for putting DeviOS on a drive, in a virtual machine or on a real PC, so that your files, settings and apps stay. It lists every way
there is, what each one erases, and the way back.

DeviOS is a hobby system that has run on a few PCs. **Make a backup first**, and try the way you choose in a virtual machine before you try it on
a computer that matters. Every way below changes a drive's partition table.

## Which way

| You want | Take | Erases |
|---|---|---|
| A virtual machine, or a computer that is only for DeviOS, with no questions | `make install-image` | **the computer's SATA drive, without asking** |
| To choose the drive on the screen, and to put DeviOS **beside another system** on a SATA drive | `make ask-image`, then **B**: [shared-drive.md](shared-drive.md) | nothing but free space |
| To choose the drive on the screen and give DeviOS **a whole drive**, SATA or NVMe | `make ask-image`, then **W** and the word ERASE | that drive |
| DeviOS **on an NVMe drive** by hand, whole or in the place of one partition | `dv-install --hand` in the Terminal: [nvme-root.md](nvme-root.md) | that drive, or that partition |
| To start DeviOS on a computer with **UEFI only**, from another system's start menu | `make efi`: [`boot/efi/README.md`](../boot/efi/README.md) | nothing |
| DeviOS **in memory only**, from a UEFI menu, touching no drive | `make image` and `tools/mkmemdiskimg.sh`: [`boot/efi/README.md`](../boot/efi/README.md) | nothing |

A new install formats DeviOS's root with ext4 ([ext4-root.md](ext4-root.md)).

## What DeviOS writes to

DeviOS writes to the drive it was installed on, and to USB sticks. On a drive that it shares, it writes only to its own two partitions. All other
fixed drives stay read-only, whatever system is on them; NTFS drives can be opened for writing in Settings > Storage, one by one. The rule is in the
kernel's block layer ([`kernel/blk.c`](../kernel/blk.c)), not in a program.

## Without questions: `make install-image`

> **This medium erases a drive.** An image made with `make install-image` asks nothing: whatever computer starts from it, its SATA drive is erased,
> with every system and file on it, and DeviOS goes there. Never leave such an image on a stick or a network boot server where another computer
> could start from it. Unplug the drives you want to keep.

What it does, in detail ([`user/install/dv_install.c`](../user/install/dv_install.c)):

- It takes the one internal SATA (AHCI) drive that is not the medium. With two or more such drives it stops with "more than one candidate disk" and
  writes nothing; don't count on that, unplug them.
- On an empty or foreign drive: a new MBR, one partition from sector 65536 to the end (at most 2 TiB), ext4, every file of the medium (read back and
  compared at the end), then the boot code. It takes seconds.
- On a drive that holds DeviOS already, it brings it up to date instead and keeps `/home`, the settings in `/etc/devios/*.conf`, the time zone, the
  computer's name and the accounts.
- After it, DeviOS goes on from the new drive, or restarts.

### In a virtual machine first

```bash
make install-image
truncate -s 12G drive.img
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4G -vga std -nic none \
    -drive file=devios-install.img,format=raw,if=ide,snapshot=on \
    -device ich9-ahci,id=a0 -drive file=drive.img,format=raw,if=none,id=d0 -device ide-hd,drive=d0,bus=a0.0
```

It takes a few seconds, then the desktop runs from the new drive. Afterwards start it without the installer:

```bash
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4G -vga std -nic user,model=e1000 \
    -device ich9-ahci,id=a0 -drive file=drive.img,format=raw,if=none,id=d0 -device ide-hd,drive=d0,bus=a0.0,bootindex=0
```

The installer is started without a network on purpose (`-nic none`); the installed system gets one.

### On a real PC, over the network

On real PCs the installer has been started over the network, with PXELINUX and MEMDISK (from syslinux) on a network boot server of your own. MEMDISK
loads a whole disk image into memory, so it needs the small form of the image:

```bash
make install-image
tools/mkmemdiskimg.sh devios-install.img devios-install-ram.img
```

The script prints MEMDISK's options (`harddisk edd c=N h=64 s=32`). A PXELINUX entry then looks like this:

```
LABEL devios-install
    KERNEL memdisk
    INITRD devios-install-ram.img
    APPEND harddisk edd c=N h=64 s=32
```

Choose that entry only on the computer you mean to erase. Starting the installer from a USB stick has not been tried.

## Choosing the drive: `make ask-image`

`make ask-image` makes `devios-ask.img`, a medium that asks on the screen before it writes anything. It shows the drives with model, size and serial
number, and what lies on each. Then:

- **B**, beside what is there, then **Y**: two partitions in free space on a SATA drive, started from the other system's UEFI menu. Everything about it
  is in [shared-drive.md](shared-drive.md).
- **W**, the whole drive, then the word **ERASE**: SATA or NVMe. An NVMe drive gets a GPT with an EFI partition of its own and starts by UEFI
  ([nvme-root.md](nvme-root.md)). A whole SATA drive that holds DeviOS already is brought up to date without the word.

Nothing is written before that. It starts by a BIOS like `devios.img`, or by UEFI from memory: `tools/mkmemdiskimg.sh devios-ask.img devios-ask-ram.img`
makes the small form, and `options ram=` in a systemd-boot entry starts it ([`boot/efi/README.md`](../boot/efi/README.md)).

## By hand on an NVMe drive

In a DeviOS started from `devios.img` (not from a drive), in the Terminal: `modload /lib/modules/*/install.ko`, then `dv-install --hand` lists the NVMe
drives and `dv-install --hand --drive 'MODEL|SERIAL'` installs after the word ERASE. With `--partition PARTUUID` DeviOS takes the place of one
partition only, and the other system's start menu starts it, with a way back built in (`else-ram=`). The steps, the files for the EFI partition and the
first start's try are in [nvme-root.md](nvme-root.md).

## Starting DeviOS on a UEFI computer

A drive installed by `make install-image` or `make ask-image` starts by the BIOS. On a computer with UEFI only, `make efi` builds `devios.efi`. Put it on
the EFI partition of the system that starts the computer, as `EFI/DeviOS/devios.efi`, with a menu entry `loader/entries/devios.conf` (systemd-boot). It
finds DeviOS on the drives by their own tables and says why when it is not certain. Secure Boot has to be off: the program is not signed.
[`boot/efi/README.md`](../boot/efi/README.md) has the menu entry, the options `disk=`, `ram=` and `else-ram=`, and what to check in `loader.conf` so that
your other system stays the default.

Drives that DeviOS shares with another system, and NVMe drives, start by UEFI only.

## After the install

- **Settings worth a look:** Settings > Accounts (the sign-in screen stays off until you switch it on), Settings > Date and time (the clock starts in New
  York's time zone), Settings > Network. Driver settings go into `/etc/devios/cmdline`.
- **Updates** come only from a feed of your own: [update-contract.md](update-contract.md).
- **Something goes wrong at a start:** F8 opens Recovery ([recovery.md](recovery.md)). After three starts that did not reach the desktop it opens by itself.

## The way back

| You installed | To go back |
|---|---|
| A new version that does not work | Software > history > Go back, or Recovery > Go back to the previous version ([updater.md](updater.md)) |
| A new kernel that does not start | Nothing: it gets one try, and the kernel before comes back by itself ([core-slots.md](core-slots.md)) |
| DeviOS beside another system | Remove `EFI/DeviOS/devios.efi`, `loader/entries/devios.conf` and DeviOS's two partitions, from the other system ([shared-drive.md](shared-drive.md)) |
| DeviOS in the place of an NVMe partition | The `else-ram=` entry starts DeviOS from memory when the drive cannot start; to remove it, delete its two partitions and the files in `EFI/DeviOS/` from the other system |
| DeviOS on a whole drive | Install another system over it, with that system's installer |

What was on an erased drive or partition does not come back. That is what the backup is for.
