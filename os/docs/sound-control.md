# Sound control: /dev/snd/dvctl

One interface for everything that shows or sets a volume: the tray's popup, the mixer (`dv-mixer`), Settings' Sound page, the Task
Manager, the `mixer` command. dv-sound serves it. Header with the whole client: `user/include/sndctl.h` (needs only libdvsys).

## What there is
`LIST` gives items in this order; each has an `id`, a name and an icon to show, volume 0-100, mute and flags.

| Kind | Items | Also |
|---|---|---|
| output | speaker, headphones, line out: what the sound chip has | balance; which is in use; chosen by hand or not; plugged or not |
| input | internal microphone, headset jack, line in (from the driver's `/dev/snd/dvcap`; none without it) | boost; the same marks |
| program | one for each program that has sound open, or had in the last 30 s. All of a program's processes and streams are one item | plays now, records now, has never played and only records (`SCTLF_ONLYREC`: its volume changes nothing, do not show a slider), process number |
| events | the event sounds, one item, always there | |

- **A program is its file** (`/proc/PID/exe`): all of Firefox is `/usr/lib/firefox/firefox`. Java and Python programs go by the installed app that started them (Prism Launcher for the
  game), else by java or python. Name and icon come from the app's file in `/usr/share/applications`.
- **Volumes multiply:** what is heard = program x output, each on the same curve ((v/100)^3). 100 % changes nothing in a program's sound.
- **Each output keeps its own volume, mute and balance.** Plugging headphones in brings back what they had last; a new output starts with the volume of the one before.
  The volume keys and the tray's slider move the output in use.
- **The jack switches by itself.** `SELECT` chooses an output or input by hand; that holds until something is plugged in or out.
- **Kept** in `/etc/devios/mixer.conf`, 1.5 s after the last change: programs that are not at 100 % (the 64 used last), the outputs, the inputs, the events. By the program's
  file, so also over a restart of the program or the computer. The old `/etc/devios/sound.conf` still holds the volume in use, for the kernel.

## How to use it
1. `fd = sctl_open()`. `-ENODEV` or `-ENOENT`: dv-sound is not running (it is restarted within seconds) or older than this: try again a second later, show "no sound" meanwhile.
2. `sctl_get_state`, `sctl_get_items`. Then `poll(fd)`: `POLLIN` means something changed since this file's last `STATE`: read both again. `POLLERR` or `POLLHUP`: dv-sound
   went; close and open again.
3. `sctl_put(fd, id, SCTL_VOLUME, 40)`, `SCTL_MUTE` (0, 1, or -1 for the other), `SCTL_BALANCE`, `SCTL_BOOST`, `SCTL_SELECT` (id 0: by itself again, `value` says
   SCTL_OUTPUT or SCTL_INPUT), `SCTL_RESET` (id 0). While a slider is dragged send at most about 25 a second. Each change is a ramp of 2 ms: no clicks, no gaps.
4. Meters: `SCTLIO_LEVELS`, 20 to 30 times a second while they are on the screen, never otherwise. Peaks after the program's volume and mute, for the output after its own.
   Items that are silent are left out. `sctl_meter()` makes 0..100 of a peak. Nobody asks: nothing is measured. **Asking for levels never starts a recording:**
   an input has a level only while a program records.

An item that is gone answers `-ENOENT`: read the list again. An id is made of kind and key, so it is the same after dv-sound was restarted.

## Privacy
- `recording` in `STATE` counts the programs that record now; `SCTLF_RECORDS` marks them. The tray shows a microphone while it is not 0.
- The recorded sound itself never goes through this device, and no level or sound is logged. The log has a program's file name only.
- "Test the microphone" (`SCTLIO_MICTEST`) keeps at most 5 s in dv-sound's memory, plays them once and wipes them; closing the file stops and wipes at once.

## On the command line
`mixer list`; `mixer levels`; `mixer app firefox volume 40`; `mixer app firefox mute on`; `mixer output headphones use`; `mixer output auto`; `mixer output speaker balance -20`;
`mixer input NAME use`; `mixer sounds volume 50`; `mixer reset`. Without arguments as before.
