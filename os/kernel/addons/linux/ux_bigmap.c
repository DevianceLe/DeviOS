/* ux_bigmap.c -- files larger than 1 GiB, mapped: page by page, from pages that all programs share, as linux.c's file
 * page cache does for smaller ones (struct fcache).  Before, mmap copied such a file whole into memory: 25 GB of a language
 * model did not fit.  Read-only and private mappings of files that are open for reading only; a program behind the fence
 * keeps the copy.
 *
 * WHAT IS HELD.  For every 2 MiB of the file one table of 512 frames (a "leaf", itself a frame), made when its first page is
 * read and given back with its last.  So a file costs what is in memory of it, and 200 KiB for each 25 GiB of its length.
 *
 * READING.  A page that is not there is read on CPU 0 by the task of the program that wants it, with its neighbours: 256 KiB,
 * and 1 MiB where the page before was read too; the file system reads on by itself and
 * copies straight into a row of new frames, without a buffer between.  What is read is put into the program's page table
 * at once, so a stretch costs one fault and not 256.  Two threads that want the same piece: one reads, the other
 * waits for it (bigio).
 *
 * GIVING BACK.  The core's search (vm_drop_file) starts at the beginning of a mapping each time and sees 1 GiB at most; it
 * does not touch these files (their ops are not vm_vfile_clean).  Here a hand goes round the file and goes on where it
 * stopped: a page that a program used since the last round stays, the others leave the page tables and their frames
 * go back.  It runs when memory is short (fc_trim) and before every read once less than an eighth of the memory is free.
 *
 * SAID BEFORE.  madvise(WILLNEED): big_advise.
 *
 * LOCKS.  Leaves come, go and change on CPU 0 only, under b->lock; other CPUs read them in big_page.  mm->lock comes before
 * b->lock.  Nobody holds either while something is read. */
#include "blk.h"
#define BIG_MAX_PAGES (1ull << 28)             /* 1 TiB */
#define BIG_STEP 64
#define BIG_RUN  256
#define BIG_YOUNG_MS 2000                      /* a leaf that was just read into is passed over at first */
struct uproc *ux_first(void);                  /* uxcore.c: every program (next_all) */
uint64_t vm_pte_bits(uint32_t prot);           /* vm.c */
struct bigleaf { uint64_t pa; uint32_t have, ms; };        /* the frame with 512 frame addresses, how many are there, when last read into */
struct bigmap {
    struct vfile vf;                           /* first: vm.c sees a struct vfile */
    int refs;                                  /* mappings and who opens or reads it (atomic) */
    kspinlock lock;
    struct bigmap *next;
    struct pfile *pf;                          /* keeps the file open */
    uint32_t dev;
    int stale;                                 /* the file changed: no new mappings */
    uint64_t ino, size, npages, nleaf, have;
    int64_t mtime;
    uint64_t idle_ms;                          /* when refs went to 0 */
    uint64_t hand;                             /* the leaf where giving back goes on */
    struct bigleaf *leaf;
};
static struct bigmap *big_list, *big_dying;
static struct { struct bigmap *b; uint64_t from, to; } bigio[32];          /* what is being read now */
static struct waitq big_wq;
static struct { uint64_t reads, pages, us, waits, back, unmapped, rounds, around, again; } bigst;

static struct { uint64_t asked, there, queued, lost, raw; } bigst2;       /* madvise(WILLNEED) */

static struct bigmap *big_of(struct vfile *v)
{
    struct bigmap *b = big_list;
    while (b && &b->vf != v) b = b->next;
    return b;
}
static void big_get(struct vfile *v) { __atomic_add_fetch(&((struct bigmap *)v)->refs, 1, __ATOMIC_SEQ_CST); }
static void big_put(struct vfile *v)
{
    struct bigmap *b = (struct bigmap *)v;
    if (__atomic_sub_fetch(&b->refs, 1, __ATOMIC_SEQ_CST) == 0) b->idle_ms = clock_ms();    /* big_reap frees it */
}
static uint64_t big_page(struct vfile *v, uint64_t idx, uint64_t *spare, int *nspare)
{
    (void)spare; (void)nspare;
    struct bigmap *b = (struct bigmap *)v;
    if (idx >= b->npages) return VFILE_EOF;
    kspin_lock(&b->lock);
    uint64_t *lf = (uint64_t *)(uintptr_t)b->leaf[idx >> 9].pa, pa = lf ? lf[idx & 511] : 0;
    if (pa) pm_get(pa);
    kspin_unlock(&b->lock);
    return pa ? pa : VFILE_IO;
}
static const struct vfile_ops big_vops = { big_page, big_get, big_put };

