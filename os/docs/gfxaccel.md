# The desktop's copies on the graphics chip

The compositor used to put every window and the wallpaper into the screen with the CPU. On a Radeon Vega 8 (Raven) and on Intel's Gen9 graphics the graphics chip now does
those copies. The picture is the same; only who draws it is different. On every other computer the CPU goes on as before.

| Graphics | What does it | How the CPU waits |
|---|---|---|
| Radeon Vega 8 (`amdgpu.ko`) | the SDMA engine | it works on something else meanwhile |
| Intel Gen9 (`intelgfx.ko`) | the blitter | it waits for each batch |

## What goes where

For each frame `dv-compositor` (`user/comp/comp_gxa.c`, `wm.c`) splits what changed into rectangles that do not overlap:

- **To the graphics chip:** a rectangle that is one plain copy: the inside of an opaque window with nothing above it, the desktop with its icons, the wallpaper.
- **To the CPU:** everything else: shadows, round corners, see-through and scaled windows, the taskbar.
- **What the chip does not take or fails at** the CPU draws before the frame is shown. So no frame shows a wrong picture.

## Switches

| | |
|---|---|
| `gfxaccel` | the engine and its counters; the same as `/proc/gfxaccel` |
| `gfxaccel off`, `gfxaccel on` | at once; nothing of it lasts past a restart |
| `gfxaccel check on`, `gfxaccel check off` | the CPU draws every rectangle of the chip again, and the log says how many pixels differ |
| `comp.gxa=0` in `/etc/devios/cmdline` | the compositor never uses an engine |
| `gpu.accel=0`, `intel.accel=0` there | the Radeon's or Intel's driver does not offer one |

## The interface

`kernel/gfxaccel.h` has the whole contract. The core knows nothing of it.

- A graphics add-on includes `kernel/addons/gpu/gfxaccel.c` and registers a `struct gxa_engine`: a name, what it can do (`FILL`, `COPY`, `ASYNC`), and the functions `map_pool`, `unmap_pool`, `fill`,
  `copy`, `kick` and `wait`.
- That makes the device `/dev/gfxaccel`. It lends the compositor 24 MiB of memory that the chip reaches; the windows' pixels, the wallpaper and a copy of the desktop lie there.
- `INFO` says which engine it is, `RUN` takes a batch of up to 128 fills and copies, `SYNC` waits for its end. The engine may take only the first part of a batch.
- Every rectangle is checked against its memory before an engine sees it.

## Limits

- Fills are in the interface and in both drivers, but the desktop has nothing to fill yet.
- The 24 MiB stay taken while the add-on is loaded. Each exchange of the driver leaves one such piece behind, four times at most.
