/* nvme.c -- THE MODULE nvme (nvme.ko): NVMe drives (PCI class 01 08 02).  Our own code, after the NVM Express base
 * specification; what Linux does for cheap drives was looked up in its driver's behaviour, no code of it is here.
 *
 * THE DRIVES ARE NOT OURS: the NVMe drive may hold another system.  Nothing here writes by itself: a write
 * or a flush is sent only when blk.c's gate is open for the disk (BLK_WRITABLE; blk.h says who may open it), which is
 * checked here once more.  No command that changes the drive's settings for good is known to this file: no format, no
 * trim, no write zeroes, no firmware, no feature with the "save" bit.
 * One exception, in nvme_own.c: a DeviOS that was started from an NVMe drive.  That file says how the one drive is told from all others.
 * And one more, in nvme_img.c: DeviOS's drive is one file on Windows' C: (kernel/imgmap.h).  Its pieces are written through a device of
 * its own, and the drive they lie on is read only for everything else.
 *
 * ONE QUEUE PAIR for reading and writing, 64 deep, and the admin pair.  The kernel gives commands under the big
 * kernel lock, so more pairs would not carry more.  A call is cut into commands of at most 512 KiB (less when the
 * drive says so: MDTS), which all run at once; many tasks can have commands running at the same time.  A task SLEEPS
 * while its commands run (task_io_wait); whoever looks first takes the finished ones off the completion queue: the
 * waiting task's condition, the interrupt's ack (one MSI-X or MSI vector, irq.h), the next one who sends something.
 *
 * SECTORS.  blk.h knows 512-byte sectors only.  A drive formatted with 4096-byte ones is shown with 512-byte ones:
 * what is not a whole sector of the drive goes through a bounce buffer (a write reads the sector first), as does a
 * buffer that is not 4-byte aligned.  part.c finds the partition table of such a drive.
 *
 * TROUBLE.  Start-up runs in a task of its own, so a drive that never gets ready (CAP.TO allows two minutes) holds up
 * nothing.  A command that takes 30 s (nvme.timeout_ms=): the controller is switched off, which ends every command it
 * had (nothing comes into a buffer any more; when it does not even switch off, its bus mastering is taken away),
 * started again, and the call is tried once more.  Three such resets with nothing read in between, a controller that
 * does not come back, or one whose registers read all ones (it was taken away): the drive is given up, every call
 * gives an error at once, and its names go as soon as nothing is mounted from it.
 *
 * DRIVES WITHOUT MEMORY OF THEIR OWN ask for a piece of the computer's ("host memory buffer").  They get none: they
 * work without it (random reads over a large area are slower), and a drive that writes into the computer's memory on
 * its own account is not something to have when an add-on is replaced or crashes.
 *
 * A LINUX ON IT.  Partitions that hold ext4 are mounted read-only at /media/<name> when the add-on ext4 is installed, so
 * Files shows them (show_linux; nvme.mount=0: not).  The mounts go by themselves when this add-on is replaced or the
 * drive is given up, unless a file is open.
 *
 * Commands: nvmeinfo; nvmeinfo test (reads only, for the first try on a real drive); nvmeinfo fault (QEMU only). */
#include "blk.h"
#include "pci.h"
#include "clock.h"
#include "task.h"
#include "klib.h"
#include "debug.h"
#include "disk_int.h"
#include "irq.h"
#include "drvmod.h"
#include "module.h"
#include "modcmd.h"
#include "proc.h"
#include "r3apps.h"

/* registers */
#define R_CAP   0x00
#define R_VS    0x08
#define R_CC    0x14
#define R_CSTS  0x1C
#define R_AQA   0x24
#define R_ASQ   0x28
#define R_ACQ   0x30
#define R_CRTO  0x68
#define R_DB    0x1000

#define CC_EN        1u
#define CC_SHN       (3u << 14)
#define CC_SHN_OK    (1u << 14)
#define CC_SIZES     (6u << 16 | 4u << 20)     /* 64-byte commands, 16-byte answers; 4 KiB pages, NVM commands, round robin */
#define CSTS_RDY     1u
#define CSTS_CFS     2u
#define CSTS_SHST(s) ((s) >> 2 & 3)

#define ADM_CREATE_SQ 0x01
#define ADM_GET_LOG   0x02
#define ADM_CREATE_CQ 0x05
#define ADM_IDENTIFY  0x06
#define ADM_SET_FEAT  0x09
#define IO_FLUSH      0x00
#define IO_WRITE      0x01
#define IO_READ       0x02

#define PG        4096u
#define DEPTH     64                 /* entries in a queue; one stays empty */
#define ADEPTH    16
#define MAX_XFER  (512u * 1024)      /* a command's bytes: 129 pages at most, one PRP list */
#define BOUNCE    65536u
#define MAXC      8
#define MAXNS     4
#define SPIN_US   30                 /* a short read: this long before the task sleeps */
#define ADMIN_MS  10000

struct sqe {
    uint8_t  op, flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsv, mptr, prp1, prp2;
    uint32_t d10, d11, d12, d13, d14, d15;
};
struct cqe { uint32_t result, rsv; uint16_t sqhd, sqid, cid, st; };

/* what a caller waits for: some commands, on its stack */
struct req { volatile int left; volatile int rc; volatile uint16_t st; volatile uint32_t result; };

struct slot { struct req *rq; uint8_t used, lose, op; uint64_t slba; };
struct nvq {
    kspinlock lk;
    volatile struct sqe *sq;
    volatile struct cqe *cq;
    volatile uint32_t *sqdb, *cqdb;
    uint64_t *prp;                   /* a page for each slot; 0: the admin queue needs none */
    uint16_t depth, tail, head;
    uint8_t  phase;
    volatile int off;                /* takes no commands: not started, in a reset, given up */
    volatile int nfree;
    uint16_t freel[DEPTH];
    struct slot s[DEPTH];
};

/* nvme_own.c: the queue for a crash report, on the drive DeviOS started from */
#define OWNQ 4
struct ownq { volatile struct sqe *sq; volatile struct cqe *cq; uint64_t *prp; uint16_t tail, head; uint8_t phase; int ok; };

struct nvc;
struct nvns {
    blk_dev dev;
    struct nvc *c;
    uint32_t nsid;
    int shift;                       /* a sector of the drive = 512 << shift bytes */
    int reg;
};

