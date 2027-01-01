/* dc_pulse.c -- the sound server for Discord's calls (docs/discord.md, "Sound").
 *
 * Discord's own library for calls (discord_voice) plays and records through PulseAudio and nothing else: without a server its calls are silent both ways.
 * So the process of dv-discord that waits behind the fence (dc_main.c: stay) speaks as much of PulseAudio's protocol as that library and Chromium ask for,
 * version 13 of it: playing, recording, the lists of devices, latency.  Each stream is one stream of the ALSA card, which is dv-sound's.
 *
 * WHAT IT HAS AND WHAT NOT.  It is behind the same fence as Discord: it opens the devices that Discord may open itself (the ALSA card), and nothing else.  The system's
 * volume, the microphone's level and the system's defaults are the owner's: asked to change them it says "access denied".  A stream's own volume is its own (it only
 * makes quieter).  What other programs play cannot be recorded.  Everything else: "not supported".
 * sounddevs: every output dv-sound has is a sink and every input a source ("devios-out.<key>", "devios-in.<key>", described by their friendly names), as the
 * card names them (its subdevices: alsa.c); the system's defaults are @DEFAULT_SINK@ and @DEFAULT_SOURCE@ and are named by the server's info.  A stream that asks
 * for a device opens that subdevice (PCM_PREFER_SUBDEVICE on controlC0, then the PCM), so Discord's own Voice settings pick the headset's microphone; one that asks
 * for none (or for the old "devios-out"/"devios-in") follows the default.  Devices that come and go, and a new default, are told to those who subscribed.  An
 * older dv-sound without the subdevices: one sink and one source by the old names, as before.
 *
 * WHO TALKS TO IT may have been taken over.  Every length and tag is looked at before it is used (struct rd: once something is wrong all that follows is 0, and
 * the connection ends).  Limits: 8 connections, 8 streams, 16 KB for a message, 256 KB waiting for a connection that does not read, 512 KB for a stream.
 *
 * No floating point: DeviOS's compiler has none, so samples of that kind are taken apart as numbers. */
#include "discord.h"

#define NR_socket   41
#define NR_connect  42
#define NR_bind     49
#define NR_listen   50
#define NR_accept4 288
#define NR_ioctl    16
#define NR_clock_gettime 228

enum { NCL = 8, NST = 8, PK_MAX = 16384, OUT_MAX = 256 * 1024, REC_WAIT = 64 * 1024, RING_MAX = 512 * 1024, BLOCK_MAX = 1024 * 1024 };
enum { VERSION = 13, NORM = 0x10000 };
enum { E_ACCESS = 1, E_COMMAND = 2, E_INVALID = 3, E_NOENTITY = 5, E_PROTOCOL = 7, E_VERSION = 17, E_TOOLARGE = 18, E_NOTSUPPORTED = 19 };
enum { C_ERROR = 0, C_REPLY = 2, C_PLAY = 3, C_PLAY_END, C_REC, C_REC_END, C_AUTH = 8, C_NAME, C_FIND_SINK, C_FIND_SOURCE, C_DRAIN, C_PLAY_LATENCY = 14,
       C_SERVER = 20, C_SINK, C_SINKS, C_SOURCE, C_SOURCES, C_INPUT = 29, C_INPUTS, C_SUBSCRIBE = 35, C_SINK_VOL, C_INPUT_VOL, C_SOURCE_VOL, C_SINK_MUTE, C_SOURCE_MUTE,
       C_PLAY_CORK, C_PLAY_FLUSH, C_PLAY_TRIGGER, C_PLAY_NAME = 46, C_REC_NAME, C_REC_LATENCY = 57, C_REC_CORK, C_REC_FLUSH, C_PREBUF, C_REQUEST, C_OVERFLOW, C_UNDERFLOW,
       C_PLAY_KILLED, C_REC_KILLED, C_INPUT_MUTE = 69, C_PLAY_ATTR = 72, C_REC_ATTR, C_STARTED = 86 };
#define NONE 0xFFFFFFFFu
#define OUT_NAME "devios-out"
#define IN_NAME  "devios-in"

struct cl { int fd, hn, authed, bad; uint8_t hd[20]; uint32_t len, got, ch, sub; uint8_t *pk, *out; uint32_t on, op; };   /* sub: its subscription */
struct st {
    int used, cap, corked, filling, muted, pcm, broken;
    struct cl *c;
    uint32_t fmt, ch, rate, fsz, vol;                   /* fsz: bytes of a frame */
    uint8_t *ring;                                      /* playing: what it wrote; recording: a piece that is not full yet */
    uint32_t size, rp, len, tlen, preb, minr, frag, asked, draining, drain_tag;
    uint64_t wr, rd;                                    /* bytes since the start */
    uint32_t q, aim, played;                            /* discord-fix: frames the card held at the last look, what it is to hold, it has played */
    uint64_t calm_t, hold_t;                            /* discord-delay: since when no dry-out (the aim comes down); since when an idle card waits to start */
    uint32_t drys, dry_n;                               /* watch: how many times the card ran dry under it, and how many since the last line */
    uint64_t gave_ns, dry_ns;                           /* watch: when it last gave the card samples, when the last dry-out line was */
    uint64_t quiet_ns;                                  /* watch: a recording stream -- when the card last gave it anything */
    uint32_t frac; int16_t a[2], b[2];                  /* between two frames, when the rates differ */
    char dkey[64];                                      /* sounddevs: the device it asked for, "" the default */
};
static struct cl cls[NCL];
static struct st sts[NST];
static int lfd = -1;

/* ------------------------------------------------------------ the sound card */
/* discord-fix: the card keeps 100 ms queued (PCM_AIM) at first, and 20 ms more after each time it ran dry, up to 200 ms (PCM_AIM_MAX), as PulseAudio
 * raises its watermark; it was always 30 ms in a buffer of 40. Pid P closed ...: 116736 frames, 114 underruns"): Discord's calls stuttered.  What Discord
 * is told about the delay (C_PLAY_LATENCY) is the card's queue, so its echo cancelling and its own buffer follow it */
enum { PCM_PERIOD = 480, PCM_BUF = 12480, PCM_AIM = 4800, PCM_AIM_STEP = 960, PCM_AIM_MAX = 9600, PCM_CAPBUF = 7680 };
/* discord-room (calls on this PC, watch-snd and watch-discord): the watermark reached its ceiling of 200 ms and the
 * card still ran dry three times a second -- 87 dry-outs in 26 s, each about 65 ms of silence, and every dry-out said "Discord
 * gave samples 30 to 55 ms ago".  So the shortfall is not a few milliseconds of jitter: Discord's samples come in bursts, and a
 * card of 260 ms with 200 ms of it aimed has only 60 ms to spare, which a burst lands outside.  The card is now 520 ms and the
 * ceiling 400 ms, so a burst has somewhere to land.  The delay Discord is told (C_PLAY_LATENCY) is the card's own queue, so its
 * echo cancelling and its own buffer follow this up by themselves. */
#define PCM_BUF_BIG   ((uint32_t)(48000ull * 520 / 1000))
#define PCM_AIM_BIG   ((uint32_t)(48000ull * 400 / 1000))
/* the aim only ever grew, so a call that ran dry a few times early (right after a start,
 * when the machine is busiest) kept ~200 ms of delay for its whole length; PulseAudio lowers its watermark again.  Now it is PCM_AIM_STEP less
 * after PCM_CALM_MS without a dry-out, never below PCM_AIM.  And an idle card (a stream's start, or after a dry-out) starts only once the aim is
 * buffered, or after PCM_HOLD_MS */
