# DeviOS's documents

How to use DeviOS, how to build and install it, and how every part of it works. [The readme](../README.md) is the short version: start there.
Most source files also say at their top how they work.

## Start here

| Guide | What it is about |
|---|---|
| [building.md](building.md) | **Building DeviOS** on Linux and inside DeviOS, and trying it in QEMU |
| [installing.md](installing.md) | **Putting it on a computer**: every way, what each one erases, and the way back |
| [desktop.md](desktop.md) | The desktop: windows, the taskbar and start menu, looks, monitors, shortcuts |
| [programs.md](programs.md) | DeviOS's own programs, one by one |
| [hardware.md](hardware.md) | What DeviOS has a driver for, and the driver settings |
| [graphics.md](graphics.md) | Graphics: Intel, Radeon, NVIDIA, OpenGL and Vulkan |
| [linux-programs.md](linux-programs.md) | How Linux programs run on DeviOS, and what doesn't work yet |
| [apps.md](apps.md) | Apps that DeviOS doesn't make, such as Firefox, Chrome, Signal, Discord and Jellyfin |

## Using it

| Document | What it is about |
|---|---|
| [accounts.md](accounts.md) | Accounts, the sign-in screen, the lock and several sessions |
| [settings-list.md](settings-list.md) | Every setting, and where it lives |
| [multi-monitor.md](multi-monitor.md) | Several monitors |
| [fonts.md](fonts.md) | Fonts and Unicode text |
| [machine-color.md](machine-color.md) | A colour of its own for each computer |
| [boot-intro.md](boot-intro.md) | The boot screen |
| [screenshots.md](screenshots.md) | Print Screen and the Screenshot app |
| [task-manager.md](task-manager.md) | The Task Manager |
| [disk-usage.md](disk-usage.md) | Disk Usage: what takes the room on a drive |
| [pdf.md](pdf.md) | The PDF Viewer |
| [printing.md](printing.md) | **Printing** to network printers (IPP Everywhere, no drivers), Settings > Printers, and Firefox's printing |
| [recovery.md](recovery.md) | The Recovery screen, when a start goes wrong |
| [updater.md](updater.md) | The Software app and updates |
| [devibuilder.md](devibuilder.md) | **DeviBuilder**, with pictures: making an app, what needs a click, connecting a language model |

## Installing

| Document | What it is about |
|---|---|
| [shared-drive.md](shared-drive.md) | **DeviOS beside another system** on one drive |
| [nvme-root.md](nvme-root.md) | **DeviOS on an NVMe drive**: installing, a partition's place, the way back |
| [ext4-root.md](ext4-root.md) | DeviOS on ext4 |
| [update-contract.md](update-contract.md) | **Your own update feed**: keys, files, what the updater checks |

## Hardware

| Document | What it is about |
|---|---|
| [nvme.md](nvme.md) | NVMe drives: the driver |
| [netmount.md](netmount.md) | Network shares and other volumes |
| [smbd.md](smbd.md) | Sharing this computer's folders with others: dv-smbd, a read-only SMB server |
| [usb-net.md](usb-net.md) | USB network adapters |
| [smp-net.md](smp-net.md), [sockets.md](sockets.md) | The network stack on all cores; sockets |
| [vpn.md](vpn.md) | VPN, WireGuard and the Windscribe app |
| [i2c-touchpad.md](i2c-touchpad.md) | Keyboards and touchpads on I2C, as some laptops have them |
| [bluetooth.md](bluetooth.md) | Bluetooth Low Energy |
| [fans.md](fans.md) | Fans and temperatures |
| [acpi-aml.md](acpi-aml.md) | Switching off through the firmware, and wake-on-LAN |
| [sound-control.md](sound-control.md), [sound-capture.md](sound-capture.md), [sound-routes.md](sound-routes.md), [microphone.md](microphone.md) | Sound: volumes, recording, each program's output and input, the microphone |

## Graphics

