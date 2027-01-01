/* ext4_cache.c -- the ext4 driver's write-back block cache and its journal (JBD2, as Linux writes it).
 *
 * The cache is xfs_cache.c's (the comments there hold here too), with one page
 * a file system block: reads bring a whole window as one command with the lock released, clean pages are COLD until they
 * are used again, the pages past the first `base` are program frames that go back when RAM gets short.
 *
 * THE JOURNAL.  A commit (fsync, sync, every 5 s, or when a lot is dirty) runs between operations:
 *   1. e4_prepare: inodes, extent trees, counters and checksums into their blocks;
 *   2. the "ordered" data: file blocks allocated since the last commit, so a committed file never shows old disk bytes;
 *   3. the transaction in the journal: revoke blocks, descriptor blocks, the metadata blocks;
 *   4. FLUSH CACHE, then the commit block.  It is on the disk after the next FLUSH: at once when somebody waits (fsync,
 *      sync), else with the next commit's or checkpoint's.
 * A checkpoint (journal half full, many committed blocks, 10 s idle, unmount) writes the committed copies to their
 * places, FLUSH, then moves the journal's start in its super block.  The journal goes round: the space a checkpoint gave
 * back is written again only after a FLUSH that covers the new super block.
 * Freed blocks stay busy until the transaction that freed them is on the disk (e4_grp.busy).  A block that was
 * journaled as metadata and is then written as file data gets a revoke record. */
#include "ext4_int.h"
#include "clock.h"
#include "task.h"
#include "mem.h"
#include "uproc.h"

#define ES_CLEAN 0
#define ES_META  1
#define ES_DATA  2
#define ES_COLD  3            /* clean, not used again since it was read */
#define NLIST    4

#define J_MAGIC   0xC03B3998u
#define JB_DESC   1u
#define JB_COMMIT 2u
#define JB_SB1    3u
#define JB_SB2    4u
#define JB_REVOKE 5u
#define JF_ESCAPE 1u
#define JF_SAMEID 2u
#define JF_LAST   8u
/* journal features (incompat) */
#define JI_REVOKE 1u
#define JI_64BIT  2u
#define JI_ASYNC  4u
#define JI_CSUM2  8u
#define JI_CSUM3  16u
#define JI_FC     32u
#define JI_KNOWN  63u

#define RIO_MAX 256               /* pages */
struct rio {
    volatile int busy;
    volatile uint32_t seq;        /* counts its uses: who waits for one read does not wait for the next */
    uint64_t pg;
    uint32_t n;
    uint64_t miss[RIO_MAX / 64];  /* pages it may add */
};
#define NRIO 16
#define PMFREE 256

struct bext { uint64_t blk; uint32_t n; };
struct blist { struct bext *v; uint32_t n, cap; };
struct jrun { uint32_t lb, len; uint64_t pb; };

struct e4_cache {
    struct e4_fs *fs;
    struct e4_page **hash;
    uint32_t hmask;
    struct e4_page head[NLIST];   /* list heads by state: clean (LRU), meta, data, cold (LRU) */
    uint32_t n, max, cnt[NLIST], nord, ckmax;
    uint32_t base, nbase;         /* pages with buffers from chunks: at most, now */
    uint32_t opn;                 /* the running operation */
    uint64_t *pmfree; uint32_t npmfree;
    struct rio rio[NRIO];
    int try;                      /* a read-only operation runs: a block that is not here gives -EAGAIN */
    uint64_t want, want_end;
    uint32_t ra;
    uint64_t ra_end;
    uint32_t near, n_ahead, n_used;
    uint64_t bad_t;
    uint64_t lim_pg;
    uint64_t s_hit, s_cmd, s_rd, s_ahead, s_t;
    uint8_t **bufs; uint32_t nbufs, capbufs;
    uint8_t **chunks; uint32_t nchunks, capchunks, maxchunks;
    struct e4_page *freepg;
    uint8_t *stage;               /* 1 MiB */
    /* the journal */
    int jon;
    struct jrun *jr; uint32_t njr;
    uint32_t jfirst, jlast;       /* its blocks [jfirst, jlast) */
    uint32_t jhead, jused;        /* the next block to write; blocks since the start */
    uint32_t jsafe;               /* blocks from jhead on that the super block on the disk does not need either */
    int jsbun, cun;               /* the super block, a commit block written, not flushed yet */
    uint32_t seq;
    uint32_t jinc, jseed, tagsz;
    uint8_t *jsb;                 /* 1024 bytes */
    uint64_t *rev; uint32_t nrev, caprev;
    struct e4_page **ckv; uint32_t nckv, capckv;
    struct blist pf, bz;          /* freed since the last commit; freed by one whose commit block is not flushed */
    volatile int committing;
    volatile uint64_t gen_start, gen_done;
    int unflushed;
    uint64_t want_at;
    volatile int gen_rc;
    uint32_t req[32]; uint32_t nreq;
    uint64_t meta_t, data_t, last_op;
    uint64_t commits, ckpts, jblocks, t_data, t_j, t_fl, t_ck;
};

/* ------------------------------------------------------------- pages */
static void l_del(struct e4_page *p) { p->prev->next = p->next; p->next->prev = p->prev; }
static void l_add(struct e4_cache *xc, struct e4_page *p, int st)
{
    struct e4_page *h = &xc->head[st];
    p->prev = h->prev; p->next = h;
    h->prev->next = p; h->prev = p;
}
static void set_state(struct e4_cache *xc, struct e4_page *p, int st)
{
    l_del(p);
    xc->cnt[p->state]--;
    if (p->state == ES_DATA && (p->flags & EP_ORDERED)) xc->nord--;
    if (st != ES_DATA) p->flags &= (uint8_t)~EP_ORDERED;
    p->used = 0;
    p->state = (uint8_t)st;
    xc->cnt[st]++;
    l_add(xc, p, st);
}
static uint32_t h_of(struct e4_cache *xc, uint64_t pg) { return (uint32_t)((pg * 0x9E3779B97F4A7C15ull) >> 40) & xc->hmask; }
static struct e4_page *find(struct e4_cache *xc, uint64_t pg)
{
    for (struct e4_page *p = xc->hash[h_of(xc, pg)]; p; p = p->hnext) if (p->pg == pg) return p;
    return 0;
}
int bc_has(struct e4_fs *fs, uint64_t blk) { return find(fs->xc, blk) != 0; }

static uint8_t *buf_get(struct e4_cache *xc)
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
static void buf_put(struct e4_cache *xc, uint8_t *b) { if (b) xc->bufs[xc->nbufs++] = b; }

static uint64_t ram_room(void)
{
    uint64_t t, f, u, lim = pm_limit_pages();
    pm_stats(&t, &f, &u);
    return lim > u ? lim - u : 0;
}
static uint64_t ram_keep(void) { return pm_limit_pages() / 8; }

static uint8_t *pbuf_get(struct e4_cache *xc, uint8_t *flags)
{
    uint8_t *b;
    *flags = 0;
    if (xc->nbase < xc->base && (b = buf_get(xc))) { xc->nbase++; return b; }
    *flags = EP_PM;
    if (xc->npmfree) return (uint8_t *)(uintptr_t)xc->pmfree[--xc->npmfree];
    if (!xc->pmfree || ram_room() <= ram_keep()) return 0;
    return (uint8_t *)(uintptr_t)pm_alloc(0, 0);
}
static void pbuf_put(struct e4_cache *xc, uint8_t *b, uint8_t flags)
{
    if (!(flags & EP_PM)) { xc->nbase--; buf_put(xc, b); }
    else if (xc->npmfree < PMFREE) xc->pmfree[xc->npmfree++] = (uint64_t)(uintptr_t)b;
    else pm_free((uint64_t)(uintptr_t)b);
}

static void page_free(struct e4_cache *xc, struct e4_page *p)
{
    struct e4_page **pp = &xc->hash[h_of(xc, p->pg)];
    while (*pp != p) pp = &(*pp)->hnext;
    *pp = p->hnext;
    l_del(p);
    xc->cnt[p->state]--;
    if (p->state == ES_DATA && (p->flags & EP_ORDERED)) xc->nord--;
    pbuf_put(xc, p->d, p->flags);
    buf_put(xc, p->ck);
    xc->n--;
    p->next = xc->freepg;
    xc->freepg = p;
}

static int wb_data(struct e4_fs *fs, int mode);
#define WB_ORDERED 1      /* ordered pages, and the pages of the files fsync asked for (xc->req) */
#define WB_ALL     2
#define WB_SOME    3      /* the oldest 4096 pages */

/* up to want clean pages go, the oldest first; never one the running operation uses (it may hold a pointer to it) */
static uint32_t evict(struct e4_cache *xc, uint32_t want)
{
    uint32_t freed = 0;
    for (int pass = 0; pass < 3 && freed < want; pass++) {
        int st = pass == 1 ? ES_CLEAN : ES_COLD;
        for (struct e4_page *q = xc->head[st].next, *nx; q != &xc->head[st] && freed < want; q = nx) {
            if (!pass && xc->cnt[ES_COLD] <= xc->n / 4) break;
            nx = q->next;
            if (!(q->flags & EP_INCKV) && q->opn != xc->opn) { page_free(xc, q); freed++; }
        }
    }
    return freed;
}

static void touch_page(struct e4_cache *xc, struct e4_page *p)
{
    p->opn = xc->opn;
    if (p->flags & EP_AHEAD) { p->flags &= (uint8_t)~EP_AHEAD; xc->n_used++; }
    if (p->flags & EP_INCKV) return;
    if (p->state == ES_CLEAN) { l_del(p); l_add(xc, p, ES_CLEAN); return; }
    if (p->state != ES_COLD) return;
    uint16_t now = (uint16_t)((clock_ms() >> 8) | 1);
    if (!p->used) p->used = now;
    else if ((uint16_t)(now - p->used) > 4) { set_state(xc, p, ES_CLEAN); return; }
    l_del(p); l_add(xc, p, ES_COLD);
}

