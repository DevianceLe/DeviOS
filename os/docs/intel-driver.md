# Intel graphics (intelgfx)

The add-on `intelgfx` drives the display and the blitter of Intel's Gen9 graphics: Skylake, Kaby Lake, Coffee Lake and Comet Lake, for example the UHD
Graphics 630. It has run on a few desktop PCs with a UHD Graphics 630, with a monitor and without one. Read this if you have such a PC, or if you want to
work on the driver. [graphics.md](graphics.md) says what DeviOS does with other graphics.

Without the add-on DeviOS shows its picture in the memory that the firmware set up, and the CPU copies every frame there.

**What you get:** no tearing (each frame is shown by a page flip at the start of a refresh), and the graphics chip copies the frames and the windows instead
of the CPU ([gfxaccel.md](gfxaccel.md)). **New, off by default:** 3D for programs through Mesa's iris (OpenGL) and anv (Vulkan), "intel-drm" below.
**What you don't get:** another resolution than the firmware's, more than one monitor.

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
| `intel.drm=1` | intel-drm: offer `/dev/dri` to programs (or the file `/etc/devios/intel-drm.on`) |
| `intel.drmforce=1` | intel-drm: also after a start whose first jobs did not finish |
| `intel.hang_ms=4000` | intel-drm: a job older than this is a hang |
| `intel.drmlog=2` | intel-drm: the requests logged per kind and program |
| `intel.drmflush=1` | intel-drm: flush buffers around jobs even when the check says the CPU sees the engine's writes |

## How it works

| File in `kernel/addons/gpu/` | What is in it |
|---|---|
| [`intelgfx.c`](../kernel/addons/gpu/intelgfx.c) | the add-on (it matches any Intel display device), its self-test |
| [`igfx.h`](../kernel/addons/gpu/igfx.h) | state and register numbers |
| [`igfx_core.c`](../kernel/addons/gpu/igfx_core.c) | switches, the start's guard, registers, the global graphics address table (GGTT), stolen memory, `/proc/intelgfx`, `intelinfo` |
| [`igfx_disp.c`](../kernel/addons/gpu/igfx_disp.c) | what the firmware left on, the monitor's EDID, page flips, the cursor plane |
| [`igfx_blt.c`](../kernel/addons/gpu/igfx_blt.c) | forcewake, the blitter's ring, the frame copies, the checks at the start |
| [`igfx_head.c`](../kernel/addons/gpu/igfx_head.c) | headless mode: the stand-in in the GGTT, its present driver, the hotplug lines |
| [`igfx_rcs.c`](../kernel/addons/gpu/igfx_rcs.c) | intel-drm: the render engine (RCS) in execlist mode: contexts, ELSP, the status buffer, fences, Gen9 workarounds, MOCS, PPAT, hangs and resets |
| [`igfx_drm.c`](../kernel/addons/gpu/igfx_drm.c) | intel-drm: Linux's i915 DRM interface for Mesa (iris, anv) at `/dev/dri`, through gpudri.c ([gpu-unified.md](gpu-unified.md)) |
| [`igfx_nullstate.h`](../kernel/addons/gpu/igfx_nullstate.h) | intel-drm: Gen9's null render state, from Linux's i915 (`gen9_renderstate.c`, MIT) |
| [`igfx_fake.c`](../kernel/addons/gpu/igfx_fake.c) | the stand-in device for QEMU; its render engine model runs the render ring and PPGTT batches |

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
[LICENSES.md](../LICENSES.md)). Apart from Gen9's null render state in `igfx_nullstate.h`, which is i915's own table, no code of it was copied.

## intel-drm: 3D for programs (new, off by default)

The add-on gives programs Linux's i915 interface; Alpine's Mesa (iris for OpenGL, anv for Vulkan) draws in the program; its frames reach
dv-compositor as dma-bufs. The card is one of gpudri.c's (`/proc/gpu/N`, word `intel` in gl.conf; [gpu-unified.md](gpu-unified.md)).

