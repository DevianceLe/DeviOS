# The emulator

The emulator is a small PC in JavaScript, in [emulator/](../emulator/). It exists to run the web version of DeviOS and nothing else. The
full system for real PCs does not use it: it starts from a drive or over UEFI, or in QEMU ([building.md](building.md#the-full-system)).

- [The files](#the-files)
- [Page address options](#page-address-options)
- [The page and the worker](#the-page-and-the-worker)
- [Processor](#processor)
- [Machine](#machine)
- [Devices](#devices)
- [The network inside the page](#the-network-inside-the-page)
- [The local server](#the-local-server)
- [The pack format](#the-pack-format)
- [The add-on format](#the-add-on-format)
- [For the developer console](#for-the-developer-console)
- [Limits](#limits)

## The files

| File | Content |
|---|---|
| [page.html](../emulator/page.html) | The web page: screen, keyboard, mouse, messages |
| [worker.js](../emulator/worker.js) | Runs the machine in the background and draws its screen |
| [cpu.js](../emulator/cpu.js) | Translates x86-64 code to WebAssembly |
| [machine.js](../emulator/machine.js) | Memory, page tables, interrupts, rare instructions, start |
| [devices.js](../emulator/devices.js) | Timer, clock, keyboard, mouse, serial port, PCI, network card |
| [net.js](../emulator/net.js) | What is at the other end of the network cable |
| [site.js](../emulator/site.js) | The pages of `devios.web` |
| [lzma.js](../emulator/lzma.js) | Unpacks the system |
| [pack.py](../emulator/pack.py) | Joins everything into one HTML file |
| [serve.py](../emulator/serve.py) | A small web server with a relay to the internet |

## Page address options

| Option | Default | Meaning |
|---|---|---|
| `w` | 1280 | Screen width, 800 to 1920. Rounded down to a multiple of 8 |
| `h` | 720 | Screen height, 600 to 1200. Rounded down to a multiple of 8 |
| `ram` | 640 | Memory in MB, 320 to 1024 |
| `doom=0` | off | Starts without Doom |
| `log` | off | Collects the kernel's log for the [developer console](#for-the-developer-console) |
| `relay=0` | off | With the local server: behaves like the live page, without the relay |

Example: `http://127.0.0.1:8020/?w=1024&h=768&doom=0`.

## The page and the worker

The page draws nothing itself. It starts a worker and hands it the canvas, so DeviOS keeps running smoothly beside the page.

| Direction | Messages |
|---|---|
| Page to worker | Start (packs, sizes, options), keys, mouse position or movement, restart |
| Worker to page | Progress, log lines, "a game wants the mouse", "this site can't be reached", "stopped" |

The worker runs the machine in pieces of 8 ms. It draws at most every 15 ms, and only when the screen changed. When DeviOS is idle, it sleeps.

**Mouse.** Normally the pointer inside DeviOS follows the real one. When a program locks the pointer, the log has a line with
`wl: pointer locked`; the worker sees it and the page takes the real mouse. Your browser's Esc ends that, and the page
passes the Esc on to DeviOS.

**Keyboard.** Keys are sent by their position. For keyboards that only send characters, such as those on phones, the page
types them as on a US keyboard. F11 and Ctrl+Shift+V stay with the browser.

## Processor

[cpu.js](../emulator/cpu.js) has no interpreter for ordinary code.

1. The first time a piece of code runs, everything that can be reached inside the same 4 KiB page becomes one WebAssembly function.
2. The next time, that function runs directly.
3. Rare instructions, such as port access or a system call, are done in JavaScript.
4. When a program writes to a page with translated code, that code is thrown away. After 12000 functions, all are.

Flags of the processor are only calculated when something needs them. Memory addresses go through three tables of recent
translations: for the kernel, for a program's entry into the kernel, and for the program itself.

It has the 64-bit whole-number instructions. It has no SSE and no x87.

## Machine

[machine.js](../emulator/machine.js) is the main board. At a start it puts these into memory:

| Address | Content |
|---|---|
| `0x520` | Screen address and size, for the kernel |
| `0x1000` | The first page tables |
| `0xA000` | List of memory areas |
| `0xE0000` | A small set of ACPI tables, for switching off |
| `0x100000` | `kernel.bin` |
| Top of the memory | `rdisk.bin`, the disk |

The screen is at `0xE0000000`, the network card at `0xFEB00000`. The time stamp counter runs at 1 GHz. The kernel starts at
`0x100000`, already in 64-bit mode.

A restart makes a new machine from the original kernel and disk.

## Devices

| Device | Details |
|---|---|
| Interrupts | Two 8259 controllers |
| Timer | 8254 |
| Clock | CMOS clock, with your computer's time in UTC |
| Keyboard, mouse | 8042 controller. The mouse has a wheel and 5 buttons |
| Serial port | COM1, output only |
| PCI | A host bridge (8086:1237), and an e1000 network card (8086:100e) on interrupt 11 |
| Power | Port `0x604` switches off, port `0xCF9` restarts |

There is no sound, no USB, no disk controller and no graphics card.

## The network inside the page

DeviOS sees an ordinary cable. The page plays everything behind it:

| Address | What it is |
|---|---|
| 10.0.2.15 | DeviOS, by DHCP |
| 10.0.2.2 | Router, and the site `devios.web` |
| 10.0.2.3 | DNS server |
| 198.18.0.0/15 | Every other name gets an address from here. So the page knows which name a connection is for |

- **Ping** works for addresses that start with 10.
- **Time.** Every time server gives your computer's time. DeviOS only asks if [Internet Time](network.md#internet-time) is on.
- **Names** without a dot, and those that end in `.local`, `.lan` or `.arpa`, don't exist.

What happens with a connection to a real website depends on where the page comes from:

| Page from | What works |
|---|---|
| The local server | Each connection goes through its relay. HTTP and HTTPS work, and the encryption is DeviOS's own from end to end |
| Anywhere else | A web page can't open network connections. For plain `http://` addresses the page asks the browser to fetch them over HTTPS. That works only for sites that allow other pages to read them. `https://` addresses don't work |

## The local server

```bash
python3 emulator/serve.py docs          # http://127.0.0.1:8020/
python3 emulator/serve.py docs 9000     # another port
```

It needs only Python 3. It is careful, because it opens connections for a web page:

- It listens only on this computer.
- It takes relay requests only from its own page.
- It connects only to ports 80 and 443, and only to public addresses. Your home network and your own computer can't be reached through it.

Stop it with Ctrl+C.

## The pack format

[pack.py](../emulator/pack.py) makes one HTML file:

```bash
python3 emulator/pack.py image docs/index.html
```

| Part | Content |
|---|---|
| `page.html` | With two placeholders, `@PACK@` and `@CODE@` |
| `@CODE@` | `cpu.js`, `machine.js`, `devices.js`, `net.js`, `lzma.js`, `site.js`, `worker.js`, without comments |
| `@PACK@` | The system, compressed with LZMA and written in base64 |

The unpacked system is: u32 size of the kernel, `kernel.bin`, `rdisk.bin`. If the file is larger than 2 MiB, `pack.py` ends with an
error, but the file is written.

## The add-on format

An add-on turns one disk into another. `docs/doom.bin` is one:

```bash
python3 emulator/pack.py --add OLD_DIR NEW_DIR OUT.bin
```

Both folders need an `rdisk.bin`. The file is LZMA again. Inside:

| Part | Content |
|---|---|
| u32 | Number of steps |
| u32 | Size of the new disk |
| u32 | Checksum (FNV-1a) of the old disk |
| Steps, 8 bytes each | u32 how many pieces of 512 bytes, u32 from which piece of the old disk, or `0xffffffff` for new data |
| New data | In order |

If the checksum doesn't fit, the page ignores the add-on and starts without it. The page always asks for a file with the name `doom.bin`.

## For the developer console

| Name | Use |
|---|---|
| `devios.type('ls\n')` | Types text into DeviOS |
| `devios.log` | Log lines, with `?log` |
| `devios.marks` | Times of a few events |
| `devios.worker.postMessage({ ask: 1 })` | Asks for numbers. They arrive in `devios.stats` |

`devios.type` can lose letters when you send more than about 100 at once: see [kernel.md](kernel.md#input).

## Limits

- One processor. It is a good deal slower than a real one.
- About 700 MB of memory in your browser, with the default size.
- No SSE and x87, so ordinary Linux programs don't run.
- No sound, no 3D, no USB.
- Nothing is saved.

All of these are in the full system, which runs on real PCs and in QEMU: [README.md](README.md#which-edition-a-page-speaks-of).