/* a page for block pg; *fresh: a new one, which holds nothing yet; 0 when out of memory */
static struct e4_page *get(struct e4_fs *fs, uint64_t pg, int *fresh)
{
    struct e4_cache *xc = fs->xc;
    struct e4_page *p = find(xc, pg);
    if (fresh) *fresh = !p;
    if (p) { touch_page(xc, p); return p; }
    if (xc->n >= xc->max && !evict(xc, 64) && xc->cnt[ES_DATA]) {
        wb_data(fs, WB_SOME);                         /* no clean page: write data out first */
        evict(xc, 64);
    }
    uint8_t fl, *b = pbuf_get(xc, &fl);
    if (!b) {
        evict(xc, 64);
        if (!(b = pbuf_get(xc, &fl))) {
            if (xc->cnt[ES_DATA]) { wb_data(fs, WB_ALL); evict(xc, 64); b = pbuf_get(xc, &fl); }
            if (!b) return 0;
        }
    }
    if (xc->freepg) { p = xc->freepg; xc->freepg = p->next; }
    else if (!(p = kmalloc(sizeof *p))) { pbuf_put(xc, b, fl); return 0; }
    memset(p, 0, sizeof *p);
    p->pg = pg;
    p->d = b;
    p->flags = fl;
    p->opn = xc->opn;
    p->state = ES_COLD;
    p->hnext = xc->hash[h_of(xc, pg)];
    xc->hash[h_of(xc, pg)] = p;
    xc->n++;
    xc->cnt[ES_COLD]++;
    l_add(xc, p, ES_COLD);
    return p;
}

/* the next read may take `pages` more than asked, not past block end */
void ec_ra(struct e4_fs *fs, uint32_t pages, uint64_t end) { fs->xc->ra = pages; fs->xc->ra_end = end; }

/* how many pages are worth reading along with one that needs a seek (xfs_cache.c: xc_near) */
uint32_t ec_near(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    int up = xc->n_used >= 1024 && xc->n_used * 3 > xc->n_ahead, down = xc->n_ahead >= 16384 && xc->n_used * 8 < xc->n_ahead;
    if (up && xc->near < 128) xc->near *= 2;
    if (down && xc->near > 8) xc->near /= 2;
    if (up || xc->n_ahead >= 16384) { xc->n_ahead /= 2; xc->n_used /= 2; }
    return xc->near;
}

static uint64_t extent_of(struct e4_cache *xc, uint64_t pg, uint64_t end, uint32_t *n)
{
    uint64_t a = pg, b = end > pg ? end : pg + 1;
    if (xc->bad_t && clock_ms() - xc->bad_t < 10000) { *n = 1; return pg; }
    if (b > a + RIO_MAX) b = a + RIO_MAX;
    if (xc->ra) {
        if (b < pg + xc->ra) b = pg + xc->ra;
        if (b > xc->ra_end) b = xc->ra_end > end ? xc->ra_end : end;
        a = pg & ~7ull;
    } else {
        a = pg & ~15ull;                              /* metadata: 16 blocks */
        if (b < a + 16) b = a + 16;
    }
    if (b > a + RIO_MAX) b = a + RIO_MAX;
    if (b > xc->lim_pg) b = xc->lim_pg;
    if (b <= pg) b = pg + 1;
    while (a < pg && find(xc, a)) a++;
    while (b > pg + 1 && find(xc, b - 1)) b--;
    *n = (uint32_t)(b - a);
    return a;
}

struct rio_w { struct rio *r; uint32_t seq; };
static int rio_done(void *a) { struct rio_w *w = a; return !w->r->busy || w->r->seq != w->seq; }

/* pages [a, a+n) (needed: pg up to end) into the cache with one command, oplk released meanwhile when rel */
static int fetch(struct e4_fs *fs, uint64_t pg, uint64_t end, uint64_t a, uint32_t n, int rel)
{
    struct e4_cache *xc = fs->xc;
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
        e4_opunlock(fs);
        if (task_io_wait(rio_done, &w, 0)) task_yield();
        e4_oplock(fs);
        return 0;
    }
    uint8_t *b = kmalloc((size_t)n << fs->blog);
    if (!b && n > 1) { a = pg; n = 1; b = kmalloc(fs->bs); }
    if (!b) return -ENOMEM;
    struct rio loc;
    if (!rel) r = &loc;
    r->pg = a; r->n = n;
    memset(r->miss, 0, sizeof r->miss);
    for (uint32_t i = 0; i < n; i++) if (!find(xc, a + i)) r->miss[i / 64] |= 1ull << (i & 63);
    if (rel) { r->seq++; r->busy = 1; e4_opunlock(fs); }
    int rc = blk_read(fs->dev, a * fs->spb, n * fs->spb, b);
    if (rel) e4_oplock(fs);
    xc->s_cmd++;
    if (rc && n > 1) xc->bad_t = clock_ms() | 1;
    for (uint32_t i = 0; i < n && !rc; i++) {
        if (!(r->miss[i / 64] >> (i & 63) & 1) || find(xc, a + i)) continue;
        struct e4_page *p = get(fs, a + i, 0);
        if (!p) { if (a + i <= pg) rc = -ENOMEM; break; }
        memcpy(p->d, b + ((size_t)i << fs->blog), fs->bs);
        xc->s_rd++;
        if (a + i < pg || a + i >= end) { p->flags |= EP_AHEAD; xc->n_ahead++; xc->s_ahead++; }
    }
    if (rel) r->busy = 0;
    kmfree(b);
    return rc;
}

/* reading on while the reader works.  A reader whose window is as large as it gets (ext4.c: ra_hint) has the
 * next two windows fetched by a task of their own (ext4ra), so the drive reads while the program looks at what it has.
 * One request waits at a time; the mount stays meanwhile (nrd).  The task ends 2 s after the last one */
static struct { struct e4_fs *volatile fs; uint64_t pg; uint32_t n; } nxt;
static volatile int e4ra_up;
static int ec_ratask(void);
static int nxt_there(void *a) { (void)a; return nxt.fs != 0; }
static void e4ra(void *arg)
{
    (void)arg;
    uint64_t idle = clock_ms();
    while (nxt.fs || clock_ms() - idle < 2000) {
        struct e4_fs *fs = nxt.fs;
        if (!fs) { if (task_io_wait(nxt_there, 0, clock_us() + 500000)) task_yield(); continue; }
        e4_oplock(fs);
        struct e4_cache *xc = fs->xc;
        uint64_t pg = nxt.pg;
        uint32_t n = nxt.n;
        nxt.fs = 0;
        while (n && find(xc, pg)) { pg++; n--; }
        while (n && find(xc, pg + n - 1)) n--;
        if (n) { xc->opn++; fetch(fs, pg, pg, pg, n, 1); }
        e4_opunlock(fs);
        fs->nrd--;
        idle = clock_ms();
    }
    e4ra_up = 0;
}
/* a sequential reader is at block pg of a run that ends at stop */
void ec_next(struct e4_fs *fs, uint64_t pg, uint64_t stop)
{
    struct e4_cache *xc = fs->xc;
    if (stop > xc->lim_pg) stop = xc->lim_pg;
    if (nxt.fs || pg >= stop || (xc->bad_t && clock_ms() - xc->bad_t < 10000)) return;
    uint64_t at = stop - pg > 2 * RIO_MAX ? pg + 2 * RIO_MAX - 1 : stop - 1;
    if (find(xc, at)) return;
    for (int again = 1; again; ) {                    /* behind what is there or on its way */
        again = 0;
        while (pg <= at && find(xc, pg)) pg++;
        for (int i = 0; i < NRIO; i++) {
            struct rio *r = &xc->rio[i];
            if (r->busy && pg >= r->pg && pg < r->pg + r->n) { pg = r->pg + r->n; again = 1; }
        }
    }
    if (pg > at) return;
    if (!e4ra_up) { if (ec_ratask() < 0) return; e4ra_up = 1; }
    nxt.pg = pg;
    nxt.n = stop - pg > RIO_MAX ? RIO_MAX : (uint32_t)(stop - pg);
    fs->nrd++;
    nxt.fs = fs;
}

#define TRY_MAX 600
void ec_try(struct e4_fs *fs, int k)
{
    struct e4_cache *xc = fs->xc;
    xc->opn++;
    xc->want_end = 0;
    xc->ra = 0;
    xc->try = k >= 0 && k < TRY_MAX && !task_in_main();
}
int ec_again(struct e4_fs *fs, int *k)
{
    struct e4_cache *xc = fs->xc;
    int t = xc->try;
    xc->try = 0;
    if (!t || !xc->want_end) return 0;
    uint32_t n;
    uint64_t pg = xc->want, end = xc->want_end, a = extent_of(xc, pg, end, &n);
    *k = fetch(fs, pg, end, a, n, 1) ? TRY_MAX : *k + 1;
    return 1;
}

/* block pg, of a read that ends at pe */
static int page_in(struct e4_fs *fs, uint64_t pg, uint64_t pe, struct e4_page **out)
{
    struct e4_cache *xc = fs->xc;
    struct e4_page *p = find(xc, pg);
    if (p) { xc->s_hit++; touch_page(xc, p); *out = p; return 0; }
    if (pg >= xc->lim_pg) return -EIO;
    uint32_t k;
    uint64_t a = extent_of(xc, pg, pe, &k);
    int rc = fetch(fs, pg, pe, a, k, 0);
    if (rc && k > 1 && rc != -ENOMEM) rc = fetch(fs, pg, pe, pg, 1, 0);      /* the error may be in what was only read along */
    if (rc) return rc;
    if (!(p = find(xc, pg))) return -ENOMEM;
    touch_page(xc, p);
    *out = p;
    return 0;
}
int bc_get(struct e4_fs *fs, uint64_t blk, struct e4_page **pg)
{
    struct e4_cache *xc = fs->xc;
    if (blk >= xc->lim_pg) return -EIO;
    if (xc->try && !find(xc, blk)) { xc->want = blk; xc->want_end = blk + 1; return -EAGAIN; }
    int rc = page_in(fs, blk, blk + 1, pg);
    xc->ra = 0;
    return rc;
}
int bc_rd(struct e4_fs *fs, uint64_t blk, uint32_t n, uint8_t *buf)
{
    struct e4_cache *xc = fs->xc;
    uint64_t pe = blk + n;
    int rc = 0;
    if (pe > xc->lim_pg || pe < blk) return -EIO;
    if (xc->try)
        for (uint64_t pg = blk; pg < pe; pg++)
            if (!find(xc, pg)) { xc->want = pg; xc->want_end = pe; return -EAGAIN; }
    for (uint64_t pg = blk; pg < pe && !rc; pg++) {
        struct e4_page *p;
        rc = page_in(fs, pg, pe, &p);
        if (rc == -ENOMEM) rc = blk_read(fs->dev, pg * fs->spb, fs->spb, buf + ((pg - blk) << fs->blog));   /* not cached: not dirty */
        else if (!rc) memcpy(buf + ((pg - blk) << fs->blog), p->d, fs->bs);
    }
    xc->ra = 0;
    return rc;
}

