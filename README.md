# DeviOS

DeviOS is a hobby operating system for 64-bit PCs, written from scratch: its own kernel, desktop, apps and web browser.
This edition runs inside a web page of 1.69 MB, on a small PC emulator written in JavaScript. And it plays Doom.

### [Try it in your browser](https://deviancele.github.io/DeviOS/)

[![Doom running in DeviOS, inside a web page](docs/pictures/doom.png)](https://deviancele.github.io/DeviOS/)

**Have fun with it, and do whatever you want with it.** Play with it, break it, change it, share it, build your own thing from it.

Made by [@deviancele](https://x.com/deviancele)

## Pictures

| | |
|---|---|
| ![The desktop](docs/pictures/desktop.png) **Desktop** | ![The web browser](docs/pictures/browser.png) **Browser** |
| ![The Terminal](docs/pictures/terminal.png) **Terminal** | ![The Files app](docs/pictures/files.png) **Files** |
| ![The start menu](docs/pictures/start.png) **Start menu** | ![Doom](docs/pictures/doom.png) **Doom** |

## Manual

Everything about DeviOS is in the **[manual](manual/README.md)**: using it, every Terminal command, how it works inside, writing
programs for it, and building it.

## How to use it

Open the [live page](https://deviancele.github.io/DeviOS/) in Chrome, Edge or Firefox on a computer with a keyboard and
mouse. The desktop is up in a few seconds. It needs about 700 MB of memory. Nothing is saved when you close the page.

| What | How |
|---|---|
| **Open an app** | Double-click its icon, or use the start button at the bottom left. |
| **Doom** | In the menus, point and click; the right button goes back. In the game, arrows or W/S walk, A/D step sideways, the mouse turns, the left button fires, and the right button or Space opens doors. Esc opens the menu and gives the mouse back. Ctrl fires too, but Ctrl+W closes the browser tab. |
| **Browser** | Open `devios.web`, a small site inside the page. |
| **Terminal** | `help` lists the commands, `man NAME` explains one. |
| **Paste** | Ctrl+Shift+V |
| **Light or dark** | Right-click the desktop. |
| **Your time zone** | In the Terminal: `echo "tz Europe/Berlin" > /proc/devctl` |
| **Set the clock from the internet** | Your choice. In the Terminal: `internet-time install`, and `internet-time remove` to take it out. |

You can add options to the address:

| Option | What it does |
|---|---|
| `?w=1024&h=768` | Screen size, from 800x600 to 1920x1200 |
| `?ram=512` | Memory in MB, from 320 to 1024 |
| `?doom=0` | Starts without Doom |

Join several with `&`, for example `?w=1024&h=768&doom=0`.

## Run it on your own computer

The live page can't reach most websites, because browsers don't let a page open its own network connections. With the small
server in this repository, DeviOS's browser reaches real sites. It needs Python 3 and nothing else:

```bash
git clone https://github.com/DevianceLe/DeviOS.git
cd DeviOS
python3 emulator/serve.py docs
```

Then open http://127.0.0.1:8020/. Only your own computer can use this server.

## Build it from source

On 64-bit Linux with `gcc`, `binutils`, `nasm`, `make` and Python 3:

```bash
make -C system -j8        # the kernel, the programs and the disk
make -C system page       # puts them into docs/index.html
```

If you only changed the emulator, this is enough:

```bash
python3 emulator/pack.py image docs/index.html
```

`docs/doom.bin` adds Doom to exactly the disk in `image/`. After a change to the system the page starts without Doom, until you
make that file again too. You need the shareware `doom1.wad` for it:

```bash
make -C doom
make -C system page WAD=/path/to/doom1.wad
```

## What is where

| Folder | What |
|---|---|
| `system/kernel/` | The kernel: memory, tasks, files, network, the Linux-style program layer. Some apps and the drawing code are here too. |
| `system/user/` | The desktop, browser, shell and commands, network service |
| `system/data/` | Fonts, icons, the start page and settings files |
| `emulator/` | The PC in JavaScript: `cpu.js` turns x86-64 code into WebAssembly while it runs, `devices.js` is the hardware, `net.js` the network |
| `doom/` | Doom for DeviOS |
| `image/` | The built kernel and disk |
| `docs/` | The live page |

## How it works

1. The page unpacks the kernel and a small disk, and starts them in a background worker.
2. The emulator translates the machine code it meets into WebAssembly, piece by piece, and keeps the result.
3. DeviOS starts as on a real PC. It finds a network card, a keyboard, a mouse and a screen, all made of JavaScript.
4. The page answers the network card itself, with its own DHCP, DNS and web server.

## Limits

This is a proof of concept: one processor, no sound, no 3D. It can't run other Linux programs. The source here is what this edition is
made of. DeviOS's drivers and apps for real PCs are not part of it.

## Licences

Do whatever you want with DeviOS and the emulator. The [MIT licence](LICENSE) says the same in legal words; it only asks you
to keep its text with copies. Doom is under the GPL, and its level data, the fonts and the certificate list have licences of
their own: see [LICENSES.md](LICENSES.md).
