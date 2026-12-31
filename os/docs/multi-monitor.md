# Several monitors

DeviOS can show one desktop across several monitors: windows move from one to the next, each monitor has its own resolution
and refresh rate, and each monitor has a taskbar of its own (the main one on the monitor you choose as the main screen). This document says which computers can do
it, how to set it up in Settings > Displays, which files hold the layout, and how it is built.

**Where it works today:** NVIDIA GeForce RTX 4060 (AD107) and RTX 5060 cards (GB206: the desktop RTX 5060 Ti and the RTX 5060
Laptop GPU), driven by DeviOS's NVIDIA add-on ([nvidia.md](nvidia.md)). On every other graphics chip DeviOS shows the one
monitor the firmware lit at power-on, as before.

## Using it

### Settings > Displays

`dv-settings displays` opens the page.

1. Switch on **Use multiple monitors**. This counts from the next start (it is read when the NVIDIA add-on loads), so
   restart once.
2. After the restart, every monitor is listed and drawn in an arrangement. Drag them into place; the **main screen** (the
   one with the taskbar) is always the top-left one, at 0,0, and the others are placed right of it and below it.
3. For each monitor choose its **resolution** and **refresh rate**, switch it **on or off**, or make it the main screen.
4. **Apply.** The compositor sets its outputs up again at once; your programs keep running. "Keep these display settings?"
   puts everything back after 15 seconds without an answer.

Changes that need the monitors lit again (a new resolution on a monitor that is off, another main screen) count from the
next start. Until then the monitors in use stay as they are, so nothing goes dark half way.

**One monitor of the kernel's** always shows the kernel's own screen at the kernel's size: the start, the panic screen and
Recovery. Settings picks it: the main screen when it runs at that size, else the monitor the firmware lit, else another that
can show that size.

### Windows on several monitors

- Drag a window to a monitor's edge and it docks to that monitor's half, quarter or whole. At an edge between two monitors it
  docks only once the pointer has stayed there for 300 ms, so a window dragged across does not dock on the way.
- <kbd>Super</kbd>+<kbd>Left</kbd>/<kbd>Right</kbd> dock a window, then go on to the monitor beside.
- <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>Left</kbd>/<kbd>Right</kbd>, or **Move to monitor** in the window menu, take a window
  to the next monitor as it is (docked the same, maximised, or at the same place in proportion).
- <kbd>Super</kbd>+<kbd>T</kbd> tiles each monitor's windows apart.
- When the monitors change, docked and tiled windows take their places again on their monitor.
- A compositor too old to send the shell its list of monitors (a new one waits for a restart while Wayland programs are open): the shell then
  reads `/etc/devios/outputs.conf` itself, as the compositor does.
- The pointer never sits in a gap between monitors.

### A taskbar on every monitor

dv-shell puts a taskbar at the foot of each monitor's work area, each with its own Start button, tray (the system's icons and programs' ones such as
Discord's), clock and the buttons of the windows on that monitor, as KDE and Windows do. Settings > Appearance > "Every taskbar shows all windows"
writes `windows=all` in `/etc/devios/taskbar.conf` (the shell reads it again within 2 s). The main screen's taskbar is the one there always was: with
one monitor nothing changes. The Start menu, the clock's notification list, the volume and brightness panels, the tray's menus and tips open on the
monitor whose taskbar was pressed (Super opens Start on the main screen); notification toasts stay on the main screen. A fullscreen window hides only
its own monitor's taskbar. Monitors that come and go make and take their taskbars without a restart.

<kbd>Print Screen</kbd> takes all monitors in one picture, <kbd>Shift</kbd>+<kbd>Print Screen</kbd> the one under the pointer
([screenshots.md](screenshots.md)). At shutdown every monitor fades with the shutdown screen ([boot-intro.md](boot-intro.md)).

### Files