/* reads on their way are older than what is in the page now */
static void newer(struct e4_cache *xc, uint64_t pg)
{
    for (int i = 0; i < NRIO; i++) {
        struct rio *r = &xc->rio[i];
        if (r->busy && pg >= r->pg && pg < r->pg + r->n) r->miss[(pg - r->pg) / 64] &= ~(1ull << ((pg - r->pg) & 63));
    }
}
int bc_new(struct e4_fs *fs, uint64_t blk, struct e4_page **pg)
{
    if (blk >= fs->xc->lim_pg) return -EIO;
    struct e4_page *p = get(fs, blk, 0);
    if (!p) return -ENOMEM;
    newer(fs->xc, blk);
    memset(p->d, 0, fs->bs);
    p->flags |= EP_OK;
    *pg = p;
    return 0;
}
void bc_dirty(struct e4_fs *fs, struct e4_page *p)
{
    struct e4_cache *xc = fs->xc;
    newer(xc, p->pg);
    if (p->state == ES_META) return;
    if (!xc->meta_t) xc->meta_t = clock_ms() | 1;
    set_state(xc, p, ES_META);
}
/* a page now holds new file data */
static int data_dirty(struct e4_fs *fs, struct e4_page *p, uint32_t ino, int ordered)
{
    struct e4_cache *xc = fs->xc;
    newer(xc, p->pg);
    if (p->ck) {                              /* journaled metadata, now file data: revoke */
        if (xc->nrev == xc->caprev) {
            uint32_t c = xc->caprev ? xc->caprev * 2 : 64;
            uint64_t *a = krealloc(xc->rev, c * sizeof *a);
            if (!a) return -ENOMEM;
            xc->rev = a; xc->caprev = c;
        }
        xc->rev[xc->nrev++] = p->pg;
        buf_put(xc, p->ck);
        p->ck = 0;
        if (!xc->meta_t) xc->meta_t = clock_ms() | 1;
    }
    if (p->state != ES_DATA) {
        if (!xc->cnt[ES_DATA]) xc->data_t = clock_ms() | 1;
        set_state(xc, p, ES_DATA);
    }
    p->ino = ino;
    if (ordered && !(p->flags & EP_ORDERED)) { p->flags |= EP_ORDERED; xc->nord++; }
    return 0;
}
int bc_data(struct e4_fs *fs, uint64_t blk, uint32_t n, const uint8_t *src, uint32_t ino, int ordered)
{
    for (uint32_t i = 0; i < n; i++) {
        struct e4_page *p = get(fs, blk + i, 0);
        if (!p) {
            klog(KLOG_ERR, "ext4: %s: cache out of memory: %u pages (%u meta, %u data), %u committed copies, %u MiB in buffers",
                 fs->dev->name, fs->xc->n, fs->xc->cnt[ES_META], fs->xc->cnt[ES_DATA], fs->xc->nckv, fs->xc->nchunks);
            return -ENOMEM;
        }
        memcpy(p->d, src + ((size_t)i << fs->blog), fs->bs);
        int rc = data_dirty(fs, p, ino, ordered);
        if (rc) return rc;
    }
    return 0;
}
/* n bytes at off of block blk; fresh: the rest of it is zeros.  src 0: zeros */
int bc_part(struct e4_fs *fs, uint64_t blk, uint32_t off, uint32_t n, const uint8_t *src, int fresh, uint32_t ino, int ordered)
{
    struct e4_page *p;
    int rc = fresh ? bc_new(fs, blk, &p) : bc_get(fs, blk, &p);
    if (rc) return rc;
    if (src) memcpy(p->d + off, src, n); else memset(p->d + off, 0, n);
    return data_dirty(fs, p, ino, ordered);
}
/* [blk, blk+n) belongs to nobody any more: what the cache has of it need not be written */
static void forget1(struct e4_cache *xc, struct e4_page *p)
{
    if (p->flags & EP_INCKV) { if (p->state == ES_DATA) set_state(xc, p, ES_COLD); }
    else if (!p->ck) page_free(xc, p);
}
void bc_forget(struct e4_fs *fs, uint64_t blk, uint64_t n)
{
    struct e4_cache *xc = fs->xc;
    if (n <= xc->n) {
        for (uint64_t i = 0; i < n; i++) { struct e4_page *p = find(xc, blk + i); newer(xc, blk + i); if (p) forget1(xc, p); }
        return;
    }
    for (int i = 0; i < NRIO; i++) {
        struct rio *r = &xc->rio[i];
        if (r->busy && r->pg < blk + n && blk < r->pg + r->n) memset(r->miss, 0, sizeof r->miss);
    }
    for (int st = 0; st < NLIST; st++)
        for (struct e4_page *q = xc->head[st].next, *nx; q != &xc->head[st]; q = nx) {
            nx = q->next;
            if (q->pg >= blk && q->pg < blk + n) forget1(xc, q);
        }
}

/* ------------------------------------------------------ writing out */
static int pcmp(const void *a, const void *b)
{
    uint64_t x = (*(struct e4_page *const *)a)->pg, y = (*(struct e4_page *const *)b)->pg;
    return x < y ? -1 : x > y;
}
/* pages (sorted) to their places, runs merged; src: 0 page bytes, 1 checkpoint copies */
static int write_runs(struct e4_fs *fs, struct e4_page **v, uint32_t nv, int src)
{
    struct e4_cache *xc = fs->xc;
    uint64_t start = 0;
    uint32_t ns = 0, cap = (1u << 20) >> fs->blog;
    int rc = 0;
    for (uint32_t k = 0; k < nv && !rc; k++) {
        struct e4_page *p = v[k];
        if (ns && (p->pg != start + ns || ns == cap)) { rc = blk_write(fs->dev, start * fs->spb, ns * fs->spb, xc->stage); ns = 0; }
        if (!ns) start = p->pg;
        memcpy(xc->stage + ((size_t)ns << fs->blog), src ? p->ck : p->d, fs->bs);
        p->flags |= EP_OUT;
        ns++;
    }
    if (!rc && ns) rc = blk_write(fs->dev, start * fs->spb, ns * fs->spb, xc->stage);
    if (nv) xc->unflushed = 1;
    return rc;
}
static int is_req(struct e4_cache *xc, uint32_t ino)
{
    for (uint32_t i = 0; i < xc->nreq; i++) if (xc->req[i] == ino) return 1;
    return 0;
}
/* dirty file data out (oplk held) */
static int wb_data(struct e4_fs *fs, int mode)
{
    struct e4_cache *xc = fs->xc;
    uint32_t nd = xc->cnt[ES_DATA];
    if (!nd || fs->dead || (mode == WB_ORDERED && !xc->nord && !xc->nreq)) return 0;
    struct e4_page **v = kmalloc(nd * sizeof *v);
    if (!v) return -ENOMEM;
    uint32_t nv = 0, lim = mode == WB_SOME && nd > 4096 ? 4096 : nd;
    for (struct e4_page *p = xc->head[ES_DATA].next; p != &xc->head[ES_DATA] && nv < lim; p = p->next)
        if (mode != WB_ORDERED || (p->flags & EP_ORDERED) || is_req(xc, p->ino)) v[nv++] = p;
    kqsort(v, nv, sizeof *v, pcmp);
    int rc = write_runs(fs, v, nv, 0);
    if (!rc) for (uint32_t i = 0; i < nv; i++) set_state(xc, v[i], ES_COLD);
    if (!xc->cnt[ES_DATA]) xc->data_t = 0;
    kmfree(v);
    if (rc && rc != -ENOMEM) klog(KLOG_ERR, "ext4: %s: writing file data failed: %s", fs->dev->name, kstrerror(rc));   /* ENOMEM is tried again (commit) */
    return rc;
}

/* ------------------------------------------------------------ journal */
static uint64_t jmap(struct e4_cache *xc, uint32_t j)
{
    for (uint32_t i = 0; i < xc->njr; i++) if (j >= xc->jr[i].lb && j < xc->jr[i].lb + xc->jr[i].len) return xc->jr[i].pb + (j - xc->jr[i].lb);
    return 0;
}
static int jrd(struct e4_fs *fs, uint32_t j, uint8_t *b)
{
    uint64_t pb = jmap(fs->xc, j);
    return pb ? blk_read(fs->dev, pb * fs->spb, fs->spb, b) : -EIO;
}
static uint32_t jnext(struct e4_cache *xc, uint32_t j) { return j + 1 >= xc->jlast ? xc->jfirst : j + 1; }
static int jcsum(struct e4_cache *xc) { return (xc->jinc & (JI_CSUM2 | JI_CSUM3)) != 0; }

/* its super block: start 0 = empty */
static int jsb_write(struct e4_fs *fs, uint32_t start, uint32_t seq)
{
    struct e4_cache *xc = fs->xc;
    uint8_t *s = xc->jsb;
    put_be32(s + 0x18, seq);
    put_be32(s + 0x1C, start);
    put_be32(s + 0x28, xc->jinc);
    put_be32(s + 0xFC, 0);
    if (jcsum(xc)) put_be32(s + 0xFC, e4_crc(~0u, s, 1024));
    return blk_write(fs->dev, jmap(xc, 0) * fs->spb, 2, s);
}

static uint32_t per_desc(struct e4_fs *fs) { return (fs->bs - 12 - 4 - 16) / fs->xc->tagsz; }
static uint32_t per_rev(struct e4_fs *fs) { return (fs->bs - 16 - 4) / (fs->xc->jinc & JI_64BIT ? 8 : 4); }
static uint32_t j_need(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    uint32_t nm = xc->cnt[ES_META], pd = per_desc(fs), pr = per_rev(fs);
    return nm + (nm + pd - 1) / pd + (xc->nrev + pr - 1) / pr + 1;
}

#ifndef E4_ON_TRANS
#define E4_ON_TRANS(fs, seq)
#define E4_ON_COMMIT(fs, seq)
#endif
#ifndef E4_COMMITTING
#define E4_COMMITTING(fs, on)                         /* which task's allocations are the commit's */
#endif

