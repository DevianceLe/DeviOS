# OpenGL programs

Linux programs that draw with OpenGL (games, Firefox's WebRender, Qt and GTK programs) run on DeviOS through Mesa from Alpine's packages. On a Radeon Vega 8
Mesa's own Radeon driver (`radeonsi`) draws on the chip; everywhere else Mesa draws with the CPU (`llvmpipe`). Read this to know which one your programs get,
to switch, and to check that it works. The kernel side is in [radeon-3d.md](radeon-3d.md).

| Graphics | OpenGL draws with |
|---|---|
| Radeon Vega 8 (Raven, Picasso) | the chip, through `/dev/dri` |
| NVIDIA RTX 5060 Ti, RTX 4060 | the CPU. NVIDIA's own driver serves Vulkan only so far ([vulkan.md](vulkan.md)); zink on Mesa's NVK is written, not yet tried on a card ([nvidia-drm.md](nvidia-drm.md)) |
| Intel Gen9 | the CPU; the chip through Mesa's iris when intel-drm is switched on (new, [intel-driver.md](intel-driver.md)) |
| Radeon HD 6000, any other | the CPU |

A program needs a 64-bit Linux build that speaks Wayland ([wayland.md](wayland.md)); there is no X server. Mesa comes with the package `alpine-base`
([packages-alpine.md](packages-alpine.md)).

## Which driver a program gets

`/etc/devios/gl.conf` decides, or `gpuinfo gl software|auto|radeon`, which writes that file and applies it at once. gl.conf is the switch for every card;
`gpu` (and Settings > Display) is the command for all of them, and `driver = gpu`, `nvidia`, `intel` are words too ([gpu-unified.md](gpu-unified.md)):

| `driver =` | What programs get |
|---|---|
| `software` | no `/dev/dri`: Mesa draws with the CPU |
| `auto` (also without the file) | the Radeon; the CPU when its engine did not start, was given up after hangs, or the computer died while it started last time |
| `radeon` | the Radeon, also after such a death |

- A line `software = NAME ...` in the same file keeps those programs on the CPU although the Radeon is on (names as `ps` shows them, or their beginning).
  None by default.
- One program, once: `LIBGL_ALWAYS_SOFTWARE=1 program`.
- `gpuinfo gl` without a word says what is in force and why.
- Settings > Display has the same switch on a computer with the Radeon: "Use the Radeon for 3D programs". It counts for programs opened from then on.

The graphics engine starts when the first program opens `/dev/dri`, not at boot. In case that start ever freezes the computer, `/etc/devios/gl.state` says
`starting` from before the engine's start until it has run 5 seconds (or every program has closed it), and again from before the first job until that job
is done. If the next start finds it so, `auto` means software until you run `gpuinfo gl auto` again. `ok` there means all went well last time.

## Checking it: the 3D test

The package `gl-test` (not installed by default: `pkg install gl-test`) brings two programs:

- **"3D test"** in the Start menu (`dv-gltest`, [`user/gltest/gltest.c`](../user/gltest/gltest.c)): who draws now, a switch between the Radeon and the CPU,
  then the checks and a short speed test, with the result in plain words. It takes about 45 seconds.
- **`glspin`** ([`user/glspin/glspin.c`](../user/glspin/glspin.c)), the same on the command line: an ordinary Wayland OpenGL program that asks for its window
  the way a game does (EGL on Wayland, a 3.3 and then a 4.x core context), draws a textured scene, reads known pixels back, resizes, switches vsync, and
  prints the renderer and the frame rates. Its last line is `glspin: PASS` or `FAIL n`.

| `glspin` | |
|---|---|
| (nothing) | the whole check, about 25 s |
| `--bench [S]` | 1280x720 and 1920x1080, vsync off, S seconds each |
| `--drm` | only looks the device up through libdrm |
| `--hang` | a shader that never ends, to see the recovery (Radeon only; the desktop must go on) |
| `--stay`, `--size WxH`, `--blocks N`, `--gl 4.5`, `--secs S` | keep the window, its size, the scene's load, the context version, the time |

On the Radeon the renderer line names `AMD Radeon Vega 8 ... radeonsi`; with the CPU it names `llvmpipe`.

## How a frame reaches the screen

- **With the CPU**, Mesa draws into shared memory (`wl_shm`), which the compositor copies at the commit like any window.
- **With the Radeon**, Mesa hands its frames over as dma-bufs (`zwp_linux_dmabuf_v1`, version 4). The compositor offers that protocol only while
  `/dev/dri/renderD128` exists, and takes one plane, linear, XRGB8888 or ARGB8888. A frame may still be in the making when it arrives: the compositor shows it
  once the chip is done with it, and only that program waits, not the desktop. The compositor reads the picture with the CPU, so the driver moves shared
  buffers to system memory first.
- When a program's frame waited 2 seconds or more for the chip (after a hang), the compositor asks its windows to draw again, so they do not stay black.

## When a program hangs the chip

The add-on ends a job that makes no progress for 5 seconds; the steps are in [radeon-3d.md](radeon-3d.md). What you see:

- A program with robust contexts goes on: Firefox builds its compositor anew and keeps drawing on the Radeon. After the engine was given up, it falls back to
  its software renderer.
- A program without robust contexts is ended by Mesa. Programs started from the Start menu are started again by the desktop (three times in ten minutes at
  most); programs started from a Terminal are not.
- When even a reset does not help, the engine is given up until the add-on starts again (`modreload -c amdgpu`, or a restart): every program then draws with the CPU.
- A page or game that hangs the chip again and again costs 5 seconds each time: put it on the `software =` line.

## Measuring

`gpuinfo gl stats` prints, and resets, what happened since its last call: waits that found their job done, waits that slept (how many, how long), how late
programs went on after their job's end, and per job the time from submission to start and from start to end. `gpuinfo gl stats on` makes the gfx ring note
each job's start and end (jobs then do not overlap; `off` again). `gpu.drmlog=N` logs N lines of each call a program makes.

## Limits

- **Video is decoded by the CPU.** The Radeon's video block is not started, so there is no VA-API.
- The compositor itself draws with the CPU; a full-screen game's frames are copied by it every time.
- Full-screen and maximised dma-buf windows have had little use.
- GPU memory in system RAM is limited to half the computer's memory and is never moved out, so a large game can run out of it.
- No OpenGL on Intel or NVIDIA hardware, and no OpenGL through NVIDIA's own libraries.
