# The desktop's copies on the graphics chip (gfxaccel)

DeviOS's compositor, `dv-compositor`, puts the windows and the wallpaper together into one picture of the screen. Where a graphics driver offers an engine,
the graphics chip does the plain copies of that work and the CPU does the rest. The picture is the same either way; only who draws it differs. Read this if
you want to know who draws your desktop, switch it off, or give another graphics driver an engine.

## Who does it

| Graphics | Add-on | Engine | How the CPU waits |
|---|---|---|---|
| Radeon Vega 8 (Raven, Ryzen 2000 laptops) | `amdgpu.ko` | the SDMA engine ([radeon-driver.md](radeon-driver.md)) | it works on meanwhile; a fence, polled at the frame's end |
| Intel Gen9, with a monitor | `intelgfx.ko` | the blitter ([intel-driver.md](intel-driver.md)) | it waits for each batch; the cache lines of each rectangle are written back before and dropped after |
| Intel Gen9, without a monitor | `intelgfx.ko` | the blitter, through the processor's last-level cache | it waits for each batch, no flushes (only when the check at the start passes) |
| Radeon HD 6000 (Caicos) | `radeonhd.ko` | the DMA engine through a GART of its own ([radeonhd.md](radeonhd.md)) | it works on meanwhile; a fence, polled at the next batch |
| NVIDIA RTX 5060 Ti, RTX 4060 | `nvidia-gxa.ko` | a copy engine of the card ([nvidia.md](nvidia.md)) | it works on meanwhile; a semaphore, polled at the frame's end |
| anything else | none | the CPU does everything | |

The NVIDIA engine is new: so far it has run only against a stand-in that checks every command, not on a card. On a laptop whose panel another chip shows, it
stays off unless `/etc/devios/nvidia-gxa.on` exists (the other chip should compose there, and the NVIDIA chip would be kept awake for it). On several monitors
at once ([multi-monitor.md](multi-monitor.md)) the compositor's canvas is the device's own scene (`SCENE`, below); of the engines only NVIDIA's (and the
stand-in) reach such a scene so far, so with the Radeon, the Radeon HD or Intel a desktop over several monitors is composed by the CPU.

One computer has one engine at most: the first graphics add-on that registers one owns `/dev/gfxaccel`.

## What goes where

For each frame `dv-compositor` ([`user/comp/comp_gxa.c`](../user/comp/comp_gxa.c), [`wm.c`](../user/comp/wm.c)) splits what changed into rectangles that do not
overlap:

- **To the engine:** a rectangle that is one plain copy: the inside of an opaque window with nothing above it, the shell's desktop with its icons (a copy of it
  lies in the engine's pool, kept up to date), the wallpaper.
- **To the CPU:** everything else: shadows, round corners, see-through and scaled windows, the taskbar. The CPU draws these while the engine works.
- **What the engine does not take, or fails at,** the CPU draws before the frame is shown. So no frame shows a wrong picture.

The engine may come after the desktop: the compositor asks for one every 2 seconds for two minutes, then every 30 seconds, and moves its surfaces into the
engine's pool when one comes. A driver that is reloaded or updated brings a new pool, and the compositor takes it over.

## Switches

| Switch | What it does |
|---|---|
| `gfxaccel` | the engine and its counters; the same as `cat /proc/gfxaccel` |
| `gfxaccel off`, `gfxaccel on` | at once: off, the CPU draws everything from the next frame; on, the engine again within 2 s. Nothing of it lasts past a restart |
| `gfxaccel check on`, `gfxaccel check off` | the CPU draws every rectangle of the engine again and the log says every 10 s how many pixels differ (`gxa: check: ... 0 pixels differ`). It costs CPU time: switch it off again |
| `comp.gxa=0` | the compositor never uses an engine |
| `comp.gxa_check=1` | the check from the start |
| `gpu.accel=0`, `intel.accel=0`, `radeonhd.accel=0`, `nvidia.accel=0` | that driver offers no engine |
| `/etc/devios/nvidia-gxa.off` | the NVIDIA engine is not loaded at all |

The `comp.` and driver switches go into `/etc/devios/cmdline` and count from the next start, or from `modreload` of the add-on for its own switches.

## The interface

[`kernel/gfxaccel.h`](../kernel/gfxaccel.h) has the whole contract. The kernel's core does not include it and knows nothing of it.

**A graphics add-on** includes [`kernel/addons/gpu/gfxaccel.c`](../kernel/addons/gpu/gfxaccel.c) in its own unit and fills a `struct gxa_engine`: a name, what
it can do (`GXA_CAP_FILL`, `GXA_CAP_COPY`, `GXA_CAP_ASYNC`: `RUN` returns while the engine works), the largest pool it reaches, and the functions `map_pool`,
`unmap_pool`, `fill`, `copy`, `kick` and `wait`. It calls `gxa_init_mod(self)` in its init and `gxa_exit()` in its exit, `gxa_register(&engine, self)` once the
engine runs and `gxa_unregister()` before it stops.

