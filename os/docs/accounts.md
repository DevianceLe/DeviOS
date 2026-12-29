# Accounts, the sign-in screen and the lock

DeviOS can have several accounts, each with its own desktop, look, text size, picture and programs at sign-in. It has a
sign-in screen, a screen lock, several accounts signed in at once, and a Simple desktop for someone who uses a few things
and sees badly. This document is for people who set a computer up for more than one person, and for developers.

> **Accounts keep desktops apart, not files.** Every program runs with full rights and can read every home folder, except
> the apps DeviBuilder makes, which run behind [the fence](fence.md). The drive is not encrypted. See [Limits](#limits).

## Using it

A computer that never had accounts has one, `user`, with the home `/home/user`, no password, and no sign-in screen: it
starts straight into the desktop, as DeviOS always did.

**Settings > Accounts** does everything:

- **Your account:** who is signed in, your password ("Choose" or "Change"), "Sign in without a password", your display size,
  your picture.
- **Accounts on this computer** (administrators only): add an account, make it an administrator, its display size, its
  password choice, its picture, and its own desktop (below).
- **Sign-in screen:** which account signs in by itself at the start (or nobody, so the sign-in screen shows), which account
  is chosen when the screen shows, "Let several accounts be signed in at once", the sign-in screen's size, and "Lock the
  screen when unused".

An account that is not an administrator sees only its own picture and password, and no system pages in Settings.

**The Start menu:** your picture and name at its bottom open **Lock**, **Switch account** and **Sign out**. Restart and Shut
down ask first while another account is signed in.

### Passwords

| State | What it means |
|---|---|
| No password | one click on the account's picture (or <kbd>Enter</kbd>) signs it in |
| Chosen at next sign-in | the account's user chooses a password the first time, typed twice |
| Password set | the password is asked for |
| New password at next sign-in | after the old one, the user chooses a new one, typed twice |

Nobody types a password for another account. After five wrong tries the sign-in screen makes you wait 15 seconds, then 30,
60, 120 and at most 300. The lock after a time unused is only for accounts with a password; an account without one is never
locked by itself.

### Pictures

Each account has a round picture on the sign-in screen, in Switch account and Lock, in the Start menu and in Settings: one of
DeviOS's drawn pictures (horizon, peaks, waves, orbit, leaf, letter), or a photo. "Choose a photo..." takes the middle square
of a PNG or JPEG, at most 512 x 512, and keeps it as `/etc/devios/accounts.d/NAME.png`. "Use a drawn picture" removes the
photo from the computer. Left out, the account shows its first letter.

### Several accounts at once

With "Let several accounts be signed in at once" on, **Switch account** keeps your programs running behind the sign-in screen
(their windows hidden, no input). Signing in as another account starts or resumes that account's own session; coming back
needs your password. The sign-in screen marks the accounts that are signed in. **Sign out** ends only the current account's
programs. With the switch off, Switch account is the same as Sign out.

### Each account's desktop

Settings > Accounts > an account's **Change** sets, for that account alone:

- **Simple desktop** (below).
- **Lock the screen when unused**, its own time, or never.
- **Pointer size**, 100 to 300 %.
- **Home pictures** and desktop icons (below).

Each account's look (theme, accent, wallpaper; [machine-color.md](machine-color.md)) is its own, put in place at its
sign-in. Its web browser is chosen in Settings > Programs > Default browser ([settings-list.md](settings-list.md#default-browser)).

### The Simple desktop

For someone who uses a few things and sees badly. Switched on per account.

| Part | What changes |
|---|---|
| The desktop | It is **Home**: a large clock with the day and date, Text size (Smaller, Larger: the account's display size, kept), big labelled pictures that open with one click, and Help (four short pages in large print). The pictures are by default Internet, Email, Photos, Card games and Help; "Add a picture to Home" adds a web page, a program or the Help pages. |
| The taskbar | Start and Home with their words, each window as a big button with its name, the volume, the clock with the date. No network, sensors, power plan, update or DeviBuilder buttons, and no right-click menu. |
| The Start menu | The pictures first, everything else behind "More programs". The Terminal, DeviBuilder, the Task Manager and the system and development programs are not listed (typing still finds them). Sign out asks first. |
| Windows | A window that can be resized opens maximised; the title buttons are larger, and Close is red with its word. Technical notifications (updates, drivers, builds, memory, Wi-Fi faults) are only logged. |
| The pointer | 200 % unless the account chose another size, drawn by the compositor. |
| Settings | A short list: Appearance (text size, wallpaper), Sound, Display (brightness), Network, Accounts (the account's password). An administrator has "All settings" at its end. |
| Updates | No restart notice and no Software window for this account: a restart by itself waits for 01:00 to 05:00, or for an account without the Simple desktop on the screen. |

Closing unsaved work already asks (in the Editor), and Files moves to the trash.

### The Help chat instead of DeviBuilder

The [Help chat](programs.md#help-chat) is in every account's Start menu (Accessories). With `assistant=chat` in an account's
`desktop.conf`, DeviBuilder's button beside Start and its Start-menu entries are hidden for that account, and a **Help chat**
button stands there instead (after Home in the Simple desktop). Its conversations are kept in the account's home,
`~/.local/share/devios/helpchat/`.

### Example set-ups

- **Two people, each with a password:** a second account at 175 %, the sign-in screen at the start, several accounts at once.
- **A family computer** where one account starts at once and the others use Switch account: "Sign in by itself at start" set
  to that account, the same account chosen at start, several accounts at once. An account still marked "Chosen at next
  sign-in" is asked for its first password the first time the sign-in screen shows for it.
- **Nobody needs a password:** every account "No password"; Switch account is one click on the other picture.

## Files

| File | What it holds |
|---|---|
| `/etc/devios/accounts` | one line per account: `NAME:UID:ADMIN:HOME:SCALE:PASSWORD[:PICTURE]`, for example `sam:1001:no:/home/NAME:175:first:photo` (with the real name in the home). ADMIN `yes` or `no`; SCALE 100 to 200 in steps of 25; PASSWORD `none`, `first`, `set` or `renew`; PICTURE a drawn picture's name or `photo`. Names are `a-z`, `0-9`, `-`, `_`, starting with a letter, at most 31; at most 12 accounts. No file: the one account `user`. |
| `/etc/devios/accounts.d/NAME.png` | an account's photo (`.jpg` is read too) |
| `/etc/devios/login.conf` | the sign-in settings (below) |
| `/var/lib/dv-login/pw-UID`, `tries-UID` | an account's password (scrypt with N=16384, r=8, p tuned to about 0.3 s, a salt and a checksum) and its wrong tries |
| `/run/devios/account` | the account on the screen: `UID NAME HOME SCALE ADMIN` |
| `/run/devios/scale` | its display size, for example `175` |
| `/run/devios/sessions` | the uids signed in, the one on the screen first |
| `HOME/.config/devios/ui.conf`, `autostart.conf` | the account's look and its programs at sign-in |
| `HOME/.config/devios/desktop.conf` | the account's own desktop (below) |

**`/etc/devios/login.conf`**, `name=value` lines:

| Line | Meaning |
|---|---|
| `login.at_start=1` | the sign-in screen at the start (default off: the first account signs in by itself) |
| `login.auto=NAME` | this account signs in by itself at the start, with no screen; empty with `login.at_start=1`: nobody |
| `login.default=NAME` | the account already chosen when the sign-in screen shows (else the `auto` one, else the list) |
| `login.multi=1` | several accounts signed in at once |
| `login.scale=PCT` | the sign-in screen's size; its "Larger text" button switches between 100 and 150 % |
| `login.idle_url=URL` | a web page the sign-in screen shows after 30 seconds without input |
| `lock_after_min=N` | lock after N minutes unused (accounts with a password only) |

**`HOME/.config/devios/desktop.conf`**, `key=value` lines ([`user/login/simple.h`](../user/login/simple.h)). No file: the
desktop as it always was.

| Line | Meaning |
|---|---|
| `simple=1` | the Simple desktop |
| `lock_after_min=N` | this account's lock time, 0 never (not there: `login.conf`'s) |
| `pointer=PCT` | its pointer size, 100 to 300 (not there: 200 in the Simple desktop, else the normal pointer) |
| `browser=ID,ID` | the program for web links (see [Default browser](settings-list.md#default-browser)) |
| `assistant=chat` | the Help chat in place of DeviBuilder |
| `tile=LABEL\|web\|ADDRESS`, `tile=LABEL\|app\|ID[\|WHAT]`, `tile=LABEL\|help\|` | the Home pictures, in order (`~` is the home) |
| `icon=LABEL\|app\|ID[\|WHAT]`, `icon=LABEL\|web\|ADDRESS[\|PICTURE]` | the usual desktop's icons, in order, in place of the default six; web ones open in the account's browser |

Without `simple=1` the other lines still count, so an account on the normal desktop can have a large pointer, no lock, its own
browser and its own icons:

```
icon=Files|app|files|~
icon=Chrome|app|chrome
icon=YouTube|web|https://www.youtube.com/|play
icon=Search|web|https://duckduckgo.com/|search
```

PICTURE is `play`, `search` or `globe`; left out, it comes from the address (a video site the play sign, a search page the
magnifier, else the globe).

## How it works

| Part | Its job |
|---|---|
| dv-compositor, [`user/comp/lock.c`](../user/comp/lock.c) | Decides: the sign-in screen, the lock, which account. It holds the typed password, checks it on a thread, counts wrong tries and stores a new password. While the screen is on, only its picture is composed and no program gets input. |
| dv-compositor, [`user/comp/comp_sess.c`](../user/comp/comp_sess.c) | The sessions: each window belongs to the session that was on the screen when its program connected or when it was opened. Another session's windows are hidden, never focused, and marked hidden in the taskbar's list. |
| `dv-login --screen` ([`user/login/dv_login.c`](../user/login/dv_login.c)) | Only draws: the computer's name, the clock, the accounts, the password field, Larger text, Restart, Shut down, and the idle web page. |
| dv-session | Starts each program with its account's `HOME`, `USER` and `DV_SCALE`; when an account leaves `/run/devios/sessions`, its programs end. The desktop itself (compositor, shell), the boot jobs and what the kernel started belong to no account and never end at a sign-out. Autostart and restoring the last session wait for the first sign-in. |
| dv-shell | The Start menu's Lock, Switch account and Sign out; each account's programs at its first sign-in. |
| Settings > Accounts ([`user/settings/pg_accounts.c`](../user/settings/pg_accounts.c)) | Accounts, administrators, sizes, pictures, passwords, the sign-in settings. |
| `/dev/dvlock` (the Linux layer, optional) | Sends keys to the lock alone, so that no shortcut reaches anything behind it. |

**Commands:** `dv-login --lock`, `dv-login --signout`, `dv-login --switch`. The compositor's socket `/run/dv-lock` takes
`lock`, `signout`, `switch` and `reload`. There is no request that opens the desktop.

**Names.** With an accounts file, dv-compositor writes the accounts into `/etc/passwd` and `/etc/group` (group `wheel` the
administrators, `users` everyone) at each start, sign-in and reload, and Settings does after each change. The Terminal passes
on `HOME` and `USER`, and `id` takes its name from `USER`. Without the file everything stays `user`.

**The look.** An account's `ui.conf` is put in place at its sign-in and sent to the kernel's desktop add-on, which keeps the
look and gives it to every compositor that starts.

**The sign-in screen's look** is always the violet dusk, whatever the computer's or the account's look: a night sky over the
boot screen's horizon and grid, with soft veils of light that drift and small motes that rise
([`user/login/login_bg.c`](../user/login/login_bg.c), at most 30 frames a second, only what moved is drawn again). The sky
stands still while the idle web page shows and while the screen is off. A dot and a band beside the computer's name are in
the [computer's colour](machine-color.md).

**Icons in the account's colours.** The pictures of an account's icons and Home tiles are drawn by dv-shell in the style of
DeviOS's icon set ([`user/shell/sh_icons.c`](../user/shell/sh_icons.c), the shapes of
[`tools/mkicons.py`](../tools/mkicons.py)) in the account's accent. Everything dv-shell draws follows the accent: the Start
button, the tray, the built-in icons and DeviOS's own app pictures. The icon set is drawn in teal; with another accent the
toolkit turns its teal family to the accent's hue when the icons are loaded (`ui_icons_accent` in
[`lib/ui/ui_gfx.c`](../lib/ui/ui_gfx.c)). Other programs' pictures stay as their makers drew them. Chrome's entry is shown
with the globe: no picture of Google's is loaded.

**Privacy in the log.** Log lines say "account N" (its place in the file), never a name, a password, a web address or a photo's
file name.

A computer's own files (accounts, `login.conf`, the homes, the photos) are made on that computer. No release carries them.

## Limits

- **One user id.** The Linux layer answers uid 0 to every program and `chown` changes nothing, so all files belong to uid 0,
  and "administrator" only decides which Settings pages an account sees. Real per-program user ids would need a uid and gid
  per process in the Linux layer (set by dv-session before `exec`, inherited by `fork`), `chown` through the core's file
  layer and ext4, new files created with the process's uid, permission checks in the file calls, and setuid for the
  system's own helpers.
- A program of a hidden session that starts a new process which connects to the display gets the session on the screen.
- A compositor restart forgets which window was whose: all go to the session on the screen.
- The look and the autostart list are files swapped at sign-in, not read from the home by each program.
- The drive is not encrypted, and anyone who can start Recovery can change the files.
