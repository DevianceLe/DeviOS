/* sndctl.h -- /dev/snd/dvctl, the one place to see and set the volumes: outputs, inputs,
 * each program, the event sounds (docs/sound-control.md).  Served by dv-sound (user/sound/ctl.c);
 * used by the tray's popup, dv-mixer, Settings, the Task Manager and the `mixer` command.
 * The sctl_* functions at the end are the whole client. */
#ifndef SNDCTL_H
#define SNDCTL_H
#include <stdint.h>
#include "dvsys.h"

#define SNDCTL_DEV   "/dev/snd/dvctl"
#define SCTL_ABI     3      /* 3 (equalizer): SCTLIO_EQ.
                               2 (sounddevs): devices with a default and an order, programs set to a device, SCTL_LIST_ALL.
                               1 also had SCTLIO_ROUTE from app-audio on; asking it is how to tell */
#define SCTL_IOC(dir, nr, sz) (((uint32_t)(dir) << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)'C' << 8) | (nr))

struct sctl_state {
    int32_t  abi;
    uint32_t rev;            /* moves at every change of what LIST says */
    int32_t  ready;          /* 1: a sound chip is there */
    int32_t  nitems;
    uint32_t out, in;        /* the output and the input in use (an item's id), 0: none */
    int32_t  recording;      /* how many programs record now (SCTLF_RECORDS says which) */
    uint32_t flags;          /* abi 2: SCTLS_* */
};
#define SCTLS_SWITCHNEW 0x1  /* a device plugged in for the first time becomes the default */

/* kinds, in the order LIST gives them */
#define SCTL_OUTPUT  1
#define SCTL_INPUT   2
#define SCTL_APP     3
#define SCTL_EVENTS  4
/* flags */
#define SCTLF_IN_USE   0x01  /* output, input: the one that is used now */
#define SCTLF_CHOSEN   0x02  /* output, input: by hand (else it follows the jack) */
#define SCTLF_JACK     0x04  /* output, input: a jack that tells whether something is in it ... */
#define SCTLF_PLUGGED  0x08  /* ... and there is */
#define SCTLF_PLAYS    0x10  /* program, events: is heard now (or would be, were it not muted) */
#define SCTLF_RECORDS  0x20  /* program: records now; input: is recorded from */
#define SCTLF_BALANCE  0x40  /* the item has a balance */
#define SCTLF_BOOST    0x80  /* the item has a boost */
#define SCTLF_ONLYREC  0x100 /* program: has never played, it only records: a volume of its own changes nothing */
#define SCTLF_APART    0x200 /* app-audio: output, input: used apart, beside the one in use, by the programs set to it */
#define SCTLF_ROUTED   0x400 /* app-audio: program: has an output or input of its own (SCTL_APP_OUT/IN, SCTLIO_ROUTE) */
/* abi 2 (sounddevs): outputs and inputs come in their order of preference, the default first.  These bits come after
 * app-audio's (shipped with abi 1.17), so a client reads every dv-sound's flags the same way */
#define SCTLF_DEFAULT  0x800 /* output, input: the default (the first in the order) */
#define SCTLF_GONE     0x1000 /* output, input: not connected, remembered (listed only with SCTL_LIST_ALL) */
#define SCTLF_NOAUTO   0x2000 /* output, input: never used by itself while another one is connected */
#define SCTLF_NOW      0x4000 /* output, input: used for the moment by hand (SCTL_USE), until a device comes or goes */
#define SCTLF_ELSEWHERE 0x8000 /* program: set to an output that is connected but cannot play apart now (the card's outputs,
                                  or sound.ko without side rings): heard on the one in use meanwhile */
/* abi 2: a program item's balance and boost carry the ids of the output and the input it is set to (0: the one in use) */
#define sctl_app_out(t) ((uint32_t)(t)->balance)
#define sctl_app_in(t)  ((uint32_t)(t)->boost)
struct sctl_item {
    uint32_t id;             /* the same as long as the thing exists, also over a restart of dv-sound; never 0 */
    int32_t  kind;           /* SCTL_* */
    uint32_t flags;          /* SCTLF_* */
    int32_t  volume;         /* 0..100 */
    int32_t  muted;
    int32_t  balance;        /* -100 left .. 100 right */
    int32_t  boost;          /* 0..100 */
    int32_t  pid;            /* program: the newest of its processes that has sound open; else 0 */
    char     name[48];       /* to show: "Speaker", "Firefox" */
    char     icon[32];       /* a theme icon's name (ui_app_theme_icon), "" none */
    char     key[80];        /* program: its file, "/usr/lib/firefox/firefox"; else "speaker", "events" ... */
};