struct jw { struct e4_fs *fs; uint32_t pos, n; uint64_t start; uint32_t ns; int rc; };
static void jw_out(struct jw *w)
{
    if (!w->rc && w->ns) w->rc = blk_write(w->fs->dev, w->start * w->fs->spb, w->ns * w->fs->spb, w->fs->xc->stage);
    w->ns = 0;
}
static uint8_t *jw_slot(struct jw *w)          /* where the next journal block's bytes go */
{
    struct e4_cache *xc = w->fs->xc;
    uint64_t pb = jmap(xc, w->pos);
    if (!pb) w->rc = -EIO;
    if (w->ns && (pb != w->start + w->ns || w->ns == (1u << 20) >> w->fs->blog)) jw_out(w);
    if (!w->ns) w->start = pb;
    uint8_t *d = xc->stage + ((size_t)w->ns << w->fs->blog);
    w->ns++; w->n++;
    w->pos = jnext(xc, w->pos);
    return d;
}
static void jhdr(uint8_t *b, uint32_t type, uint32_t seq) { put_be32(b, J_MAGIC); put_be32(b + 4, type); put_be32(b + 8, seq); }
static void jtail(struct e4_fs *fs, uint8_t *b)
{
    put_be32(b + fs->bs - 4, 0);
    if (jcsum(fs->xc)) put_be32(b + fs->bs - 4, e4_crc(fs->xc->jseed, b, fs->bs));
}

/* one transaction without its commit block: revokes, descriptors, the dirty metadata (oplk held).  *cpos: where the
 * commit block goes (0: nothing was dirty) */
static int jwrite(struct e4_fs *fs, uint32_t *cpos)
{
    struct e4_cache *xc = fs->xc;
    uint32_t np = xc->cnt[ES_META], pd = per_desc(fs), pr = per_rev(fs), need = j_need(fs);
    *cpos = 0;
    if (!np && !xc->nrev) return 0;
    int rc;
    if (xc->jsbun && need > xc->jsafe) {               /* over what the super block on the disk may still name */
        if ((rc = blk_flush(fs->dev))) return rc;
        xc->jsbun = 0;
    }
    struct e4_page **v = kmalloc((np + 1) * sizeof *v);
    if (!v) return -ENOMEM;
    uint32_t nv = 0;
    for (struct e4_page *p = xc->head[ES_META].next; p != &xc->head[ES_META]; p = p->next) v[nv++] = p;
    kqsort(v, nv, sizeof *v, pcmp);
    /* what the bookkeeping after the write needs (ckv's room, a committed copy for each page) is had before
     * anything is written.  No memory is then a transaction that did not happen (commit tries again), never half of one */
    uint32_t nck = 0, kck = 0;
    for (uint32_t i = 0; i < nv; i++) if (!v[i]->ck) nck++;
    if (xc->nckv + nv > xc->capckv) {
        uint32_t c = xc->capckv ? xc->capckv : 256;
        while (c < xc->nckv + nv) c *= 2;
        struct e4_page **a = krealloc(xc->ckv, c * sizeof *a);
        if (!a) { kmfree(v); return -ENOMEM; }
        xc->ckv = a; xc->capckv = c;
    }
    uint8_t **pre = nck ? kmalloc(nck * sizeof *pre) : 0;
    if (nck && !pre) { kmfree(v); return -ENOMEM; }
    for (uint32_t i = 0; i < nck; i++)
        if (!(pre[i] = buf_get(xc))) {
            int cap = !xc->nbufs && xc->nchunks >= xc->maxchunks;   /* the cache's own limit, not the kernel's memory */
            while (i) buf_put(xc, pre[--i]);
            kmfree(pre);
            kmfree(v);
            return cap ? -ENOBUFS : -ENOMEM;
        }
    struct jw w = { fs, xc->jhead, 0, 0, 0, 0 };
    for (uint32_t done = 0; done < xc->nrev && !w.rc;) {
        uint32_t k = xc->nrev - done < pr ? xc->nrev - done : pr, rs = xc->jinc & JI_64BIT ? 8 : 4;
        uint8_t *b = jw_slot(&w);
        memset(b, 0, fs->bs);
        jhdr(b, JB_REVOKE, xc->seq);
        put_be32(b + 12, 16 + k * rs);
        for (uint32_t i = 0; i < k; i++) {
            if (rs == 8) put_be64(b + 16 + i * 8, xc->rev[done + i]);
            else put_be32(b + 16 + i * 4, (uint32_t)xc->rev[done + i]);
        }
        jtail(fs, b);
        done += k;
    }
    uint8_t *desc = kmalloc(fs->bs);
    if (!desc) {
        while (nck) buf_put(xc, pre[--nck]);
        kmfree(pre);
        kmfree(v);
        return -ENOMEM;
    }
    uint8_t sq[4];
    put_be32(sq, xc->seq);
    uint32_t sseed = e4_crc(xc->jseed, sq, 4);
    for (uint32_t done = 0; done < nv && !w.rc;) {
        uint32_t k = nv - done < pd ? nv - done : pd, at = 12;
        memset(desc, 0, fs->bs);
        jhdr(desc, JB_DESC, xc->seq);
        for (uint32_t i = 0; i < k; i++) {
            struct e4_page *p = v[done + i];
            uint32_t fl = (i ? JF_SAMEID : 0) | (i + 1 == k ? JF_LAST : 0) | (get_be32(p->d) == J_MAGIC ? JF_ESCAPE : 0);
            put_be32(desc + at, (uint32_t)p->pg);
            if (xc->jinc & JI_CSUM3) {
                put_be32(desc + at + 4, fl);
                put_be32(desc + at + 8, (uint32_t)(p->pg >> 32));
                uint32_t c;
                if (fl & JF_ESCAPE) { static const uint8_t z[4]; c = e4_crc(e4_crc(sseed, z, 4), p->d + 4, fs->bs - 4); }
                else c = e4_crc(sseed, p->d, fs->bs);
                put_be32(desc + at + 12, c);
            } else {
                put_be16(desc + at + 6, (uint16_t)fl);
                if (xc->jinc & JI_64BIT) put_be32(desc + at + 8, (uint32_t)(p->pg >> 32));
            }
            at += xc->tagsz;
            if (!i) { memcpy(desc + at, xc->jsb + 0x30, 16); at += 16; }
        }
        jtail(fs, desc);
        memcpy(jw_slot(&w), desc, fs->bs);
        for (uint32_t i = 0; i < k && !w.rc; i++) {
            uint8_t *b = jw_slot(&w);
            memcpy(b, v[done + i]->d, fs->bs);
            if (get_be32(b) == J_MAGIC) put_be32(b, 0);
        }
        done += k;
    }
    jw_out(&w);
    kmfree(desc);
    rc = w.rc;
    xc->unflushed = 1;
    if (!rc) {
        E4_ON_TRANS(fs, xc->seq);
        *cpos = w.pos;
        xc->jhead = jnext(xc, w.pos);
        xc->jused += w.n + 1;
        xc->jblocks += w.n + 1;
        xc->nrev = 0;
        for (uint32_t i = 0; i < nv; i++) {
            struct e4_page *p = v[i];
            if (!(p->flags & EP_INCKV)) {
                if (xc->nckv == xc->capckv) {
                    uint32_t c = xc->capckv ? xc->capckv * 2 : 256;
                    struct e4_page **a = krealloc(xc->ckv, c * sizeof *a);
                    if (!a) { rc = -ENOMEM; break; }
                    xc->ckv = a; xc->capckv = c;
                }
                xc->ckv[xc->nckv++] = p;
                p->flags |= EP_INCKV;
            }
            if (!p->ck) p->ck = kck < nck ? pre[kck++] : buf_get(xc);   /* taken above */
            if (!p->ck) { rc = -ENOMEM; break; }
            memcpy(p->ck, p->d, fs->bs);
            set_state(xc, p, ES_CLEAN);
        }
        xc->meta_t = 0;
    }
    while (kck < nck) buf_put(xc, pre[--nck]);         /* not used (a write failed) */
    kmfree(pre);
    kmfree(v);
    return rc;
}
/* the commit block in b (fs->bs bytes, had before the transaction was written) */
static int commit_block_in(struct e4_fs *fs, uint32_t pos, uint32_t seq, uint8_t *b)
{
    struct e4_cache *xc = fs->xc;
    memset(b, 0, fs->bs);
    jhdr(b, JB_COMMIT, seq);
    put_be64(b + 48, (uint64_t)clock_time());
    if (jcsum(xc)) put_be32(b + 16, e4_crc(xc->jseed, b, fs->bs));
    int rc = blk_write(fs->dev, jmap(xc, pos) * fs->spb, fs->spb, b);
    xc->unflushed = 1;
    if (!rc) E4_ON_COMMIT(fs, seq);
    return rc;
}
static int commit_block(struct e4_fs *fs, uint32_t pos, uint32_t seq)
{
    uint8_t *b = kzalloc(fs->bs);
    if (!b) return -ENOMEM;
    int rc = commit_block_in(fs, pos, seq, b);
    kmfree(b);
    return rc;
}

/* ------------------------------------------------------- busy blocks */
static int bpush(struct blist *l, uint64_t blk, uint32_t n)
{
    if (l->n && l->v[l->n - 1].blk + l->v[l->n - 1].n == blk && l->v[l->n - 1].n < (1u << 30)) { l->v[l->n - 1].n += n; return 0; }
    if (l->n == l->cap) {
        uint32_t c = l->cap ? l->cap * 2 : 64;
        struct bext *x = krealloc(l->v, c * sizeof *x);
        if (!x) return -ENOMEM;
        l->v = x; l->cap = c;
    }
    l->v[l->n].blk = blk;
    l->v[l->n++].n = n;
    return 0;
}
int ec_busy(struct e4_fs *fs, uint64_t blk, uint32_t n)
{
    int rc = bpush(&fs->xc->pf, blk, n);      /* no memory: they stay busy until the unmount */
    if (!rc) fs->npend += n;
    if (!fs->xc->meta_t) fs->xc->meta_t = clock_ms() | 1;
    return rc;
}
static void release(struct e4_fs *fs, struct blist *l)       /* oplk held */
{
    for (uint32_t i = 0; i < l->n; i++) { e4_unbusy(fs, l->v[i].blk, l->v[i].n); fs->npend -= l->v[i].n; }
    l->n = 0;
}

/* ------------------------------------------------------------- commit */
/* a commit that had no memory before its commit block was written did not happen: what it was to write
 * stays dirty and the next commit writes it all. Nothing is written to it any more", / read-only until a restart).
 * The one who commits waits a little longer each time (10 ms, doubling to 1 s) so fsync and the daemon do not spin;
 * said once */
