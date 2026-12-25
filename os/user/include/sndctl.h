/* sndctl.h -- /dev/snd/dvctl, the one place to see and set the volumes: outputs, inputs,
 * each program, the event sounds (docs/sound-control.md).  Served by dv-sound (user/sound/ctl.c);
 * used by the tray's popup, dv-mixer, Settings, the Task Manager and the `mixer` command.
 * The sctl_* functions at the end are the whole client. */
#ifndef SNDCTL_H
#define SNDCTL_H
#include <stdint.h>
#include "dvsys.h"

#define SNDCTL_DEV   "/dev/snd/dvctl"
#define SCTL_ABI     1
#define SCTL_IOC(dir, nr, sz) (((uint32_t)(dir) << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)'C' << 8) | (nr))

struct sctl_state {
    int32_t  abi;
    uint32_t rev;            /* moves at every change of what LIST says */
    int32_t  ready;          /* 1: a sound chip is there */
    int32_t  nitems;
    uint32_t out, in;        /* the output and the input in use (an item's id), 0: none */
    int32_t  recording;      /* how many programs record now (SCTLF_RECORDS says which) */
    int32_t  pad;
};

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
struct sctl_list {
    uint32_t start;          /* in: the first item wanted */
    uint32_t n;              /* out: how many are in item[] */
    uint32_t total, rev;     /* out */
    struct sctl_item item[SCTL_LIST_N];
};

#define SCTL_VOLUME   1      /* 0..100 */
#define SCTL_MUTE     2      /* 0, 1; -1: the other */
#define SCTL_BALANCE  3      /* -100..100 */
#define SCTL_BOOST    4      /* 0..100 */
#define SCTL_SELECT   5      /* output, input: use this one; id 0: by itself (value: the kind) */
#define SCTL_RESET    6      /* id 0: every program and the events to 100 %, not muted; balance to the middle */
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

typedef char sctl_state_size[sizeof(struct sctl_state) == 32 ? 1 : -1];
typedef char sctl_list_size[sizeof(struct sctl_list) == 1552 ? 1 : -1];
typedef char sctl_set_size[sizeof(struct sctl_set) == 16 ? 1 : -1];
typedef char sctl_levels_size[sizeof(struct sctl_levels) == 328 ? 1 : -1];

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

/* the items, at most max: how many */
static inline int sctl_get_items(int fd, struct sctl_item *it, int max)
{
    static struct sctl_list l;
    int n = 0;
    do {
        l.start = (uint32_t)n;
        long r = sctl_io(fd, SCTLIO_LIST, &l);
        if (r < 0) return (int)r;
        for (uint32_t i = 0; i < l.n && n < max; i++) it[n++] = l.item[i];
    } while (l.n && n < max && (uint32_t)n < l.total);
    return n;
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
