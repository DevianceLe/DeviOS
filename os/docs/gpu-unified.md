# Drawing with the graphics card, every card alike

The design, the same on every card: programs see **Linux's own DRM interface for that card** at `/dev/dri` (amdgpu for
the Radeon, nouveau's for Mesa's NVK on NVIDIA, i915's for iris/anv on Intel). **Mesa draws inside the program.** Its
frames reach dv-compositor as **dma-bufs**. The Radeon Vega 8 works this way already (`kernel/addons/gpu/gpu_drm.c`,
[opengl.md](opengl.md)).

This part is what is the same for every card, so that each card's half only plugs in: the NVIDIA half is
[nvidia-drm.md](nvidia-drm.md) (nouveau's interface over NVIDIA's core), the Intel half is in [intel-driver.md](intel-driver.md)
("intel-drm").

| Part | Where | What |
|---|---|---|
| The interface | `kernel/gpudri.h` | what a card's add-on fills in and calls; the core does not include it |
| The common code | `kernel/addons/gpu/gpudri.c` | included in each card's unit, as gfxaccel.c is: gl.conf, the nodes and their minor numbers, the `/sys` files libdrm and Mesa read, `/proc/gpu/N` |
| The Radeon | `gpu_gl.c`, `gpu_drm.c` (amdgpu.ko) | reads gl.conf through it, makes its nodes with it, registers as a card. `gpuinfo gl` is unchanged |
| The switch and the status | `gpu` (`user/sys/gpu.c`, pkg-sys), `user/include/gpuuse.h` | one command for all cards |
| Settings | Settings > Display, "Graphics card" | each card and one switch, "Draw with the graphics card" |
| The compositor | `user/comp/wl_dmabuf.c`, `wl_fence.h` | dma-bufs from any card's render node, and from fenced clients |
| The fence | `kernel/addons/linux/ux_fence.c`, `user/include/fence.h` | `DVFP_GPU`: a large program may use a render node |
| The starters | dv-discord, dv-chrome | no `--disable-gpu` where there is a way to the card |

## What a card's half implements

1. **Include the common code.** `#include "gpudri.c"` in the add-on's unit, and add `gpudri.c` to the add-on's
   `LM_DEPS_<name>` in `kernel/mk/lead-modules.mk`.
2. **Fill in a `struct dri_card`.** Start it with `.minor = -1, .slot = -1`. The fields:
   - `driver`: Linux's DRM driver name, `"nouveau"` or `"i915"`. It is written as `DRIVER=` into the uevent file, and
     Mesa's loader picks its driver by it (and by the PCI ids).
   - `word`: gl.conf's word for this card, `"nvidia"` or `"intel"`.
   - `name`: a name for people.
   - `pd`: the card's `pci_dev`.
   - `ops`: the DRM file's `vfs_node_ops`, with `open_priv`, `ioctl` (`VFS_IOC_LINUX`, `VFS_IOC_MMAP`), `close` and
     `poll`.
   - `ctx_primary` and `ctx_render`: what `open_priv` gets for `cardM` and for `renderD(128+M)`.
   - `status(out)`: its own lines, for example "the engine runs", "did not start: why". Settings looks in them for
     "did not survive" and "given up".
   - `apply(asked)`: gl.conf changed. Call `dri_mode(&card)`, then `dri_nodes_on` or `dri_nodes_off`. `asked` means
     someone set it just now, so forget a failure from before.
3. **Register once the card works:** `dri_register(&card, self)`. That makes `/proc/gpu/N`.
4. **Offer the nodes when the switch allows it:** `dri_mode(&card)` is `DRI_SOFTWARE`, `DRI_AUTO` or `DRI_FORCE`; if
   allowed, call `dri_nodes_on(&card)`. It makes `/dev/dri/cardM` and `renderD(128+M)` with the first free M, so the
   first card gets card0/renderD128 and a second card in the same computer gets 1/129. It also makes the
   `/sys/dev/char/226:M` and `226:(128+M)` files: uevent, vendor, device, subsystem ids, revision, config, the
   `subsystem` link to "pci", and `drm/<node>/dev`.
5. **In `open_priv`, ask the common code first:** `dri_may_open(&card, proc_name(proc_cur()))` returns -EACCES for a
   program that gl.conf keeps on the CPU. Then do the card's own work (a context, its GPU VM).
6. **dma-bufs, syncobjs and sync_files are opens of a hidden node of the card.** Its name must begin with
   `/dev/dri/.share`: the Radeon's is exactly that, the next card's `/dev/dri/.share1`. The fence recognises them by that
   name. A dma-buf must:
   - map with `mmap(PROT_READ, MAP_SHARED)`: the whole buffer, linear, XRGB8888/ARGB8888, in memory the CPU reads at
     RAM speed (copy it out of VRAM before export, as `drm_move` does);
   - poll readable (`POLLIN`) once no job of the card writes it any more;
   - give its size to fstat.

   That is all dv-compositor needs of a card.
7. **The driver's own ioctl range (0x40..0x9F) must be safe for any program, as on Linux.** A fenced program may call
   it (below). Every DRM file has its own GPU memory space, and render nodes never need `cardM`. Do not put DeviOS's
   own number 0x60 (`DEVIOS_SHOW`) to another use: the fence refuses it.
