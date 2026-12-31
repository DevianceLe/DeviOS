# nvidia-drm.ko: nouveau's interface for Mesa's NVK, over NVIDIA's core

The NVIDIA half of [gpu-unified.md](gpu-unified.md). Programs see Linux's own **nouveau** DRM interface at
`/dev/dri/renderD(128+M)`. Mesa's NVK (Vulkan) and Zink (OpenGL on NVK) draw inside the program, and the frames reach
dv-compositor as dma-bufs. Under it is the NVIDIA core that nvidia.ko already runs (GSP-RM, [nvidia.md](nvidia.md)): no
nouveau and no firmware of nouveau's.

**Status: tested on a PC only, not yet on a card.** The add-on's code passes a test against a stand-in for NVIDIA's core and
a small model of a card, and Mesa's own NVK 26.3.2 runs on that code there: vulkaninfo, a device, 20 jobs with fences.

## Files

| File | What |
|---|---|
| `kernel/addons/nvidia/nvdrm.c` | the DRM file: nouveau's requests, syncobjs, dma-bufs, sync_files, the card for gpudri.c |
| `kernel/addons/nvidia/nvdrm_rm.c` | what it asks of NVIDIA's core through nvidia.ko's `nvdv_rmapi` |
| `kernel/addons/nvidia/nvdrm.h`, `nvdrm_abi.h` | shared state; nouveau's uAPI layouts (Linux 6.6 and later) |
| `tools/nvidia/drm.sh` | builds `nvidia-drm.ko` with gcc against NVIDIA's headers, like gxa.sh (needs `gpudri.c`) |
| `tools/nvidia/userchan.patch` | NVIDIA's core: a channel that a kernel client asks for with bit 31 of `internalFlags` gets a user's privilege |
| `tools/alpine/nvkpkg.py`, `pkg/mesa-nvk.pkg` | NVK from Alpine (`mesa-vulkan-nouveau` 26.3.2-r0 with `libdisplay-info` 0.3.0-r1), checked against Alpine's signed index: its library, its ICD file, nothing over DeviOS's Mesa 26.3.1 |

`bash tools/nvidia/drm.sh` (with `NVIDIA_SRC=` as for the other NVIDIA add-ons, [nvidia.md](nvidia.md), "Building the add-ons")
builds it; nvidia.ko has to be built with `userchan.patch` for it. Put it beside the other add-ons in `/usr/share/devios/nvidia/`
and in your signed list. The start job loads it last, and only when `/etc/devios/nvidia-drm.on` is there. `nvidia.drm=0` on the
command line stops it.

## How nouveau's requests map onto NVIDIA's core