/* CPU 0 */
static uint64_t big_has(const struct bigmap *b, uint64_t idx)
{
    const uint64_t *lf = (const uint64_t *)(uintptr_t)b->leaf[idx >> 9].pa;
    return lf ? lf[idx & 511] : 0;
}

/* ------------------------------------------------------------ giving back (CPU 0, never sleeps) */
/* leaf l leaves the page tables of all programs, but for the pages used since the last time; those only lose the mark.  A
 * page that a program wrote to is its own copy by now (another frame) and stays */
static void big_unmap(struct bigmap *b, uint64_t l)
{
    const uint64_t *lf = (const uint64_t *)(uintptr_t)b->leaf[l].pa;
    for (struct uproc *up = ux_first(); up; up = up->next_all) {
        struct mm *mm = up->mm;
        if (!mm || !up->p || mm->users <= 0) continue;
        int touched = 0;
        kspin_lock(&mm->lock);
        for (struct vma *v = mm->vmas; v; v = v->next) {
            if (v->file != &b->vf) continue;
            uint64_t i = l << 9, e = i + 512, vend = v->pgoff + ((v->end - v->start) >> 12), *pte = 0;
            if (i < v->pgoff) i = v->pgoff;
            if (e > vend) e = vend;
            for (uint64_t a = v->start + ((i - v->pgoff) << 12); i < e; i++, a += PAGE_SIZE, pte += pte != 0) {
                if (!pte || !(a & 0x1FFFFF)) pte = pte_walk(mm, a, 0);
                if (!pte) {                                                 /* no table: the next 2 MiB */
                    uint64_t skip = 511 - ((a >> 12) & 511);
                    i += skip;
                    a += skip << 12;
                    continue;
                }
                uint64_t x = *pte;
                if (!(x & PTE_P) || (x & PTE_ADDR) != lf[i & 511] || (x & (PTE_RW | PTE_D))) continue;
                if (x & PTE_A) { __atomic_and_fetch(pte, ~PTE_A, __ATOMIC_SEQ_CST); continue; }
                *pte = 0;
                if (mm->rss) mm->rss--;
                pm_free(x & PTE_ADDR);                                      /* the table's reference; ours is still there */
                touched = 1;
                bigst.unmapped++;
            }
        }
        if (touched) tlb_shootdown(mm);
        kspin_unlock(&mm->lock);
    }
}
/* the frames of leaf l that nobody but us holds */
static uint64_t big_free(struct bigmap *b, uint64_t l)
{
    struct bigleaf *t = &b->leaf[l];
    uint64_t n = 0;
    kspin_lock(&b->lock);
    uint64_t *lf = (uint64_t *)(uintptr_t)t->pa;
    for (int i = 0; lf && t->have && i < 512; i++) {
        if (!lf[i] || pm_frame(lf[i])->ref != 1) continue;
        pm_free(lf[i]);
        lf[i] = 0;
        t->have--;
        b->have--;
        n++;
    }
    if (lf && !t->have) { pm_free(t->pa); t->pa = 0; }
    kspin_unlock(&b->lock);
    return n;
}
static uint64_t big_take(struct bigmap *b, uint64_t want)
{
    uint64_t n = 0;
    uint32_t now = (uint32_t)clock_ms();
    /* four rounds at most: young ones pass twice; in the second pair of rounds every page has lost its mark in the first */
    for (uint64_t k = 0; k < b->nleaf * 4 && n < want && b->have; k++) {
        uint64_t l = b->hand;
        if ((b->hand = l + 1) >= b->nleaf) { b->hand = 0; bigst.rounds++; }
        if (!b->leaf[l].pa || (k < b->nleaf * 2 && now - b->leaf[l].ms < BIG_YOUNG_MS)) continue;
        big_unmap(b, l);
        n += big_free(b, l);
    }
    bigst.back += n;
    return n;
}
/* up to want frames (a little more: whole leaves) go back; *held: how many stay */
static uint64_t big_trim(uint64_t want, uint64_t *held)
{
    uint64_t n = 0;
    for (int used = 0; used < 2; used++)                        /* files that nobody has mapped first */
        for (struct bigmap *b = big_list; b && n < want; b = b->next)
            if ((__atomic_load_n(&b->refs, __ATOMIC_SEQ_CST) > 0) == used) n += big_take(b, want - n);
    for (struct bigmap *b = big_list; held && b; b = b->next) *held += b->have;
    return n;
}
/* room for n frames and an eighth of the memory besides: what the drivers and other programs ask for next is there at once */
static void big_room(uint64_t n)
{
    uint64_t tot, fr, used, lim = pm_limit_pages();
    pm_stats(&tot, &fr, &used);
    if (lim > tot) fr += lim - tot;
    if (fr < lim / 8 + n) big_trim(lim / 8 + n - fr, 0);
}

