/* sndcap.h -- recording: the module snd-hda's device /dev/snd/dvcap.
 * The whole interface with examples: docs/sound-capture.md.
 *
 * The device is the driver module's own (kernel/addons/sound/hda_cap.c); /dev/snd/dvhw (devsnd.h, the
 * core's sound.c) goes on being playback only.  dv-sound is its one user: it records for all
 * programs, and shows which of them listen.
 *
 * NOTHING RECORDS UNLESS ASKED.  Between SNDCAP_START and SNDCAP_STOP (or the close of the
 * file, or the end of the process) of one file the input stream runs; at any other time it is
 * stopped, the ring is zeroed and the microphone has no bias voltage from us.
 *
 * Sound is 48 kHz, stereo, signed 16-bit, interleaved.  read() gives whole frames in order
 * and never blocks (-EAGAIN: nothing new).
 *
 * This header is not part of the module ABI (kexports.c does not include it). */
#ifndef SNDCAP_H
#define SNDCAP_H
#include <stdint.h>

#define SNDCAP_DEV     "/dev/snd/dvcap"
/* usbaudio2: the same interface for a USB headset's or microphone's inputs (the module snd-usb-audio, uac_cap.c),
 * there while one is plugged in; its inputs' nid is SNDCAP_USB_NID + the USB interface number (the card's are below) */
#define SNDCAP_USB_DEV "/dev/snd/dvcap1"
#define SNDCAP_USB_NID 0x100
#define SNDCAP_ABI     1
#define SNDCAP_RATE    48000
#define SNDCAP_RING    49152                /* frames the driver holds: 1.024 s */

/* Linux ioctl encoding, as devsnd.h ('H', numbers from 0x20: dvhw has 1..6) */
#define SNDCAP_IOC(dir, nr, sz) (((uint32_t)(dir) << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)'H' << 8) | (nr))

struct sndcap_info {
    int32_t  abi;           /* SNDCAP_ABI */
    int32_t  ninputs;       /* 0: this machine's sound chip has no input */
    int32_t  selected;      /* the input asked for, or -1: by itself */
    int32_t  active;        /* the input recording uses (or would use), -1: none */
    int32_t  recording;     /* 1: a file records now */
    int32_t  pid;           /* the process that started it, 0 when none */
    int32_t  muted;         /* the one mute, for every input */
    uint32_t gen;           /* +1 at every change of what INFO and INPUT say */
    uint32_t rate, channels, ring_frames;
    uint32_t pad[5];
};

#define SNDCAP_MIC_INTERNAL 1               /* built in */
#define SNDCAP_MIC_JACK     2               /* a microphone or headset jack */
#define SNDCAP_LINE         3               /* line in */
#define SNDCAPF_DIGITAL   0x1               /* a digital microphone */
#define SNDCAPF_SENSE     0x2               /* the jack tells whether something is in it */
#define SNDCAPF_PLUGGED   0x4               /* something is (always set for a built-in one) */
struct sndcap_input {
    int32_t  index;         /* in: 0..ninputs-1 */
    int32_t  kind;          /* SNDCAP_MIC_INTERNAL ... */
    uint32_t flags;         /* SNDCAPF_* */
    int32_t  nid;           /* the codec's pin: with the machine, a name to keep settings under */
    /* hundredths of a decibel; max == min: this input has no such control */
    int32_t  gain, gain_min, gain_max, gain_step;
    int32_t  boost, boost_max, boost_step, pad;     /* boost_min is 0 */
    char     name[48];      /* "Internal microphone" */
};

#define SNDCAP_SELECT  1    /* input: 0..ninputs-1, or -1: by itself */
#define SNDCAP_GAIN    2    /* value: hundredths of a dB, rounded to the nearest step */
#define SNDCAP_BOOST   3    /* the same for the microphone's preamplifier */
#define SNDCAP_MUTE    4    /* value: 0 or 1; input is not looked at */
struct sndcap_set { int32_t what, input, value, pad; };

struct sndcap_pos {
    uint64_t pos;           /* frames captured since START */
    uint64_t next;          /* the frame the next read() begins with */
    uint64_t lost;          /* frames skipped because nobody read for a second */
    uint64_t ns;            /* when pos was read (CLOCK_MONOTONIC) */
    int32_t  recording;     /* 1: this file records */
    int32_t  stalled;       /* 1: the hardware delivers nothing (200 ms without a frame) */
    uint32_t gen;           /* INFO's */
    int32_t  active;        /* INFO's */
};

#define SNDCAP_INFO   SNDCAP_IOC(2, 0x20, 64)   /* struct sndcap_info out */
#define SNDCAP_INPUT  SNDCAP_IOC(3, 0x21, 96)   /* struct sndcap_input in (index) and out */
#define SNDCAP_SET    SNDCAP_IOC(1, 0x22, 16)   /* struct sndcap_set in */
#define SNDCAP_START  SNDCAP_IOC(0, 0x23, 0)    /* -EBUSY: another file records; -ENODEV: no input */
#define SNDCAP_STOP   SNDCAP_IOC(0, 0x24, 0)
#define SNDCAP_POS    SNDCAP_IOC(2, 0x25, 48)   /* struct sndcap_pos out */

#endif /* SNDCAP_H */
