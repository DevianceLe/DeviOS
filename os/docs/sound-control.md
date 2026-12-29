# Sound control: volumes, devices and defaults

Everything in DeviOS that shows or sets a volume talks to one device, `/dev/snd/dvctl`, which the sound service `dv-sound`
serves: the tray's popup, the Mixer (`dv-mixer`), Settings > Sound, the Task Manager and the `mixer` command. This page
explains what you can set (each output, each input, each program), how DeviOS picks the device that plays or records, the
startup sound, and USB headsets and speakers. Programmers find the interface here too; its header with the whole client is
`../user/include/sndctl.h` (it needs only libdvsys).

How a program plays on an output of its own is in [sound-routes](sound-routes.md); recording is in
[sound-capture](sound-capture.md).

## What there is

The list has four kinds of items. Each has an id, a name and an icon, a volume from 0 to 100, mute, and flags.

| Kind | Items | Also |
|---|---|---|
| output | what the sound chip has (speaker, headphones, line out), and every USB output, named as the device calls itself | balance; in use; the default; plugged in or not; remembered but not connected (`SCTLF_GONE`, listed only with `SCTL_LIST_ALL`) |
| input | the chip's inputs (built-in microphone, headset jack, line in; `/dev/snd/dvcap`), every USB microphone (`/dev/snd/dvcap1`) | boost; the same marks |
| program | one for each program that has sound open, or had in the last 30 s; all its processes and streams are one item | plays now, records now, only records (`SCTLF_ONLYREC`: its volume changes nothing, so show no slider), its process number |
| events | the event sounds, one item, always there | |

- **A program is its file** (`/proc/PID/exe`): all of Firefox is `/usr/lib/firefox/firefox`. Java and Python programs go by the
  installed app that started them, else by `java` or `python`. Name and icon come from the app's file in
  `/usr/share/applications`.
- **Volumes multiply:** what you hear is program × output, each on the same curve, (v/100)³. A program at 100 % is
  unchanged.
- **Each device keeps its own** volume, mute and balance (outputs) or boost (inputs), also while it is unplugged. The volume
  keys and the tray's slider move the output in use.
- **Kept** in `/etc/devios/mixer.conf`, 1.5 s after the last change: programs that are not at 100 % or have a device of their
  own (the 64 used last), the devices in their order, the events. Programs are kept by their file, so their settings
  survive a restart of the program or of the computer. `/etc/devios/sound.conf` still holds the volume in use for the
  kernel, and the switches for event sounds and the startup sound.

## Devices and defaults

The model is in `../user/sound/devs.c`; `ctl.c` (outputs) and `cap.c` (inputs) feed it.

- **A device's key stays the same:** the chip's outputs are `speaker`, `headphones` and `line`; its inputs `in<pin>`
  (`in19`); a USB device is `usb.` plus its name (`usb.Logitech_A50_Game`; two of the same name: `...#2`). So a headset is
  the same device after a replug or a restart, whatever port it gets. The id is a hash of kind and key.
- **Each direction has an order of preference;** the first is the default. What plays (or records) is the first device
  present, skipping those marked "never by itself" unless that one is the default. The default unplugged: the next one
  plays; plugged in again, it is used again. "Use now" (`SCTL_USE`, `mixer output NAME use`) holds until that device goes or
  the default changes, and is not kept.
- **A new device does not take over**, unless "Switch to new devices when plugged in" is on (it is by default): then a device
  seen for the first time goes to the top. Once seen, it is remembered and keeps its place.
- **The chip's jack** still switches between speaker and headphones by itself while the chip is what plays.
- **Programs** may have an output and an input of their own: Settings' "Plays on" and "Records from", the Mixer's Out and In
  buttons and `mixer app` all set the same thing ([sound-routes](sound-routes.md)).

### Settings > Sound