static struct e4_fs *jfs[8];                          /* (a tentative definition: the variable is the one further down) */
static uint8_t e4_said[8];                            /* by jfs slot: "no memory" was said for that mount (ec_live clears it) */
static void nomem_said(struct e4_fs *fs, int short_now)
{
    for (int i = 0; i < 8; i++) {
        if (jfs[i] != fs) continue;
        if (short_now && !__atomic_exchange_n(&e4_said[i], 1, __ATOMIC_RELAXED))
            klog(KLOG_WARN, "ext4: %s: no memory for a commit: it is tried again", fs->dev->name);
        else if (!short_now && __atomic_exchange_n(&e4_said[i], 0, __ATOMIC_RELAXED))
            klog(KLOG_INFO, "ext4: %s: commits again", fs->dev->name);
        return;
    }
}
/* the wait before the next try of whoever waits for a commit (commit_retry, ec_fsync; never the daemon, which gives memory
 * back): *ms is that caller's own, 10 ms doubling to 1 s.  The main loop does not sleep */
static void nomem_wait(uint32_t *ms)
{
    *ms = !*ms ? 10 : *ms >= 500 ? 1000 : *ms * 2;
    if (!task_in_main()) task_sleep_ms(*ms);
}
static int no_commit(void *a) { return !((struct e4_cache *)a)->committing; }
static void wait_no_commit(struct e4_cache *xc)
{
    while (xc->committing) if (task_io_wait(no_commit, xc, 0)) task_yield();
}
static void die(struct e4_fs *fs, const char *what, int rc)
{
    if (!fs->dead) klog(KLOG_ERR, "ext4: %s: %s failed (%s): nothing is written to it any more", fs->dev->name, what, kstrerror(rc));
    fs->dead = 1;
    if (fs->m) fs->m->flags |= VFS_MNT_RDONLY;
}

/* committed copies to their places, then the journal's start moves (committing held, oplk not) */
static int checkpoint(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    uint64_t t0 = clock_us();
    int rc = 0;
    if (xc->cun) {                                    /* what goes home must be committed for good first */
        if ((rc = blk_flush(fs->dev))) { die(fs, "FLUSH CACHE", rc); return rc; }
        xc->cun = xc->jsbun = 0;
        e4_oplock(fs);
        release(fs, &xc->bz);
        e4_opunlock(fs);
    }
    e4_oplock(fs);
    uint32_t nv = 0;
    for (uint32_t i = 0; i < xc->nckv; i++) {
        struct e4_page *p = xc->ckv[i];
        if (p->ck) { xc->ckv[nv++] = p; continue; }
        p->flags &= (uint8_t)~EP_INCKV;                /* revoked meanwhile */
    }
    xc->nckv = nv;
    kqsort(xc->ckv, nv, sizeof *xc->ckv, pcmp);
    rc = write_runs(fs, xc->ckv, nv, 1);
    if (!rc) {
        for (uint32_t i = 0; i < nv; i++) {
            struct e4_page *p = xc->ckv[i];
            buf_put(xc, p->ck); p->ck = 0;
            p->flags &= (uint8_t)~EP_INCKV;
            if (p->state == ES_CLEAN) { l_del(p); l_add(xc, p, ES_CLEAN); }
        }
        xc->nckv = 0;
    }
    e4_opunlock(fs);
    if (!rc) rc = blk_flush(fs->dev);
    if (rc) { die(fs, "a checkpoint", rc); return rc; }
    e4_oplock(fs);
    rc = jsb_write(fs, xc->jhead, xc->seq);
    if (!rc) {
        xc->jsafe = xc->jlast - xc->jfirst - xc->jused;
        xc->jused = 0;
        xc->jsbun = 1;
        xc->unflushed = 1;
        xc->nrev = 0;
        xc->ckpts++;
    }
    e4_opunlock(fs);
    if (rc) die(fs, "the journal's super block", rc);
    xc->t_ck += clock_us() - t0;
    return rc;
}

/* one commit.  all: every dirty file block too; hard: it is on the disk when this returns; ckpt: then a checkpoint */
static int commit(struct e4_fs *fs, int all, int hard, int ckpt)
{
    struct e4_cache *xc = fs->xc;
    if (!xc || !xc->jon) return 0;
    if (fs->dead) return -EIO;
    if (task_in_main()) {
        if (xc->committing) return ckpt ? -EBUSY : 0;     /* ckpt: the caller wants to empty the journal (unmount, shutdown) */
    } else wait_no_commit(xc);
    if (fs->dead) return -EIO;
    xc->committing = 1;
    E4_COMMITTING(fs, 1);
    int rc = 0, capped = 0;
    uint32_t cpos = 0, size = xc->jlast - xc->jfirst;
again:
    for (int tries = 0;; tries++) {
        e4_oplock(fs);
        xc->opn++;
        xc->try = 0;
        if ((rc = e4_prepare(fs))) { if (rc != -ENOMEM) die(fs, "a commit", rc); e4_opunlock(fs); goto out; }
        uint32_t need = j_need(fs);
        if (need > size - 1 && tries) {
            /* one operation changed more than the whole journal holds: straight to its places (logged) */
            klog(KLOG_WARN, "ext4: %s: %u changed blocks are more than the journal holds; written without it", fs->dev->name,
                 xc->cnt[ES_META]);
            rc = wb_data(fs, WB_ALL);
            uint32_t nv = 0, nm = xc->cnt[ES_META];
            struct e4_page **v = rc ? 0 : kmalloc((nm + 1) * sizeof *v);
            if (!v && !rc) rc = -ENOMEM;
            for (struct e4_page *p = xc->head[ES_META].next; v && p != &xc->head[ES_META]; p = p->next) v[nv++] = p;
            if (v) kqsort(v, nv, sizeof *v, pcmp);
            if (!rc) rc = write_runs(fs, v, nv, 0);
            for (uint32_t i = 0; !rc && i < nv; i++) set_state(xc, v[i], ES_CLEAN);
            kmfree(v);
            xc->meta_t = 0;
            if (!rc) rc = blk_flush(fs->dev);
            if (!rc) release(fs, &xc->pf);
            e4_opunlock(fs);
            goto out;
        }
        if (need + 1 <= size - xc->jused && !(xc->nckv && xc->nckv + xc->cnt[ES_META] > xc->ckmax && !tries)) break;
        e4_opunlock(fs);
        if ((rc = checkpoint(fs))) goto out;
    }
    /* the commit block's buffer, had before anything is written; only when there is something to journal
     * (jwrite's test), so a commit with nothing dirty never fails for memory */
    uint8_t *cb = xc->cnt[ES_META] || xc->nrev ? kmalloc(fs->bs) : 0;
    if (!cb && (xc->cnt[ES_META] || xc->nrev)) { rc = -ENOMEM; e4_opunlock(fs); goto out; }
    uint64_t gen = ++xc->gen_start;
    int want_at = xc->want_at != 0;
    if (xc->nreq || xc->want_at) hard = 1;
    xc->want_at = 0;
    uint64_t t0 = clock_us();
    rc = wb_data(fs, all || xc->nreq == 32 ? WB_ALL : WB_ORDERED);
    uint64_t t1 = clock_us();
    uint32_t seq = xc->seq;
    if (!rc) rc = jwrite(fs, &cpos);
    if (!rc) xc->nreq = 0;                            /* after the journal, so a retry is still hard for fsync */
    if (rc == -ENOMEM) {                              /* nothing of this transaction counts; the next one does it */
        if (want_at) xc->want_at = clock_ms() + 100;
        kmfree(cb);
        e4_opunlock(fs);
        goto out;
    }
    if (rc == -ENOBUFS && !capped) {                  /* the cache's limit on committed copies, not the kernel's */
        capped = 1;                                   /* memory: a checkpoint frees them, then this commit once more */
        if (want_at) xc->want_at = clock_ms();
        kmfree(cb);
        e4_opunlock(fs);
        if ((rc = checkpoint(fs))) goto out;
        goto again;
    }
    if (rc) { kmfree(cb); die(fs, "a commit", rc); e4_opunlock(fs); goto out; }   /* -ENOBUFS twice: as before, the end */
    struct blist cz = { 0, 0, 0 };
    if (cpos) { cz = xc->pf; memset(&xc->pf, 0, sizeof xc->pf); xc->seq++; }
    uint64_t t2 = clock_us();
    e4_opunlock(fs);
    int fl1 = cpos || (hard && (xc->unflushed || xc->cun));
    if (fl1) {
        xc->unflushed = 0;
        if (!(rc = blk_flush(fs->dev))) {
            xc->cun = xc->jsbun = 0;
            e4_oplock(fs);
            release(fs, &xc->bz);
            e4_opunlock(fs);
        }
    }
    if (!rc && cpos) {
        if (!(rc = cb ? commit_block_in(fs, cpos, seq, cb) : commit_block(fs, cpos, seq))) {
            xc->cun = 1;
            kmfree(xc->bz.v);
            xc->bz = cz;
            memset(&cz, 0, sizeof cz);
            if (hard || ckpt) {
                xc->unflushed = 0;
                if (!(rc = blk_flush(fs->dev))) {
                    xc->cun = 0;
                    e4_oplock(fs);
                    release(fs, &xc->bz);
                    e4_opunlock(fs);
                }
            }
        }
    }
    kmfree(cz.v);
    kmfree(cb);
    if (rc) die(fs, "a commit", rc);
    if (!rc && cpos) xc->commits++;
    xc->gen_rc = rc;
    xc->gen_done = gen;
    uint64_t t3 = clock_us();
    xc->t_data += t1 - t0; xc->t_j += t2 - t1; xc->t_fl += t3 - t2;
    if (cpos && (xc->commits & 255) == 0)
        klog(KLOG_INFO, "ext4: %s: %llu commits: data %llu ms, journal %llu ms (%llu blocks), flush %llu ms, checkpoints %llu (%llu ms)",
             fs->dev->name, (unsigned long long)xc->commits, (unsigned long long)(xc->t_data / 1000),
             (unsigned long long)(xc->t_j / 1000), (unsigned long long)xc->jblocks, (unsigned long long)(xc->t_fl / 1000),
             (unsigned long long)xc->ckpts, (unsigned long long)(xc->t_ck / 1000));
    if (!rc && ckpt && xc->nckv) rc = checkpoint(fs);
out:
    if (rc && !fs->dead && rc != -ENOMEM) klog(KLOG_ERR, "ext4: %s: commit failed: %s", fs->dev->name, kstrerror(rc));
    E4_COMMITTING(fs, 0);
    xc->committing = 0;
    if (rc == -ENOMEM && !fs->dead) nomem_said(fs, 1);   /* never a sleep here (the daemon commits too) */
    else if (!rc) nomem_said(fs, 0);
    return rc;
}

