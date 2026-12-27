# A colour for each computer

When you have more than one computer with DeviOS, each one's desktop can have a colour of its own, so that you tell them apart at a glance.

## Which colour

The first rule that applies (`kernel/machcolor.h`, used by the kernel and the programs alike):

1. `/etc/devios/machine-color`: a colour's name from the list below, or `#RRGGBB`. `dvsys machine-color NAME` writes it.
2. The computer's name (`/etc/hostname`) in the table `mc_hosts` of `kernel/machcolor.h`. It holds only `devios`, the image's own name, which keeps the default
   teal; add your own names there.
3. Any other name picks one of the colours by its hash: the same name gives the same colour on every computer.

No name at all: teal.

The colours: teal, amber, purple, blue, green, crimson, lime, gold, magenta, azure, indigo. Other words for them: orange, red, pink, yellow, emerald, ice,
violet, cyan.

## What shows it

- **The accent.** An account that has not chosen an accent of its own gets the computer's colour. Settings > Appearance has it as the first swatch, "This
  computer". An accent chosen there stays the account's own.
- **The wallpaper.** The built-in picture is the boot intro's last scene, drawn by dv-compositor (`user/comp/comp_wallgen.c`) in the accent at the size of
  the screen, and kept in `/var/cache/devios/wallpaper/`. The other wallpapers stay as they are.
- **The boot intro** starts in the colour the desktop will have, and the desktop arrives out of it (`user/shell/sh_arrive.c`).
- **The sign-in screen** keeps its own look; a dot and a band beside the computer's name are in its colour.
- **A change needs no restart:** dv-compositor looks at `/etc/devios/machine-color` and `/etc/hostname` once a second and the desktop follows.

## The command

```
dvsys machine-color             the colour and where it comes from
dvsys machine-color --hex       only #RRGGBB
dvsys machine-color crimson     writes /etc/devios/machine-color; the desktop follows within a second
dvsys machine-color '#2E8B57'   any colour
dvsys machine-color auto        removes the file: by the name again
dvsys machine-color --list      the colours and the names in the table
```

`/usr/bin/machine-color` is the same command.
