/* sound.c -- the kernel's part of sound (sound.h, devsnd.h): one raw PCM
 * output, /dev/snd/dvhw, over the driver module snd-hda; the settings
 * "registers"; the queue of event sounds for dv-sound; dv-sound's restarts.
 * part of the module sound (sound_mod.c); the core and the driver
 * reach it through devhook.c.
 *
 * the stream mixer, the ALSA card for Linux
 * programs (was ux_snd.c) and /dev/snd/dvsnd (was devsnd.c) left the kernel
 * for dv-sound (user/sound), which serves the device nodes through the
 * kernel's pass-through (uchr.c).  What stays here needs kernel space or must
 * not depend on a process:
 *  - the DMA ring's memory (it outlives driver reloads and is mapped into
 *    dv-sound) and the driver attach (hda.h);
 *  - the absolute DMA position (the driver's position, unwrapped), and
 *    zeroing every frame the DMA has passed, so audio nobody wrote in time
 *    plays as silence -- with dv-sound stalled or killed the ring never
 *    replays its last lap;
 *  - the volume, mute, events and startup values the volume keys, dv-shell's
 *    slider (devshell.c) and the intro read and set with no process around;
 *  - the event sounds the kernel asks for, queued (6 s) until dv-sound reads
 *    them;
 *  - starting dv-sound with the desktop: it is a daemon of the kernel's
 *    supervisor (svc.c), which starts it again when it ends.
 *
 * TIME.  `played` counts the frames the DMA engine has read since the first
 * attach.  Absolute frame a lives in ring slot (a + ring_off) % RING; a cold
 * attach (a new stream starting at its own slot 0) sets ring_off so the count
 * carries on.  While no driver is attached, time stands still. */
#include "sound.h"
#include "hda.h"
#include "devsnd.h"
#include "uchr.h"
#include "vfs.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "module.h"
#include "proc.h"
#include "r3apps.h"
#include "uproc.h"
#include "svc.h"
#include "devhook.h"
#include "snddev.h"

#define RING        HDA_RING_FRAMES
#define QN          16
#define HOLD_MS     6000            /* an event waits this long for a mixer */

/* the protocol's sizes are in its ioctl numbers */
typedef char sndhw_info_size[sizeof(struct sndhw_info) == ((HWIO_INFO >> 16) & 0x3FFF) ? 1 : -1];
typedef char sndhw_pos_size[sizeof(struct sndhw_pos) == ((HWIO_POS >> 16) & 0x3FFF) ? 1 : -1];
typedef char snd_info_size[sizeof(struct snd_info) == ((SNDIO_INFO >> 16) & 0x3FFF) ? 1 : -1];
typedef char sndhw_side_size[sizeof(struct sndhw_side) == ((HWIO_SIDE >> 16) & 0x3FFF) ? 1 : -1];        /* app-audio */
typedef char sndhw_sides_size[sizeof(struct sndhw_sides) == ((HWIO_SIDES >> 16) & 0x3FFF) && SND_NDEV == SNDHW_NSLOT ? 1 : -1];

static const char *const ev_name[SOUND_EV_COUNT] = {
    "boot", "click", "open", "close", "notify", "error", "bell", "shutdown"
};

static int16_t *ring;                /* sound_dma_ring(): never freed */
/* usbfix: every attached driver (snddev.h); drv/drv_mod below is the one playing */
struct sdev { const struct sound_drv *d; struct module *m; const struct sound_drv_ext *x; uint32_t seq; };
static struct sdev devs[SND_NDEV];
static int dev_pick = -1;            /* chosen by hand (/dev/snd/dvdev), else -1 */
static uint32_t dev_seq;
static int dev_stuck_said;
static int ready;                    /* a driver attached once */
static const struct sound_drv *drv;  /* the driver attached now, or 0 */
static struct module *drv_mod;
static uint32_t ring_off, last_fr, gen;
static uint64_t played, last_us, pos_ns;
static uint64_t next_jack_ms;
static int vol_pct = 80, muted, events_on = 1, startup_on = 1;

/* app-audio (devsnd.h HWIO_SIDE, docs/sound-routes.md): a ring of its own for each slot whose driver can play one while
 * it is not the main one; time counted as `played` is, from the driver's pos().  A new variable: a live update from a
 * version without it starts it empty; never change its size (modlive.h) */