8. **When the card stops:** `dri_nodes_off`, then `dri_unregister`. Its nodes also go by themselves with the module.

For Firefox and the other Alpine programs, nothing in their start is per card. Mesa's loader takes the driver from the
uevent. What each card's Alpine Mesa needs:
- **Intel:** iris is in Alpine's `libgallium-26.3.1.so` already.
- **NVIDIA:** OpenGL on NVK is zink. It needs Alpine's `mesa-vulkan-nouveau` (libvulkan_nouveau.so and its ICD file),
  which is not in alpine-base: the package `mesa-nvk`.
- **Vulkan programs** need `mesa-vulkan-ati`, `mesa-vulkan-intel` and `mesa-vulkan-nouveau`. Only `vulkan-loader` is
  in alpine-base. Intel's is the package `lib-vulkan-intel` (tools/alpine/vkpkg.py, which takes the others too once
  they are in its CARDS table).

## The switch and the status

`/etc/devios/gl.conf` is the system's switch. It keeps the name it always had, and an old file means what it meant.

| driver = | |
|---|---|
| `auto`, or no file | every card offers /dev/dri, unless its own start went wrong |
| `software` | no card: Mesa draws with the CPU (llvmpipe) |
| `gpu` | every card, also after a start that went wrong |
| `radeon`, `nvidia`, `intel` | that card, also after a start that went wrong; the other cards are not used |

- `software = NAME ...`: programs that stay on the CPU, as before.
- `gpu` lists each card: its name, Linux's driver, its PCI id, whether programs get it and through which nodes, and the
  card's own lines.
  - `gpu use auto|software|gpu|WORD` writes gl.conf and has every card apply it (it writes "asked" to `/proc/gpu/N`).
  - `gpu cpu NAME...|none` sets the software list.
  - `gpu for PROGRAM` returns 0 when a program of that name gets the card.
  - With an amdgpu.ko from before (no `/proc/gpu`), `gpu` asks that add-on's `gpuinfo gl`.
- Settings > Display, "Graphics card": each card ("Programs draw with it" or "Not used for drawing now") and the switch
  "Draw with the graphics card" (`gpu use auto` or `gpu use software`). With an older amdgpu.ko it shows the Radeon's
  switch as before.
- Log lines: `dri: ...` from the common code, `gpu: driver = ...` from the command.

## The compositor

- linux-dmabuf is offered while any render node `renderD128..135` is there. The feedback's `main_device` is that node.
- The composition only maps the dma-buf and polls it, so it does not depend on the card.
- **A fenced client gets the global too.** Its dma-bufs count among its pools (`FC_POOLS`). They are read where they
  lie: a dma-buf cannot be made shorter under the compositor. A fenced client's memfds are still read row by row first.

## The fence: `DVFP_GPU`

`DVFP_GPU` (64) is allowed **with `DVFP_BIG` only**; without it ENTER says -EPERM. An older linux.ko says -EINVAL to the
flag, and the starters then walk in again without it and keep `--disable-gpu`. ([fence.md](fence.md) is the whole fence.)

| Open | Why it stays inside |
|---|---|
| `/dev/dri/renderD128..135`, opened read-write | render nodes only: `cardM` (mode setting, master) may only be looked at |
| the list of `/dev/dri`; `/sys/dev/char/226:*`; stat of `/sys/dev`, `/sys/dev/char`, `/sys/bus`, `/sys/bus/pci` | what libdrm's drmGetDevices2 and Mesa's loader read: PCI numbers, nothing of other programs |
| DRM requests: VERSION, GET_UNIQUE, GEM_CLOSE, GET_CAP, SET_CLIENT_CAP, PRIME handle↔fd, the syncobj ones (0xBF..0xC5, 0xCA..0xCD, 0xCF) | Linux's `DRM_RENDER_ALLOW` list |
| the driver's own requests (0x40..0x9F), except 0x60 | the driver judges them; every file has its own GPU memory space, as on Linux |
| refused | GEM_FLINK and GEM_OPEN (other programs' buffers by a global number), mode setting and leases (0xA0..0xBE, 0xC6..0xC9, 0xCE), master and auth, DeviOS's `DEVIOS_SHOW` (a window past the compositor) |
| on its dma-bufs and sync_files (`/dev/dri/.share*`) | DMA_BUF requests ('b' 0..3), SYNC_IOC_MERGE and SYNC_IOC_FILE_INFO; mapping; polling |
| passing a dma-buf to the desktop | added to the memfds and pipes it could pass before. Among its own processes everything passes, as before |

What this door costs: a mistake in a card's driver is open to the program, as on Linux; but only render nodes, and only
for the large programs whose starters ask for it.

## Debian's programs need Mesa: package lib-debian-gpu

lib-debian carries no Mesa. Without it the starters find no `libEGL_mesa.so.0`, say so in the log, and keep `--disable-gpu`.

**Package `lib-debian-gpu`** (`pkg/lib-debian-gpu.pkg`) depends on lib-debian and is never a default. It is Debian 13's Mesa 25.0.7:
- glvnd's `libEGL.so.1`, `libGLESv2.so.2` and `libGLdispatch.so.0`;
- Mesa's EGL vendor, libgallium, and GBM's backend `gbm/dri_gbm.so`;
- the Vulkan loader, with RADV, ANV and NVK;
- LLVM 19, and the libraries these need that lib-debian does not carry.

That is 31 libraries and 4 small files, 256.7 MB.

- **Where the files go:** the libraries in `/usr/lib/x86_64-linux-gnu`. glvnd's vendor file and the Vulkan drivers' files go in
  `/usr/lib/dv-debian/glvnd/egl_vendor.d` and `/usr/lib/dv-debian/vulkan/icd.d`, not where Alpine's Mesa reads (`/usr/share/glvnd`,
  `/usr/share/vulkan`, `/usr/share/drirc.d`).
