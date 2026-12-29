/* devsnd.h -- the sound protocols.
 *
 * WHO DOES WHAT.  The kernel keeps the hardware: hda.c (the
 * module snd-hda) plays one DMA ring of HDA_RING_FRAMES stereo 16-bit frames
 * at 48 kHz in a loop, and sound.c (core) offers that ring as one raw PCM
 * output, /dev/snd/dvhw, with the volume/mute "registers" and the queue of
 * event sounds the kernel asks for.  Everything else is dv-sound (user/sound,
 * package pkg-sound): it mixes every stream into the ring (with the master
 * volume, mute and 2 ms ramps), plays the event sounds, saves sound.conf, and
 * serves through the kernel's pass-through (uchr.h) the ALSA card Linux
 * programs use (/dev/snd/controlC0, /dev/snd/pcmC0D0p: user/sound/alsa.c) and
 * /dev/snd/dvsnd for ring-3 programs (play, the terminal's bell).  When
 * dv-sound is not running there is silence, nothing waits for it, and the
 * kernel starts it again.  (Recording is not
 * here: the module snd-hda has its own device for it, sndcap.h.)
 *
 * 1. /dev/snd/dvhw (the kernel, sound.c)
 *    Anyone: HWIO_INFO, HWIO_SET (volume, mute, events, startup: the kernel
 *    keeps them and tells the mixer), HWIO_EVENT (queue an event sound).
 *    The mixer (HWIO_MIXER, one file at a time, -EBUSY): mmap offset 0 is
 *    the DMA ring itself (HDA_RING_BYTES, read/write; write back each line
 *    you wrote with clflush: the controller may not snoop).  Absolute frame
 *    a is ring slot (a + ring_off) % ring_frames; HWIO_POS says which frame
 *    the DMA engine is at.  The kernel zeroes every frame the DMA has passed,
 *    so whatever the mixer did not write in time plays as silence, never as
 *    an echo of the last lap: keep the mix some way ahead (dv-sound: 200 ms)
 *    and rewrite from ~3 ms past the position when something changes.
 *    read() gives struct snd_msg records: SNDM_EVENT (an event sound to play;
 *    answer each with HWIO_EVDONE: the ms it plays, 0 = not played; events
 *    wait up to 6 s for a mixer, so the boot chime waits for dv-sound),
 *    SNDM_STATE (someone else changed a setting: apply and save it),
 *    SNDM_RING (a driver attached or detached: read HWIO_POS again).
 *    Never blocks; poll() says POLLIN while records wait.  HWIO_WAKES (the
 *    mixer; 0 from a sound.ko that does it, else -ENOTTY): each record also
 *    ends the mixer's wait in read() on /dev/uchr (-EAGAIN), and one that
 *    comes while it is not waiting ends its next wait at once, so dv-sound may
 *    wait long while nothing plays (idle-wake).
 *
 * 2. /dev/snd/dvsnd (dv-sound, through uchr)
 *    Each open file may have one stream: SNDIO_STREAM(frames) makes a ring of
 *    `frames` stereo signed 16-bit frames at 48 kHz that the program maps
 *    (mmap offset 0); stream frame k lives in slot k % frames.  SNDIO_WRITE
 *    {from, end}: frames [from, end) are in the ring (new, or written again);
 *    a stopped stream starts so that frame `from` is heard ~3 ms after dv-sound
 *    sees it.  pos (out) is the frame playing now; write frame k only while
 *    k < pos + frames.  When pos reaches end the stream has run dry and stops
 *    (running 0).  Closing the file stops it at once, unless SNDIO_FLAGS set
 *    SNDF_DRAIN: then what is written plays to its end.  SNDIO_INFO and
 *    SNDIO_SET are /dev/snd/dvhw's INFO and SET with dv-sound's pid in
 *    `daemon`; SNDIO_EVENT plays an event sound.  Without dv-sound the open
 *    fails (ENODEV): programs treat that as "no sound".
 *    netaudio: SNDIO_TAP makes the file the
 *    tap, a copy of the mix before the output's volume, mute and balance
 *    (after each program's own volume) in a ring the program maps (mmap
 *    offset 0; the answer is its size in frames).  One tap at a time (EBUSY),
 *    never on a file that has a stream.  SNDT_QUIET: this computer's own
 *    output is silent while the tap is open (closing it brings it back).
 *    SNDIO_TAPPOS: frames before `end` are final (frame f in slot f % frames),
 *    the ring still holds them from `first` on; `gen` moves when the frame
 *    numbers start over (another sound driver).  Unused, it costs nothing.
 *
 * Markers: "sound: dv-sound pid N is the mixer", "sound: play NAME (N ms)",
 * "sound: the mixer (pid N) is gone", "sound: starting dv-sound". */
