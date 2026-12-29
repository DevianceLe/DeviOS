# Where is the microphone?

A computer's microphone can sit in three places: on the HD Audio codec (most desktops and many laptops), on a separate
audio coprocessor (many AMD laptops), or on USB (headsets, webcams, desk microphones). DeviOS records from the first and the
last. This page explains how to find out where yours is, how the HDA driver finds its inputs, and what is not supported.
The interface itself is in [sound-capture](sound-capture.md); volumes and the choice of input in [sound-control](sound-control.md).

Recording has been tried on few computers. Settings > Sound has a microphone test (it keeps at most 5 s in memory, plays them
once and wipes them).

## Finding it

```
cat /proc/hda          # reads only
```

It lists the codec's pins as the firmware describes them, the inputs the driver made of them with their route, and ends with
one line that starts with `microphone:`:

| Last line | Meaning |
|---|---|
| `microphone: on the codec, analog pin 0x..` or `digital pin 0x..` | the HDA driver records from it |
| `microphone: not on the codec; AMD's audio coprocessor (ACP) is present and may have it` | the built-in microphone hangs on the ACP (PCI `1022:15e2`), which has no driver |
| `microphone: none found` | no built-in microphone on the codec; other inputs (jacks) may still be listed |

A USB microphone is not in `/proc/hda`; it shows up as an input in Settings > Sound and in `mixer devices` while it is
plugged in, and the log has its streaming settings (`snd-usb-audio: ... recording ...`).

## How the HDA driver finds inputs

- **Inputs are pins** that the firmware's configuration describes as a microphone or line in (built in, or a jack).
- For each one the driver takes the shortest path to an input converter that touches no widget of an output, so recording
  never changes what plays.
- **Looking changes nothing** in the chip. The pin and the converter are set up when a recording starts, and the pin is put
  back (no bias voltage) when it ends.
- A jack that can sense a plug says whether something is in it; the driver looks twice a second and follows it unless you
  chose an input by hand.
- Gain and boost come from the widgets' amplifier capabilities, in hundredths of a dB.

### Updates while running

The add-on can be replaced while sound plays. A running recording then ends on purpose (`-ENODEV`; open the device again),
playback goes on. The new instance takes over the codec's command ring where the old one left it, and the recording ring is
given back when the old instance goes. Going back to an older driver version starts it cold, with a short gap in the sound.

## Not supported

- **A headset microphone in a combined jack that the firmware does not describe.** Many laptops with a Realtek ALC255 (Dell
  among them) mark that pin (often 0x19) as "not connected", and the microphone also needs Realtek's own registers set for the
  plug type, as Linux does with its per-model fixups. Those registers are shared with the headphones, so the driver does not
  guess. If `/proc/hda` shows an input pin with `not connected`, this is the case.
- **AMD's audio coprocessor (ACP).** It is another PCI device with its own DMA and needs a driver of its own; none is written.
- **Digital microphones** are recorded only when they hang on the codec.
- USB microphones work through `snd-usb-audio` ([sound-capture](sound-capture.md)), not through the HDA driver.

## Files

| File | What it is |
|---|---|
| `../kernel/addons/sound/hda_cap.c` | finding inputs, the route, the capture stream, `/dev/snd/dvcap`, `/proc/hda` |
| `../kernel/addons/sound/hda.c` | the HDA driver it is part of: shared stream set-up, the saved state for a live update |
| `../kernel/addons/sound/uac_cap.c` | USB microphones, `/dev/snd/dvcap1` |
| `../kernel/sndcap.h` | the interface |
