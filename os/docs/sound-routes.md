# A program's own output and input

In DeviOS a program can be heard on an output of its own and record from an input of its own, beside the output and input
everything else uses. The usual example is a USB headset with two sides, such as the Logitech A50 with its "Game" and
"Voice" outputs: put a voice chat program on Voice and everything else on Game, and the headset's dial sets how loud the call
is against the rest. You choose this in DeviOS, per program, not in the program's own settings.

The devices themselves (their keys, the default, the order) are in [sound-control](sound-control.md). This page explains how a
program's own output plays *apart* and what can and cannot.

## Using it

- **The Mixer** (`dv-mixer`): each program's strip has **Out:** and **In:** buttons (O and I on the keyboard). They open a
  menu: "The output in use" (or input), then every output (input) there is. The button is lit when the program plays
  (records) apart, and outlined in yellow when its choice cannot be used now (see below).
- **Settings > Sound**, Programs: "Plays on" and "Records from". It is the same setting.
- **The command:**

  ```
  mixer app discord output "A50 Voice"
  mixer app discord input "A50 Mic"
  mixer app discord output default          # back to the output in use (also: auto)
  mixer app /usr/bin/someprogram output "A50 Voice"   # a program that has not played yet, by its file
  mixer list                                # each program's devices after it, and whether it plays apart
  ```

  An output or input is named by its key (`mixer devices` shows them, such as `usb.Logitech_A50_Voice`), its name, or a part
  of either that fits one device.
- **A stream's own pick:** a Linux program that opens an output's ALSA subdevice is heard on that output the same way,
  whatever its program is set to. Discord's own output setting works like this, through the sinks DeviOS offers it.
- **Kept** in `/etc/devios/mixer.conf` as `route OUT IN FILE` ("-": the one in use), by the devices' keys, with the program's
  volume; over restarts. A route to a device that is not plugged in is kept and used again when it is back.

## What can play apart

- **Outputs:** another output of a USB device (its Voice while Game is in use, or the other way round). `sound.ko` gives such
  an output a ring of its own (a *side ring*) while it is not the one in use, and `snd-usb-audio` plays it instead of
  silence. The HD Audio chip's outputs (speaker, headphones, line out) play only as the one in use: the chip has one stream.
  A route to one of them is kept, and the program plays on the output in use meanwhile (the yellow outline;
  `cannot play apart now` in `mixer list`; `SCTLF_ELSEWHERE` in the list).
- **Inputs:** an input on another device than the input in use (the chip's line in or microphone while a USB microphone is in
  use, or the other way round). Each device records one input at a time: the default's when a program records the default
  there, else the first program's. A program set to another input of a device that already records something else hears what
  that device records.
- **The event sounds** always play on the output in use.

## How it works

- **sound.ko** (`../kernel/addons/sound/sound.c`; `HWIO_SIDE` and `HWIO_SIDES` in `../kernel/devsnd.h`): a side ring per driver
  slot, mapped by dv-sound at `SNDHW_SIDE_OFF(ring_frames, slot)`, with its own clock from its driver's position, and zeroed
  behind the device as the main ring is. A driver plays one only when its extras say `side` (`../kernel/addons/sound/snddev.h`;
  the older, shorter struct is still accepted). A side stops when the mixer's file closes, when its driver goes (unplugged,
  the add-on crashed), or when it becomes the one in use.
- **snd-usb-audio** (`../kernel/addons/sound/uac.c`): an output that is not the active one reads its side ring if it has one,
  else sends silence.
- **dv-sound** (`../user/sound/dv_sound.c`): one mix per output (index 0 the main ring, 1 + k slot k's side), each with its own
  time, lead, volume, mute and balance (the output's own, from `ctl.c`). A stream goes to its program's output when that
  output plays apart, else to the main ring. When a route changes or a side stops, the stream moves and goes on from the very
  next frame; a program's own frame numbers do not jump. A side nobody is routed to any more plays out what was mixed for it
  (5 ms), then stops.
- **ctl.c** (`../user/sound/ctl.c`): the routes (the devices' keys of each program's output and input), `SCTLIO_ROUTE`,
  `SCTL_APP_OUT` and `SCTL_APP_IN` (`../user/include/sndctl.h`), `mixer.conf`, and which slot an output plays apart on. A stream
  that picked an output itself (`alsa.c`, by its subdevice) is routed by that output before its program's.
- **cap.c** (`../user/sound/cap.c`): both devices record at once when a program needs the other one; each stream gets the sound
  of the device it records from.
- **Discord** plays and records through the ALSA card as the program `dv-discord`, so its program's devices apply; a device
  chosen in Discord's own settings wins for that stream.

### Older parts

- A `sound.ko` without side rings: everything plays on the output in use (logged once).
- A dv-sound without routes: `SCTLIO_ROUTE` answers `-ENOTTY`, the Mixer shows no Out and In buttons, and `mixer` says to
  update `pkg-sound`. The rest is in [sound-control](sound-control.md), "Older and newer peers".

## Limits

- Only outputs of USB devices can play apart; the HD Audio chip's outputs cannot.
- One input per device at a time.
- Tried with stand-ins for the kernel and the devices; on real headsets very little.
