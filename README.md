<p align="center">
  <a href="https://deviancele.github.io/DeviOS/"><img src="docs/pictures/banner.jpg" alt="DeviOS" width="100%"></a>
</p>

<h3 align="center">A whole operating system in one web page. For no good reason. And yes, it runs Doom.</h3>

<p align="center">
  Its own kernel, desktop, apps and web browser, all written from scratch,<br>
  so that you can open a browser inside an operating system inside your browser.<br>
  1.84 MB, plus 1.5 MB for Doom. Nothing to install.
</p>

<p align="center">
  <a href="https://deviancele.github.io/DeviOS/"><img src="docs/pictures/try.svg" alt="Try it in your browser" height="48"></a>
  &nbsp;
  <a href="manual/README.md"><img src="docs/pictures/manual.svg" alt="Read the manual" height="48"></a>
</p>

<p align="center">
  <a href="https://deviancele.github.io/DeviOS/"><img src="docs/pictures/tour.gif" alt="A tour of DeviOS: the start, the start menu, Terminal, Browser and Doom" width="800"></a>
</p>

<p align="center"><b>Have fun with it, and do whatever you want with it.</b><br>
Play with it, break it, change it, share it, build your own thing from it.</p>

<p align="center">Made by <a href="https://x.com/deviancele">@deviancele</a></p>

---

## Is DeviOS Linux? No.

**DeviOS is its own operating system, written from scratch.** It is not a Linux distribution and it does not use the Linux
kernel. Everything that makes it an operating system is DeviOS's own code:

- **The kernel:** memory, processes and threads, the scheduler for all processor cores, files and filesystems, networking, USB
  and the drivers.
- **The desktop:** its own window manager and compositor, toolkit, start menu, taskbar and apps.
- **The Terminal:** its own shell and its own commands, with their own manual pages.
- **The tools that build it:** its own C and C++ compiler, assembler and linker. The full system compiles itself, kernel
  included, with nothing but its own tools.

**So why do people think it's Linux?**

- **It runs Linux programs.** The full system has a Linux layer: it understands the system calls that Linux programs make,
  so programs built for Linux run on DeviOS unchanged, Firefox from Alpine Linux's catalog among them. Windows has done
  the same with its Subsystem for Linux, and FreeBSD with its Linux emulation. The programs think they are on Linux; the
  kernel underneath is DeviOS.
- **It feels like Unix.** The Terminal has the commands you know (`ls`, `cd`, `cat`, `grep` …), because they are useful,
  not because they come from Linux.
- **Some drivers learned from Linux.** A few hardware drivers are ported from Linux's open-source driver code, under its
  licence and with its source named in each file, the way many operating systems share driver knowledge. They are
  rewritten to fit DeviOS's own kernel.
- **You build the web demo on Linux.** That is only the computer you build it on. The full system builds itself.

In short: **Linux programs run on DeviOS, but DeviOS is not Linux.**

## Silly things to try