Output and Input, each device with its state (default, in use, not connected), Default, and More (its settings, use it now,
move up or down, forget). A device's card has volume, mute, balance or boost, Test (an output plays a sound; an input shows
its level for 30 s while it records) and "never by itself". Below: "Switch to new devices" and "Back to the order", then
Programs with "Plays on" and "Records from", and the startup sound. The tray's chips make an output the default.

### On the command line

```
mixer list                                   every item; a program's devices after it
mixer devices                                both orders, also devices not connected
mixer default output NAME                    make it the default (also: default input NAME)
mixer output NAME use|up|down|forget|test    use now, move, forget, play a test sound
mixer output NAME never on|off               never by itself
mixer output auto                            back to the order
mixer output speaker balance -20
mixer input NAME boost 1
mixer app firefox volume 40
mixer app NAME output DEVICE|default         a program's own output (also: input)
mixer switchnew on|off
mixer levels
mixer sounds volume 50                       the event sounds
mixer startup on|off                         the startup sound
mixer reset                                  every program and the events to 100 %, unmuted
```

NAME is the key, the name, or a part of either that fits one device. A program that has not played yet goes by its file:
`mixer app /usr/bin/someprogram output "A50 Voice"`. Without arguments `mixer` prints the status.

### ALSA and Linux programs

Linux programs play and record through DeviOS's ALSA card (`/dev/snd/pcmC0D0p` and `c`):

- Subdevice 0 is the default and follows it. Subdevice N is the Nth present device in the order; `SNDRV_CTL_IOCTL_PCM_INFO`
  gives its key as `id` and its friendly name as `name` and `subname` (subdevice 0's reserved bytes hold the default's key).
- `PCM_PREFER_SUBDEVICE` on `controlC0`, then opening the PCM in the same process, records from that device or plays on it
  (apart where it can, else on the output in use). It wins over the program's own devices.
- **Discord** (`../user/discord/dc_pulse.c`, its small PulseAudio-compatible server): every output is a sink
  `devios-out.<key>`, every input a source `devios-in.<key>`, described by its name. The server's defaults are the system's;
  `@DEFAULT_SINK@`, `@DEFAULT_SOURCE@` and the plain `devios-out` and `devios-in` follow them. A stream that asks for a device
  opens its subdevice. Devices that come or go and a new default reach subscribers within a second. Setting the defaults or
  the devices' volumes from inside Discord is refused ("access denied").

## The interface

1. `fd = sctl_open()`. `-ENODEV` or `-ENOENT`: dv-sound is not running (it is restarted within seconds) or is older; try
   again a second later and show "no sound" meanwhile.
2. `sctl_get_state`, `sctl_get_items`. Then `poll(fd)`: `POLLIN` means something changed since this file's last `STATE`, so
   read both again. `POLLERR` or `POLLHUP`: dv-sound went away; close and open again.
3. `sctl_put(fd, id, WHAT, value)`:

   | WHAT | Value |
   |---|---|
   | `SCTL_VOLUME` | 0 to 100 |
   | `SCTL_MUTE` | 0, 1, or -1 for the other |
   | `SCTL_BALANCE` | -100 to 100 |
   | `SCTL_BOOST` | 0 to 100 |
   | `SCTL_SELECT` | makes the device the default, kept; id 0: back to the order, value `SCTL_OUTPUT` or `SCTL_INPUT` |
   | `SCTL_USE` | use it now, not kept |
   | `SCTL_ORDER` | -1 one up, 1 one down |
   | `SCTL_NOAUTO` | 1: never used by itself while another device is connected |
   | `SCTL_FORGET` | forget a device that is not connected |
   | `SCTL_TEST` | an output plays a short sound |
   | `SCTL_SWITCHNEW` | id 0; 1: a new device becomes the default |
   | `SCTL_APP_OUT`, `SCTL_APP_IN` | on a program: a device's id, 0 the default |
   | `SCTL_RESET` | id 0: every program and the events to 100 %, unmuted, balance in the middle |

   While a slider is dragged, send at most about 25 changes a second. Each change is a 2 ms ramp: no clicks, no gaps.