struct sside { int16_t *r; int on; uint32_t off, last_fr, gen; uint64_t played, last_us, ns; };
static struct sside sides[SND_NDEV];
static int side_set(int i, int on, const char *why);
static void side_update(int i);
static void side_stop_all(const char *why);
static void side_state(struct sndhw_sides *o);
static void dev_adopt(void);

/* the mixer (dv-sound) and its queue */
struct hwc { int pid; };
static struct hwc *mixer;
static uint64_t mixer_since;
static struct { uint32_t type, seq; int ev; uint64_t ms; } q[QN];
static int qn;
static uint32_t seqno;
static struct { uint32_t seq, ms; } ans[8];
static int ans_i;
static int booted;

/* ------------------------------------------------------------ the ring */
int16_t *sound_dma_ring(void)
{
    if (!ring && (ring = dma_alloc(HDA_RING_BYTES, 4096)))
        memset(ring, 0, HDA_RING_BYTES);
    return ring;
}

uint32_t sound_slot(uint64_t a) { return (uint32_t)((a + ring_off) % RING); }

static void zero(uint64_t a, uint64_t b)
{
    if (!ring || b <= a)
        return;
    if (b - a >= RING) {
        memset(ring, 0, HDA_RING_BYTES);
        sound_flush(ring, HDA_RING_BYTES);
        return;
    }
    uint32_t s = sound_slot(a), n = (uint32_t)(b - a);
    uint32_t n1 = KMIN(n, RING - s);
    memset(ring + s * 2, 0, n1 * 4);
    sound_flush(ring + s * 2, n1 * 4);
    if (n > n1) {
        memset(ring, 0, (n - n1) * 4);
        sound_flush(ring, (n - n1) * 4);
    }
}

/* the driver's DMA position (guarded), or -1 */
static long drv_pos(void)
{
    if (!drv)
        return -1;
    int r = (int)mod_call(drv_mod, (const void *)(uintptr_t)drv->pos, 0, 0, 0, 0);
    return r < 0 || r >= RING ? -1 : r;
}

/* Advance `played` to the DMA position; zero what it passed. */
static void update_pos(void)
{
    long hw = drv_pos();
    if (hw < 0)
        return;                         /* no driver: time stands still */
    uint32_t fr = (uint32_t)hw;
    uint64_t now = clock_us();
    uint64_t d = (fr + RING - last_fr) % RING, el = (now - last_us) * 48 / 1000;
    if (d > el + RING / 4 && el < RING / 4)
        return;                         /* read a hair behind: ignore */
    if (el > d + RING / 2)              /* whole laps went by unseen */
        d += (el - d + RING / 2) / RING * RING;
    last_fr = fr;
    last_us = now;
    pos_ns = clock_ns();
    if (!d)
        return;
    zero(played, played + d);
    played += d;
}

uint64_t sound_frames_played(void) { if (drv) update_pos(); return played; }
int sound_attached(void) { return drv != 0; }
int sound_mixer_pid(void) { return mixer ? mixer->pid : 0; }

/* ------------------------------------------------------------ the queue */
static void uchr_wake(int pid);         /* uchr.c, the same unit (sound_mod.c) */
static void q_push(uint32_t type, int ev, uint32_t seq)
{
    if (qn == QN) {
        memmove(&q[0], &q[1], sizeof q[0] * (QN - 1));
        qn--;
    }
    q[qn].type = type;
    q[qn].ev = ev;
    q[qn].seq = seq;
    q[qn].ms = clock_ms();
    qn++;
    /* idle-wake: dv-sound waits in its read on /dev/uchr, up to a second while nothing plays (it looked every
     * 5 ms before, 1-3% of a CPU on every idle computer): a record here ends that wait (devsnd.h, HWIO_WAKES) */
    if (mixer) uchr_wake(mixer->pid);
}

/* events nobody took for HOLD_MS go */
static void q_expire(void)
{
    uint64_t now = clock_ms();
    int j = 0;
    for (int i = 0; i < qn; i++)
        if (q[i].type != SNDM_EVENT || now - q[i].ms < HOLD_MS)
            q[j++] = q[i];
    qn = j;
}

