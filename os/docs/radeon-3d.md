# Radeon Vega 8 graphics: 3D engine, GPU memory and Linux's amdgpu interface

The same add-on that shows the picture on a Radeon Vega 8 ([radeon-driver.md](radeon-driver.md)) also runs the chip's graphics and compute engine and gives
programs `/dev/dri` with Linux's amdgpu interface. So Mesa's own Radeon driver, `radeonsi`, from Alpine's packages draws OpenGL on the chip, unchanged. This
document is for developers: what the add-on does, which calls a program can make, and what is missing. How to use OpenGL programs is in [opengl.md](opengl.md).

It has run on one laptop with a Ryzen 5 2500U (Raven 1: graphics core 9.1, 8 compute units).

## The parts

| File in `kernel/addons/gpu/` | What is in it |
|---|---|
| [`gpu_gfx.c`](../kernel/addons/gpu/gpu_gfx.c) | the graphics engine's command processors: firmware, the graphics hub, the gfx ring, one compute queue |
| [`gpu_vm.c`](../kernel/addons/gpu/gpu_vm.c) | GPU memory: buffers in the chip's memory (VRAM) and in system memory (GTT), page tables per program, VMIDs |
| [`gpu_drm.c`](../kernel/addons/gpu/gpu_drm.c) | `/dev/dri/card0` and `/dev/dri/renderD128`: Linux's amdgpu ioctls, dma-buf, syncobjs, sync files |
| [`gpu_hang.c`](../kernel/addons/gpu/gpu_hang.c) | a job that hangs: its waves ended, the engine reset, or the engine given up |
| [`gpu_gl.c`](../kernel/addons/gpu/gpu_gl.c) | which driver programs get (`/etc/devios/gl.conf`), `gpuinfo gl` |
| [`gpu_fake.c`](../kernel/addons/gpu/gpu_fake.c) | a pretend Radeon for QEMU (`gpu.fakedrm=1`) |
| [`gpu_gfxregs.h`](../kernel/addons/gpu/gpu_gfxregs.h), [`gpu_gfxdata.h`](../kernel/addons/gpu/gpu_gfxdata.h) | register numbers and golden settings, made from AMD's headers and Linux's tables |
| [`user/gpudemo/gpudemo.c`](../user/gpudemo/gpudemo.c) | a small program that uses the interface with plain ioctls, no Mesa |

## The graphics engine

The engine is not started at boot: the first program that opens `/dev/dri` starts it, so a start of the computer never depends on it (`gpu.gfx=1` starts it
at boot, for the self-test). The bring-up follows Linux's `gfx_v9_0.c` and `gfxhub_v1_0.c`, without power or clock gating:

