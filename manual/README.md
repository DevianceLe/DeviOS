# DeviOS manual

DeviOS is a hobby operating system for 64-bit PCs: its own kernel, desktop, programs and compiler. It comes in two editions, and this
manual is for both. The [project README](../README.md) has the short introduction.

| | **The web version** | **The full system** |
|---|---|---|
| Runs | in a web page, on a PC made of JavaScript | on real PCs and in QEMU |
| Source | [`system/`](../system/) and [`emulator/`](../emulator/) | [`os/`](../os/README.md), with its documents in [`os/docs/`](../os/docs/README.md) |
| Build | Build 296 | Build 305.4 |
| Has | the kernel, the desktop, Files, Terminal, Editor, Browser, About, Doom | the same without Browser and Doom, plus drivers, Settings, Software and updates, Task Manager, accounts, Linux programs, 3D, its own C and C++ compiler, DeviBuilder |

| Page | What it covers |
|---|---|
| [using.md](using.md) | The desktop, windows, keyboard shortcuts, notifications, and each app |
| [terminal.md](terminal.md) | The shell, and a reference of every command |
| [architecture.md](architecture.md) | The parts of the system, and what happens from the first instruction to the desktop |
| [kernel.md](kernel.md) | Memory, tasks and processors, processes, files, add-ons, the log, the panic screen, boot options |
| [programs.md](programs.md) | How to write a program: system calls, `/dev`, `/proc`, the libraries, compiling on DeviOS itself |
| [desktop.md](desktop.md) | Compositor, Wayland protocols, shell, notifications, session, `.desktop` files, UI toolkit, fonts and icons |
| [network.md](network.md) | The network drivers, TCP/IP, sockets, DHCP, DNS, TLS |
| [emulator.md](emulator.md) | The PC in JavaScript, the page and its address options, the pack format, the local server |
| [building.md](building.md) | Building both editions from source, compiling inside DeviOS, fixing problems |

New to DeviOS: read [using.md](using.md). Want to change it: read [architecture.md](architecture.md), then
[building.md](building.md).

## Which edition a page speaks of

Most of DeviOS is the same in both: the kernel's core, the desktop's three programs, the shell and its commands, the toolkit. Where they
differ, the pages say so: "here" and "in the web version" mean the page in your browser, "on a real PC" means the full system.

The web version leaves out what has nothing to work on in a browser, or what would make the page too big:

- drivers for real drives, network cards, Wi-Fi, graphics, sound, USB and Bluetooth, and the 3D graphics
- the installer, the updates, the Recovery app, and swapping the running kernel on an installed drive
- the Settings app, Software, Task Manager, accounts and the sign-in screen
- Linux programs (the emulated processor has no floating point), the C compiler inside the system, and DeviBuilder
- the boot sector and second boot stage; the emulator puts the system into memory itself

All of these are in [`os/`](../os/README.md). Some comments, error messages and kernel files in `system/` mention them; that is the reason.
When a page says "not available here", it means the web version.

The full system has documents of its own, one for each part: [`os/docs/README.md`](../os/docs/README.md) lists them. This manual gives the
overview and links to them where they go deeper.
