# Intel graphics (intelgfx)

The add-on `intelgfx` drives the display and the blitter of Intel's Gen9 graphics: Skylake, Kaby Lake, Coffee Lake and Comet Lake, for example the UHD
Graphics 630. It has run on a few desktop PCs with a UHD Graphics 630, with a monitor and without one. Read this if you have such a PC, or if you want to
work on the driver. [graphics.md](graphics.md) says what DeviOS does with other graphics.

Without the add-on DeviOS shows its picture in the memory that the firmware set up, and the CPU copies every frame there.

**What you get:** no tearing (each frame is shown by a page flip at the start of a refresh), and the graphics chip copies the frames and the windows instead
of the CPU ([gfxaccel.md](gfxaccel.md)). **What you don't get:** 3D for programs (OpenGL programs draw with the CPU, [opengl.md](opengl.md)), another
resolution than the firmware's, more than one monitor.

## When it drives anything

The add-on comes in the package `mod-intelgfx` and is on by default. It drives the chip only when all of this is true; otherwise it writes one `intel: off: ...`
line to the log and the firmware's picture stays:

- `/etc/devios/intel.off` does not exist, and `intel=off` is not on the command line.
- The last start lasted. The driver writes `/etc/devios/intel.try` when it starts and removes it once the desktop has run 30 seconds under it (or when the
  add-on is unloaded in order). If the file is still there at the next start, the driver stays off once and counts that in `/etc/devios/intel.failed`.
  After two such starts in a row it stays off until you delete `intel.failed`. A start that lasts removes it.
- The chip is of the Gen9 family, and the screen DeviOS draws on lies in its aperture (or, without a monitor, in the stand-in described below).
- No other display driver is at work. On a PC whose monitor hangs on another card the Intel chip is left alone.

**The way back:** when a flip does not land within 60 ms, or the blitter does not finish within 100 ms, the firmware's picture comes back and the desktop goes
on in it. `modunload intelgfx` does the same in order and puts the graphics addresses back as they were. If the add-on crashes, the kernel writes the saved
display registers back itself (the plane points at the firmware's picture again, the cursor plane is off).

## Without a monitor

Some PCs start without a monitor. Their firmware then lights nothing and offers no picture, and DeviOS's UEFI loader (`boot/efi/main.c`) gives the kernel a
stand-in: 16 MiB of memory with a 1920x1080 picture. `headless=WxH` in the boot entry's options picks another size, from 640x480 up to 1920x1080 (the width is
rounded down to a multiple of 16).

On such a PC the driver runs *headless* (`igfx_head.c`). It writes no display register, since there is no pipe to drive. It puts the stand-in's pages into the
chip's address space and copies each frame's changed rectangles into it with the blitter. Nothing scans the stand-in out, so the CPU does not wait for those
copies, and the pointer is not drawn into it (`intel.hlcursor=0` draws it).

Whether the compositor's own copies go to the blitter too depends on a check at the start. Without a monitor nothing reads the engine's writes from memory,
so the driver may let them go through the processor's last-level cache (it sets PPAT entry 0 to write-back in the LLC, as Linux's i915 does). It keeps that
only if a fill, a copy and two laps of the ring all read back right. Then the batches need no cache flushes and the engine is offered to the compositor; if
not, the compositor draws with the CPU, which is cheaper than flushing every rectangle.

## Commands

| Command | What it does |
|---|---|
| `intelinfo` | what the driver found and does; the same as `cat /proc/intelgfx` |
| `intelinfo check` | looks for two seconds: how many frames came by page flip and by the blitter, and whether the screen shows what was composed |
| `intelinfo fallback` | makes the next frame fail on purpose, to see the way back |
| `intelinfo test` | the self-test; it drags the Settings window around, so not while you work |
| `intelinfo monitors` | the ports' hotplug lines, and an EDID from each HDMI or DVI port that answers |
| `touch /etc/devios/intel.off` | off from the next start on |

`intelinfo check` needs something to change on screen during its two seconds: move the pointer or let the clock tick. It should end with `0 pixels differ`.

## Switches

In `/etc/devios/cmdline` (one line, spaces between), or on the kernel's command line. After a change, `modreload intelgfx` or a restart.

| Switch | What it does |
|---|---|
| `intel=off` | nothing at all, as `intel.off` |
| `intel.flip=0` | no page flips: the driver does nothing |
| `intel.blt=0` | page flips, but the CPU copies the frames |
| `intel.cursor=0` | never the cursor plane |
| `intel.accel=0` | no engine for the compositor; `intel.accel=1` offers it even when the headless check says no (with flushes) |
| `intel.ppat=0` | keep the firmware's PPAT entry 0 |
| `intel.llc=0` | headless: entry 0 stays uncached |
| `intel.bltflush=1` | write the scene's cache lines back before every copy, even when the start says that is not needed |
| `intel.gxaflush=0` | skip the cache writes around a compositor batch (only for a try) |
| `intel.headless=0` | never run headless |
| `intel.hlsync=1` | headless: wait for each frame's copies at once |
| `intel.fail=STAGE` | fail on purpose: `mmio`, `readout`, `edid`, `flip`, `cursor`, `blt`, `present`, `headless`, `coherence`, `llc`, `accel` |
| `intel.fake=1` | QEMU only, with `modules.load=intelgfx`: a stand-in for the chip (`intel.fakeport=dp`, `intel.fakehead=1` for no monitor) |