/* ------------------------------------------------------------ reading (CPU 0, a task) */
/* what was read goes into the page table of the program that wants it, as far as the same table reaches; unmarked, so what it
 * does not use goes first.  The page itself comes by the fault that waits for us */
static void big_around(struct bigmap *b, uint64_t idx, uint64_t from, uint64_t to)
{
    struct uthread *t = ux_cur();
    struct mm *mm = t && t->up ? t->up->mm : 0;
    if (!mm) return;
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) {
        uint64_t vend = v->pgoff + ((v->end - v->start) >> 12);
        if (v->file != &b->vf || idx < v->pgoff || idx >= vend || !(v->prot & PROT_READ)) continue;
        uint64_t va = v->start + ((idx - v->pgoff) << 12), k = (va >> 12) & 511, *pte = pte_walk(mm, va, 0);
        if (!pte) break;                                        /* another program's fault, or a mapping that nobody touched */
        if (from < v->pgoff) from = v->pgoff;
        if (from + k < idx) from = idx - k;
        if (to > vend) to = vend;
        if (to > idx + 512 - k) to = idx + 512 - k;
        uint64_t bits = vm_pte_bits(v->prot) & ~PTE_RW;         /* private: a copy on the first write */
        for (uint64_t i = from; i < to; i++) {
            uint64_t *e = pte + (int64_t)(i - idx), pa = big_has(b, i);
            if (*e || !pa) continue;
            pm_get(pa);
            *e = pa | bits;
            mm->rss++;
            bigst.around++;
        }
        break;
    }
    kspin_unlock(&mm->lock);
}

/* Straight from the drive into the frames, past the file system's cache and its lock: several reads at once.  Only where
 * nobody can write to the file: its file system is mounted read-only.  Whole pages; -1: ask the file system */
static struct { blk_dev *dev; uint64_t ms; int ok; } bigraw;             /* the last look at the mounts */
static int big_raw(struct bigmap *b, vfs_file *f, uint64_t from, uint64_t n, uint8_t *to)
{
    if ((from + n) * PAGE_SIZE > b->size) return -1;
    for (uint64_t at = 0, len = n * PAGE_SIZE, c; at < len; at += c) {
        blk_dev *d = 0;
        uint64_t lba = 0, run = 0;
        if (vfs_bmap(f, from * PAGE_SIZE + at, &d, &lba, &run) || !d || run < PAGE_SIZE) return -1;
        if (bigraw.dev != d || clock_ms() - bigraw.ms > 1000) {
            struct vfs_mountinfo *m = kmalloc(16 * sizeof *m);
            int ok = 0;
            for (int i = 0, k = m ? vfs_mounts(m, 16) : 0; i < k; i++)
                if (!strncmp(m[i].source, "/dev/", 5) && !strcmp(m[i].source + 5, d->name)) ok = (m[i].flags & VFS_MNT_RDONLY) != 0;
            kmfree(m);
            bigraw.dev = d;
            bigraw.ms = clock_ms();
            bigraw.ok = ok;
        }
        if (!bigraw.ok) return -1;
        c = run & ~(uint64_t)(PAGE_SIZE - 1);
        if (c > len - at) c = len - at;
        if (blk_read(d, lba, (uint32_t)(c / 512), to + at)) return -1;
    }
    return 0;
}

