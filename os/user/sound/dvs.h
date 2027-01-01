/* dvs.h -- the parts of dv-sound (user/sound/).
 *
 *   dv_sound.c  the daemon: /dev/snd/dvhw (the DMA ring), the stream mixer,
 *               the event sounds, sound.conf, /dev/snd/dvsnd, the request
 *               loop of the pass-through (/dev/uchr)
 *   ctl.c       a volume for each program and output, mixer.conf, /dev/snd/dvctl
 *   cap.c       recording: one input for several programs
 *   alsa.c      the ALSA card for Linux programs (/dev/snd/controlC0 and
 *               pcmC0D0p): was the kernel's ux_snd.c
 *   eq.c        the equalizer's filters; eqctl.c its
 *               setting, presets and SCTLIO_EQ */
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
/* sounddevs: the same for a stream that picked an output (its key, "" none): heard there, apart, where that one can */
mx_stream mx_stream_start_dev(const int16_t *ring48, uint32_t n, uint64_t k0, uint64_t *t0, struct gramp *g, const char *dev);
int  mx_stream_end(mx_stream v, uint64_t k);                 /* 0, or -ENOENT: it ran dry */
int  mx_stream_write(mx_stream v, uint64_t from, uint64_t k);
void mx_stop(mx_stream v);
int  mx_active(mx_stream v);
uint64_t mx_now(void);               /* the frame the DMA engine is at (fresh) */
/* app-audio (docs/sound-routes.md): a program can be heard on another output than the one in use (its route, ctl.c) */
uint64_t mx_vnow(mx_stream v);       /* the frame the stream's output is at, in the stream's numbers (mx_now() on the main) */
void mx_routes_changed(void);        /* ctl.c: a route or an output's volume changed; applied in the next cycle */
int  mx_side_on(int slot);           /* sound.ko's slot plays apart now (programs routed to it) */
void mx_side_peak(int slot, int pk[2]);   /* what it plays apart: the peaks about now */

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
    char out[48], in[48];       /* its own output and input (app-audio's route, sounddevs' "set to"): a device's key (devs.c),
                                   "" the one in use; from an older mixer.conf also app-audio's "usb2", "in103" until those are there */
};
int ctl_root(int pid);                                         /* root (real and effective) and not fenced */
struct prog *ctl_prog(int pid);                              /* the program of a process; 0: too many */
struct prog *ctl_events(void);
static inline struct gramp *prog_g(struct prog *p) { return p ? &p->g : 0; }
void ctl_opened(struct prog *p, int pid);                    /* it has sound open / not any more */
void ctl_closed(struct prog *p);
void ctl_record(struct prog *p, int on);
void ctl_changed(void);                                      /* news for whoever looks */
void ctl_save(void);                                         /* the same, and mixer.conf is saved soon */
uint32_t ctl_id(int kind, const char *key);
void ctl_master(int volume, int muted);                      /* the kernel's values are these now */
int  ctl_balance(void);
int  ctl_route(const struct gramp *g);                       /* app-audio: sound.ko's slot this program's output is on, -1 the one in use */
int  ctl_dev_route(const char *key);                         /* sounddevs: sound.ko's slot of an output (its key) that is there and not in use, -1 */
int  ctl_dev_values(const char *key, int *volume, int *muted, int *balance);   /* that output's: 1 */
int  ctl_side_want(int slot, int *volume, int *muted, int *balance);   /* a program is routed to slot's output: 1, its values */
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
void dvs_test_sound(void);                                   /* sounddevs: a short sound (Settings' "Test" of an output) */

/* ---- eqctl.c (equalizer): the equalizer's setting and presets, SCTLIO_EQ, its mixer.conf lines */
struct eq_setting;
void eqc_conf_begin(void);
int  eqc_conf_line(const char *l);                           /* 1: it was an "eq" or "eqpreset" line */
void eqc_conf_done(void);                                    /* and the filters are made (mx_eq) */
int  eqc_conf_put(char *b, int cap);
long eqc_ioctl(struct dvs_req *r);
/* dv_sound.c, for it */
void mx_eq(const struct eq_setting *s);                      /* every output's filters glide to s, heard 5 ms from now */
uint32_t mx_rate(void);                                      /* the mix's rate (Hz) */