/* a commit that an operation waits for (sync, fsync, room for a write, unmount, freeze): no memory is tried
 * again, nomem_wait's back-off between the tries and not after the last (10 ms doubling: 8 tries, about 1.3 s of waits);
 * twice in the main loop, which cannot sleep.  The operation sees -ENOMEM only when memory stays short that long; what it
 * changed stays in the cache and the next commit takes it.  The daemon calls commit() itself: it never waits here */
#define E4_NOMEM_TRIES 8
static int commit_retry(struct e4_fs *fs, int all, int hard, int ckpt)
{
    uint32_t ms = 0;
    int rc = commit(fs, all, hard, ckpt);
    for (int k = 1; rc == -ENOMEM && !fs->dead && k < (task_in_main() ? 2 : E4_NOMEM_TRIES); k++) {
        nomem_wait(&ms);
        rc = commit(fs, all, hard, ckpt);
    }
    return rc;
}

/* an operation that changes something begins: oplk held on 0.  Before it, a commit when a lot is dirty (so that a
 * transaction always fits the journal), or when the space it wants was freed but is still busy */
int ec_wbegin(struct e4_fs *fs, uint64_t blocks)
{
    struct e4_cache *xc = fs->xc;
    for (int t = 0;; t++) {
        e4_oplock(fs);
        if (fs->rdonly || fs->dead) { e4_opunlock(fs); return -EROFS; }
        xc->opn++;
        xc->try = 0;
        xc->ra = 0;
        uint32_t lim = (xc->jlast - xc->jfirst) / 4;
        if (lim > 4096) lim = 4096;
        int over = xc->cnt[ES_META] + fs->ndi + fs->ntree + fs->ndg * 2 > lim;
        int room = fs->npend && fs->free < blocks + fs->rsv + fs->npend;
        if ((!over && !room) || t >= 2 || task_in_main()) return 0;
        e4_opunlock(fs);
        if (commit_retry(fs, 0, room, 0) == -ENOMEM) t = 2;   /* one round of tries, then the operation goes on */
    }
}

/* fsync: the file's data and everything so far, in one commit that starts after this call */
struct fsw { struct e4_cache *xc; uint64_t target; };
static int fsync_cond(void *a)
{
    struct fsw *w = a;
    return w->xc->gen_done >= w->target || !w->xc->committing;
}
int ec_fsync(struct e4_fs *fs, uint32_t ino, int wait)
{
    struct e4_cache *xc = fs->xc;
    if (!xc || !xc->jon || fs->rdonly) return 0;
    if (fs->dead) return -EIO;
    e4_oplock(fs);
    if (xc->nreq < 32 && !is_req(xc, ino)) xc->req[xc->nreq++] = ino;    /* 32 of them: all data goes */
    uint64_t target = xc->gen_start + 1;
    if (!wait && !xc->want_at) xc->want_at = clock_ms() + 1000;
    e4_opunlock(fs);
    if (!wait) return 0;
    uint32_t ms = 0;
    for (int shortn = 0;;) {
        if (xc->gen_done >= target) return xc->gen_rc;
        if (fs->dead) return -EIO;
        if (!xc->committing) {                        /* no memory is tried again (as commit_retry), not for ever */
            if (commit(fs, 0, 1, 0) == -ENOMEM) {
                if (++shortn >= (task_in_main() ? 2 : E4_NOMEM_TRIES)) return -ENOMEM;
                nomem_wait(&ms);
            }
            continue;
        }
        struct fsw w = { xc, target };
        if (!task_in_main()) { if (task_io_wait(fsync_cond, &w, 0)) task_yield(); }
        else if (smp_cpu_index() == 0) return 0;      /* the main loop cannot wait (rare: no programs run there) */
        else __asm__ volatile ("pause");
    }
}
int ec_sync(struct e4_fs *fs) { return commit_retry(fs, 1, 1, 0); }   /* commit_retry */

/* --------------------------------------------------------- the daemon */
static uint64_t frames_back(struct e4_cache *xc, uint64_t want)       /* oplk held */
{
    uint64_t went = 0;
    for (;;) {
        while (xc->npmfree && went < want) { pm_free(xc->pmfree[--xc->npmfree]); went++; }
        xc->opn++;
        if (went >= want || xc->n <= xc->base || !evict(xc, 64)) return went;
    }
}
static void ec_idle(struct e4_fs *fs, uint64_t now)
{
    struct e4_cache *xc = fs->xc;
    uint64_t room = ram_room(), keep = ram_keep();
    if (room < keep && (xc->npmfree || xc->n > xc->base)) {
        for (uint64_t want = keep + keep / 8 - room, k = 1; want && k; want = want > k ? want - k : 0) {
            e4_oplock(fs);
            k = frames_back(xc, want < 1024 ? want : 1024);
            e4_opunlock(fs);
        }
    }
    if (now - xc->s_t < 60000) return;
    if (xc->s_t && xc->s_cmd > 200)
        klog(KLOG_INFO, "ext4: %s: last %llu s: %llu MiB read in %llu commands (%llu MiB ahead), %llu MiB found in the cache; "
             "it holds %u MiB, %u of them cold; %u KiB a seek", fs->dev->name, (unsigned long long)((now - xc->s_t) / 1000),
             (unsigned long long)(xc->s_rd << fs->blog >> 20), (unsigned long long)xc->s_cmd, (unsigned long long)(xc->s_ahead << fs->blog >> 20),
             (unsigned long long)(xc->s_hit << fs->blog >> 20), xc->n >> 8, xc->cnt[ES_COLD] >> 8, xc->near << fs->blog >> 10);
    xc->s_t = now;
    xc->s_rd = xc->s_cmd = xc->s_ahead = xc->s_hit = 0;
}
static struct e4_fs *jfs[8];
static int e4d_up;
/* one look at every mount: 1 when there is more to write at once, -1 when the last mount is gone.  A function of its own
 * so that a live patch can replace it */
static __attribute__((noinline)) int e4d_round(void)
{
    int busy = 0, any = 0;
    for (int i = 0; i < 8; i++) if (jfs[i]) any = 1;
    if (!any) return -1;
    for (int i = 0; i < 8; i++) {
        struct e4_fs *fs = jfs[i];
        if (!fs || !fs->xc || fs->xc->committing || fs->dead) continue;
        struct e4_cache *xc = fs->xc;
        uint64_t now = clock_ms();
        ec_idle(fs, now);
        if (fs->rdonly || (fs->m && (fs->m->flags & VFS_MNT_RDONLY))) continue;        /* or frozen for the shutdown */
        int meta = xc->cnt[ES_META] || xc->nrev || xc->pf.n || fs->ndi || fs->ndg;
        if ((xc->want_at && now >= xc->want_at) ||
            (meta && ((xc->meta_t && now - xc->meta_t > 5000) || xc->cnt[ES_META] + fs->ndi + fs->ntree > 2048 ||
                      j_need(fs) * 4 > xc->jlast - xc->jfirst))) {
            commit(fs, 0, 0, 0);
            continue;
        }
        if (xc->cnt[ES_DATA] && ((xc->data_t && now - xc->data_t > 3000) || xc->cnt[ES_DATA] > 8192)) {
            e4_oplock(fs);
            if (jfs[i] == fs) wb_data(fs, WB_SOME);
            e4_opunlock(fs);
            busy = xc->cnt[ES_DATA] > 8192;
            continue;
        }
        if (xc->jon && xc->nckv && (xc->jused * 2 > xc->jlast - xc->jfirst || xc->nckv > xc->ckmax / 2 || now - xc->last_op > 10000)) {
            xc->committing = 1;
            checkpoint(fs);
            xc->committing = 0;
        }
    }
    return busy;
}
static void e4d(void *arg)
{
    (void)arg;
    for (int busy = 0; busy >= 0; busy = e4d_round())
        if (busy) task_yield(); else task_sleep_ms(250);
    e4d_up = 0;
}
void ec_op_end(struct e4_fs *fs) { fs->xc->last_op = clock_ms(); }

/* ------------------------------------------------------------- replay */
struct jent { uint64_t blk; uint32_t seq, at; uint8_t kind, esc; };    /* kind 1 a copy, 2 a revoke */

static int jadd(struct jent **v, uint32_t *n, uint32_t *cap, uint64_t blk, uint32_t seq, uint32_t at, int kind, int esc)
{
    if (*n == *cap) {
        uint32_t c = *cap ? *cap * 2 : 256;
        struct jent *a = krealloc(*v, c * sizeof *a);
        if (!a) return -ENOMEM;
        *v = a; *cap = c;
    }
    struct jent *j = &(*v)[(*n)++];
    j->blk = blk; j->seq = seq; j->at = at; j->kind = (uint8_t)kind; j->esc = (uint8_t)esc;
    return 0;
}

/* the whole transactions from block pos on, seq the first one's number */
static int j_scan(struct e4_fs *fs, uint32_t pos, uint32_t seq, struct jent **out, uint32_t *nout, uint32_t *seq_end, uint32_t *ntrans)
{
    struct e4_cache *xc = fs->xc;
    uint8_t *b = kmalloc(fs->bs), *db = kmalloc(fs->bs);
    struct jent *v = 0;
    uint32_t nv = 0, cap = 0, seen = 0, size = xc->jlast - xc->jfirst, good = 0;
    int rc = b && db ? 0 : -ENOMEM;
    *ntrans = 0;
    while (!rc && seen < size) {
        if ((rc = jrd(fs, pos, b))) break;
        if (get_be32(b) != J_MAGIC || get_be32(b + 8) != seq) break;
        uint32_t type = get_be32(b + 4);
        uint32_t here = pos;
        pos = jnext(xc, pos); seen++;
        if ((type == JB_DESC || type == JB_REVOKE) && jcsum(xc)) {
            uint32_t c = get_be32(b + fs->bs - 4);
            put_be32(b + fs->bs - 4, 0);
            if (c != e4_crc(xc->jseed, b, fs->bs)) { klog(KLOG_WARN, "ext4: %s: journal block %u is damaged; it ends there", fs->dev->name, here); break; }
        }
        if (type == JB_COMMIT) {
            if (jcsum(xc)) {
                uint32_t c = get_be32(b + 16);
                put_be32(b + 16, 0);
                if (c != e4_crc(xc->jseed, b, fs->bs)) break;
            }
            seq++;
            (*ntrans)++;
            good = nv;
        } else if (type == JB_REVOKE) {
            uint32_t end = get_be32(b + 12), rs = xc->jinc & JI_64BIT ? 8 : 4;
            if (end > fs->bs) break;
            for (uint32_t p = 16; p + rs <= end && !rc; p += rs)
                rc = jadd(&v, &nv, &cap, rs == 8 ? get_be64(b + p) : get_be32(b + p), seq, 0, 2, 0);
        } else if (type == JB_DESC) {
            uint8_t sq[4];
            put_be32(sq, seq);
            uint32_t sseed = e4_crc(xc->jseed, sq, 4), lim = fs->bs - (jcsum(xc) ? 4 : 0);
            int bad = 0;
            for (uint32_t at = 12; at + xc->tagsz <= lim && !rc && !bad;) {
                uint32_t fl;
                uint64_t blk = get_be32(b + at);
                if (xc->jinc & JI_CSUM3) { fl = get_be32(b + at + 4); if (xc->jinc & JI_64BIT) blk |= (uint64_t)get_be32(b + at + 8) << 32; }
                else { fl = get_be16(b + at + 6); if (xc->jinc & JI_64BIT) blk |= (uint64_t)get_be32(b + at + 8) << 32; }
                if (seen >= size) { bad = 1; break; }
                if (jcsum(xc)) {
                    if ((rc = jrd(fs, pos, db))) break;
                    uint32_t c = e4_crc(sseed, db, fs->bs);
                    if (xc->jinc & JI_CSUM3 ? c != get_be32(b + at + 12) : (uint16_t)c != get_be16(b + at + 4)) { bad = 1; break; }
                }
                if (blk >= fs->blocks) { bad = 1; break; }
                rc = jadd(&v, &nv, &cap, blk, seq, pos, 1, (fl & JF_ESCAPE) != 0);
                pos = jnext(xc, pos); seen++;
                at += xc->tagsz;
                if (!(fl & JF_SAMEID)) at += 16;
                if (fl & JF_LAST) break;
            }
            if (bad) break;
        } else break;
    }
    kmfree(b); kmfree(db);
    if (rc) { kmfree(v); return rc; }
    *out = v;
    *nout = good;
    *seq_end = seq;
    return 0;
}

