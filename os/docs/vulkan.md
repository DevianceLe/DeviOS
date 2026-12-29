# Vulkan on NVIDIA cards

With NVIDIA's driver running ([nvidia.md](nvidia.md)), Vulkan programs can use NVIDIA's own Vulkan driver, of the same version 620.85.02: they compute, draw
off screen, and show windows on the desktop. Read this if you have one of those cards and want to run Vulkan programs, or want to work on the window part.

No change of the kernel was needed: NVIDIA's Vulkan driver talks to `/dev/nvidiactl` and `/dev/nvidia0` the way CUDA does. What was missing was the way to the
screen, and a small Vulkan layer of DeviOS's provides it. It has been tried on the RTX 5060 Ti.

**What works:** Vulkan 1.4 on the card, compute and drawing, windows on the desktop in FIFO, MAILBOX and IMMEDIATE mode, for programs built against glibc.
**What does not:** musl programs (Alpine's), OpenGL and EGL through NVIDIA's driver, X11 surfaces. There is no Vulkan on other graphics in DeviOS yet.

## The three parts

**1. NVIDIA's driver, without glvnd.** NVIDIA's own manifest names `libGLX_nvidia.so.0`, whose entry point stays empty unless glvnd's `libEGL.so.1` finds
NVIDIA's EGL vendor file, because the driver starts itself through EGL (the loader then says `ERROR_INCOMPATIBLE_DRIVER`). A manifest that names
`libEGL_nvidia.so.0` itself needs neither glvnd nor a vendor file. Seven of NVIDIA's files are used, about 213 MB: `libEGL_nvidia`, `libnvidia-eglcore`,
`libnvidia-glsi`, `libnvidia-glvkspirv` (the SPIR-V compiler), `libnvidia-gpucomp`, `libnvidia-allocator` and `libnvidia-rtcore` (ray tracing; loaded only
when a program uses it). Every one must be of the version `nvidia.ko` runs.

**2. The C library.** NVIDIA's libraries are glibc libraries, so only glibc programs can load them. The C library is Debian's, from DeviOS's package
`lib-debian` (in `/usr/lib/x86_64-linux-gnu`, with libwayland-client, libX11, libdrm and the others). Khronos's Vulkan loader `libvulkan.so.1` (1.3.234 or
newer) comes from wherever you have one: Debian's `libvulkan1`, or a Steam runtime's. A program made for ordinary Linux names
`/lib64/ld-linux-x86-64.so.2` as its loader, which on DeviOS is Alpine's glibc stand-in, so the runner below starts it with Debian's loader by name.

