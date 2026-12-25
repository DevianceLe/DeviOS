/* xfs_cache.c -- the XFS driver's write-back block cache and its
 * journal (crash safety without the XFS log format).
 *
 * The cache.  Every block the driver reads or writes goes through 4 KiB
 * pages (a mask of the 512-byte sectors they hold).  Metadata writes
 * (xfs_wr: AG headers, btree, inode, directory and superblock blocks) and
 * file data writes (xfs_wr_data) only change pages; reads see the newest
 * bytes.  Clean pages are evicted oldest first.
 *
 * Crash safety.  Metadata reaches its home blocks only through the journal,
 * whole operations at a time: a commit (fsync, sync, every 5 s, or when a
 * lot is dirty) runs between operations, so the dirty metadata is a
 * consistent file system.  It writes
 *   1. the "ordered" data: file blocks allocated (or turned from unwritten
 *      to written) since the last commit, so a committed extent never shows
 *      old disk bytes; for fsync also the file's own other dirty data;
 *   2. one journal transaction: descriptor blocks (each page's home address
 *      and sector mask), the pages, a commit block with the CRC of it all;
 *   3. FLUSH CACHE: from here the transaction survives a power cut.
 * A checkpoint (journal half full, many committed pages, 10 s idle, sync,
 * unmount) later writes the committed copies home, FLUSH CACHE, then empties
 * the journal (its header block: the next sequence number), FLUSH CACHE.
 * Mount replays every transaction whose commit block and CRC are good.
 * Blocks freed by an operation stay out of the allocator until the
 * transaction that freed them is on the disk (the "busy" extents: a
 * reused block written as file data before that could overwrite metadata
 * the last committed state still has); a page that was journaled as
 * metadata and is then written as file data gets a revoke record, so replay
 * does not put the old metadata back over it.
 *
 * The journal lives in the XFS internal log, from log block 9 (log block 0
 * keeps mkfs's unmount record, so the log stays "clean" for Linux and for
 * log_clean; every 512-byte sector of ours starts with 4 zero bytes, which
 * Linux reads as an old cycle-0 log block).  Log block 8 is the journal's
 * header.  A file system whose log head is not at its start (a log Linux
 * wrote) gets no journal: the cache then writes through, as before.
 *
 * Locking: fs->oplk is held by every file system operation (xfs_fsops) and
 * by the cache's own work; the FLUSH CACHE waits run with it released.
 * oplk is a sleeping mutex and every disk wait sleeps (the
 * big kernel lock goes to other tasks and programs meanwhile); the waits for
 * another task's commit sleep too (task_io_wait on xc->committing / gen_done).
 *
 * Reading.  What a read lacks comes in as one command, with
 * read-ahead (xc_ra: a file read in order gets growing windows up to 1 MiB,
 * any other a cluster; metadata the 64 KiB around it), and stays in the cache:
 *   - A read-only operation (xfs_write.c's RD_OP) does not hold oplk while the
 *     disk works.  It runs with xc->try set; at the first page the cache lacks
 *     xc_rd gives up with -EAGAIN and notes it in xc->want; xc_again reads it
 *     with oplk released, puts it into the cache and the operation runs again
 *     from its start.  Operations that write run as before, oplk held.
 *   - Such a read (struct rio) may only add pages the cache did not have when
 *     it began and that nobody wrote since (xc_wr clears their bits): the bytes
 *     it brings are never older than what the cache or the disk was given.
 *   - Clean pages are COLD (read once, or written back) until something uses
 *     them again more than a second later; then CLEAN.  Cold ones go first, so
 *     reading one big file does not push out what is used all the time.
 *   - Past the first `base` pages the pages are program frames (pm_alloc), up to
 *     an eighth of RAM, and go back when less than an eighth of RAM is free. */
#include "xfs_int.h"
#include "clock.h"
#include "task.h"
#include "mem.h"
#include "uproc.h"

#define XS_CLEAN 0
#define XS_META  1
#define XS_DATA  2
#define XS_COLD  3            /* clean, not used again since it was read */
#define NLIST    4
#define XF_ORDERED 1
#define XF_INCKV   2            /* in xc->ckv (never evicted) */
#define XF_AHEAD   8            /* read ahead and not used yet */
#define XF_PM      4            /* d is a program frame (pm_alloc), not from chunks */

#define J_MAGIC_SB  0x44564a53u   /* "DVJS" */
#define J_MAGIC_D   0x44564a44u   /* "DVJD" */
#define J_MAGIC_C   0x44564a43u   /* "DVJC" */
#define J_PER_DESC  70            /* 7 sectors x 10 entries */
#define J_FIRST     9             /* first journal block in the log */

struct xpage {
    uint64_t pg;                  /* device sector / 8 */
    struct xpage *hnext, *prev, *next;
    uint8_t *d;                   /* 4096 bytes */
    uint8_t *ck;                  /* the committed bytes, not yet home */
    uint64_t ino;                 /* data: whose */
    uint8_t valid, dirty, ckmask, state, flags;
    uint16_t used;                /* COLD: first use (clock_ms / 256, never 0), 0: none yet */
};

/* a read with oplk released (or the claim on its pages) */
#define RIO_MAX 256               /* pages: 1 MiB */
struct rio {
    volatile int busy;
    volatile uint32_t seq;        /* counts its uses: who waits for one read does not wait for the next */
    uint64_t pg;
    uint32_t n;
    uint64_t miss[RIO_MAX / 64];  /* pages it may add */
};
#define NRIO 16
#define PMFREE 256

struct busy { uint32_t agno, agbno, len; };

struct xcache {
    struct xfs_fs *fs;
    struct vfs_mnt *m;
    struct xpage **hash;
    uint32_t hmask;
    struct xpage head[NLIST];     /* list heads by state: clean (LRU), meta, data, cold (LRU) */
    uint32_t n, max, cnt[NLIST], nord, ckmax;
    uint32_t base, nbase;         /* pages with buffers from chunks: at most, now */
    uint64_t *pmfree; uint32_t npmfree;        /* frames for the next pages */
    struct rio rio[NRIO];
    int try;                      /* a read-only operation runs: xc_rd may give up (-EAGAIN) */
    uint64_t want, want_end;      /* then: the page it lacks, the end of that read (0: nothing) */
    uint32_t ra;                  /* xc_ra: read this many pages ahead ... */
    uint64_t ra_end;              /* ... but not past this page */
    uint32_t near, n_ahead, n_used;      /* xc_near: pages; read ahead lately, and used of those */
    uint64_t bad_t;               /* a read failed then (ms): for 10 s nothing is read along */
    uint64_t lim_pg, log0, log1;  /* pages of the file system; its log (written past the cache) */
    uint64_t s_hit, s_cmd, s_rd, s_ahead, s_t;     /* pages found, commands, pages read, of them ahead; last log line */
    uint8_t **bufs; uint32_t nbufs, capbufs;   /* free 4 KiB buffers */
    uint8_t **chunks; uint32_t nchunks, capchunks, maxchunks;
    struct xpage *freepg;
    uint8_t *stage, *tmp;         /* 1 MiB staging, 4 KiB */
    int jon;                      /* journaling */
    uint64_t jsb, jstart, jend, jhead;   /* daddrs */
    uint64_t seq;                 /* the next transaction's number */
    uint64_t *rev; uint32_t nrev, caprev;
    struct xpage **ckv; uint32_t nckv, capckv;
    struct busy *pf; uint32_t npf, cappf;    /* freed by operations since the last commit */
    struct busy *bz; uint32_t nbz, capbz;    /* freed, journaled, waiting for the FLUSH */
    int in_commit;
    volatile int committing;
    /* group commit: fsync asks for a commit that starts after it (gen_start
     * then gen_done count them); the files whose data it writes */
    volatile uint64_t gen_start, gen_done;
    int unflushed;                /* written since the last FLUSH CACHE began */
    uint64_t want_at;             /* a deferred fsync: commit by then (ms) */
    volatile int gen_rc;
    uint64_t req[32]; uint32_t nreq;
    uint64_t meta_t, data_t, last_op;        /* ms */
    uint64_t commits, ckpts, jbytes;
    uint64_t t_data, t_j, t_fl, t_re, t_ck, n_dpg, n_jpg;   /* us, pages (the commit log line) */
};