static int big_load(struct bigmap *b, uint64_t idx, uint64_t from, uint64_t to, int slot, int raw);
/* vm.c's vm_vfile_fill for these files: page idx is wanted and not there.  0: look again */
static int big_fill(struct bigmap *b, uint64_t idx)
{
    if (idx >= b->npages) return 0;
    uint64_t t0 = clock_ms(), from, to;
    int slot = -1;
    for (;;) {
        if (big_has(b, idx)) { big_around(b, idx, idx & ~(uint64_t)(BIG_RUN - 1), (idx | (BIG_RUN - 1)) + 1); return 0; }
        from = idx & ~(uint64_t)(BIG_STEP - 1);
        to = from + BIG_STEP;
        if (from && big_has(b, from - 1)) to = (from | (BIG_RUN - 1)) + 1;
        if (to > b->npages) to = b->npages;
        slot = -1;
        int busy = 0;
        for (int i = 0; i < 32; i++) {
            if (!bigio[i].b) { if (slot < 0) slot = i; continue; }
            if (bigio[i].b != b || bigio[i].from >= to || bigio[i].to <= from) continue;
            if (idx >= bigio[i].from && idx < bigio[i].to) busy = 1;
            else if (bigio[i].from > idx) to = bigio[i].from;
            else from = bigio[i].to;
        }
        /* somebody reads it already.  After 2 s, and on the main loop, we read it ourselves: who comes second finds it there */
        if (!busy || task_in_main() || clock_ms() - t0 > 2000) break;
        bigst.waits++;
        waitq_wait_ms(&big_wq, 100);
    }
    while (from < idx && big_has(b, from)) from++;
    while (to > idx + 1 && big_has(b, to - 1)) to--;
    return big_load(b, idx, from, to, slot, 0);
}
/* pages from to to-1, all of one leaf, with idx among them: read, kept and shown to the program that waits.  slot: a free
 * place in bigio, -1 none */
static int big_load(struct bigmap *b, uint64_t idx, uint64_t from, uint64_t to, int slot, int raw)
{
    uint64_t n = to - from, l = from >> 9;
    vfs_file *f = proc_pfile_vfs(b->pf);
    if (!f) return -EIO;
    if (slot >= 0) { bigio[slot].b = b; bigio[slot].from = from; bigio[slot].to = to; }

    /* nothing below but big_room, pm_alloc and the read gives the CPU away or changes a leaf */
    int rc = 0;
    uint64_t us = clock_us(), left = 0;
    big_room(n + 1);
    uint64_t row = pm_alloc_contig(n);                          /* n frames in a row, zeroed, each of them on its own */
    if (!row) {                                                 /* only scattered ones: just the page */
        from = idx;
        n = 1;
        if (!(row = pm_alloc(0, 1))) rc = -ENOMEM;
    }
    uint64_t need = n * PAGE_SIZE, got = 0;
    if (from * PAGE_SIZE + need > b->size) need = b->size - from * PAGE_SIZE;                  /* zeros after the file's end */
    if (raw && !rc && need == n * PAGE_SIZE && !big_raw(b, f, from, n, (uint8_t *)(uintptr_t)row)) { got = need; bigst2.raw++; }
    while (!rc && got < need) {
        ssize_t r = vfs_pread(f, (void *)(uintptr_t)(row + got), (size_t)(need - got), from * PAGE_SIZE + got);
        if (r <= 0) { rc = r ? (int)r : -EIO; break; }
        got += (uint64_t)r;
    }
    if (got && !fence_vouch(&b->vf)) { got = 0; rc = -EIO; }    /* a fenced program has it mapped, and another file has its place by now */
    if (rc && got / PAGE_SIZE > idx - from) { left = n - got / PAGE_SIZE; rc = 0; }           /* what is wanted came before the error */
    uint64_t table = rc || b->leaf[l].pa ? 0 : pm_alloc(0, 1);
    kspin_lock(&b->lock);
    struct bigleaf *t = &b->leaf[l];
    if (!rc && !t->pa) { t->pa = table; table = 0; }
    uint64_t *lf = (uint64_t *)(uintptr_t)t->pa;
    if (!rc && !lf) rc = -ENOMEM;
    for (uint64_t i = 0; row && i < n; i++) {
        uint64_t pa = row + i * PAGE_SIZE;
        if (rc || i >= n - left || lf[(from + i) & 511]) { pm_free(pa); bigst.again += !rc; continue; }
        lf[(from + i) & 511] = pa;
        t->have++;
        b->have++;
    }
    t->ms = (uint32_t)clock_ms();
    kspin_unlock(&b->lock);
    if (table) pm_free(table);
    if (slot >= 0) bigio[slot].b = 0;
    waitq_wake_all(&big_wq);
    bigst.reads++;
    bigst.pages += rc ? 0 : n - left;
    bigst.us += clock_us() - us;
    if (!rc) big_around(b, idx, from, from + n - left);
    return rc;
}