enum { ST_INIT, ST_LIVE, ST_RESET, ST_DEAD };
struct nvc {
    struct module *self;
    const struct pci_dev *pd;
    volatile uint8_t *r;
    int no, irq;                     /* irq: 1 on, 0 polled at the 1 kHz tick */
    volatile int state;
    uint32_t stride, ready_ms, stop_ms, maxb, vs, nn, hmpre, hmmin, start_ms;
    int vwc;
    struct nvq aq, io;
    uint8_t *idbuf, *bounce;
    struct kmutex rmx;               /* start, reset, admin commands */
    struct kmutex bmx;               /* the bounce buffer; read-modify-write */
    volatile int calls;
    volatile int strikes;            /* resets since the last command that worked */
    uint64_t dead_ms;
    uint32_t by_main, by_main_ms;    /* reads and writes the main loop itself waited for, and how long in all */
    int fault;                       /* tests: 1 the next answer is lost, 2 all are, 3 the drive is gone, 4 it never gets ready */
    char model[41], fw[9];
    uint64_t cmds, rbytes, wbytes, errors, resets;
    struct nvns ns[MAXNS];
    int nns, with_kernel;            /* with_kernel: brought up at once, before the root (nvme_own.c) */
    struct ownq own;
};
static struct nvc *ctrl[MAXC];
static int t_main;                       /* tests: nvmeinfo fault main... (nvme_info.c) */

/* ------------------------------------------------------------ registers */
static uint32_t rd(struct nvc *c, uint32_t off)
{
    if (c->fault == 3) return 0xFFFFFFFFu;
    uint32_t v = *(volatile uint32_t *)(c->r + off);
    return c->fault == 4 && off == R_CSTS ? v & ~CSTS_RDY : v;
}
static void wr(struct nvc *c, uint32_t off, uint32_t v) { *(volatile uint32_t *)(c->r + off) = v; }
static void wr64(struct nvc *c, uint32_t off, uint64_t v) { wr(c, off, (uint32_t)v); wr(c, off + 4, (uint32_t)(v >> 32)); }

static int64_t now_ms(void) { return (int64_t)clock_ms(); }

static uint32_t timeout_ms(void);
/* a moment: a task sleeps, the main loop halts with the big lock let go, an AP job pauses.  The main loop's heartbeat goes on only as long as a wait may
 * take (each has its end; this is for one that has lost it): after that the core's watchdog may act */
#define MAIN_MOST_MS (2 * timeout_ms() + 60000u)
static void moment(uint32_t ms)
{
    static int64_t since, last;
    if (task_in_main()) {
        int64_t t = now_ms();
        if (t - last > 200) since = t;                    /* a new wait */
        last = t;
        if (t - since < (int64_t)MAIN_MOST_MS) debug_heartbeat();
    }
    if (!task_in_main()) task_sleep_ms(ms);
    else task_main_disk_halt();
}

static uint32_t timeout_ms(void)
{
    static uint32_t v;
    if (!v) { long t = kcmdline_int("nvme.timeout_ms", 30000); v = (uint32_t)KCLAMP(t, 200, 120000); }
    return v;
}

static int wait_ready(struct nvc *c, uint32_t want, uint32_t ms)
{
    int64_t end = now_ms() + ms;
    for (;;) {
        uint32_t s = rd(c, R_CSTS);
        if (s == 0xFFFFFFFFu) return -ENODEV;
        if ((s & CSTS_RDY) == want) return 0;
        if (want && (s & CSTS_CFS)) return -EIO;
        if (now_ms() > end) return -ETIMEDOUT;
        moment(1);
    }
}

static void bus_master(struct nvc *c, int on)
{
    if (on) pci_enable(c->pd, PCI_EN_MEM | PCI_EN_MASTER);
    else pci_write16(c->pd, 4, (uint16_t)(pci_read16(c->pd, 4) & ~4u));
}

/* the controller switched off: after 0 it has no command and touches no memory */
static int ctrl_off(struct nvc *c)
{
    uint32_t cc = rd(c, R_CC);
    if (cc == 0xFFFFFFFFu) return -ENODEV;
    if (cc & CC_EN) {
        /* on its way up: it must be ready before it may be switched off */
        if (!(rd(c, R_CSTS) & (CSTS_RDY | CSTS_CFS))) wait_ready(c, CSTS_RDY, c->ready_ms);
        wr(c, R_CC, cc & ~(CC_EN | CC_SHN));
    }
    return wait_ready(c, 0, c->ready_ms);
}

/* the orderly end: the drive puts away what it holds and expects the power to go */
static void ctrl_shutdown(struct nvc *c)
{
    uint32_t cc = rd(c, R_CC);
    if (cc == 0xFFFFFFFFu || !(cc & CC_EN)) return;
    wr(c, R_CC, (cc & ~CC_SHN) | CC_SHN_OK);
    int64_t t0 = now_ms();
    uint32_t s;
    while ((s = rd(c, R_CSTS)) != 0xFFFFFFFFu && CSTS_SHST(s) != 2 && now_ms() - t0 < c->stop_ms) moment(1);
    klog(KLOG_INFO, "nvme%d: stopped in %lld ms%s", c->no, (long long)(now_ms() - t0), CSTS_SHST(s) == 2 ? "" : " (it did not say so)");
}

/* ------------------------------------------------------------ the queues */
static void q_reset(struct nvq *q)
{
    memset((void *)(uintptr_t)q->sq, 0, q->depth * sizeof(struct sqe));
    memset((void *)(uintptr_t)q->cq, 0, q->depth * sizeof(struct cqe));
    q->tail = q->head = 0;
    q->phase = 1;
    q->nfree = 0;
    for (int i = 0; i < q->depth - 1; i++) {
        memset(&q->s[i], 0, sizeof q->s[i]);
        q->freel[q->nfree++] = (uint16_t)(q->depth - 2 - i);
    }
}

/* a command ended (q->lk held): the slot is free, its caller has the result.  The request is not touched after left
 * went down: it is on the caller's stack */
static void slot_end(struct nvq *q, int i, int rc, uint16_t st, uint32_t result)
{
    struct slot *s = &q->s[i];
    struct req *rq = s->rq;
    s->rq = 0;
    s->used = 0;
    q->freel[q->nfree] = (uint16_t)i;
    q->nfree++;
    if (!rq) return;                 /* its caller gave up on it (admin) */
    if (rc && !rq->rc) { rq->rc = rc; rq->st = st; }
    rq->result = result;
    __atomic_sub_fetch(&rq->left, 1, __ATOMIC_RELEASE);
}