| Document | What it is about |
|---|---|
| [intel-driver.md](intel-driver.md) | Intel graphics |
| [radeon-driver.md](radeon-driver.md), [radeon-3d.md](radeon-3d.md) | The Radeon Vega 8 driver, and its 3D engine |
| [radeonhd.md](radeonhd.md) | The Radeon HD 6000 series |
| [amdigpu.md](amdigpu.md) | AMD's Ryzen 7000 and 9000 graphics: a first look |
| [nvidia.md](nvidia.md), [nvidia-uvm.md](nvidia-uvm.md), [vulkan.md](vulkan.md) | NVIDIA cards, their memory manager, and Vulkan |
| [gpu-unified.md](gpu-unified.md) | Drawing with the graphics card, every card alike: `/dev/dri`, the switch `gpu`, what a card's driver implements |
| [nvidia-drm.md](nvidia-drm.md) | NVIDIA cards for Mesa's NVK (Vulkan, and OpenGL through zink): not yet tried on a card |
| [opengl.md](opengl.md) | OpenGL windows |
| [gfxaccel.md](gfxaccel.md) | The desktop's copies on the graphics chip |
| [wayland.md](wayland.md) | The Wayland server, and what Linux programs need from it |

## Linux programs and packages

| Document | What it is about |
|---|---|
| [processes.md](processes.md) | Processes, swap, and the Linux program layer |
| [locks.md](locks.md) | File locks (fcntl and flock) of Linux programs |
| [linux-update.md](linux-update.md) | A new Linux layer while Linux programs run |
| [packages.md](packages.md) | **Packages**: what one is and how to describe one |
| [packages-alpine.md](packages-alpine.md) | Alpine Linux's packages as DeviOS's app catalog |
| [unix-tools.md](unix-tools.md), [bash.md](bash.md), [devtools.md](devtools.md) | The Unix tools, bash, developer tools: gcc, cmake, meson (dev-gnu) |
| [compile-on-devios.md](compile-on-devios.md) | **Compiling on DeviOS**: `dv-build`, and DeviBuilder's compile |
| [firefox-alpine.md](firefox-alpine.md) | Firefox and other programs from Alpine |
| [chrome.md](chrome.md), [chrome-files.md](chrome-files.md) | Google Chrome, and where its files come from |
| [signal.md](signal.md) | Signal Desktop |
| [discord.md](discord.md), [discord-files.md](discord-files.md), [screen-sharing.md](screen-sharing.md) | Discord, its files, and sharing your screen |
| [jellyfin.md](jellyfin.md) | Jellyfin, the media server |

## Inside DeviOS

| Document | What it is about |
|---|---|
| [small-core.md](small-core.md) | **Read this first**: what the kernel's core keeps, the add-ons and their hooks, live patches |
| [addons.md](addons.md) | Drivers as add-ons |
| [core-swap.md](core-swap.md) | Updating the core without a restart |
| [core-slots.md](core-slots.md) | Two kernels on a drive, and the one try of a new one |
| [smp-kernel.md](smp-kernel.md) | The kernel on all processor cores |
| [session.md](session.md) | How an open app is replaced by a newer version |
| [fence.md](fence.md) | What an app that nobody has read may do |
| [kvm.md](kvm.md), [virtual-machines.md](virtual-machines.md) | Virtual machines |
| [kernel-conventions.md](kernel-conventions.md) | Rules for code |

## The compiler and the build

| Document | What it is about |
|---|---|
| [c-dialect.md](c-dialect.md) | The C that DeviOS's own compiler takes |
| [cxx.md](cxx.md) | C++ |
| [compiler.md](compiler.md), [optimizer.md](optimizer.md) | The compiler and its optimizing back end |
| [assembler-linker.md](assembler-linker.md) | The assembler and the linker |
| [ports.md](ports.md), [ports-compiler.md](ports-compiler.md), [ports-linker.md](ports-linker.md), [ports-dvtar.md](ports-dvtar.md) | musl, zlib, Python and git, built by DeviOS itself |
| [selfbuild.md](selfbuild.md), [self-kit.md](self-kit.md) | DeviOS rebuilds itself; its own source as a project |

## Making apps

| Document | What it is about |
|---|---|
| [appkit.md](appkit.md) | The kit that builds and tries apps inside DeviOS |
| [toolkit.md](toolkit.md) | The toolkit for windows, and the Widget Gallery |
| [actions.md](actions.md) | Administrative actions, and how they are approved |
| [keeper.md](keeper.md) | DeviBuilder's two halves, and how it changes DeviOS |

The compiler has [a readme of its own](../compiler/README.md), and so has [the start on UEFI computers](../boot/efi/README.md).
The kit's guide for a program of your own is [`apps/appkit/guide.md`](../apps/appkit/guide.md).