static void q_note(uint32_t type)
{
    if (!mixer)
        return;
    for (int i = 0; i < qn; i++)
        if (q[i].type == type)
            return;
    q_push(type, 0, 0);
}

static uint32_t post_event(int ev, uint32_t wait_ms)
{
    if (ev < 0 || ev >= SOUND_EV_COUNT || !ready)
        return 0;
    uint32_t seq = ++seqno;
    q_push(SNDM_EVENT, ev, seq);
    if (!wait_ms || !mixer)
        return 0;
    uint64_t end = clock_ms() + wait_ms;
    while (clock_ms() < end && mixer) {
        for (int i = 0; i < 8; i++)
            if (ans[i].seq == seq)
                return ans[i].ms;
        task_sleep_ms(5);
    }
    return 0;
}

/* ------------------------------------------------------------ the settings */
static void setting(int what, int v, int notify)
{
    switch (what) {
    case SNDS_VOLUME:  vol_pct = KCLAMP(v, 0, 100); break;
    case SNDS_MUTE:    muted = v != 0; break;
    case SNDS_EVENTS:  events_on = v != 0; break;
    case SNDS_STARTUP: startup_on = v != 0; break;
    default: return;
    }
    if (notify)
        q_note(SNDM_STATE);
}

int  sound_ready(void) { return ready; }
int  sound_volume(void) { return vol_pct; }
int  sound_muted(void) { return muted; }
int  sound_startup(void) { return kcmdline_int("sound.startup", startup_on) != 0; }
void sound_set_volume(int pct) { setting(SNDS_VOLUME, pct, 1); }
void sound_set_mute(int on) { setting(SNDS_MUTE, on, 1); }

static int sound_output(void)
{
    if (!drv)
        return SOUND_OUT_NONE;
    int r = (int)mod_call(drv_mod, (const void *)(uintptr_t)drv->output, 0, 0, 0, 0);
    return r < 0 ? SOUND_OUT_NONE : (int)r;
}

static void sound_status(char *buf, int cap)
{
    static const char *const out[] = { "none", "speaker", "headphone", "line" };
    if (!drv) {
        ksnprintf(buf, (size_t)cap, ready ? "no sound driver attached" : "no sound hardware");
        return;
    }
    int r = (int)mod_call(drv_mod, (const void *)(uintptr_t)drv->describe, (long)(uintptr_t)buf, cap, 0, 0);
    int n = r < 0 ? ksnprintf(buf, (size_t)cap, "%s", drv->name) : (int)r;
    if (n < cap)
        ksnprintf(buf + n, (size_t)(cap - n), ", %d Hz, %s, volume %d%%%s%s%s%s", SOUND_RATE,
                  out[sound_output() & 3], vol_pct, muted ? ", muted" : "", events_on ? "" : ", events off",
                  sound_startup() ? "" : ", startup sound off", mixer ? "" : ", dv-sound not running");
}

/* ------------------------------------------------------------ event sounds */
void sound_play_event(int e)
{
    post_event(e, 0);
}

/* The shutdown sound: how many ms until it has played, as dv-sound answers
 * (at most 400 ms of waiting for that answer), or 0 */
uint32_t sound_start_shutdown(void)
{
    return post_event(SOUND_EV_SHUTDOWN, task_in_main() ? 0 : 400);
}

/* ------------------------------------------------------------ /dev/snd/dvhw */
static void *hw_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct hwc *c = kzalloc(sizeof *c);
    if (!c) { *err = -ENOMEM; return 0; }
    c->pid = proc_self();
    return c;
}

static void hw_close(void *ctx)
{
    struct hwc *c = ctx;
    if (!c) return;
    if (c == mixer) {
        side_stop_all("the mixer is gone");
        mixer = 0;
        klog(KLOG_INFO, "sound: the mixer (pid %d) is gone after %llu s", c->pid,
             (unsigned long long)((clock_ms() - mixer_since) / 1000));
        /* svc.c starts it again (1 s, backing off to 60 s; the previous version after 3 quick ends) */
    }
    kmfree(c);
}