/* take the finished commands off the queue (q->lk held); how many */
static int reap(struct nvc *c, struct nvq *q)
{
    int n = 0;
    if (q->off && q == &c->io) return 0;
    while (n < q->depth) {
        volatile struct cqe *e = &q->cq[q->head];
        uint16_t st = e->st;
        if ((st & 1) != q->phase) break;
        __asm__ volatile ("" ::: "memory");
        uint16_t cid = e->cid;
        uint32_t result = e->result;
        st >>= 1;
        if (cid < q->depth - 1 && q->s[cid].used) {
            struct slot *s = &q->s[cid];
            int rc = st & 0x7FF ? -EIO : 0;
            if (s->lose || c->fault >= 2) ;                 /* tests: the answer never came */
            else {
                if (rc) {
                    c->errors++;
                    klog(KLOG_WARN, "nvme%d: command %02x at sector %llu failed: type %u code %02x%s", c->no, s->op,
                         (unsigned long long)s->slba, st >> 8 & 7, st & 0xFF, st & 0x4000 ? ", final" : "");
                } else if (q == &c->io) c->strikes = 0;
                slot_end(q, cid, rc, st, result);
            }
        } else klog(KLOG_WARN, "nvme%d: an answer to command %u, which is not running", c->no, cid);
        if (++q->head == q->depth) { q->head = 0; q->phase ^= 1; }
        n++;
    }
    if (n && c->fault != 3) *q->cqdb = q->head;
    return n;
}

static int slot_or_off(void *arg)
{
    struct nvq *q = arg;
    return q->nfree > 0 || q->off;
}

/* e goes to the drive; its data is at a, len bytes (len 0: none), a 4-byte aligned.  -EAGAIN: the queue is off, or
 * full (the caller waits) */
static int submit(struct nvc *c, struct nvq *q, const struct sqe *e, uint64_t a, uint32_t len, struct req *rq)
{
    struct sqe x = *e;
    kspin_lock(&q->lk);
    if (!q->off && !q->nfree) reap(c, q);
    if (q->off || !q->nfree) { kspin_unlock(&q->lk); return -EAGAIN; }
    uint16_t cid = q->freel[--q->nfree];
    struct slot *s = &q->s[cid];
    s->used = 1; s->rq = rq; s->op = x.op;
    s->slba = x.d10 | (uint64_t)x.d11 << 32;
    s->lose = c->fault == 1 && q == &c->io;
    if (s->lose) c->fault = 0;
    x.cid = cid;
    if (len) {
        uint32_t first = PG - (uint32_t)(a & (PG - 1));
        x.prp1 = a;
        if (len > first) {
            uint64_t p = a + first;
            uint32_t left = len - first;
            if (left <= PG) x.prp2 = p;
            else {
                uint64_t *l = q->prp + (size_t)cid * (PG / 8);
                int i = 0;
                for (;; p += PG, left -= PG) { l[i++] = p; if (left <= PG) break; }
                x.prp2 = (uintptr_t)l;
            }
        }
    }
    __atomic_add_fetch(&rq->left, 1, __ATOMIC_RELAXED);
    memcpy((void *)(uintptr_t)&q->sq[q->tail], &x, sizeof x);
    if (++q->tail == q->depth) q->tail = 0;
    c->cmds++;
    __asm__ volatile ("mfence" ::: "memory");
    if (c->fault != 3) *q->sqdb = q->tail;
    kspin_unlock(&q->lk);
    return 0;
}

struct rwait { struct nvc *c; struct nvq *q; struct req *rq; };
static int req_done(void *arg)
{
    struct rwait *w = arg;
    if (!w->rq->left) return 1;
    kspin_lock(&w->q->lk);
    reap(w->c, w->q);
    kspin_unlock(&w->q->lk);
    return !w->rq->left;
}

/* every command that runs ends with rc: only when the controller is off, or can reach the memory no more */
static void fail_all(struct nvq *q, int rc)
{
    kspin_lock(&q->lk);
    for (int i = 0; i < q->depth - 1; i++)
        if (q->s[i].used) slot_end(q, i, rc, 0, 0);
    kspin_unlock(&q->lk);
}

static void q_off(struct nvq *q)
{
    kspin_lock(&q->lk);
    q->off = 1;
    kspin_unlock(&q->lk);
}

/* An admin command and its answer; c->rmx is held (or nobody else is there yet).  Its data can only be c->idbuf: a
 * command that never ends is left behind, and its answer may still come. */
static int admin(struct nvc *c, struct sqe *e, uint32_t len, uint32_t *result, uint32_t ms)
{
    struct req rq = { 0, 0, 0, 0 };
    struct rwait w = { c, &c->aq, &rq };
    int rc = submit(c, &c->aq, e, (uintptr_t)c->idbuf, len, &rq);
    if (rc) return rc;
    int64_t end = now_ms() + ms;
    while (!req_done(&w)) {
        if (now_ms() > end || rd(c, R_CSTS) == 0xFFFFFFFFu) {
            kspin_lock(&c->aq.lk);
            int left = rq.left;
            for (int i = 0; left && i < c->aq.depth - 1; i++) if (c->aq.s[i].rq == &rq) c->aq.s[i].rq = 0;
            kspin_unlock(&c->aq.lk);
            if (!left) break;
            klog(KLOG_WARN, "nvme%d: admin command %02x got no answer", c->no, e->op);
            return -ETIMEDOUT;
        }
        if (task_io_wait(req_done, &w, clock_us() + 100000)) moment(1);
    }
    if (result) *result = rq.result;
    return rq.rc;
}

static int identify(struct nvc *c, uint32_t nsid, uint32_t cns)
{
    struct sqe e;
    memset(&e, 0, sizeof e);
    memset(c->idbuf, 0, PG);
    e.op = ADM_IDENTIFY; e.nsid = nsid; e.d10 = cns;
    return admin(c, &e, PG, 0, ADMIN_MS);
}

/* the drive's own counts (SMART), read into c->idbuf */
static int health(struct nvc *c)
{
    struct sqe e;
    memset(&e, 0, sizeof e);
    memset(c->idbuf, 0, 512);
    e.op = ADM_GET_LOG; e.nsid = 0xFFFFFFFFu; e.d10 = 2u | 127u << 16;
    return admin(c, &e, 512, 0, ADMIN_MS);
}

static void own_queue(struct nvc *c);