1. The PSP loads the command processors' firmware (`raven_ce.bin`, `raven_pfp.bin`, `raven_me.bin`, `raven_mec.bin`) and the RLC's (`raven_kicker_rlc.bin`,
   chosen by the SMU's version as Linux does; `gpu.kicker=0` takes the plain one), with the RLC's save and restore lists (`gpu.srm=0` leaves them out).
2. The graphics hub: the system aperture as the memory hub has it, VMID 0 on the GART, VMIDs 1 to 15 on four-level page tables.
3. Golden registers, the shader memory settings per VMID, the RLC with its clear state.
4. The compute queue comes up **before** the gfx ring, as Linux brings its kernel queue up first; without that the gfx ring took packets and never ran them.
5. Each ring proves itself: a register write, a fence, an indirect buffer, the command processor's DMA; the compute queue also runs a hand-assembled shader
   whose results the CPU checks (`gpu.pretest=0` skips these).

Every step logs `gpu: gfx: ...` before its writes. A failure halts the engine and says `gpu: gfx failed: <why>` with its registers; the display, the copy
engine and the GART stay as they were, and programs draw with the CPU.

## GPU memory

- **VRAM** is the carve-out of system memory that the firmware gave the chip, from 64 MiB up (below lie the display's pictures, the copy engine and the
  rings): whole 4 KiB pages, first fit, contiguous. Programs map it write-combining.
- **GTT** is ordinary memory pages, one at a time, snooped by the chip. GTT for programs is limited to half the computer's memory.
- **One GPU address space per open DRM file:** GFX9's four levels of page tables, 48-bit addresses. VMIDs 1 to 15 are lent to address spaces for their jobs; an
  address space keeps its VMID until another needs one and it is the least recently used idle one.
- **No eviction and no swapping.** A full heap fails the allocation, and Mesa then asks for the other kind. Freed memory returns once every job submitted
  before the free has finished.

## The interface: `/dev/dri`

`/dev/dri/card0` (226:0) and `/dev/dri/renderD128` (226:128) report themselves as amdgpu 3.64. Every open has its own address space, GEM handles, contexts and
syncobjs. Programs use ordinary `ioctl()` and `mmap()`. `/sys/dev/char/226:{0,128}/device/` holds the PCI files that libdrm reads to find the device.

| Group | Calls |
|---|---|
| DRM core | `VERSION`, `GET_CAP`, `SET_CLIENT_CAP`, `GET_CLIENT`, `GEM_CLOSE`, `PRIME_HANDLE_TO_FD`, `PRIME_FD_TO_HANDLE` |
| syncobjs | `SYNCOBJ_CREATE`, `DESTROY`, `HANDLE_TO_FD`, `FD_TO_HANDLE`, `WAIT`, `RESET`, `SIGNAL`, `TIMELINE_SIGNAL`, `TIMELINE_WAIT`, `QUERY`, `TRANSFER` |
| amdgpu | `AMDGPU_INFO`, `CTX`, `SCHED`, `VM`, `GEM_CREATE`, `GEM_MMAP`, `GEM_VA`, `GEM_USERPTR`, `GEM_METADATA`, `GEM_OP`, `GEM_WAIT_IDLE`, `BO_LIST`, `CS`, `WAIT_CS`, `WAIT_FENCES`, `FENCE_TO_HANDLE` |
| DeviOS | `DEVIOS_SHOW` (0x60): show a buffer in a desktop window, for tests without a compositor |

- **Jobs** (`AMDGPU_CS`) go to one ring each, gfx or compute, with up to 16 indirect buffers. Fences are a ring and a sequence number.
- **dma-buf, syncobj and sync file** descriptors are opens of one hidden node, `/dev/dri/.share`. A dma-buf polls readable once the last job that uses it has
  finished; the compositor waits for that before it shows a frame ([wayland.md](wayland.md)).
- **Shared buffers** are moved to system memory by the copy engine before they are handed out, because the compositor reads them with the CPU (from VRAM the
  CPU reads very slowly). A buffer stays in VRAM when the program has it mapped or the copy fails, and the log says so.
- Every open file holds the add-on, so it is never unloaded under a program. `gpu.drm=0` gives no `/dev/dri` at all; `gpu.drmlog=N` logs N lines per call.

## A job that hangs

The desktop does not use these rings (its frames go through the copy engine and the display), so a stuck ring stops only the programs that wait for it. A
poller looks at each ring four times a second. A ring with jobs and no progress for `gpu.hang_ms` (5000 ms) is worked on in Linux's order:

1. The waves of the job's VMID are ended: the ring goes on, and only that program's context is lost.
2. The command processors and the graphics block are reset and both rings brought up again; every job that was on them is lost.
3. The rings stay off: `/dev/dri` goes, and new programs draw with the CPU.

Mesa then sees the reset in the context's state, and the context's next job fails with `-ECANCELED`. A program that asked for robust contexts (Firefox does)
builds its drawing anew; others are ended by Mesa. Log lines start `gpu: hang:`. The register values are the ones Linux's own driver writes.

## Trying it without the chip

`gpu.fakedrm=1` (in QEMU, then `modload amdgpu`) gives `/dev/dri` backed by a pretend Radeon: Mesa's real radeonsi, libdrm and EGL run against RAM as VRAM,
and command buffers are walked through the page tables. Shaders do not run, so the picture is a pattern and pixel checks fail by design; what it proves is
that the calls are right. `gpuinfo fakehang N` makes the next job hang, with recovery step N the first that works.

`gpudemo` (`/usr/bin/gpudemo`, built by `build.dv` when DeviOS builds itself) uses the interface with plain ioctls: a compute job runs the hand-assembled shader over 65,536 threads, a gfx job
waits for it by syncobj, copies the result and clears a rectangle, and the CPU checks every pixel before the picture goes into a window.

## Limits

- **Vulkan is not there.** The calls were written with Mesa's Radeon Vulkan driver (RADV) in mind, including timeline syncobjs, but it has not been run.
- **No video decoding.** The chip's video block (VCN 1.0) is not started; video is decoded by the CPU.
- One gfx ring and one compute queue, no priorities: a slow program's jobs can delay another's.
- No eviction, no power or clock gating, interrupts are polled.
- Only Raven and Picasso. Other Radeon graphics have no 3D in DeviOS.