/* ------------------------------------------------------------- pages */
static void l_del(struct xpage *p) { p->prev->next = p->next; p->next->prev = p->prev; }
static void l_add(struct xcache *xc, struct xpage *p, int st)
{
    struct xpage *h = &xc->head[st];
    p->prev = h->prev; p->next = h;
    h->prev->next = p; h->prev = p;
}
static void set_state(struct xcache *xc, struct xpage *p, int st)
{
    l_del(p);
    xc->cnt[p->state]--;
    if (p->state == XS_DATA && (p->flags & XF_ORDERED)) xc->nord--;
    if (st != XS_DATA) p->flags &= ~XF_ORDERED;
    p->used = 0;
    p->state = (uint8_t)st;
    xc->cnt[st]++;
    l_add(xc, p, st);
}
static uint32_t h_of(struct xcache *xc, uint64_t pg) { return (uint32_t)((pg * 0x9E3779B97F4A7C15ull) >> 40) & xc->hmask; }
static struct xpage *find(struct xcache *xc, uint64_t pg)
{
    for (struct xpage *p = xc->hash[h_of(xc, pg)]; p; p = p->hnext) if (p->pg == pg) return p;
    return 0;
}

static uint8_t *buf_get(struct xcache *xc)
{
    if (!xc->nbufs) {
        if (xc->nchunks >= xc->maxchunks) return 0;
        uint8_t *c = kmalloc(1u << 20);
        if (!c) return 0;
        if (xc->nchunks == xc->capchunks) {
            uint32_t nc = xc->capchunks ? xc->capchunks * 2 : 64;
            uint8_t **a = krealloc(xc->chunks, nc * sizeof *a);
            if (!a) { kmfree(c); return 0; }
            xc->chunks = a; xc->capchunks = nc;
        }
        if (xc->capbufs < (xc->nchunks + 1) * 256) {          /* room for every buffer back */
            uint32_t nc = xc->capbufs ? xc->capbufs * 2 : 1024;
            while (nc < (xc->nchunks + 1) * 256) nc *= 2;
            uint8_t **a = krealloc(xc->bufs, nc * sizeof *a);
            if (!a) { kmfree(c); return 0; }
            xc->bufs = a; xc->capbufs = nc;
        }
        xc->chunks[xc->nchunks++] = c;
        for (int i = 255; i >= 0; i--) xc->bufs[xc->nbufs++] = c + (size_t)i * 4096;
    }
    return xc->bufs[--xc->nbufs];
}
static void buf_put(struct xcache *xc, uint8_t *b) { if (b) xc->bufs[xc->nbufs++] = b; }

/* frames programs can still have, and how many of them stay theirs */
static uint64_t ram_room(void)
{
    uint64_t t, f, u, lim = pm_limit_pages();
    pm_stats(&t, &f, &u);
    return lim > u ? lim - u : 0;
}
static uint64_t ram_keep(void) { return pm_limit_pages() / 8; }

/* a page's buffer: from chunks up to base pages, then a program frame */
static uint8_t *pbuf_get(struct xcache *xc, uint8_t *flags)
{
    uint8_t *b;
    *flags = 0;
    if (xc->nbase < xc->base && (b = buf_get(xc))) { xc->nbase++; return b; }
    *flags = XF_PM;
    if (xc->npmfree) return (uint8_t *)(uintptr_t)xc->pmfree[--xc->npmfree];
    if (!xc->pmfree || ram_room() <= ram_keep()) return 0;
    return (uint8_t *)(uintptr_t)pm_alloc(0, 0);
}
static void pbuf_put(struct xcache *xc, uint8_t *b, uint8_t flags)
{
    if (!(flags & XF_PM)) { xc->nbase--; buf_put(xc, b); }
    else if (xc->npmfree < PMFREE) xc->pmfree[xc->npmfree++] = (uint64_t)(uintptr_t)b;
    else pm_free((uint64_t)(uintptr_t)b);
}

static void page_free(struct xcache *xc, struct xpage *p)
{
    struct xpage **pp = &xc->hash[h_of(xc, p->pg)];
    while (*pp != p) pp = &(*pp)->hnext;
    *pp = p->hnext;
    l_del(p);
    xc->cnt[p->state]--;
    if (p->state == XS_DATA && (p->flags & XF_ORDERED)) xc->nord--;
    pbuf_put(xc, p->d, p->flags);
    buf_put(xc, p->ck);
    xc->n--;
    p->next = xc->freepg;
    xc->freepg = p;
}

static int wb_data(struct xfs_fs *fs, uint64_t ino, int mode);
#define WB_ORDERED 1      /* ordered pages, and the pages of the files fsync asked for (xc->req) */
#define WB_ALL     2
#define WB_SOME    3      /* the oldest 4096 pages (16 MiB: memory, the daemon; short lock holds) */

/* up to want clean pages go, the oldest first: cold ones while they are over
 * a quarter of the cache (they give way to each other), then the others */
static uint32_t evict(struct xcache *xc, uint32_t want)
{
    uint32_t freed = 0;
    for (int pass = 0; pass < 3 && freed < want; pass++) {
        int st = pass == 1 ? XS_CLEAN : XS_COLD;
        for (struct xpage *q = xc->head[st].next, *nx; q != &xc->head[st] && freed < want; q = nx) {
            if (!pass && xc->cnt[XS_COLD] <= xc->n / 4) break;
            nx = q->next;
            if (!(q->flags & XF_INCKV)) { page_free(xc, q); freed++; }
        }
    }
    return freed;
}

/* p is used: to the young end of its list; a cold page used again later is
 * one worth keeping (the many small reads of one pass over it do not count) */
static void touch_page(struct xcache *xc, struct xpage *p)
{
    if (p->flags & XF_AHEAD) { p->flags &= ~XF_AHEAD; xc->n_used++; }
    if (p->flags & XF_INCKV) return;
    if (p->state == XS_CLEAN) { l_del(p); l_add(xc, p, XS_CLEAN); return; }
    if (p->state != XS_COLD) return;
    uint16_t now = (uint16_t)((clock_ms() >> 8) | 1);
    if (!p->used) p->used = now;
    else if ((uint16_t)(now - p->used) > 4) { set_state(xc, p, XS_CLEAN); return; }
    l_del(p); l_add(xc, p, XS_COLD);
}

/* a page for pg (a new one holds nothing yet, cold); 0 when out of memory */
static struct xpage *get(struct xfs_fs *fs, uint64_t pg)
{
    struct xcache *xc = fs->xc;
    struct xpage *p = find(xc, pg);
    if (p) { touch_page(xc, p); return p; }
    if (xc->n >= xc->max && !evict(xc, 64) && xc->cnt[XS_DATA]) {
        /* no clean page: write data out first */
        wb_data(fs, 0, WB_SOME);
        evict(xc, 64);
    }
    uint8_t fl, *b = pbuf_get(xc, &fl);
    if (!b) {
        /* no memory for more pages: the clean ones make room */
        evict(xc, 64);
        if (!(b = pbuf_get(xc, &fl))) return 0;
    }
    if (xc->freepg) { p = xc->freepg; xc->freepg = p->next; }
    else if (!(p = kmalloc(sizeof *p))) { pbuf_put(xc, b, fl); return 0; }
    memset(p, 0, sizeof *p);
    p->pg = pg;
    p->d = b;
    p->flags = fl;
    p->state = XS_COLD;
    p->hnext = xc->hash[h_of(xc, pg)];
    xc->hash[h_of(xc, pg)] = p;
    xc->n++;
    xc->cnt[XS_COLD]++;
    l_add(xc, p, XS_COLD);
    return p;
}

/* the sectors of want that the page lacks, from the disk */
static int fill(struct xfs_fs *fs, struct xpage *p, uint8_t want)
{
    if ((p->valid & want) == want) return 0;
    int rc = blk_read(fs->dev, p->pg * 8, 8, fs->xc->tmp);
    if (rc) return rc;
    for (int s = 0; s < 8; s++)
        if (!(p->valid & (1u << s))) memcpy(p->d + s * 512, fs->xc->tmp + s * 512, 512);
    p->valid = 0xff;
    return 0;
}

static uint8_t smask(uint64_t daddr, uint64_t end, uint64_t pg)
{
    uint64_t a = daddr > pg * 8 ? daddr : pg * 8, b = end < pg * 8 + 8 ? end : pg * 8 + 8;
    return (uint8_t)(((1u << (b - a)) - 1) << (a - pg * 8));
}

/* the next xc_rd may read `pages` more than asked, not past the page of end
 * (a device sector); it forgets that when it returns */
void xc_ra(struct xfs_fs *fs, uint32_t pages, uint64_t end)
{
    if (!fs->xc) return;
    fs->xc->ra = pages;
    fs->xc->ra_end = end / 8;
}
/* how many pages are worth reading along with one that needs a seek: a hard
 * disk moves 1 MiB in the time of a seek, so as long as much of what was read
 * along gets used it is more (up to 512 KiB), else less (32 KiB) */