struct jslot { uint64_t blk; uint32_t copy, rev; uint8_t has, hasrev; };
static struct jslot *jslot(struct jslot *ht, uint32_t hn, uint64_t blk)
{
    uint32_t h = (uint32_t)((blk * 0x9E3779B97F4A7C15ull) >> 32) & (hn - 1);
    while ((ht[h].has || ht[h].hasrev) && ht[h].blk != blk) h = (h + 1) & (hn - 1);
    ht[h].blk = blk;
    return &ht[h];
}
/* the journal's copies to their places (writable) or into the cache for good (read-only) */
static int replay(struct e4_fs *fs, uint32_t start, uint32_t seq0, uint32_t *next)
{
    struct e4_cache *xc = fs->xc;
    struct jent *v;
    uint32_t nv, nt, seq_end, hn = 16, applied = 0;
    int rc = j_scan(fs, start, seq0, &v, &nv, &seq_end, &nt);
    if (rc) return rc;
    *next = seq_end + 1;                        /* never the number of a torn transaction left in the journal */
    while (hn < nv * 2) hn *= 2;
    struct jslot *ht = kzalloc(hn * sizeof *ht);
    uint8_t *b = kmalloc(fs->bs);
    if (!ht || !b) { kmfree(ht); kmfree(b); kmfree(v); return -ENOMEM; }
    for (uint32_t i = 0; i < nv; i++) {
        struct jslot *s = jslot(ht, hn, v[i].blk);
        if (v[i].kind == 1) { s->copy = i; s->has = 1; }                      /* the last one wins */
        else { s->rev = v[i].seq; s->hasrev = 1; }
    }
    for (uint32_t i = 0; i < nv && !rc; i++) {
        struct jent *j = &v[i];
        struct jslot *s = jslot(ht, hn, j->blk);
        if (j->kind != 1 || s->copy != i || (s->hasrev && (int32_t)(s->rev - j->seq) >= 0)) continue;
        if ((rc = jrd(fs, j->at, b))) break;
        if (j->esc) put_be32(b, J_MAGIC);
        struct e4_page *p = find(xc, j->blk);
        if (fs->rdonly) {
            if (!p && !(p = get(fs, j->blk, 0))) { rc = -ENOMEM; break; }
            memcpy(p->d, b, fs->bs);
            p->flags &= (uint8_t)~EP_OK;
            set_state(xc, p, ES_META);         /* kept: never written, never evicted */
        } else {
            if (p) page_free(xc, p);
            rc = blk_write(fs->dev, j->blk * fs->spb, fs->spb, b);
        }
        applied++;
    }
    kmfree(ht); kmfree(b); kmfree(v);
    if (!rc && nt)
        klog(KLOG_NOTICE, "ext4: %s: journal: replayed %u transaction%s (%u blocks)%s", fs->dev->name, nt, nt == 1 ? "" : "s",
             applied, fs->rdonly ? " in memory (read-only)" : "");
    if (!rc && !fs->rdonly) rc = blk_flush(fs->dev);
    return rc;
}

/* a fast commit after the last full one?  (Linux with -O fast_commit) */
static int fc_waiting(struct e4_fs *fs, uint32_t seq)
{
    struct e4_cache *xc = fs->xc;
    if (!(xc->jinc & JI_FC) && !(fs->compat & EC_FAST_COMMIT)) return 0;
    uint8_t *b = kmalloc(fs->bs);
    int r = b && !jrd(fs, xc->jlast, b) && get_le16(b) == 9 && get_le32(b + 8) == seq;
    kmfree(b);
    return r;
}

/* the journal: found, what a crash left in it replayed, and (writable) started.  A journal we cannot write to makes the
 * mount read-only; <0: what the disk holds cannot be used */
int ec_journal(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    int rec = (fs->incompat & EI_RECOVER) != 0, rc;
    const char *no = 0;
    uint32_t ji = get_le32(fs->sb + 0xE0);
    if (!(fs->compat & EC_HAS_JOURNAL)) no = "it has no journal";
    else if (!ji || get_le32(fs->sb + 0xE4)) no = "its journal is on another drive";
    if (no) {
        if (rec) { klog(KLOG_WARN, "ext4: %s: it was not unmounted and %s; run e2fsck on it", fs->dev->name, no); return -EINVAL; }
        if (!fs->rdonly) klog(KLOG_NOTICE, "ext4: %s: %s: mounted read-only", fs->dev->name, no);
        fs->rdonly = 1;
        return 0;
    }
    struct e4_ino *ip;
    if ((rc = e4_iget(fs, ji, &ip)) || (rc = e4_iload(fs, ip))) { klog(KLOG_WARN, "ext4: %s: its journal cannot be read", fs->dev->name); return rc; }
    xc->jr = kmalloc((ip->nex + 1) * sizeof *xc->jr);
    xc->jsb = kmalloc(1024);
    if (!xc->jr || !xc->jsb) return -ENOMEM;
    for (uint32_t i = 0; i < ip->nex; i++) { xc->jr[i].lb = ip->ex[i].lb; xc->jr[i].len = ip->ex[i].len; xc->jr[i].pb = ip->ex[i].pb; }
    xc->njr = ip->nex;
    if (!jmap(xc, 0) || (rc = blk_read(fs->dev, jmap(xc, 0) * fs->spb, 2, xc->jsb))) return rc ? rc : -EIO;
    uint8_t *s = xc->jsb;
    uint32_t type = get_be32(s + 4), start = get_be32(s + 0x1C), seq = get_be32(s + 0x18), maxlen = get_be32(s + 0x10);
    if (get_be32(s) != J_MAGIC || (type != JB_SB1 && type != JB_SB2) || get_be32(s + 0x0C) != fs->bs) {
        klog(KLOG_WARN, "ext4: %s: its journal has no valid super block", fs->dev->name);
        return -EINVAL;
    }
    if (type == JB_SB2) xc->jinc = get_be32(s + 0x28);
    if (xc->jinc & ~JI_KNOWN) { klog(KLOG_WARN, "ext4: %s: its journal has features this driver does not know (%x)", fs->dev->name, xc->jinc & ~JI_KNOWN); return -EINVAL; }
    if (jcsum(xc)) {
        uint32_t c = get_be32(s + 0xFC);
        put_be32(s + 0xFC, 0);
        if (c != e4_crc(~0u, s, 1024)) { klog(KLOG_WARN, "ext4: %s: its journal's super block is damaged", fs->dev->name); return -EINVAL; }
    }
    xc->jseed = e4_crc(~0u, s + 0x30, 16);
    uint32_t nfc = xc->jinc & JI_FC ? (get_be32(s + 0x54) ? get_be32(s + 0x54) : 256) : 0;
    xc->jfirst = get_be32(s + 0x14);
    if (maxlen <= nfc + 64 || !xc->jfirst || xc->jfirst >= maxlen - nfc || !jmap(xc, maxlen - 1) || (start && (start < xc->jfirst || start >= maxlen - nfc))) {
        klog(KLOG_WARN, "ext4: %s: its journal's super block makes no sense", fs->dev->name);
        return -EINVAL;
    }
    xc->jlast = maxlen - nfc;
    xc->tagsz = xc->jinc & JI_CSUM3 ? 16 : (xc->jinc & JI_64BIT ? 12 : 8) + (xc->jinc & JI_CSUM2 ? 2 : 0);
    uint32_t next = seq + 1;
    if (start) {
        if (!rec && e4_hidden(fs)) klog(KLOG_INFO, "ext4: %s: the journal holds what the last start left (it holds DeviOS's image file: never marked); replayed", fs->dev->name);
        else if (!rec) klog(KLOG_WARN, "ext4: %s: the journal holds data although the file system says it is clean; replayed", fs->dev->name);
        struct jent *v; uint32_t nv, nt, end;
        if ((xc->jinc & JI_FC) && !j_scan(fs, start, seq, &v, &nv, &end, &nt)) {
            kmfree(v);
            if (fc_waiting(fs, end)) {
                klog(KLOG_WARN, "ext4: %s: the changes of its last seconds are in Linux's fast commit form and not shown%s; start Linux once to get them in", fs->dev->name,
                     fs->rdonly ? "" : ": mounted read-only");
                fs->rdonly = 1;
            }
        }
        if ((rc = replay(fs, start, seq, &next))) {
            klog(KLOG_WARN, "ext4: %s: its journal could not be replayed: %s", fs->dev->name, kstrerror(rc));
            return rc;
        }
    }
    if (fs->rdonly) return 0;
    if (type != JB_SB2) {
        klog(KLOG_NOTICE, "ext4: %s: its journal is of the oldest form: mounted read-only", fs->dev->name);
        if (start && ((rc = jsb_write(fs, 0, next)) || (rc = blk_flush(fs->dev)))) return rc;
        fs->rdonly = 1;
        return 0;
    }
    if (xc->jlast - xc->jfirst < 256) { klog(KLOG_NOTICE, "ext4: %s: its journal is too small: mounted read-only", fs->dev->name); fs->rdonly = 1; }
    /* empty, and in the form Linux gives it for this file system */
    xc->seq = next;
    xc->jinc |= JI_REVOKE;
    xc->jinc &= ~(JI_CSUM2 | JI_CSUM3 | JI_ASYNC);
    if (fs->incompat & EI_64BIT) xc->jinc |= JI_64BIT;
    if (fs->csum) xc->jinc |= JI_CSUM3;
    put_be32(s + 0x24, get_be32(s + 0x24) & ~1u);                /* the old checksum form */
    s[0x50] = fs->csum ? 4 : 0;
    xc->tagsz = xc->jinc & JI_CSUM3 ? 16 : (xc->jinc & JI_64BIT ? 12 : 8);
    if ((rc = jsb_write(fs, 0, xc->seq)) || (rc = blk_flush(fs->dev))) return rc;
    if (fs->rdonly) return 0;
    xc->jhead = xc->jfirst;
    xc->jused = 0;
    return 0;
}