static ssize_t hw_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    if (ctx != mixer) return -EINVAL;
    q_expire();
    size_t k = 0;
    struct snd_msg *m = buf;
    while (k < (size_t)qn && (k + 1) * sizeof *m <= n) {
        memset(&m[k], 0, sizeof *m);
        m[k].type = q[k].type;
        m[k].ev = q[k].ev;
        m[k].seq = q[k].seq;
        k++;
    }
    if (!k) return qn ? -EINVAL : -EAGAIN;
    memmove(&q[0], &q[k], sizeof q[0] * ((size_t)qn - k));
    qn -= (int)k;
    return (ssize_t)(k * sizeof *m);
}

static int hw_poll(void *ctx)
{
    if (ctx == mixer) q_expire();
    return VFS_POLLOUT | (ctx == mixer && qn ? VFS_POLLIN : 0);
}

static void get_pos(struct sndhw_pos *p)
{
    memset(p, 0, sizeof *p);
    if (drv) update_pos();
    p->pos = played;
    p->ns = pos_ns;
    p->ring_off = ring_off;
    p->gen = gen;
    p->attached = drv != 0;
}

static int hw_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct hwc *c = ctx;
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        uint64_t n = (m->len + 4095) >> 12;
        int16_t *at = m->off == 0 ? ring : 0;
        for (int k = 0; k < SND_NDEV && !at; k++)      /* app-audio: slot k's side ring */
            if (m->off == SNDHW_SIDE_OFF(RING, k)) at = sides[k].r;
        if (c != mixer || !at || !n || n > HDA_RING_BYTES / 4096) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        for (uint64_t i = 0; i < n; i++) m->pages[i] = (uintptr_t)at + (i << 12);
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case HWIO_INFO: {
        struct sndhw_info in;
        struct sndhw_pos p;
        memset(&in, 0, sizeof in);
        get_pos(&p);
        in.ready = ready;
        in.attached = drv != 0;
        in.volume = vol_pct;
        in.muted = muted;
        in.events = events_on;
        in.startup = startup_on;
        in.output = sound_output();
        in.mixer = mixer ? mixer->pid : 0;
        in.ring_frames = RING;
        in.rate = SOUND_RATE;
        in.ring_off = ring_off;
        in.gen = gen;
        in.pos = p.pos;
        sound_status(in.status, sizeof in.status);
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    case HWIO_POS: {
        struct sndhw_pos p;
        get_pos(&p);
        return ucopy_out(li->mm, li->arg, &p, sizeof p, 1) ? -EFAULT : 0;
    }
    case HWIO_SET: {
        struct snd_set s;
        if (ucopy_in(li->mm, &s, li->arg, sizeof s, 1)) return -EFAULT;
        if (s.what < SNDS_VOLUME || s.what > SNDS_STARTUP) return -EINVAL;
        if (s.what == SNDS_VOLUME && (s.value < 0 || s.value > 100)) return -EINVAL;
        setting(s.what, s.value, c != mixer);
        return 0;
    }
    case HWIO_MIXER:
        if (mixer && mixer != c) return -EBUSY;
        if (c->pid <= 0) return -EPERM;
        if (!mixer) {
            mixer = c;
            mixer_since = clock_ms();
            q_expire();
            klog(KLOG_INFO, "sound: dv-sound pid %d is the mixer (%d event%s waiting)", c->pid, qn, qn == 1 ? "" : "s");
        }
        return 0;
    case HWIO_EVDONE: {
        struct snd_evdone d;
        if (c != mixer) return -EPERM;
        if (ucopy_in(li->mm, &d, li->arg, sizeof d, 1)) return -EFAULT;
        ans[ans_i].seq = d.seq;
        ans[ans_i].ms = d.ms;
        ans_i = (ans_i + 1) % 8;
        if (d.ms && d.ev >= 0 && d.ev < SOUND_EV_COUNT)
            klog(d.ev == SOUND_EV_CLICK ? KLOG_DEBUG : KLOG_INFO, "sound: play %s (%u ms)", ev_name[d.ev], d.ms);
        return 0;
    }
    case HWIO_EVENT:
        if (li->arg >= SOUND_EV_COUNT) return -EINVAL;
        post_event((int)li->arg, 0);
        return 0;
    case HWIO_WAKES:                    /* idle-wake: this version ends the mixer's /dev/uchr wait for each record (q_push) */
        return c == mixer ? 0 : -EPERM;
    case HWIO_SIDE: {                   /* app-audio */
        struct sndhw_side x;
        if (c != mixer) return -EPERM;
        if (ucopy_in(li->mm, &x, li->arg, sizeof x, 1)) return -EFAULT;
        if (x.slot < 0 || x.slot >= SND_NDEV) return -ENODEV;
        dev_adopt();
        return side_set(x.slot, x.on != 0, "the mixer asked");
    }
    case HWIO_SIDES: {
        struct sndhw_sides o;
        side_state(&o);
        return ucopy_out(li->mm, li->arg, &o, sizeof o, 1) ? -EFAULT : 0;
    }
    }
    return -ENOTTY;
}

