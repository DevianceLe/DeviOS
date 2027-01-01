/* eq.h -- equalizer: dv-sound's 10-band equalizer on everything this computer plays.
 *
 * The filters: a preamp, then ten peaking biquads (RBJ's "cookbook" peakingEQ, Q = 1.414: one octave) at 31.25, 62.5, 125,
 * 250, 500 Hz, 1, 2, 4, 8, 16 kHz, each -12..+12 dB, then a peak limiter at -1 dBFS (instant attack, ~170 ms release) so
 * boosts that add up never clip.  Fixed point, integers only: dv-sound is built with -mgeneral-regs-only like every DeviOS
 * program (PCFLAGS), so there is no floating point here; coefficients are Q28 in int32, the signal is the mixer's (a 16-bit
 * sample times 256, Q8), each biquad is direct form 1 with its rounding error fed back (first-order noise shaping).
 *
 * THE MIXER RENDERS AHEAD AND RENDERS AGAIN (dv_sound.c: ~200 ms ahead of the device, whole event sounds up to the ring, and
 * from 5 ms past the device's position whenever something changes).  A filter has state, so a part rendered again must start
 * from the state the filters had at its first frame.  struct eq_out keeps what that needs:
 *   - the mix before the equalizer of every frame rendered (`pre`, a ring as long as the DMA ring), and
 *   - the filters' state at the start of every block of EQ_BLK frames (`snap`, or at the frame a fresh start was made).
 * A render that starts at frame a takes the state of a's block and runs the filters over pre[block start, a) first.  So
 * rendering a stretch again gives the very same samples as rendering it once, and a change is heard from where it is made.
 * A CHANGE glides over EQ_RAMP frames (43 ms at 48 kHz) from the setting of the moment to the new one: each band's gain
 * (and the preamp's) moves in dB in a straight line; the band's filter is made anew for every EQ_SUB frames of it and its
 * coefficients go straight from one of those to the next frame by frame.  A change starts at a block's first frame.
 * A band at 0 dB is not computed at all (y = x).  One that comes to life starts as its own 0 dB form (b = a, with its
 * past set to its input's: exactly y = x) and glides from there; one that went back to 0 dB is computed until its output
 * has settled onto its input (EQ_SETTLE) and is left out from the next block on.  Nothing to compute (every band at 0 dB
 * and settled, the preamp at 0 dB, the limiter at rest): the block is not touched at all, bit for bit (bypass); off is
 * the same. */
#ifndef EQ_H
#define EQ_H
#include <stdint.h>
#include <stddef.h>

#define EQ_BANDS   10
#define EQ_CH      2                   /* the mixer's channels (stereo) */
#define EQ_DB_MIN  (-120)              /* tenths of a dB */
#define EQ_DB_MAX  120
#define EQ_BLK     256                 /* frames of a block: a state is kept at each block's start */
#define EQ_RAMP    2048                /* frames of a change (a multiple of EQ_BLK) */
#define EQ_RAMP_SH 11
#define EQ_SUB     16                  /* during a change a band's filter is made anew every EQ_SUB frames */
#define EQ_SUB_SH  4
#define EQ_GQ      10                  /* a gain on its way: tenths of a dB << EQ_GQ */
#define EQ_NSEG    8                   /* changes remembered (those a render may still go through) */
#define EQ_Q       28                  /* the coefficients' fraction bits */
#define EQ_ONE     (1 << EQ_Q)
#define EQ_LIM_ONE (1 << 30)           /* the limiter's gain: Q30 */
#define EQ_LIMIT   7476127             /* -1 dBFS in the mixer's Q8 (32767 * 256 * 10^(-1/20)) */
#define EQ_CLIP    (1 << 30)           /* a sample inside the filters never goes past this (Q8: 42 dB above full scale) */
#define EQ_SETTLE  16                  /* a band back at 0 dB is left out once its output is this close to its input (1/16 LSB) */

extern const uint32_t eq_freq_mhz[EQ_BANDS];      /* each band's centre in mHz: 31250 .. 16000000 */
extern const char *const eq_band_label[EQ_BANDS]; /* "31", "62", "125" ... "16k" */

/* what the owner sets: tenths of a dB */
struct eq_setting {
    int on;
    int preamp;                        /* -120..120 */
    int gain[EQ_BANDS];                /* -120..120 */
};
int eq_setting_flat(const struct eq_setting *s);  /* nothing to do: off, or every band and the preamp at 0 */

/* one biquad: y = b0 x + b1 x1 + b2 x2 - a1 y1 - a2 y2 (a0 = 1), Q28 */
struct eq_coef { int32_t b0, b1, b2, a1, a2; };
/* band f_mhz at tenths dB for rate: at 0 dB its own 0 dB form (b = a, b0 = 1: y = x); at or past half the rate y = x
 * (b0 = 1, the rest 0) */
