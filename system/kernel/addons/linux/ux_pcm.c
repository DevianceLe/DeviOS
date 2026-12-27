/* ux_pcm.c -- ALSA's status and control pages for Linux programs (pcmpage.h).  Part of linux.ko (linux_mod.c).
 *
 * A round trip to dv-sound is four waits for a CPU, and Firefox made six to fourteen of them for every 25 ms of sound:
 * with the CPUs shared that alone took longer than the sound lasts.  With the pages mapped alsa-lib makes none; what is
 * left, poll() and the DELAY and HWSYNC requests, is answered here from the pages.
 *
 * Runs in the calling thread's K task (the kernel lock).  An entry lives from the mapping to the open file's end; the file
 * holds the pages meanwhile.  After a reload of linux.ko the table is empty: poll() uses dv-sound's mask again and the
 * requests go to dv-sound. */
#include "pcmpage.h"

static struct pcmf { vfs_file *vf; struct pcm_status *st; struct pcm_control *ct; } pcmf[8];
static int pcmf_n;

static struct pcmf *pcm_find(vfs_file *vf)
{
    if (!pcmf_n || !vf) return 0;
    for (int i = 0; i < 8; i++) if (pcmf[i].vf == vf) return &pcmf[i];
    return 0;
}

static void pcm_gone(vfs_file *vf)
{
    struct pcmf *p = pcm_find(vf);
    if (p) { p->vf = 0; pcmf_n--; }
}

/* mmap() of vf at one of ALSA's page offsets: 1 with the page's address, 0 when that is not what is asked for */
static int pcm_mmap(vfs_file *vf, uint64_t off, uint64_t len, uint64_t *pa)
{
    int st = off == 0x80000000u || off == 0x82000000u, ct = off == 0x81000000u || off == 0x83000000u;
    if ((!st && !ct) || len != 4096) return 0;
    struct vfs_mmap dm = { 0, PCM_BUF_BYTES, 0, 0, 0, 0 };
    if (vfs_ioctl(vf, VFS_IOC_MMAP, &dm) || dm.err || !dm.pages) { kmfree(dm.pages); return 0; }
    uint64_t s = dm.pages[PCM_ST_OFF >> 12], c = dm.pages[PCM_CT_OFF >> 12];
    kmfree(dm.pages);
    if (((struct pcm_clock *)(uintptr_t)(s + PCM_CLK_OFF))->magic != PCM_MAGIC) return 0;
    struct pcmf *p = pcm_find(vf);
    for (int i = 0; i < 8 && !p; i++) if (!pcmf[i].vf) { p = &pcmf[i]; pcmf_n++; }
    if (p) { p->vf = vf; p->st = (void *)(uintptr_t)s; p->ct = (void *)(uintptr_t)c; }
    *pa = st ? s : c;
    return 1;
}

/* the frame playing now, and how many written ones follow it; 0 if the pages make no sense */
static int pcm_now(const struct pcmf *p, uint64_t *hw, uint64_t *left, uint32_t *bufsz)
{
    const struct pcm_clock *k = (const void *)((const uint8_t *)p->st + PCM_CLK_OFF);
    struct pcm_clock c;
    int ok = 0;
    for (int i = 0; i < 1000 && !ok; i++) {
        uint32_t q = __atomic_load_n(&k->seq, __ATOMIC_ACQUIRE);
        c.ns = k->ns; c.hw = k->hw; c.boundary = k->boundary; c.bufsz = k->bufsz; c.run = k->run;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        ok = !(q & 1) && q == k->seq;
    }
    uint64_t a = __atomic_load_n(&p->ct->appl, __ATOMIC_ACQUIRE);
    if (!ok || !c.boundary || !c.bufsz || c.hw >= c.boundary || a >= c.boundary) return 0;
    uint64_t l = a >= c.hw ? a - c.hw : a + c.boundary - c.hw, now = clock_ns();
    if (l > c.bufsz || now > c.ns + 1000000000ull) return 0;      /* dv-sound is gone or stuck: it answers, or nobody */
    uint64_t e = c.run && now > c.ns ? (now - c.ns) / 1000 * 48 / 1000 : 0;
    if (e > PCM_AHEAD) e = PCM_AHEAD;
    if (e > l) e = l;
    *hw = (c.hw + e) % c.boundary;
    *left = l - e;
    *bufsz = c.bufsz;
    return 1;
}

/* poll(): the mask, or m (dv-sound's) */
static int pcm_poll(vfs_file *vf, int m)
{
    struct pcmf *p = pcm_find(vf);
    uint64_t hw, left;
    uint32_t n;
    if (!p || (m & 0x18) || (p->st->state != 2 && p->st->state != 3) || !pcm_now(p, &hw, &left, &n)) return m;   /* PREPARED, RUNNING */
    return n - left >= p->ct->avail_min ? VFS_POLLOUT : 0;
}

/* DELAY and HWSYNC of a playing stream; -ENOTTY: dv-sound answers */
static long pcm_ioctl(vfs_file *vf, uint32_t req, uint64_t arg, struct mm *mm)
{
    struct pcmf *p = req == 0x80084121u || req == 0x4122u ? pcm_find(vf) : 0;
    uint64_t hw, left;
    uint32_t n;
    if (!p || p->st->state != 3 || !pcm_now(p, &hw, &left, &n)) return -ENOTTY;
    if (req == 0x4122u) { p->st->hw = hw; return 0; }
    return ucopy_out(mm, arg, &left, 8, 1) ? -EFAULT : 0;
}
