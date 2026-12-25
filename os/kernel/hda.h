/* hda.h -- the internal interface between hda.c (the Intel HD Audio
 * controller and codec driver, the module snd-hda), sound.c (the raw PCM
 * device /dev/snd/dvhw: the module sound;
 * Not a contract: other packages use sound.h and devsnd.h.
 *
 * The output is one DMA ring of HDA_RING_FRAMES stereo 16-bit frames at
 * 48 kHz that the controller plays in a loop.  sound.ko owns the ring's
 * memory (sound_dma_ring: it is mapped into dv-sound, so it must outlive any
 * driver instance); hda.c owns the hardware; dv-sound decides what goes in. */
#ifndef HDA_H
#define HDA_H
#include <stdint.h>
#include <stddef.h>

/* 8 BDL entries of 18432 frames (73728 bytes, a multiple of 128): 147456
 * frames = 3.072 s, so the ~2.5 s boot chime fits in the ring whole. */
#define HDA_BDL_ENTRIES   8
#define HDA_ENTRY_FRAMES  18432
#define HDA_RING_FRAMES   (HDA_BDL_ENTRIES * HDA_ENTRY_FRAMES)
#define HDA_RING_BYTES    (HDA_RING_FRAMES * 4)

/* ---- the driver interface (drivers are modules) ----
 * A sound driver (the module snd-hda, hda.c) plays sound_dma_ring() and
 * attaches its running stream.  On a reload with state the driver detaches
 * and the next instance attaches the same stream still playing (resumed =
 * 1): what dv-sound wrote ahead covers the gap.  A cold attach (resumed = 0)
 * is a new stream: the absolute frame count carries on where it stopped.
 * Every op is called through the driver module's guard (module.h). */
struct module;
struct sound_drv {
    const char *name;                  /* "snd-hda" */
    int16_t  *ring;                    /* must be sound_dma_ring() */
    /* the DMA read position in frames, 0..HDA_RING_FRAMES-1 */
    uint32_t (*pos)(void);
    /* the jack: switch the speaker off/on when it changes; returns SOUND_OUT_* */
    int      (*jack_poll)(void);
    int      (*output)(void);          /* SOUND_OUT_* */
    /* "HDA 8086:2668 codec 1af4:0022" */
    int      (*describe)(char *buf, int cap);
};
/* the ring (HDA_RING_BYTES, 4 KiB aligned, below 4 GiB, allocated once), or 0 */
int16_t *sound_dma_ring(void);
/* 0, -EBUSY (another driver is attached) or -EINVAL */
int  sound_attach(const struct sound_drv *d, struct module *owner, int resumed);
void sound_detach(const struct sound_drv *d);
/* Write [p, p+n) of a ring back to RAM (the controller may not snoop the CPU's caches): clflush each line, then a fence. */
static inline void sound_flush(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64)
        __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile("mfence" : : : "memory");
}

/* ---- sound.ko, for the self-tests ---- */
uint64_t sound_frames_played(void);    /* absolute frames the DMA has read since the first attach */
int      sound_attached(void);
int      sound_mixer_pid(void);        /* dv-sound's pid while it holds the ring, else 0 */
uint32_t sound_slot(uint64_t frame);   /* the ring slot of an absolute frame */

void hda_selftests_register(void);

#endif /* HDA_H */
