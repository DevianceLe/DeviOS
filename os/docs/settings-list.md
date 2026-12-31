# Every setting and where it lives

This is the list of DeviOS's settings: for each one, the Settings page that changes it and the file or command behind it. Read
it when you want to set something from the Terminal or a script, copy a set-up to another computer, or find out why something
behaves as it does.

Settings is `dv-settings` ([`user/settings/`](../user/settings/)). Most settings files are plain `KEY=VALUE` lines in
`/etc/devios/`, `#` starts a comment. Settings changes only its own line and writes a new file over the old one, so lines you
added stay. Nothing needs a restart unless the table says so. Names of networks, passwords and the computer's name never go to
the log.

## Opening a page

```bash
dv-settings PAGE          # appearance, display, displays, sound, network, power, input, time, accounts,
                          # programs, updates, storage, devices, recovery, developer, about
dv-settings PAGE:ROW      # a row of it, for example programs:5 (Default browser)
```

Plain words work too (`wifi`, `battery`, `keyboard`), and the search box in Settings finds every row by its words. Pages that
packages bring are opened by their file's name (below).

An account that is not an administrator sees only the pages that are its own. An account with the
[Simple desktop](accounts.md#the-simple-desktop) sees a short list (Appearance, Sound, Display, Network, Accounts), and an
administrator has "All settings" at its end.

## The pages

### Appearance

| Setting | Where it lives |
|---|---|
| Display size: 100, 125, 150, 175, 200 % | the account's SCALE in `/etc/devios/accounts`, and `/run/devios/scale` for the running session; on a computer without accounts `/etc/devios/scale`. See [desktop.md](desktop.md#display-size) |
| Theme: Dark or Light | `ui.conf` `theme=dusk` or `theme=lilac`. Linux programs (Firefox, Chrome, Discord) take it when they start again |
| Accent colour: This computer, Teal, Orchid, Rose, Amber, Sky, Mint, Purple | `ui.conf` `accent=#RRGGBB`, `accent.machine=1` for "This computer" ([machine-color.md](machine-color.md)) |
| Animations | `ui.conf` `animations=0\|1`; on the kernel command line `ui.noanim` switches them off |
| Wallpaper | `ui.conf` `wallpaper=PATH` (empty: the built-in picture). Wallpapers are in `/usr/share/wallpapers/` |
| Temperature and fans in the taskbar | `/etc/devios/sensors.conf` `show=0\|1` |
| Every taskbar shows all windows (several monitors) | `/etc/devios/taskbar.conf` `windows=all` (dv-shell; [multi-monitor.md](multi-monitor.md)) |
| Build and load in the corner of the desktop | `/etc/devios/desktop.conf` `stats=0\|1` |

`ui.conf` is `/etc/devios/ui.conf`; with accounts, each account's copy in `~/.config/devios/ui.conf` is put there at its sign-in.

### Display

| Setting | Where it lives |
|---|---|
| Brightness (laptops and screens DeviOS can dim) | `/proc/devctl backlight`; each power plan keeps its own |
| Resolution | shown only: the start sets it (one monitor), or Settings > Displays |
| Dim the screen after, Switch the screen off after | `/etc/devios/power.conf` `dim.PLAN=` and `off.PLAN=`, seconds without use, 0 never, for each power plan (`saver`, `balanced`, `performance`) |
| Graphics card: "Draw with the graphics card", each card's state | `/etc/devios/gl.conf`, through `gpu use auto\|software`, `/proc/gpu/N` (`gpuinfo gl` with an older amdgpu.ko; [gpu-unified.md](gpu-unified.md)); counts for programs opened afterwards |

### Displays

Several monitors on the NVIDIA cards that support it: "Use multiple monitors", the arrangement, the main screen, each
monitor's resolution, refresh rate and on/off. `/etc/devios/nvidia-heads.on`, `/etc/devios/outputs.conf`. All of it is in
[multi-monitor.md](multi-monitor.md).

### Sound

The page speaks to the sound service (`dv-sound`) through `/dev/snd/dvhw`; the service keeps the state in
`/etc/devios/sound.conf` ([sound-control.md](sound-control.md)).

| Setting | What it does |
|---|---|
| For each output and input: Volume (Loudness), Mute, Balance, Boost | one device's level; Boost makes a quiet microphone louder |
| Test | a short sound on an output, or a level bar for a microphone (nothing is kept) |
| Never use it by itself | the device is used only as the default, or when nothing else is connected |
| Forget it | a device that is not connected counts as new when plugged in again |
| Switch to a new device when it is plugged in | a device seen for the first time becomes the default |
| Back to the order | ends a "use now": the first connected device in the order plays |
| Programs: each one's volume, Plays on, Records from | per program; the Mixer (`dv-mixer`) shows the same in a window that can stay open |
| Every program to 100 % | none muted, balance in the middle |
| Sounds for events, Their volume | messages, errors, a stick plugged in; `mixer events` in the Terminal |
| Sound when the desktop appears | the startup sound ([boot-intro.md](boot-intro.md#the-startup-sound)); `sound.startup=0` on the command line too |

### Network

| Setting | Where it lives |
|---|---|
| Wi-Fi on or off, Join saved networks when the computer starts | `/proc/wifi`, `/etc/devios/wifi.conf` (mode 0600, kept by `dv-wifi`) |
| Networks in range: join, password; Saved, not in range: forget | `/etc/devios/wifi.conf` |
| In use | shown: the connection that has the default route; a cable is used before Wi-Fi when both work |
| Each cable: link, why it does not work | shown, from `/proc/netwhy` |
| Address: Automatic or Fixed, the address, router, name servers | `/etc/devios/network.conf` (below) |
| Computer name | `/etc/hostname` (also on the About page): letters, digits and `-`, at most 63. `dv-netd` tells the router, `uname -n` tells programs |

**`/etc/devios/network.conf`** (read by `dv-netd`): `eth0.addr=192.0.2.20/24`, `eth0.gw=192.0.2.1`,
`eth0.dns=192.0.2.1,9.9.9.9`. Without `addr` the address comes from DHCP; `dns` alone replaces only the name servers. `dv-netd`
sees a change within a second. While `/tmp/network.trial` exists it counts instead; `dv-netd` removes it after 15 seconds and
goes back, even when Settings has gone. "Keep" writes `network.conf`.

### Power

| Setting | Where it lives |
|---|---|
| Power plan: Power saver, Balanced, Performance | `/proc/powerplan`, `/etc/devios/power.conf` (kept by `dv-power`) |
| Fan: automatic, quiet, normal, max, manual, and the speed in manual | `/proc/sensors`, `/etc/devios/sensors.conf` `fan=`; `sensors fan MODE` in the Terminal ([fans.md](fans.md)) |
| Speeds, Control | shown: each fan's speed, and whether DeviOS or the board runs them |
| Power button | shown: it always shuts down cleanly, after closing the programs |

### Mouse and keyboard

| Setting | Where it lives |
|---|---|
| Main button | `/etc/devios/mouse.conf` `swap=1`: the right button selects (read by `dv-compositor`) |
| The page follows the fingers | `/etc/devios/mouse.conf` `reverse=1`: scrolling the other way round |
| A held key repeats after, and then this often | `/proc/devctl repeat`, kept in `/etc/devios/input.conf` |
| Layout | shown only: English (US) is the only one DeviOS has |
| Keyboard light, Goes off without typing after | `/proc/sensors` (laptops with a keyboard light) |

### Date and time

| Setting | Where it lives |
|---|---|
| Set the clock from the network | `/etc/devios/clock.conf` `ntpsync=0` leaves the clock alone; `ntp=SERVER` another time server |
| Set date and time (when not from the network) | `/proc/devctl time` |
| 24-hour clock | `/etc/devios/clock.conf`, through `/proc/devctl` (kept by `dv-netd`) |
| Time zone | `/etc/devios/clock.conf`; summer time comes and goes by itself. A new computer starts in New York's zone |

### Accounts

Your password, picture and display size; the accounts of the computer, administrators, each account's own desktop; the
sign-in screen. `/etc/devios/accounts`, `/etc/devios/login.conf`, each account's `~/.config/devios/desktop.conf`. All of it is
in [accounts.md](accounts.md).

### Programs

| Setting | Where it lives |
|---|---|
| Default browser | the account's `~/.config/devios/desktop.conf` `browser=` (below) |
| Installed: each program with its size, Remove | the package manager (`pkg`, and `apk` for Alpine's packages; [packages.md](packages.md)) |
| More programs | opens Software |
| Start by themselves | `/etc/devios/autostart.conf` (below) |
| Open files with | `/etc/devios/openwith.conf` (below) |

### Updates

| Setting | Where it lives |
|---|---|
| By themselves | `/etc/devios/update.conf` `auto=1\|0` |
| Pause (a day, a week), Go on | `/etc/devios/update.conf` `pause=UNIX-TIME`; `devios-update --pause day\|week\|off` |
| Restart by itself | `/etc/devios/update.conf` `restart=auto`: when an update needs it, nobody uses the computer and nothing is busy; `restart=offer`: it waits until you say so |
| Restart apps right away after an update | on by default: an updated program starts again at once, with its windows (one with unsaved work waits until it is saved). `/etc/devios/update.conf` `apps=wait`: updated programs take their new version when they next start |
| DeviOS's files: Check, Repair | `devios-update`, in Software |
| Open Software, History | Software's window: what is new, the way back to an earlier build |

There is no update server behind DeviOS: `url=` in `update.conf` names your own feed ([update-contract.md](update-contract.md),
[updater.md](updater.md)).

### Storage

| Setting | Where it lives |
|---|---|
| Drives, What takes the room | shown: how full each drive is; your files, DeviOS and programs, the build before, used-up downloads, logs. [Disk Usage](disk-usage.md) shows it folder by folder |
| Remove downloads that are used up | empties `/var/cache/dvpkg` and `/var/cache/devios-update` |
| Windows drives (NTFS): changes allowed, per drive | `/etc/devios/ntfs-write`, one line per volume serial; off until you allow it. An EFI system partition is never writable |
| Other drives in this computer: Mount at start, per volume | `/etc/devios/storage.conf` `nomount UUID`; `storage at-start UUID on\|off` |
| Use this drive for storage | `storage make 'MODEL\|SERIAL' LABEL`: erases the whole drive after showing what is on it and asking for its model or ERASE; one ext4 volume, mounted at `/media/LABEL` at every start. See [desktop.md](desktop.md#storage-drives) |

### Devices, Recovery, Developer, About

| Page | What it has |
|---|---|
| Devices | shown: every PCI and USB device with the add-on that drives it (`/sys/bus/pci/devices`, `/proc/modules`), and the add-ons in use |
| Printers | printers set up and found on the network, Add by address, Make default, Remove, Test page, each printer's state, ink or toner and queue: `/etc/devios/printers.conf` through `dv-print` (package print, [printing.md](printing.md)); administrators only |
| Recovery | Go back to the build before (Software's History); Start safely once (without the graphics, sound and Wi-Fi add-ons and without autostart); Start Recovery (`/var/lib/devios/recovery/want`, [recovery.md](recovery.md)); this start's state; Undo all DeviBuilder changes to DeviOS, Take the last undo back ([devibuilder.md](devibuilder.md)). <kbd>F8</kbd> during the start opens Recovery too |
| Developer | the build and the core's interface; the start line as the core got it (`/proc/cmdline`) and `/etc/devios/cmdline`; How much is logged (until the next start; for good `loglevel=` in `/etc/devios/cmdline`); the last warnings and errors. `dmesg` shows the whole log, `dmesg -w` follows it |
| About | the computer's name (Change), processor, memory, screen, storage, how long it has run, DeviOS's version |

### Pages that packages bring

A package can install `/usr/share/settings/ID.page`, and Settings shows it as a page of its own; when the package goes, the page
goes. **DeviBuilder** brings one, with its Full mode, running outside the fence, and undoing its changes
([devibuilder.md](devibuilder.md)).

The format, for your own packages:

```
Name=Example
Words=more words for the search
Note=One sentence at the top of the page.
[row]
Type=text
Label=Server
File=/etc/devios/example.conf
Key=host
After=/usr/bin/example reload
```

- `Type=` is `head`, `switch`, `choice`, `text`, `button` or `state`. All but `head` and `button` have `File=` and `Key=`;
  `Default=` is shown while the file has no such line.
- `switch`: `On=` and `Off=` (default 1 and 0). `choice`: `Options=One;Two` and `Values=1;2`. `text`: `Private=true` shows only
  that a value is set.
- `button`: `Button=` its words, `Run=` a program with its arguments (no shell). `state`: shows a value from a file of
  `KEY VALUE` or `KEY=VALUE` lines, for example in `/proc`.
- `After=` runs a program after a change, so that it counts at once. `Note=` in a row explains it.
- Up to 12 such pages with 24 rows each ([`user/settings/pg_ext.c`](../user/settings/pg_ext.c)).

## Files that Settings does not show

| File | What it does | More |
|---|---|---|
| `/etc/devios/cmdline` | settings for the kernel and the drivers, one line with spaces between them; from the next start on | [hardware.md](hardware.md) |
| `/etc/devios/chat.conf` | the language model the Help chat and DeviBuilder use: lines `host=`, `port=`, `model=` | [devibuilder.md](devibuilder.md) |
| `/etc/devios/machine-color` | this computer's colour; `dvsys machine-color` writes it | [machine-color.md](machine-color.md) |
| `/etc/devios/fonts.conf` | this computer's font list | [fonts.md](fonts.md) |
| `/etc/devios/nvidia-heads.off` | the NVIDIA card shows only the firmware's picture | [multi-monitor.md](multi-monitor.md) |
| `/etc/devios/intel.off` | Intel graphics go back to the firmware's picture | [intel-driver.md](intel-driver.md) |
| `/etc/devios/netmounts` | other computers' shares, mounted at the start | [netmount.md](netmount.md) |
| `/usr/share/devios/boot-jobs.d/` | what runs once at each start | [session.md](session.md) |

## `/etc/devios/autostart.conf`: programs that start by themselves

- One line for each program you decided about: `ID=on` or `ID=off`. ID is the name of its file in `/usr/share/applications`
  without `.desktop`. Empty lines and lines that start with `#` are skipped; the last line for an ID counts; an ID that is not
  installed is kept and does nothing.
- A program without a line does what its `.desktop` file says: `X-DeviOS-Autostart=true` starts it, nothing else does.
  Removing a line goes back to what the program's package wants.
- The taskbar reads the file once per start, shortly after the desktop is up. A change counts from the next start; it neither
  starts nor ends the program now. A taskbar that starts again later (after an update) starts again only the programs whose
  own `.desktop` file asks for it.
- Settings and the Task Manager both write it: each reads the file again, changes only its line, writes `autostart.conf.new`
  and renames it, so neither loses what the other wrote.
- Programs with `NoDisplay=true` are parts of the system and are not listed: the kernel and the session manager start them.

With accounts, each account has its own list in `~/.config/devios/autostart.conf`, put in place at its sign-in.

## `/etc/devios/openwith.conf`: which program opens a kind of file

Lines like `.txt=editor`: the ending, and the program's ID. It counts for every DeviOS program that opens a file (through the
toolkit), and for `dv-open` and `xdg-open` (from Linux programs too). An ID that is not installed is passed over. `.html` and
`.htm` with `web-browser`, or with no line at all, open in the account's default browser. Without a line, the first program
whose `.desktop` file takes the kind opens it.

## Default browser

Settings > Programs, the first card, lists the installed web browsers: programs whose `.desktop` file has `WebBrowser` in
`Categories`, or `x-scheme-handler/https` or `text/html` in `MimeType` (today Google Chrome and Firefox, when you install them;
[apps.md](apps.md)). The one in use says "Default", the others have "Make default". With none installed: "None installed: get
Chrome or Firefox in Software", with a button to Software.

Choosing one writes `browser=` in the `desktop.conf` of the account on the screen: the chosen one first, then the others the
line had, once each (`browser=chrome,firefox` and Firefox chosen gives `firefox,chrome`). It is that account's alone.

Everything follows one rule (`sd_browser` in [`user/login/simple.c`](../user/login/simple.c), and its copy `web_browser` in
[`kernel/ui_app.c`](../kernel/ui_app.c) for programs): the first browser of the list that is installed (`chrome` means any
program whose id contains `chrome`), then Chrome, then Firefox. It counts for:

- `dv-open` and `xdg-open` with a web address: Linux programs and the Terminal. With none installed, the notice "No web browser
  is installed: install Chrome or Firefox in Software";
- the desktop: Home's web pictures, an account's web icons, the browser among the default desktop icons;
- every DeviOS program that opens a web address or an `.html` file (Files, the Terminal's `open` ...).

A browser that is removed is passed over. With none, files go to the first program for their kind (the Editor), and web
addresses get the notice.