uint32_t xc_near(struct xfs_fs *fs)
{
    struct xcache *xc = fs->xc;
    /* what was read along gets used later, so growing asks for less than shrinking */
    int up = xc->n_used >= 1024 && xc->n_used * 3 > xc->n_ahead, down = xc->n_ahead >= 16384 && xc->n_used * 8 < xc->n_ahead;
    if (up && xc->near < 128) xc->near *= 2;
    if (down && xc->near > 8) xc->near /= 2;
    if (up || xc->n_ahead >= 16384) { xc->n_ahead /= 2; xc->n_used /= 2; }
    return xc->near;
}
int xc_has(struct xfs_fs *fs, uint64_t daddr) { return fs->xc && find(fs->xc, daddr / 8) != 0; }

/* what to read for the page at pg of a read that ends at end: *n pages from the
 * one returned */
static uint64_t extent_of(struct xcache *xc, uint64_t pg, uint64_t end, uint32_t *n)
{
    uint64_t a = pg, b = end > pg ? end : pg + 1;
    if (xc->bad_t && clock_ms() - xc->bad_t < 10000) { *n = 1; return pg; }
    if (b > a + RIO_MAX) b = a + RIO_MAX;
    if (xc->ra) {
        if (b < pg + xc->ra) b = pg + xc->ra;
        if (b > xc->ra_end) b = xc->ra_end > end ? xc->ra_end : end;
        a = pg & ~7ull;                               /* the 32 KiB it is in */
    } else {
        a = pg & ~15ull;                              /* metadata: 64 KiB (an inode chunk is 32) */
        if (b < a + 16) b = a + 16;
    }
    if (b > a + RIO_MAX) b = a + RIO_MAX;
    if (b > xc->lim_pg) b = xc->lim_pg;
    /* never the log: it is written past the cache */
    if (a < xc->log1 && b > xc->log0) { if (pg < xc->log0) b = xc->log0; else if (pg >= xc->log1) a = xc->log1; else { a = pg; b = pg + 1; } }
    if (b <= pg) b = pg + 1;
    while (a < pg && find(xc, a)) a++;
    while (b > pg + 1 && find(xc, b - 1)) b--;
    *n = (uint32_t)(b - a);
    return a;
}

struct rio_w { struct rio *r; uint32_t seq; };
static int rio_done(void *a) { struct rio_w *w = a; return !w->r->busy || w->r->seq != w->seq; }

/* pages [a, a+n) (needed: pg up to end) into the cache with one command, oplk
 * released meanwhile when rel.  0: something changed, look again; <0: error */
static int fetch(struct xfs_fs *fs, uint64_t pg, uint64_t end, uint64_t a, uint32_t n, int rel)
{
    struct xcache *xc = fs->xc;
    struct rio *r = 0;
    for (int i = 0; i < NRIO && rel; i++) {
        struct rio *q = &xc->rio[i];
        if (!q->busy) { r = q; continue; }
        if (q->pg >= a + n || q->pg + q->n <= a) continue;
        if (pg >= q->pg && pg < q->pg + q->n) { r = q; break; }     /* it is on its way */
        if (q->pg > pg) n = (uint32_t)(q->pg - a);
        else { n -= (uint32_t)(q->pg + q->n - a); a = q->pg + q->n; }
    }
    if (rel && (!r || r->busy)) {                     /* wait for it (or, all in use, for any) */
        struct rio_w w = { r ? r : &xc->rio[0], 0 };
        w.seq = w.r->seq;
        xfs_opunlock(fs);
        if (task_io_wait(rio_done, &w, 0)) task_yield();
        xfs_oplock(fs);
        return 0;
    }
    uint8_t *b = kmalloc((size_t)n * 4096);
    if (!b && n > 1) { a = pg; n = 1; b = kmalloc(4096); }
    if (!b) return -ENOMEM;
    struct rio loc;
    if (!rel) r = &loc;
    r->pg = a; r->n = n;
    memset(r->miss, 0, sizeof r->miss);
    for (uint32_t i = 0; i < n; i++) if (!find(xc, a + i)) r->miss[i / 64] |= 1ull << (i & 63);
    if (rel) { r->seq++; r->busy = 1; xfs_opunlock(fs); }
    int rc = blk_read(fs->dev, a * 8, n * 8, b);
    if (rel) xfs_oplock(fs);
    xc->s_cmd++;
    if (rc && n > 1) xc->bad_t = clock_ms() | 1;
    for (uint32_t i = 0; i < n && !rc; i++) {
        if (!(r->miss[i / 64] >> (i & 63) & 1) || find(xc, a + i)) continue;
        struct xpage *p = get(fs, a + i);
        if (!p) { if (a + i <= pg) rc = -ENOMEM; break; }
        memcpy(p->d, b + (size_t)i * 4096, 4096);
        p->valid = 0xff;
        xc->s_rd++;
        if (a + i < pg || a + i >= end) { p->flags |= XF_AHEAD; xc->n_ahead++; xc->s_ahead++; }
    }
    if (rel) r->busy = 0;
    kmfree(b);
    return rc;
}

/* a read-only operation begins its k-th try: xc_rd may give up (not in the main
 * loop, which cannot sleep, and not after many tries or an error: then it
 * reads what it needs itself, oplk held, no more than that) */
#define TRY_MAX 600
void xc_try(struct xfs_fs *fs, int k)
{
    struct xcache *xc = fs->xc;
    if (!xc) return;
    xc->want_end = 0;
    xc->ra = 0;
    xc->try = k >= 0 && k < TRY_MAX && !task_in_main();
}
/* it returned: 1: it lacked something, which was read: run it again as try *k */
int xc_again(struct xfs_fs *fs, int *k)
{
    struct xcache *xc = fs->xc;
    if (!xc) return 0;
    int t = xc->try;
    xc->try = 0;
    if (!t || !xc->want_end) return 0;
    uint32_t n;
    uint64_t pg = xc->want, end = xc->want_end, a = extent_of(xc, pg, end, &n);
    *k = fetch(fs, pg, end, a, n, 1) ? TRY_MAX : *k + 1;
    return 1;
}

int xc_rd(struct xfs_fs *fs, uint64_t daddr, uint32_t n, void *buf)
{
    struct xcache *xc = fs->xc;
    uint8_t *o = buf;
    uint64_t end = daddr + n, pe = (end + 7) / 8;
    if (xc->try)
        for (uint64_t pg = daddr / 8; pg < pe; pg++)
            if (!find(xc, pg)) { xc->want = pg; xc->want_end = pe; return -EAGAIN; }
    int rc = 0;
    for (uint64_t pg = daddr / 8; pg < pe && !rc; pg++) {
        uint8_t m = smask(daddr, end, pg);
        struct xpage *p = find(xc, pg);
        if (!p) {
            uint32_t k;
            uint64_t a = extent_of(xc, pg, pe, &k);
            /* an error may be in what was only read along */
            if ((rc = fetch(fs, pg, pe, a, k, 0)) && k > 1 && rc != -ENOMEM) rc = fetch(fs, pg, pe, pg, 1, 0);
            if (rc && rc != -ENOMEM) break;
            rc = 0;
            p = find(xc, pg);
        } else xc->s_hit++;
        if (!p) {
            /* no memory: this page uncached (a page that is not cached holds nothing dirty) */
            uint64_t a = daddr > pg * 8 ? daddr : pg * 8, b = end < pg * 8 + 8 ? end : pg * 8 + 8;
            rc = blk_read(fs->dev, a, (uint32_t)(b - a), o + (a - daddr) * 512);
            continue;
        }
        touch_page(xc, p);
        if ((rc = fill(fs, p, m))) break;
        if (m == 0xff) { memcpy(o + (pg * 8 - daddr) * 512, p->d, 4096); continue; }
        for (int s = 0; s < 8; s++)
            if (m & (1u << s)) memcpy(o + (pg * 8 + s - daddr) * 512, p->d + s * 512, 512);
    }
    xc->ra = 0;
    return rc;
}

/* the disk's bytes, with the sectors that are not home yet (dirty, or
 * committed and waiting for the checkpoint) from the cache: what a lost
 * write would make differ (xfs_check_disk) */