#ifndef DEVSND_H
#define DEVSND_H
#include <stdint.h>

#define SNDHW_DEV      "/dev/snd/dvhw"
#define SND_DEV        "/dev/snd/dvsnd"
#define SND_MAX_FRAMES (48000 * 4)          /* a dvsnd stream ring holds at most 4 s */

/* Linux ioctl encoding (dir << 30 | size << 16 | type << 8 | nr): the
 * pass-through copies the arguments by it */
#define SND_IOC(dir, t, nr, sz) (((uint32_t)(dir) << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)(t) << 8) | (nr))

#define SNDS_VOLUME   1
#define SNDS_MUTE     2
#define SNDS_EVENTS   3
#define SNDS_STARTUP  4
struct snd_set { int32_t what, value; };

/* ---- /dev/snd/dvhw */
struct sndhw_info {
    int32_t ready;          /* a driver attached once */
    int32_t attached;       /* a driver is attached now (else time stands still) */
    int32_t volume, muted, events, startup;   /* startup: sound.conf's chime setting */
    int32_t output;         /* SOUND_OUT_* */
    int32_t mixer;          /* the mixer's pid, 0 when none */
    uint32_t ring_frames, rate, ring_off, gen;
    uint64_t pos;           /* HWIO_POS's */
    char status[160];       /* sound_status(): "HDA 8086:2668 codec 1af4:0022, 48000 Hz, speaker" */
};
struct sndhw_pos {
    uint64_t pos;           /* the absolute frame the DMA engine is at */
    uint64_t ns;            /* when (the monotonic clock, CLOCK_MONOTONIC's ns) */
    uint32_t ring_off, gen; /* gen: +1 at every attach and detach */
    int32_t attached, pad;
};
#define SNDM_EVENT    1
#define SNDM_STATE    2
#define SNDM_RING     3
struct snd_msg { uint32_t type; int32_t ev; uint32_t seq, pad; };
struct snd_evdone { uint32_t seq; int32_t ev; uint32_t ms, pad; };

#define HWIO_INFO    SND_IOC(2, 'H', 1, 216)    /* struct sndhw_info out */
#define HWIO_POS     SND_IOC(2, 'H', 2, 32)     /* struct sndhw_pos out */
#define HWIO_SET     SND_IOC(1, 'H', 3, 8)      /* struct snd_set in */
#define HWIO_MIXER   SND_IOC(0, 'H', 4, 0)      /* this file is the mixer: -EBUSY if another is */
#define HWIO_EVDONE  SND_IOC(1, 'H', 5, 16)     /* struct snd_evdone in (the mixer) */
#define HWIO_EVENT   SND_IOC(0, 'H', 6, 0)      /* arg = SOUND_EV_* */
#define HWIO_WAKES   SND_IOC(0, 'H', 7, 0)      /* the mixer: 0 when a record here ends its /dev/uchr wait */
/* app-audio (docs/sound-routes.md): SIDE RINGS.  An output that does not play the ring (another of sound.ko's drivers,
 * /dev/snd/dvdev) may play a ring of its own while its driver can (snd-usb-audio's outputs can, the card cannot), so a
 * program can be heard on another output than the rest.  The mixer only.  HWIO_SIDE {slot, on}: 1 starts slot's side ring
 * (0; -ENODEV no driver there, -EBUSY it plays the main ring, -EOPNOTSUPP its driver cannot, -ENOMEM), 0 stops it.  Its
 * ring is mmap offset SNDHW_SIDE_OFF(ring_frames, slot), ring_frames frames as the main one: absolute frame a is in slot
 * (a + ring_off) % ring_frames, zeroed behind the device, never an echo.  HWIO_SIDES: every slot (n of them); `gen` moves
 * whenever a side's frame numbers start over (on, off, its driver gone or made the main one).  All sides stop when the
 * mixer's file is closed; a slot that becomes the main one plays the main ring (SNDM_RING says so: read HWIO_SIDES). */