#define SCTL_LIST_N 8
#define SCTL_LIST_ALL 0x80000000u   /* in start (abi 2): also the devices that are not connected */
struct sctl_list {
    uint32_t start;          /* in: the first item wanted (| SCTL_LIST_ALL) */
    uint32_t n;              /* out: how many are in item[] */
    uint32_t total, rev;     /* out */
    struct sctl_item item[SCTL_LIST_N];
};

#define SCTL_VOLUME   1      /* 0..100 */
#define SCTL_MUTE     2      /* 0, 1; -1: the other */
#define SCTL_BALANCE  3      /* -100..100 */
#define SCTL_BOOST    4      /* 0..100 */
#define SCTL_SELECT   5      /* output, input: make it the default, kept (abi 1: use it until a plug); id 0: the moment's choice
                                ends, the order decides again (value: the kind) */
#define SCTL_RESET    6      /* id 0: every program and the events to 100 %, not muted; balance to the middle */
/* abi 2 */
#define SCTL_USE      7      /* output, input: use it now, until a device comes or goes; the default stays */
#define SCTL_ORDER    8      /* output, input: value -1 one up, 1 one down in the order */
#define SCTL_NOAUTO   9      /* output, input: value 1: never used by itself while another one is connected */
#define SCTL_FORGET   10     /* output, input that is not connected: forget it */
#define SCTL_APP_OUT  11     /* program: value the id of an output, 0 the default */
#define SCTL_APP_IN   12     /* program: value the id of an input, 0 the default */
#define SCTL_SWITCHNEW 13    /* id 0: value 1: a device plugged in for the first time becomes the default */
#define SCTL_TEST     14     /* output: a short sound on it (it plays everything for those 2 s) */
struct sctl_set { uint32_t id; int32_t what, value, pad; };

#define SCTL_LEVELS_N 40
struct sctl_level { uint32_t id; uint16_t l, r; };    /* the peak of the last moment, 0..32767 */
struct sctl_levels { uint32_t n, pad; struct sctl_level lv[SCTL_LEVELS_N]; };

#define SCTLIO_STATE   SCTL_IOC(2, 1, 32)     /* struct sctl_state out; news up to here is seen */
#define SCTLIO_LIST    SCTL_IOC(3, 2, 1552)   /* struct sctl_list in (start) and out */
#define SCTLIO_SET     SCTL_IOC(1, 3, 16)     /* struct sctl_set in: 0, -ENOENT (no such id), -EINVAL */
#define SCTLIO_LEVELS  SCTL_IOC(2, 4, 328)    /* struct sctl_levels out: only what is not silent */
/* "Test the microphone" (dv-mixer): records at most 5 s into dv-sound's memory, plays them, forgets them */
#define SCTLIO_MICTEST SCTL_IOC(0, 5, 0)      /* arg 1 start, 0 stop; -EBUSY: another file's test runs */
/* app-audio (docs/sound-routes.md): a program's ROUTE: the output it is heard on and the input it records from, by their
 * keys (sctl_item.key: "speaker", "in19"), "" the one in use (as without a route).  abi 2: the same setting as SCTL_APP_OUT
 * and SCTL_APP_IN; a device whose key is longer than 15 is given as "#" and its id in hex ("#1a2b3c4d", sctl_dev_ref), in and
 * out; app-audio's own keys ("usb", "usb2", "usb3", "in103") still name the USB output or input that had them.  One that is not there now is kept, and
 * used when it is.  An output plays apart only where sound.ko can (another output of a USB device; the card's outputs
 * only as the one in use); an input records apart only on another device than the one in use.  Else the program is
 * heard on, or records from, the one in use.  In: id (a program's, from LIST; 0: by key, its file, which need not have
 * played yet), set (1: out and in are its route now; 0: only ask).  Out: the route and SCTLR_*.  0, -ENOENT no such
 * program, -EINVAL a key that is no output's or input's.  dv-sound before app-audio: -ENOTTY */
struct sctl_route {
    uint32_t id;
    int32_t  set;
    uint32_t flags;          /* out: SCTLR_* */
    uint32_t pad;
    char     out[16], in[16];
    char     key[80];        /* in (id 0) and out: the program's file */
};
#define SCTLR_OUT_APART 0x1  /* it is heard on its output, apart from the one in use */
#define SCTLR_OUT_MAIN  0x2  /* its output is the one in use (with everything else) */
#define SCTLR_IN_APART  0x4  /* it records from its input, apart from the one in use */
#define SCTLR_IN_MAIN   0x8  /* its input is the one in use */
#define SCTLIO_ROUTE   SCTL_IOC(3, 6, 128)    /* struct sctl_route in and out */
/* abi 2: an input's level without a program (Settings' "Test"): records from it while this file asks, at most 30 s, and LEVELS has
 * its peak; nothing is kept or played.  arg: the input's id, 0 stop.  (nr 7: 6 is SCTLIO_ROUTE's) */