int xc_rd_disk(struct xfs_fs *fs, uint64_t daddr, uint32_t n, void *buf)
{
    struct xcache *xc = fs->xc;
    uint8_t *o = buf;
    uint64_t end = daddr + n;
    int rc = blk_read(fs->dev, daddr, n, buf);
    if (rc) return rc;
    for (uint64_t pg = daddr / 8; pg * 8 < end; pg++) {
        struct xpage *p = find(xc, pg);
        if (!p) continue;
        uint8_t m = smask(daddr, end, pg) & (p->dirty | p->ckmask);
        for (int s = 0; s < 8; s++)
            if (m & (1u << s)) memcpy(o + (pg * 8 + s - daddr) * 512, p->d + s * 512, 512);
    }
    return 0;
}

/* data: file data (ino, ordered), else metadata */
int xc_wr(struct xfs_fs *fs, uint64_t daddr, uint32_t n, const void *buf, int data, uint64_t ino, int ordered)
{
    int kind = data ? XS_DATA : XS_META;
    struct xcache *xc = fs->xc;
    const uint8_t *in = buf;
    uint64_t end = daddr + n, now = clock_ms();
    for (int i = 0; i < NRIO; i++) {                  /* reads on their way are older than this */
        struct rio *r = &xc->rio[i];
        if (!r->busy) continue;
        for (uint64_t pg = daddr / 8; pg * 8 < end; pg++)
            if (pg >= r->pg && pg < r->pg + r->n) r->miss[(pg - r->pg) / 64] &= ~(1ull << ((pg - r->pg) & 63));
    }
    if (!xc->jon) {
        /* no journal: write-through, as before; cached copies follow */
        for (uint64_t pg = daddr / 8; pg * 8 < end; pg++) {
            struct xpage *p = find(xc, pg);
            if (!p) continue;
            uint8_t m = smask(daddr, end, pg);
            for (int s = 0; s < 8; s++)
                if (m & (1u << s)) memcpy(p->d + s * 512, in + (pg * 8 + s - daddr) * 512, 512);
            p->valid |= m;
        }
        return blk_write(fs->dev, daddr, n, buf);
    }
    for (uint64_t pg = daddr / 8; pg * 8 < end; pg++) {
        uint8_t m = smask(daddr, end, pg);
        struct xpage *p = get(fs, pg);
        if (!p) {
            /* out of memory: everything out, then try once more */
            wb_data(fs, 0, WB_ALL);
            if (!(p = get(fs, pg))) {
                klog(KLOG_ERR, "xfs: %s: cache out of memory: %u pages (%u meta, %u data), %u committed copies, %u MiB in buffers",
                     fs->dev->name, xc->n, xc->cnt[XS_META], xc->cnt[XS_DATA], xc->nckv, xc->nchunks);
                return -ENOMEM;
            }
        }
        for (int s = 0; s < 8; s++)
            if (m & (1u << s)) memcpy(p->d + s * 512, in + (pg * 8 + s - daddr) * 512, 512);
        p->valid |= m;
        if (kind == XS_DATA) {
            if (p->ck) {                       /* journaled metadata, now file data: revoke */
                if (xc->nrev == xc->caprev) {
                    uint32_t c = xc->caprev ? xc->caprev * 2 : 64;
                    uint64_t *a = krealloc(xc->rev, c * sizeof *a);
                    if (!a) return -ENOMEM;
                    xc->rev = a; xc->caprev = c;
                }
                xc->rev[xc->nrev++] = pg;
                buf_put(xc, p->ck);
                p->ck = 0; p->ckmask = 0;
                if (!xc->meta_t) xc->meta_t = now;
            }
            if (p->state != XS_DATA) {
                if (!xc->cnt[XS_DATA]) xc->data_t = now;
                set_state(xc, p, XS_DATA);
            }
            p->ino = ino;
            if (ordered && !(p->flags & XF_ORDERED)) { p->flags |= XF_ORDERED; xc->nord++; }
        } else if (p->state != XS_META) {
            if (!xc->meta_t) xc->meta_t = now;
            set_state(xc, p, XS_META);
        }
        p->dirty |= m;
    }
    return 0;
}

/* ------------------------------------------------------ writing out */
static int pcmp(const void *a, const void *b)
{
    uint64_t x = (*(struct xpage *const *)a)->pg, y = (*(struct xpage *const *)b)->pg;
    return x < y ? -1 : x > y;
}

/* sectors of pages (sorted) to the disk, runs merged; src: 0 page bytes, 1 checkpoint copies */
static int write_runs(struct xfs_fs *fs, struct xpage **v, uint32_t nv, int src)
{
    struct xcache *xc = fs->xc;
    uint64_t start = 0;
    uint32_t ns = 0;
    int rc = 0;
    for (uint32_t k = 0; k < nv && !rc; k++) {
        struct xpage *p = v[k];
        uint8_t m = src ? p->ckmask : p->dirty;
        const uint8_t *d = src ? p->ck : p->d;
        for (int s = 0; s < 8 && !rc; s++) {
            if (!(m & (1u << s))) continue;
            uint64_t lba = p->pg * 8 + (uint64_t)s;
            if (ns && (lba != start + ns || ns == 2048)) { rc = blk_write(fs->dev, start, ns, xc->stage); ns = 0; }
            if (!ns) start = lba;
            memcpy(xc->stage + (size_t)ns * 512, d + s * 512, 512);
            ns++;
        }
    }
    if (!rc && ns) rc = blk_write(fs->dev, start, ns, xc->stage);
    if (nv) xc->unflushed = 1;
    return rc;
}

static int is_req(struct xcache *xc, uint64_t ino)
{
    for (uint32_t i = 0; i < xc->nreq; i++) if (xc->req[i] == ino) return 1;
    return 0;
}

/* dirty file data out (oplk held) */
static int wb_data(struct xfs_fs *fs, uint64_t ino, int mode)
{
    struct xcache *xc = fs->xc;
    uint32_t nd = xc->cnt[XS_DATA];
    if (!nd || (mode == WB_ORDERED && !xc->nord && !xc->nreq)) return 0;
    (void)ino;
    struct xpage **v = kmalloc(nd * sizeof *v);
    if (!v) return -ENOMEM;
    uint32_t nv = 0, lim = mode == WB_SOME && nd > 4096 ? 4096 : nd;
    for (struct xpage *p = xc->head[XS_DATA].next; p != &xc->head[XS_DATA] && nv < lim; p = p->next)
        if (mode != WB_ORDERED || (p->flags & XF_ORDERED) || is_req(xc, p->ino)) v[nv++] = p;
    kqsort(v, nv, sizeof *v, pcmp);
    int rc = write_runs(fs, v, nv, 0);
    if (!rc)
        for (uint32_t i = 0; i < nv; i++) { v[i]->dirty = 0; set_state(xc, v[i], XS_COLD); }
    if (!xc->cnt[XS_DATA]) xc->data_t = 0;
    kmfree(v);
    return rc;
}

/* ------------------------------------------------------------ journal */
static int jsb_write(struct xfs_fs *fs)
{
    struct xcache *xc = fs->xc;
    uint8_t *b = xc->tmp;
    memset(b, 0, 4096);
    put_be32(b + 4, J_MAGIC_SB);
    put_be32(b + 8, 1);
    memcpy(b + 16, fs->uuid, 16);
    put_be64(b + 32, xc->seq);
    put_be32(b + 40, disk_crc32c(0, b, 40));
    return blk_write(fs->dev, xc->jsb, 8, b);
}

/* blocks a transaction of the current dirty metadata and revokes needs */
static uint64_t j_need(struct xcache *xc)
{
    uint32_t ent = xc->cnt[XS_META] + xc->nrev;
    return (uint64_t)xc->cnt[XS_META] + (ent + J_PER_DESC - 1) / J_PER_DESC + 2;
}

struct jw { struct xfs_fs *fs; uint64_t pos; uint32_t ns, crc; int rc; };
static void jw_block(struct jw *w, const uint8_t *b)
{
    struct xcache *xc = w->fs->xc;
    if (w->rc) return;
    w->crc = disk_crc32c(w->crc, b, 4096);
    memcpy(xc->stage + (size_t)w->ns * 512, b, 4096);
    w->ns += 8;
    if (w->ns == 2048) { w->rc = blk_write(w->fs->dev, w->pos, w->ns, xc->stage); w->pos += w->ns; w->ns = 0; }
}
static void jw_end(struct jw *w)
{
    if (!w->rc && w->ns) w->rc = blk_write(w->fs->dev, w->pos, w->ns, w->fs->xc->stage);
    w->pos += w->ns;
    w->ns = 0;
}

/* entry e of a descriptor: sector 1 + e / 10, 8 + (e % 10) * 48 */
static uint8_t *d_ent(uint8_t *d, uint32_t e) { return d + 512 * (1 + e / 10) + 8 + (e % 10) * 48; }

