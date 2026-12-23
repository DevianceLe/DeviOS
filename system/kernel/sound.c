/* sound.c -- the kernel's part of sound (sound.h, devsnd.h): one raw PCM
 * output, /dev/snd/dvhw, over the driver module snd-hda; the settings
 * "registers"; the queue of event sounds for dv-sound; dv-sound's restarts.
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

#define RING        HDA_RING_FRAMES
#define QN          16
#define HOLD_MS     6000            /* an event waits this long for a mixer */

/* the protocol's sizes are in its ioctl numbers */
typedef char sndhw_info_size[sizeof(struct sndhw_info) == ((HWIO_INFO >> 16) & 0x3FFF) ? 1 : -1];
typedef char sndhw_pos_size[sizeof(struct sndhw_pos) == ((HWIO_POS >> 16) & 0x3FFF) ? 1 : -1];
typedef char snd_info_size[sizeof(struct snd_info) == ((SNDIO_INFO >> 16) & 0x3FFF) ? 1 : -1];

static const char *const ev_name[SOUND_EV_COUNT] = {
    "boot", "click", "open", "close", "notify", "error", "bell", "shutdown"
};

static int16_t *ring;                /* sound_dma_ring(): never freed */
static int ready;                    /* a driver attached once */
static const struct sound_drv *drv;  /* the driver attached now, or 0 */
static struct module *drv_mod;
static uint32_t ring_off, last_fr, gen;
static uint64_t played, last_us, pos_ns;
static uint64_t next_jack_ms;
static int vol_pct = 80, muted, events_on = 1, startup_on = 1;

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

/* clflush each line, then a fence: the controller may not snoop the CPU's caches */
void sound_flush(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64)
        __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile("mfence" : : : "memory");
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
int  sound_events(void) { return events_on; }
int  sound_startup(void) { return kcmdline_int("sound.startup", startup_on) != 0; }
void sound_set_volume(int pct) { setting(SNDS_VOLUME, pct, 1); }
void sound_set_mute(int on) { setting(SNDS_MUTE, on, 1); }
void sound_set_events(int on) { setting(SNDS_EVENTS, on, 1); }
void sound_set_startup(int on) { setting(SNDS_STARTUP, on, 1); }

int sound_output(void)
{
    if (!drv)
        return SOUND_OUT_NONE;
    int r = (int)mod_call(drv_mod, (const void *)(uintptr_t)drv->output, 0, 0, 0, 0);
    return r < 0 ? SOUND_OUT_NONE : (int)r;
}

void sound_status(char *buf, int cap)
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
        if (c != mixer || m->off != 0 || !ring || !n || n > HDA_RING_BYTES / 4096) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        for (uint64_t i = 0; i < n; i++) m->pages[i] = (uintptr_t)ring + (i << 12);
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
    }
    return -ENOTTY;
}

static const struct vfs_node_ops hw_ops = {
    .read = hw_read, .ioctl = hw_ioctl, .poll = hw_poll, .close = hw_close, .open_priv = hw_open,
};

/* ------------------------------------------------------------ the poller */
static int sound_poll(void *arg)
{
    (void)arg;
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
/* the driver's module went away without sound_detach (a crash) */
static void sound_mod_gone(struct module *m, int handover)
{
    (void)handover;
    if (drv && m && drv_mod == m) {
        klog(KLOG_INFO, "sound: %s gone; time stands still until a driver attaches", drv->name);
        drv = 0;
        drv_mod = 0;
        gen++;
        q_note(SNDM_RING);
    }
}

int sound_attach(const struct sound_drv *d, struct module *owner, int resumed)
{
    if (drv)
        return -EBUSY;
    if (!d || !d->ring || d->ring != ring || !d->pos || !d->jack_poll || !d->output || !d->describe)
        return -EINVAL;
    drv = d;
    drv_mod = owner;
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
        klog(KLOG_INFO, "sound: %s attached %s at frame %llu", d->name, resumed ? "warm (stream kept playing)" : "cold (new stream)",
             (unsigned long long)played);
    return 0;
}

void sound_detach(const struct sound_drv *d)
{
    if (!drv || drv != d)
        return;
    update_pos();                       /* where the stream is, the last time */
    drv = 0;
    drv_mod = 0;
    gen++;
    q_note(SNDM_RING);
}

int sound_init(void)
{
    sound_dma_ring();
    mod_on_gone(sound_mod_gone);
    kloop_add("sound", sound_poll, 0);
    vfs_synth_node(SNDHW_DEV, S_IFCHR | 0666, (116u << 8) | 201, &hw_ops, 0);
    uchr_init();                        /* dv-sound serves the ALSA card and /dev/snd/dvsnd through it */
    return 0;
}

/* the desktop is up (kdisp.c): start dv-sound */
void devsnd_boot(void)
{
    if (booted)
        return;
    booted = 1;
    /* the supervisor (svc.c) starts it, not the session (dv-session
     * starts apps; dv-sound is the kernel's daemon).  sound.daemon=0 keeps it off. */
    static const struct svc_def d = {
        "dv-sound", "sound", "/usr/bin/dv-sound", "/var/lib/dvpkg/previous/pkg-sound/files/usr/bin/dv-sound",
        0, "pkg-sound", "no sound: event sounds, the volume and the ALSA card wait", "sound.daemon", "/dev/applog", 1 };
    svc_add(&d);
}