/* ------------------------------------------------------------ pages a program says it will need */
/* madvise(WILLNEED), for each token of the language model 16 places of a page or two all over the file: without it each was a
 * fault of its own, one after the other, with 256 KiB to 1 MiB around it that nobody wanted (2 ms each).  Now exactly those
 * pages are read by a few tasks of our own, side by side, while the program goes on.  The tasks end after BIG_REST_MS without
 * work, so an old version of this add-on has none left soon after it was replaced. */
#define BIG_ASK     64                          /* pages in one request at most */
#define BIG_TASKS   8
#define BIG_REST_MS 3000
static struct { struct bigmap *b; uint64_t from; uint32_t n; } bigq[256];
static uint32_t bigq_r, bigq_w;                 /* the kernel's lock */
static int big_tasks, big_resting;
static struct waitq bigq_wq;
static void big_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (bigq_r == bigq_w) {
            big_resting++;
            int r = waitq_wait_ms(&bigq_wq, BIG_REST_MS);
            big_resting--;
            if (r && bigq_r == bigq_w) break;
            continue;
        }
        struct bigmap *b = bigq[bigq_r & 255].b;
        uint64_t from = bigq[bigq_r & 255].from, to = from + bigq[bigq_r & 255].n;
        bigq_r++;
        while (from < to && big_has(b, from)) from++;
        while (to > from && big_has(b, to - 1)) to--;
        int slot = -1;
        for (int i = 0; i < 32 && from < to; i++) {
            if (!bigio[i].b) { if (slot < 0) slot = i; }
            else if (bigio[i].b == b && bigio[i].from < to && bigio[i].to > from) to = from;        /* it is on its way */
        }
        if (from < to && slot >= 0) (void)big_load(b, from, from, to, slot, 1);
        big_put(&b->vf);
    }
    big_tasks--;
}
/* ap: the program's CPU, without the kernel's lock: 0 when all of it is there, else NEED */
static long big_advise(struct uthread *t, uint64_t a, uint64_t len, int ap)
{
    struct mm *mm = t->up->mm;
    struct bigmap *b = 0;
    uint64_t from = 0, to = 0;
    int missing = 0;
    if (!len || len > (4u << 20)) return 0;
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (a < v->start || a >= v->end) continue;
        if (!v->file || v->file->ops != &big_vops || !(v->prot & PROT_READ)) break;
        b = (struct bigmap *)v->file;
        uint64_t end = a + len < v->end ? a + len : v->end;
        from = v->pgoff + ((a - v->start) >> 12);
        to = v->pgoff + ((end - v->start + PAGE_SIZE - 1) >> 12);
        if (to > b->npages) to = b->npages;
        kspin_lock(&b->lock);
        for (uint64_t i = from; i < to && !missing; i++) missing = !big_has(b, i);
        kspin_unlock(&b->lock);
        if (missing && !ap) big_get(&b->vf);
        break;
    }
    kspin_unlock(&mm->lock);
    if (ap) { if (b) { bigst2.asked++; bigst2.there += !missing; } return missing ? NEED : 0; }
    if (!missing) return 0;
    int n = 0;
    while (from < to) {
        if (big_has(b, from)) { from++; continue; }
        uint64_t e = from + 1;
        while (e < to && (e & 511) && e - from < BIG_ASK && !big_has(b, e)) e++;
        if (bigq_w - bigq_r >= 256) { bigst2.lost++; break; }               /* only advice: the fault reads it */
        big_get(&b->vf);
        bigq[bigq_w & 255].b = b;
        bigq[bigq_w & 255].from = from;
        bigq[bigq_w & 255].n = (uint32_t)(e - from);
        bigq_w++;
        bigst2.queued++;
        n++;
        from = e;
    }
    big_put(&b->vf);
    if (n && big_resting) waitq_wake_all(&bigq_wq);
    if (n && !big_resting && big_tasks < BIG_TASKS && task_spawn("bigread", big_task, 0, 0) >= 0) big_tasks++;
    return 0;
}