/* from off to working queues */
static int ctrl_start(struct nvc *c)
{
    struct sqe e;
    int rc;
    q_reset(&c->aq);
    q_reset(&c->io);
    bus_master(c, 1);
    wr(c, R_AQA, (uint32_t)(ADEPTH - 1) << 16 | (ADEPTH - 1));
    wr64(c, R_ASQ, (uintptr_t)c->aq.sq);
    wr64(c, R_ACQ, (uintptr_t)c->aq.cq);
    wr(c, R_CC, CC_SIZES);
    wr(c, R_CC, CC_SIZES | CC_EN);
    if ((rc = wait_ready(c, CSTS_RDY, c->ready_ms))) return rc;
    c->aq.off = 0;
    /* one queue pair, please.  Not every drive minds being asked; the answer does not matter */
    memset(&e, 0, sizeof e);
    e.op = ADM_SET_FEAT; e.d10 = 7;                       /* for this start only: the "save" bit (31) stays 0 */
    if (c->with_kernel) e.d11 = 1u | 1u << 16;            /* two: nvme_own.c */
    if ((rc = admin(c, &e, 0, 0, ADMIN_MS)) == -ETIMEDOUT) return rc;
    memset(&e, 0, sizeof e);
    e.op = ADM_CREATE_CQ; e.prp1 = (uintptr_t)c->io.cq;
    e.d10 = 1u | (uint32_t)(c->io.depth - 1) << 16;
    e.d11 = 1u | (c->irq ? 2u : 0);                       /* in one piece; interrupts, vector 0 */
    if ((rc = admin(c, &e, 0, 0, ADMIN_MS))) return rc;
    memset(&e, 0, sizeof e);
    e.op = ADM_CREATE_SQ; e.prp1 = (uintptr_t)c->io.sq;
    e.d10 = 1u | (uint32_t)(c->io.depth - 1) << 16;
    e.d11 = 1u | 1u << 16;                                /* in one piece; its answers go to queue 1 */
    if ((rc = admin(c, &e, 0, 0, ADMIN_MS))) return rc;
    c->io.off = 0;
    if (c->own.sq) own_queue(c);
    return 0;
}

static void give_up(struct nvc *c, const char *why)
{
    q_off(&c->io);
    q_off(&c->aq);
    bus_master(c, 0);
    c->state = ST_DEAD;
    c->dead_ms = clock_ms();
    if (c->ns[0].reg) klog(KLOG_ERR, "nvme%d: %s \"%s\": %s: given up, its files give errors", c->no, c->ns[0].dev.name, c->model, why);
    else klog(KLOG_ERR, "nvme%d: %s: given up", c->no, why);
}

/* rq's commands do not end (rq 0: the queue stays full): switch the controller off and on.  After it no command of before runs */
static int still(struct nvc *c, struct nvq *q, struct req *rq)
{
    struct rwait w = { c, q, rq };
    if (rq) return !req_done(&w);
    kspin_lock(&q->lk);
    reap(c, q);
    int full = !q->nfree;
    kspin_unlock(&q->lk);
    return full;
}
static void ctrl_reset(struct nvc *c, struct nvq *q, struct req *rq, const char *why)
{
    kmutex_lock(&c->rmx);
    if (c->state == ST_LIVE && still(c, q, rq)) {
        c->state = ST_RESET;
        c->resets++;
        klog(KLOG_WARN, "nvme%d: %s: reset (status %08x, %d commands running)", c->no, why, rd(c, R_CSTS), c->io.depth - 1 - c->io.nfree);
        blk_note_trouble(c->ns[0].reg ? &c->ns[0].dev : 0, "the drive was reset");
        q_off(&c->io);
        q_off(&c->aq);
        int rc = ctrl_off(c);
        if (rc) bus_master(c, 0);
        fail_all(&c->io, -ETIMEDOUT);
        fail_all(&c->aq, -ETIMEDOUT);
        if (rc == -ENODEV) give_up(c, "it is not there any more");
        else if (rc) give_up(c, "it does not switch off");
        else if (++c->strikes >= 3) give_up(c, "it answers no command after several resets");
        else if ((rc = ctrl_start(c))) {
            q_off(&c->io);
            q_off(&c->aq);
            if (ctrl_off(c)) bus_master(c, 0);
            fail_all(&c->aq, -ETIMEDOUT);
            give_up(c, "it does not start again");
        } else {
            c->state = ST_LIVE;
            klog(KLOG_NOTICE, "nvme%d: works again", c->no);
        }
    }
    kmutex_unlock(&c->rmx);
}

/* until rq's commands ended; its result.  quick: look for a moment before sleeping, but not while others wait too: they
 * could give the drive their next commands meanwhile */
static int req_wait(struct nvc *c, struct req *rq, int quick, uint32_t ms)
{
    if (c->io.depth - 1 - c->io.nfree > rq->left) quick = 0;
    struct rwait w = { c, &c->io, rq };
    uint64_t t0 = clock_us(), end = t0 + ms * 1000ull, look = t0 + 1000000;
    while (!req_done(&w)) {
        uint64_t t = clock_us();
        if (quick && t - t0 < SPIN_US) { __asm__ volatile ("pause"); continue; }
        if (t >= look) {                                  /* once a second: is it still there? */
            uint32_t s = rd(c, R_CSTS);
            look = t + 1000000;
            if (s == 0xFFFFFFFFu) { ctrl_reset(c, &c->io, rq, "its registers do not answer"); continue; }
            if (s & CSTS_CFS) { ctrl_reset(c, &c->io, rq, "it reports a fatal error"); continue; }
        }
        if (t >= end) { ctrl_reset(c, &c->io, rq, "a command got no answer"); continue; }
        if (task_io_wait(req_done, &w, look < end ? look : end)) moment(1);
    }
    return rq->rc;
}

/* op on n sectors of the drive from slba (a flush: n 0), all its commands at once; tried again when it makes sense */
static int io(struct nvns *ns, uint8_t op, uint64_t slba, uint32_t n, void *buf)
{
    struct nvc *c = ns->c;
    uint32_t per = c->maxb >> (9 + ns->shift);
    for (int tries = 0;; tries++) {
        struct req rq = { 0, 0, 0, 0 };
        uint64_t a = (uintptr_t)buf, at = slba, t0 = clock_us();
        uint32_t left = n;
        int rc = 0;
        do {
            uint32_t k = left < per ? left : per;
            struct sqe e;
            memset(&e, 0, sizeof e);
            e.op = op; e.nsid = ns->nsid;
            if (n) { e.d10 = (uint32_t)at; e.d11 = (uint32_t)(at >> 32); e.d12 = k - 1; }
            while ((rc = submit(c, &c->io, &e, a, k << (9 + ns->shift), &rq)) && !c->io.off) {
                if (clock_us() - t0 > timeout_ms() * 1000ull) { ctrl_reset(c, &c->io, 0, "the queue stays full"); t0 = clock_us(); }
                if (task_io_wait(slot_or_off, &c->io, clock_us() + 1000000)) moment(1);
            }
            if (rc) break;
            a += (uint64_t)k << (9 + ns->shift); at += k; left -= k;
        } while (left);
        int r = req_wait(c, &rq, n && (n << ns->shift) <= 32, timeout_ms());
        if (!rc && !r) return 0;
        if (c->state != ST_LIVE) {                        /* in a reset: wait until it is over (or it is given up) */
            kmutex_lock(&c->rmx);
            kmutex_unlock(&c->rmx);
            if (c->state != ST_LIVE) return -EIO;
        }
        if (r == -EIO) {
            if (rq.st & 0x4000) return r;                 /* "do not retry" */
            if ((rq.st & 0x7FF) == 0x82 ? tries >= 50 : tries >= 4) return r;     /* 82: not ready yet */
            moment((rq.st & 0x7FF) == 0x82 ? 100 : 2);
        } else if (tries >= 3 || (r == -ETIMEDOUT && tries >= 1)) return r ? r : -EIO;
    }
}

