<p align="center">
  <a href="https://deviancele.github.io/DeviOS/"><img src="docs/pictures/banner.jpg" alt="DeviOS" width="100%"></a>
</p>

<h3 align="center">A whole operating system in one web page. And it plays Doom.</h3>

<p align="center">
  Its own kernel, desktop, apps and web browser, all written from scratch.<br>
  1.69 MB, plus 1.5 MB for Doom. Nothing to install.
</p>

<p align="center">
  <a href="https://deviancele.github.io/DeviOS/"><img src="docs/pictures/try.svg" alt="Try it in your browser" height="48"></a>
  &nbsp;
  <a href="manual/README.md"><img src="docs/pictures/manual.svg" alt="Read the manual" height="48"></a>
</p>

<p align="center">
  <a href="https://deviancele.github.io/DeviOS/"><img src="docs/pictures/tour.gif" alt="A tour of DeviOS: the start menu, Terminal, Browser and Doom" width="800"></a>
</p>

<p align="center"><b>Have fun with it, and do whatever you want with it.</b><br>
Play with it, break it, change it, share it, build your own thing from it.</p>

<p align="center">Made by <a href="https://x.com/deviancele">@deviancele</a></p>

---

## DeviBuilder: say what you want, get an app

[![DeviBuilder and the tiny piano it made](os/docs/pictures/devibuilder-piano.png)](os/docs/devibuilder.md)

DeviBuilder is a program in the [full DeviOS for real PCs](#the-whole-system-for-real-pcs). Write a wish in plain words. Your own language model writes the app, DeviOS's own compiler builds it,
and DeviBuilder tries it before it opens. One more sentence puts it into the Start menu.

This piano came from one sentence: *Make me a tiny piano with one octave. I play it with the mouse and the letter keys, and a key lights up while it sounds.*

| | |
|:---:|:---:|
| [![DeviBuilder writes the app](os/docs/pictures/devibuilder-works.png)](os/docs/pictures/devibuilder-works.png)<br>**It writes, builds and tries** | [![A card asks for a click](os/docs/pictures/devibuilder-asks.png)](os/docs/pictures/devibuilder-asks.png)<br>**It asks before it changes your computer** |

- **Your model, your network.** DeviBuilder has no model of its own. It talks to a server that you run, such as llama.cpp's server.
- **New apps live behind a fence.** They see none of your files, and there is no internet for them until you click yes.
- **You decide.** Installing programs, changing files, running commands: each needs your click, unless you turn on Full mode.

It makes small apps, and it is only as good as your model. It is not in the web page version. **[More about DeviBuilder](os/docs/devibuilder.md)**

## What's inside

The version in the web page:

- **A real operating system.** The same DeviOS kernel that starts on real 64-bit PCs, with memory management, processes, files and networking.
- **A desktop** with windows, a start menu, a taskbar, and light and dark themes.
- **A web browser** with its own HTML, CSS and HTTPS code.
- **A Terminal** with a Unix-style shell, more than 100 commands and built-in manual pages for most of them.
- **Doom**, the 1993 shareware episode, with mouse and keyboard.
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

## The whole system, for real PCs

[`os/`](os) has the complete source of DeviOS as it runs on real computers. It is much bigger than the version in the web page. New since then:

- **Real hardware:** SATA, USB, sound, webcams, Wi-Fi, 10-gigabit network cards, and 3D on one Radeon. It has run on three PCs so far.
- **Linux programs**, and packages from Alpine Linux's catalog, Firefox among them.
- **A desktop made of programs** with its own Wayland compositor, more apps, a mixer, a camera, virtual machines.
- **Its own compiler for C and C++.** DeviOS can build itself.
- **[DeviBuilder](os/docs/devibuilder.md)**, which makes small apps with your own language model and keeps them behind a fence.
- **An installer, updates and a Recovery screen.** There is no update server; you can run your own.

There is no ready-made image to download. [The readme there](os/README.md) shows how to build it, try it in QEMU and put it on a drive.
**Installing it erases that drive.**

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