struct sndhw_side { int32_t slot, on; };
struct sndhw_slot {
    int32_t slot;
    int32_t can;            /* a driver is there that can play a side ring now (it is not the main one) */
    int32_t on;             /* its side ring plays */
    int32_t main;           /* it plays the main ring */
    uint64_t pos, ns;       /* the side's absolute frame and when (as sndhw_pos) */
    uint32_t ring_off, gen;
};
#define SNDHW_NSLOT  4
struct sndhw_sides { uint32_t n, pad; struct sndhw_slot s[SNDHW_NSLOT]; };
#define SNDHW_SIDE_OFF(frames, slot) ((uint64_t)(frames) * 4u * (uint64_t)((slot) + 1))
#define HWIO_SIDE    SND_IOC(1, 'H', 8, 8)      /* struct sndhw_side in (the mixer) */
#define HWIO_SIDES   SND_IOC(2, 'H', 9, 168)    /* struct sndhw_sides out */

/* ---- /dev/snd/dvsnd */
struct snd_info {
    int32_t ready;          /* a driver attached once */
    int32_t attached;       /* a driver is attached now */
    int32_t volume, muted, events, startup;
    int32_t output;         /* SOUND_OUT_* */
    int32_t daemon;         /* dv-sound's pid */
    uint64_t now;           /* the DMA position, absolute frames */
    char status[160];       /* the `mixer` line */
};
struct snd_write {
    uint64_t from, end;     /* in (SNDIO_WRITE) */
    uint64_t pos;           /* out: the stream frame playing now */
    int32_t running, pad;   /* out */
};
#define SNDF_DRAIN    0x1

#define SNDIO_INFO    SND_IOC(2, 'S', 1, 200)   /* struct snd_info out */
#define SNDIO_SET     SND_IOC(1, 'S', 2, 8)     /* struct snd_set in */
#define SNDIO_STREAM  SND_IOC(0, 'S', 3, 0)     /* arg = ring frames (4800..SND_MAX_FRAMES); then mmap offset 0 */
#define SNDIO_WRITE   SND_IOC(3, 'S', 4, 32)    /* struct snd_write in/out */
#define SNDIO_POS     SND_IOC(2, 'S', 5, 32)    /* struct snd_write out (pos, running) */
#define SNDIO_STOP    SND_IOC(0, 'S', 6, 0)
#define SNDIO_FLAGS   SND_IOC(0, 'S', 7, 0)     /* arg = SNDF_* */
#define SNDIO_EVENT   SND_IOC(0, 'S', 9, 0)     /* arg = SOUND_EV_* */
/* netaudio: the tap (above) */
struct snd_tappos {
    uint64_t end;           /* frames before it are final */
    uint64_t first;         /* the oldest frame the ring still holds */
    uint32_t frames;        /* the ring's size */
    uint32_t gen;           /* moves when the frame numbers start over */
    uint32_t voices;        /* streams mixed now (0: silence) */
    uint32_t quiet;         /* SNDT_QUIET is on */
};
#define SNDT_QUIET    0x1
#define SNDIO_TAP     SND_IOC(0, 'S', 10, 0)    /* arg = SNDT_*: the ring's frames, or -errno; again: new flags */
#define SNDIO_TAPPOS  SND_IOC(2, 'S', 11, 32)   /* struct snd_tappos out */
/* startup-sound: SOUND_EV_BOOT from a program is the startup sound's cue (the desktop's arrival begins, dv-sound's
 * chime_*); with how many ms late it comes, dv-sound skips that much of its start.  Ring 3 only, no kernel part. */
#define SND_EV_LATE(ev, ms) ((ev) | ((ms) > 65535 ? 65535 : (int)(ms)) << 8)

#endif /* DEVSND_H */