enum { PCM_CALM_MS = 25000, PCM_HOLD_MS = 60 };
#ifndef DC_PULSE_TEST
static void iv(uint32_t *hp, int p, uint32_t lo, uint32_t hi) { uint32_t *v = hp + (260 + (p - 8) * 12) / 4; v[0] = lo; v[1] = hi; v[2] = lo == hi ? 4 : 0; }
static int pcm_open(int cap, int sub)                   /* sub: the card's subdevice (sounddevs), 0 the default */
{
    static uint32_t hp[152];                            /* snd_pcm_hw_params, 608 bytes */
    static uint64_t sw[17];                             /* snd_pcm_sw_params, 136 bytes */
    int cfd = sub > 0 ? dv_open("/dev/snd/controlC0", 0 | DV_O_CLOEXEC, 0) : -1;
    if (cfd >= 0) { int32_t v = sub; dv_syscall(NR_ioctl, cfd, 0x40045532, (long)&v, 0, 0, 0); }     /* PCM_PREFER_SUBDEVICE: for this process's next open */
    int fd = dv_open(cap ? "/dev/snd/pcmC0D0c" : "/dev/snd/pcmC0D0p", 2 | DV_O_NONBLOCK | DV_O_CLOEXEC, 0);
    if (cfd >= 0) dv_close(cfd);
    if (fd < 0) return fd;
    memset(hp, 0, sizeof hp);
    memset(sw, 0, sizeof sw);
    hp[1] = 1u << 3; hp[9] = 1u << 2; hp[17] = 1;       /* read and written, signed 16 bits, plain */
    for (int p = 8; p < 20; p++) iv(hp, p, 0, NONE);
    iv(hp, 10, 2, 2); iv(hp, 11, 48000, 48000); iv(hp, 13, PCM_PERIOD, PCM_PERIOD); iv(hp, 17, cap ? PCM_CAPBUF : PCM_BUF_BIG, cap ? PCM_CAPBUF : PCM_BUF_BIG);
    hp[128] = NONE;
    long r = dv_syscall(NR_ioctl, fd, 0xC2604111, (long)hp, 0, 0, 0);
    ((uint32_t *)sw)[1] = 1;
    sw[2] = PCM_PERIOD; sw[3] = 1; sw[4] = PCM_PERIOD; sw[5] = 1ull << 62;      /* wakes, starts by itself; it stops when dry by itself */
    if (!cap) sw[5] = PCM_BUF_BIG;
    if (r >= 0) r = dv_syscall(NR_ioctl, fd, 0xC0884113, (long)sw, 0, 0, 0);
    if (r >= 0) r = dv_syscall(NR_ioctl, fd, 0x4140, 0, 0, 0, 0);
    if (r < 0) { dv_close(fd); return (int)r; }
    return fd;
}
static void pcm_close(int fd) { dv_close(fd); }
static int pcm_there(void)                              /* is there an input to record from?  The card says so, nothing is opened for recording */
{
    static uint32_t info[72];                           /* snd_pcm_info, 288 bytes: device 0, subdevice 0, stream 1 */
    int fd = dv_open("/dev/snd/controlC0", 0 | DV_O_CLOEXEC, 0);
    if (fd < 0) return 0;
    info[0] = info[1] = 0;
    info[2] = 1;
    long r = dv_syscall(NR_ioctl, fd, 0xC1205531, (long)info, 0, 0, 0);
    dv_close(fd);
    return r >= 0;
}
/* sounddevs: the card's devices of one way (its subdevices 1..: dv-sound's outputs or inputs in their order), the default's key (subdevice 0's
 * reserved bytes): how many, 0 an older dv-sound without them, -1 no card */
static int pcm_devs(int cap, char (*key)[64], char (*name)[80], int *sub, int max, char *dflt)
{
    static uint32_t info[72];
    int fd = dv_open("/dev/snd/controlC0", 0 | DV_O_CLOEXEC, 0), n = 0;
    uint32_t total = 1;
    if (fd < 0) return -1;
    for (uint32_t k = 0; k < total && n < max; k++) {
        memset(info, 0, sizeof info);
        info[1] = k; info[2] = (uint32_t)cap;
        if (dv_syscall(NR_ioctl, fd, 0xC1205531, (long)info, 0, 0, 0) < 0) { if (!k) n = -1; break; }
        const char *b = (const char *)info;
        if (!k) { total = KMIN(info[50], 32u); strlcpy(dflt, b + 224, 64); if (info[1] != 0 || b[224] == 0) total = 1; continue; }   /* an older dv-sound: one */
        strlcpy(key[n], b + 16, 64);
        strlcpy(name[n], b + 80, 80);
        sub[n++] = (int)k;
    }
    dv_close(fd);
    return n;
}
static long pcm_delay(int fd)                           /* frames not heard yet, or not read yet; -EPIPE: it has run dry */
{
    int64_t d = 0;
    long r = dv_syscall(NR_ioctl, fd, 0x80084121, (long)&d, 0, 0, 0);
    return r < 0 ? r : d < 0 ? 0 : d;
}
static long pcm_again(int fd) { return dv_syscall(NR_ioctl, fd, 0x4140, 0, 0, 0, 0); }
static long pcm_move(int fd, int cap, int16_t *f, uint32_t n)
{
    struct { int64_t res; void *buf; uint64_t n; } x = { 0, f, n };
    long r = dv_syscall(NR_ioctl, fd, cap ? 0x80184151 : 0x40184150, (long)&x, 0, 0, 0);
    return r == -EAGAIN ? 0 : r < 0 ? r : (long)x.res;
}
#else
#include "pulse_fake.h"                                 /* this PC, no sound card */
#define bus_fds(q, cap) 0                               /* ... and the sound server alone, without the bus (dc_bus.c) */
#define bus_ready(q, n) ((void)0)
#ifndef PULSE_FAKE_DEVS                                 /* an older fake: no devices of its own */
static int pcm_devs(int cap, char (*key)[64], char (*name)[80], int *sub, int max, char *dflt) { (void)cap; (void)key; (void)name; (void)sub; (void)max; dflt[0] = 0; return 0; }
#define pcm_open(cap, sub) pcm_open(cap)
#endif
#endif