/* ------------------------------------------------------------ files */
/* fd's file with one reference, or 0: not a plain file, or not one for here */
static struct vfile *big_open(int fd, vfs_file *f)
{
    struct vfs_stat st;
    if (vfs_fstat(f, &st) || !S_ISREG(st.mode)) return 0;
    uint64_t np = (st.size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np <= FC_MAX_PAGES || np > BIG_MAX_PAGES) return 0;
    for (struct bigmap *b = big_list; b; b = b->next) {
        if (b->stale || b->dev != st.dev || b->ino != st.ino) continue;
        if (b->size != st.size || b->mtime != st.mtime) { b->stale = 1; continue; }
        if (!fence_shares(&b->vf)) continue;
        big_get(&b->vf);
        if (!fence_vouch(&b->vf)) { b->stale = 1; big_put(&b->vf); continue; }
        return &b->vf;
    }
    struct bigmap *b = kzalloc(sizeof *b);
    if (!b) return 0;
    b->nleaf = (np + 511) >> 9;
    b->leaf = kzalloc((size_t)b->nleaf * sizeof *b->leaf);
    b->pf = proc_fd_get(fd);
    if (!b->leaf || !b->pf) { if (b->pf) proc_pfile_put(b->pf); kmfree(b->leaf); kmfree(b); return 0; }
    b->vf.ops = &big_vops;
    b->refs = 1;
    b->dev = st.dev;
    b->ino = st.ino;
    b->size = st.size;
    b->mtime = st.mtime;
    b->npages = np;
    b->next = big_list;
    big_list = b;
    klog(KLOG_INFO, "linux: a file of %llu MiB is mapped, page by page", (unsigned long long)(st.size >> 20));
    return &b->vf;
}
/* our reference on each frame of leaf l goes, whoever else holds it (a driver that had it for the card) keeps it */
static void big_drop(struct bigmap *b, uint64_t l)
{
    uint64_t *lf = (uint64_t *)(uintptr_t)b->leaf[l].pa;
    for (int i = 0; i < 512; i++) if (lf[i]) pm_free(lf[i]);
    pm_free(b->leaf[l].pa);
}
/* No static variables inside functions here: linux.c's are found again by number when a new version takes over (linux_mod.c) */
static uint64_t big_next, big_at;
/* the poller: a file that nobody has mapped for FC_KEEP_MS goes, 32 MiB a turn */
static int big_reap(void)
{
    struct bigmap *b = big_dying;
    if (b) {
        for (int k = 0; k < 16 && big_at < b->nleaf; big_at++) if (b->leaf[big_at].pa) { big_drop(b, big_at); k++; }
        if (big_at < b->nleaf) return 1;
        big_dying = 0;
        fence_forget(0, &b->vf);
        kmfree(b->leaf);
        proc_pfile_put(b->pf);
        kmfree(b);
        return 1;
    }
    uint64_t now = clock_ms();
    if (now < big_next) return 0;
    big_next = now + 1000;
    for (struct bigmap **pp = &big_list; (b = *pp); pp = &b->next) {
        if (__atomic_load_n(&b->refs, __ATOMIC_SEQ_CST) || (!b->stale && now - b->idle_ms < FC_KEEP_MS)) continue;
        *pp = b->next;
        big_dying = b;
        big_at = 0;
        return 1;
    }
    return 0;
}
/* a new version of this add-on, or the same after a crash: nobody is inside, so nobody reads and nobody holds a lock */
static void big_init(void)
{
    memset(bigio, 0, sizeof bigio);
    for (struct bigmap *b = big_list; b; b = b->next) b->lock.locked = 0;
}
static int big_text(char *b, size_t cap)
{
    uint64_t files = 0, have = 0, all = 0;
    for (struct bigmap *m = big_list; m; m = m->next) { files++; have += m->have; all += m->npages; }
    int l = ksnprintf(b, cap, "bigmap ahead: asked %llu there %llu queued %llu lost %llu straight %llu tasks %d\n", (unsigned long long)bigst2.asked,
                      (unsigned long long)bigst2.there, (unsigned long long)bigst2.queued, (unsigned long long)bigst2.lost, (unsigned long long)bigst2.raw, big_tasks);
    return l + ksnprintf(b + l, cap - (size_t)l, "bigmap: files %llu MiB %llu of %llu reads %llu read_MiB %llu ms %llu waits %llu back_MiB %llu unmapped %llu rounds %llu around %llu again %llu\n",
                     (unsigned long long)files, (unsigned long long)(have >> 8), (unsigned long long)(all >> 8), (unsigned long long)bigst.reads,
                     (unsigned long long)(bigst.pages >> 8), (unsigned long long)(bigst.us / 1000), (unsigned long long)bigst.waits, (unsigned long long)(bigst.back >> 8),
                     (unsigned long long)bigst.unmapped, (unsigned long long)bigst.rounds, (unsigned long long)bigst.around, (unsigned long long)bigst.again);
}