4. **Meters:** `SCTLIO_LEVELS`, 20 to 30 times a second while they are on screen, never otherwise. Peaks are after the
   program's volume and mute; for an output after its own. Silent items are left out. `sctl_meter()` turns a peak into
   0..100. When nobody asks, nothing is measured. **Asking for levels never starts a recording:** an input has a level only
   while a program records from it.

An item that is gone answers `-ENOENT`: read the list again. An id is made of kind and key, so it stays the same after
dv-sound restarts. In the list, a program's `balance` and `boost` fields carry the ids of its own output and input
(`sctl_app_out()`, `sctl_app_in()`); `SCTLF_ROUTED` says it has one, `SCTLF_APART` marks a device used apart, and
`SCTLF_ELSEWHERE` a program whose output cannot play apart now.

### Older and newer peers

Packages update one at a time, so each side copes with the other's age. dv-sound, `mixer` and dv-mixer are one package
(`pkg-sound`) and always of one age; other clients may not be.

- The interface is ABI 2 (`SCTL_ABI`). The flags and calls keep their numbers across versions: `SCTLF_APART` 0x200,
  `SCTLF_ROUTED` 0x400, `SCTLIO_ROUTE` (nr 6), then `SCTLF_DEFAULT` 0x800, `SCTLF_GONE` 0x1000, `SCTLF_NOAUTO` 0x2000,
  `SCTLF_NOW` 0x4000, `SCTLF_ELSEWHERE` 0x8000, `SCTLIO_INLEVEL` nr 7. No client reads an older dv-sound's bit as another.
- **A newer client, an older dv-sound (ABI 1):** Settings shows what is connected, with "Use" and without default, order or
  program devices; ABI 2's calls answer `-EINVAL`. Before routes existed, `SCTLIO_ROUTE` answers `-ENOTTY`.
- **An older client, a newer dv-sound:** ABI 1's calls work as before; `SCTL_SELECT` now makes the default. `SCTLIO_ROUTE`
  takes and gives keys of up to 15 characters; a longer USB key goes as `#` and its id in hex (`sctl_dev_ref()`,
  `sctl_dev_is()`).

### mixer.conf

`switchnew 1`; `dev out|in RANK NOAUTO KNOWN VOL MUTED BAL BOOST KEY NAME` for each device; `route OUT IN PROGRAM` for a
program's own devices ("-": the one in use). An older dv-sound ignores the `dev` lines and keeps its own `out KEY ...`,
`in NID ...` and `last ...` lines, which are still written for it.

## Privacy

- `recording` in `STATE` counts the programs that record now, and `SCTLF_RECORDS` marks them. The tray shows a microphone
  while it is not 0.
- Recorded sound never goes through this device, and no level or sound is logged. The log has a program's file name only.
- "Test the microphone" (`SCTLIO_MICTEST`) keeps at most 5 s in dv-sound's memory, plays them once and wipes them; closing
  the file stops and wipes at once.

## The startup sound

DeviOS plays a short sound when the desktop appears, on by default.

- **When:** with the desktop's arrival, the boot screen's last act ([boot-intro](boot-intro.md)), as the taskbar slides up.
  The sound chip and dv-sound are not reliably up before that.
- **How:** the kernel's boot intro posts `SOUND_EV_BOOT` once the sound chip is up; it waits in the kernel's queue (6 s at
  most) and only arms dv-sound (`boot.wav` loaded). The cue comes from dv-shell (`../user/shell/sh_arrive.c`), or from the
  sign-in screen as its panel rises. It carries how late it is (`SND_EV_LATE` in `../kernel/devsnd.h`), and dv-sound skips
  that much of the swell (at most 0.4 s), so the drops still land with the icons.
- **Fallbacks:** no cue 2.5 s after the intro ended: it plays then. No intro, or one long gone: at once. A cue with nothing
  armed: at once. Once per start; later cues are ignored.