/* ------------------------------------------------------------ the devices (sounddevs) */
enum { NDEV = 16, DEV_LOOK_MS = 1000, DEV_ASK_MS = 200 };
enum { F_SINK = 0, F_SOURCE = 1, F_SERVER = 7, E_NEW = 0, E_CHANGE = 0x10, E_REMOVE = 0x20, C_EVENT = 66 };
struct pdev { int used, there, sub; uint32_t idx; char key[64], name[80], pa[80]; };
static struct pdev pd[2][NDEV];                         /* [0] sinks, [1] sources; idx stays while this server runs */
static char pd_dflt[2][64];
static int pd_old[2];                                   /* an older dv-sound: one device, by the old names */
static uint32_t pd_next = 1;
static uint64_t pd_looked;
static void events(uint32_t ev, uint32_t idx);
static void devs_look(int force)
{
    static char key[NDEV][64], name[NDEV][80];
    static int sub[NDEV];
    uint64_t now = clock_ms();
    if (pd_looked && now - pd_looked < (force ? (uint64_t)DEV_ASK_MS : (uint64_t)DEV_LOOK_MS)) return;
    pd_looked = now;
    for (int cap = 0; cap < 2; cap++) {
        char dflt[64];
        int n = pcm_devs(cap, key, name, sub, NDEV, dflt), was = pd_old[cap];
        pd_old[cap] = n == 0 && (!cap || pcm_there());
        if (n == 0 && pd_old[cap]) {                    /* one by the old names */
            strlcpy(key[0], "", 64);
            strlcpy(name[0], cap ? "Microphone" : "DeviOS sound", 80);
            sub[0] = 0;
            n = 1;
            strlcpy(dflt, "", 64);
        }
        if (n < 0) n = 0;
        for (int i = 0; i < NDEV; i++) {
            if (pd[cap][i].used && was != pd_old[cap]) { events((uint32_t)(cap ? F_SOURCE : F_SINK) | E_REMOVE, pd[cap][i].idx); pd[cap][i].used = 0; }   /* dv-sound changed its kind */
            pd[cap][i].there = 0;
        }
        for (int j = 0; j < n; j++) {
            struct pdev *d = 0;
            for (int i = 0; i < NDEV && !d; i++) if (pd[cap][i].used && !strcmp(pd[cap][i].key, key[j])) d = &pd[cap][i];
            if (!d) {
                for (int i = 0; i < NDEV && !d; i++) if (!pd[cap][i].used) d = &pd[cap][i];
                if (!d) break;
                memset(d, 0, sizeof *d);
                d->used = 1;
                d->idx = pd_next++;
                strlcpy(d->key, key[j], sizeof d->key);
                if (pd_old[cap]) strlcpy(d->pa, cap ? IN_NAME : OUT_NAME, sizeof d->pa);
                else ksnprintf(d->pa, sizeof d->pa, "%s.%s", cap ? IN_NAME : OUT_NAME, key[j]);
                events((uint32_t)(cap ? F_SOURCE : F_SINK) | E_NEW, d->idx);
            } else if (strcmp(d->name, name[j])) events((uint32_t)(cap ? F_SOURCE : F_SINK) | E_CHANGE, d->idx);
            strlcpy(d->name, name[j], sizeof d->name);
            d->there = 1;
            d->sub = sub[j];
        }
        for (int i = 0; i < NDEV; i++)
            if (pd[cap][i].used && !pd[cap][i].there) { events((uint32_t)(cap ? F_SOURCE : F_SINK) | E_REMOVE, pd[cap][i].idx); pd[cap][i].used = 0; }
        if (strcmp(dflt, pd_dflt[cap])) { strlcpy(pd_dflt[cap], dflt, 64); events(F_SERVER | E_CHANGE, NONE); }
    }
}
static struct pdev *dev_by(int cap, uint32_t idx, const char *nm)       /* by index or name; 0 none */
{
    for (int i = 0; i < NDEV; i++) {
        struct pdev *d = &pd[cap][i];
        if (d->used && ((idx != NONE && d->idx == idx) || (nm && !strcmp(nm, d->pa)))) return d;
    }
    return 0;
}
static struct pdev *dev_dflt(int cap)                   /* the default now; 0 none */
{
    struct pdev *f = 0;
    for (int i = 0; i < NDEV; i++) {
        struct pdev *d = &pd[cap][i];
        if (!d->used) continue;
        if (pd_old[cap] || !strcmp(d->key, pd_dflt[cap])) return d;
        if (!f || d->sub < f->sub) f = d;
    }
    return f;
}
static int is_dflt_name(int cap, const char *nm) { return !nm || !*nm || !strcmp(nm, cap ? "@DEFAULT_SOURCE@" : "@DEFAULT_SINK@") || !strcmp(nm, cap ? IN_NAME : OUT_NAME); }
static int any_dev(int cap) { for (int i = 0; i < NDEV; i++) if (pd[cap][i].used) return 1; return 0; }
static int sub_of(const struct st *s)                   /* the card's subdevice for a stream now: 0 the default (or its device is gone) */
{
    for (int i = 0; s->dkey[0] && i < NDEV; i++) if (pd[s->cap][i].used && !strcmp(pd[s->cap][i].key, s->dkey)) return pd[s->cap][i].sub;
    return 0;
}
static struct pdev *dev_of_st(const struct st *s)       /* what to say a stream plays on */
{
    for (int i = 0; s->dkey[0] && i < NDEV; i++) if (pd[s->cap][i].used && !strcmp(pd[s->cap][i].key, s->dkey)) return &pd[s->cap][i];
    return dev_dflt(s->cap);
}