- **The render engine (`igfx_rcs.c`):** execlist mode without GuC, as i915 does on Gen9: a context is 22 pages of Gen9's render image (the
  register list of i915's `gen9_rcs_offsets`) plus a 16 KiB ring, in 128 KiB slots of the GGTT from 0x20000000 (slot 0: the status page).
  A job is the program's batch (MI_BATCH_BUFFER_START, PPGTT) between i915's flush PIPE_CONTROLs, then a PIPE_CONTROL that writes its
  number to the status page: that number is the fence. One job on the engine at a time (port 0 only). Gen9/CFL workarounds (GT, engine,
  context), the whitelist, MOCS and PPAT entries 1-7 as i915 sets them (entry 0 stays the blitter's). A job older than `intel.hang_ms` is
  a hang: the render engine is reset (RING_RESET_CTL handshake, GDRST), the context is marked guilty.
- **The golden context:** after the engine's first check, a context of the driver's own runs the workarounds and Gen9's null render state,
  the engine saves it, and every new context starts from a copy of that image (`intel.golden=0` does not make it, `intel.nogold=1` does not
  use it). i915's restore-time batch (gen9_init_indirectctx_bb: the coherent-L3 flush, the SLM clear, the provoking vertex fixes) is one
  GGTT page that every context image names as its INDIRECT_CTX, so the engine runs it inside each restore (`intel.wabb=0`: in the ring
  before each job instead). **Each entry of a context's engine map has its own image**, as i915's intel_context per engine: iris makes one
  context with the map [render, render] for its render and compute batches, and with one image a compute batch left the render batches in
  the GPGPU pipeline (zeros read back, or hangs).
- **The interface (`igfx_drm.c`):** GEM in system memory (WB through the LLC), each DRM file its own 4-level PPGTT with the scratch page
  hierarchy of gen8/9, soft-pin, contexts with engine maps (render slots only), VMs, EXECBUFFER2 with relocations, fence arrays, timeline
  fences and sync_files, syncobjs, PRIME on the share node (`/dev/dri/.share`, `.share1` ...), GETPARAM, QUERY (topology from the fuses),
  REG_READ of the timestamp, GET_RESET_STATS. Not there: the blitter and video engines for programs, GEM_MMAP (the old call), set tiling's
  fences and swizzling (Mesa does without them on Gen9 with MMAP_OFFSET), perf, PXP.
- **Coherency:** the engine's first job stores four words through a PPGTT and reads them back with and without a flush. When the CPU does
  not see the engine's writes, buffers a program mapped are flushed before a job and after a job that wrote them.
- **Off by default while new:** gl.conf `auto` offers `/dev/dri` only with `intel.drm=1` or `/etc/devios/intel-drm.on`; `gpu` also after a
  failed start; `intel` (the card's own word) always; `software` never. The engine starts at the first program's open;
  `/etc/devios/intel-drm.try` is written before and removed after its first jobs ran: still there at a start, `auto` offers nothing
  (`gpu use intel` or removing it tries again). No forcewake is held while no program uses the engine.
- **Commands:** `intelinfo drm` (state, "golden context yes|no"), `intelinfo drm on` (this start, as intel.drm=1), `intelinfo drm check` (a
  batch through a PPGTT of its own and its fence, the coherency check), `intelinfo drm regs` (the workaround registers read back),
  `intelinfo drm reset` (a reset with nothing lost), `intelinfo drm set intel.KEY=VAL` (a switch until the module goes).
- **Vulkan:** the package `lib-vulkan-intel` (`tools/alpine/vkpkg.py`): Alpine's mesa-vulkan-intel 26.3.2 (anv; its ICD file), depending on
  `lib-display-info` (libdisplay-info, which alpine-base lacks); anv does not link libgallium, so alpine-base's Mesa 26.3.1 is fine beside it.

**How far it got, on a UHD Graphics 630 (CFL GT2):** `intelinfo drm check` passes (a batch through a PPGTT of its own in 150 us; the CPU's
caches see the engine's writes). OpenGL: a triangle drawn by the GPU and exported as a dma-buf; a Wayland GL window at 120-128 fps at
1280x720 (vsync off), ~48 fps at 1920x1080, a compute shader right. Vulkan with anv: a fill drawn by the GPU. Firefox on Wayland draws its
pages with iris (its window's buffers are dma-bufs), with no hang. **Open:** pixels read back right after a new render target are
sometimes zeros, and a draw followed by a blorp operation in the next job could hang the engine (the golden context and the per-engine
images are the fixes for it; not yet confirmed). A dma-buf's size through fstat/lseek is 0 on DeviOS (Mesa takes an imported dma-buf's
size from lseek).

## Limits

- **No mode change.** Only the firmware's mode, which is the monitor's own when the firmware read the same EDID. The kernel's buffers stop at 1920x1080
  anyway. A mode set needs DPLL and CDCLK set-up, link training or HDMI clocks, watermarks and the display buffer's split, which i915 spreads over tens of
  thousands of lines.
- **One monitor:** the one the firmware lit. A monitor plugged into a PC that started without one stays dark until the next start; `intelinfo monitors` only
  reports it.
- **Two buffers, not three.** A third buffer would let a frame skip the wait for a vblank.
- **Ring-buffer mode for the blitter.** Linux uses execlists on Gen9 (intel-drm's render engine does). If the ring never starts on some chip (`blt: ring
  on` does not come), execlists are the next step.
- No interrupts (everything polls with limits), no power management, no suspend.
- **3D for programs is new** (intel-drm above): off by default, the render engine only, one job at a time; read-back after a new render target is
  still open.
