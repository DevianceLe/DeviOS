# DeviOS

A 64-bit operating system written from scratch: its own kernel, desktop, programs and compiler. This folder is the whole system for real PCs.
The small version that runs [in a web page](https://deviancele.github.io/DeviOS/) is in [`system/`](../system).

It is a hobby system. It works, people have fun with it, and it can still lose your work: **don't put it where something matters.**

## What it has

- **A desktop** drawn by its own Wayland compositor: windows, a taskbar, a start menu, themes with an accent colour of your choice, a display
  scale from 100 to 200 %, [several monitors](docs/multi-monitor.md), screenshots, event sounds, and a boot screen with its own sound.
  On Radeon and Intel graphics [the graphics chip](docs/gfxaccel.md) does the copying. [The desktop](docs/desktop.md).
- **Accounts:** a sign-in screen and a lock, several accounts with their own looks, text sizes and pictures, a Simple desktop with big buttons,
  and a colour of its own for [each computer](docs/machine-color.md). [Accounts](docs/accounts.md).
- **Programs of its own:** Files, Editor, Terminal, Settings, Task Manager, Disk Usage, Mixer, Camera, Image Viewer, [PDF Viewer](docs/pdf.md), Screenshot, Software,
  Virtual Machines, Solitaire; a Help chat, which asks your own language model for a change and asks you before it changes anything; and
  [DeviBuilder](docs/devibuilder.md), which writes small apps with that model and keeps them behind a fence. [All of them](docs/programs.md).
- **Linux programs.** Programs built for 64-bit Linux run on it unchanged, with their threads on all processor cores. It installs packages
  from Alpine Linux's catalog (Firefox and Telegram among them) and has recipes that fetch Google Chrome, Discord, Jellyfin and the
  Windscribe app from their makers and check every file. [How it works](docs/linux-programs.md), [the apps](docs/apps.md).
- **Printing and sharing:** [printing](docs/printing.md) on network printers without drivers (IPP Everywhere, AirPrint), also from Linux
  programs through a service that answers like CUPS; folders shared with other computers by [its own SMB server](docs/smbd.md), read only.
- **Graphics drivers of its own:** Intel Gen9, Radeon Vega 8 with 3D and OpenGL, and NVIDIA's RTX 4060 and 5060 cards, made from NVIDIA's
  open modules, with [Vulkan](docs/vulkan.md) (tried on the RTX 5060 Ti). [Graphics](docs/graphics.md).
- **A small kernel.** Drivers and most other parts are [add-ons](docs/small-core.md) that can be exchanged while the computer runs.
- **Its own compiler** for C and C++, with assembler and linker. DeviOS can [build itself](docs/selfbuild.md).
- **[Recovery](docs/recovery.md)** when a start goes wrong, two kernels side by side, and updates from [a feed that you run yourself](docs/update-contract.md).

## What it runs on

A 64-bit PC (no AVX needed) with 2 GB of memory or more; 4 GB is better. **It has run on a few desktop PCs and laptops so far**, and in QEMU.
[hardware.md](docs/hardware.md) has the details.

| | What has a driver |
|---|---|
| Start | BIOS; UEFI with [`boot/efi`](boot/efi/README.md), also from an image file on Windows' drive; from memory over the network |
| Drives | SATA (AHCI), old IDE, USB sticks and card readers; NVMe: DeviOS can live on one ([UEFI only](docs/nvme-root.md)), all others are only read |
| File systems | ext4 and XFS; FAT on USB sticks; NTFS, read, and written only where you allow it in Settings; other computers' [SMB shares](docs/netmount.md), read only; its own folders shared the same way ([dv-smbd](docs/smbd.md)) |
| Network | Intel I219 and e1000; Realtek RTL8101 to 8169, RTL8127A (10 Gbit/s) and RTL8152 (USB); [USB adapters that speak NCM or ECM](docs/usb-net.md) (Realtek RTL8157, 8156, 8153); Aquantia AQC113 (10 Gbit/s) |
| Wi-Fi | Qualcomm QCA9377; Realtek RTL8851BE, which finds networks but can't join one yet |
| Graphics | any screen the firmware sets up; Intel Gen9, such as the UHD Graphics 630 ([no tearing, no 3D](docs/intel-driver.md)); Radeon Vega 8 (Raven) with 3D; Radeon HD 6000 ([Caicos](docs/radeonhd.md)); NVIDIA RTX 4060, RTX 5060 Ti and the RTX 5060 Laptop GPU, with NVIDIA's own files, which you get from NVIDIA ([how](docs/nvidia.md)) |
| Sound | Intel HD Audio, tried with Realtek codecs; USB audio, such as headsets |
| USB and input | xHCI: keyboards, mice, touchscreens, sticks, webcams; [I2C keyboards and touchpads](docs/i2c-touchpad.md) of some ASUS laptops; [Bluetooth LE](docs/bluetooth.md) controllers (only scanning has been tried) |
| Temperature and fans | the processor's temperature on AMD Zen and Intel; [fans](docs/fans.md) of Dell computers whose firmware answers for them, of boards with a Nuvoton NCT6791D to NCT6799D or an ITE IT8721F or IT8728F, and of some ASUS laptops |
| Switching off | through ACPI, after running the firmware's [own preparations](docs/acpi-aml.md); through the chipset and through the firmware, in the order that works for the computer; a computer that is still on after that restarts. There is no sleep yet |
| Wake-on-LAN | Intel I219, Realtek RTL8168/8169 and RTL8127A, Aquantia AQC113: woken by a magic packet after DeviOS switched off |
| Virtual machines | Intel VT-x and AMD-V ([how](docs/virtual-machines.md)) |

Other computers may start, may lack the network or the sound, or may not start at all.

## Build it

On 64-bit Linux with `gcc`, `binutils`, `nasm`, `make`, `git` and Python 3:

```bash
git clone https://github.com/DevianceLe/DeviOS.git
cd DeviOS/os
make -j4 image
```

That takes about a minute and makes `devios.img`, a disk with everything on it. The file looks 3 GB large but takes about 30 MB.
[building.md](docs/building.md) has the other targets, and how DeviOS builds itself.

## Try it in QEMU

```bash
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4G -vga std \
    -drive file=devios.img,format=raw,if=ide,snapshot=on \
    -nic user,model=e1000 -device intel-hda -device hda-duplex
```

The desktop is up after a few seconds. What you change is gone after a restart. <kbd>F1</kbd> compiles `/hello.c` with DeviOS's own compiler, runs
it and tells you how it went. In the Terminal, `help` lists the commands and `man ls` explains one.

## Install it on a drive

**Make a backup first.** DeviOS is a hobby system, and every way of installing it changes a drive's partition table. [installing.md](docs/installing.md)
explains each way and the way back.

| You want | Take |
|---|---|
| To be asked which drive, and to put DeviOS **beside another system** on a SATA drive | `make ask-image`: [how it works](docs/shared-drive.md) |
| DeviOS **on an NVMe drive**, all of it or in the place of one partition | `make ask-image`, or by hand in the Terminal: [how it works](docs/nvme-root.md) |
| No questions: the first SATA drive is erased, for a virtual machine or a computer that is only for DeviOS | `make install-image`, see below |

### Without questions

> **Installing erases the drive.** An image made with `make install-image` asks nothing: whatever computer starts from it, **its first SATA drive is erased**,
> with every system and file on it, and DeviOS goes there. Never leave such an image on a stick or a server where another computer could start from it.
> Unplug the drives you want to keep.

Try it in a virtual machine first, with an empty drive:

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

**On a real PC** it has been installed over the network: PXELINUX and MEMDISK start the small form of the image, which
`tools/mkmemdiskimg.sh devios-install.img devios-install-ram.img` makes (it prints MEMDISK's options). Starting it from a USB stick has not been tried.
On a PC with UEFI only, `devios.efi` starts an installed drive, or the whole system from memory without touching a drive: [boot/efi/README.md](boot/efi/README.md).

DeviOS writes to the drive it was installed on and to USB sticks; on a drive that it shares, only to its own partitions. All other fixed drives stay read-only.

## Settings worth knowing

[settings-list.md](docs/settings-list.md) has every setting. The ones people ask about:

- **Settings for the drivers** go into `/etc/devios/cmdline`, one line with spaces between them. They count from the next start on.
- **No network?** `ifconfig` and Settings > Network say what each card waits for.
- **Intel graphics:** `touch /etc/devios/intel.off` goes back to the firmware's picture from the next start on.
- **Fans:** Settings > Power, or `sensors fan auto|quiet|normal|max|manual` in the Terminal. Automatic leaves them to the BIOS until you choose
  something else. Some Dell BIOSes don't take them back after that: there DeviOS runs them by the processor's temperature until the next restart,
  and Settings says so. `sensors` shows what was found.
- **Updates:** there is no update server behind DeviOS, so it looks for none. [Your own feed](docs/update-contract.md) needs a key pair and a small web server.
- **Help chat and DeviBuilder** need a language model on a server of yours that speaks the usual chat completions interface (llama.cpp's server does).
  Write its address into `/etc/devios/chat.conf`, lines `host=`, `port=` and `model=`. Without one they do nothing. [How DeviBuilder works](docs/devibuilder.md).
- **The clock** starts in the time zone of New York. Settings > Date and time changes it.
- **Accounts** are made in Settings > Accounts; the sign-in screen stays off until you switch it on there. They keep each person's desktop, look and
  programs apart, not their files: **every program runs with full rights**, except the apps DeviBuilder makes, which run behind [the fence](docs/fence.md).

## Find your way

| Folder | What is in it |
|---|---|
| `boot.asm`, `anim.asm`, `boot/efi/` | the start |
| `kernel/` | the core; `kernel/addons/` the add-ons: disks, network, Wi-Fi, sound, graphics, USB, input, power, Linux programs, virtual machines |
| `user/` | the desktop and the programs |
| `apps/` | Help chat, DeviBuilder, the kit that builds apps |
| `lib/` | the toolkit, the network and TLS code, packages |
| `compiler/` | the C and C++ compiler, assembler, linker and archiver |
| `ports/` | build rules for musl, zlib, Python, git and bash; `ports/fetch.sh` gets their sources (only DeviOS's own build uses them) |
| `pkg/` | what belongs to which [package](docs/packages.md) |
| `data/` | files that go onto the disk as they are |
| `mk/`, `Makefile`, `build.dv` | the build: `make` on Linux, `build.dv` inside DeviOS |
| `tools/` | scripts that make fonts, icons, sounds and images, and fetch other makers' files |
| `docs/` | [the documents](docs/README.md): guides and how every part works |

There are no tests in this repository.

**A program of your own:** the kit's guide is [`apps/appkit/guide.md`](apps/appkit/guide.md), with examples beside it. Inside DeviOS: `appkit new`,
`appkit build`, `appkit run`. [appkit.md](docs/appkit.md) explains the kit.

## Licence

DeviOS is under the [MIT licence](../LICENSE): do what you like with it. Some drivers borrow code from Linux and are under the GPL, the NVIDIA add-ons
are made from NVIDIA's open modules, and firmware, fonts and certificates have licences of their own. [LICENSES.md](LICENSES.md) lists each of them.

Made by [@deviancele](https://x.com/deviancele).
