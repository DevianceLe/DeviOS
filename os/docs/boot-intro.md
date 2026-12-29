# The boot screen

From power-on to the desktop DeviOS plays one animation: a drop of light falls into dark water, a universe is born from its
ripples, and the desktop comes out of the new world's sun. At shutdown the story runs backwards. This document says what you
see, how to switch it off, and how it is built, for anyone who wants to change it or draw another one.

All of it is original art drawn from numbers, with integer maths only.

## What you see

Times are the animation's own, from its first frame:

| ms | What happens |
|---|---|
| 0 - 800 | Darkness. A drop of light falls towards the middle of the screen: a real drop that shows what is behind it upside down, with a cool rim and a highlight. Below it, a faint line of dark water and the drop's reflection rising to meet it. |
| 800 - 950 | It lands: flat ripples run out over the water. |
| 950 - 2300 | The birth: the ripples stand up into rings of light that rush outwards, a short soft flash, stars stream past, slow down and settle into a starfield. |
| 1150 - 2900 | A galaxy forms around the light: dust swirls into two arms and a glowing heart. |
| 2600 - 3750 | The new world: the galaxy winds into its heart, which becomes the sun. A horizon rises out of a sea with its grid; the grid sways like water, the sun glitters on it, drops fall in and ripple. The sky dawns. What is left is the desktop's own scene. |
| from 3000 | The title rises with the sun: "DeviOS" in monoline lettering with a soft glow, and beside it, smaller, the build number (once the drive is mounted). |
| from 3750 | The calm, while the start goes on: stars twinkle, a drop falls into the sea every 2.7 seconds, now and then a shooting star; the progress line under it. |
| hand-over (0.8 s) | The desktop is born from the sun's light: a soft wave with a bright rim runs out from the sun, and inside it is the desktop's first frame (or the sign-in screen). The scene under it is the same picture, so the wave only recolours it and washes the title away. |
| from 40 % of the wave | **The desktop arrives:** the taskbar slides up from the bottom edge and fades in, the icons fall in one after another like drops and land with a small ripple in the accent's light, the tray and the clock fade in last. It is over about a second after the wave began. Into the sign-in screen instead, its panel rises from below and fades in. |

