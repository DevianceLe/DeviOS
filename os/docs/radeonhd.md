# Radeon HD 6000 graphics (radeonhd)

The add-on `radeonhd` makes the DMA engine of an AMD Radeon HD 6000 card of the "Caicos" chip (Evergreen and Northern Islands family, display engine DCE 5:
for example the Radeon HD 6450) copy the desktop's frames into the screen, instead of the CPU. It also gives the compositor its copy engine
([gfxaccel.md](gfxaccel.md)). It has run on one desktop PC with a Radeon HD 6450, started through UEFI. Read this if you have such a card or want to work on
the driver.

The picture stays the firmware's: the add-on writes no display register and sets no mode. Without the add-on the CPU copies every frame, as on any PC.

## When it drives anything

The add-on comes in the package `mod-radeonhd`. It takes only Caicos (PCI ids 1002:6760 to 6768, 6770 to 6772, 6778, 6779 and 677b), and only when the
screen DeviOS draws on lies inside that card's memory window (BAR0), where the firmware put its picture.

**The guard** works as Intel's does ([intel-driver.md](intel-driver.md)): the add-on writes `/etc/devios/radeonhd.try` at the start and removes it after 30
seconds. If a start does not last, the next one only reads (stage 1) and is counted in `/etc/devios/radeonhd.failed`; after two such starts in a row it stays
there until you remove that file.

## The stages

Each stage runs only when the one before it passed its checks. After any failure the CPU copies the frames again, as before.

1. **The survey** (always, only reads): the card's memory size and the memory controller's map; each of the four display controllers (on or off, size,
   timing, the frame rate it counts, which one shows the screen); the six hotplug lines (a digital monitor raises its line, VGA has none); the engines' state.
2. **The DMA engine:** its ring (64 KiB) sits in the card's memory 15 MiB past the screen's start, inside the 16 MiB the kernel maps write-combining. The
   engine has to do three things, each read back by the CPU: a write, a fence, and a copy of 1024 words inside the card's memory.
3. **The GART** (VM context 0, set up as Linux's radeon driver does it): a flat table of 16,384 entries in the card's memory, 64 MiB of addresses for system
   memory placed after the card's own. It maps the kernel's composed scene, test pages and the compositor's pool. If the firmware left the system aperture
   empty and the TLBs off, the aperture is set to the card's memory first, so the screen is still reached directly. The engine then has to read a RAM page
   whose newest words are only in the CPU's caches, and write a RAM page without touching the guard page beside it. On a failure every VM register goes back to
   its old value.
4. **Present** (`radeonhd-dma`): each frame's changed rectangles go from the scene into the screen by `COPY` packets; a full-width frame is one packet. The
   CPU does not wait for them: the next frame waits first. The pointer stays the kernel's.
5. **The compositor's engine** (`radeonhd-dma` in [gfxaccel.md](gfxaccel.md)): copies between the compositor's pool and the scene, and fills. For a fill the CPU
   writes one row of the colour into the card's memory and the engine copies that row down, so only packets that stage 2 checked are used.

If the engine misses a fence by 100 ms while the desktop runs, the frame gives up, the CPU copies the whole scene into the screen, the present driver and the
engine leave, and the ring stops.

## Switches

In `/etc/devios/cmdline` or on the kernel's command line, then `modreload radeonhd` or a restart.

| Switch | What it does |
|---|---|
| `radeonhd=off`, or the file `/etc/devios/radeonhd.off` | the add-on drives nothing |
| `radeonhd.dma=0` | the survey only (no guard file) |
| `radeonhd.gart=0` | the DMA engine's checks only; nothing is attached |
| `radeonhd.present=0`, `radeonhd.accel=0` | no present driver, or no engine for the compositor. With both, everything is checked and then turned off again |
| `radeonhd.fail=STAGE` | fail on purpose, to see the way back: `dma`, `gart`, `gartcheck`, `present`, `accel` |

`cat /proc/radeonhd` shows the start's `radeonhd:` lines, then the counters: `present 1 accel 1 gart 1 dma 1 frames ... fails 0 ...`. To check the picture,
`gfxaccel check on`, move a window for 20 seconds, look for `gxa: check: ... 0 pixels differ` in the log, then `gfxaccel check off`.

## How it works

Everything is in one file, [`kernel/addons/gpu/radeonhd.c`](../kernel/addons/gpu/radeonhd.c), which includes
[`gfxaccel.c`](../kernel/addons/gpu/gfxaccel.c) for stage 5. The register numbers and packet formats are those of Linux's radeon driver (`evergreend.h`,
`evergreen.c`, `evergreen_dma.c`, `r600_dma.c`; MIT licence, AMD and Red Hat), written down from what is known of it; no code was copied. For that reason every
stage checks the card's answers before it goes on.

## Limits

- **The firmware's mode only**, often 1024x768 from a UEFI firmware. Setting the monitor's own mode on DCE 5 runs through the card's AtomBIOS command tables
  (`SetPixelClock`, `SetCRTC_UsingDTDTiming`, `EnableCRTC`, the encoder and transmitter tables). That needs the video BIOS image (from the card's ROM, or the
  copy that the firmware's compatibility module leaves at 0xC0000), an AtomBIOS interpreter (the Radeon Vega driver reads ATOM tables but runs none), and the
  monitor's EDID over the card's DDC lines. None of it is written.
- No page flips and no cursor plane yet, so tearing is possible as on the firmware's picture.
- No 3D: OpenGL programs draw with the CPU.
- Only Caicos. Other Radeon HD 5000 and 6000 chips are close relatives but are not taken.