/* one transaction: the dirty metadata pages and the revokes (oplk held) */
static int jwrite(struct xfs_fs *fs)
{
    struct xcache *xc = fs->xc;
    uint32_t np = xc->cnt[XS_META], ne = np + xc->nrev;
    if (!ne) return 0;
    if (xc->jhead + j_need(xc) * 8 > xc->jend) return -ENOSPC;
    struct xpage **v = kmalloc((np + 1) * sizeof *v);
    uint8_t *desc = kmalloc(4096), *pb = kmalloc(4096);
    if (!v || !desc || !pb) { kmfree(v); kmfree(desc); kmfree(pb); return -ENOMEM; }
    uint32_t nv = 0;
    for (struct xpage *p = xc->head[XS_META].next; p != &xc->head[XS_META]; p = p->next) v[nv++] = p;
    kqsort(v, nv, sizeof *v, pcmp);
    struct jw w = { fs, xc->jhead, 0, 0, 0 };
    uint32_t done = 0, ndesc = 0;
    while (done < ne && !w.rc) {
        uint32_t k = ne - done < J_PER_DESC ? ne - done : J_PER_DESC;
        memset(desc, 0, 4096);
        put_be32(desc + 4, J_MAGIC_D);
        put_be64(desc + 8, xc->seq);
        put_be32(desc + 16, ndesc);
        put_be32(desc + 20, k);
        for (uint32_t e = 0; e < k; e++) {
            uint8_t *x = d_ent(desc, e);
            uint32_t i = done + e;
            if (i < np) {
                struct xpage *p = v[i];
                put_be64(x, p->pg);
                x[8] = p->dirty | p->ckmask;     /* every sector not home yet: replay takes only the newest copy */
                x[9] = 1;
                for (int s = 0; s < 8; s++) memcpy(x + 16 + s * 4, p->d + s * 512, 4);
            } else {
                put_be64(x, xc->rev[i - np]);
                x[9] = 2;
            }
        }
        jw_block(&w, desc);
        for (uint32_t e = 0; e < k; e++) {
            uint32_t i = done + e;
            if (i >= np) continue;
            memcpy(pb, v[i]->d, 4096);
            for (int s = 0; s < 8; s++) memset(pb + s * 512, 0, 4);
            jw_block(&w, pb);
        }
        done += k;
        ndesc++;
    }
    memset(desc, 0, 4096);
    put_be32(desc + 4, J_MAGIC_C);
    put_be64(desc + 8, xc->seq);
    put_be32(desc + 16, (uint32_t)((w.pos - xc->jhead) / 8 + w.ns / 8));
    put_be32(desc + 20, w.crc);
    put_be32(desc + 24, ndesc);
    jw_block(&w, desc);
    jw_end(&w);
    xc->unflushed = 1;
    int rc = w.rc;
    if (!rc) {
        xc->jbytes += (w.pos - xc->jhead) * 512;
        xc->jhead = w.pos;
        xc->seq++;
        xc->nrev = 0;
        for (uint32_t i = 0; i < nv && !rc; i++) {
            struct xpage *p = v[i];
            if (!p->ck && !(p->ck = buf_get(xc))) {
                /* no memory for the copy: home at once, once the transaction is on the disk */
                rc = blk_flush(fs->dev);
                if (!rc) rc = blk_write(fs->dev, p->pg * 8, 8, p->d);
            } else {
                for (int s = 0; s < 8; s++) if (p->dirty & (1u << s)) memcpy(p->ck + s * 512, p->d + s * 512, 512);
                p->ckmask |= p->dirty;
                if (!(p->flags & XF_INCKV)) {
                    if (xc->nckv == xc->capckv) {
                        uint32_t c = xc->capckv ? xc->capckv * 2 : 256;
                        struct xpage **a = krealloc(xc->ckv, c * sizeof *a);
                        if (!a) {
                            rc = blk_flush(fs->dev);
                            if (!rc) rc = blk_write(fs->dev, p->pg * 8, 8, p->d);
                            buf_put(xc, p->ck); p->ck = 0; p->ckmask = 0;
                            goto clean;
                        }
                        xc->ckv = a; xc->capckv = c;
                    }
                    xc->ckv[xc->nckv++] = p;
                    p->flags |= XF_INCKV;
                }
            }
        clean:
            p->dirty = 0;
            set_state(xc, p, XS_CLEAN);
        }
        xc->meta_t = 0;
    }
    kmfree(v); kmfree(desc); kmfree(pb);
    return rc;
}

/* committed copies home, then the journal emptied (committing held, oplk not) */
static int checkpoint1(struct xfs_fs *fs);
static int checkpoint(struct xfs_fs *fs)
{
    uint64_t t0 = clock_us();
    int rc = checkpoint1(fs);
    fs->xc->t_ck += clock_us() - t0;
    return rc;
}
static int checkpoint1(struct xfs_fs *fs)
{
    struct xcache *xc = fs->xc;
    xfs_oplock(fs);
    uint32_t nv = 0;
    for (uint32_t i = 0; i < xc->nckv; i++) {
        struct xpage *p = xc->ckv[i];
        if (p->ck) { xc->ckv[nv++] = p; continue; }
        p->flags &= ~XF_INCKV;                    /* revoked meanwhile */
    }
    xc->nckv = nv;
    kqsort(xc->ckv, nv, sizeof *xc->ckv, pcmp);
    int rc = write_runs(fs, xc->ckv, nv, 1);
    if (!rc) {
        for (uint32_t i = 0; i < nv; i++) {
            struct xpage *p = xc->ckv[i];
            buf_put(xc, p->ck); p->ck = 0; p->ckmask = 0;
            p->flags &= ~XF_INCKV;
            if (p->state == XS_CLEAN) { l_del(p); l_add(xc, p, XS_CLEAN); }
        }
        xc->nckv = 0;
    }
    xfs_opunlock(fs);
    if (rc) return rc;
    if ((rc = blk_flush(fs->dev))) return rc;
    xfs_oplock(fs);
    rc = jsb_write(fs);
    if (!rc) { xc->jhead = xc->jstart; xc->nrev = 0; xc->ckpts++; }
    xfs_opunlock(fs);
    if (!rc) rc = blk_flush(fs->dev);
    return rc;
}

/* ------------------------------------------------------- busy extents */
void xfs_fr_insert(struct xfs_fs *fs, uint32_t agno, uint32_t agbno, uint32_t len);
uint32_t xfs_fr_take(struct xfs_fs *fs, uint32_t agno, uint32_t agbno, uint32_t len,
                     void (*got)(void *arg, uint32_t s, uint32_t l), void *arg);

static int bpush(struct busy **v, uint32_t *n, uint32_t *cap, uint32_t a, uint32_t s, uint32_t l)
{
    if (*n == *cap) {
        uint32_t c = *cap ? *cap * 2 : 64;
        struct busy *x = krealloc(*v, c * sizeof *x);
        if (!x) return -ENOMEM;
        *v = x; *cap = c;
    }
    (*v)[*n].agno = a; (*v)[*n].agbno = s; (*v)[*n].len = l;
    (*n)++;
    return 0;
}

/* freed space.  Returns 1 when the cache keeps it (busy): the
 * caller does not give it to the allocator.  In a commit's own regeneration
 * (in_commit) it does both: the transaction shows it free, the commit takes
 * it out again until the FLUSH. */
int xc_free(struct xfs_fs *fs, uint32_t agno, uint32_t agbno, uint32_t len)
{
    struct xcache *xc = fs->xc;
    if (!xc || !xc->jon || !len) return 0;
    /* its cached file data is of no use any more */
    uint64_t d0 = xfs_agb_to_daddr(fs, agno, agbno), d1 = d0 + (uint64_t)len * fs->spb;
    if (len <= 65536)
        for (uint64_t pg = d0 / 8; pg * 8 < d1; pg++) {
            struct xpage *p = find(xc, pg);
            if (p && p->state == XS_DATA && !(p->flags & XF_INCKV)) page_free(xc, p);
        }
    if (bpush(&xc->pf, &xc->npf, &xc->cappf, agno, agbno, len)) return 0;   /* no memory: free at once */
    return xc->in_commit ? 0 : 1;
}

static void took(void *arg, uint32_t s, uint32_t l)
{
    struct xfs_fs *fs = ((void **)arg)[0];
    uint32_t a = (uint32_t)(uintptr_t)((void **)arg)[1];
    struct xcache *xc = fs->xc;
    bpush(&xc->bz, &xc->nbz, &xc->capbz, a, s, l);
}

