# Intel graphics

The add-on `intelgfx` drives the display and the blitter of Intel's Gen9 graphics: Skylake, Kaby Lake, Coffee Lake and Comet Lake, for example the UHD Graphics
630. It has run on one real computer with a UHD Graphics 630. Without it DeviOS shows its picture through the memory that the firmware set up, copied by the CPU.

**What you get:** no tearing (each frame is shown with a page flip at the start of a refresh), and the graphics chip copies the picture and the windows instead of the CPU
([gfxaccel.md](gfxaccel.md)). **What you don't get:** 3D for programs, a change of the resolution, more than one screen.

## When it drives anything

All of this has to be true, otherwise the firmware's picture stays:

- `/etc/devios/intel.off` does not exist, and `intel=off` is not on the command line.
- The last start lasted. The driver writes `/etc/devios/intel.try` when it starts and removes it after 30 seconds. If the file is still there at the next start, the driver stays
  off once and counts that in `/etc/devios/intel.failed`. After two such starts in a row it stays off until you delete `intel.failed`.
- The graphics chip is of the Gen9 family, and it is the one that the screen hangs on.
- No other display driver is at work.

**The way back:** when a flip does not land within 60 ms or the blitter does not finish within 100 ms, the firmware's picture comes back and the desktop goes on in it. If the add-on
crashes, the core restores the display's registers.

## Commands

| | |
|---|---|
| `intelinfo` | what the driver found and does; the same as `/proc/intelgfx` |
| `intelinfo check` | looks for two seconds: how many frames came by page flip and by the blitter, and whether the screen shows what was composed |
| `intelinfo fallback` | makes the next frame fail on purpose, to see the way back |
| `intelinfo test` | the self-test; it drags the Settings window |
| `touch /etc/devios/intel.off` | off from the next start on |

On the command line (`/etc/devios/cmdline`): `intel=off`, `intel.flip=0` (nothing at all), `intel.blt=0` (flips, but the CPU copies), `intel.cursor=0`, `intel.ppat=0`, `intel.bltflush=1`,
`intel.fail=mmio|readout|edid|flip|cursor|blt|present` (a failure on purpose).

## How it works

| File in `kernel/addons/gpu/` | |
|---|---|
| `intelgfx.c` | the module and its self-test |
| `igfx.h` | state and register numbers |
| `igfx_core.c` | switches, the guard, registers, graphics addresses, `/proc/intelgfx`, `intelinfo` |
| `igfx_disp.c` | what the firmware left on, the monitor's EDID, page flips, the cursor plane |
| `igfx_blt.c` | the blitter and its checks at the start |
| `igfx_fake.c` | a stand-in for the chip, for QEMU: `modules.load=intelgfx intel.fake=1` |

- **The mode is the firmware's.** The driver reads the monitor's EDID (GMBUS for HDMI and DVI, the AUX channel for DisplayPort) and only compares.
- **Two buffers:** the firmware's one and a second beside it in the graphics memory. A frame waits for the flip before it, one refresh at most.
- **The cursor plane** is used only where the firmware left it room in the display's buffer, which is rare. Otherwise the pointer is drawn like everything else.
- **The blitter** runs in ring-buffer mode. At the start it proves itself with a fill, a copy, and a look at whether it sees the CPU's caches. If it does not, the CPU writes
  the lines of each rectangle back to memory first.
- No interrupts, no power management.

The register offsets, bit layouts and command encodings come from Linux's i915 driver (version 6.12, MIT licence, (c) Intel Corporation; [LICENSES.md](../LICENSES.md)). No code of it was copied.