/* ------------------------------------------------------------ blk.h's side */
static int gate_shut(blk_dev *d)
{
    if (d->flags & BLK_WRITABLE) return 0;
    klog(KLOG_WARN, "nvme: a write to %s refused: the write gate is shut", d->name);
    return 1;
}

/* the part that does not fit the drive's sectors or a DMA buffer: at most 64 KiB; how many of our sectors in *done */
static int bounced(struct nvns *ns, uint64_t lba, uint32_t count, uint8_t *b, int wrt, uint32_t *done)
{
    struct nvc *c = ns->c;
    uint32_t per = 1u << ns->shift, skip = (uint32_t)(lba & (per - 1)), k = BOUNCE / 512 - skip;
    if (!((uintptr_t)b & 3)) k = skip ? per - skip : per;           /* only the odd sectors: the rest goes straight */
    if (k > count) k = count;
    uint64_t s = lba >> ns->shift;
    uint32_t n = (skip + k + per - 1) >> ns->shift;
    kmutex_lock(&c->bmx);
    int rc = 0;
    if (!wrt || skip || ((skip + k) & (per - 1))) rc = io(ns, IO_READ, s, n, c->bounce);
    if (!rc && wrt) {
        memcpy(c->bounce + skip * 512, b, (size_t)k * 512);
        rc = io(ns, IO_WRITE, s, n, c->bounce);
    } else if (!rc) memcpy(b, c->bounce + skip * 512, (size_t)k * 512);
    kmutex_unlock(&c->bmx);
    *done = k;
    return rc;
}

/* the namespace's sectors, whoever asks: rw() for its own device, nvme_img.c for the image file's pieces on it */
static int rw_ns(struct nvns *ns, uint64_t lba, uint32_t count, uint8_t *b, int wrt)
{
    blk_dev *d = &ns->dev;
    struct nvc *c = ns->c;
    uint32_t mask = (1u << ns->shift) - 1;
    int rc = 0;
    if (c->state == ST_DEAD) return -EIO;
    if (lba > d->sectors || count > d->sectors - lba) return -EINVAL;
    __atomic_add_fetch(&c->calls, 1, __ATOMIC_RELAXED);
    int64_t t0 = task_in_main() ? now_ms() : -1;
    while (count && !rc) {
        uint32_t k = count & ~mask;
        if (!((uintptr_t)b & 3) && !(lba & mask) && k)
            rc = io(ns, wrt ? IO_WRITE : IO_READ, lba >> ns->shift, k >> ns->shift, b);
        else rc = bounced(ns, lba, count, b, wrt, &k);
        lba += k; count -= k; b += (size_t)k * 512;
        if (!rc) __atomic_add_fetch(wrt ? &c->wbytes : &c->rbytes, k * 512ull, __ATOMIC_RELAXED);
    }
    if (t0 >= 0) { c->by_main++; c->by_main_ms += (uint32_t)(now_ms() - t0); }
    __atomic_sub_fetch(&c->calls, 1, __ATOMIC_RELAXED);
    return rc;
}

static int rw(blk_dev *d, uint64_t lba, uint32_t count, uint8_t *b, int wrt)
{
    if (wrt && gate_shut(d)) return -EROFS;
    return rw_ns(d->drv, lba, count, b, wrt);
}

static int n_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf) { return rw(d, lba, count, buf, 0); }
static int n_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf) { return rw(d, lba, count, (uint8_t *)(uintptr_t)buf, 1); }
static int ns_flush(struct nvns *ns)
{
    struct nvc *c = ns->c;
    if (!c->vwc) return 0;                                /* no cache that could lose anything */
    if (c->state == ST_DEAD) return -EIO;
    __atomic_add_fetch(&c->calls, 1, __ATOMIC_RELAXED);
    int rc = io(ns, IO_FLUSH, 0, 0, 0);
    __atomic_sub_fetch(&c->calls, 1, __ATOMIC_RELAXED);
    return rc;
}
static int n_flush(blk_dev *d) { return gate_shut(d) ? -EROFS : ns_flush(d->drv); }
static int n_panic_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf);      /* nvme_own.c: our own drive only */
static const struct blk_ops nops = { n_read, n_write, n_flush, n_panic_write };

/* ------------------------------------------------------------ start and end */
static int n_ack(void *arg)
{
    struct nvc *c = arg;
    int n = 0;
    for (int i = 0; i < 2; i++) {
        struct nvq *q = i ? &c->io : &c->aq;
        if (q->off) continue;
        kspin_lock(&q->lk);
        n += reap(c, q);
        kspin_unlock(&q->lk);
    }
    return n > 0;
}

static void idstr(const uint8_t *s, int n, char *out)
{
    while (n && (*s == ' ' || !*s)) { s++; n--; }
    while (n && (s[n - 1] == ' ' || !s[n - 1])) n--;
    for (int i = 0; i < n; i++) out[i] = s[i] >= 32 && s[i] < 127 ? (char)s[i] : '?';
    out[n] = 0;
}