/* ------------------------------------------------------------- commit */
/* sleep (not a yield loop that keeps CPU 0 from halting)
 * until no commit runs */
static int no_commit(void *a) { return !((struct xcache *)a)->committing; }
static void wait_no_commit(struct xcache *xc)
{
    while (xc->committing) if (task_io_wait(no_commit, xc, 0)) task_yield();
}
/* one commit: ordered data (and ino's), a journal transaction, FLUSH;
 * ckpt: then the checkpoint.  Not from the main loop (it waits). */
static int commit(struct xfs_fs *fs, uint64_t ino, int ckpt)
{
    struct xcache *xc = fs->xc;
    if (!xc || fs->rdonly) return 0;
    if (task_in_main()) {
        if (xc->committing) return 0;
    } else wait_no_commit(xc);
    xc->committing = 1;
    int rc = 0;
    for (int tries = 0; tries < 2; tries++) {
        xfs_oplock(fs);
        if (!xc->jon) {
            rc = wb_data(fs, ino, ino == ~0ull ? WB_ALL : WB_ORDERED);
            xfs_opunlock(fs);
            if (!rc) rc = blk_flush(fs->dev);
            xc->committing = 0;
            return rc;
        }
        /* room: this transaction, the regeneration of the AGs' btrees (every block of them) and some */
        uint64_t need = j_need(xc) + 64;
        if (xc->npf)
            for (uint32_t a = 0; a < fs->agcount; a++)
                need += 4 + fs->ag[a].ntb[0] + fs->ag[a].ntb[1] + fs->ag[a].ntb[2] + fs->ag[a].ntb[3];
        /* and the committed copies within their memory: else a checkpoint first */
        if (xc->jhead + need * 8 > xc->jend || (xc->nckv && xc->nckv + xc->cnt[XS_META] > xc->ckmax)) {
            if ((xc->jhead == xc->jstart || tries) && xc->jhead + need * 8 > xc->jend) {
                /* more than the whole journal holds: straight home, unjournaled (logged) */
                klog(KLOG_WARN, "xfs: %s: %llu dirty metadata blocks are more than the journal holds; written unjournaled",
                     fs->dev->name, (unsigned long long)xc->cnt[XS_META]);
                rc = wb_data(fs, 0, WB_ALL);
                uint32_t nv = 0, nm = xc->cnt[XS_META];
                struct xpage **v = kmalloc((nm + 1) * sizeof *v);
                if (!v) rc = -ENOMEM;
                for (struct xpage *p = xc->head[XS_META].next; v && p != &xc->head[XS_META]; p = p->next) v[nv++] = p;
                if (v) kqsort(v, nv, sizeof *v, pcmp);
                if (!rc) rc = write_runs(fs, v, nv, 0);
                for (uint32_t i = 0; !rc && i < nv; i++) { v[i]->dirty = 0; set_state(xc, v[i], XS_CLEAN); }
                kmfree(v);
                xc->meta_t = 0;
                xfs_opunlock(fs);
                if (!rc) rc = blk_flush(fs->dev);
                goto out_nolock;
            }
            xfs_opunlock(fs);
            if ((rc = checkpoint(fs))) goto out_nolock;
            continue;
        }
        break;
    }
    uint64_t gen = ++xc->gen_start;
    xc->want_at = 0;
    uint64_t t0 = clock_us(), d0 = xc->cnt[XS_DATA];
    rc = wb_data(fs, ino, ino == ~0ull || xc->nreq == 32 ? WB_ALL : WB_ORDERED);
    if (!rc) xc->nreq = 0;
    uint64_t t1 = clock_us();
    xc->n_dpg += d0 - xc->cnt[XS_DATA];
    xc->n_jpg += xc->cnt[XS_META];
    /* the freed space into this transaction */
    uint32_t npf = xc->npf;
    if (!rc && npf) {
        xc->in_commit = 1;
        for (uint32_t i = 0; i < npf; i++) xfs_fr_insert(fs, xc->pf[i].agno, xc->pf[i].agbno, xc->pf[i].len);
        rc = xfs_commit_all(fs, 0, 0);
        if (!rc) rc = xfs_sb_write(fs);
        xc->in_commit = 0;
    }
    if (!rc) rc = jwrite(fs);
    /* and out again until the FLUSH (what the regeneration took for btree blocks stays taken) */
    for (uint32_t i = 0; i < xc->npf; i++) {
        void *arg[2] = { fs, (void *)(uintptr_t)xc->pf[i].agno };
        xfs_fr_take(fs, xc->pf[i].agno, xc->pf[i].agbno, xc->pf[i].len, took, arg);
    }
    xc->npf = 0;
    if (!rc) xc->commits++;
    uint64_t t2 = clock_us();
    xfs_opunlock(fs);
    int fl = xc->unflushed || xc->nbz;
    xc->unflushed = 0;
    int r2 = fl ? blk_flush(fs->dev) : 0;
    if (!rc) rc = r2;
    uint64_t t3 = clock_us();
    xfs_oplock(fs);
    for (uint32_t i = 0; i < xc->nbz; i++) xfs_fr_insert(fs, xc->bz[i].agno, xc->bz[i].agbno, xc->bz[i].len);
    if (xc->nbz) { xfs_commit_all(fs, 0, 0); xfs_sb_write(fs); if (!xc->meta_t) xc->meta_t = clock_ms(); }
    xc->nbz = 0;
    xc->gen_rc = rc;
    xc->gen_done = gen;
    uint64_t t4 = clock_us();
    xc->t_data += t1 - t0; xc->t_j += t2 - t1; xc->t_fl += t3 - t2; xc->t_re += t4 - t3;
    if ((xc->commits & 255) == 0)
        klog(KLOG_INFO, "xfs: %s: %llu commits: data %llu ms (%llu pages), journal %llu ms (%llu pages), flush %llu ms, "
             "release %llu ms, checkpoints %llu (%llu ms)", fs->dev->name, (unsigned long long)xc->commits,
             (unsigned long long)(xc->t_data / 1000), (unsigned long long)xc->n_dpg, (unsigned long long)(xc->t_j / 1000),
             (unsigned long long)xc->n_jpg, (unsigned long long)(xc->t_fl / 1000), (unsigned long long)(xc->t_re / 1000),
             (unsigned long long)xc->ckpts, (unsigned long long)(xc->t_ck / 1000));
    xfs_opunlock(fs);
    if (!rc && ckpt) rc = checkpoint(fs);
out_nolock:
    if (rc) klog(KLOG_ERR, "xfs: %s: commit failed: %s", fs->dev->name, kstrerror(rc));
    xc->committing = 0;
    return rc;
}

/* fsync: the file's data and everything committed so far on the disk, in one
 * commit that starts after this call (fsyncs that come in during a commit
 * share the next one) */
struct fsw { struct xcache *xc; uint64_t target; };
static int fsync_cond(void *a)
{
    struct fsw *w = a;
    return w->xc->gen_done >= w->target || !w->xc->committing;
}
int xc_fsync(struct xfs_fs *fs, uint64_t ino, int wait)
{
    struct xcache *xc = fs->xc;
    if (!xc || !xc->jon || fs->rdonly) return 0;
    xfs_oplock(fs);
    if (xc->nreq < 32 && !is_req(xc, ino)) xc->req[xc->nreq++] = ino;    /* 32 of them: all data goes */
    uint64_t target = xc->gen_start + 1;
    if (!wait && !xc->want_at) xc->want_at = clock_ms() + 1000;
    xfs_opunlock(fs);
    if (!wait) return 0;
    for (;;) {
        if (xc->gen_done >= target) return xc->gen_rc;
        if (!xc->committing) { commit(fs, 0, 0); continue; }
        struct fsw w = { xc, target };
        if (!task_in_main()) { if (task_io_wait(fsync_cond, &w, 0)) task_yield(); }
        else if (smp_cpu_index() == 0) return 0;      /* the main loop cannot wait (rare: no programs run there) */
        else __asm__ volatile ("pause");
    }
}
int xc_journaled(struct xfs_fs *fs) { return fs->xc && fs->xc->jon; }
int xc_sync(struct xfs_fs *fs)
{
    int rc = commit(fs, ~0ull, 1);
    /* what a commit's release of busy space dirtied, until nothing is left */
    for (int i = 0; i < 4 && !rc && fs->xc && fs->xc->jon &&
                    (fs->xc->cnt[XS_META] || fs->xc->npf || fs->xc->nrev || fs->xc->nckv); i++)
        rc = commit(fs, ~0ull, 1);
    return rc;
}

/* --------------------------------------------------------- the daemon */
/* pages go back to the programs when RAM gets short; a line in
 * the log now and then */