**[Open the demo](https://deviancele.github.io/DeviOS/)**, wait a few seconds for the desktop, and then:

1. **Play Doom.** It is on the desktop. There is no sound, so you have to make the noises yourself.
2. **Delete everything.** Open the Terminal *in the demo* and type `rm -rf /*`. The apps are gone, and the desktop doesn't even blink. **Never type this into your own computer's terminal:** there it deletes your files for real.
3. **Now try to open the Browser.** Oh no.
4. **Switch it off.** Type `poweroff`, then click **Start again**. Everything is back, as if nothing had happened.
5. **Go deeper.** Open Browser and type `devios.web`: a website that lives inside the page, served to a computer that lives inside the page.
6. **Show it to somebody** in full screen and tell them it's your new laptop.

[![DeviOS after rm -rf /*: the desktop is still there, and a message says that the browser is not installed on this system](docs/pictures/wreck.png)](https://deviancele.github.io/DeviOS/)

*Step 3. You can't break anything that a click doesn't bring back.*

**Fun facts**

- The moving picture at the top is almost half as big as the whole operating system.
- It misses fitting on a floppy disk by about 450 KB. So close.
- There is a complete PC in the page, made of JavaScript: a processor, memory, a network card. DeviOS has no idea.
- Your fast computer works hard to pretend to be a much slower one.

## What's inside

It is a joke, but it's a real one:

- **A real operating system.** The same DeviOS kernel that starts on real 64-bit PCs, with memory management, processes, files and networking.
- **A desktop** with windows, a start menu, a taskbar, and light and dark themes.
- **A web browser** with its own HTML, CSS and HTTPS code.
- **A Terminal** with a Unix-style shell, more than 100 commands and built-in manual pages for most of them.
- **Doom**, the 1993 shareware episode, with mouse and keyboard. Of course.
- **A PC made of JavaScript** that turns the machine code of DeviOS into WebAssembly while it runs.

| | |
|:---:|:---:|
| ![The desktop](docs/pictures/desktop.png)<br>**Desktop** | ![Doom](docs/pictures/doom.png)<br>**Doom** |
| ![The web browser](docs/pictures/browser.png)<br>**Browser** | ![The Terminal](docs/pictures/terminal.png)<br>**Terminal** |
| ![The Files app](docs/pictures/files.png)<br>**Files** | ![The start menu](docs/pictures/start.png)<br>**Start menu** |

## How to use it

Open the **[live page](https://deviancele.github.io/DeviOS/)** in Chrome, Edge or Firefox, on a computer with a keyboard and mouse.
The desktop is up in a few seconds. It needs about 700 MB of memory. Nothing is saved when you close the page.

| I want to... | Do this |
|---|---|
| **Open an app** | Double-click its icon, or click the **D** at the bottom left |
| **Browse** | Open Browser and type `devios.web`, a small site inside the page |
| **Use the Terminal** | `help` lists the commands, `man ls` explains `ls` |
| **Paste text** | <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>V</kbd> |
| **Switch between light and dark** | Right-click the desktop |
| **Set my time zone** | In the Terminal: `echo "tz Europe/Berlin" > /proc/devctl` |
| **Set the clock from the internet** | In the Terminal: `internet-time install`. To take it out again: `internet-time remove` |

### Playing Doom

| Key | What it does |
|---|---|
| <kbd>W</kbd> <kbd>S</kbd> or <kbd>↑</kbd> <kbd>↓</kbd> | Walk |
| <kbd>A</kbd> <kbd>D</kbd> | Step sideways |
| Mouse, or <kbd>←</kbd> <kbd>→</kbd> | Turn |
| Left button, or <kbd>Ctrl</kbd> | Fire |
| Right button, or <kbd>Space</kbd> | Open doors |
| <kbd>Esc</kbd> | Menu, and gives your mouse back |

In the menus, point and click. The right button goes back. Take care with <kbd>Ctrl</kbd>+<kbd>W</kbd>: it closes the browser tab.

### Options

Add these to the end of the page's address, joined with `&`: for example `?w=1024&h=768&doom=0`.

| Option | What it does |
|---|---|
| `?w=1024&h=768` | Screen size, from 800x600 to 1920x1200 |
| `?ram=512` | Memory in MB, from 320 to 1024 |
| `?doom=0` | Starts without Doom |

## Run it on your own computer

On the live page, DeviOS can't reach most websites, because browsers don't let a page open its own network connections. With the
small server in this repository it reaches the real web. All it needs is Python 3:

```bash
git clone https://github.com/DevianceLe/DeviOS.git
cd DeviOS
python3 emulator/serve.py docs
```

Then open http://127.0.0.1:8020/. Only your own computer can use this server.

## It got out of hand: the whole system, for real PCs

The demo is the small one. [`os/`](os) has the complete source of DeviOS as it runs on real computers. It is much bigger than the version in the web page. New since then:

- **Real hardware:** SATA and NVMe drives, USB, sound, webcams, Wi-Fi, 10-gigabit network cards, Intel's UHD 630 graphics, and 3D on one Radeon. It has run on three PCs so far.
- **The graphics chip draws the windows** on that Radeon and on Intel's graphics, so the processor has less to do.
- **Linux programs**, and packages from Alpine Linux's catalog, Firefox among them.
- **A desktop made of programs** with its own Wayland compositor, more apps, a mixer, a camera, virtual machines.
- **Its own compiler for C and C++.** DeviOS can build itself.
- **An installer,** also for a place beside another system on the same drive, **updates and a Recovery screen.** There is no update server; you can run your own.

There is no ready-made image to download. [The readme there](os/README.md) shows how to build it, try it in QEMU and put it on a drive.
**Installing it erases the drive or the partition you give it.** Make a backup first.

### DeviBuilder: say what you want, get an app

[![DeviBuilder and the tiny piano it made](os/docs/pictures/devibuilder-piano.png)](os/docs/devibuilder.md)

This piano came from one sentence: *Make me a tiny piano with one octave. I play it with the mouse and the letter keys, and a key lights up while it sounds.*
Your own language model writes the app, DeviOS's own compiler builds it, and it stays behind a fence, away from your files. DeviBuilder is in the full system only, not in the web demo.
**[See it work, and what it asks before it does things](os/docs/devibuilder.md)**

## Change it and build it

This is about the version in the web page.

On 64-bit Linux with `gcc`, `binutils`, `nasm`, `make` and Python 3:

```bash
make -C system -j8        # the kernel, the programs and the disk
make -C system page       # puts them into docs/index.html
```

[Building](manual/building.md) has the rest, such as adding Doom to your own build. [Writing programs](manual/programs.md) shows how to
make an app of your own.

| Folder | What's in it |
|---|---|
| [`system/`](system) | DeviOS: the kernel, the desktop, the apps, the fonts and icons |
| [`emulator/`](emulator) | The PC in JavaScript: processor, hardware and network |
| [`doom/`](doom) | Doom for DeviOS |
| [`manual/`](manual/README.md) | The manual |
| [`image/`](image) | The built kernel and disk |
| [`docs/`](docs) | The live page |
| [`os/`](os) | The whole system for real PCs, with its own build and documents |

## How it works

1. The page unpacks the kernel and a small disk, and starts them in a background worker.
2. The emulator translates the machine code it meets into WebAssembly, piece by piece, and keeps the result.
3. DeviOS starts as on a real PC. It finds a network card, a keyboard, a mouse and a screen, all made of JavaScript.
4. The page answers the network card itself, with its own DHCP, DNS and web server.

More in the manual: [architecture](manual/architecture.md), [kernel](manual/kernel.md), [desktop](manual/desktop.md),
[network](manual/network.md), [emulator](manual/emulator.md).

**The limits:** the version in the page is a proof of concept. It has one processor, no sound and no 3D, and it can't run other Linux programs. The
drivers and apps for real PCs are in [`os/`](os).

## Licence

Do whatever you want with DeviOS and the emulator. The [MIT licence](LICENSE) says the same in legal words; it only asks you to keep
its text with copies. Doom and some drivers in `os/` are under the GPL, and Doom's level data, the fonts and the certificate list have licences of their own: see
[LICENSES.md](LICENSES.md).