| File | What it does |
|---|---|
| `/etc/devios/nvidia-heads.on` | "Use multiple monitors": every monitor lit by the NVIDIA add-on. Lines: `stage 2`, `console NAME` (the monitor that shows the kernel's screen), `mode NAME WxH@HZ`, `off NAME`. Read at the add-on's next load. |
| `/etc/devios/nvidia-heads.off` | the monitor part of the NVIDIA add-on is not loaded at all: the firmware's picture, one monitor |
| `/etc/devios/outputs.conf` | the layout: where each monitor sits on the desktop. The compositor follows a change within a second |
| `/etc/devios/outputs.conf.next` | a layout waiting for the monitors to be lit as it needs; the compositor makes it `outputs.conf` once they are |
| `/proc/driver/nvidia/heads` | what the add-on sees and does: stage, displays, heads, each monitor's modes (`modes NAME WxH@mHz[*] ...`), frames, the last failure |

**`outputs.conf`**, one monitor a line:

```
NAME WxH+X+Y [primary] [dev|fb|fake] [mm=WxH] [hz=N]
```

For example four monitors, three in a row and a wide one below the middle:

```
DP-3      1920x1080+0+0       dev primary
DP-2      1920x1080+1920+0    dev hz=75
HDMI-A-1  1920x1080+3840+0    dev
DP-1      2560x1080+1644+1080 dev hz=75
```

- NAME is the connector's name as Linux's NVIDIA driver numbers it (`DP-1`, `HDMI-A-1` ...): the kind and the count in the
  order of the card's display ids. `/proc/driver/nvidia/heads` lists them.
- `dev` is a monitor lit by the NVIDIA add-on; `fb` the kernel's own screen (`/dev/fb`); `fake` a screen in memory only,
  which nobody sees (for trying layouts on a computer with one monitor).
- The desktop is the box around all rectangles; gaps are allowed.
- Without the file the monitors stand side by side, the one with the kernel's screen first, the others in the card's order.
- `comp.outputs=` on the kernel command line gives the same layout, with `:` between the words and `,` between monitors.

### Without "Use multiple monitors"

On a card that shows the screen, the NVIDIA add-on lights only the monitor of the kernel's screen (the one the firmware lit),
and the other monitors stay dark, as with the firmware. On a laptop whose panel another chip shows (some laptops with an RTX
5060 and a Radeon), it does nothing; with the file it lights the monitors on the NVIDIA card's own outputs, each as a screen of
its own beside the panel (not tried yet).

## How it works

Two halves: the compositor shows one desktop over several outputs, and an add-on of the NVIDIA driver lights every monitor and
gives each one a picture.

### nvidia-heads.ko: lighting the monitors

Lighting a second monitor is a whole mode set: an output resource for each connector, the head's timings and pixel clock, the
check that the card's memory can feed all heads, HDMI's infoframes, and on DisplayPort the link training with the monitor.
NVIDIA's own **nvidia-modeset** (NVKMS) is exactly the code for this, about 88,000 lines of C plus its DisplayPort library in
C++. DeviOS builds it from NVIDIA's open source as an add-on, `nvidia-heads.ko`, with a layer of its own under it and a small
client of NVKMS's kernel interface (KAPI) over it. There is no DRM and no nvidia-drm.

| File | Job |
|---|---|
| [`kernel/addons/nvidia/nvkms_os.c`](../kernel/addons/nvidia/nvkms_os.c) | the 64 functions NVKMS asks of an operating system: memory, timers and work on a thread of its own, semaphores, the core through the running NVIDIA driver, the GPU list, the open and ioctl of a kernel client |
| [`kernel/addons/nvidia/nvheads.c`](../kernel/addons/nvidia/nvheads.c) | the add-on and the KAPI client: stages, monitors, heads, `/dev/nvheads`, `/proc/driver/nvidia/heads` |
| [`kernel/addons/nvidia/nvheads_con.c`](../kernel/addons/nvidia/nvheads_con.c) | the console head: the kernel's own framebuffer as a memory object NVKMS can show |
| [`tools/nvidia/heads.sh`](../tools/nvidia/heads.sh) | the build |

**Building it.** `heads.sh` is not part of `make`, like the NVIDIA driver itself. It needs NVIDIA's open-source kernel modules,
version 620.85.02, which are not in this repository:

```bash
NVIDIA_SRC=/path/to/nvidia-open-source bash tools/nvidia/heads.sh    # build/nvidia/nvidia-heads.ko
```

It copies NVIDIA's `src/nvidia-modeset` and `src/common` (the source itself is only read) and renames one struct member, `or`,
to `or_`, because in C++ `or` is an operator and DeviOS's C++ compiler has no `-fno-operator-names`. NVIDIA's own Makefile then
builds the core: its C files with gcc, its C++ DisplayPort library with DeviOS's own C++ compiler (through
`tools/nvidia/cxxwrap.sh`). It has no static constructors, no SSE and no exceptions. Our files are added and everything is
linked with `ld -r` into one add-on, which goes into the NVIDIA package beside the driver. NVIDIA's firmware is not part of it.

**Where it runs.** Only beside the running NVIDIA driver, on a card whose row in `nvdv_cards.c` has `NVC_KMS`. It names no PCI
ids, so no computer loads it by itself: the NVIDIA package's start job loads it after the driver, unless
`/etc/devios/nvidia-heads.off` is there.

**Stages** (`heads.stage=N` on the command line, or `stage N` in `nvidia-heads.on`):

| Stage | What it does | The monitors |
|---|---|---|
| 1 look | through the driver's core only, with a client of its own: every display the card has, which have a monitor, which are lit, the connector type, each monitor's EDID (maker, size, own mode) | nothing changes |
| 2 take | NVKMS takes the display: every connected display gets its preferred mode (or the one chosen), a head and a picture in the card's memory, all in one mode set | dark for a moment, then every monitor shows its own picture |

Stage 1 always runs first: its names are the ones stage 2 and `outputs.conf` use. Without `nvidia-heads.on`, a chip goes to
stage 2 by itself only when its row has `NVC_KMS_RAN` (stage 2 has been seen working on it), else it stops after stage 1.