/* the drive's disks ("namespaces"); most have one.  How many can be used */
static int find_disks(struct nvc *c, const char *serial)
{
    int n = 0;
    for (uint32_t id = 1; id <= c->nn && id <= 16 && n < MAXNS; id++) {
        int rc = identify(c, id, 0);
        if (rc == -ETIMEDOUT) return n;
        const uint8_t *b = c->idbuf;
        uint64_t nsze = get_le64(b);
        if (rc || !nsze) continue;
        uint32_t f = (b[26] & 15u) | (b[25] > 15 ? (b[26] >> 1 & 0x30u) : 0);
        const uint8_t *lf = b + 128 + 4 * f;
        int bits = lf[2], meta = get_le16(lf);
        if (bits < 9 || bits > 12 || meta || nsze > (~0ull >> 13)) {
            klog(KLOG_WARN, "nvme%d: disk %u has sectors of 2^%d bytes with %d more for each: not supported", c->no, id, bits, meta);
            continue;
        }
        struct nvns *s = &c->ns[n];
        blk_dev *d = &s->dev;
        s->c = c; s->nsid = id; s->shift = bits - 9;
        ksnprintf(d->name, sizeof d->name, "nvme%dn%d", c->no, n + 1);
        d->bus = BLK_BUS_NVME;
        d->flags = b[99] & 1 ? BLK_READONLY : 0;
        d->sector_size = 512;
        d->sectors = nsze << s->shift;
        strlcpy(d->model, c->model, sizeof d->model);
        strlcpy(d->serial, serial, sizeof d->serial);
        d->ops = &nops;
        d->drv = s;
        n++;
    }
    return n;
}

static int start(struct nvc *c)
{
    uint8_t *b = c->idbuf;
    char serial[21];
    int rc;
    uint32_t lo = rd(c, R_CAP), hi = rd(c, R_CAP + 4);
    uint64_t cap = lo | (uint64_t)hi << 32;
    if (lo == 0xFFFFFFFFu && hi == 0xFFFFFFFFu) return -ENODEV;
    c->vs = rd(c, R_VS);
    c->stride = 4u << (hi & 15);
    c->ready_ms = ((lo >> 24) + 1) * 500;                 /* CAP.TO, and half a second more */
    if (hi & 1u << 27) {                                  /* the newer, longer time (CRTO), which some drives fill in wrongly */
        uint32_t t = (rd(c, R_CRTO) & 0xFFFF) * 500;
        if (t > c->ready_ms && t <= 300000) c->ready_ms = t;
    }
    if (c->with_kernel && c->ready_ms > 15000) c->ready_ms = 15000;       /* the start waits for it */
    c->stop_ms = 5000;
    if (!(hi & 1u << 5)) { klog(KLOG_WARN, "nvme%d: it takes no disk commands (cap %016llx)", c->no, (unsigned long long)cap); return -ENODEV; }
    if (hi >> 16 & 15) { klog(KLOG_WARN, "nvme%d: it wants memory pages larger than 4 KiB", c->no); return -ENODEV; }
    uint32_t most = (lo & 0xFFFF) + 1;
    c->aq.depth = ADEPTH;
    c->io.depth = (uint16_t)(most < DEPTH ? most : DEPTH);
    if (c->io.depth < 2 || (c->pd->bar_size[0] && c->pd->bar_size[0] < R_DB + 4 * c->stride)) return -ENODEV;
    c->aq.sqdb = (volatile uint32_t *)(c->r + R_DB);
    c->aq.cqdb = (volatile uint32_t *)(c->r + R_DB + c->stride);
    c->io.sqdb = (volatile uint32_t *)(c->r + R_DB + 2 * c->stride);
    c->io.cqdb = (volatile uint32_t *)(c->r + R_DB + 3 * c->stride);
    /* off first: the firmware may have left it running, with queues in memory that is ours now */
    if ((rc = ctrl_off(c))) { klog(KLOG_WARN, "nvme%d: it does not switch off (status %08x)", c->no, rd(c, R_CSTS)); return rc; }
    c->irq = kcmdline_int("nvme.irq", 1) && irq_request(c->pd, n_ack, c, "nvme", c->self, IRQ_F_NO_INTX) >= 0;
    if ((rc = ctrl_start(c))) { klog(KLOG_WARN, "nvme%d: it does not start (status %08x)", c->no, rd(c, R_CSTS)); return rc; }
    if ((rc = identify(c, 0, 1))) return rc;
    idstr(b + 24, 40, c->model);
    idstr(b + 64, 8, c->fw);
    idstr(b + 4, 20, serial);
    c->maxb = MAX_XFER;
    if (b[77] && b[77] < 7) c->maxb = PG << b[77];        /* MDTS, in pages of 4 KiB */
    c->hmpre = get_le32(b + 272); c->hmmin = get_le32(b + 276);
    c->nn = get_le32(b + 516);
    c->vwc = b[525] & 1;
    uint32_t e = get_le32(b + 88) / 1000;                 /* RTD3E: how long an orderly end may take */
    if (e > c->stop_ms) c->stop_ms = e < 15000 ? e : 15000;
    if ((b[512] & 15) > 6 || (b[513] & 15) > 4) { klog(KLOG_WARN, "nvme%d: it wants larger commands", c->no); return -ENODEV; }
    int n = find_disks(c, serial);
    return n ? n : -ENODEV;
}

/* ------------------------------------------------------------ the Linux on it */
#define MNTS 8
static char shown[MNTS][16];                              /* the disks this add-on mounted */
static const char *img_host_name(blk_dev *d);             /* nvme_img.c: "host" for the ext4 that holds DeviOS's image file, else 0 */

static int of_drive(blk_dev *d, struct nvc *c) { return d->ops == &nops && ((struct nvns *)d->drv)->c == c; }

static int host_win_of(blk_dev *d, struct nvc *c);       /* below: always 0 in this source */
static int host_hide(blk_dev *d);                         /* below: always 0 in this source */

static void show_linux(struct nvc *c)
{
    char nm[MNTS][16], at[32], src[32], msg[160];
    int n = 0;
    uint8_t *b = kmalloc(1024);
    if (!b || !kcmdline_int("nvme.mount", 1)) { kmfree(b); return; }
    for (int i = 0; i < blk_count() && n < MNTS; i++) if (of_drive(blk_get(i), c) || host_win_of(blk_get(i), c)) strlcpy(nm[n++], blk_get(i)->name, sizeof nm[0]);
    for (int i = 0; i < n; i++) {
        blk_dev *d = blk_find(nm[i]);
        int k = 0, there = 0;
        for (int j = 0; j < MNTS; j++) there |= !strcmp(shown[j], nm[i]);
        if (there || !d || (d->flags & BLK_BOOT) || host_hide(d) || d->sectors < 8 || blk_read(d, 2, 2, b) || get_le16(b + 56) != 0xEF53) continue;      /* ext2, 3, 4 */
        while (k < MNTS && shown[k][0]) k++;
        if (k == MNTS) break;
        if (!mod_find("ext4") && mod_load("ext4", 0, msg, sizeof msg)) {
            klog(KLOG_INFO, "nvme: %s holds a Linux file system; without the add-on ext4 it is not shown", nm[i]);
            break;
        }
        ksnprintf(src, sizeof src, "/dev/%s", nm[i]);
        ksnprintf(at, sizeof at, "/media/%s", img_host_name(d) ? img_host_name(d) : nm[i]);
        vfs_mkdir_p(at, 0755);
        int rc = vfs_mount(src, at, "ext4", host_win_of(d, c) ? 0 : VFS_MNT_RDONLY);
        if (!rc) strlcpy(shown[k], nm[i], sizeof shown[k]);
        else {
            vfs_rmdir(at);
            klog(KLOG_WARN, "nvme: %s is not shown: %s", nm[i], kstrerror(rc));
        }
    }
    kmfree(b);
}