static const struct vfs_node_ops hw_ops = {
    .read = hw_read, .ioctl = hw_ioctl, .poll = hw_poll, .close = hw_close, .open_priv = hw_open,
};

/* ------------------------------------------------------------ the poller */
static void boot_daemon(void);
static int sound_poll(void *arg)
{
    (void)arg;
    if (!booted) boot_daemon();
    for (int i = 0; i < SND_NDEV; i++) if (sides[i].on) side_update(i);     /* app-audio */
    if (drv) {
        update_pos();
        uint64_t ms = clock_ms();
        if (ms >= next_jack_ms) {
            next_jack_ms = ms + 500;
            mod_call(drv_mod, (const void *)(uintptr_t)drv->jack_poll, 0, 0, 0, 0);
        }
    }
    return 0;
}

/* ------------------------------------------------------------ the driver */
/* usbfix: the driver list (snddev.h) */
static int dev_find(const struct sound_drv *d)
{
    for (int i = 0; i < SND_NDEV; i++) if (devs[i].d && devs[i].d == d) return i;
    return -1;
}
/* usbaudio2: driver i's extras; one attached without them (by an older sound.ko, or with plain sound_attach) gets
 * them from its module's export SND_EXT_PREFIX<name>, if it has one (snddev.h) */
static const struct sound_drv_ext *dev_x(int i)
{
    if (!devs[i].x && devs[i].d && devs[i].m) {
        char sym[64];
        const char *mn = mod_name(devs[i].m);
        int k = ksnprintf(sym, sizeof sym, "%s%s", SND_EXT_PREFIX, mn ? mn : "");
        for (int j = 0; j < k && j < (int)sizeof sym; j++) if (sym[j] == '-') sym[j] = '_';
        const void *f = mn ? mod_symbol(sym) : 0;
        const struct sound_drv_ext *x = f ? (const struct sound_drv_ext *)(uintptr_t)mod_call(devs[i].m, f, (long)(uintptr_t)devs[i].d, 0, 0, 0) : 0;
        if (x && x->size >= SND_EXT_SIZE_1) {
            devs[i].x = x;
            klog(KLOG_INFO, "sound: %s: its extras from %s (it was attached the old way)", devs[i].d->name, sym);
        }
    }
    return devs[i].x;
}
static int dev_prio(int i) { return dev_x(i) ? devs[i].x->prio : SND_PRIO_CARD; }
static const char *dev_label(int i) { return dev_x(i) && devs[i].x->label ? devs[i].x->label : devs[i].d->name; }