**The device** `/dev/gfxaccel` is the add-on's own file. It lends the compositor a pool of 24 MiB of RAM that the engine reaches (`mmap` at offset 0). The
windows' pixels, the wallpaper and the copy of the shell's desktop lie there. An engine draws in two kinds of memory, both RAM: `GXA_SCENE`, the kernel's composed
scene (the back buffer of `/dev/fb`), and `GXA_POOL`. A pixel is a dword `0x00RRGGBB`.

| ioctl | What it does |
|---|---|
| `GXA_IOC_INFO` | the engine, what it does, the pool's size and a token |
| `GXA_IOC_RUN` | a batch of up to 128 fills and copies. The engine takes the first part of it (`queued` says how many) and the caller draws the rest. `-EAGAIN`: the engine was started again, ask `INFO` again; `-ENODEV`: no engine now |
| `GXA_IOC_SYNC` | waits for a batch: 0 when it is done. Below 0 the engine failed: the caller draws every rectangle of that batch again, and the engine stays off until its add-on starts it again |
| `GXA_IOC_SCENE` | `struct gxa_scene {w, h}` asks for the device's own scene, RAM the engine reaches at the canvas's size, mapped at mmap offset `GXA_SCENE_MMAP` (4 GiB). From then on the scene of `RUN` is that one and `INFO` reports its size; `0, 0` gives the core's back buffer back. The engine reaches it through the optional `map_scene`/`unmap_scene` of `struct gxa_engine`; one without them answers `-EOPNOTSUPP`. Asked before the pool is made, the pool grows by the scene's size up to the engine's `pool_big`, so the canvas's wallpaper fits beside the windows. A compositor with one screen never asks for a scene |

Every rectangle is checked and clipped against its memory before an engine sees it, and a copy whose two sides overlap is refused. The caller must not touch
what a batch reads or writes between `RUN` and `SYNC`.

**How each engine does it:**

- **Radeon Vega 8:** SDMA `CONSTANT_FILL` and `COPY_LINEAR_SUB_WINDOW`; the pool takes a 24 MiB window of the GART (snooped pages).
- **Intel:** `XY_COLOR_BLT` and `XY_SRC_COPY_BLT` on the blitter's ring; the pool sits at graphics address `0x06000000`.
- **Radeon HD 6000:** the DMA engine's `COPY` through its own GART. A fill is one row of the colour that the CPU writes into the card's memory and the engine
  copies down, so only packets that the start checked are used.
- **NVIDIA:** a channel of the card's core made the way NVIDIA's own nvidia-modeset makes its push channels, on a copy engine that reads and writes RAM.
  Copies are one multi-line `LAUNCH_DMA` with physical addresses on both sides; fills go through the engine's remap unit. A batch ends with a semaphore release,
  which `wait` polls for 100 ms at most. Every launch from Turing's copy class (c5b5) on sets `DISABLE_PLC`, as NVIDIA's UVM and RM's own memsets do: without
  it a GB206 stopped the channel at the first batch (Xid 71). Before the engine is offered, a self-test runs three batches of their own (a semaphore release
  alone, one copy, one fill: the first thing the engine refuses is named), then fills and copies in a scratch block, and the CPU reads every word back; a
  failure keeps it off at every start until `/var/lib/devios/nvidia-gxa.failed` is removed. `/etc/devios/nvidia-gxa.try` is for a try on one card (`plc=0`
  launches without `DISABLE_PLC`, `lines` fills one line per launch). With several monitors the canvas is the device's scene (`pool_big` 128 MiB). Its state is in `/proc/driver/nvidia/gxa`. The files are
  [`nvgxa.c`](../kernel/addons/nvidia/nvgxa.c), [`nvgxa_eng.c`](../kernel/addons/nvidia/nvgxa_eng.c) and [`nvgxa_ce.h`](../kernel/addons/nvidia/nvgxa_ce.h); it is
  built with `tools/nvidia/gxa.sh` against NVIDIA's headers ([nvidia.md](nvidia.md)).

## Limits

- Fills are in the interface and in every driver, but a normal desktop has nothing to fill: they are used only in the compositor's check at its start.
- With the shell's desktop on screen the wallpaper is always under it, so the wallpaper path of the engine stays unused.
- The Intel engine with a monitor waits for each batch and flushes the cache lines around it; that costs CPU time on large rectangles.
- The pool is 24 MiB of the kernel's memory that never goes back while the add-on lives. Each update of the driver leaves one behind, four times at most; after
  that the compositor draws with the CPU until it restarts.
- Settings shows nothing of this; `gfxaccel` and the log do.
