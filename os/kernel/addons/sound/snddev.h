/* snddev.h -- usbfix: more than one sound device (the built-in HDA card and a USB headset).  Not in the ABI hash
 * (hda.h and sound.h are: they stay as they are); sound.ko exports these by name and drivers find them with
 * mod_symbol, so a driver also loads beside an older sound.ko (it then attaches the old way, alone).
 *
 * sound.ko keeps up to SND_NDEV attached drivers; one plays the ring (the active one), the others are told to
 * stop reading it.  Which one: the one picked by hand (/dev/snd/dvdev, dv-sound's output "usb"), else the highest
 * prio, the newest of equals.  Picking by hand holds until a device comes or goes (as the headphone jack does).
 * A switch is a cold attach of the new one: the absolute frame count carries on; dv-sound mixes again from its
 * position (SNDM_RING).  A driver attached the old way (sound_attach, no ext) and without SND_EXT_PREFIX's export cannot
 * stop, so nothing switches away from it. */
#ifndef SNDDEV_H
#define SNDDEV_H
#include <stdint.h>
#include <stddef.h>
#include "hda.h"

#define SND_NDEV     4
#define SNDDEV_DEV   "/dev/snd/dvdev"
#define SND_PRIO_CARD 0                 /* the built-in card */
#define SND_PRIO_USB  10                /* a USB headset or speaker: it plays once plugged in */

struct sound_drv_ext {
    uint32_t size;                      /* sizeof(struct sound_drv_ext) */
    int32_t  prio;                      /* SND_PRIO_* */
    /* 0: stop reading the ring (its position may stand still); 1: read it from where pos() says.  0 or -errno */
    int      (*active)(int on);
    const char *label;                  /* the mixer's name for it ("Logitech A50"), or 0: the driver's name */
    /* app-audio (docs/sound-routes.md): while not active, play `ring` (HDA_RING_FRAMES stereo frames, laid out as the main
     * one) from where pos() says, so programs routed to this output are heard on it beside the main one; 0: silence again.
     * 0 or -errno.  Not there (0, or an older driver's shorter struct): this output plays the main ring or nothing */
    int      (*side)(int16_t *ring);
};
#define SND_EXT_SIZE_1 offsetof(struct sound_drv_ext, side)    /* usbaudio2's struct, before side: enough for prio, active, label */
#define SND_EXT_HAS_SIDE(x) ((x) && (x)->size >= sizeof(struct sound_drv_ext) && (x)->side)
/* sound_attach with the extras.  Found with mod_symbol(SOUND_ATTACH_EX). */
#define SOUND_ATTACH_EX "sound_attach_ex"
typedef int (*sound_attach_ex_fn)(const struct sound_drv *d, struct module *owner, int resumed,
                                  const struct sound_drv_ext *x);

/* usbaudio2: a driver module exports (MOD_EXPORT) SND_EXT_PREFIX + its module name, '-' as '_' ("snd_ext_snd_hda"):
 * const struct sound_drv_ext *fn(const struct sound_drv *d), 0 if d is not its own.  sound.ko asks it whenever a driver
 * in its list has no extras (an older sound.ko had no sound_attach_ex when the driver loaded, and this one took over
 * its data), so the order an update reloads the modules in does not matter. */
#define SND_EXT_PREFIX "snd_ext_"
typedef const struct sound_drv_ext *(*snd_ext_fn)(const struct sound_drv *d);

/* /dev/snd/dvdev (sound.ko; read with pread at 0, write with pwrite):
 *   reading:  "now I pick P n N\n" then one line per attached driver "I PRIO NAME|LABEL\n"
 *             (I: its slot 0..SND_NDEV-1; now: the slot playing, -1 none; pick: chosen by hand, -1 by itself)
 *   writing:  "I" plays slot I (by hand), "a" goes back to choosing by itself */
#endif
