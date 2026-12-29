# The desktop

This guide is the desktop as you meet it: windows, the taskbar and the Start menu, the look, the display size, several
monitors, accounts and the Simple desktop, the boot screen, screenshots, fonts, keyboard shortcuts, the default browser and
storage drives. Each section is short and links to the reference document with the details.

The desktop is DeviOS's own: its own Wayland compositor (`dv-compositor`) draws every window, its own shell (`dv-shell`) draws
the taskbar, the Start menu, the desktop and the window frames, and the session manager (`dv-session`) starts programs and
brings them back after an update or a crash. Linux programs such as Firefox show up in it like DeviOS's own.

## Windows

- **Move** a window by its title bar, **resize** it by its edges. The title bar has minimise, maximise and close; a right click
  on it opens the window menu.
- **Docking:** drag a window to the left or right edge of a monitor for a half, to a corner for a quarter, to the top for the
  whole monitor; a see-through panel in the accent shows where it will go. Hold <kbd>Shift</kbd> while dragging to leave it
  where it is. Dragged away again, it gets back its old size. Edges cling to the monitor and to other windows.
- <kbd>Super</kbd>+<kbd>Left</kbd>/<kbd>Right</kbd> dock to a half (once more: back, or on to the next monitor);
  <kbd>Super</kbd>+<kbd>Up</kbd>/<kbd>Down</kbd> go on to the quarters, the whole monitor, back, or minimise.
- **Tiling:** <kbd>Super</kbd>+<kbd>T</kbd> (or the window menu) puts each monitor's windows side by side. "Keep windows tiled" in
  the window menu keeps doing it as windows come and go.
- **Tabs:** drop a window on another window's title bar ("Drop here to add as a tab") and they share one frame, with a tab for
  each. Drag a tab out to make it a window again; <kbd>Super</kbd>+<kbd>PgUp</kbd>/<kbd>PgDn</kbd> go to the tab before or after.
- <kbd>Alt</kbd>+<kbd>Tab</kbd> switches windows, <kbd>Alt</kbd>+<kbd>F4</kbd> closes one.

A program that hangs is marked "Not answering"; the [Task Manager](task-manager.md) ends it. A program that crashes comes back
in the same windows ([session.md](session.md)).

## The taskbar

Three floating pieces along the bottom of the main screen:

- **Left:** the Start button, and beside it DeviBuilder's button (or the Help chat's, see [accounts.md](accounts.md)).
- **Middle:** a button for each open window. A spinning button is a program being updated or restarted.
- **Right, the tray:** the network, temperature and fans, the power plan, updates, the microphone while something records,
  the brightness (on screens DeviOS can dim), the volume, and the clock with the date as a tip. The volume opens a popup with
  the output, each program's volume and the way to the [Mixer](programs.md#mixer).

A right click on the taskbar opens the Task Manager. Settings > Appearance hides the temperature, and the build text in the
desktop's corner.

## The Start menu

Click Start or press <kbd>Super</kbd> alone.

- **Pinned** programs at the top, **All apps** below, grouped as System, Accessories, Internet, Development, Settings and Other.
- **Type** to search: names and words of every program.
- At the bottom: your picture and name (Lock, Switch account, Sign out, when there are accounts), **Restart**, **Shut down**, and
  "More ways to restart", which has **Restart into Recovery** ([recovery.md](recovery.md)).

What each program does is in [programs.md](programs.md).

## The desktop itself