- **Off:** Settings > Sound, "Sound when the desktop appears"; `mixer startup off`; `startup=0` in `sound.conf`; or
  `sound.startup=0` in `/etc/devios/cmdline`. Mute, "Sounds for events" and the event sounds' volume apply as to every event
  sound.
- **The sound** is made by `../tools/mksounds.py`: a swell while the bar rises, a water drop as each of six icons lands, and a
  warm chord when the desktop is there, rung out within 4 s. About -15.5 LUFS, peaks at most -3 dBFS.

## USB headsets and speakers (snd-usb-audio)

The add-on `snd-usb-audio` (`../kernel/addons/sound/uac.c`, package `mod-snd-usb-audio`, installed by default) plays USB Audio
Class 1 and 2 devices at 48 kHz (16, 24 or 32 bits; mono, stereo or more). Its isochronous stream takes each packet's frames
out of the same ring the HDA chip plays from, as the controller sends them (at full speed 48 frames a millisecond; an
asynchronous device's feedback sets the pace).

- **Several drivers at once.** `sound.ko` keeps up to four drivers attached (`../kernel/addons/sound/snddev.h`). One plays
  the mix; the others stop (snd-hda stops its stream) or send silence, or the programs routed to them
  ([sound-routes](sound-routes.md)). Which one plays follows the order above. `cat /dev/snd/dvdev` shows the pick and one
  line per driver.
- **Several outputs.** Every playback interface of a device is an output of its own, named by the device's strings, else
  "Voice" and "Game" for a headset known to have those two sides (the Logitech A50), else "output 2" and so on.
- **Its microphone** is `/dev/snd/dvcap1` ([sound-capture](sound-capture.md)).
- **The log** names each streaming setting at the start (`interface I setting S: playback|recording, ch, bits, rates,
  endpoint, terminal, strings`): the device's layout without `lsusb -v`. About 5 s after it starts streaming a line gives the
  packet counts. `lsusb -c` shows the counters of every isochronous stream.
- **Updates:** a driver that an older `sound.ko` attached is asked for its extras by name, so `snd-hda` and `sound.ko` may be
  reloaded in either order; `snd-usb-audio` loaded before a `sound.ko` that has the list waits silently and attaches once it
  is there.

### Not before the start has settled

A USB sound device found during the start is claimed and described at once, but streams nothing until the start has
settled: the HDA chip plays meanwhile. It starts once dv-session writes `/tmp/.dv-boot-settled` and usbcore's first pass is
done, which happens before the desktop appears unless a start-up job runs long ([session](session.md)). So a USB headset plays
with the desktop's arrival, never while other drivers are still bringing hardware up. A device plugged in later starts at
once.

### Settings

In `/etc/devios/cmdline`:

| Setting | What it does |
|---|---|
| `snd-usb-audio=0` | USB sound devices are left alone |
| `snd-usb-audio.start_s=N` | the latest start of a USB sound device found at boot, in seconds after the start (default 90; 0: at once) |
| `snd-hda.nvidia=1` | also drive an NVIDIA graphics card's HDMI sound function (left alone by default) |
| `sound.startup=0` | no startup sound |

## Files

| File | What it is |
|---|---|
| `../user/include/sndctl.h` | the interface and its client functions |
| `../user/sound/dv_sound.c` | dv-sound: the mixer, the rings, the event sounds, the startup sound |
| `../user/sound/ctl.c` | `/dev/snd/dvctl`: items, programs, routes, `mixer.conf` |
| `../user/sound/devs.c` | devices: keys, the order, the default, new devices |
| `../user/sound/cap.c` | inputs and recording for programs |
| `../user/sound/alsa.c` | the ALSA card for Linux programs |
| `../user/sound/mixer.c` | the `mixer` command |
| `../kernel/addons/sound/sound.c` | `sound.ko`: the main ring, the drivers' list, the event queue |
| `../kernel/addons/sound/hda.c` | the Intel HD Audio driver |
| `../kernel/addons/sound/uac.c`, `uac_desc.c` | USB Audio Class playback and descriptors |