#define SCTLIO_INLEVEL SCTL_IOC(0, 7, 0)

/* abi 3 (equalizer): a 10-band equalizer on everything this computer plays (each output, after the
 * mix, before its volume), with a preamp and presets: the built-in ones, then the owner's own (at most SCTL_EQ_OWN).
 * Values are tenths of a dB, -120..120.  Every op answers with the setting as it is now (PRESET: that preset instead).
 * Errors: -EINVAL (a value, band, index or name that cannot be), -ENOENT (no such preset), -EEXIST (the name is taken),
 * -EPERM (a built-in preset cannot be deleted, renamed or saved over), -ENOSPC (SCTL_EQ_OWN own presets already).
 * dv-sound before it: -ENOTTY */
#define SCTL_EQ_BANDS 10
#define SCTL_EQ_NAME  32     /* a preset's name: 1..31 bytes, no control characters, not "Custom", not a built-in's */
#define SCTL_EQ_OWN   32
#define SCTLEQ_GET    0      /* the setting */
#define SCTLEQ_ON     1      /* value 1 on, 0 off, -1 the other */
#define SCTLEQ_BAND   2      /* band index to value */
#define SCTLEQ_PREAMP 3      /* the preamp to value */
#define SCTLEQ_SET    4      /* every band (gain[]) and the preamp at once */
#define SCTLEQ_LOAD   5      /* the preset called name (or, name "", number index); value 1: and on */
#define SCTLEQ_SAVE   6      /* the setting as an own preset called name (one of that name is replaced) */
#define SCTLEQ_DELETE 7      /* the own preset called name */
#define SCTLEQ_RENAME 8      /* the own preset called name is called name2 */
#define SCTLEQ_PRESET 9      /* preset number index: its name, gain[] and preamp, SCTLEQF_BUILTIN */
#define SCTLEQF_ON      0x1  /* the equalizer is on */
#define SCTLEQF_ACTIVE  0x2  /* ... and not flat: it changes what is heard */
#define SCTLEQF_BUILTIN 0x4  /* PRESET: a built-in one */
struct sctl_eq {
    int32_t  op;             /* in: SCTLEQ_* */
    int32_t  index;          /* in: a band (0..9) or a preset (0..npresets - 1) */
    int32_t  value;          /* in */
    uint32_t flags;          /* out: SCTLEQF_* */
    int32_t  gain[SCTL_EQ_BANDS];   /* in (SET) and out: each band, from 31 Hz up */
    int32_t  preamp;         /* in (SET) and out */
    int32_t  npresets, nbuiltin;    /* out: the presets, the built-in ones first */
    int32_t  preset;         /* out: the preset the setting is now, -1 none ("Custom") */
    uint32_t rate;           /* out: the rate the filters are made for (Hz) */
    uint32_t freq[SCTL_EQ_BANDS];   /* out: each band's centre in mHz (31250 .. 16000000) */
    char     name[SCTL_EQ_NAME];    /* in (LOAD, SAVE, DELETE, RENAME) and out (PRESET; else the preset's, "Custom") */
    char     name2[SCTL_EQ_NAME];   /* in (RENAME) */
    uint32_t reserved[3];
};
#define SCTLIO_EQ      SCTL_IOC(3, 8, 192)    /* struct sctl_eq in and out */

typedef char sctl_state_size[sizeof(struct sctl_state) == 32 ? 1 : -1];
typedef char sctl_list_size[sizeof(struct sctl_list) == 1552 ? 1 : -1];
typedef char sctl_set_size[sizeof(struct sctl_set) == 16 ? 1 : -1];
typedef char sctl_levels_size[sizeof(struct sctl_levels) == 328 ? 1 : -1];
typedef char sctl_route_size[sizeof(struct sctl_route) == 128 ? 1 : -1];
typedef char sctl_eq_size[sizeof(struct sctl_eq) == 192 ? 1 : -1];

/* ---- the client.  Everything returns 0 or more, or -errno (-ENODEV: dv-sound is not there now: close, open again
 * a second later).  poll() for DV_POLLIN: something changed since this file's last STATE. */
static inline int sctl_open(void) { return dv_open(SNDCTL_DEV, 2 | DV_O_CLOEXEC, 0); }
static inline long sctl_io(int fd, uint32_t req, void *p) { return dv_syscall(16, fd, (long)req, (long)p, 0, 0, 0); }
static inline long sctl_get_state(int fd, struct sctl_state *s) { return sctl_io(fd, SCTLIO_STATE, s); }