/* ------------------------------------------------------------ messages */
struct rd { const uint8_t *p; uint32_t n; int bad; };
static const uint8_t *rd_take(struct rd *r, uint32_t n)
{
    static const uint8_t zero[2 + 4 * 32];
    if (r->bad || n > r->n) { r->bad = 1; return zero; }
    r->p += n; r->n -= n;
    return r->p - n;
}
static int rd_tag(struct rd *r, int t) { if (*rd_take(r, 1) != t) r->bad = 1; return !r->bad; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t rd_u32(struct rd *r) { return rd_tag(r, 'L') ? be32(rd_take(r, 4)) : 0; }
static int rd_bool(struct rd *r) { int c = *rd_take(r, 1); if (c != '0' && c != '1') r->bad = 1; return !r->bad && c == '1'; }
static const char *rd_str(struct rd *r)                 /* 0: none; it ends inside the message */
{
    int c = *rd_take(r, 1);
    const char *s = (const char *)r->p;
    uint32_t i = 0;
    if (c != 't') { if (c != 'N') r->bad = 1; return 0; }
    while (i < r->n && s[i]) i++;
    if (i == r->n) { r->bad = 1; return 0; }
    rd_take(r, i + 1);
    return s;
}
static uint32_t rd_vol(struct rd *r)                    /* the loudest of its channels */
{
    uint32_t n = rd_tag(r, 'v') ? *rd_take(r, 1) : 0, m = 0;
    if (!n || n > 32) { r->bad = 1; return 0; }
    const uint8_t *p = rd_take(r, 4 * n);
    for (uint32_t i = 0; i < n && !r->bad; i++) m = KMAX(m, be32(p + 4 * i));
    return KMIN(m, (uint32_t)NORM);
}
static void rd_props(struct rd *r)                      /* what a program says about itself: not needed */
{
    if (!rd_tag(r, 'P')) return;
    while (!r->bad && rd_str(r)) {
        uint32_t n = rd_u32(r);
        if (!rd_tag(r, 'x') || be32(rd_take(r, 4)) != n) r->bad = 1;
        rd_take(r, n);
    }
}

static struct { uint8_t b[4096]; uint32_t n; int full; } w;
static void w_raw(const void *p, uint32_t n) { if (n > sizeof w.b - w.n) { w.full = 1; return; } memcpy(w.b + w.n, p, n); w.n += n; }
static void w_8(uint32_t v) { uint8_t b = (uint8_t)v; w_raw(&b, 1); }
static void w_be(uint32_t v) { uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; w_raw(b, 4); }
static void w_u32(uint32_t v) { w_8('L'); w_be(v); }
static void w_64(int tag, uint64_t v) { w_8((uint32_t)tag); w_be((uint32_t)(v >> 32)); w_be((uint32_t)v); }
static void w_bool(int v) { w_8(v ? '1' : '0'); }
static void w_str(const char *s) { if (!s) { w_8('N'); return; } w_8('t'); w_raw(s, (uint32_t)strlen(s) + 1); }
static void w_spec(uint32_t fmt, uint32_t ch, uint32_t rate) { w_8('a'); w_8(fmt); w_8(ch); w_be(rate); }
static void w_map(uint32_t ch) { w_8('m'); w_8(ch); if (ch == 1) w_8(0); else { w_8(1); w_8(2); } }        /* mono; left and right */
static void w_vol(uint32_t ch, uint32_t v) { w_8('v'); w_8(ch); for (uint32_t i = 0; i < ch; i++) w_be(v); }
static void w_begin(uint32_t cmd, uint32_t tag) { w.n = 0; w.full = 0; w_u32(cmd); w_u32(tag); }

static void queue(struct cl *c, uint32_t ch, const uint8_t *p, uint32_t n)
{
    if (c->bad) return;
    if (c->op && (c->on == c->op || c->on + n + 20 > OUT_MAX)) { memmove(c->out, c->out + c->op, c->on - c->op); c->on -= c->op; c->op = 0; }
    if (c->on + n + 20 > OUT_MAX) { c->bad = 1; return; }
    uint32_t h[5] = { n, ch, 0, 0, 0 };
    for (int i = 0; i < 5; i++) { uint8_t *o = c->out + c->on; o[0] = (uint8_t)(h[i] >> 24); o[1] = (uint8_t)(h[i] >> 16); o[2] = (uint8_t)(h[i] >> 8); o[3] = (uint8_t)h[i]; c->on += 4; }
    memcpy(c->out + c->on, p, n);
    c->on += n;
}
static void w_end(struct cl *c) { if (w.full) c->bad = 1; else queue(c, NONE, w.b, w.n); }
/* what the server refuses, the streams it
 * makes and the connections that end, in the app's log.  Numbers and the device's key only: no names Discord gives, no text */
static uint32_t cur_cmd, n_said;
#define SAY(...) do { if (n_said < 200) { n_said++; klog(KLOG_INFO, __VA_ARGS__); } } while (0)
/* watch-discord: the sound's own story, on its own budget.  SAY's 200 lines are spent on connections and refusals, so a long
 * call that stutters said nothing about the stutter; these lines have their own 400 and are about the card and the watermark. */
static uint32_t n_watch;
#define WATCH(...) do { if (n_watch < 400) { n_watch++; klog(KLOG_INFO, __VA_ARGS__); } } while (0)
static void fail(struct cl *c, uint32_t tag, uint32_t why)
{
    SAY("discord: pulse: connection %d: command %u refused (error %u)", (int)(c - cls), cur_cmd, why);
    w_begin(C_ERROR, tag); w_u32(why); w_end(c);
}
static void done(struct cl *c, uint32_t tag) { w_begin(C_REPLY, tag); w_end(c); }
static void tell(struct st *s, uint32_t cmd, int more, uint32_t v) { w_begin(cmd, NONE); w_u32((uint32_t)(s - sts)); if (more) w_u32(v); w_end(s->c); }
static void events(uint32_t ev, uint32_t idx)           /* to every connection that subscribed to that kind */
{
    uint32_t f = ev & 0xF, mask = f == F_SINK ? 0x1 : f == F_SOURCE ? 0x2 : f == F_SERVER ? 0x80 : 0;
    for (int i = 0; i < NCL; i++) {
        struct cl *c = &cls[i];
        if (c->fd < 0 || !c->authed || !(c->sub & mask)) continue;
        w_begin(C_EVENT, NONE); w_u32(ev); w_u32(idx); w_end(c);
    }
}

/* ------------------------------------------------------------ samples */
static int f_to_s(uint32_t u)                           /* a float, -1 to 1, as 16 bits */
{
    int e = (int)(u >> 23 & 255), sh = 135 - e, v;
    uint32_t m = (u & 0x7FFFFF) | 0x800000;
    if (e == 255 && (u & 0x7FFFFF)) return 0;           /* no number */
    if (e >= 127) return u >> 31 ? -32768 : 32767;
    if (sh > 24) return 0;
    v = (int)((m + (1u << (sh - 1))) >> sh);
    return u >> 31 ? -v : KMIN(v, 32767);
}
static uint32_t s_to_f(int v)
{
    uint32_t a = (uint32_t)(v < 0 ? -v : v), k = 0;
    if (!a) return 0;
    while (a >> (k + 1)) k++;
    return (v < 0 ? 1u << 31 : 0) | (112 + k) << 23 | ((a << (23 - k)) & 0x7FFFFF);
}
static void ring_take(struct st *s, int16_t *o)         /* one frame of what it wrote, as two channels */
{
    uint8_t f[8];
    uint32_t v[2] = { 0, 0 };
    for (uint32_t i = 0; i < s->fsz; i++) { f[i] = s->ring[s->rp]; if (++s->rp == s->size) s->rp = 0; }
    s->len -= s->fsz;
    s->rd += s->fsz;
    for (uint32_t c = 0; c < s->ch; c++) {
        if (s->fmt == 3) o[c] = (int16_t)(f[2 * c] | f[2 * c + 1] << 8);
        else { memcpy(&v[c], f + 4 * c, 4); o[c] = (int16_t)f_to_s(v[c]); }
    }
    if (s->ch == 1) o[1] = o[0];
}
static uint32_t gain(const struct st *s) { uint64_t v = s->muted ? 0 : s->vol; return (uint32_t)((v * v >> 16) * v >> 16); }        /* PulseAudio's volumes are cubic */
static int16_t between(int a, int b, uint32_t frac) { return (int16_t)(a + (int)(((int64_t)(b - a) * frac) >> 16)); }

/* ------------------------------------------------------------ streams */
static void st_free(struct st *s)
{
    if (s->used && !s->cap)                             /* watch: what a stream did while it lived */
        WATCH("discord: pulse: stream %u ends: %llu frames written, %u dry-outs, the card held %u ms at the end",
              (uint32_t)(s - sts), (unsigned long long)(s->fsz ? s->wr / s->fsz : 0), s->drys, s->aim * 1000 / 48000);
    if (s->pcm >= 0) pcm_close(s->pcm);
    kmfree(s->ring);
    memset(s, 0, sizeof *s);
    s->pcm = -1;
}
/* discord-mic: said in the app's log (the stream's number and the card's error only): a stream that ends here right after it was made is a
 * microphone or a call without sound, and WebRTC waits for READY without a time limit (a FAILED in between is never READY) */
static void st_kill(struct st *s, long why)
{
    SAY("discord: pulse: connection %d: %s stream %u ended by the server: the card said %ld", (int)(s->c - cls), s->cap ? "recording" : "playing",
        (uint32_t)(s - sts), why);
    tell(s, s->cap ? C_REC_KILLED : C_PLAY_KILLED, 0, 0);
    st_free(s);
}

/* discord-fix: how much it may write.  What it has here, what it was asked for and what the card still holds of it is kept at its tlength, but at least
 * the card's aim and AHEAD_MS more: Discord's library asks for 20 ms in all (WebRTC's PulseAudio part), Chromium for three of its buffers, and with only that a program that is
 * itself woken 30 ms late (as anything on DeviOS can be) has nothing left to give when the card needs it.  The 20 ms were also counted without what the
 * card held, so the card was all there was */
#define AHEAD_MS 80
static void ask_more(struct st *s, int now)
{
    uint32_t sec = s->rate * s->fsz, aim = KMAX(s->tlen, (uint32_t)((uint64_t)s->aim * s->rate / 48000) * s->fsz + sec / 1000 * AHEAD_MS);
    uint32_t card = (uint32_t)((uint64_t)s->q * s->rate / 48000) * s->fsz;
    uint32_t have = s->len + s->asked + card, miss = have < aim ? aim - have : 0;
    miss -= miss % s->fsz;
    if (!miss || (miss < s->minr && !now)) return;
    s->asked += miss;
    tell(s, C_REQUEST, 1, miss);
}

static void play(struct st *s)
{
    static int16_t o[2 * PCM_BUF_BIG];
    if (s->filling && !s->corked && s->len >= s->fsz && (s->len >= s->preb || s->draining)) { s->filling = 0; tell(s, C_STARTED, 0, 0); }
    if (s->draining && s->filling && s->len < s->fsz) { s->draining = 0; done(s->c, s->drain_tag); }
    if (s->corked || s->filling) { ask_more(s, 0); return; }
    if (s->pcm < 0 && (s->pcm = pcm_open(0, sub_of(s))) < 0) { st_kill(s, s->pcm); return; }
    long q = pcm_delay(s->pcm);
    if (q < 0) { if (q != -EPIPE || pcm_again(s->pcm) < 0) { st_kill(s, q); return; } q = 0; }
    uint64_t now = clock_ms();
    if (!q && s->played) {                              /* it ran dry: hold more from now on, once a dry */
        s->played = 0;
        s->drys++;
        if (s->aim < PCM_AIM_BIG) s->aim += PCM_AIM_STEP;
        s->calm_t = now;
        if (s->drys <= 5 || now - s->dry_ns >= 1000) {  /* watch: the first few, then at most one a second with the rest counted */
            uint64_t ago = s->gave_ns ? now - s->gave_ns : 0;
            WATCH("discord: pulse: stream %u ran dry (%u times, %u since the last line): the card holds %u ms now, Discord gave samples %llu ms ago",
                  (uint32_t)(s - sts), s->drys, s->drys - s->dry_n, s->aim * 1000 / 48000, (unsigned long long)ago);
            s->dry_ns = now; s->dry_n = s->drys;
        }
    } else if (s->aim > PCM_AIM && now - s->calm_t >= PCM_CALM_MS) {
        s->aim -= PCM_AIM_STEP; s->calm_t = now;        /* calm: back down */
        WATCH("discord: pulse: stream %u is calm: the card holds %u ms now", (uint32_t)(s - sts), s->aim * 1000 / 48000);
    }
    if (!q && !s->played && !s->draining) {             /* an idle card starts with the aim queued, or after PCM_HOLD_MS */
        uint32_t want = (uint32_t)((uint64_t)s->aim * s->rate / 48000) * s->fsz;
        if (s->len < want) {
            if (!s->hold_t) s->hold_t = now ? now : 1;
            if (now - s->hold_t < PCM_HOLD_MS) { ask_more(s, 0); return; }
        }
    }
    s->hold_t = 0;
    s->q = (uint32_t)q;
    uint32_t n = 0, room = q < s->aim ? s->aim - (uint32_t)q : 0, step = (uint32_t)((uint64_t)s->rate * 65536 / 48000), g = gain(s);
    for (; n < room; n++, s->frac += step) {
        while (s->frac >= 65536 && s->len >= s->fsz) { s->a[0] = s->b[0]; s->a[1] = s->b[1]; ring_take(s, s->b); s->frac -= 65536; }
        if (s->frac >= 65536) break;
        for (int c = 0; c < 2; c++) o[2 * n + (uint32_t)c] = (int16_t)(((int64_t)between(s->a[c], s->b[c], s->frac) * g) >> 16);
    }
    for (uint32_t at = 0; at < n; ) {
        long r = pcm_move(s->pcm, 0, o + 2 * at, n - at);
        if (r == -EPIPE && pcm_again(s->pcm) >= 0) continue;
        if (r < 0) { st_kill(s, r); return; }
        if (!r) break;
        at += (uint32_t)r;
        s->q += (uint32_t)r;
        s->played = 1;
        s->gave_ns = now;                               /* watch: when the card last got samples from here */
    }
    if (!n && !q && s->len < s->fsz) {                  /* dry */
        if (s->draining) { s->draining = 0; done(s->c, s->drain_tag); }
        if (s->preb) { s->filling = 1; tell(s, C_UNDERFLOW, 0, 0); }
    }
    ask_more(s, 0);
}

static void rec_put(struct st *s, const int16_t *f)     /* one frame of the input; a piece that is full goes out */
{
    int v[2] = { f[0], f[1] };
    if (s->ch == 1) v[0] = (f[0] + f[1]) / 2;
    for (uint32_t c = 0; c < s->ch; c++) {
        uint32_t x = s_to_f(v[c]);
        if (s->fmt == 3) { s->ring[s->len++] = (uint8_t)v[c]; s->ring[s->len++] = (uint8_t)(v[c] >> 8); }
        else { memcpy(s->ring + s->len, &x, 4); s->len += 4; }
    }
    s->wr += s->fsz;
    if (s->len < s->frag) return;
    if (s->c->on - s->c->op < REC_WAIT) { queue(s->c, (uint32_t)(s - sts), s->ring, s->len); s->rd += s->len; }      /* one that does not read loses it */
    else s->wr -= s->len;
    s->len = 0;
}
static void record(struct st *s)
{
    static int16_t in[2 * 960];
    if (s->corked) return;
    if (s->pcm < 0 && (s->pcm = pcm_open(1, sub_of(s))) < 0) { st_kill(s, s->pcm); return; }
    uint64_t now = clock_ms();                          /* watch: a stream that is open and not corked but hears nothing */
    if (!s->quiet_ns) s->quiet_ns = now;
    else if (now - s->quiet_ns > 1000) {
        WATCH("discord: pulse: stream %u records, but the card gave it nothing for %llu ms", (uint32_t)(s - sts),
              (unsigned long long)(now - s->quiet_ns));
        s->quiet_ns = now;
    }
    uint32_t step = (uint32_t)(48000ull * 65536 / s->rate);
    for (int turn = 0; turn < 4; turn++) {
        long n = pcm_move(s->pcm, 1, in, 960);
        if (n == -EPIPE && pcm_again(s->pcm) >= 0) return;
        if (n < 0) { st_kill(s, n); return; }
        if (n > 0) s->quiet_ns = clock_ms();
        for (long i = 0; i < n; i++) {
            s->a[0] = s->b[0]; s->a[1] = s->b[1]; s->b[0] = in[2 * i]; s->b[1] = in[2 * i + 1];
            for (; s->frac < 65536; s->frac += step) { int16_t f[2] = { between(s->a[0], s->b[0], s->frac), between(s->a[1], s->b[1], s->frac) }; rec_put(s, f); }
            s->frac -= 65536;
        }
        if (n < 960) return;
    }
}

static uint32_t size_or(uint32_t v, uint32_t dflt, uint32_t lo, uint32_t hi, uint32_t fsz) { v = v == NONE ? dflt : v; v = KMAX(lo, KMIN(v, hi)); return KMAX(v - v % fsz, fsz); }
static void attrs(struct st *s, uint32_t maxl, uint32_t tlen, uint32_t preb, uint32_t minr)
{
    uint32_t sec = s->rate * s->fsz, f = s->fsz;
    maxl = size_or(maxl, s->size, 4 * f, s->size, f);
    s->tlen = size_or(tlen, 2 * sec, 2 * f, maxl, f);
    s->minr = size_or(minr, sec / 50, f, s->tlen / 2, f);
    s->preb = preb ? size_or(preb, s->tlen, f, s->tlen - s->minr + f, f) : 0;
}

/* playing: C_PLAY, recording: C_REC */
static void st_new(struct cl *c, uint32_t tag, struct rd *r, int cap)
{
    uint32_t a[4], fmt, ch, rate, dev, vol = NORM, direct = NONE;
    struct st *s = 0;
    if (!rd_tag(r, 'a')) return;
    const uint8_t *p = rd_take(r, 6);
    fmt = p[0]; ch = p[1]; rate = be32(p + 2);
    if (!rd_tag(r, 'm')) return;
    uint32_t m = *rd_take(r, 1);
    if (m > 32) { r->bad = 1; return; }
    rd_take(r, m);
    dev = rd_u32(r);
    const char *name = rd_str(r);
    a[0] = rd_u32(r);                                   /* the most it wants kept */
    int corked = rd_bool(r), muted = 0;
    a[1] = rd_u32(r);                                   /* playing: how much is to wait; recording: how much at once */
    if (!cap) { a[2] = rd_u32(r); a[3] = rd_u32(r); rd_u32(r); vol = rd_vol(r); }
    for (int i = 0; i < 7; i++) rd_bool(r);
    int b = rd_bool(r);                                 /* muted; recording: peaks only */
    if (!cap) muted = b;
    rd_bool(r);
    rd_props(r);
    if (cap) direct = rd_u32(r);
    if (r->bad) return;
    devs_look(1);
    struct pdev *want = dev != NONE ? dev_by(cap, dev, 0) : is_dflt_name(cap, name) ? 0 : dev_by(cap, NONE, name);
    if ((dev != NONE || !is_dflt_name(cap, name)) && !want) { fail(c, tag, E_NOENTITY); return; }
    if (!any_dev(cap)) { fail(c, tag, E_NOENTITY); return; }
    if (ch != m || !ch || ch > 2 || (fmt != 3 && fmt != 5) || rate < 4000 || rate > 192000 || direct != NONE || (cap && b)) { fail(c, tag, E_NOTSUPPORTED); return; }
    for (int i = 0; i < NST && !s; i++) if (!sts[i].used) s = &sts[i];
    if (!s) { fail(c, tag, E_TOOLARGE); return; }
    s->fsz = ch * (fmt == 3 ? 2 : 4);
    s->size = cap ? 32768 : RING_MAX;
    if (!(s->ring = kmalloc(s->size + 16))) { fail(c, tag, E_TOOLARGE); return; }
    s->used = 1; s->c = c; s->cap = cap; s->fmt = fmt; s->ch = ch; s->rate = rate; s->corked = corked; s->muted = muted; s->vol = vol; s->pcm = -1;
    s->filling = 1; s->frac = cap ? 0 : 65536; s->aim = PCM_AIM; s->calm_t = clock_ms(); s->hold_t = 0;
    if (want && !pd_old[cap]) strlcpy(s->dkey, want->key, sizeof s->dkey);
    struct pdev *on = dev_of_st(s);
    uint32_t no = (uint32_t)(s - sts);
    if (cap) s->frag = size_or(a[1], rate / 50 * s->fsz, s->fsz, 16384, s->fsz);
    else { attrs(s, a[0], a[1], a[2], a[3]); s->asked = s->tlen; }
    w_begin(C_REPLY, tag);
    w_u32(no); w_u32(no);
    if (!cap) { w_u32(s->asked); w_u32(s->size); w_u32(s->tlen); w_u32(s->preb); w_u32(s->minr); }
    else { w_u32(s->size); w_u32(s->frag); }
    w_spec(fmt, ch, rate); w_map(ch); w_u32(on ? on->idx : 0); w_str(on ? on->pa : cap ? IN_NAME : OUT_NAME); w_bool(0);
    w_64('U', 30000);
    w_end(c);
    SAY("discord: pulse: connection %d: %s stream %u on %s, %u ch %u Hz%s", (int)(c - cls), cap ? "recording" : "playing", no,
        s->dkey[0] ? s->dkey : "the default", ch, rate, corked ? ", corked" : "");
}

static void st_input(struct st *s)
{
    struct pdev *on = dev_of_st(s);
    w_u32((uint32_t)(s - sts)); w_str("Discord"); w_u32(NONE); w_u32((uint32_t)(s->c - cls)); w_u32(on ? on->idx : 0);
    w_spec(s->fmt, s->ch, s->rate); w_map(s->ch); w_vol(s->ch, s->vol); w_64('U', 0); w_64('U', 0); w_str("linear"); w_str("dv-sound");
    w_bool(s->muted); w_8('P'); w_8('N');
}
static void device(int cap, const struct pdev *d)
{
    w_u32(d->idx); w_str(d->pa); w_str(d->name);
    w_spec(3, 2, 48000); w_map(2); w_u32(NONE); w_vol(2, NORM); w_bool(0); w_u32(NONE); w_str(0); w_64('U', 0); w_str("dv-sound"); w_u32(6);
    w_8('P'); w_8('N'); w_64('U', 30000);
}

/* ------------------------------------------------------------ what it is asked */
static void latency(struct st *s, uint32_t tag, const uint8_t *when)
{
    uint64_t ts[2] = { 0, 0 };
    long q = s->pcm >= 0 ? pcm_delay(s->pcm) : 0;
    uint64_t us = q > 0 ? (uint64_t)q * 1000 / 48 : 0;
    dv_syscall(NR_clock_gettime, 0, (long)ts, 0, 0, 0, 0);
    w_begin(C_REPLY, tag);
    w_64('U', s->cap ? 0 : us); w_64('U', s->cap ? us : 0); w_bool(!s->corked && (s->cap || !s->filling));
    w_8('T'); w_raw(when, 8); w_8('T'); w_be((uint32_t)ts[0]); w_be((uint32_t)(ts[1] / 1000));
    w_64('r', s->wr); w_64('r', s->rd);
    if (!s->cap) { w_64('R', s->filling ? 1 : 0); w_64('R', s->filling ? 0 : s->rd); }
    w_end(s->c);
}
static void cork(struct st *s, int on)
{
    if (s->corked == on) return;
    s->corked = on;
    if (s->cap && on && s->pcm >= 0) { pcm_close(s->pcm); s->pcm = -1; s->len = 0; }       /* the microphone is off, and the tray says so */
}

static void message(struct cl *c)
{
    struct rd r = { c->pk, c->len, 0 };
    uint32_t cmd = rd_u32(&r), tag = rd_u32(&r), v, no;
    const char *nm;
    struct st *s = 0;
    cur_cmd = cmd;
    if (r.bad || (!c->authed && cmd != C_AUTH)) { c->bad = 1; return; }
    switch (cmd) {                                      /* those about one stream: it has to be this connection's, and of the right kind */
    case C_PLAY_END: case C_REC_END: case C_DRAIN: case C_PLAY_LATENCY: case C_REC_LATENCY: case C_PLAY_CORK: case C_REC_CORK: case C_PLAY_FLUSH: case C_REC_FLUSH:
    case C_PLAY_TRIGGER: case C_PREBUF: case C_PLAY_NAME: case C_REC_NAME: case C_PLAY_ATTR: case C_REC_ATTR: case C_INPUT_VOL: case C_INPUT_MUTE:
        no = rd_u32(&r);
        if (r.bad) { c->bad = 1; return; }
        int cap = cmd == C_REC_END || cmd == C_REC_LATENCY || cmd == C_REC_CORK || cmd == C_REC_FLUSH || cmd == C_REC_NAME || cmd == C_REC_ATTR;
        if (no < NST && sts[no].used && sts[no].c == c && sts[no].cap == cap) s = &sts[no];
        if (!s) { fail(c, tag, E_NOENTITY); return; }
    }
    switch (cmd) {
    case C_AUTH:
        v = rd_u32(&r) & 0xFFFF;                        /* the bits above: shared memory, which there is none of */
        if (!rd_tag(&r, 'x') || be32(rd_take(&r, 4)) != 256) r.bad = 1;
        if (r.bad) break;
        if (v < VERSION) { fail(c, tag, E_VERSION); return; }
        c->authed = 1;
        w_begin(C_REPLY, tag); w_u32(VERSION); w_end(c);
        return;
    case C_NAME: rd_props(&r); if (r.bad) break; w_begin(C_REPLY, tag); w_u32((uint32_t)(c - cls)); w_end(c); return;
    case C_SERVER: {
        devs_look(1);
        struct pdev *o = dev_dflt(0), *i = dev_dflt(1);
        w_begin(C_REPLY, tag);
        w_str("DeviOS"); w_str("1.0"); w_str("user"); w_str("devios"); w_spec(3, 2, 48000); w_str(o ? o->pa : OUT_NAME); w_str(i ? i->pa : ""); w_u32(0);
        w_end(c); return; }
    case C_FIND_SINK: case C_FIND_SOURCE: {
        int cap = cmd == C_FIND_SOURCE;
        nm = rd_str(&r);
        if (r.bad) break;
        devs_look(1);
        struct pdev *d = is_dflt_name(cap, nm) ? dev_dflt(cap) : dev_by(cap, NONE, nm);
        if (!d) { fail(c, tag, E_NOENTITY); return; }
        w_begin(C_REPLY, tag); w_u32(d->idx); w_end(c); return; }
    case C_SINK: case C_SOURCE: {
        int cap = cmd == C_SOURCE;
        v = rd_u32(&r); nm = rd_str(&r);
        if (r.bad) break;
        devs_look(1);
        struct pdev *d = v != NONE ? dev_by(cap, v, 0) : is_dflt_name(cap, nm) ? dev_dflt(cap) : dev_by(cap, NONE, nm);
        if (!d) { fail(c, tag, E_NOENTITY); return; }
        w_begin(C_REPLY, tag); device(cap, d); w_end(c); return; }
    case C_SINKS: case C_SOURCES: {
        int cap = cmd == C_SOURCES;
        devs_look(1);
        w_begin(C_REPLY, tag);
        for (int i = 0; i < NDEV; i++) if (pd[cap][i].used) device(cap, &pd[cap][i]);
        w_end(c); return; }
    case C_INPUT:
        no = rd_u32(&r);
        if (r.bad) break;
        if (no >= NST || !sts[no].used || sts[no].cap) { fail(c, tag, E_NOENTITY); return; }
        w_begin(C_REPLY, tag); st_input(&sts[no]); w_end(c); return;
    case C_INPUTS:
        w_begin(C_REPLY, tag);
        for (int i = 0; i < NST; i++) if (sts[i].used && !sts[i].cap) st_input(&sts[i]);
        w_end(c); return;
    case C_SUBSCRIBE: v = rd_u32(&r); if (r.bad) break; c->sub = v; done(c, tag); devs_look(1); return;     /* sounddevs: devices come and go, the default changes */
    case C_SINK_VOL: case C_SOURCE_VOL: case C_SINK_MUTE: case C_SOURCE_MUTE: fail(c, tag, E_ACCESS); return;       /* the owner's */
    case C_PLAY: case C_REC: st_new(c, tag, &r, cmd == C_REC); if (r.bad) break; return;
    case C_PLAY_END: case C_REC_END: st_free(s); done(c, tag); return;
    case C_PLAY_LATENCY: case C_REC_LATENCY: { if (!rd_tag(&r, 'T')) break; const uint8_t *when = rd_take(&r, 8); if (r.bad) break; latency(s, tag, when); return; }
    case C_PLAY_CORK: case C_REC_CORK: v = (uint32_t)rd_bool(&r); if (r.bad) break; cork(s, (int)v); done(c, tag); return;
    case C_PLAY_FLUSH: s->rd += s->len; s->len = 0; s->rp = 0; if (s->preb) s->filling = 1; ask_more(s, 1); done(c, tag); return;
    case C_REC_FLUSH: s->len = 0; done(c, tag); return;
    case C_PLAY_TRIGGER: if (s->len >= s->fsz) s->filling = 0; done(c, tag); return;
    case C_PREBUF: s->filling = 1; done(c, tag); return;
    case C_DRAIN: if (s->draining) { fail(c, tag, E_INVALID); return; } s->draining = 1; s->drain_tag = tag; return;
    case C_PLAY_NAME: case C_REC_NAME: done(c, tag); return;
    case C_INPUT_VOL: v = rd_vol(&r); if (r.bad) break; s->vol = v; done(c, tag); return;
    case C_INPUT_MUTE: v = (uint32_t)rd_bool(&r); if (r.bad) break; s->muted = (int)v; done(c, tag); return;
    case C_PLAY_ATTR: {
        uint32_t a[4];
        for (int i = 0; i < 4; i++) a[i] = rd_u32(&r);
        if (r.bad) break;
        attrs(s, a[0], a[1], a[2], a[3]);
        w_begin(C_REPLY, tag); w_u32(s->size); w_u32(s->tlen); w_u32(s->preb); w_u32(s->minr); w_64('U', 30000); w_end(c);
        return; }
    case C_REC_ATTR:
        rd_u32(&r); v = rd_u32(&r);
        if (r.bad) break;
        s->frag = size_or(v, s->rate / 50 * s->fsz, s->fsz, 16384, s->fsz);
        w_begin(C_REPLY, tag); w_u32(s->size); w_u32(s->frag); w_64('U', 30000); w_end(c);
        return;
    default: fail(c, tag, E_NOTSUPPORTED); return;
    }
    fail(c, tag, E_PROTOCOL);
    c->bad = 1;
}

/* a piece of what a stream plays; more than it was asked for falls away */
static void sound_in(struct cl *c, const uint8_t *p, uint32_t n)
{
    struct st *s = c->ch < NST && sts[c->ch].used && sts[c->ch].c == c && !sts[c->ch].cap ? &sts[c->ch] : 0;
    if (!s) return;                                     /* ended meanwhile */
    uint32_t room = s->size - s->len, k = KMIN(n, room);
    s->asked -= KMIN(n, s->asked);
    s->wr += k;
    for (uint32_t at = 0; at < k; ) {
        uint32_t wp = (s->rp + s->len) % s->size, m = KMIN(k - at, s->size - wp);
        memcpy(s->ring + wp, p + at, m);
        s->len += m;
        at += m;
    }
    if (k < n) tell(s, C_OVERFLOW, 0, 0);
}

static void cl_end(struct cl *c)
{
    SAY("discord: pulse: connection %d ends: %s", (int)(c - cls), c->bad == 2 ? "it closed" : c->bad == 3 ? "a read failed" : c->bad == 4 ? "a write failed" :
        "it sent what the server could not take, or did not read");
    for (int i = 0; i < NST; i++) if (sts[i].used && sts[i].c == c) st_free(&sts[i]);
    dv_close(c->fd);
    kmfree(c->pk);
    kmfree(c->out);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}
static void cl_read(struct cl *c)
{
    static uint8_t b[16384];
    for (uint32_t sum = 0; sum < 8 * sizeof b && !c->bad; ) {
        long n;
        if (c->hn < 20) {
            if ((n = dv_read(c->fd, c->hd + c->hn, (size_t)(20 - c->hn))) > 0) c->hn += (int)n;
            if (c->hn == 20 && n > 0) {
                c->len = be32(c->hd); c->ch = be32(c->hd + 4); c->got = 0;
                uint32_t fl = be32(c->hd + 16);
                if (!c->len || c->len > (c->ch == NONE ? (uint32_t)PK_MAX : (uint32_t)BLOCK_MAX) || (c->ch == NONE ? fl != 0 : fl > 3 || !c->authed)) c->bad = 1;       /* fl: shared memory, or what no version has */
            }
        } else {
            uint32_t want = c->len - c->got;
            n = c->ch == NONE ? dv_read(c->fd, c->pk + c->got, want) : dv_read(c->fd, b, KMIN(want, (uint32_t)sizeof b));
            if (n > 0) {
                if (c->ch != NONE) sound_in(c, b, (uint32_t)n);
                c->got += (uint32_t)n;
                if (c->got == c->len) { c->hn = 0; if (c->ch == NONE) message(c); }
            }
        }
        if (n == -EAGAIN || n == -EINTR) return;
        if (n <= 0) { c->bad = n ? 3 : 2; return; }      /* 2: it closed; 3: the read failed */
        sum += (uint32_t)n;
    }
}
static void cl_write(struct cl *c)
{
    while (c->op < c->on) {
        long n = dv_syscall(44, c->fd, (long)(c->out + c->op), c->on - c->op, 0x4000, 0, 0);        /* sendto, MSG_NOSIGNAL */
        if (n == -EAGAIN || n == -EINTR) return;
        if (n <= 0) { c->bad = 4; return; }             /* the write failed */
        c->op += (uint32_t)n;
    }
    c->on = c->op = 0;
}

/* ------------------------------------------------------------ */
int snd_open(const char *path)                          /* 0, or -errno: then there is no sound in calls, and one that runs already goes on */
{
    struct { uint16_t fam; char name[108]; } a = { 1, "" };
    long r;
    if (strlcpy(a.name, path, sizeof a.name) >= sizeof a.name) return -ENAMETOOLONG;
    for (int i = 0; i < NCL; i++) cls[i].fd = -1;
    for (int i = 0; i < NST; i++) sts[i].pcm = -1;
    int fd = (int)dv_syscall(NR_socket, 1, 1 | DV_O_NONBLOCK | DV_O_CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) return fd;
    struct vfs_stat st;
    r = vfs_lstat(path, &st) ? -ENOENT : dv_syscall(NR_connect, fd, (long)&a, sizeof a, 0, 0, 0);      /* a second start: the first one serves, and shows itself when this one asks it to */
    if (!r || r == -EAGAIN || r == -EINPROGRESS) { dv_close(fd); return -EADDRINUSE; }
    dv_unlink(path);
    if ((r = dv_syscall(NR_bind, fd, (long)&a, sizeof a, 0, 0, 0)) < 0 || (r = dv_syscall(NR_listen, fd, 8, 0, 0, 0, 0)) < 0) { dv_close(fd); return (int)r; }
    lfd = fd;
    return 0;
}

/* discord-perf: the card is looked at once a period (PCM_STEP_MS), not after every message as well.  Each look is 2 or 3
 * requests to dv-sound (how much is queued, the frames each way), and a call sends a message every few milliseconds: with a
 * 5 ms wait besides, 300 to 400 looks a second, which kept dv-sound and the kernel's main loop awake.  What is queued for
 * the card stays between 100 and 200 ms (discord-fix; it was 20 to 30); recorded sound goes out in pieces of 20 ms as before */
#define PCM_STEP_MS 10
void snd_step(int ms)                                   /* serves once, after waiting ms at most */
{
    static uint64_t looked;
    struct dv_pollfd q[1 + NCL + BUS_POLL];
    int n = 0, nb, busy = 0, who[1 + NCL];
    if (lfd < 0) {                                      /* no sound: the bus still is served (dc_bus.c) */
        if (!(nb = bus_fds(q, BUS_POLL))) { dv_sleep_ms((uint32_t)ms); return; }
        if (dv_poll(q, nb, ms) > 0) bus_ready(q, nb);
        return;
    }
    for (int i = 0; i < NST; i++) busy |= sts[i].used && !sts[i].corked && (sts[i].cap || !sts[i].filling || sts[i].len);
    q[n].fd = lfd; q[n].events = DV_POLLIN; q[n].revents = 0; who[n++] = -1;
    for (int i = 0; i < NCL; i++) if (cls[i].fd >= 0) {
        q[n].fd = cls[i].fd; q[n].events = (short)(DV_POLLIN | (cls[i].on > cls[i].op ? DV_POLLOUT : 0)); q[n].revents = 0; who[n++] = i; }
    uint64_t now = clock_ms(), due = looked + PCM_STEP_MS;
    int wait = !busy ? ms : now >= due ? 0 : KMIN(ms, (int)(due - now)), got;
    nb = bus_fds(q + n, BUS_POLL);
    if ((got = dv_poll(q, n + nb, wait)) > 0 && nb) bus_ready(q + n, nb);
    if (got > 0) for (int i = 0; i < n; i++) {
        if (!q[i].revents) continue;
        if (who[i] >= 0) { cl_read(&cls[who[i]]); continue; }
        int fd = (int)dv_syscall(NR_accept4, lfd, 0, 0, DV_O_NONBLOCK | DV_O_CLOEXEC, 0, 0), k = 0;
        if (fd < 0) continue;
        while (k < NCL && cls[k].fd >= 0) k++;
        uint8_t *pk = k < NCL ? kmalloc(PK_MAX) : 0, *out = pk ? kmalloc(OUT_MAX) : 0;
        if (!out) { kmfree(pk); dv_close(fd); continue; }
        memset(&cls[k], 0, sizeof cls[k]);
        cls[k].fd = fd; cls[k].pk = pk; cls[k].out = out;
    }
    /* discord-mic: the answers go out now, before the card's turn. */
    for (int i = 0; i < NCL; i++) if (cls[i].fd >= 0 && cls[i].on > cls[i].op && !cls[i].bad) cl_write(&cls[i]);
    now = clock_ms();
    int subs = 0;
    for (int i = 0; i < NCL; i++) subs |= cls[i].fd >= 0 && cls[i].authed && cls[i].sub;
    if (subs) devs_look(0);                             /* sounddevs: once a second while someone listens for devices */
    if (now - looked >= PCM_STEP_MS || !busy) {
        looked = now;
        for (int i = 0; i < NST; i++) if (sts[i].used) { if (sts[i].cap) record(&sts[i]); else play(&sts[i]); }
    }
    for (int i = 0; i < NCL; i++) if (cls[i].fd >= 0) { cl_write(&cls[i]); if (cls[i].bad) cl_end(&cls[i]); }
}
