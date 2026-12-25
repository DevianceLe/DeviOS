/* dvs.h -- the parts of dv-sound (user/sound/).
 *
 *   dv_sound.c  the daemon: /dev/snd/dvhw (the DMA ring), the stream mixer,
 *               the event sounds, sound.conf, /dev/snd/dvsnd, the request
 *               loop of the pass-through (/dev/uchr)
 *   ctl.c       a volume for each program and output, mixer.conf, /dev/snd/dvctl
 *   cap.c       recording: one input for several programs
 *   alsa.c      the ALSA card for Linux programs (/dev/snd/controlC0 and
 *               pcmC0D0p): was the kernel's ux_snd.c */
#ifndef DVS_H
#define DVS_H
#include <stdint.h>
#include <stddef.h>

#define DVS_DEFER  0x7FFF0000L        /* a handler's "answer later" (it is asked again each cycle) */

/* ---- the stream mixer (dv_sound.c): a stream is a 48 kHz stereo ring that
 * someone else fills; its frame k (ring slot k % n) plays at absolute frame
 * t0 + k, up to its end.  The same model the kernel's mixer had. */
typedef int mx_stream;
/* a gain, Q14 (G_ONE: the samples as they are), with a 2 ms ramp from one to the next; all
 * streams of a program share one */
#define G_ONE 16384
struct gramp { uint64_t t; int32_t from, to; };
void mx_gain(struct gramp *g, int32_t to);                   /* heard 5 ms from now */
int  mx_uses(const struct gramp *g);                         /* a stream with this gain is playing */
void mx_peak(const struct gramp *g, int pk[2]);              /* the peaks heard about now, after the gain; 0: the whole mix */
mx_stream mx_stream_start(const int16_t *ring48, uint32_t n, uint64_t k0, uint64_t *t0, struct gramp *g);  /* -ENODEV, -EBUSY */
int  mx_stream_end(mx_stream v, uint64_t k);                 /* 0, or -ENOENT: it ran dry */
int  mx_stream_write(mx_stream v, uint64_t from, uint64_t k);
void mx_stop(mx_stream v);
int  mx_active(mx_stream v);
uint64_t mx_now(void);               /* the frame the DMA engine is at (fresh) */

/* ---- one request of the pass-through */
struct dvs_req {
    uint32_t fid, seq, req;
    int pid;
    uint64_t arg;
    const uint8_t *in;               /* the argument (len 0: arg is a value) */
    uint32_t inlen;
    uint8_t *out;                    /* the answer's data (UCHR_MAXDATA) */
    uint32_t outlen;
    uint64_t prog;                   /* a deferred request's progress (starts 0) */
};
int  dvs_rdmem(const struct dvs_req *r, uint64_t addr, void *buf, uint64_t len);   /* the program's memory */
int  dvs_wrmem(const struct dvs_req *r, uint64_t addr, const void *buf, uint64_t len);
void *dvs_shbuf(uint32_t fid, uint64_t bytes);               /* a buffer the program maps (offset 0); 0 = ENOMEM */
void dvs_unmap(void *p, uint64_t bytes);
void dvs_poll(uint32_t fid, uint32_t mask);

/* ---- alsa.c */
void *alsa_open(int ctl, int cap, uint32_t fid, int pid, int flags, int *err);
void  alsa_close(void *f);
long  alsa_ioctl(void *f, struct dvs_req *r);                /* result, or DVS_DEFER */
void  alsa_tick(void *f);                                    /* each cycle: the poll mask */


/* ---- ctl.c */
struct prog {
    int used, volume, muted, opens, recs, plays, plays_too, pid;     /* plays_too: had playback open, not only recording */
    uint32_t id, use;
    uint64_t gone_ms, heard_ms;
    struct gramp g;
    char key[80], name[48], icon[32];
};
struct prog *ctl_prog(int pid);                              /* the program of a process; 0: too many */
struct prog *ctl_events(void);
static inline struct gramp *prog_g(struct prog *p) { return p ? &p->g : 0; }
void ctl_opened(struct prog *p, int pid);                    /* it has sound open / not any more */
void ctl_closed(struct prog *p);
void ctl_record(struct prog *p, int on);
void ctl_changed(void);                                      /* news for whoever looks */
uint32_t ctl_id(int kind, const char *key);
void ctl_master(int volume, int muted);                      /* the kernel's values are these now */
int  ctl_balance(void);
void ctl_init(int output);
int ctl_names_main(void);
void ctl_tick(int output);
void ctl_idle(void);
void *ctl_open(uint32_t fid, int *err);
void  ctl_close(void *f);
long  ctl_ioctl(void *f, struct dvs_req *r);
/* dv_sound.c, for it: the volume in use */
void dvs_master(int *volume, int *muted);
void dvs_master_set(int volume, int muted);                  /* and the balance (ctl_balance) */
int  dvs_ready(void);

/* ---- cap.c */
struct sctl_item;
int  alsa_recording(void);                                   /* programs that record */
void alsa_captured(const int16_t *f, uint32_t n);            /* sound for them */
void cap_tick(void);
void cap_kick(void);                                         /* a program began or ended: look at once */
int  cap_ninputs(void);
void cap_item(int i, struct sctl_item *t);
long cap_select(int i);                                      /* -1: by itself */
long cap_set(int i, int what, int v);                        /* SCTL_VOLUME, MUTE, BOOST */
uint32_t cap_peak(int pk[2]);                                /* the id of the input that records, 0: none does */
void cap_conf(const char *line);                             /* mixer.conf's "in " lines */
int  cap_conf_put(char *b, int cap);
long cap_test_start(void *who, int pid);                              /* "Test the microphone" */
void cap_test_stop(void *who);

#endif /* DVS_H */