/* ------------------------------------------------------------ app-audio: side rings */
static long dev_pos_of(int i)           /* driver i's position (guarded), or -1 */
{
    if (!devs[i].d) return -1;
    int r = (int)mod_call(devs[i].m, (const void *)(uintptr_t)devs[i].d->pos, 0, 0, 0, 0);
    return r < 0 || r >= RING ? -1 : r;
}
static int side_can(int i) { return devs[i].d && devs[i].d != drv && SND_EXT_HAS_SIDE(dev_x(i)); }
static void side_zero(struct sside *s, uint64_t a, uint64_t b)
{
    if (!s->r || b <= a) return;
    if (b - a >= RING) { memset(s->r, 0, HDA_RING_BYTES); return; }
    uint32_t at = (uint32_t)((a + s->off) % RING), n = (uint32_t)(b - a), n1 = KMIN(n, RING - at);
    memset(s->r + at * 2, 0, n1 * 4);
    if (n > n1) memset(s->r, 0, (n - n1) * 4);
}
/* as update_pos: the side's time from its driver's position; what the device passed is zeroed */
static void side_update(int i)
{
    struct sside *s = &sides[i];
    long hw = s->on ? dev_pos_of(i) : -1;
    if (hw < 0) return;
    uint32_t fr = (uint32_t)hw;
    uint64_t now = clock_us(), d = (fr + RING - s->last_fr) % RING, el = (now - s->last_us) * 48 / 1000;
    if (d > el + RING / 4 && el < RING / 4) return;
    if (el > d + RING / 2) d += (el - d + RING / 2) / RING * RING;
    s->last_fr = fr;
    s->last_us = now;
    s->ns = clock_ns();
    if (!d) return;
    side_zero(s, s->played, s->played + d);
    s->played += d;
}
/* slot i plays its side ring (on) or not; why: for the log.  0 or -errno */
static int side_set(int i, int on, const char *why)
{
    struct sside *s = &sides[i];
    if (!on) {
        if (!s->on) return 0;
        side_update(i);
        s->on = 0;
        s->gen++;
        const struct sound_drv_ext *x = devs[i].d ? dev_x(i) : 0;
        if (SND_EXT_HAS_SIDE(x)) mod_call(devs[i].m, (const void *)(uintptr_t)x->side, 0, 0, 0, 0);
        if (devs[i].d) klog(KLOG_INFO, "sound: %s stops its own ring (%s)", dev_label(i), why);
        return 0;
    }
    if (!devs[i].d) return -ENODEV;
    if (devs[i].d == drv) return -EBUSY;
    if (!side_can(i)) return -EOPNOTSUPP;
    if (s->on) return 0;
    if (!s->r && !(s->r = dma_alloc(HDA_RING_BYTES, 4096))) return -ENOMEM;     /* never freed: dv-sound maps it */
    memset(s->r, 0, HDA_RING_BYTES);
    long hw = dev_pos_of(i);
    if (hw < 0) hw = 0;
    s->off = (uint32_t)(((uint64_t)hw + RING - s->played % RING) % RING);      /* the count carries on */
    s->last_fr = (uint32_t)hw;
    s->last_us = clock_us();
    s->ns = clock_ns();
    const struct sound_drv_ext *x = dev_x(i);
    int r = (int)mod_call(devs[i].m, (const void *)(uintptr_t)x->side, (long)(uintptr_t)s->r, 0, 0, 0);
    if (r < 0) {
        klog(KLOG_WARN, "sound: %s cannot play a ring of its own: %s", dev_label(i), kstrerror(r));
        return r;
    }
    s->on = 1;
    s->gen++;
    klog(KLOG_INFO, "sound: %s plays a ring of its own beside %s (%s)", dev_label(i), drv ? drv->name : "nothing", why);
    return 0;
}
static void side_stop_all(const char *why)
{
    for (int i = 0; i < SND_NDEV; i++) side_set(i, 0, why);
}
static void side_state(struct sndhw_sides *o)
{
    memset(o, 0, sizeof *o);
    dev_adopt();
    o->n = SND_NDEV < SNDHW_NSLOT ? SND_NDEV : SNDHW_NSLOT;
    for (uint32_t i = 0; i < o->n; i++) {
        struct sside *s = &sides[i];
        side_update((int)i);
        o->s[i].slot = (int32_t)i;
        o->s[i].can = side_can((int)i);
        o->s[i].on = s->on;
        o->s[i].main = devs[i].d && devs[i].d == drv;
        o->s[i].pos = s->played;
        o->s[i].ns = s->ns;
        o->s[i].ring_off = s->off;
        o->s[i].gen = s->gen;
    }
}

/* the one that should play: picked by hand, else the highest prio, the newest of equals; -1 none */
static int dev_best(void)
{
    if (dev_pick >= 0 && dev_pick < SND_NDEV && devs[dev_pick].d) return dev_pick;
    int b = -1;
    for (int i = 0; i < SND_NDEV; i++) {
        if (!devs[i].d) continue;
        if (b < 0 || dev_prio(i) > dev_prio(b) || (dev_prio(i) == dev_prio(b) && devs[i].seq > devs[b].seq)) b = i;
    }
    return b;
}

