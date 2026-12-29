# Recording: /dev/snd/dvcap

The sound drivers' half of recording. The HDA driver (`snd-hda`) records from the sound chip's inputs through
`/dev/snd/dvcap`; the USB audio driver (`snd-usb-audio`) offers a USB microphone through `/dev/snd/dvcap1` with the same
interface. Normally only `dv-sound` opens these devices: it shares one input among all programs that record, resamples,
serves ALSA's capture side to Linux programs and shows the microphone sign in the tray ([sound-control](sound-control.md)).
Read this page if you work on dv-sound or a driver, or want to know exactly when a microphone is live.

The header is `../kernel/sndcap.h`; the HDA side is `../kernel/addons/sound/hda_cap.c`, the USB side
`../kernel/addons/sound/uac_cap.c`. Where a computer's microphone sits is explained in [microphone](microphone.md).

## Rules

- **Nothing records unless a file has asked** with `SNDCAP_START`. `SNDCAP_STOP`, closing the file or the end of the process
  stop it at once. Stopped means: the stream is off, the ring is zeroed, the input's amplifiers are muted and the pin is as
  it was before (no bias voltage from DeviOS). The start and the end are logged with the process number, never any sound.
- **One file records at a time** (`-EBUSY` for another). dv-sound is that file. `SNDCAP_INFO` tells anyone whether something
  records and which process started it. A file that was inherited or passed on records until its last copy is closed.
- **Any program can open it.** The device's mode is 0600, but DeviOS runs every program with full rights and checks no file
  modes. What shows a recording is `SNDCAP_INFO` (`recording`, `pid`), so a sign on the screen should go by that and not
  only by dv-sound's own list of programs.
- **Muted means zeros:** `read()` gives silence, also for what is still in the ring, and what was captured while muted stays
  silent after unmuting. The converter is muted too where the chip can.
- **Playback is not touched:** recording uses another stream and other widgets. A route that would need a widget of an output
  is not taken.
- The device belongs to the add-on, not to the core (`/dev/snd/dvhw` stays the core's), so it comes and goes with the add-on.

## Calls

Sound comes as 48000 Hz, stereo, signed 16-bit, 4 bytes a frame. A mono microphone comes on both channels, or on the left
one, as the chip gives it.

| Call | What it does |
|---|---|
| `open("/dev/snd/dvcap")` | does not record. `-ENOENT`: no sound driver, or an older one. `-EMFILE`: more than 8 files |
| `SNDCAP_INFO` | `struct sndcap_info`: how many inputs, which is asked for, which is in use, recording or not and by whom, muted, `gen` |
| `SNDCAP_INPUT` | `struct sndcap_input` for one input (`index` in): kind, name, plugged or not, gain and boost with their ranges |
| `SNDCAP_SET` | `struct sndcap_set`: `SNDCAP_SELECT` (an input, or -1), `SNDCAP_GAIN`, `SNDCAP_BOOST` (hundredths of a dB), `SNDCAP_MUTE`. Works while recording and while not; `-EINVAL` for an input or a control that is not there |
| `SNDCAP_START` | record from now, for this file. Frame 0 is the first one after it. Twice: 0, it goes on |
| `read()` | whole frames, in order. Never blocks: `-EAGAIN` when there is nothing new, `-EINVAL` when this file does not record |
| `poll()` | `POLLIN`: this file records and frames are waiting, or it does not record and `gen` moved since its last `SNDCAP_INFO` |
| `SNDCAP_POS` | `struct sndcap_pos`: frames captured, the next to be read, frames lost, the time, `gen`, `stalled` |
| `SNDCAP_STOP` | stop |

- **Position and time:** `pos` is the frame the chip has safely written at `ns` (CLOCK_MONOTONIC). It stays behind the
  hardware's counter by the chip's FIFO, at least 32 frames. `next` to `pos` is what `read()` has waiting. The delay of a
  frame read at `ns` is `(pos - frame) / 48` ms.
- **Falling behind:** the ring holds 1.024 s. A reader that does not read for that long loses the oldest frames: `read()` goes
  on half a second behind `pos`, and `lost` grows by what was left out. What is read is never half-overwritten sound.
- **Which input:** `selected` -1 takes a jack with something in it, else the built-in microphone, else the first input. It
  follows the jack (looked at twice a second). A chosen input stays chosen. Changing it while recording goes on in the same
  stream.
- **News:** `gen` moves when a jack, the selection, a level, mute or the recording changes. A file that records sees it in
  `SNDCAP_POS`.
- **Levels** are in hundredths of a dB. They start at 0 dB and no boost, survive an update of the add-on (kept by pin), and are
  not saved: dv-sound keeps them by `nid` and sets them at its start.
- **An update of the add-on while recording:** `read()` answers `-ENODEV` and `poll()` gives `POLLHUP`. Open the device again
  and start again. Playback goes on without a gap.
- **`stalled`** is 1 when the chip has given nothing for 200 ms. Report it as "the microphone gives no sound"; do not wait.

## Example

```c
#include "sndcap.h"

int fd = open(SNDCAP_DEV, O_RDWR);
struct sndcap_set unmute = { SNDCAP_MUTE, 0, 0, 0 };
ioctl(fd, SNDCAP_SET, &unmute);
if (ioctl(fd, SNDCAP_START, 0) == 0) {
    int16_t f[960 * 2];                     /* 20 ms */
    struct pollfd p = { fd, POLLIN, 0 };
    while (wanted && poll(&p, 1, 1000) > 0) {
        int n = read(fd, f, sizeof f);      /* n / 4 frames */
        if (n == -1 && errno != EAGAIN) break;
        /* ... use n / 4 frames ... */
    }
    ioctl(fd, SNDCAP_STOP, 0);
}
close(fd);
```

## USB microphones

`snd-usb-audio` makes `/dev/snd/dvcap1`, with exactly this interface, while a USB device with a capture interface is plugged
in:

- one input for each capture interface (a headset may have "Mic" and a second one), with `nid` = `SNDCAP_USB_NID` (0x100) plus
  the USB interface number;
- no gain or boost of its own (dv-sound's volume for the input still works);
- the device's rate (48, 24, 16, 12 or 8 kHz) is brought to 48 kHz by repeating samples on a line; mono goes to both
  channels.

dv-sound (`../user/sound/cap.c`) lists the inputs of both devices, the chip's first, and follows the order of inputs in
Settings. When a program is set to an input on the other device ([sound-routes](sound-routes.md)), both devices record at
once, each its own input, and each program gets only its own device's sound.

## Limits

- The HDA driver records from inputs the firmware describes; a headset microphone the firmware leaves out is not guessed
  ([microphone](microphone.md)).
- Microphones on AMD's audio coprocessor (ACP), as in many AMD laptops, have no driver.
- One recording file per device; sharing is dv-sound's job.