## How it works

| File in `kernel/addons/gpu/` | What is in it |
|---|---|
| [`intelgfx.c`](../kernel/addons/gpu/intelgfx.c) | the add-on (it matches any Intel display device), its self-test |
| [`igfx.h`](../kernel/addons/gpu/igfx.h) | state and register numbers |
| [`igfx_core.c`](../kernel/addons/gpu/igfx_core.c) | switches, the start's guard, registers, the global graphics address table (GGTT), stolen memory, `/proc/intelgfx`, `intelinfo` |
| [`igfx_disp.c`](../kernel/addons/gpu/igfx_disp.c) | what the firmware left on, the monitor's EDID, page flips, the cursor plane |
| [`igfx_blt.c`](../kernel/addons/gpu/igfx_blt.c) | forcewake, the blitter's ring, the frame copies, the checks at the start |
| [`igfx_head.c`](../kernel/addons/gpu/igfx_head.c) | headless mode: the stand-in in the GGTT, its present driver, the hotplug lines |
| [`igfx_fake.c`](../kernel/addons/gpu/igfx_fake.c) | the stand-in device for QEMU |

The add-on uses only what the kernel exports already (`vga_attach`, `vga_set_restore`, `pci_map_bar`, `ptext_*`): the kernel's core knows nothing of Intel.

**The display.** At the start the driver finds the pipe whose first plane is on, its transcoder, port and timing, and counts the refresh rate. It reads the
monitor's EDID: over GMBUS for HDMI and DVI, over the DisplayPort AUX channel for DisplayPort. **It sets no mode.** The firmware has already set the monitor's
preferred mode from the same EDID, and the driver only compares and logs.

**Page flips.** Buffer 0 is the firmware's picture at graphics address 0. Buffer 1 sits at 8 MiB, in stolen memory beside it (in RAM when stolen memory has no
room), inside the 16 MiB that the kernel maps write-combining. The plane's surface register is double-buffered: written at any time, taken at the next vblank.
So nothing tears. With two buffers a frame waits for the flip before it, one refresh at most.

**The cursor plane** is used only where the firmware left it room in the display buffer and a watermark. The driver computes neither, and a UEFI firmware
rarely leaves them, so expect the log line "the pointer stays drawn by the CPU".

**The blitter** runs in ring-buffer mode (not execlists). The driver takes forcewake, sets PPAT entry 0 to uncached (the display engine does not look into the
processor's cache), moves the ring's status page to a page of its own and starts the ring at 15 MiB. The kernel's composed scene is mapped at 64 MiB; each
changed rectangle becomes one `XY_SRC_COPY_BLT`, followed by `MI_FLUSH_DW` with a fence before the flip. At the start the engine proves itself: a first fence,
a fill read back, and a *snoop check*. That check leaves a RAM page in the CPU's caches, different from memory, and has the engine copy it. If the engine sees
stale memory, the CPU writes the scene's lines of each rectangle back (`clflush`) before it queues them, which is still cheaper than copying them.

**The compositor's copies** ([gfxaccel.md](gfxaccel.md)) go through the same ring: `XY_COLOR_BLT` and `XY_SRC_COPY_BLT` between the kernel's scene and a pool
at graphics address `0x06000000`. The CPU waits for each batch.

`cat /proc/intelgfx` prints the `intel:` lines of this start, then the live state: surface, live surface, scan line, frame counter, flips and where they landed,
the blitter's counters and ring registers. When a stage fails, its line says `intel: <stage> failed: <why>` with the registers. What can go on does: flips
without the blitter, the firmware's picture without flips.

The register offsets, bit layouts and command encodings come from Linux's i915 driver (version 6.12, MIT licence, Intel Corporation;
[LICENSES.md](../LICENSES.md)). No code of it was copied.

## Limits

- **No mode change.** Only the firmware's mode, which is the monitor's own when the firmware read the same EDID. The kernel's buffers stop at 1920x1080
  anyway. A mode set needs DPLL and CDCLK set-up, link training or HDMI clocks, watermarks and the display buffer's split, which i915 spreads over tens of
  thousands of lines.
- **One monitor:** the one the firmware lit. A monitor plugged into a PC that started without one stays dark until the next start; `intelinfo monitors` only
  reports it.
- **Two buffers, not three.** A third buffer would let a frame skip the wait for a vblank.
- **Ring-buffer mode.** Linux uses execlists on Gen9. If the ring never starts on some chip (`blt: ring on` does not come), execlists are the next step.
- No interrupts (everything polls with limits), no power management, no suspend.
- **No 3D for programs.** It would need Mesa's `iris` (OpenGL) and `anv` (Vulkan) and the kernel half of Linux's i915 interface: GEM objects, a page table per
  program, execlists on the render ring, the chip's workarounds, hang recovery, the queries Mesa makes. That is about the size of the Radeon's
  ([radeon-3d.md](radeon-3d.md)) plus execlists. Nothing of it is written.