static uint64_t frames_back(struct xcache *xc, uint64_t want)       /* oplk held */
{
    uint64_t went = 0;
    for (;;) {
        while (xc->npmfree && went < want) { pm_free(xc->pmfree[--xc->npmfree]); went++; }
        if (went >= want || xc->n <= xc->base || !evict(xc, 64)) return went;
    }
}
static void xc_idle(struct xfs_fs *fs, uint64_t now)
{
    struct xcache *xc = fs->xc;
    uint64_t room = ram_room(), keep = ram_keep();
    if (room < keep && (xc->npmfree || xc->n > xc->base)) {
        for (uint64_t want = keep + keep / 8 - room, k = 1; want && k; want -= k) {
            xfs_oplock(fs);
            k = frames_back(xc, want < 1024 ? want : 1024);
            xfs_opunlock(fs);
        }
    }
    if (now - xc->s_t < 60000) return;
    if (xc->s_t && xc->s_cmd > 200)
        klog(KLOG_INFO, "xfs: %s: last %llu s: %llu MiB read in %llu commands (%llu MiB ahead), %llu MiB found in the cache; "
             "it holds %u MiB, %u of them cold; %u KiB a seek", fs->dev->name, (unsigned long long)((now - xc->s_t) / 1000),
             (unsigned long long)(xc->s_rd >> 8), (unsigned long long)xc->s_cmd, (unsigned long long)(xc->s_ahead >> 8),
             (unsigned long long)(xc->s_hit >> 8), xc->n >> 8, xc->cnt[XS_COLD] >> 8, xc->near * 4);
    xc->s_t = now;
    xc->s_rd = xc->s_cmd = xc->s_ahead = xc->s_hit = 0;
}
static struct xfs_fs *jfs[8];
static int xfsd_up;
/* one look at every journaled mount: 1 when there is more to write at once, -1 when the last mount is gone.  A function of
 * its own so that a live patch can replace it: xfsd, which sleeps, stays the old one until the restart */
static __attribute__((noinline)) int xfsd_round(void)
{
    int busy = 0;
#ifdef XFS_MODULE
    /* the module's task ends with the last journaled mount */
    int any = 0;
    for (int i = 0; i < 8; i++) if (jfs[i]) any = 1;
    if (!any) return -1;
#endif
    for (int i = 0; i < 8; i++) {
        struct xfs_fs *fs = jfs[i];
        if (!fs || !fs->xc || fs->xc->committing || fs->rdonly) continue;
        struct xcache *xc = fs->xc;
        if (xc->m && (xc->m->flags & VFS_MNT_RDONLY)) continue;        /* frozen for the shutdown */
        uint64_t now = clock_ms();
        xc_idle(fs, now);
        int meta = xc->cnt[XS_META] || xc->nrev || xc->npf;
        if ((xc->want_at && now >= xc->want_at) ||
            (meta && ((xc->meta_t && now - xc->meta_t > 5000) || xc->cnt[XS_META] > 2048 ||
                      j_need(xc) * 8 * 4 > xc->jend - xc->jstart))) {
            commit(fs, 0, 0);
            continue;
        }
        if (xc->cnt[XS_DATA] && ((xc->data_t && now - xc->data_t > 3000) || xc->cnt[XS_DATA] > 8192)) {
            xfs_oplock(fs);
            if (jfs[i] == fs) wb_data(fs, 0, WB_SOME);
            xfs_opunlock(fs);
            busy = xc->cnt[XS_DATA] > 8192;
            continue;
        }
        uint64_t used = xc->jhead - xc->jstart, size = xc->jend - xc->jstart;
        if (xc->jon && xc->nckv && (used * 2 > size || xc->nckv > xc->ckmax / 2 || now - xc->last_op > 10000)) {
            xc->committing = 1;
            checkpoint(fs);
            xc->committing = 0;
        }
    }
    return busy;
}
static void xfsd(void *arg)
{
    (void)arg;
    for (int busy = 0; busy >= 0; busy = xfsd_round())
        if (busy) task_yield(); else task_sleep_ms(250);
    xfsd_up = 0;
}

void xc_op_end(struct xfs_fs *fs)
{
    struct xcache *xc = fs->xc;
    if (!xc) return;
    xc->last_op = clock_ms();
}

/* ------------------------------------------------------------- replay */
struct jent { uint64_t pg, seq; uint8_t mask, kind; uint32_t saved[8]; uint64_t at; };

static int rd4k(struct xfs_fs *fs, uint64_t daddr, uint8_t *b) { return blk_read(fs->dev, daddr, 8, b); }

/* the valid transactions from jstart: their entries (with payload places); returns the next seq */
static int j_scan(struct xfs_fs *fs, uint64_t seq0, struct jent **out, uint32_t *nout, uint64_t *seq_end,
                  uint32_t *ntrans)
{
    struct xcache *xc = fs->xc;
    uint8_t *b = kmalloc(4096);
    struct jent *v = 0;
    uint32_t nv = 0, cap = 0;
    if (!b) return -ENOMEM;
    uint64_t pos = xc->jstart, seq = seq0;
    *ntrans = 0;
    for (;;) {
        uint64_t tpos = pos;
        uint32_t crc = 0, tstart = nv;
        int ok = 0;
        for (uint32_t idx = 0;; idx++) {
            if (pos + 8 > xc->jend || rd4k(fs, pos, b)) break;
            uint32_t mg = get_be32(b + 4);
            if (get_be64(b + 8) != seq) break;
            if (mg == J_MAGIC_C) {
                ok = get_be32(b + 20) == crc && get_be32(b + 16) == (pos - tpos) / 8 && get_be32(b + 24) == idx;
                pos += 8;
                break;
            }
            if (mg != J_MAGIC_D || get_be32(b + 16) != idx) break;
            crc = disk_crc32c(crc, b, 4096);
            uint32_t k = get_be32(b + 20);
            if (k > J_PER_DESC) break;
            uint64_t ppos = pos + 8;
            int bad = 0;
            for (uint32_t e = 0; e < k; e++) {
                uint8_t *x = d_ent(b, e);
                if (nv == cap) {
                    uint32_t c = cap ? cap * 2 : 256;
                    struct jent *a = krealloc(v, c * sizeof *a);
                    if (!a) { bad = 1; break; }
                    v = a; cap = c;
                }
                struct jent *j = &v[nv++];
                j->pg = get_be64(x); j->mask = x[8]; j->kind = x[9]; j->seq = seq; j->at = 0;
                for (int s = 0; s < 8; s++) j->saved[s] = *(uint32_t *)(x + 16 + s * 4);
                if (j->kind == 1) { j->at = ppos; ppos += 8; }
            }
            if (bad) break;
            /* the payload's CRC */
            uint8_t *pb = kmalloc(4096);
            if (!pb) break;
            for (uint64_t q = pos + 8; q < ppos && !bad; q += 8) {
                if (q + 8 > xc->jend || rd4k(fs, q, pb)) bad = 1;
                else crc = disk_crc32c(crc, pb, 4096);
            }
            kmfree(pb);
            if (bad) break;
            pos = ppos;
        }
        if (!ok) { nv = tstart; break; }
        seq++;
        (*ntrans)++;
    }
    kmfree(b);
    *out = v;
    *nout = nv;
    *seq_end = seq;
    return 0;
}

