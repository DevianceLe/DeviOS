/* snd.h -- the ring-3 sound library shared by
 * dv-sound (the daemon), `play` and `mixer`.  These are what kernel/addons/sound/sound.c
 * and kernel/wav.c did before stage 7: the voices (any rate, mono or stereo,
 * linear resampling to 48 kHz, per-voice volume, loops), WAV decoding and
 * /etc/devios/sound.conf.  dv-sound sums the streams into the DMA ring
 * (devsnd.h).
 *
 * A struct snd_out is one /dev/snd/dvsnd stream with up to SND_NV voices.
 * Voices are placed in stream frames: a voice added while the stream plays
 * starts 10 ms past the playing frame (the mixed audio after it is written
 * again with the voice in it), so it is heard at once.  snd_out_pump mixes
 * ahead: a clip that fits the ring (4 s) is written whole, so it plays to
 * its end even if the program stalls or is killed (SNDF_DRAIN). */
#ifndef SND_H
#define SND_H
#include <stdint.h>
#include <stddef.h>
#include "devsnd.h"

#define SND_NV       16
#define SND_RING     SND_MAX_FRAMES          /* 4 s */
#define SND_LAT      480                     /* a new voice starts 10 ms past the playing frame */
#define SND_GUARD    4800                    /* never write within 100 ms of a lap */
#define SND_CONF     "/etc/devios/sound.conf"
#define SND_CONF_VERSION 2                   /* 2: the startup sound turned on once (sndlib.c) */
#define SND_SOUNDS   "/usr/share/sounds/devios/"

struct snd_voice {
    const int16_t *pcm;     /* 0: free */
    void    *owned;         /* kmfree'd when the voice ends */
    uint32_t n;             /* source frames */
    uint32_t step;          /* source frames per output frame, Q16 */
    uint8_t  ch, loop;
    uint16_t vol;           /* 0..256 */
    uint64_t start, end;    /* stream frames; end ~0 for a loop */
};

struct snd_out {
    int fd;
    /* where SNDIO_* go: 0 = ioctl(fd); dv-sound's own event
     * stream calls its /dev/snd/dvsnd code directly (it serves that device) */
    long (*io)(struct snd_out *o, uint32_t req, long arg);
    void *io_ctx;
    int16_t *ring;
    uint32_t n;
    uint64_t wr;            /* stream frames written: [0, wr) */
    uint64_t pos;           /* the frame playing (last SNDIO_POS/WRITE) */
    int running;
    uint64_t dirty;         /* the first frame to write again (~0: none) */
    struct snd_voice v[SND_NV];
};

/* the device: fd, or -errno */
int  snd_open(void);
long snd_ioctl(int fd, uint32_t req, long arg);
int  snd_info(int fd, struct snd_info *in);

/* a stream of SND_RING frames on fd; drain: plays out after a close */
int  snd_out_init(struct snd_out *o, int fd, int drain);
/* the same over a ring the caller has (io set) */
int  snd_out_init_mem(struct snd_out *o, int16_t *ring, uint32_t frames,
                      long (*io)(struct snd_out *o, uint32_t req, long arg), void *ctx);
/* a voice of pcm (n frames, rate, 1 or 2 channels, interleaved), volume
 * 0..256, owned is kmfree'd when it ends: the voice's index, or -errno */
int  snd_out_add(struct snd_out *o, const int16_t *pcm, void *owned, uint32_t n, uint32_t rate, int ch,
                 int vol, int loop);
/* mix ahead and retire ended voices: ms until it should run again, -1 when
 * nothing plays */
int  snd_out_pump(struct snd_out *o);
/* ms from now until voice i has played (0 when it has) */
uint32_t snd_out_left_ms(struct snd_out *o, int i);
int  snd_out_active(struct snd_out *o, int i);

/* WAV (RIFF/WAVE PCM, 8/16-bit, mono/stereo, 1..192 kHz): 0 or -EINVAL;
 * the samples as signed 16-bit interleaved frames (kmfree them) */
struct snd_wav {
    const uint8_t *data;
    uint32_t bytes, rate, frames;
    uint16_t channels, bits;
};
int      snd_wav_parse(const void *buf, size_t len, struct snd_wav *w);
int16_t *snd_wav_pcm16(const struct snd_wav *w);

/* the volume curve: (pct/100)^3 in Q16 */
uint32_t snd_cubic_q16(int pct);

/* sound.conf: fills what it has (volume, mute, events, startup); 0, -errno, or 1: an older file, startup turned on
 * (save it now, so that happens once) */
int  snd_conf_load(int *vol, int *mute, int *events, int *startup);
int  snd_conf_save(int vol, int mute, int events, int startup);

/* stdout / stderr */
void snd_printf(int fd, const char *fmt, ...);

#endif /* SND_H */