- **The starters** set `__EGL_VENDOR_LIBRARY_DIRS` and `VK_DRIVER_FILES` to those folders when the card is used (`gpu_debian_env` in gpuuse.h).
- **Not carried:** Debian's drirc (Mesa reads Alpine's where alpine-base is), GLX, `dri/*_dri.so` (EGL in Mesa 25 does not use them), lavapipe, and
  Mesa's Vulkan layers.
- **Where they come from:** `tools/discord/mesadebs.py` fetches and checks the packages; the list, with hashes and how they were checked, is in
  [discord-files.md](discord-files.md). The package's lines are in `pkg/alpine-files.txt` (tag `debian/lib-debian-gpu`).
- **NVIDIA through Debian's Mesa:** trixie's 25.0.7 has NVK for Ada (AD107, RTX 4060). It does **not** have NVK for Blackwell (GB206, RTX 5060 Ti),
  which came with Mesa 25.1/25.2, and GL on NVK there needs `MESA_LOADER_DRIVER_OVERRIDE=zink`. Alpine's Mesa 26.3 has both, but only for musl
  programs.
- **Video decoding on the card** (Discord's camera, YouTube) would need libva2, libva-drm2, libva-wayland2 and mesa-va-drivers in addition. That is
  separate work.

**Tried on a Radeon Vega 8**, with nothing installed (the files in a scratch folder). A glibc program run with lib-debian's loader (EGL surfaceless,
a GLES context, a clear into a renderbuffer, read back) printed:
```
EGL 1.5, vendor Mesa Project, version 1.5, APIs OpenGL OpenGL_ES
device: render node /dev/dri/renderD128; hardware
GL_RENDERER AMD Radeon Vega 8 Graphics (radeonsi, raven, ACO, DRM 3.64, 6.6.0-devios)
GL_VERSION OpenGL ES 3.2 Mesa 25.0.7-2+deb13u1
drew 256x256, pixel (100,100) = 51 102 153 255 (want 51 102 153 255)
```
A Vulkan check against Debian's loader with `VK_DRIVER_FILES` printed `AMD Radeon Vega 8 Graphics (RADV RAVEN) (vendor 1002 device 15dd, Vulkan
1.4.305)`. That run was outside the fence.

## How to check it

1. **The Radeon as before.** `gpu` shows `Card 0: AMD Radeon Vega (raven)`, the nodes `/dev/dri/card0 /dev/dri/renderD128`, and the
   Radeon's `OpenGL:` line. `gpuinfo gl` reads as before. The log has `dri: AMD Radeon Vega (raven) (amdgpu) is card 0 of the system's
   switch` and `drm: /dev/dri/card0 and /dev/dri/renderD128 up`.
2. **Firefox:** a page and a video. `about:support` says Compositing `WebRender` (not Software). The log has
   `wl: client N pid P shows dma-bufs`.
3. **The switch:** `gpu use software`, then Firefox's `about:support` says Software at its next start. `gpu use auto`
   brings it back. In Settings > Display, the switch does the same.
4. **Discord:** without lib-debian-gpu, the log says `discord: lib-debian has no Mesa (package lib-debian-gpu)` and
   Discord starts as before, with `--disable-gpu`. With it:
   - the log has `discord: draws with the graphics card (render node, DVFP_GPU)`, then
     `fence: pid N is inside ...`, `drm: pid N (Discord) opened /dev/dri/renderD128`, and
     `wl: client N pid P shows dma-bufs`;
   - Discord's `chrome://gpu` page (Ctrl+Shift+I, then the address) shows hardware acceleration;
   - its `fence-report.txt` and the log's `fence:` lines show what was refused, if anything.

## Open

- **A second card** in one computer gets minor 1. The compositor offers only the first render node it finds, so on a laptop
  with two graphics chips Mesa gets the first unless the program picks another (`DRI_PRIME`).
- **Composition on the card:** the compositor still reads each frame with the CPU. Importing dma-bufs into
  `gfxaccel`'s copy engine (no CPU copy) needs gfxaccel.c to know a dma-buf's pages; [opengl.md](opengl.md) has the plan for
  composing with the Radeon.
- `ux_dev_dir` (the list of `/dev` for a large program) does not show `dri`: libdrm and Chromium open `/dev/dri/...`
  directly, so nothing needed it.
