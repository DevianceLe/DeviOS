# DeviOS manual

DeviOS is a hobby operating system for 64-bit PCs. This repository holds its browser edition: the real kernel, desktop and
apps, on a PC emulator written in JavaScript. The [project README](../README.md) has the short introduction.

| Page | What it covers |
|---|---|
| [using.md](using.md) | The desktop, windows, keyboard shortcuts, and each app |
| [terminal.md](terminal.md) | The shell, and a reference of every command |
| [architecture.md](architecture.md) | The parts of the system, and what happens from the first instruction to the desktop |
| [kernel.md](kernel.md) | Memory, tasks, processes, files, modules, the log, the panic screen, boot options |
| [programs.md](programs.md) | How to write a program: system calls, `/dev`, `/proc`, the libraries, working examples |
| [desktop.md](desktop.md) | Compositor, Wayland protocols, shell, session, `.desktop` files, UI toolkit, fonts and icons |
| [network.md](network.md) | The network card driver, TCP/IP, sockets, DHCP, DNS, TLS |
| [emulator.md](emulator.md) | The PC in JavaScript, the page and its address options, the pack format, the local server |
| [building.md](building.md) | Building everything from source, changing the disk, fixing problems |

New to DeviOS: read [using.md](using.md). Want to change it: read [architecture.md](architecture.md), then
[building.md](building.md).

## What is not in this repository

DeviOS also runs on real PCs. The source here is what the browser edition is made of. Some comments, error messages and
kernel files mention parts that are not here, or that have nothing to work on in the browser:

- drivers for real network, graphics, sound and USB hardware, and the 3D graphics
- the installer, the updater, the Recovery app, and swapping the running kernel on an installed drive
- the Settings app, the C compiler inside the system, and other apps for real PCs
- the scripts that made the font and icon files (`mkfont.py`, `mkicons.py`)
- the boot sector and second boot stage; the emulator puts the system into memory itself

The other pages don't repeat this. When they say "not available here", this is the reason.
