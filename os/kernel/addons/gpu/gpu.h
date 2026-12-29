/* gpu.h -- the native driver for the test laptop's AMD Radeon Vega 8
 * (Raven Ridge APU: gfx9, DCN 1.0 display, SDMA 4.1, PSP 10).
 *
 * Provider: kernel/addons/gpu/gpu*.c.
 * Users:    none directly: the core loads it as the module amdgpu (amdgpu.c)
 *           and reaches it through vga.h (vga_attach, backlight_register).
 *
 * WHAT IT DOES, IN STAGES (each writing stage behind its own switch until it
 * was proven on the test laptop; see docs/radeon-driver.md for what is default):
 *   1. read only: finds the GPU, maps its registers (BAR5), reads the VBIOS
 *      (legacy shadow at 0xC0000) and its ATOM tables, the display state VBE
 *      left behind (timing generator, pipe, scanout address), and logs all of
 *      it as "gpu:" lines (and `gpuinfo`).  With no AMD GPU (QEMU) it logs one
 *      line, "gpu: no AMD GPU, display stays on VBE", and does nothing else.
 *   2. display: the panel's EDID over DP AUX (gpu.aux), page flips on vblank
 *      between two buffers in VRAM (gpu.flip), a hardware cursor plane
 *      (gpu.cursor), the backlight PWM (gpu.bl: Settings and the keys).
 *   3. engines: PSP firmware loading, GART/VMID 0, the SDMA engine (gpu.sdma),
 *      which then copies the compositor's rectangles into the flip buffers
 *      (gpu.sdmapresent).
 *
 * COMMAND LINE: gpu=off (no driver at all: VBE as before), gpu.aux=0|1,
 * gpu.flip=0|1, gpu.cursor=0|1, gpu.bl=0|1, gpu.sdma=0|1, gpu.sdmapresent=0|1,
 * gpu.psp=0 (the SDMA firmware written directly, not through the PSP),
 * gpu.fail=<stage> (a deliberate failure, to prove the fallback: mmio, aux,
 * vbios, bl, cursor, flip, sdma; present = a flip failing under the self-test),
 * gpu.fakeflip=1 (QEMU only, with modules.load=amdgpu: vga.c's flip path with two RAM buffers).
 * gpu.gfx=1 (the GFX and compute rings; off by default until the owner says), gpu.kicker=0
 * (the plain RLC instead of raven_kicker_rlc.bin), gpu.srm=0 (no RLC save/restore lists), gpu.pretest=0,
 * gpu.drm=0 (no /dev/dri), gpu.fail=gfx.
 * gpu.compose=0|1 (default 1): three flip buffers, mailbox style, so the
 * compositor never waits for a vblank (checked at start: a flip replaced before it landed must land; else
 * two buffers as before, logged "gpu: compose failed: ..."); gpu.fail=compose.
 * Defaults: aux, bl and flip (with the cursor plane) ON since laptop runs
 * 2-5, sdma (and present through it) ON since runs 6-7;
 * cursor-only off.
 * Every failure keeps the OS on VBE and logs "gpu: <stage> failed: <why>". */
#ifndef GPU_H
#define GPU_H
#include <stdint.h>

/* Since all of this is the module amdgpu (amdgpu.c): the
 * core autoloads it for the Raven's PCI ids and talks to it only through
 * vga.h (vga_attach, backlight_register), the gpuinfo command and the "gpu"
 * self-test it registers.  Nothing in the core calls these. */

/* 1 when the driver found and owns a supported AMD GPU. */
int gpu_found(void);

#endif /* GPU_H */