/* tell driver i to start (1) or stop (0) reading the ring: 0, or -errno (-ENOSYS: it cannot) */
static int dev_active(int i, int on)
{
    const struct sound_drv_ext *x = dev_x(i);
    if (!x || x->size < SND_EXT_SIZE_1 || !x->active) return on ? 0 : -ENOSYS;
    int r = (int)mod_call(devs[i].m, (const void *)(uintptr_t)x->active, on, 0, 0, 0);
    return r < 0 ? r : 0;
}

/* a driver from before the list (an older sound.ko attached it and handed its data over) joins it */
static void dev_adopt(void)
{
    if (!drv || dev_find(drv) >= 0) return;
    for (int i = 0; i < SND_NDEV; i++)
        if (!devs[i].d) { devs[i].d = drv; devs[i].m = drv_mod; devs[i].x = 0; devs[i].seq = ++dev_seq; return; }
}

/* driver i plays from now: as an attach (cold unless resumed) */
static void dev_go(int i, int resumed)
{
    const struct sound_drv *d = devs[i].d;
    drv = d;
    drv_mod = devs[i].m;
    long hw = drv_pos();
    if (hw < 0)
        hw = 0;
    int first = !ready;
    if (resumed && !first) {
        update_pos();                   /* warm: the stream played on through the pause */
    } else {
        /* slot(played) = the hardware's position: the count carries on */
        ring_off = (uint32_t)(((uint64_t)hw + RING - played % RING) % RING);
        last_fr = (uint32_t)hw;
        last_us = clock_us();
        pos_ns = clock_ns();
        zero(played, played + RING);
    }
    ready = 1;
    gen++;
    q_note(SNDM_RING);
    if (first) {
        klog(KLOG_INFO, "sound: stream running 48000 Hz");
        char b[160];
        sound_status(b, sizeof b);
        klog(KLOG_INFO, "sound: %s", b);
        if (kcmdline_int("sound.test_chime", 0))     /* test hook: the chime at the first attach */
            sound_play_event(SOUND_EV_BOOT);
    } else
        klog(KLOG_INFO, "sound: %s plays, attached %s at frame %llu", dev_label(i),
             resumed ? "warm (stream kept playing)" : "cold (new stream)", (unsigned long long)played);
}

/* the one playing is not dev_best() any more: switch.  why: for the log */
static void dev_reselect(const char *why)
{
    int b = dev_best(), cur = drv ? dev_find(drv) : -1;
    if (b < 0 || b == cur) return;
    if (cur >= 0) {
        int r = dev_active(cur, 0);
        if (r) {
            if (!dev_stuck_said++)
                klog(KLOG_WARN, "sound: %s keeps playing (%s cannot stop: %s); %s waits", dev_label(cur), why,
                     kstrerror(r), dev_label(b));
            dev_active(b, 0);
            return;
        }
        update_pos();
        klog(KLOG_INFO, "sound: %s -> %s (%s)", dev_label(cur), dev_label(b), why);
    }
    drv = 0;
    drv_mod = 0;
    side_set(b, 0, "it plays the main ring now");   /* app-audio */
    int r = dev_active(b, 1);
    if (r) klog(KLOG_WARN, "sound: %s did not start: %s", dev_label(b), kstrerror(r));
    dev_go(b, 0);
}

/* the driver's module went away without sound_detach (a crash) */
static void sound_mod_gone(struct module *m, int handover)
{
    (void)handover;
    if (!m) return;
    for (int i = 0; i < SND_NDEV; i++)
        if (devs[i].d && devs[i].m == m) {
            if (dev_pick == i) dev_pick = -1;
            devs[i].d = 0;
            if (sides[i].on) { sides[i].on = 0; sides[i].gen++; q_note(SNDM_RING); }   /* app-audio: nobody to tell */
        }
    if (drv && drv_mod == m) {
        klog(KLOG_INFO, "sound: %s gone; time stands still until a driver attaches", drv->name);
        drv = 0;
        drv_mod = 0;
        gen++;
        q_note(SNDM_RING);
        dev_reselect("the other one went away");
    }
}

