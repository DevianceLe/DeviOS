# Screenshots

DeviOS takes screenshots with the Print Screen key or with the Screenshot app. This document says what each key takes, where
the pictures go, how a program or script can ask for one, and how it is built.

## Taking one

| Keys | What is taken |
|---|---|
| <kbd>Print Screen</kbd> | the whole desktop: every monitor in one picture, placed as Settings > Displays arranges them |
| <kbd>Shift</kbd>+<kbd>Print Screen</kbd> | the monitor the pointer is on |
| <kbd>Alt</kbd>+<kbd>Print Screen</kbd> | the window in use, with its title bar (whatever lies over it is in the picture too) |

<kbd>Ctrl</kbd>+ and <kbd>Super</kbd>+<kbd>Print Screen</kbd> go to the program in use, as before.

The picture is a PNG in the signed-in account's `~/Pictures/Screenshots/` (the folder is made when it is missing), named
`screenshot-YYYYMMDD-HHMMSS.png` in local time; a second picture within the same second gets `-2`, `-3` and so on. A
notification, "Screenshot saved", names the file. The pointer is never in the picture; the taskbar, the Start menu, open
menus and notifications are.

Nothing is taken behind the lock or the sign-in screen (they have every key), or while the screen is off. One picture is
saved at a time: a second press meanwhile says "Screenshot not taken: the last one is still being saved".

### The Screenshot app

**Start > Accessories > Screenshot** (`dv-screenshot`, package `app-screenshot`, installed by default) takes pictures with a
delay, picks a part, and shows the ones you have:

| Choice | What it takes |
|---|---|
| Whole desktop | every monitor |
| This screen | the monitor the app's window is on |
| Window | the window in use when the time is up: pick a delay, press Take, then click that window |
| Area | one monitor, then you drag a rectangle over the picture; <kbd>Enter</kbd> keeps the part in place of the whole picture, <kbd>Esc</kbd> throws the picture away |

The delay is none, 3, 5 or 10 seconds. Take minimises the app's window so that it is not in the picture, waits, asks for the
picture, and opens a new window with it.

The list shows every PNG of `~/Pictures/Screenshots`, newest first, with a preview, its size in pixels and bytes. **Open**
shows it in the Image Viewer (a double click on the preview too), **Crop** saves a part beside it as `NAME-crop.png`,
**Show in Files** opens the folder, **Delete** asks first (the <kbd>Delete</kbd> key too).

```bash
dv-screenshot --take desktop|screen|window|area [--delay S]
```

takes one as the app starts, for a key binding or a script.

### From a program or a script

The compositor's socket `/run/dv-lock` takes the words `shot`, `shot screen` and `shot window`, the same as the three keys:

```bash
python3 -c "import socket; s = socket.socket(socket.AF_UNIX); s.connect('/run/dv-lock'); s.send(b'shot')"
```

An app that runs behind [the fence](fence.md) is refused.

## How it works

- **The compositor takes it.** dv-compositor already has the finished frame of every monitor, so it takes the picture
  ([`user/comp/comp_shot.c`](../user/comp/comp_shot.c)). The keys come from `wm.c`'s key handling, before the shell sees
  them; the socket's words come through `lock.c`. Which rectangle of the desktop is taken is decided at the key press; the
  pixels are copied out of the back buffer right after the next frame is composed.
- **The pointer.** The kernel's pointer is never in that frame. Where dv-compositor draws the pointer itself (several
  monitors, an account's larger pointer), it leaves it out of that one frame.
- **Saving.** The PNG writer is the app kit's ([`apps/appkit/kit/app_png.c`](../apps/appkit/kit/app_png.c)): one deflate
  block with fixed codes. A thread of dv-compositor's own makes and writes the file, so the desktop does not wait; the
  notification comes once the file is on the drive. The copy on the compositor's loop takes a few milliseconds even for four
  monitors.
- **The account.** The home is the signed-in account's (`/run/devios/account`), else `/home/user`. The time zone is the one
  Settings > Date and time has at that moment.
- **The app** ([`user/screenshot/screenshot.c`](../user/screenshot/screenshot.c)) does not take pictures itself. It asks on
  `/run/dv-lock` as the keys do, then looks in the folder for a new PNG (12 seconds at most, then "No screenshot" with the
  reason, for example behind the lock). A program cannot bring its own minimised window back yet, so the app opens a new
  window with the picture and closes the old one.
- **The log** says `comp: screenshot WxH (desktop|screen|window) N KB in N ms`, or why a picture was not saved. It never
  names a file or an account. The app's lines (`screenshot: asked ...`, `screenshot: came ...`) do not either.

## Limits

- On a PS/2 keyboard (many laptops' own), <kbd>Alt</kbd>+<kbd>Print Screen</kbd> arrives as scan code 0x54 (SysRq), which
  [`kernel/addons/boot/ps2.c`](../kernel/addons/boot/ps2.c) maps to nothing yet, so it does nothing there. USB keyboards
  send it like any key.
- No rectangle dragged on the live screen (the app's Area crops a still picture of one monitor instead).
- No window alone without what lies over it.
- No copy to the clipboard: the toolkit's clipboard holds text only.
- With Area, the compositor's "Screenshot saved" notification is for the whole picture, even when <kbd>Esc</kbd> then
  throws it away.