| nouveau | NVIDIA's core |
|---|---|
| open | one RM client for all programs; each file gets its own address space at `VM_INIT` (`FERMI_VASPACE_A`) |
| `GETPARAM` | `MC_GET_ARCH_INFO` (chipset = architecture \| implementation: GB206 0x1b6, AD107 0x197), `FB_GET_INFO_V2`, `GR_GET_INFO_V2`, the timer |
| NVIF device (route 0), `NV_DEVICE_V0_INFO` | the chipset, PCIe, nouveau's family (Ada 0x0e, Blackwell 0x10), chip name `GB206`, the card's name |
| `GEM_NEW` VRAM | `NV01_MEMORY_LOCAL_USER`, the PTE kind from `tile_flags` as RM's format |
| `GEM_NEW` GART | contiguous frames of ours described to RM (`NV01_MEMORY_SYSTEM_OS_DESCRIPTOR`, physical address); VRAM when none are free |
| mmap (offset handle << 32) | card memory through BAR1 (write-combining), the computer's memory directly |
| `VM_BIND` map / unmap | `NV50_MEMORY_VIRTUAL` at the address + `NV04_MAP_MEMORY_DMA` (the PTE kind of the op's low byte as `kindOverride`); synchronous, its syncobjs signal at once |
| `CHANNEL_ALLOC` | `KEPLER_CHANNEL_GROUP_A` in the file's address space, a GPFIFO channel in it (graphics, or the graphics copy engine for `0x30`), USERD and an error notifier, a 64 KiB control block (GPFIFO, fence word, fence pushes) in the kernel's part of the addresses; BIND |
| NVIF sclass / new / del | the highest 3D (`*97`), compute (`*c0`), copy (`*b5`), 2D (`902d`) and inline-to-memory (`*40`) classes; new makes the object on the channel, the first one is followed by the doorbell token and SCHEDULE (UVM's order) |
| `EXEC` | waits by the CPU, GPFIFO entries for the pushes (bit 31 = nouveau's no-prefetch), then a fence push: semaphore release (WFI) of the channel's next number into its fence word and a system membar; GP_PUT, a read back through BAR1, the doorbell |
| syncobjs, sync_files, dma-bufs | as gpu_drm.c does, on the hidden node `/dev/dri/.share1` (and on); the fence is (channel, number) |
| PRIME export | a linear buffer in card memory moves to the computer's memory at its first export (the desktop reads it with the CPU), unless the program mapped it already |

The nodes, their `/sys` files (`DRIVER=nouveau`), `/proc/gpu/N` and the system's switch (`/etc/devios/gl.conf`) are
gpudri.c's, as for every card. `/proc/driver/nvidia/drm` shows the add-on's own state.

## Safe for any program

The fence lets programs that use the card open render nodes and send the driver's requests 0x40-0x9F ([fence.md](fence.md)),
so these requests must be safe for any program:
- Every handle is the file's own. Every address is in the file's own address space. A channel can only be used by its file.
- **Channels have a user's privilege.** RM gives every channel of a kernel client kernel privilege. A program's push buffer
  on such a channel could copy any physical memory with the copy engine. `userchan.patch` lets a kernel client ask for a
  user's privilege. nvidia.ko says it has the patch with `nvdv_user_channels()`; without it nvidia-drm.ko makes no channel.
- The control block of a channel sits in the program's own address space (as nouveau's does), so the program can only harm
  its own jobs. Freeing memory unmaps it first, so the card never writes memory that went to someone else.
- Push buffers and the control block lie below 1 TiB: a GPFIFO entry holds 40 bits of address. NVK's kernel range is below 1 TiB.
- 0x60 (DeviOS's own) is never answered.

## How it was checked

On a PC, against a stand-in for NVIDIA's core and a small card: VERSION, GETPARAM, the NVIF device info, VM_INIT, CHANNEL_ALLOC
with a user's privilege, sclass and the five objects, GEM_NEW and mmap, VM_BIND (overlaps and the kernel's range refused), EXEC
whose push the small card runs after the doorbell (semaphore releases, membar, the SYNC bit), a job that waits on another, PRIME
export that moves the picture to the computer's memory with its pixels, a sync_file imported into the dma-buf and its poll, PRIME
import, the refusals (another file's channel and buffers, a channel above 1 TiB, nvidia.ko without the patch), and that every
object of the core is freed.

Mesa's own NVK against the same add-on code and stand-in: vulkaninfo (`NVIDIA GeForce RTX 5060 Ti (NVK GB206)`, Mesa 26.3.2,
Vulkan 1.4.363), a device with a queue, a mapped buffer and 20 fills each with a fence (194 requests, no error from the add-on or
the stand-in), and OpenGL ES with no window (DeviOS's Mesa 26.3.1 picks zink on NVK by itself, 220 requests). The stand-in card
runs no engine, so the fill and the clear colour are only seen on a card.

On a card, the first things to look at: `cat /proc/driver/nvidia/drm`, `dmesg | grep -E 'nvidia-drm|Xid'`, then
`vulkaninfo --summary` and `vkcube --wsi wayland` with mesa-nvk.

## What is not done

- Not run on a card. These are the likeliest first failures:
  - RM's answer to a channel with a user's privilege from a kernel client;
  - the PTE kinds NVK picks on Blackwell (RM may refuse some);
  - BAR1 room for many mapped buffers.
- `VM_BIND` runs synchronously, and sparse binds are ignored (NVK's sparse residency features will fail).
- Waits before a job are done by the CPU, not by the card's semaphores.
- `GET_ZCULL_INFO` is refused, so NVK goes without zcull. `HAS_VMA_TILEMODE` is 1 (VM_BIND's kind is the mapping's, through
  `PAGE_KIND_OVERRIDE`): Mesa's loader gives OpenGL on a nouveau node to zink on NVK only with it, else no GL on the card.
- No compression and no display.
