# Recording: /dev/snd/dvcap

The driver's half of recording (add-on snd-hda, `kernel/addons/sound/hda_cap.c`). Header: `kernel/sndcap.h`. dv-sound (`user/sound/`) shares one input among several programs, resamples, serves ALSA and shows the sign in the tray.

**Why not /dev/snd/dvhw:** that device's code is `kernel/addons/sound/sound.c`, another add-on. This one therefore has its own device next to it. It comes and goes with the add-on.

## Rules
- Nothing records unless a file has asked with `SNDCAP_START`. `SNDCAP_STOP`, closing the file or the end of the process stop
  it at once. Stopped means: the stream is off, the ring is zeroed, the input's amplifiers are muted and the pin is as it was
  before (no bias voltage from us). The start and the end are in the log with the process number, never any sound.
- One file records at a time (`-EBUSY` for another). dv-sound is that file and shares the sound among the programs. `SNDCAP_INFO`
  tells anyone whether something records and which process (the one that called `SNDCAP_START`). A file that was inherited or
  passed on records until its last copy is closed.
- The device's mode is 0600, but DeviOS runs every program as root and checks no file modes: **any program can open it and record**. What shows it is `SNDCAP_INFO`
  (`recording`, `pid`), so the sign in the tray should go by that and not only by dv-sound's own list of programs.
- Muted means zeros: `read()` gives silence, also for what is still in the ring, and what was captured while muted stays silent
  after unmuting. The converter is muted too where the chip can.
- Playback is not touched: another stream, other widgets. A route that would need a widget of an output is not taken.

## Calls
Sound: 48000 Hz, stereo, signed 16-bit, 4 bytes a frame. A mono microphone comes on both channels or on the left one, as the chip gives it.

| Call | What |
|---|---|
| `open("/dev/snd/dvcap")` | does not record. `-ENOENT`: no sound driver, or an older one. `-EMFILE`: more than 8 files |
| `SNDCAP_INFO` | how many inputs, which is asked for, which is in use, recording or not and by whom, muted, `gen` |
| `SNDCAP_INPUT` | one input (`index` in): kind, name, plugged or not, gain and boost with their ranges |
| `SNDCAP_SET` | `SELECT` input or -1, `GAIN`, `BOOST` (input, hundredths of a dB), `MUTE`. Works while recording and while not; `-EINVAL` for an input that is not there, or a control it does not have |
| `SNDCAP_START` | record from now, for this file. Frame 0 is the first one after it. Twice: 0, goes on |
| `read()` | whole frames, in order. Never blocks: `-EAGAIN` when there is nothing new. `-EINVAL` when this file does not record |
| `poll()` | `POLLIN`: this file records and there are frames; or it does not record and `gen` moved since its last `SNDCAP_INFO` |
| `SNDCAP_POS` | frames captured, the next to be read, frames lost, the time, `gen` |
| `SNDCAP_STOP` | stop |

- **Position and time:** `pos` is the frame the chip has safely written at `ns` (CLOCK_MONOTONIC): it stays behind the hardware's counter by
  the chip's FIFO (at least 32 frames). `next` .. `pos` is what `read()` has waiting. The delay of a sound that is
  read at `ns` is `(pos - frame) / 48` ms.
- **Falling behind:** the ring holds 1.024 s. Who does not read for that long loses the oldest frames: `read()` goes on half a second behind `pos`, and
  `lost` grows by what was left out. What is read is never overwritten sound.
- **Which input:** `selected` -1 takes a jack with something in it, else the built-in microphone, else the first. It follows the jack
  (looked at twice a second). A chosen input stays chosen. Changing it while recording goes on in the same stream.
- **News:** `gen` moves when a jack, the selection, a level, mute or the recording changes. A file that records sees it in `SNDCAP_POS`.
- **Levels:** hundredths of a dB. They start at 0 dB and no boost, are kept by pin over an update of the add-on, and are not
  saved: dv-sound keeps them (by `nid`) and sets them at its start.
- **An update of the add-on while recording:** `read()` answers `-ENODEV` and poll `POLLHUP`: open the device again and start again. Playback
  goes on without a gap.
- **`stalled`:** 1 when the chip has given nothing for 200 ms. Report it as "the microphone gives no sound", do not wait.

## Example
```c
int fd = open(SNDCAP_DEV, O_RDWR);
struct sndcap_set mute = { SNDCAP_MUTE, 0, 0, 0 };
ioctl(fd, SNDCAP_SET, &mute);
if (ioctl(fd, SNDCAP_START, 0) == 0) {
    int16_t f[960 * 2];                     /* 20 ms */
    struct pollfd p = { fd, POLLIN, 0 };
    while (wanted && poll(&p, 1, 1000) > 0) {
        int n = read(fd, f, sizeof f);      /* n / 4 frames */
        if (n == -1 && errno != EAGAIN) break;
        ...
    }
    ioctl(fd, SNDCAP_STOP, 0);
}
close(fd);
```

## Where is a machine's microphone?
`cat /proc/hda` (reads only; a file of the add-on). It lists the codec's pins as the firmware describes them, the inputs the
driver made of them with their route, and ends with one line that starts with `microphone:`:
- `on the codec, analog pin 0x..` or `on the codec, digital pin 0x..`: this driver records from it.
- `not on the codec; AMD's audio coprocessor ... is present`: the built-in microphone hangs on the ACP. That needs a driver of its own.
- `none found`.

A headset jack whose microphone the firmware does not describe shows up as a pin with `in` and `not connected` (on Dell machines
with an ALC255 this is common: pin 0x19). The driver does not guess such a pin: it also needs Realtek's own registers set for the plug type.