**3. The window: the present layer `VK_LAYER_DEVIOS_present`** (`libdvwsi.so`, an implicit layer). NVIDIA's `VK_KHR_wayland_surface` presents only through a
DRM device (Linux's nvidia-drm, `/dev/dri`), which DeviOS does not have. Without one it says that no queue can present, and programs stop there. The layer
takes over the window-system calls for Wayland surfaces and passes everything else to the driver:

- It answers the surface calls itself: formats B8G8R8A8 UNORM and SRGB; present modes FIFO, MAILBOX and IMMEDIATE; 2 to 8 images; the size is the program's.
- A swapchain's images are ordinary images in the card's memory, made by the driver.
- `vkQueuePresentKHR` makes the card copy the image into host memory, on a queue of the layer's own that it adds to the device in the graphics family, after
  the program's wait semaphores. A thread of the swapchain then copies the rows into a `wl_shm` buffer (a memfd) and commits it to the program's `wl_surface`:
  XRGB8888 for an opaque window, premultiplied ARGB8888 otherwise.
- FIFO waits for the compositor's frame callback before each commit, 100 ms at most (a hidden window gets none). MAILBOX and IMMEDIATE skip frames that came
  too late.
- Device extensions that take a swapchain and that the layer does not do are hidden: present id and wait, swapchain maintenance, full-screen exclusive,
  display timing, HDR metadata, NVIDIA's low latency and present barrier, shared presentable images.
- Surfaces of other kinds (X11, `VK_KHR_display`) are passed to the driver unchanged, which cannot serve them here.

The layer uses only glibc symbol versions from 2.2.5 to 2.17, so it loads into programs that run on an older glibc too.

## Using it

```bash
bash tools/vulkan/setup.sh                    # once, as root: makes /opt/dv-vulkan from files on this computer; nothing is downloaded
/opt/dv-vulkan/bin/dv-vulkan check            # the device, compute, drawing, then 300 frames in a window
/opt/dv-vulkan/bin/dv-vulkan run PROGRAM [ARG...]
eval "$(/opt/dv-vulkan/bin/dv-vulkan env)"    # the variables, for a launcher (the program must still start with a glibc loader)
```

`setup.sh` takes NVIDIA's libraries from the folder `NVIDIA_LIBS` names (for example the Flatpak runtime `org.freedesktop.Platform.GL.nvidia-620-85-02`, or
the files of NVIDIA's Linux driver 620.85.02) and the Vulkan loader from `VULKAN_LOADER`. It checks that every file of NVIDIA's carries the version of the
running driver, builds DeviOS's part with `user/vulkan/build.sh`, writes the manifests with absolute paths, notes in `SOURCES` where each file came from, and
runs the check.

`dv-vulkan` sets `LD_LIBRARY_PATH` (only `/opt/dv-vulkan/lib`, which has no C library in it), `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` (NVIDIA's driver only),
and `VK_ADD_IMPLICIT_LAYER_PATH` (the layer). lib-debian installs Debian's loader without the execute bit, and DeviOS starts no file without it, so `dv-vulkan`
starts a copy of the loader with it, made again whenever lib-debian's copy changes.

`dv-vulkan check` runs `vkcheck` (the device; a compute shader over 4 Mi numbers, every result compared with the CPU's; a red triangle on blue, its pixels
counted; a speed test) and then `vkwindow` (a 640x400 window with DeviOS's frame, cleared to the next colour of a rainbow each frame). Each part ends in `ok`.

| Variable | What it does |
|---|---|
| `DVWSI_LOG=1` | a line for each swapchain, and every 5 s the frames shown and skipped and the time spent on each |
| `DVWSI_OFF=1` | keeps the layer out |
| `VK_LOADER_DEBUG=error,warn,driver,layer` | which manifests the loader read, and why it dropped one |

## The files

| File | What it is |
|---|---|
| `user/vulkan/dvwsi.c` | the present layer |
| `user/vulkan/vkcheck.c`, `fill.comp`, `tri.vert`, `tri.frag` | the check |
| `user/vulkan/vkwindow.c` | the window test: `vkwindow [FRAMES [MODE]]` |
| `user/vulkan/dvvk.h`, `dvvk_wsi.h` | the parts of Vulkan's headers these use, written by hand (DeviOS has no Vulkan headers); sizes checked with `_Static_assert` |
| `user/vulkan/build.sh` | builds them with clang for `x86_64-linux-gnu` against lib-debian, with its own `_start` and no glibc start files; plain x86-64 (`OUT=DIR`) |
| `tools/vulkan/setup.sh`, `tools/vulkan/dv-vulkan` | the setup and the runner |
| `tools/vulkan/fswatch.c` | an `LD_PRELOAD` logger for glibc programs: the files, `dlopen`s and failing ioctls of closed libraries (`FSWATCH_LOG=FILE`, `FSWATCH_IOCTL=1`) |

## When something goes wrong

- `ERROR_INCOMPATIBLE_DRIVER`: a manifest that names `libGLX_nvidia.so.0` without glvnd (part 1), or NVIDIA's files and `nvidia.ko` of different versions.
- "no queue can present": the layer is not there (`VK_ADD_IMPLICIT_LAYER_PATH` missing, or a loader older than 1.3.234), or `DVWSI_OFF` is set.
- To see what a closed library looks for: `FSWATCH_LOG=FILE LD_PRELOAD=.../fswatch.so dv-vulkan run ...` (build line at the top of `fswatch.c`).
- Kernel log lines `non-privileged context tried to allocate privileged object (class 0xc2)` and `semsurfCopyConstruct` come with every Vulkan start; NVIDIA's
  core writes them for a normal user client, also on Linux.

## Limits

- **Three copies a frame:** card to host, host to `wl_shm`, and the compositor's own. That is fast enough for a window at 1920x1080 and 60 frames a second, but
  it costs. Handing the card's image to the compositor directly needs `VK_EXT_external_memory_dma_buf`, which NVIDIA offers only with nvidia-drm.
- **glibc programs only.** For Alpine's musl programs the way would be Mesa's NVK on an emulation of nouveau's kernel interface over NVIDIA's core; that is not
  written.
- **No OpenGL or EGL windows through NVIDIA:** their Wayland platform needs nvidia-drm. EGL without a window has not been tried.
- No X11 surfaces (there is no X server), no `VK_KHR_display`, none of the hidden extensions above.
- **Not a package.** NVIDIA's files are not open, so DeviOS cannot ship them; the setup works from copies you have.
