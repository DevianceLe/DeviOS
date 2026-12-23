/* pcmpage.h -- the two pages ALSA's PCM devices share with their programs (struct snd_pcm_mmap_status and
 * snd_pcm_mmap_control), so that alsa-lib reads the play position and says how far it wrote without a system call.
 *
 * dv-sound (user/sound/alsa.c) gives each open pcmC0D0p one uchr buffer (uchr.h, UCHR_SHBUF): the ring of sound, then the
 * status page, then the control page.  The program maps the ring at offset 0 (uchr.c) and the two pages at ALSA's own
 * offsets, which linux.ko turns into them (ux_pcm.c); an older linux.ko refuses those and alsa-lib falls back to SYNC_PTR.
 * dv-sound writes the status and struct pcm_clock every cycle (5 ms), linux.ko reckons on from there, so poll() and the
 * delay a program asks for are right to the frame and need no answer from dv-sound.  The program can write both pages:
 * dv-sound believes only what makes sense (pg_pull). */
#ifndef PCMPAGE_H
#define PCMPAGE_H
#include <stdint.h>

#define PCM_RING_FRAMES 32768                    /* 683 ms */
#define PCM_ST_OFF      (PCM_RING_FRAMES * 4)
#define PCM_CT_OFF      (PCM_ST_OFF + 4096)
#define PCM_BUF_BYTES   (PCM_ST_OFF + 8192)
#define PCM_CLK_OFF     2048                     /* in the status page: struct pcm_clock */
#define PCM_MAGIC       0x31434D50u
#define PCM_AHEAD       4800                     /* frames the clock may be reckoned past dv-sound's last word */

struct pcm_status  { uint32_t state, pad; uint64_t hw; int64_t ts[2]; uint32_t suspended, pad2; int64_t ats[2]; };
struct pcm_control { uint64_t appl, avail_min; };
struct pcm_clock {                               /* at time ns frame hw played; run: it moves on.  seq is odd while it changes */
    uint32_t magic;
    volatile uint32_t seq;
    uint64_t ns, hw, boundary;
    uint32_t bufsz, run;
};
#endif
