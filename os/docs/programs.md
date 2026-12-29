# DeviOS's own programs

DeviOS comes with programs of its own, written for it and drawn with its own toolkit. This guide lists each one that ships in
the full system: what it does and how to open it. Programs from elsewhere (Firefox, Google Chrome, Signal, Discord and the
others) are in [apps.md](apps.md) and [linux-programs.md](linux-programs.md).

**Opening a program.** Click Start (or press <kbd>Super</kbd> alone), then pick it from the pinned ones or from **All apps**,
which groups programs as System, Accessories, Internet, Development, Settings and Other. Or start typing its name in the Start
menu. In the Terminal, `app launch ID` opens a program by its id ([session.md](session.md)).

**Installed or not.** Most programs are installed with DeviOS. A few come only when you ask for them in Software (or with
`pkg install NAME`); the tables say which. Software can remove the ones that are not required.

## Installed with DeviOS

| Program | Start menu | Package |
|---|---|---|
| [Files](#files) | System | `app-files` |
| [Terminal](#terminal) | System | `app-terminal` (required) |
| [Editor](#editor) | Accessories | `app-editor` |
| [Settings](#settings) | Settings | `app-settings` |
| [Software](#software) | System | `app-software` (required) |
| [Task Manager](#task-manager) | System | `app-tasks` |
| [Disk Usage](#disk-usage) | System | `app-diskuse` |
| [Image Viewer](#image-viewer) | Accessories | `app-viewer` |
| [Screenshot](#screenshot) | Accessories | `app-screenshot` |
| [Camera](#camera) | Other | `app-camera` |
| [Mixer](#mixer) | Settings | `pkg-sound` |
| [Solitaire](#solitaire) | Other | `app-solitaire` |
| [About DeviOS](#about-devios) | System | `app-about` |
| [Widget Gallery](#widget-gallery) | Development | `app-gallery` |
| [DeviBuilder](#devibuilder) | Development, and its button beside Start | `app-devibuilder` |
| [Help chat](#help-chat) | Accessories | `app-devibuilder` |

### Files

Browses the drive's files and folders. Two views: **Details** (name, size, type, date; a click on a heading sorts) and
**Icons**, with small pictures of images. Pick several items with <kbd>Ctrl</kbd> or <kbd>Shift</kbd>; copy, cut and paste work
on any size of file, in the background; deleting moves to the Trash (`/home/user/.trash`), and only the Trash deletes for good,
after asking. The sidebar has your home and its usual folders, the computer, the Trash, folders you pin, and the drives under
`/media` ([desktop.md](desktop.md#storage-drives)). <kbd>Ctrl</kbd>+<kbd>F</kbd> finds by name, <kbd>Ctrl</kbd>+<kbd>L</kbd> types a
path, <kbd>Ctrl</kbd>+<kbd>H</kbd> shows hidden files, <kbd>Alt</kbd>+<kbd>Enter</kbd> shows an item's properties. A double click
opens a file with the program chosen for its kind ([settings-list.md](settings-list.md#etcdeviosopenwithconf-which-program-opens-a-kind-of-file)).
Source: [`user/files/`](../user/files/).

### Terminal

A Unix terminal with tabs. Its shell is GNU bash ([bash.md](bash.md)); if bash cannot start, DeviOS's own small shell `dvsh`
takes over and says so. `help` lists the commands and `man ls` explains one. It speaks xterm's 256 colours; a drag selects and
copies, <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>C</kbd> and <kbd>V</kbd> copy and paste, <kbd>Shift</kbd>+<kbd>PgUp</kbd> scrolls
back. <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>T</kbd> opens one from anywhere. **The Rescue Terminal**,
<kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>Shift</kbd>+<kbd>T</kbd>, is the kernel's own, for when the desktop does not answer. Source:
[`user/term/`](../user/term/).

### Editor

A plain-text editor: undo and redo, find and replace, go to line; a 1 MiB file opens at once. It is the text viewer too: a file
it cannot write opens read-only, with a note at the top, and Save makes a copy. Closing unsaved work asks first.
<kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>E</kbd> opens it from anywhere. `textview FILE` in the Terminal opens a file read-only on
purpose. Source: [`user/editor/editor.c`](../user/editor/editor.c).

### Settings

The control panel of the whole system: appearance, displays, sound, network, power, mouse and keyboard, date and time,
accounts, programs, updates, storage, devices, recovery, a developer page and About. The search box finds every row.
<kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>S</kbd> opens it from anywhere, `dv-settings PAGE` at a page. Every setting and the file behind
it is listed in [settings-list.md](settings-list.md). Source: [`user/settings/`](../user/settings/).

### Software

Updates, programs and their history in one window. **Updates** says what is new and installs it; **Programs** shows what is
installed and what the catalog has (DeviOS's own packages and Alpine Linux's), with Install and Remove; **History** lists every
update of this computer and goes back to an earlier build. It also checks DeviOS's own files and repairs them. The same program
runs the updates in the background and answers to the commands `devios-update`, `pkg` and `apk`. There is no update server
behind DeviOS: it updates from a feed you run yourself ([update-contract.md](update-contract.md), [updater.md](updater.md),
[packages.md](packages.md)). Source: [`user/software/`](../user/software/).

### Task Manager

What runs, how hard the computer works, which programs start by themselves, the services, and a way to end a program that
hangs. <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>Esc</kbd> or a right click on the taskbar opens it. More in
[task-manager.md](task-manager.md).

### Disk Usage

What takes the room on a drive, folder by folder, the largest first, like `ncdu` in a window; it can move what you pick to the
Trash. More in [disk-usage.md](disk-usage.md).

### Image Viewer

Shows BMP, PNG, JPEG, GIF and PPM pictures, fitted to the window. Files and the Screenshot app open pictures in it. Source:
[`user/about/apps.c`](../user/about/apps.c).

### Screenshot

Pictures of the whole desktop, one monitor, a window or an area, with a delay if you like, and a list of the ones you took to
open, crop or delete. <kbd>Print Screen</kbd> takes one without the app. More in [screenshots.md](screenshots.md).

### Camera

A live picture from a USB webcam (UVC), mirrored like a mirror (a box switches that off), with a choice of the camera's
resolutions and a frame rate readout. **Take photo** saves a JPEG in your Pictures folder, as
`photo-YYYYMMDD-HHMMSS.jpg`, with a click, a flash and a thumbnail. The camera's light goes off when the window is minimised or
closed. Source: [`user/camera/camera.c`](../user/camera/camera.c).

### Mixer

A strip for each output, input, program and the event sounds, each with a fader, mute and a moving level; outputs have a
balance, inputs a boost where the chip has one. A program's strip can send it to another output, or record from another input.
**Use** takes an output or input until something is plugged in or out. Keys: <kbd>Left</kbd>/<kbd>Right</kbd> pick a strip,
<kbd>Up</kbd>/<kbd>Down</kbd> change it by 5, <kbd>M</kbd> mutes, <kbd>R</kbd> puts every program back to 100 %. The volume in the
taskbar and Settings > Sound show the same. `mixer` in the Terminal does it from the command line
([sound-control.md](sound-control.md)). Source: [`user/dvmixer/dvmixer.c`](../user/dvmixer/dvmixer.c).

### Solitaire

Klondike patience, made to be easy to see and to play: big cards with big plain suit symbols, red and black far apart, and one
click per move (a card goes where it can go: home first, else onto another column). Cards can be dragged too. Undo goes back
as far as the game goes; when every card lies face up, "Put all cards home" finishes it. The game is kept after every move, so
a window closed by mistake comes back with the same cards. Source: [`user/solitaire/solitaire.c`](../user/solitaire/solitaire.c).

### About DeviOS

The build, the processors, the memory and the screen, in one small window. Settings > About has the same and the computer's
name. Source: [`user/about/apps.c`](../user/about/apps.c).

### Widget Gallery

Every widget of DeviOS's toolkit in one window (buttons, sliders, text fields, tabs, lists, menus and dialogs) in the current
look, to try out. It is the toolkit's test bench and a starting point for writing a program: `dv-gallery --bench N` measures how
fast the window draws. Source: [`user/gallery/ui_gallery.c`](../user/gallery/ui_gallery.c); the toolkit is in
[toolkit.md](toolkit.md).

### DeviBuilder

You write what app you want in plain words, your own language model writes the code, and DeviOS's own compiler builds it on the
same computer. Each new app runs behind [a fence](fence.md); everything that changes the computer needs your click. It needs a
language model on a server of yours (`/etc/devios/chat.conf`); without one it does nothing. Everything about it is in
[devibuilder.md](devibuilder.md).

### Help chat

A plain chat window for someone who is not technical: big text, your messages on the right, the answers on the left, a large
box with Send. It asks the same language model as DeviBuilder, in short, plain sentences, and it can change only a few things:
the volume, the brightness, the text size, an icon on your desktop for a web page or a program, and starting or closing a
program. Each change is asked for first, in a small window with one sentence, **Yes** and **No**. It never erases anything,
installs programs, or changes accounts or the system. An account can have it beside the Start button in place of DeviBuilder
([accounts.md](accounts.md#the-help-chat-instead-of-devibuilder)). The conversation stays in the account's home.

## On request

These are DeviOS's own too, but come only when you install them in Software:

| Program | Start menu | Package | What it is |
|---|---|---|---|
| [Virtual Machines](#virtual-machines) | System | `app-vm` | other systems in a window |
| [Windscribe (config files)](#windscribe-config-files) | Other | `app-windscribe` | a VPN with your WireGuard or OpenVPN files |
| [3D test](#3d-test) | System | `gl-test` | who draws 3D, and how fast |

### Virtual Machines

Runs another system in a window, from an image of its drive (qcow2, raw, vmdk, vdi, vhd, vhdx). QEMU itself comes from Alpine's
catalog the first time the program starts, and uses Intel VT-x or AMD-V through DeviOS's own KVM. A machine can keep what it
writes in a file of changes beside it, so the image itself is only read. A machine goes on running when the window closes;
`dv-vm list`, `dv-vm start NAME`, `dv-vm shutdown NAME` and `dv-vm poweroff NAME` work from the Terminal. When DeviOS shuts down,
it presses each machine's power button first and waits up to 90 seconds. More in [virtual-machines.md](virtual-machines.md) and
[kvm.md](kvm.md). Source: [`user/vm/`](../user/vm/).

### Windscribe (config files)

DeviOS's own window for a VPN: add the WireGuard or OpenVPN files that Windscribe's site makes for your account, pick one and
press Connect. A kill switch and "the local network too" are two ticks. WireGuard, OpenVPN and their tools come from Alpine's
catalog with it. (Windscribe's own app is a separate package, in [apps.md](apps.md).) More in [vpn.md](vpn.md). Source:
[`user/windscribe/`](../user/windscribe/).

### 3D test

Shows who draws 3D on this computer, the Radeon or the processor, whether the picture is right, and how fast. It is built only
by the Linux build (it is a dynamic musl program), so a build inside DeviOS leaves it out. More in [opengl.md](opengl.md).

## Parts of the system with a window

| Part | When you meet it |
|---|---|
| **The sign-in screen and the lock** (`dv-login`, package `pkg-login`) | at the start when you switch it on, on Lock, Switch account and Sign out ([accounts.md](accounts.md)) |
| **Recovery** (`dv-recovery`, package `pkg-recovery`) | <kbd>F8</kbd> during the start, Settings > Recovery, or by itself after a start that went wrong: go back to the build before, repair, start safely, reset settings ([recovery.md](recovery.md)) |
| **The installer** (`dv-install`, package `pkg-install`) | when you start from an install image ([installing.md](installing.md)) |
| **The desktop** (`dv-compositor`, `dv-shell`, `dv-session`) | always: windows, taskbar, Start menu and the session ([desktop.md](desktop.md), [session.md](session.md)) |

## In the Terminal

DeviOS's own commands beside the usual Unix ones ([unix-tools.md](unix-tools.md)):

| Command | What it does |
|---|---|
| `pkg`, `apk`, `devios-update` | packages and updates ([packages.md](packages.md), [updater.md](updater.md)) |
| `app`, `dv-open`, `xdg-open` | start programs, open files and addresses ([session.md](session.md)) |
| `dv-settings PAGE` | Settings at a page ([settings-list.md](settings-list.md)) |
| `mixer`, `play` | volumes and sounds ([sound-control.md](sound-control.md)) |
| `sensors` | temperatures and fans ([fans.md](fans.md)) |
| `powerplan` | the power plan |
| `storage` | the computer's other drives ([desktop.md](desktop.md#storage-drives)) |
| `dvsys machine-color` | this computer's colour ([machine-color.md](machine-color.md)) |
| `dv-screenshot --take ...` | a screenshot ([screenshots.md](screenshots.md)) |
| `appkit new`, `appkit build`, `appkit run` | make an app of your own ([appkit.md](appkit.md)) |
| `cc`, `c++` | DeviOS's own C and C++ compiler ([compiler.md](compiler.md), [devtools.md](devtools.md)) |
| `dvbt` | Bluetooth Low Energy, with the package `pkg-bluetooth` ([bluetooth.md](bluetooth.md)) |