/* journaled pages home (rw) or into the cache (read-only mount) */
static int replay(struct xfs_fs *fs, uint64_t seq0)
{
    struct xcache *xc = fs->xc;
    struct jent *v;
    uint32_t nv, nt;
    uint64_t seq_end;
    int rc = j_scan(fs, seq0, &v, &nv, &seq_end, &nt);
    if (rc) return rc;
    xc->seq = seq_end + 1;          /* never the number of a torn transaction left in the log */
    if (!nt) {
        kmfree(v);
        if (!fs->rdonly && (rc = jsb_write(fs)) == 0) rc = blk_flush(fs->dev);
        return rc;
    }
    uint8_t *pb = kmalloc(4096);
    if (!pb) { kmfree(v); return -ENOMEM; }
    uint32_t applied = 0;
    /* per page the last transaction that journaled or revoked it: only a copy
     * from that one is replayed (a revoke cancels the copies before it) */
    uint32_t hn = 16;
    while (hn < nv * 2) hn *= 2;
    struct { uint64_t pg, seq; } *ht = kzalloc(hn * sizeof *ht);
    if (!ht) { kmfree(pb); kmfree(v); return -ENOMEM; }
    for (uint32_t i = 0; i < nv; i++) {
        uint32_t h = (uint32_t)((v[i].pg * 0x9E3779B97F4A7C15ull) >> 32) & (hn - 1);
        while (ht[h].seq && ht[h].pg != v[i].pg) h = (h + 1) & (hn - 1);
        ht[h].pg = v[i].pg;
        if (v[i].seq > ht[h].seq) ht[h].seq = v[i].seq;
    }
    for (uint32_t i = 0; i < nv && !rc; i++) {
        struct jent *j = &v[i];
        if (j->kind != 1) continue;
        uint32_t h = (uint32_t)((j->pg * 0x9E3779B97F4A7C15ull) >> 32) & (hn - 1);
        while (ht[h].pg != j->pg) h = (h + 1) & (hn - 1);
        if (ht[h].seq > j->seq) continue;
        if ((rc = rd4k(fs, j->at, pb))) break;
        for (int s = 0; s < 8; s++) *(uint32_t *)(pb + s * 512) = j->saved[s];
        if (fs->rdonly) {
            struct xpage *p = get(fs, j->pg);
            if (!p) { rc = -ENOMEM; break; }
            for (int s = 0; s < 8; s++) if (j->mask & (1u << s)) memcpy(p->d + s * 512, pb + s * 512, 512);
            p->valid |= j->mask;
            p->dirty |= j->mask;
            set_state(xc, p, XS_META);      /* kept: never written, never evicted */
        } else {
            for (int s = 0; s < 8 && !rc; s++)
                if (j->mask & (1u << s)) rc = blk_write(fs->dev, j->pg * 8 + (uint64_t)s, 1, pb + s * 512);
        }
        applied++;
    }
    kmfree(ht);
    kmfree(pb);
    kmfree(v);
    klog(KLOG_NOTICE, "xfs: %s: journal: replayed %u transaction%s (%u blocks)%s", fs->dev->name, nt, nt == 1 ? "" : "s",
         applied, fs->rdonly ? " in memory (read-only)" : "");
    if (!rc && !fs->rdonly) {
        rc = blk_flush(fs->dev);
        if (!rc) rc = jsb_write(fs);
        if (!rc) rc = blk_flush(fs->dev);
    }
    return rc;
}

/* ------------------------------------------------------ mount / unmount */
int xc_mount(struct xfs_fs *fs, struct vfs_mnt *m, uint64_t log_head)
{
    if (fs->bs != 4096 || fs->sectsize != 512) return 0;    /* no cache: write-through as before */
    struct xcache *xc = kzalloc(sizeof *xc);
    if (!xc) return 0;
    xc->fs = fs;
    xc->m = m;
    uint64_t mb = mem_arena_free() >> 20;
    uint64_t lim = mb / 16 < 256 ? mb / 16 : 256;
    if (lim < 16) lim = 16;
    uint64_t big = kcmdline_int("xfs.cache_mb", (long)(mb / 8 < 2048 ? mb / 8 : 2048));
    if (big < 16) big = 16;
    if (big < lim) lim = big;
    xc->hmask = 16383;
    while (xc->hmask < big * 64) xc->hmask = xc->hmask * 2 + 1;
    xc->hash = kzalloc((xc->hmask + 1) * sizeof *xc->hash);
    xc->stage = kmalloc(1u << 20);
    xc->tmp = kmalloc(4096);
    if (!xc->hash || !xc->stage || !xc->tmp) { kmfree(xc->hash); kmfree(xc->stage); kmfree(xc->tmp); kmfree(xc); return 0; }
    for (int i = 0; i < NLIST; i++) { xc->head[i].next = xc->head[i].prev = &xc->head[i]; }
    xc->base = (uint32_t)(lim * 256);
    xc->max = (uint32_t)(big * 256);
    xc->pmfree = big > lim ? kmalloc(PMFREE * sizeof *xc->pmfree) : 0;
    if (!xc->pmfree || fs->rdonly) xc->max = xc->base;      /* read-only: no xfsd to give RAM back */
    xc->near = 32;
    xc->lim_pg = fs->dblocks * fs->spb / 8;
    if (fs->logstart) {
        xc->log0 = xfs_fsb_to_daddr(fs, fs->logstart) / 8;
        xc->log1 = xc->log0 + (uint64_t)fs->logblocks * fs->spb / 8;
    }
    xc->maxchunks = (uint32_t)(lim + lim / 2 + 16);     /* pages + checkpoint copies */
    xc->ckmax = (uint32_t)(lim * 128 < 8192 ? lim * 128 : 8192);
    fs->xc = xc;
    /* the journal: in the internal log, when the log is ours (head at its start) */
    if (fs->logstart && fs->logblocks >= 2048 && log_head && log_head <= 8 * fs->spb &&
        kcmdline_int("xfs.journal", 1)) {
        xc->jsb = xfs_fsb_to_daddr(fs, fs->logstart) + 8ull * fs->spb;
        xc->jstart = xc->jsb + fs->spb;
        xc->jend = xfs_fsb_to_daddr(fs, fs->logstart) + (uint64_t)fs->logblocks * fs->spb;
        xc->jhead = xc->jstart;
        uint8_t *b = xc->tmp;
        uint64_t seq = 0;
        if (!blk_read(fs->dev, xc->jsb, 8, b) && get_be32(b + 4) == J_MAGIC_SB && !memcmp(b + 16, fs->uuid, 16) &&
            get_be32(b + 40) == disk_crc32c(0, b, 40))
            seq = get_be64(b + 32);
        if (seq) {
            int rc = replay(fs, seq);
            if (rc) {
                klog(KLOG_ERR, "xfs: %s: journal replay failed: %s", fs->dev->name, kstrerror(rc));
                return rc;
            }
        } else if (!fs->rdonly) {
            xc->seq = 1;
            if (jsb_write(fs) || blk_flush(fs->dev)) { xc->jhead = 0; }
        } else xc->seq = 1;
        xc->jon = !fs->rdonly && xc->jhead;
    }
    if (!fs->rdonly) {
        for (int i = 0; i < 8; i++) if (!jfs[i]) { jfs[i] = fs; break; }
#ifdef XFS_MODULE
        if (!xfsd_up && XFS_TASK("xfsd", xfsd, 65536) >= 0) xfsd_up = 1;
#else
        if (!xfsd_up && task_spawn("xfsd", xfsd, 0, 65536) >= 0) xfsd_up = 1;
#endif
    }
    klog(KLOG_INFO, "xfs: %s: write-back cache up to %llu MiB, %s", fs->dev->name, (unsigned long long)(xc->max >> 8),
         xc->jon ? "journal in the log" : fs->rdonly ? "read-only" : "no journal (writes go straight to the disk)");
    return 0;
}

/* no read-only operation is under way (they sleep without oplk) */
static int no_readers(void *a) { return !((struct xfs_fs *)a)->nrd; }
int xc_quiet(struct xfs_fs *fs)
{
    while (fs->nrd) {
        if (task_in_main()) return -EBUSY;
        if (task_io_wait(no_readers, fs, 0)) task_yield();
    }
    return 0;
}

void xc_unmount(struct xfs_fs *fs)
{
    struct xcache *xc = fs->xc;
    if (!xc) return;
    if (!fs->rdonly) xc_sync(fs);
    if (!task_in_main()) wait_no_commit(xc);
    for (int i = 0; i < 8; i++) if (jfs[i] == fs) jfs[i] = 0;
    for (uint32_t i = 0; i <= xc->hmask; i++)
        for (struct xpage *p = xc->hash[i], *nx; p; p = nx) {
            nx = p->hnext;
            if (p->flags & XF_PM) pm_free((uint64_t)(uintptr_t)p->d);
            kmfree(p);
        }
    while (xc->npmfree) pm_free(xc->pmfree[--xc->npmfree]);
    kmfree(xc->pmfree);
    for (struct xpage *p = xc->freepg, *nx; p; p = nx) { nx = p->next; kmfree(p); }
    for (uint32_t i = 0; i < xc->nchunks; i++) kmfree(xc->chunks[i]);
    kmfree(xc->chunks); kmfree(xc->bufs); kmfree(xc->hash); kmfree(xc->stage); kmfree(xc->tmp);
    kmfree(xc->rev); kmfree(xc->ckv); kmfree(xc->pf); kmfree(xc->bz);
    if (xc->commits) klog(KLOG_INFO, "xfs: %s: %llu commits, %llu checkpoints, %llu MiB journaled", fs->dev->name,
                          (unsigned long long)xc->commits, (unsigned long long)xc->ckpts, (unsigned long long)(xc->jbytes >> 20));
    kmfree(xc);
    fs->xc = 0;
}
