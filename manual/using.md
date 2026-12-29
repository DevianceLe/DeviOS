# Using DeviOS

This page is for both editions. Most of it is the same; where the full system on a real PC differs, it says so.

- [Starting](#starting)
- [The desktop](#the-desktop)
- [Start menu](#start-menu)
- [Taskbar](#taskbar)
- [Windows](#windows)
- [Keyboard shortcuts](#keyboard-shortcuts)
- [Files](#files)
- [Terminal](#terminal)
- [Browser](#browser)
- [Editor](#editor)
- [Changing settings](#changing-settings)
- [Notifications](#notifications)
- [Task Manager](#task-manager)
- [Software and updates](#software-and-updates)
- [Accounts](#accounts)
- [DeviBuilder](#devibuilder)
- [Compiling a program](#compiling-a-program)
- [Doom](#doom)
- [About DeviOS](#about-devios)
- [Shutting down and restarting](#shutting-down-and-restarting)
- [When something goes wrong](#when-something-goes-wrong)

## Starting

Open the [live page](https://deviancele.github.io/DeviOS/), or run it on your own computer
([how](emulator.md#the-local-server)). You need a current Chrome, Edge or Firefox, a keyboard and a mouse.

Click the screen once so that it gets your keys. The bar under the screen belongs to the web page, not to DeviOS. Its
**Full screen** button gives DeviOS the whole monitor. In a browser that supports it, full screen also passes keys to DeviOS
that the browser normally keeps, such as Ctrl+W.

**Nothing is saved.** Files, settings and saved games are in memory. They are gone when you close or reload the page, and
also when DeviOS restarts.

The page takes options in its address, for the screen size and the memory: see
[emulator.md](emulator.md#page-address-options).

### On a real PC

Build the image and try it in QEMU first ([building.md](building.md#the-full-system)); putting DeviOS on a drive is in
[installing.md](../os/docs/installing.md). **Make a backup first**: every way of installing it changes a drive's partition table.

- A 64-bit PC with 2 GB of memory or more (4 GB is better). No AVX is needed. It has run on a few desktop PCs and laptops so far;
  [hardware.md](../os/docs/hardware.md) says which drivers it has.
- The start shows a drop of light falling into dark water, then the desktop, with a startup sound. <kbd>F8</kbd> during the start opens
  [Recovery](#when-something-goes-wrong).
- Without accounts it starts straight into the desktop. With accounts and the sign-in screen switched on, you pick your account first
  ([Accounts](#accounts)).
- What you change is kept on the drive. A start from an image with `snapshot=on` in QEMU forgets it, as the web version does.

### Copy and paste

- **Into DeviOS:** Ctrl+Shift+V types the text from your computer's clipboard, up to 2000 characters, as if you typed it on a
  US keyboard. Other characters are skipped. A long text takes a few seconds.
- **Inside DeviOS:** apps share one clipboard. Ctrl+C, Ctrl+X and Ctrl+V work in text fields and in Editor. Terminal uses
  Ctrl+Shift+C and Shift+Insert.
- **Out of DeviOS:** not possible.

On a real PC the clipboard is the desktop's own: Ctrl+C and Ctrl+V in DeviOS's programs and in Linux programs alike, and Ctrl+Shift+C and
Ctrl+Shift+V in Terminal.

## The desktop

The icons on the left open the apps: click to select, double-click to open.

Right-click the empty desktop for a menu:

| Item | What it does |
|---|---|
| Open Files | Opens Files |
| Light theme / Dark theme | Switches the theme |
| About DeviOS | Opens the About window |

The small text at the top right shows the build, frames per second, processor and memory use, the time since the start, and
network traffic. You can [hide it](#changing-settings).

On a real PC the icons are Files, Terminal, the web browser, Editor, Settings and Software, and the menu also has **Widget gallery**.
Each account can have icons of its own, web pages among them.

## Start menu

Click the **D** button at the bottom left, or press the Super key (the Windows or Command key) alone. If your own computer keeps
that key for itself, use the button.

- Type to search the apps. Enter opens the selected one.
- **Pinned** has the most used apps, **All apps** has every app by category.
- The arrow keys, Page Up, Page Down, Home and End move. Esc closes the menu.
- At the bottom: **Restart** and **Shut down**.

On a real PC the bottom also has your picture and name (**Lock**, **Switch account**, **Sign out**, when there are accounts) and
**More ways to restart**, with **Restart into Recovery**. Beside the Start button is DeviBuilder's button.

## Taskbar

The middle shows the open windows. Click one to bring it to the front.

On the right:

| Button | Click |
|---|---|
| Network | Shows that there is a connection. A click does nothing here, because it opens Settings on a real PC |
| Volume | Opens the volume popup. Here it says that there is no sound device |
| Power plan | Power saver, Balanced or Performance. There is no real processor to slow down here |
| Clock | Shows the date (so does pointing at it) |

On a real PC the taskbar is three floating pieces along the bottom. The tray at the right has the network, temperature and fans, the
power plan, updates, the microphone while something records, the brightness (on screens DeviOS can dim), the volume (with each
program's volume, and the way to the Mixer) and the clock, whose click opens the list of past [notifications](#notifications). They do what they say: the network opens Settings, the volume changes the
sound, the power plan changes how fast the processor may run. A right click on the taskbar opens the [Task Manager](#task-manager).

## Windows

- Drag the title bar to move a window. Drag an edge or a corner to resize it.
- The buttons at the right of the title bar minimise, maximise and close. Some windows have a fixed size
  and no maximise button.
- Double-click the title bar to maximise, and again to go back.
- Right-click the title bar for a menu with the same actions.

On a real PC windows can also do this:

- **Docking:** drag a window to the left or right edge of a monitor for a half, to a corner for a quarter, to the top for the whole
  monitor. Hold Shift while dragging to leave it where it is.
- **Tiling:** Super+T puts each monitor's windows side by side; "Keep windows tiled" in the window menu keeps doing it.
- **Tabs:** drop a window on another window's title bar and they share one frame. Drag a tab out to make it a window again.
- A program that hangs is marked "Not answering"; one that crashes comes back in the same windows.

## Keyboard shortcuts

These work everywhere:

| Keys | What they do |
|---|---|
| Super | Start menu |
| Alt+Tab, Shift+Alt+Tab | Next, previous window. Esc cancels |
| Alt+F4 | Closes the window |
| Super+Up | Maximises the window, or restores it |
| Super+Down | Restores a maximised window, or minimises it |
| Ctrl+Alt+T | Opens Terminal |
| Ctrl+Alt+E | Opens Editor |
| Ctrl+Alt+Shift+T | Shows or hides the [rescue screen](#when-something-goes-wrong) |

In windows with buttons and fields:

| Keys | What they do |
|---|---|
| Tab, Shift+Tab | Next, previous field |
| Enter | The main button of a dialog |
| Esc | Closes a dialog or a menu |

Your own computer or browser may catch some of these first. Alt+Tab and Alt+F4 usually go to your own desktop. F11 always goes
to the browser.

More on a real PC:

| Keys | What they do |
|---|---|
| Super+Left, Super+Right | Docks the window to a half; again: back, or on to the next monitor |
| Super+Up, Super+Down | On to the quarters, the whole monitor, back, or minimise |
| Super+Shift+Left, Super+Shift+Right | Moves the window to the monitor beside |
| Super+T | Tiles the windows |
| Super+Page Up, Super+Page Down | The tab before or after |
| Super+L | Locks the screen (accounts with a password) |
| Ctrl+Shift+Esc | [Task Manager](#task-manager) |
| Ctrl+Alt+S | Settings |
| Print Screen | A screenshot of the desktop; with Shift one monitor, with Alt the window in use. They go to `~/Pictures/Screenshots/` |
| F1 | Compiles `/hello.c` with DeviOS's own compiler, runs it and says how it went |
| F8 during the start | Recovery |

## Files

Files shows one folder at a time. The sidebar has shortcuts:

| Shortcut | Folder |
|---|---|
| Home | `/home/user` |
| Computer | `/` |
| Temporary | `/tmp` |
| Trash | `/home/user/.trash` |

If you make a folder `/pictures` or `/usr/share/wallpapers`, new Files windows show it here too.

| Action | Menu | Keys |
|---|---|---|
| Open | File | Enter, or double-click |
| New folder | File | Ctrl+Shift+N |
| Rename | File | F2 |
| Move to trash | File | Delete |
| Close | File | Ctrl+W |
| Back, Forward | Go | Alt+Left, Alt+Right |
| Up | Go | Alt+Up, Backspace |
| Home | Go | Alt+Home |
| Refresh | Go | F5 |

- You can type a path into the field at the top.
- Delete inside the trash deletes for good.
- Files whose names start with a dot are not shown. Use `ls -a` in Terminal.
- Files opens a file with the app for its ending: text files and source code in Editor, `.html` in Browser.

On a real PC Files has two views (Details and Icons, with small pictures of images), picks several items with Ctrl or Shift, copies
any size of file in the background, and shows pinned folders and the drives under `/media` in the sidebar. Ctrl+F finds by name,
Ctrl+H shows hidden files, Alt+Enter shows an item's properties.

## Terminal

Terminal runs the shell. Type `help` for the list of commands and `man NAME` for one of them.
[terminal.md](terminal.md) has the full reference.

| Action | How |
|---|---|
| Copy | Drag over the text. Double-click takes a word, triple-click a line. Also Ctrl+Shift+C |
| Paste | Shift+Insert, or the middle mouse button |
| Scroll back | Mouse wheel, Shift+Page Up, Shift+Page Down, Shift+Home, Shift+End |
| Menu | Right-click: Copy, Paste, Clear scrollback, Reset |
| Close | `exit`, or Ctrl+D on an empty line |

Terminal keeps the last 2000 lines. It can run one command instead of the shell, for example
`dv-term -e man ls`. There are no tabs: open a second window instead.

Terminal's own Ctrl+Shift+V does not see DeviOS's clipboard in this edition, because the web page takes those keys first.

On a real PC Terminal has tabs, speaks xterm's 256 colours, and its shell is GNU bash when the package `base-shell` is installed (DeviOS's
own `dvsh` otherwise). Ctrl+Shift+C and Ctrl+Shift+V copy and paste.

## Browser

Browser shows web pages. It has its own HTML and CSS engine. **It is in the web version only.** On a real PC, install Google Chrome or
Firefox in Software ([apps.md](../os/docs/apps.md)); Settings > Programs > Default browser picks the one that opens web links.

| Action | Keys |
|---|---|
| Address bar | Ctrl+L, F6 |
| Back | Alt+Left, Backspace |
| Forward | Alt+Right, Shift+Backspace |
| Home page | Alt+Home |
| Reload | F5, Ctrl+R |
| Stop | Esc |
| Scroll | Arrows, Space, Page Up, Page Down, Home, End |

### What it can reach

| Address | What it is |
|---|---|
| `about:home` | The start page |
| `devios.web` | A small site inside the web page that DeviOS runs in |
| `file:///etc/motd` | A file or folder on DeviOS's disk |
| `data:` addresses | Content inside the address itself |
| Real websites | Only when you run DeviOS [on your own computer](emulator.md#the-local-server) |

On the live page most websites can't be reached. The bar under the screen then says so. The reason is in
[emulator.md](emulator.md#the-network-inside-the-page).

### What it supports

| Part | Supported |
|---|---|
| Network | HTTP/1.1 and HTTPS (TLS 1.2 and 1.3), gzip and deflate, up to 5 redirects |
| HTML | Text, headings, lists, links, tables with merged cells, images, floats |
| CSS | See below. Up to 16 style sheets of 2 MiB each |
| Pictures | PNG, JPEG, GIF, BMP, up to 8 MiB each |
| Page size | Up to 16 MiB |

Not supported: JavaScript, cookies, sending forms, video, sound, tabs and downloads. Forms are drawn, but you can't
use them. At most 4 Browser windows can be open. Back goes through up to 64 pages.

CSS details, from [css.c](../system/user/browser/css.c):

- **Selectors:** type, `*`, class, id, attributes; descendant, child and sibling; `:link`, `:first-child`, `:last-child`,
  `:nth-child`, `:root`, `:empty`, `:not`.
- **At-rules:** `@media` (`screen`, width, orientation, `prefers-color-scheme`, which is always light) and `@layer`.
- **Units:** `px`, `em`, `rem`, `%`, `pt`, `ex`, `ch`, `vw`, `vh`, `cm`, `mm`, `in`, `pc`.
- **Colours:** names, `#hex`, `rgb()`, `rgba()`, `hsl()`, `hsla()`, `light-dark()` (takes the first).
- **Properties:** `background`, `background-color`, `border` and its parts, `border-collapse`, `border-spacing`, `box-sizing`,
  `clear`, `color`, `content`, `display`, `flex-direction`, `float`, `font` and its parts, `height`, `line-height`, `list-style`
  and its parts, `margin`, `mask`, `mask-image`, `max-width`, `min-width`, `overflow`, `padding`, `position`, `text-align`,
  `text-decoration`, `text-indent`, `vertical-align`, `visibility`, `white-space`, `width`.

## Editor

Editor opens text files up to 16 MiB.

| Menu | Actions |
|---|---|
| File | New Ctrl+N, Open Ctrl+O, Save Ctrl+S, Save As Ctrl+Shift+S, Close Ctrl+W |
| Edit | Undo Ctrl+Z, Redo Ctrl+Y, Cut Ctrl+X, Copy Ctrl+C, Paste Ctrl+V, Select All Ctrl+A |
| Search | Find Ctrl+F, Find Next F3, Replace All Ctrl+H, Go to Line Ctrl+G |

- Ctrl+Left and Ctrl+Right move by a word. Ctrl+Backspace and Ctrl+Delete delete a word.
- Tab stops are 4 columns.
- When you close a changed file, Editor asks: Save, Don't save or Cancel.
- `edit FILE` in Terminal opens a file. `textview FILE` opens it read-only: Space goes a page down, Esc closes, and the
  **Edit** button starts editing.

Your browser may take Ctrl+N and Ctrl+W for itself. Use the menus then, or full screen.

## Changing settings

**On a real PC** the Settings app is the control panel of the whole system: appearance (theme, accent colour, wallpaper, display size),
displays, sound, network, power and fans, mouse and keyboard, date and time, accounts, programs, updates, storage, devices, recovery,
a developer page and About. Its search box finds every row. Ctrl+Alt+S opens it. Every setting and the file behind it is listed in
[settings-list.md](../os/docs/settings-list.md).

**Fans and temperatures:** the taskbar shows the processor's temperature, and Settings > Power chooses how the fans run (automatic, quiet,
normal, maximum, or a level you set) on the computers whose fans DeviOS knows. Automatic leaves them to the BIOS. `sensors` in Terminal
shows what was found ([fans.md](../os/docs/fans.md)).

**The web version** has no Settings app. Right-click the desktop to switch between the light and the dark theme. The rest is done in
Terminal, by writing one line to `/proc/devctl`:

| Setting | Command |
|---|---|
| Time zone | `echo "tz Europe/Berlin" > /proc/devctl` |
| 24-hour clock | `echo "hour12 0" > /proc/devctl` (`1` for AM and PM) |
| Text at the top right | `echo "stats 0" > /proc/devctl` hides it, `1` shows it |

The time zone starts as New York. The clock itself comes from your computer. There are more
[words for `/proc/devctl`](programs.md#proc-and-sys).

**Internet Time** sets the clock from a time server. It is off at first. `internet-time install` switches it on, and
`internet-time remove` off again. In the browser your computer's clock is already the source, so you don't need it.

## Notifications

Notifications slide in at the lower right, above the taskbar, and go by themselves. On a real PC they have a level (information, warning
or error), may stay until you close them, and may have up to two buttons; event sounds go with them. **A click on the clock** opens the
list of the last 50 (Clear empties it). Programs, scripts and `dv-notify` in Terminal can send them ([terminal.md](terminal.md#commands-of-the-full-system)).

## Task Manager

On a real PC. Open it with Ctrl+Shift+Esc, a right click on the taskbar, or Start > System > Task Manager.

| Page | What it shows |
|---|---|
| Programs | Every program with its processor share, memory and threads; its processes and windows unfold under it. **End task** closes its windows; a program that is still there after five seconds gets a question first |
| Performance | The last five minutes: the processor and each core, memory, swap, the network, the graphics chip, temperatures and fans, and each drive |
| Starts by itself | The programs that open with the desktop, each with a switch |
| Services | What the kernel keeps running in the background |

Parts of DeviOS (the compositor, the taskbar, the session manager) end only after a plain warning of what stops. More in
[task-manager.md](../os/docs/task-manager.md).

## Software and updates

On a real PC. **Software** has three pages: **Updates** says what is new and installs it, **Programs** installs and removes DeviOS's own
packages and Alpine Linux's programs (Firefox and Telegram among them), and **History** lists every update and can go back to an earlier
build. In Terminal: `devios-update`, `pkg` and `apk` ([terminal.md](terminal.md#commands-of-the-full-system)).

There is no update server behind DeviOS: it updates from a feed that you run yourself ([update-contract.md](../os/docs/update-contract.md)).
Most updates need no restart: a changed program restarts by itself and its windows come back. A new kernel needs one; it comes when nobody
has touched the computer for two minutes, after a minute's notice, or it is only offered (Settings > Updates). More in
[updater.md](../os/docs/updater.md).

## Accounts

On a real PC. A computer that never had accounts has one, `user`, without a password, and starts straight into the desktop.
**Settings > Accounts** adds accounts, each with its own desktop, look, display size and picture, makes one an administrator, sets
passwords, and switches the sign-in screen and the lock on. Super+L locks. Several accounts can be signed in at once.

Accounts keep desktops apart, not files: every program runs with full rights, except the apps that DeviBuilder makes. More in
[accounts.md](../os/docs/accounts.md).

## DeviBuilder

On a real PC. Say what you want in plain words, and DeviBuilder makes the app: your own language model writes the code, DeviOS's own
compiler builds it, and the app runs behind a fence, away from your files. It needs a model on a server of yours
(`/etc/devios/chat.conf`); without one it does nothing.

- Anything that changes the computer asks first, in a window of its own: only a mouse click on that card says yes.
- **Several sessions side by side:** up to eight talks work at once, each on its own project. **New session** opens another; the row
  over the talk shows which one works, which waits for your click, and which is done.
- It also helps with the computer (*What is slowing my computer down?*) and compiles things for you (*compile ~/src/hello.c and run it*).

With pictures, and what it asks before it does things: [devibuilder.md](../os/docs/devibuilder.md).

## Compiling a program

On a real PC, `dv-build` in Terminal compiles a file or a folder: C, C++, a Makefile, CMake, Meson, configure, Go, Rust, Python or Node. It
picks the compilers that work, and when a tool is missing it names the command that installs it.

```sh
dv-build hello.c --run       # compile one file and run it
dv-build ~/src/project       # a folder with a Makefile, CMakeLists.txt, meson.build ...
pkg install dev-gnu          # gcc, g++, cmake, ninja, meson and the autotools, if you want them
```

More in [programs.md](programs.md#compiling-on-devios) and [compile-on-devios.md](../os/docs/compile-on-devios.md).

## Doom

In the web version only. Double-click **Doom**. It is the shareware episode. The page loads it as a separate file, `doom.bin`; with `?doom=0` in the address
it is left out.

**In the menus**, point and click. A right click goes back.

**In the game:**

| Control | What it does |
|---|---|
| Up, Down, W, S | Walk |
| A, D | Step sideways |
| Mouse sideways, Left, Right | Turn |
| Left mouse button, Ctrl | Fire |
| Right mouse button, Space, E | Open doors, use switches |
| Shift | Run |
| 1 to 7 | Choose a weapon |
| Tab | Map |
| Esc | Opens the menu and gives the mouse back |

- The game takes the mouse while you play. Esc gives it back.
- The game stands still while another window is in front.
- Ctrl+W closes the browser tab. The page asks first while the game has the mouse. In full screen the browser may pass the
  keys to DeviOS instead.
- There is no sound.
- Saved games are in `~/.doom`, so they are gone when the page closes.

From Terminal you can start it with Doom's own options, for example `dv-doom -warp 1 3 -skill 4`.

## About DeviOS

Shows the version, the processor, the memory and the time since the start. Esc closes it.

## Shutting down and restarting

Use the start menu. In Terminal, `poweroff` shuts down. There is no command to restart, except on the
[rescue screen](#when-something-goes-wrong) when its shell can't start.

- **Shut down** saves the open apps' state, ends the programs and switches the emulated PC off. The page then says "DeviOS is
  switched off." and shows a **Start again** button.
- **Restart** starts again from the original disk. Your files are gone.

On a real PC:

- **Restart** and **Shut down** ask first while another account is signed in. `poweroff` and `reboot` work in Terminal.
- `devios-restart` restarts after a countdown: a notification shows the last minute, with **Restart now** and **Wait 10 minutes**.
  `devios-restart --cancel` stops it.
- There is no sleep yet.

## When something goes wrong

**The rescue screen.** Ctrl+Alt+Shift+T shows a plain text screen with the last lines of the kernel log and a shell. The same keys go
back. It comes by itself when the desktop doesn't start. Shift+Page Up and Shift+Page Down scroll.

**The panic screen.** If the kernel itself fails, it shows what happened and restarts after 30 seconds. See
[kernel.md](kernel.md#the-panic-screen).

**"Memory is low".** Close an app. Each open window needs a few megabytes. You can also give DeviOS more memory with `?ram=1024`.

**A key does nothing.** Click the screen first. If it still does nothing, your browser or your computer uses that key itself.

On a real PC there is more:

- **A program does not answer:** Ctrl+Shift+Esc opens the [Task Manager](#task-manager), which ends it.
- **Recovery** comes when a start goes wrong three times, or with F8 during the start, or from Start > More ways to restart. It can go
  back to the previous version, make a safe start, check and repair DeviOS's files, check the drive, undo DeviBuilder's changes to DeviOS,
  reset settings, say what went wrong, and open a Terminal ([recovery.md](../os/docs/recovery.md)).
- **The rescue screen** (Ctrl+Alt+Shift+T) is the same as in the web version.
- **No network, no sound, no picture:** [hardware.md](../os/docs/hardware.md) has a section for each, and `dmesg` says what each driver found.
