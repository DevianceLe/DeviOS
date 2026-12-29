/* sound_mod.c -- THE MODULE sound (sound.ko, package mod-sound):
 * the kernel's part of sound, out of the core.  One translation unit:
 *   sound.c  the raw PCM device /dev/snd/dvhw over the card's driver, the
 *            volume and mute, the event sounds' queue, dv-sound's supervision
 *   uchr.c   /dev/uchr: devices served by a ring-3 program (dv-sound's ALSA
 *            card and /dev/snd/dvsnd)
 * usbfix: up to SND_NDEV drivers attached at once (the HDA card, a USB headset), one of them playing; /dev/snd/dvdev
 * says which and picks one (snddev.h).
 * The core's side is devhook.c.  Loaded before the card's driver (snd-hda),
 * which takes the DMA ring from here (module.c autoload).
 *
 * MOD_F_LIVE: a new version takes over with the running one's data while
 * dv-sound and programs have the devices open and the ring plays on.  The
 * nodes, dv-sound's too, are this module's (vfs_synth_node_mod): a crash in a
 * call of theirs is its own, and the next instance takes them over.  Raise state_version when a struct here
 * changes. */
#include "sound.c"
#include "uchr.c"
#include "modlive.h"

static const struct sound_ops sound_ko_ops = {
    .version = DEVHOOK_VERSION, .size = sizeof(struct sound_ops),
    .ready = sound_ready, .startup = sound_startup, .play_event = sound_play_event,
    .start_shutdown = sound_start_shutdown, .volume = sound_volume, .set_volume = sound_set_volume,
    .muted = sound_muted, .set_mute = sound_set_mute,
    .dma_ring = sound_dma_ring, .attach = sound_attach, .detach = sound_detach,
};

static int snd_init(struct module *self)
{
    int rc = devhook_set(DEVHOOK_SOUND, self, &sound_ko_ops);
    if (rc) return rc;
    mod_on_gone(sound_mod_gone);
    mod_poller_add(self, sound_poll, 0);
    int how = mod_live_reason(self);
    if (!how) {                              /* fresh data: files open from another version are not for it */
        vfs_synth_remove(SNDHW_DEV);
        vfs_synth_remove(UCHR_DEV);
        vfs_synth_remove(SNDDEV_DEV);
    }
    vfs_synth_node_mod(SNDHW_DEV, S_IFCHR | 0666, (116u << 8) | 201, &hw_ops, 0, self);
    vfs_synth_node_mod(UCHR_DEV, S_IFCHR | 0600, (10u << 8) | 203, &us_ops, 0, self);
    vfs_synth_node_mod(SNDDEV_DEV, S_IFCHR | 0666, (116u << 8) | 205, &dev_ops, 0, self);   /* usbfix: which device plays */
    uchr_start(self);
    if (!how) sound_dma_ring();              /* else the ring and dv-sound go on */
    return 0;
}

/* modunload: never; dv-sound, open devices and the card's driver hold its state */
static int snd_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    if (reload) return 0;
    strlcpy(msg, "sound runs in it (modreload sound swaps in another version)", (size_t)cap);
    return -EBUSY;
}
static const struct mod_hook snd_hooks[] = { { "busy", (const void *)snd_busy }, { 0, 0 } };

MOD_EXPORT(sound_frames_played)
MOD_EXPORT(sound_attached)
MOD_EXPORT(sound_mixer_pid)
MOD_EXPORT(sound_slot)
/* usbfix: more than one device (snddev.h); drivers find it with mod_symbol */
MOD_EXPORT(sound_attach_ex)

#ifndef SOUNDKO_VERSION
#define SOUNDKO_VERSION "1.0"            /* test builds: -DSOUNDKO_VERSION='"1.1"' */
#endif
MOD_INFO_BEGIN("sound", SOUNDKO_VERSION, "Sound: the output device, the volume, the event sounds")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = snd_init,
    .hooks = snd_hooks,
MOD_INFO_END
