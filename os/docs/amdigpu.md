# Graphics of Ryzen 7000 and 9000 (amdigpu): a first look

The processors of AMD's Ryzen 7000 and 9000 families (Raphael, Granite Ridge, and Fire Range in laptops) have a small Radeon built in: graphics core 10.3
(RDNA2, two compute units), display engine DCN 3.1.5, copy engine SDMA 5.2.6, and a security processor (PSP 13.0.5) through which the engines get their
firmware. On some laptops it shows the panel while an NVIDIA chip beside it only computes.

DeviOS has no driver for it yet. The add-on `amdigpu` is the first step: **it only looks**, writes down what the chip says about itself, and changes nothing.
The picture stays the firmware's, drawn by the CPU. It has run on laptops with a Ryzen 9 9955HX. Read this if you have such a processor and want to help
the driver along, or want to work on it.

## Using it

The add-on comes in the package `mod-amdigpu` and takes PCI ids 1002:13c0 and 1002:164e. At the start it logs `amdigpu: ...` lines, which
`cat /proc/amdigpu` shows again:

- the chip's memory windows (BARs), and whether the screen DeviOS draws on lies in them (`inside BAR0: this chip shows it`);
- whether the chip's start-up firmware is done;
- **the IP discovery table**: the chip's own list of its blocks, each with its version and register bases, one line per block (for example
  `DCN (DMU) hw 271 #0: 3.1.5, bases ...`), and the graphics core's table (shader engines, work-group processors);
- the PSP's state: whether its secure OS runs;
- at the end `done: nothing on the chip was changed`.

Off with `amdigpu=off` in `/etc/devios/cmdline`, or the file `/etc/devios/amdigpu.off`. `/etc/devios/amdigpu.try` stands while it reads; if a look ever hangs
the computer, the next start does not look again until you remove that file.

## How it works

Everything is in [`kernel/addons/gpu/amdigpu.c`](../kernel/addons/gpu/amdigpu.c). The add-on finds the chip's memory size in `RCC_CONFIG_MEMSIZE` and reads
the 64 KiB below that end, where the discovery table lies, through the `MM_INDEX`/`MM_DATA` window. (On these laptops BAR0 lies above 512 GiB, where the kernel
maps only the picture itself.) It checks the table's signature and checksum before it believes any of it, then reads the PSP's state at the register base
the table gives. The only registers it writes are `MM_INDEX` and `MM_INDEX_HI`, the window's address.

The fixed register numbers used before the table is read, the table's layout and the block numbers are those of Linux's amdgpu driver (`amdgpu_discovery.c`,
`discovery.h`, `soc15_hw_ip.h`; MIT licence, AMD), written down from what is known of them; no code was copied.

## What comes next (not built)

**Page flips on DCN 3.1.5**, on the plan of the Radeon Vega driver's display ([radeon-driver.md](radeon-driver.md)): keep the firmware's mode, find the timing
generator that runs and the pipe that feeds it (reading only), put a second picture 8 MiB after the firmware's, and per frame write the pipe's surface
address, latched at vblank. No firmware is needed for that. It needs DCN 3.1.5's register offsets, which are relative to the segment bases the discovery
table gives. The display's own microcontroller (DMCUB), which runs the panel's self-refresh and backlight, is to be left alone: a wrong write there is a black
panel.

**Copies by SDMA 5.2.6** ([gfxaccel.md](gfxaccel.md)) need the engine's firmware (`sdma_5_2_6.bin`), which on this chip goes in through the PSP: its ring with
`psp_13_0_5_toc.bin` and `psp_13_0_5_ta.bin`, a trusted memory region, then a firmware-load command. After that the ring is set up like the Raven's, with a
GART in the graphics core's VM. These files come from linux-firmware's `amdgpu/` folder; DeviOS ships Raven's firmware only. No engine of this chip runs
without firmware, so there is no copy engine before that.

## Limits

- No driver: the firmware's picture, every frame copied by the CPU.
- No 3D, no video decoding, no backlight control from DeviOS (the firmware's brightness stays).
- On a laptop with NVIDIA graphics beside it, the NVIDIA driver cannot take the panel either while the laptop's switch is in hybrid mode
  ([nvidia.md](nvidia.md)).