/* ---- devs.c (sounddevs): every output and input a device with a key that stays, the default, the order */
#define DS_OUT 0
#define DS_IN  1
#define DS_N   24                    /* devices remembered in each direction */
#define DS_KEY 48
struct sdev {
    int used, present, was, fresh;   /* fresh: first seen since dv-sound started (not from mixer.conf) */
    int rank;                        /* the place in the order: 0 is the default */
    int noauto;                      /* never used by itself while another is connected */
    int known, volume, muted, balance, boost;    /* known: has values of its own */
    int hw;                          /* while connected: ctl.c's or cap.c's number for it; -1 */
    uint32_t id;                     /* the dvctl item's */
    char key[DS_KEY], name[48];
};
extern struct sdev ds_dev[2][DS_N];
extern int ds_switchnew;             /* a device seen for the first time becomes the default */
struct sdev *ds_find(int dir, const char *key);
struct sdev *ds_by_id(int dir, uint32_t id);
struct sdev *ds_nth(int dir, int rank);
int  ds_index(int dir, const struct sdev *d);
void ds_scan_begin(int dir);
struct sdev *ds_seen(int dir, const char *key, const char *name, int hw, int builtin);
int  ds_scan_end(int dir);                                   /* 1: something came or went */
int  ds_pick(int dir);                                       /* the index to use, -1 none */
int  ds_resolve(int dir, const char *want, const char *pin); /* a stream's: its own wish, its program's, else ds_pick */
int  ds_temp(int dir);                                       /* "use now": the index, -1 */
void ds_set_default(int dir, int i);
int  ds_use(int dir, int i);                                 /* -1: the moment's choice ends */
int  ds_move(int dir, int i, int delta);
int  ds_forget(int dir, int i);
void ds_usb_key(char *out, size_t cap, const char *name);
void ds_conf_begin(void);
int  ds_conf_line(const char *l);                            /* 1: it was a "dev" or "switchnew" line */
void ds_conf_done(void);
void ds_legacy(int dir, const char *key, int volume, int muted, int balance, int boost);
int  ds_conf_put(char *b, int cap);
uint32_t ds_id(int dir, const char *key);

/* ---- cap.c (sounddevs: every input a device, each program its own) */
int  alsa_recording(void);                                   /* programs that record */
int  alsa_route(void);                                       /* recording streams: how many slots to ask about */
int  alsa_route_dev(int slot);                               /* the input (ds index) slot's stream wants, -1 none, -2 not recording */
void alsa_route_set(int slot, int k);                        /* the capture device it hears (-1: none, silence) */
int  alsa_route_none(void);                                  /* a recording stream hears no device */
void alsa_captured(int k, const int16_t *f, uint32_t n);     /* sound of device k (-1: silence for those without one) */
void cap_tick(void);
void cap_kick(void);                                         /* a program began or ended: look at once */
int  cap_busy(void);                                         /* recording or testing: dv-sound's cycle may not wait long */
int  cap_ninputs(void);
uint32_t cap_flags(const struct sdev *d);                    /* SCTLF_* of the moment of a connected input */
uint32_t cap_in_use(void);                                   /* the id of the input in use, 0 none */
void cap_chosen(const struct sdev *d);                       /* chosen by hand: on the card it holds against the jacks */
long cap_set(const struct sdev *d, int what);                /* its values changed (SCTL_VOLUME, MUTE, BOOST) */
int  cap_has_boost(const struct sdev *d);
void cap_peaks(void (*fn)(void *ctx, uint32_t id, const int pk[2]), void *ctx);
void cap_conf(const char *line);                             /* mixer.conf's old "in " lines */
int  cap_conf_put(char *b, int cap);
long cap_test_start(void *who, int pid);                     /* "Test the microphone" */
void cap_test_stop(void *who);
int  cap_route_state(const struct prog *p);                  /* app-audio: SCTLR_IN_* for its input */
int  cap_alias(const char *old, char *key, size_t cap);      /* app-audio's "in<nid>" of an input that is there: its key now */
long cap_level(void *who, int pid, uint32_t id);             /* SCTLIO_INLEVEL */

#endif /* DVS_H */