**The console head.** One head keeps showing the kernel's own screen: it scans out the driver's console memory (the
firmware's framebuffer, where the kernel and `/dev/fb` draw) in a mode of the kernel's size. So the start, the panic screen
and Recovery stay on a monitor whatever the compositor does. Stage 2 goes on only when some monitor can show that size;
otherwise it gives the display back and the firmware's picture comes back.

**`/dev/nvheads`** (stage 2): `NVH_INFO` gives the heads (connector name, size, refresh, millimetres, EDID maker, and
`NVH_CONSOLE` for the console head); `mmap` at `NVH_MMAP_OFF(i)` gives head i's picture (write-combined card memory; the
console head's is the firmware's framebuffer); `NVH_DAMAGE` reports what was drawn. A head's picture is cleared to black before
its monitor lights. Each monitor's modes are asked of NVKMS once, at the take.

**Going back.** A failure in stage 2 frees what NVKMS has, and NVKMS gives the display back to the driver, which restores the
firmware's picture when it can. `/var/lib/devios/nvidia-heads.start` is written before stage 2 and removed after 120 seconds
with the heads up, or at an orderly unload. While it is there, a load does nothing (the last start did not last): remove it to
try again.

**At the start.** The NVIDIA start job runs before the desktop, and the session manager holds the compositor back until the
card's start is over (8 seconds at most; [session.md](session.md#the-boot-settles-first)). So the compositor finds
`/dev/nvheads` at its start and the desktop comes up on every monitor at once. The take itself runs during the boot screen,
which goes on showing on the console head.

**At shutdown.** The ACPI add-on's shutdown calls `nvheads_shutdown_level` at each frame of its fade with the same brightness;
the other heads darken by an ordered dissolve and are black when the kernel's screen is. From the first call `NVH_DAMAGE`
answers `NVH_HELD`, and the compositor draws on them no more.

### dv-compositor: one desktop over several outputs

[`user/comp/comp_out.h`](../user/comp/comp_out.h) and [`comp_out.c`](../user/comp/comp_out.c) hold the geometry: the desktop is
one canvas, the box around every output's rectangle, and each output shows its rectangle of it. An output is `fb` (the
kernel's `/dev/fb` screen), `fake` (memory only) or `dev` (a head of `/dev/nvheads`). With one output and no layout the
compositor works exactly as it always did, composing straight into the kernel's back buffer. A layout with `dev` outputs but no
heads up is refused (one screen).

- **Changes while it runs.** The compositor sets its outputs up again without a restart when the heads or `outputs.conf`
  change (it looks once a second, or at once on the word `outputs` on `/run/dv-lock`). While `nvidia-heads.on` is there and
  the heads are not up yet (the first three minutes) it looks for `/dev/nvheads` every 100 ms. The wallpaper is decoded for
  the new canvas before the next frame. A head that shows no part of the desktop is made black.
- **The shell's place.** The taskbar, Start menu and desktop icons draw at the canvas's 0,0. The compositor tells the shell the
  main screen's size and every output with its work area (at the shell's hello and whenever the outputs change), and the shell
  makes its taskbar and desktop again at that size. So the main screen has to be at 0,0 but may be any size, and the
  kernel's screen may be on another monitor.
- **The other taskbars.** dv-compositor finds the taskbars among the shell's layers (`tb_marks` in
  [`user/comp/comp_shell.c`](../user/comp/comp_shell.c), `comp: taskbars on 4 of 4 outputs`), keeps their room out of that output's work area, fits
  maximised windows again, and says so to the shell with a flags word after the list of outputs (`SH_OUTS_TASKBARS`,
  [`user/include/dvtray.h`](../user/include/dvtray.h)). The shell makes the other taskbars only when that flag comes (`shell: taskbars 4 (monitors 4)`),
  so a new dv-shell with an older dv-compositor keeps one taskbar.
- **Docking and tiling** per monitor are in the shell ([`user/shell/sh_tile.c`](../user/shell/sh_tile.c)). After a change, a
  docked window finds its monitor by its corner, else by its place in the list, else the nearest.
- **The pointer.** With several monitors the compositor draws the pointer itself, and keeps it out of gaps in the canvas.
- **Settings > Displays** is [`user/settings/pg_displays.c`](../user/settings/pg_displays.c): it reads
  `/proc/driver/nvidia/heads`, `outputs.conf` and `nvidia-heads.on`, writes them on Apply, and keeps the old files for "Keep".

## Limits

- **NVIDIA RTX 4060 and 5060 cards only.** Intel, Radeon and other cards show one monitor.
- **No page flips yet:** one picture per head, so tearing is possible, as on the firmware's framebuffer. Flips (two pictures,
  a mode set with only the surface changed, at vertical blank) are the next step.
- **Wayland programs** keep the outputs they saw when the compositor started; outputs added later are not announced to them
  yet.
- **Sound over HDMI and DisplayPort** from the NVIDIA card does not play yet: the HD Audio driver takes only the first HD Audio
  controller, and NVIDIA's HDMI codec needs its own codec code and the audio switched on per connector.
- While NVKMS has the display, the firmware's picture is on no monitor; the kernel's screens are on the console head. If
  stage 2 fails part way, a monitor may stay dark until the next start.
- A laptop's external monitors beside its panel have not been tried.
