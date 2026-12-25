/* sound.h -- contract: audio output, the volume and mute, the event
 * sounds (the boot chime, the UI sounds).
 *
 * Provider: the kernel's sound.c (the raw PCM device /dev/snd/dvhw over the
 *           driver module snd-hda, hda.c) and the ring-3 daemon dv-sound
 *           (user/sound, pkg-sound: the mixer, the event sounds, sound.conf,
 *           the ALSA card for Linux programs).  devsnd.h has the protocols.
 * Users:    the boot intro (chime), dv-shell's quick settings and the volume
 *           keys (devshell.c), the shutdown screen (power.c), the kernel's
 *           dialogs, anyone.
 *
 * HARDWARE: Intel HD Audio controllers -- QEMU's intel-hda (8086:2668) with
 * hda-duplex or hda-output, and the test laptop's AMD HD audio at PCI 03:00.6
 * with its Realtek codec.  One output stream, 48 kHz, 16-bit, stereo.
 *
 * the kernel keeps only the hardware side.  These
 * calls are thin: the settings are values the kernel holds and dv-sound
 * applies (volume 0..100 on a cubic curve, mute), and an event sound is a
 * record queued for dv-sound.  None of them waits for dv-sound (but
 * sound_start_shutdown, at most 400 ms); without it there is silence.
 * Everything is a no-op when there is no sound hardware (sound_ready() ==
 * 0), so callers never need to check.
 *
 * LOG MARKERS: "hda: controller <vid:did> at <bdf>", "hda: output <pin>",
 * "sound: stream running 48000 Hz", "sound: play <name> (N ms)". */
#ifndef SOUND_H
#define SOUND_H
#include <stdint.h>
#include <stddef.h>

#define SOUND_RATE      48000
#define SOUND_CHANNELS  2

/* these are the core's hooks (devhook.c) for the module sound */
int  sound_ready(void);

/* UI sounds: dv-sound plays /usr/share/sounds/devios/<name>.wav */
#define SOUND_EV_BOOT      0   /* boot.wav: the chime, with the intro (~2-3 s) */
#define SOUND_EV_CLICK     1   /* click.wav */
#define SOUND_EV_OPEN      2   /* open.wav: a window opens */
#define SOUND_EV_CLOSE     3   /* close.wav */
#define SOUND_EV_NOTIFY    4   /* notify.wav: ui_notify */
#define SOUND_EV_ERROR     5   /* error.wav: an error dialog */
#define SOUND_EV_BELL      6   /* bell.wav: the terminal's BEL */
#define SOUND_EV_SHUTDOWN  7   /* shutdown.wav */
#define SOUND_EV_COUNT     8
/* Queues the event for dv-sound (held up to 6 s until it is there); it plays
 * nothing when muted or event sounds are off. */
void sound_play_event(int ev);
/* The startup chime the intro plays: on unless "startup=0" in sound.conf
 * (`mixer startup off`) or sound.startup=0 on the command line. */
int  sound_startup(void);
/* The shutdown sound, started without waiting long (the shutdown screen paces
 * its fade to it): how many ms from now until it has played, or 0 when
 * there is none (muted, event sounds off, no hardware, no dv-sound). */
uint32_t sound_start_shutdown(void);

/* the master volume and mute: dv-sound applies them (2 ms ramps) and saves them */
int  sound_volume(void);            /* 0..100 */
void sound_set_volume(int pct);
int  sound_muted(void);
void sound_set_mute(int on);
#define SOUND_OUT_NONE       0
#define SOUND_OUT_SPEAKER    1
#define SOUND_OUT_HEADPHONE  2
#define SOUND_OUT_LINE       3

#endif /* SOUND_H */