- **A quick start stays quick:** if the desktop is ready before 3.75 seconds, the rest plays three times as fast.
- **A slow start waits in the calm.** Every start waits there at least until the USB devices and the graphics card have
  settled, so that the desktop comes up once, on every monitor, with its keyboard, mouse and sound ready
  ([session.md](session.md#the-boot-settles-first)).
- **A click or a key** ends the arrival at once. With **Animations** off in Settings > Appearance there is no arrival and
  no rising panel: the wave alone is the fade.

### Its colours

The boot screen and the shutdown look the same on every computer and for every account: deep-space blues (a navy sky that
lightens to a teal-cyan glow at the horizon), a gold sun, an azure grid on a dark blue sea, a cyan title, and in the galaxy
teal arms with magenta outer dust and a pale gold heart. No tint from the computer's colour or an account's accent; a safe
start looks the same.

The desktop's wallpaper is the same scene in the computer's own colour ([machine-color.md](machine-color.md)), so the wave
recolours the horizon into the wallpaper as it passes: the shapes stay, only the colours change, and there is never a black
frame. The sign-in screen keeps its own violet look and rises out of the scene.

### The startup sound

The startup sound goes with the arrival, not with the animation: a swell while the taskbar rises, a water drop as each icon
lands, a warm chord when the desktop is there (`/usr/share/sounds/devios/boot.wav`, made by `tools/mksounds.py`). Into the
sign-in screen it starts as the panel rises. The sound service may come up a moment after the arrival began; it then skips
that much of the swell, so the drops still land with the icons. It plays once per start.

Switch it off in **Settings > Sound > Sound when the desktop appears**. It is also silent when the sound is muted, when event
sounds are off, or with `sound.startup=0` on the kernel command line. More in [sound-control.md](sound-control.md).

### The shutdown

While the safe shutdown runs (programs save, the drives sync and flush), the screen plays the boot backwards over the time of
the shutdown sound (about 2.4 seconds; 1.7 without sound):

| story ms | What you see |
|---|---|
| 0 - 850 | the horizon sinks into the sea, which sways again; the sun opens into a galaxy |
| 850 - 1500 | the galaxy winds inward and fades, the stars stream back into a single point of light; the birth's rings close in on it |
| 1500 - 1850 | the point of light falls as a drop into dark water |
| from 1850 | it lands: ripples run out and fade, the water dims: dark |

"DeviOS" and the build stay in the sky the whole time, with "Restarting..." or "Shutting down..." under it. The screen stays
bright until 85 % of the planned time, then fades to black. If the drives are not clean by then, it holds dim on the dark
water until they are. On several monitors every monitor fades with it ([multi-monitor.md](multi-monitor.md)).

### Switching it off

`modules.blacklist=intro` in `/etc/devios/cmdline` gives the plain screen: a teal sky with the progress line and a
cross-fade, from the next start on.

## How it works

| Part | File | Job |
|---|---|---|
| The player (core) | [`kernel/intro.c`](../kernel/intro.c) | the clock, a frame on CPU 0 until another processor is free and on that one after it (at most about 60 a second), the hurry, the hand-over's timing, the test holds, the caption's letters, the words of the shutdown and status screens. Without the boot add-on: the plain teal sky. |
| The interface | [`kernel/introops.h`](../kernel/introops.h) | `struct intro_ops` (setup, prepare, band, fade, rooted, the timeline numbers) and `intro_ops_register` |
| The look (boot add-on `intro.ko`) | [`kernel/addons/boot/intro_mod.c`](../kernel/addons/boot/intro_mod.c), [`universe.c`](../kernel/addons/boot/universe.c) | everything that is drawn; `universe.c` has the timeline at its top |
| The arrival | [`user/shell/sh_arrive.c`](../user/shell/sh_arrive.c) | the taskbar, icons and tray coming in, and the cue for the startup sound |
| The sign-in screen's rise | [`user/login/dv_login.c`](../user/login/dv_login.c), [`login_bg.c`](../user/login/login_bg.c) | its panel coming in |
| The shutdown's frames | [`kernel/addons/power/power.c`](../kernel/addons/power/power.c) (part of the ACPI add-on) | calls the look for every frame of the shutdown |

**`intro.ko`** is in the boot bundle (`BOOT_MODULES` in the kernel's makefiles, `kernel/bootmods.asm`): the core's boot image
carries it, it is loaded before the first frame, and it stays loaded, because the shutdown and status screens draw its still
picture too. `universe.c` needs only `<stdint.h>`, `<stddef.h>`, `introops.h`'s `struct intro_frame` and two calls from the
file that includes it, `uv_alloc` and `uv_free`; dv-compositor includes it as it is to draw the wallpaper.

**Drawing.** Everything scales with the screen's height (designed at 1080 lines) and centres on its width, so any BIOS (VBE)
or UEFI (GOP) mode works. A frame is table lookups and adds: distances come from tables indexed by the squared distance, the
nebula is drawn at a quarter of the size and enlarged, the still scene of the calm is kept and copied. No vector registers
(`-mgeneral-regs-only`), so every PC runs it. Memory: about 9 MB of tables and the kept scene at 1080p, plus the core's
frame. A busy frame takes a few milliseconds on a desktop processor at 1080p; a laptop processor still reaches about 40
frames a second in the busiest second.

**The title.** "DeviOS" is drawn from the start; the build number (`number=` and `point=` of the release file) comes once
`rooted()` is called after the drive is mounted. If it comes late, the name slides aside for it.

**The hand-over:**

- The wave is the core's (`intro_finish` blends the intro's frame into the back buffer that dv-compositor keeps drawing
  into). `intro.ko` wraps it and tells where it is in **`/proc/intro`**: `state rest|wave|done`, `since` ms, `fade` ms.
- dv-compositor's first frame already has the wallpaper, decoded or drawn before that frame, and it is the intro's own scene.
- The shell keeps its desktop hidden until it has the compositor's picture (1.5 s at most), and its taskbar hidden while the
  arrival waits.
- The shell reads `/proc/intro`: at rest it waits; once the wave is 40 % through (or done) it plays the arrival in 16 ms
  rounds. A wave done more than 4 seconds ago means the shell was started again later: no arrival. Without `/proc/intro` (an
  older `intro.ko`) it plays at once within the first 90 seconds. With the sign-in screen at the start, it waits for the first
  sign-in and plays as that screen goes.
- The sign-in screen does the same for its panel at 30 % of the wave.

**The shutdown.** The core's `intro_shutdown_show` still takes the screen (the desktop stops presenting, the pointer is
hidden) and shows its still picture for the first frame. Then `power.c` finds `intro_sd_frame` in `intro.ko` (`mod_symbol`)
and calls it for each frame with the time, the plan and the brightness. `intro.ko` draws into its own buffer (the boot's
`uv_prepare` running backwards) and puts it on the screen dimmed and ordered-dithered like the core's fade. The frames come
from `power.c`'s own fade task, about 60 a second, on whichever processors are free, and the shutdown never waits for them.
Without `intro.ko`, or when a frame cannot be drawn (no memory, another screen size), `power.c` keeps the core's still
picture and fade.

**A new look needs no new core.** Change `universe.c` (or write another look against `introops.h`) and build. `kernel.bin`
changes from the boot bundle on, the core in front of it does not. Software never restarts the computer for it; the next
start shows it.

### Hooks for testing

- `intro.hold=t1,t2,...` freezes the animation clock at each time for 2 seconds (`intro: hold t=`);
  `intro.hold=fade:MS` freezes the hand-over. With a hold set, the hand-over starts from the still picture.
- Log lines: `intro: start 1920x1080, the look of intro.ko`, `intro: look universal`, `intro: reveal t=`,
  `intro: fade start`, `intro: done`, `intro: N frames, animated on an AP`.

## Limits

- The build number appears only once the drive is mounted; on a slow drive the title shows "DeviOS" alone for a while.
- At 4K a frame takes about four times as long as at 1080p; this has not been tried.
- Only one look exists; there is no setting to choose another, short of building one.
