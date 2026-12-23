# Using DeviOS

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

### Copy and paste

- **Into DeviOS:** Ctrl+Shift+V types the text from your computer's clipboard, up to 2000 characters, as if you typed it on a
  US keyboard. Other characters are skipped. A long text arrives faster than DeviOS takes it, and part of it can get
  lost. Up to about 100 characters at a time is safe.
- **Inside DeviOS:** apps share one clipboard. Ctrl+C, Ctrl+X and Ctrl+V work in text fields and in Editor. Terminal uses
  Ctrl+Shift+C and Shift+Insert.
- **Out of DeviOS:** not possible.

## The desktop

The icons on the left open the apps: click to select, double-click to open.

Right-click the empty desktop for a menu:

| Item | What it does |
|---|---|
| Open Files | Opens Files |
| Light theme / Dark theme | Switches the theme |
| Widget gallery | Not in this edition: shows "not installed" |
| About DeviOS | Opens the About window |

The small text at the top right shows the build, frames per second, processor and memory use, the time since the start, and
network traffic. You can [hide it](#changing-settings).

## Start menu

Click the **D** button at the bottom left, or press the Super key (the Windows or Command key) alone. If your own computer keeps
that key for itself, use the button.

- Type to search the apps. Enter opens the selected one.
- **Pinned** has the most used apps, **All apps** has every app by category.
- The arrow keys, Page Up, Page Down, Home and End move. Esc closes the menu.
- At the bottom: **Restart**, **Shut down**, and an arrow that shows **Restart into Recovery**. Recovery is not available here,
  so that button only restarts.

## Taskbar

The middle shows the open windows. Click one to bring it to the front.

On the right:

| Button | Click |
|---|---|
| Network | Shows that there is a connection. A click does nothing here, because it opens Settings on a real PC |
| Volume | Opens the volume popup. Here it says that there is no sound device |
| Power plan | Power saver, Balanced or Performance. There is no real processor to slow down here |
| Clock | Shows the date (so does pointing at it) |

## Windows

- Drag the title bar to move a window. Drag an edge or a corner to resize it.
- The buttons at the right of the title bar minimise, maximise and close. Some windows have a fixed size
  and no maximise button.
- Double-click the title bar to maximise, and again to go back.
- Right-click the title bar for a menu with the same actions.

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

F1 starts a build of `/hello.c` with a C compiler. Neither is on this disk, so it only shows a "Build finished" message with an
error.

Your own computer or browser may catch some of these first. Alt+Tab and Alt+F4 usually go to your own desktop. F11 always goes
to the browser.

## Files

Files shows one folder at a time. The sidebar has shortcuts:

| Shortcut | Folder |
|---|---|
| Home | `/home/user` |
| Computer | `/` |
| Pictures | `/pictures` (not on this disk) |
| Wallpapers | `/usr/share/wallpapers` (not on this disk) |
| Temporary | `/tmp` |
| Trash | `/home/user/.trash` |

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

## Browser

Browser shows web pages. It has its own HTML and CSS engine.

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

This edition has no Settings app. Right-click the desktop to switch between the light and the dark theme. The rest is done in
Terminal, by writing one line to `/proc/devctl`:

| Setting | Command |
|---|---|
| Time zone | `echo "tz Europe/Berlin" > /proc/devctl` |
| 24-hour clock | `echo "hour12 0" > /proc/devctl` (`1` for AM and PM) |
| Text at the top right | `echo "stats 0" > /proc/devctl` hides it, `1` shows it |

The time zone starts as New York. The clock itself comes from your computer. There are more
[words for `/proc/devctl`](programs.md#proc-and-sys).

**Internet Time** sets the clock from a time server. It is not installed at first. `internet-time install` adds it, and
`internet-time remove` takes it away again. In the browser your computer's clock is already the source, so you don't need it.

## Doom

Double-click **Doom**. It is the shareware episode. The page loads it as a separate file, `doom.bin`; with `?doom=0` in the address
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

## When something goes wrong

**The rescue screen.** Ctrl+Alt+Shift+T shows a plain text screen with the last lines of the kernel log and a shell. The same keys go
back. It comes by itself when the desktop doesn't start. Shift+Page Up and Shift+Page Down scroll.

**The panic screen.** If the kernel itself fails, it shows what happened and restarts after 30 seconds. See
[kernel.md](kernel.md#the-panic-screen).

**"Memory is low".** Close an app. Each open window needs a few megabytes. You can also give DeviOS more memory with `?ram=1024`.

**Typed letters are missing.** You typed or pasted faster than DeviOS could take it. Paste shorter pieces.

**A key does nothing.** Click the screen first. If it still does nothing, your browser or your computer uses that key itself.