int sound_attach_ex(const struct sound_drv *d, struct module *owner, int resumed, const struct sound_drv_ext *x)
{
    if (!d || !d->ring || d->ring != ring || !d->pos || !d->jack_poll || !d->output || !d->describe)
        return -EINVAL;
    if (x && x->size < SND_EXT_SIZE_1)       /* app-audio: an older driver's struct ends before side */
        x = 0;
    dev_adopt();
    if (dev_find(d) >= 0)
        return -EBUSY;
    int i;
    for (i = 0; i < SND_NDEV && devs[i].d; i++) { }
    if (i == SND_NDEV)
        return -EBUSY;
    devs[i].d = d;
    devs[i].m = owner;
    devs[i].x = x;
    devs[i].seq = ++dev_seq;
    if (sides[i].on) { sides[i].on = 0; sides[i].gen++; }     /* app-audio: a slot's old side is not the new driver's */
    dev_pick = -1;                      /* a device came: by itself again */
    dev_stuck_said = 0;
    if (!drv) {
        int b = dev_best();
        if (b != i && dev_active(i, 0) == 0) {          /* another waits that should play (it came first) */
            dev_reselect("a device came");
            return 0;
        }
        dev_active(i, 1);
        dev_go(i, resumed);
        return 0;
    }
    klog(KLOG_INFO, "sound: %s attached beside %s", dev_label(i), drv->name);
    if (dev_best() == i)
        dev_reselect("plugged in");
    else if (dev_active(i, 0))
        klog(KLOG_WARN, "sound: %s cannot stop and %s plays: both read the ring", dev_label(i), drv->name);
    return 0;
}

int sound_attach(const struct sound_drv *d, struct module *owner, int resumed)
{
    return sound_attach_ex(d, owner, resumed, 0);
}

void sound_detach(const struct sound_drv *d)
{
    dev_adopt();
    int i = dev_find(d);
    if (i >= 0) {
        if (sides[i].on) { side_set(i, 0, "unplugged"); q_note(SNDM_RING); }    /* app-audio */
        devs[i].d = 0;
        if (dev_pick == i) dev_pick = -1;
        dev_pick = -1;                  /* a device went: by itself again */
        dev_stuck_said = 0;
    }
    if (!drv || drv != d)
        return;
    update_pos();                       /* where the stream is, the last time */
    drv = 0;
    drv_mod = 0;
    gen++;
    q_note(SNDM_RING);
    dev_reselect("unplugged");
}

/* /dev/snd/dvdev (snddev.h) */
static ssize_t dev_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char b[512];
    dev_adopt();
    int cur = drv ? dev_find(drv) : -1, k = 0, nd = 0;
    for (int i = 0; i < SND_NDEV; i++) if (devs[i].d) nd++;
    k += ksnprintf(b + k, sizeof b - (size_t)k, "now %d pick %d n %d\n", cur, dev_pick, nd);
    for (int i = 0; i < SND_NDEV && k < (int)sizeof b - 80; i++)
        if (devs[i].d) k += ksnprintf(b + k, sizeof b - (size_t)k, "%d %d %s|%s\n", i, dev_prio(i), devs[i].d->name, dev_label(i));
    if (off >= (uint64_t)k) return 0;
    size_t c = KMIN(n, (size_t)k - (size_t)off);
    memcpy(buf, b + off, c);
    return (ssize_t)c;
}

static ssize_t dev_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    const char *c = buf;
    if (!n) return 0;
    dev_adopt();
    if (c[0] == 'a') dev_pick = -1;
    else if (c[0] >= '0' && c[0] < '0' + SND_NDEV && devs[c[0] - '0'].d) dev_pick = c[0] - '0';
    else return -EINVAL;
    dev_stuck_said = 0;
    dev_reselect(dev_pick < 0 ? "by itself again" : "chosen by hand");
    return (ssize_t)n;
}

static const struct vfs_node_ops dev_ops = { .read = dev_read, .write = dev_write };

/* dv-sound, the ring-3 half: the supervisor (svc.c) starts it with the desktop
 * and again when it ends.  sound.daemon=0 keeps it off. */
static void boot_daemon(void)
{
    static const struct svc_def d = {
        "dv-sound", "sound", "/usr/bin/dv-sound", "/var/lib/dvpkg/previous/pkg-sound/files/usr/bin/dv-sound",
        0, "pkg-sound", "no sound: event sounds, the volume and the ALSA card wait", "sound.daemon", "/dev/applog", 1 };
    static uint64_t next;
    if (clock_ms() < next) return;
    next = clock_ms() + 250;
    if (svc_add(&d)) booted = 1;
}