/* the super block says "not unmounted" (on) or "clean" (off), straight to the disk */
static int sb_recover(struct e4_fs *fs, int on)
{
    struct e4_page *p;
    uint64_t blk = 1024 >> fs->blog;
    int rc = bc_get(fs, blk, &p);
    if (rc) return rc;
    uint8_t *s = p->d + (fs->bs > 1024 ? 1024 : 0);
    uint32_t inc = get_le32(s + SB_INCOMPAT);
    int mark = on && !e4_hidden(fs);                              /* never on the ext4 that holds the image file */
    put_le32(s + SB_INCOMPAT, mark ? inc | EI_RECOVER : inc & ~EI_RECOVER);
    if (on) {
        put_le32(s + 0x2C, (uint32_t)clock_time());
        put_le16(s + 0x34, (uint16_t)(get_le16(s + 0x34) + 1));
    }
    put_le32(s + 0x30, (uint32_t)clock_time());
    e4_sbcsum(fs, s);
    fs->incompat = get_le32(s + SB_INCOMPAT);
    rc = blk_write(fs->dev, blk * fs->spb, fs->spb, p->d);
    return rc ? rc : blk_flush(fs->dev);
}
static int ec_task(void);
int ec_start(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    int rc = sb_recover(fs, 1);
    if (!rc) rc = jsb_write(fs, xc->jhead, xc->seq);
    if (!rc) rc = blk_flush(fs->dev);
    if (rc) return rc;
    xc->jon = 1;
    return 0;
}

/* ------------------------------------------------------ mount / unmount */
int ec_open(struct e4_fs *fs)
{
    struct e4_cache *xc = kzalloc(sizeof *xc);
    if (!xc) return -ENOMEM;
    xc->fs = fs;
    uint64_t mb = mem_arena_free() >> 20;
    uint64_t lim = mb / 16 < 256 ? mb / 16 : 256;
    if (lim < 16) lim = 16;
    uint64_t big = (uint64_t)kcmdline_int("ext4.cache_mb", (long)(mb / 8 < 2048 ? mb / 8 : 2048));
    if (big < 16) big = 16;
    if (big < lim) lim = big;
    xc->hmask = 16383;
    while (xc->hmask < big * 64) xc->hmask = xc->hmask * 2 + 1;
    xc->hash = kzalloc((xc->hmask + 1) * sizeof *xc->hash);
    xc->stage = kmalloc(1u << 20);
    if (!xc->hash || !xc->stage) { kmfree(xc->hash); kmfree(xc->stage); kmfree(xc); return -ENOMEM; }
    for (int i = 0; i < NLIST; i++) xc->head[i].next = xc->head[i].prev = &xc->head[i];
    xc->base = (uint32_t)(lim * 256);
    xc->max = (uint32_t)(big * 256);
    xc->pmfree = big > lim ? kmalloc(PMFREE * sizeof *xc->pmfree) : 0;
    if (!xc->pmfree) xc->max = xc->base;
    xc->near = 32;
    xc->lim_pg = fs->blocks;
    xc->maxchunks = (uint32_t)(lim + lim / 2 + 16);     /* pages + checkpoint copies */
    xc->ckmax = (uint32_t)(lim * 128 < 8192 ? lim * 128 : 8192);
    fs->xc = xc;
    return 0;
}
/* the mount is there: the daemon looks after it (a read-only one too: it gives RAM back) */
void ec_live(struct e4_fs *fs)
{
    for (int i = 0; i < 8; i++) if (!jfs[i]) { jfs[i] = fs; e4_said[i] = 0; break; }      /* e4_said */
    if (!e4d_up && ec_task() >= 0) e4d_up = 1;
    klog(KLOG_INFO, "ext4: %s: cache up to %llu MiB, %s", fs->dev->name, (unsigned long long)(fs->xc->max >> 8),
         fs->xc->jon ? "written through the journal" : "read-only");
}

static int no_readers(void *a) { return !((struct e4_fs *)a)->nrd; }
int ec_quiet(struct e4_fs *fs)
{
    if (fs->xc && fs->xc->committing && task_in_main()) return -EBUSY;    /* the main loop cannot wait for its end */
    while (fs->nrd) {
        if (task_in_main()) return -EBUSY;
        if (task_io_wait(no_readers, fs, 0)) task_yield();
    }
    return 0;
}

void ec_free(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    if (!xc) return;
    for (int i = 0; i < 8; i++) if (jfs[i] == fs) jfs[i] = 0;
    for (uint32_t i = 0; i <= xc->hmask; i++)
        for (struct e4_page *p = xc->hash[i], *nx; p; p = nx) {
            nx = p->hnext;
            if (p->flags & EP_PM) pm_free((uint64_t)(uintptr_t)p->d);
            kmfree(p);
        }
    while (xc->npmfree) pm_free(xc->pmfree[--xc->npmfree]);
    kmfree(xc->pmfree);
    for (struct e4_page *p = xc->freepg, *nx; p; p = nx) { nx = p->next; kmfree(p); }
    for (uint32_t i = 0; i < xc->nchunks; i++) kmfree(xc->chunks[i]);
    kmfree(xc->chunks); kmfree(xc->bufs); kmfree(xc->hash); kmfree(xc->stage);
    kmfree(xc->rev); kmfree(xc->ckv); kmfree(xc->pf.v); kmfree(xc->bz.v); kmfree(xc->jr); kmfree(xc->jsb);
    kmfree(xc);
    fs->xc = 0;
}
void ec_close(struct e4_fs *fs)
{
    struct e4_cache *xc = fs->xc;
    if (!xc) return;
    if (xc->jon && !fs->dead) {
        int rc = 0;
        for (int i = 0; i < 4 && !rc && (!i || xc->cnt[ES_META] || xc->cnt[ES_DATA] || xc->nckv || fs->ndi || fs->ndg || xc->pf.n); i++)
            rc = commit_retry(fs, 1, 1, 1);
        if (!task_in_main()) wait_no_commit(xc);
        if (!rc) rc = jsb_write(fs, 0, xc->seq);
        if (!rc) rc = blk_flush(fs->dev);
        if (!rc) rc = sb_recover(fs, 0);
        if (rc) klog(KLOG_ERR, "ext4: %s: not cleanly unmounted (%s); the journal has it", fs->dev->name, kstrerror(rc));
        else klog(KLOG_INFO, "ext4: %s: %llu commits, %llu checkpoints, %llu blocks journaled", fs->dev->name,
                  (unsigned long long)xc->commits, (unsigned long long)xc->ckpts, (unsigned long long)xc->jblocks);
    }
    ec_free(fs);
}

/* the VFS holds all writing back (vfs_freeze_all: the shutdown; Recovery, which lets e2fsck look at the drive it runs
 * from): the drive is left as an unmount leaves it.  on 0: writing goes on */
int ec_frozen(struct e4_fs *fs, int on)
{
    struct e4_cache *xc = fs->xc;
    int rc = 0;
    if (!xc || !xc->jon || fs->dead) return 0;
    if (on) {
        for (int i = 0; i < 4 && !rc && (!i || xc->cnt[ES_META] || xc->cnt[ES_DATA] || xc->nckv || fs->ndi || fs->ndg || xc->pf.n); i++)
            rc = commit_retry(fs, 1, 1, 1);
        if (!task_in_main()) wait_no_commit(xc);
    }
    if (!rc) rc = jsb_write(fs, on ? 0 : xc->jhead, xc->seq);
    if (!rc) rc = blk_flush(fs->dev);
    if (!rc) rc = sb_recover(fs, !on);
    if (rc) klog(KLOG_ERR, "ext4: %s: not left clean (%s); the journal has it", fs->dev->name, kstrerror(rc));
    return rc;
}

/* the updater's check after disk trouble (devupd.c): what was written to its place since the mount and is still in the
 * cache against what the disk returns now */
int e4_check_disk(uint32_t *checked, char *why, size_t cap)
{
    int bad = 0;
    *checked = 0;
    uint8_t *b = kmalloc(4096);
    if (!b) return -ENOMEM;
    for (int k = 0; k < 8; k++) {
        struct e4_fs *fs = jfs[k];
        if (!fs || fs->rdonly || !fs->xc) continue;
        struct e4_cache *xc = fs->xc;
        for (uint32_t h = 0; h <= xc->hmask && jfs[k] == fs && *checked < 65536; h++) {
            e4_oplock(fs);
            for (struct e4_page *p = xc->hash[h]; p; p = p->hnext) {
                if (!(p->flags & EP_OUT) || p->ck || (p->state != ES_CLEAN && p->state != ES_COLD)) continue;
                int rc = 0, same = 0;
                for (int t = 0; t < 3 && !same; t++) { rc = blk_read(fs->dev, p->pg * fs->spb, fs->spb, b); same = !rc && !memcmp(b, p->d, fs->bs); }
                (*checked)++;
                if (same) continue;
                if (!bad++) ksnprintf(why, cap, "%s: block %llu %s", fs->dev->name, (unsigned long long)p->pg,
                                      rc ? "cannot be read" : "is not on the disk as written");
                klog(KLOG_ERR, "ext4: check: %s: block %llu %s", fs->dev->name, (unsigned long long)p->pg,
                     rc ? kstrerror(rc) : "differs from what was written");
            }
            e4_opunlock(fs);
        }
    }
    kmfree(b);
    return bad;
}