static inline long sctl_put(int fd, uint32_t id, int what, int value)
{
    struct sctl_set s = { id, what, value, 0 };
    return sctl_io(fd, SCTLIO_SET, &s);
}

/* app-audio: a program's route (id, or 0 and its file); set: out and in become it (0 or "": the one in use) */
static inline long sctl_route(int fd, uint32_t id, const char *key, int set, const char *out, const char *in, struct sctl_route *r)
{
    struct sctl_route x;
    for (unsigned i = 0; i < sizeof x; i++) ((char *)&x)[i] = 0;
    x.id = id;
    x.set = set;
    for (unsigned i = 0; key && key[i] && i < sizeof x.key - 1; i++) x.key[i] = key[i];
    for (unsigned i = 0; out && out[i] && i < sizeof x.out - 1; i++) x.out[i] = out[i];
    for (unsigned i = 0; in && in[i] && i < sizeof x.in - 1; i++) x.in[i] = in[i];
    long rc = sctl_io(fd, SCTLIO_ROUTE, &x);
    if (rc >= 0 && r) *r = x;
    return rc;
}

/* abi 2: a device as SCTLIO_ROUTE names it: its key when that fits (15), else "#" and its id in hex */
static inline void sctl_dev_ref(const struct sctl_item *t, char ref[16])
{
    unsigned n = 0;
    while (t->key[n] && n < 16) n++;
    if (n < 16) { for (unsigned i = 0; i <= n; i++) ref[i] = t->key[i]; return; }
    ref[0] = '#';
    for (int i = 0; i < 8; i++) ref[1 + i] = "0123456789abcdef"[(t->id >> (28 - 4 * i)) & 15];
    ref[9] = 0;
}
/* the device a route's ref names is t (its key, or "#" and its id) */
static inline int sctl_dev_is(const struct sctl_item *t, const char *ref)
{
    char m[16];
    sctl_dev_ref(t, m);
    for (unsigned i = 0; i < 16; i++) { if (m[i] != ref[i]) return 0; if (!m[i]) return 1; }
    return 1;
}

/* the items, at most max: how many.  sctl_get_all: also the devices that are not connected (abi 2; ask STATE first) */
static inline int sctl_get_list(int fd, struct sctl_item *it, int max, uint32_t all)
{
    static struct sctl_list l;
    int n = 0;
    do {
        l.start = (uint32_t)n | all;
        long r = sctl_io(fd, SCTLIO_LIST, &l);
        if (r < 0) return (int)r;
        for (uint32_t i = 0; i < l.n && n < max; i++) it[n++] = l.item[i];
    } while (l.n && n < max && (uint32_t)n < l.total);
    return n;
}
static inline int sctl_get_items(int fd, struct sctl_item *it, int max) { return sctl_get_list(fd, it, max, 0); }
static inline int sctl_get_all(int fd, struct sctl_item *it, int max) { return sctl_get_list(fd, it, max, SCTL_LIST_ALL); }

/* abi 3: the equalizer.  op, index, value, and the names (0: ""); e: the answer (may be 0).  0 or -errno */
static inline long sctl_eq(int fd, int op, int index, int value, const char *name, const char *name2, struct sctl_eq *e)
{
    struct sctl_eq x;
    for (unsigned i = 0; i < sizeof x; i++) ((char *)&x)[i] = 0;
    x.op = op;
    x.index = index;
    x.value = value;
    if (e && op == SCTLEQ_SET) { for (int k = 0; k < SCTL_EQ_BANDS; k++) x.gain[k] = e->gain[k]; x.preamp = e->preamp; }
    for (unsigned i = 0; name && name[i] && i < sizeof x.name - 1; i++) x.name[i] = name[i];
    for (unsigned i = 0; name2 && name2[i] && i < sizeof x.name2 - 1; i++) x.name2[i] = name2[i];
    long rc = sctl_io(fd, SCTLIO_EQ, &x);
    if (rc >= 0 && e) *e = x;
    return rc;
}

/* a level on a meter 0..100: 0 dB is 100, -50 dB and less 0 (6 dB are 12 steps) */
static inline int sctl_meter(int peak)
{
    if (peak < 104) return 0;
    int db = 0, v = peak;                       /* hundredths of a dB below full (straight between the octaves) */
    while (v < 16384) { v <<= 1; db += 602; }
    db += (int)((long)(32767 - v) * 602 / 16384);
    int m = 100 - db / 50;
    return m < 0 ? 0 : m;
}
#endif /* SNDCTL_H */
