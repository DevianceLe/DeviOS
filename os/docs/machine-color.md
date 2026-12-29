# A colour for each computer

When you have more than one computer with DeviOS, each desktop can have a colour of its own, so you tell them apart at a
glance. This document says how the colour is chosen, what shows it, and how to set it.

## Setting it

```
dvsys machine-color             the colour and where it comes from
dvsys machine-color --hex       only #RRGGBB
dvsys machine-color crimson     writes /etc/devios/machine-color; the desktop follows within a second
dvsys machine-color '#2E8B57'   any colour
dvsys machine-color auto        removes the file: the colour comes from the computer's name again
dvsys machine-color --list      the colours and the names in the table
```

`/usr/bin/machine-color` is the same command. Writing the file needs root, as every program on DeviOS has today.

### The colours

| Name | Colour | Other words for it |
|---|---|---|
| teal | `#14A3A0`, the default look | cyan |
| amber | `#EB7A28` | orange |
| purple | `#A855D9`, the Purple look's own accent | violet |
| blue | `#3E6FE6` | |
| green | `#3CB85E` | |
| crimson | `#DC3350` | red |
| lime | `#8CC63A` | emerald |
| gold | `#DDBA2C` | yellow |
| magenta | `#D946B8` | pink |
| azure | `#2FA9E6` | ice |
| indigo | `#6A5BE0` | |

The hues are 20 to 50 degrees apart. The wallpaper takes the hue; the toolkit takes the whole colour, and its contrast rules
keep text readable on all of them.

### Which colour a computer has

The first rule that applies ([`kernel/machcolor.h`](../kernel/machcolor.h), used by the kernel and the programs alike):

1. `/etc/devios/machine-color`: a name from the table above, or `#RRGGBB`.
2. The computer's name (`/etc/hostname`, in any case) in the table `mc_hosts` of `kernel/machcolor.h`. The image's own name,
   `devios`, is teal there; add your own names.
3. Any other name picks a colour by its FNV-1a hash: the same name gives the same colour on every computer.

No name at all: teal.

## What shows it

- **The accent.** An account that has not chosen an accent of its own has the computer's colour. Settings > Appearance
  shows it as the first swatch, "This computer", with a line naming it. An accent you choose there stays the account's
  own, whatever the computer's colour does.
- **The wallpaper.** The built-in picture is the boot screen's last scene (the horizon, sun, grid and stars) drawn in the
  accent at the size of the screen. Other wallpapers stay as they are.
- **The boot screen's hand-over.** The boot screen itself looks the same on every computer; as it hands over, its wave
  recolours the scene into this computer's wallpaper ([boot-intro.md](boot-intro.md)).
- **The sign-in screen** keeps its own violet look; a dot before the computer's name and a band under it are in the
  computer's colour.
- **No restart needed.** dv-compositor looks at `/etc/devios/machine-color` and `/etc/hostname` once a second, and the
  desktop, the taskbar and the windows follow a change.

## How it works

- **The rules** are static inline functions and static tables in `kernel/machcolor.h`, with no state. They need only
  `klib.h` and `vfs.h`, so the core, the add-ons and the programs all include the same file.
- **The accent in `ui.conf`.** The look is kept in `/etc/devios/ui.conf` (with accounts, each account's own copy is put
  there at its sign-in, see [accounts.md](accounts.md)). `ui_theme_init` in [`kernel/ui_app.c`](../kernel/ui_app.c) reads
  it the same way in the desktop add-on, dv-compositor, the taskbar and every program:
  - no file, no `accent=` line, or `accent.machine=1`: the computer's colour;
  - a file written before this feature (`style=2`) whose accent is teal: that teal was the old default written out, so the
    computer's colour too;
  - any other accent: the account's own choice, kept.
  - Saving writes `style=3`, and `accent.machine=1` when the accent is the computer's colour, so that picking "This
    computer" (or never picking) follows the computer.
- **The wallpaper** is drawn by dv-compositor ([`user/comp/comp_wallgen.c`](../user/comp/comp_wallgen.c)), which includes
  the boot screen's scene code ([`kernel/addons/boot/universe.c`](../kernel/addons/boot/universe.c)) as it is, so the last
  frame of the boot screen and the desktop's picture are the same scene. It is kept as a 24-bit BMP in
  `/var/cache/devios/wallpaper/horizon-RRGGBB-WxH-KEY.bmp`, where KEY is a checksum of the scene drawn small, so a changed
  `universe.c` draws again by itself. A start only decodes the kept file; a new colour or screen size draws once (a few
  milliseconds at 1080p) and writes it. At most eight files are kept. Without a writable `/var` the picture is drawn and not
  kept; if drawing fails, the shipped picture is tinted instead.
- **A change.** When dv-compositor sees a new colour and the look on the screen follows the computer's, it asks the kernel
  for the same look in the new colour; the desktop add-on saves it and sends it to every program, the wallpaper is drawn
  again, and the shell and the windows follow. The log says `comp: the computer's colour is #...`.
- **The command** is in [`user/sys/look.c`](../user/sys/look.c).

## Limits

- A program that was running while the look changed takes the new accent from the desktop; a Linux program (Firefox,
  Chrome) keeps its own colours.
- The colour is per computer, not per monitor.