/* take those mounts away again (a task: an unmount may wait); one with an open file stays */
static void unshow(void *arg)
{
    struct nvc *c = arg;                                  /* 0: every drive's */
    char at[32];
    for (int k = 0; k < MNTS; k++) {
        blk_dev *d = shown[k][0] ? blk_find(shown[k]) : 0;
        if (!shown[k][0] || (d && c && !of_drive(d, c))) continue;
        ksnprintf(at, sizeof at, "/media/%s", d && img_host_name(d) ? img_host_name(d) : shown[k]);
        int rc = vfs_umount(at);
        if (rc == -EBUSY) continue;
        if (!rc) vfs_rmdir(at);
        shown[k][0] = 0;
    }
}

/* the drive works, or is given up */
static int up(struct nvc *c)
{
    const struct pci_dev *pd = c->pd;
    int64_t t0 = now_ms();
    kmutex_lock(&c->rmx);
    int n = start(c);
    if (n < 0) {
        if (ctrl_off(c)) bus_master(c, 0);
        give_up(c, n == -ENODEV ? "it cannot be used" : "it does not work");
    } else c->state = ST_LIVE;
    kmutex_unlock(&c->rmx);
    if (n < 0) return n;
    c->nns = n;
    c->start_ms = (uint32_t)(now_ms() - t0);
    klog(KLOG_INFO, "nvme%d: %02x:%02x.%d %04x:%04x \"%s\" firmware %s, NVMe %u.%u, %u KiB a command, %d at once, %s, ready in %u ms",
         c->no, pd->bus, pd->dev, pd->fn, pd->vendor, pd->device, c->model, c->fw, c->vs >> 16, c->vs >> 8 & 0xFF, c->maxb / 1024,
         c->io.depth - 1, c->irq ? "interrupts" : "polled", c->start_ms);
    if (c->hmpre) klog(KLOG_INFO, "nvme%d: it would like %u MiB of the computer's memory; it gets none", c->no, c->hmpre / 256);
    return n;
}

/* the start-up's task: the computer goes on meanwhile */
static void img_attach(struct nvc *c);
static void img_register(struct nvc *c);
static void bring_up(void *arg)
{
    struct nvc *c = arg;
    int n = up(c);
    if (n > 0) img_attach(c);                             /* nvme_img.c: the drive with DeviOS's image file becomes read only first */
    for (int i = 0; i < n; i++) if (!blk_register(&c->ns[i].dev)) c->ns[i].reg = 1;
    img_register(c);
    if (n > 0) show_linux(c);
}

static void show_all(void *arg)
{
    (void)arg;
    for (int i = 0; i < MAXC; i++) if (ctrl[i] && ctrl[i]->state == ST_LIVE) show_linux(ctrl[i]);
}

#include "nvme_img.c"
/* the image file's own partitions only: no view of the drive that holds it, in this source */
static int host_win_dev(blk_dev *d) { (void)d; return 0; }
static int host_win_of(blk_dev *d, struct nvc *c) { (void)d; (void)c; return 0; }
static uint64_t host_view_root(void) { return ~0ull; }
static void host_free(void) { }
static int host_io(struct nvimg *m, uint64_t lba, uint32_t count, uint8_t *b, int wrt) { (void)m; (void)lba; (void)count; (void)b; (void)wrt; return -EIO; }
static void host_decide(const struct area_info *a) { (void)a; }
static void host_register(void) { }
static int host_hide(blk_dev *d) { (void)d; return 0; }
static void host_poll(struct module *self) { (void)self; }
#include "nvme_own.c"

/* something is mounted from the disk or one of its partitions (a mount keeps a pointer to its disk) */
static int mounted(blk_dev *d)
{
    struct vfs_mountinfo *m = kmalloc(32 * sizeof *m);
    int n = m ? vfs_mounts(m, 32) : 0, yes = !m;
    size_t l = strlen(d->name);
    for (int i = 0; i < n && !yes; i++) {
        const char *s = m[i].source;
        if (!strncmp(s, "/dev/", 5)) s += 5;
        yes = !strncmp(s, d->name, l) && (!s[l] || s[l] == 'p');
    }
    kmfree(m);
    return yes;
}

/* the names of a drive that was given up go, once nothing is mounted from them */
static void test_main(struct module *self);
static int n_poll(void *arg)
{
    if (t_main) test_main(arg);
    if (show_due && mod_task_spawn(arg, "nvme", show_all, 0, 0) >= 0) show_due = 0;
    host_poll(arg);
    for (int i = 0; i < MAXC; i++) {
        struct nvc *c = ctrl[i];
        if (!c || c->state != ST_DEAD || !c->dead_ms || c->calls || clock_ms() - c->dead_ms < 2000) continue;
        for (int k = 0; k < MAXNS; k++) {
            if (!c->ns[k].reg) continue;
            if (mounted(&c->ns[k].dev)) {
                c->dead_ms = clock_ms();
                mod_task_spawn(c->self, "nvmeoff", unshow, c, 0);
                break;
            }
            c->ns[k].reg = 0;
            blk_unregister(&c->ns[k].dev);
        }
    }
    return 0;
}

static void n_free(struct nvc *c)
{
    mod_dma_free(c->self, (void *)(uintptr_t)c->aq.sq);
    mod_dma_free(c->self, (void *)(uintptr_t)c->aq.cq);
    mod_dma_free(c->self, (void *)(uintptr_t)c->io.sq);
    mod_dma_free(c->self, (void *)(uintptr_t)c->io.cq);
    mod_dma_free(c->self, c->io.prp);
    mod_dma_free(c->self, c->idbuf);
    mod_dma_free(c->self, c->bounce);
    mod_dma_free(c->self, (void *)(uintptr_t)c->own.sq);
    mod_dma_free(c->self, (void *)(uintptr_t)c->own.cq);
    mod_dma_free(c->self, c->own.prp);
    kmfree(c);
}