void eq_band_design(struct eq_coef *c, uint32_t f_mhz, int tenths, uint32_t rate);
int32_t eq_gain_q28(int tenths);       /* 10^(tenths / 200) in Q28 */

/* gains as the filters follow them: tenths of a dB << EQ_GQ (a band at or past half the rate: 0) */
struct eq_gains { int32_t pre; int32_t g[EQ_BANDS]; };
/* the filters of a setting, made once: the preamp's gain (Q28) and the ten */
struct eq_set { int32_t pre; struct eq_coef c[EQ_BANDS]; };
/* a change: from frame t on, from `from` to `to` over EQ_RAMP frames, then `to` (whose filters are `hold`) */
struct eq_seg { uint64_t t; struct eq_gains from, to; struct eq_set hold; };
/* a band's place at a rate: sin and cos of 2 pi f / rate and alpha, Q30; ok 0: at or past half the rate */
struct eq_geo { int64_t sn, cs, alpha; int32_t ok, pad; };

/* the filters' state before a frame */
struct eq_state {
    int32_t in1[EQ_CH], in2[EQ_CH];                           /* after the preamp: the two frames before */
    int32_t x1[EQ_CH][EQ_BANDS], x2[EQ_CH][EQ_BANDS];         /* each biquad's input ... */
    int32_t y1[EQ_CH][EQ_BANDS], y2[EQ_CH][EQ_BANDS];         /* ... and output, the two frames before */
    int32_t e[EQ_CH][EQ_BANDS];                               /* the rounding error carried to the next frame */
    int32_t lim;                                              /* the limiter's gain, Q30 (EQ_LIM_ONE: at rest) */
    uint16_t awake;                                           /* the bands computed in this block (the rest are y = x) */
    uint8_t idle, pad;                                        /* idle: nothing computed in this block (bypass) */
    uint64_t blk;                                             /* the block (frame / EQ_BLK) this was set up for; ~0 none */
};
struct eq_snap { uint64_t t; uint32_t epoch, pad; struct eq_state s; };

/* one output's equalizer (its own frame numbers) */
struct eq_out {
    int nseg;                          /* 0: y = x at every frame (never on, or off again for good) */
    struct eq_seg seg[EQ_NSEG];
    uint32_t rate;
    struct eq_geo geo[EQ_BANDS];
    struct eq_coef zero[EQ_BANDS];     /* each band's 0 dB form at this rate */
    int32_t *pre;                      /* ringf frames of the mix before the equalizer (EQ_CH each) */
    struct eq_snap *snap;              /* nsnap states, one a block */
    uint32_t ringf, nsnap, epoch;
    uint64_t end;                      /* cur is the state before this frame (the end of what was rendered last) */
    struct eq_state cur;
    uint64_t tail;                     /* 0, or: rendered again up to here since (tail_s the state there); what was rendered
                                          after it (up to end) does not follow on: eq_out_stale */
    struct eq_state tail_s;
    uint32_t fresh;                    /* renders that found no state and started fresh (after a gap; tests) */
};
size_t eq_pre_bytes(uint32_t ringf);
size_t eq_snap_bytes(uint32_t ringf);
/* pre and snap: the caller's memory, eq_pre_bytes and eq_snap_bytes of it; rate: the output's (Hz).  A new rate: again. */
void eq_out_init(struct eq_out *o, int32_t *pre, void *snap, uint32_t ringf, uint32_t rate);
/* forget every state (the frame numbers start over, or what was mixed is gone): the next render starts fresh */
void eq_out_forget(struct eq_out *o);
/* from frame t on (made a block's first frame: the next one at or after t) the filters glide to s over EQ_RAMP frames;
 * ramp 0: s at once and at every frame (an output that starts now).  oldest: the first frame a render may still start at
 * (changes no render can reach are dropped) */
void eq_out_change(struct eq_out *o, uint64_t t, const struct eq_setting *s, int ramp, uint64_t oldest);
/* frames [a, a + n) of the mix (EQ_CH interleaved, Q8), in place: 1 when it changed them, 0 bypass (untouched) */
int  eq_out_run(struct eq_out *o, uint64_t a, uint32_t n, int32_t *acc);
/* a render that ends before what was rendered already (the mixer's stream_write: [lo, hi) rendered again): what was rendered
 * after it came out of the filters' state before, and does not follow on.  The frame from which that is so (0: none); the
 * mixer renders from there again (eq_out_run from that frame on) before the device gets there.  Renders that go on from
 * the end meanwhile go on from what is there (no step at the end); one that reaches the end from there makes it follow */
uint64_t eq_out_stale(const struct eq_out *o);
/* drop what no render can reach any more (oldest: the first frame a render may still start at); 0 when the output is y = x
 * from there on, for good */
int  eq_out_tidy(struct eq_out *o, uint64_t oldest);
uint64_t eq_align(uint64_t t);         /* the first block start at or after t */
#endif /* EQ_H */