Icons for Files, Terminal, the web browser, Editor, Settings and Software (a click selects, a double click opens), over the
wallpaper. A right click opens the desktop menu: Open Files, Light or Dark theme, Widget gallery, About DeviOS. An account can
have its own icons, web pages among them ([accounts.md](accounts.md#each-accounts-desktop)).

### Notifications

Notifications slide in at the lower right, above the taskbar, newest at the foot, at most four at once; event sounds go with them
(Settings > Sound). Each has a level (information, warning or error: its stripe and picture), a time of its own (or it stays until you close
it), and up to two buttons. A click on one without buttons closes it. **A click on the clock** opens the list of the last 50 notifications
(Clear empties it, the wheel scrolls, it closes after 20 seconds without use).

From a shell or a script:

```
dv-notify [-i info|warning|error] [-t SECONDS] TITLE [BODY]     # 10 seconds by default; -t 0: until it is clicked
devios-restart [--in SECONDS] [--why TEXT] [--poweroff]         # restart (or power off) after a countdown, 60 s by default
devios-restart --cancel                                         # end the one that waits
```

`devios-restart` shows a live countdown for the last minute, with **Restart now** and **Wait 10 minutes** (each press puts it off once more), and
then restarts the normal way. Without a desktop it just waits and restarts. It leaves the terminal that started it at once (`--foreground`
keeps it), `--dry-run` does everything but the restart, and the kernel log gets one line per restart asked, with the reason.

Any program may send notifications on the socket `/run/dv-notify.sock` ([`dvnotify.h`](../user/include/dvnotify.h) describes it); a click on a
button goes back to the sender, and a second notification with the same key changes the first where it is. Discord's own notifications come
the same way: the bus that DeviOS gives Discord answers as `org.freedesktop.Notifications` ([discord.md](discord.md)).

## Themes and accent colour

**Settings > Appearance**:

- **Theme:** Dark or Light. DeviOS's programs follow at once; Linux programs (Firefox, Chrome, Discord) take it when they start
  again.
- **Accent colour:** "This computer" (the [computer's own colour](#each-computers-colour)), Teal, Orchid, Rose, Amber, Sky, Mint or
  Purple. Purple is a whole look of its own, with its own wallpaper. The taskbar, the icons and DeviOS's own app pictures take
  the accent.
- **Wallpaper:** the built-in picture (the boot screen's horizon in the accent), Dusk Horizon, Orchid Night, Violet Tide, or
  any picture in `/usr/share/wallpapers`.
- **Animations:** windows and menus move when they open and close.

The look is kept in `/etc/devios/ui.conf`; with accounts, each account has its own ([settings-list.md](settings-list.md#appearance)).

## Display size

**Settings > Appearance > Display size** makes text, windows and the pointer larger: 100, 125, 150, 175 or 200 %. With accounts
it is each account's own, and the sign-in screen has its own size and a "Larger text" button.

- DeviOS's own programs lay out in logical pixels and draw at the larger size: text from fonts made for that size, icons from
  larger sources, so everything stays sharp ([fonts.md](fonts.md)).
- Linux programs that know Wayland's fractional scale (Firefox, Chrome, GTK 4 and Qt 6 programs) draw sharp at the scale
  themselves; others are enlarged by the compositor.
- The kernel's own screens (the panic screen, the rescue terminal) stay at 100 %.

Programs read the scale from `$DV_SCALE`, then `/run/devios/scale`, then `/etc/devios/scale` ([`kernel/ui.h`](../kernel/ui.h)).

## Several monitors

On NVIDIA RTX 4060 and 5060 cards DeviOS shows one desktop across several monitors, set up in **Settings > Displays**; windows
dock and tile per monitor. Other graphics chips show one monitor. Everything about it is in [multi-monitor.md](multi-monitor.md).

## Accounts, sign-in and lock

Several accounts, each with its own desktop, look, text size and picture; a sign-in screen (off until you switch it on); a lock
(<kbd>Super</kbd>+<kbd>L</kbd>, or after a time unused); several accounts signed in at once. Set up in **Settings > Accounts**.
Accounts keep desktops apart, not files. More in [accounts.md](accounts.md).

## The Simple desktop

For someone who uses a few things and sees badly, switched on per account: the desktop becomes **Home**, with a large clock,
big labelled pictures that open with one click, plain words, big buttons, a larger pointer, and windows that open maximised.
More in [accounts.md](accounts.md#the-simple-desktop).

## The boot screen and the startup sound

From power-on, a drop of light falls into dark water, a universe is born from its ripples, and the desktop comes out of its sun:
the taskbar slides up and the icons fall in like drops, with the startup sound. At shutdown the story runs backwards. Switch the
sound off in **Settings > Sound > Sound when the desktop appears**; `modules.blacklist=intro` in `/etc/devios/cmdline` gives a
plain boot screen. More in [boot-intro.md](boot-intro.md).

## Each computer's colour

With several computers, each desktop can have a colour of its own: the accent and the wallpaper take it, so you tell them apart
at a glance. `dvsys machine-color crimson` sets it; otherwise it comes from the computer's name. More in
[machine-color.md](machine-color.md).

## Screenshots

<kbd>Print Screen</kbd> takes the whole desktop, <kbd>Shift</kbd>+<kbd>Print Screen</kbd> one monitor, <kbd>Alt</kbd>+<kbd>Print
Screen</kbd> the window in use. Pictures go to `~/Pictures/Screenshots/`. The Screenshot app adds a delay and an area. More in
[screenshots.md](screenshots.md).

## Fonts

DeviOS's programs draw Greek, Cyrillic, Chinese, Japanese, Korean, Arabic, symbols and colour emoji from the Noto fonts, which
are installed by default. `/etc/devios/fonts.conf` changes the order. More in [fonts.md](fonts.md).

## Keyboard shortcuts

| Keys | What they do |
|---|---|
| <kbd>Super</kbd> | the Start menu |
| <kbd>Super</kbd>+<kbd>L</kbd> | lock the screen (with accounts that have a password) |
| <kbd>Alt</kbd>+<kbd>Tab</kbd>, <kbd>Alt</kbd>+<kbd>Shift</kbd>+<kbd>Tab</kbd> | switch windows |
| <kbd>Alt</kbd>+<kbd>F4</kbd> | close the window |
| <kbd>Super</kbd>+<kbd>Left</kbd>/<kbd>Right</kbd>/<kbd>Up</kbd>/<kbd>Down</kbd> | dock the window: halves, quarters, whole monitor, minimise |
| <kbd>Super</kbd>+<kbd>Shift</kbd>+<kbd>Left</kbd>/<kbd>Right</kbd> | move the window to the monitor beside |
| <kbd>Super</kbd>+<kbd>T</kbd> | tile the windows |
| <kbd>Super</kbd>+<kbd>PgUp</kbd>/<kbd>PgDn</kbd> | the tab before or after |
| <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>Esc</kbd> | Task Manager |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>T</kbd> | Terminal |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>E</kbd> | Editor |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>S</kbd> | Settings |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>Shift</kbd>+<kbd>T</kbd> | the Rescue Terminal, the kernel's own, when the desktop does not answer |
| <kbd>Print Screen</kbd> (with <kbd>Shift</kbd> or <kbd>Alt</kbd>) | screenshots |
| <kbd>F1</kbd> | compile `/hello.c` with DeviOS's own compiler, run it and say how it went (when the program in front does not use F1) |
| <kbd>F8</kbd> during the start | Recovery |

## The default browser

DeviOS has no web browser of its own in the full system: install Google Chrome or Firefox in Software ([apps.md](apps.md)).
**Settings > Programs > Default browser** picks the one that opens web links from programs, the desktop's web icons and `.html`
files; with accounts it is each account's own. Without any browser, a web link says "No web browser is installed: install Chrome
or Firefox in Software". More in [settings-list.md](settings-list.md#default-browser).

## Storage drives

The computer's other internal drives (not the one DeviOS starts from) are mounted at every start under `/media`, as
`/media/LABEL` (or `/media/driveN-M`), and Files shows them in its sidebar.

- **ext4, XFS and FAT** volumes are only read, unless the drive is a **storage drive**. Windows' C: and volumes with Windows'
  boot files, EFI system, recovery and swap partitions are never mounted.
- **NTFS** (Windows' drives) is read, and written only where you allow it per drive in **Settings > Storage**, with a warning.
- **Use this drive for storage** (Settings > Storage) erases a whole drive, after showing what is on it and asking you to type
  its model or ERASE, and makes one ext4 volume for files, mounted at `/media/LABEL` at every start and written by DeviOS.
- **Mount at start** can be switched off per volume.
- USB sticks are written as before. Other computers' shares are in [netmount.md](netmount.md).

From the Terminal, the `storage` command does the same:

```
storage                              every drive, what each partition holds, where it is mounted
storage mount                        mount what is not mounted yet
storage make 'MODEL|SERIAL' LABEL    erase a whole drive for storage (asks for the model or ERASE)
storage keep 'MODEL|SERIAL'          DeviOS may write this drive as it is (its ext4, XFS and FAT volumes)
storage forget 'MODEL|SERIAL'        no more
storage at-start UUID on|off         "Mount at start" for one volume
```

`/etc/devios/storage.conf` keeps the storage drives (`drive MODEL|SERIAL`) and the volumes not to mount (`nomount UUID`). The log
names drives by number, never by label, model or serial number. Source: [`user/sys/storage.c`](../user/sys/storage.c).
[Disk Usage](disk-usage.md) shows what takes the room on any drive.

## How it fits together

| Part | Source | Job |
|---|---|---|
| `dv-compositor` | [`user/comp/`](../user/comp/) | the Wayland server, every window's frame on the screen, the monitors, the sign-in screen and lock decisions, screenshots, the wallpaper |
| `dv-shell` | [`user/shell/`](../user/shell/) | taskbar, Start menu, desktop, Home, window frames, docking, tiling, tabs, Alt+Tab, menus, notifications, the arrival after the boot screen |
| `dv-session` | [`user/session/`](../user/session/) | starting programs, restarts in place, boot jobs ([session.md](session.md)) |
| the toolkit | [`lib/ui/`](../lib/ui/), [`kernel/ui_app.c`](../kernel/ui_app.c) | windows, widgets, text, the look, the display size, for DeviOS's programs ([toolkit.md](toolkit.md)) |
| the desktop add-on | [`kernel/addons/desk/`](../kernel/addons/desk/) | the kernel's side: starts the compositor and shell, keeps the look, the session manager's kernel half |

The [Wayland](wayland.md) document says which protocols the compositor speaks to Linux programs, and
[gfxaccel.md](gfxaccel.md) how the graphics chip does the copying on Radeon Vega 8 and Intel Gen9.

## Limits

- One keyboard layout: English (US).
- Several monitors only on the NVIDIA cards named above.
- Accounts keep desktops apart, not files: every program runs with full rights ([accounts.md](accounts.md#limits)).
- The clipboard holds text only.