static int probe(struct module *self, const struct pci_dev *pd, int now)
{
    int no = 0;
    while (no < MAXC && ctrl[no]) no++;
    if (no == MAXC) return -ENOSPC;
    struct nvc *c = kzalloc(sizeof *c);
    if (!c) return -ENOMEM;
    c->self = self; c->pd = pd; c->no = no;
    c->aq.off = c->io.off = 1;
    int pm = pci_find_cap(pd, PCI_CAP_PM);
    if (pm && (pci_read16(pd, (uint16_t)(pm + 4)) & 3)) {        /* the firmware left it asleep */
        pci_write16(pd, (uint16_t)(pm + 4), (uint16_t)(pci_read16(pd, (uint16_t)(pm + 4)) & ~3u));
        delay_us(10000);
    }
    pci_enable(pd, PCI_EN_MEM);
    c->r = pci_map_bar(pd, 0);
    c->aq.sq = mod_dma_alloc(self, PG, PG);
    c->aq.cq = mod_dma_alloc(self, PG, PG);
    c->io.sq = mod_dma_alloc(self, PG, PG);
    c->io.cq = mod_dma_alloc(self, PG, PG);
    c->io.prp = mod_dma_alloc(self, (DEPTH - 1) * PG, PG);
    c->idbuf = mod_dma_alloc(self, PG, PG);
    c->bounce = mod_dma_alloc(self, BOUNCE, PG);
    if (!c->r || !c->aq.sq || !c->aq.cq || !c->io.sq || !c->io.cq || !c->io.prp || !c->idbuf || !c->bounce) {
        int none = !c->r;
        n_free(c);
        return none ? -ENODEV : -ENOMEM;
    }
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);         /* QEMU only */
    if (n > 0) { cl[n] = 0; if (strstr(cl, "nvme.stuck=1") && !no) c->fault = 4; if (now && strstr(cl, "nvme.hang=1")) for (;;) __asm__ volatile ("cli; pause"); }
    ctrl[no] = c;
    if (now) {
        c->with_kernel = 1;
        up(c);
        return 0;
    }
    if (mod_task_spawn(self, "nvme", bring_up, c, 0) < 0) { ctrl[no] = 0; n_free(c); return -ENOMEM; }
    return 0;
}

static int n_probe(struct module *self, const struct pci_dev *pd)
{
    static int seen;
    const struct area_info *a = seen < nvme_count() ? from_nvme() : 0;
    if (pd->class_code != 1 || pd->subclass != 8 || pd->prog_if != 2) return -ENODEV;
    int rc = probe(self, pd, a != 0);
    if (a && ++seen == nvme_count()) own_decide(a);       /* DeviOS started from an NVMe drive: all of them first, then the decision, once */
    return rc;
}

/* unload, or the core gives way to a new one (then no other task runs any more: no mutex here) */
static void n_remove(struct module *self, const struct pci_dev *pd, int handover)
{
    (void)self; (void)handover;
    for (int i = 0; i < MAXC; i++) {
        struct nvc *c = ctrl[i];
        if (!c || c->pd != pd) continue;
        if (img && img->ns->c == c && img->reg) { img->reg = 0; blk_unregister(&img->dev); }
        for (int k = 0; k < MAXNS; k++) if (c->ns[k].reg) { c->ns[k].reg = 0; blk_unregister(&c->ns[k].dev); }
        int was = c->state;
        q_off(&c->io);
        q_off(&c->aq);
        c->dead_ms = 0;
        c->state = ST_DEAD;
        if (was == ST_LIVE) ctrl_shutdown(c);
        if (was != ST_DEAD && ctrl_off(c)) bus_master(c, 0);
        fail_all(&c->io, -EIO);
    }
}

static void n_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    for (int i = 0; i < MAXC; i++) if (ctrl[i]) { struct nvc *c = ctrl[i]; ctrl[i] = 0; n_free(c); }
    img_free();
}

/* acpi.ko calls it (mod_symbol) when the files are safe and the power goes next: the drive hears of it, as from every
 * other system, and does not count an unexpected power cut */
void nvme_power_off(void);
void nvme_power_off(void)
{
    for (int i = 0; i < MAXC; i++) {
        struct nvc *c = ctrl[i];
        if (!c || c->state != ST_LIVE) continue;
        c->state = ST_DEAD;
        c->dead_ms = 0;
        for (int k = 0; k < 200 && c->calls; k++) moment(1);
        q_off(&c->io);
        q_off(&c->aq);
        ctrl_shutdown(c);
    }
}
MOD_EXPORT(nvme_power_off)

static int reading(char *msg, int cap)
{
    for (int i = 0; i < MAXC; i++) if (ctrl[i] && ctrl[i]->calls) { ksnprintf(msg, (size_t)cap, "something is reading"); return 1; }
    return 0;
}

/* what it shows in /media goes first; when the answer is "in use" after that, it comes back (n_poll) */
static int n_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self; (void)reload;
    if (reading(msg, cap)) return -EBUSY;
    if (!task_in_main()) unshow(0);
    if (img && img->reg && mounted(&img->dev)) {           /* DeviOS's own root in the image file: the new one comes with the next start */
        ksnprintf(msg, (size_t)cap, "%s is mounted", img->dev.name);
        return -EBUSY;
    }
    for (int i = 0; i < MAXC; i++)
        for (int k = 0; ctrl[i] && k < MAXNS; k++)
            if (ctrl[i]->ns[k].reg && mounted(&ctrl[i]->ns[k].dev)) {
                ksnprintf(msg, (size_t)cap, "%s is mounted", ctrl[i]->ns[k].dev.name);
                show_due = 1;
                return -EBUSY;
            }
    if (!reading(msg, cap)) return 0;
    show_due = 1;
    return -EBUSY;
}
static const struct mod_hook n_hooks[] = { { "busy", (const void *)n_busy }, { 0, 0 } };

#include "nvme_esp.c"
#include "nvme_info.c"

static int n_init(struct module *self)
{
    ptext_add(&nvmeinfo_file, self);
    return mod_poller_add(self, n_poll, self);
}

MOD_INFO_BEGIN("nvme", "1.0", "NVMe drives")
    .npci = 1, .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x01, 0x08, 0 } },
    .init = n_init, .probe = n_probe, .remove = n_remove, .exit = n_exit,
    .hooks = n_hooks,
MOD_INFO_END
