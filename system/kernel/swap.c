/* swap.c -- swap for program memory.  One swap area (a file such
 * as /swapfile, or a whole block device such as a QEMU scratch disk) in
 * 4 KiB slots.  Anonymous program pages that were not used lately (vm.c's
 * clock, vm_pick) are written out in batches and paged back in on a fault,
 * with up to 16 neighbouring pages read ahead.  Kernel memory is never
 * swapped.  kswapd (a CPU-0 task) keeps a few MiB of frames free once the
 * frame pool has reached the kernel's reserve; when RAM and swap are both
 * full the biggest program is ended (oom_kill, linux.c).
 *
 * Commands: swapon [-s] [PATH], swapoff PATH|-a; /proc/swaps; free and
 * /proc/meminfo show the totals.  At boot: "swap=PATH" on the command line,
 * else /swapfile if it exists.  The installer calls swap_create_file. */
#include "uproc.h"
#include "vfs.h"
#include "blk.h"
#include "proc.h"
#include "r3apps.h"
#include "debug.h"
#include "clock.h"
#include "mem.h"
#include "ui.h"

#define BATCH   64
#define RA      64              /* pages read per swap-in at most (a cluster around the fault) */
#define MM_MAX  4096            /* = vm.c */
#define LOW     1024            /* kswapd starts below this many free frames */
#define HIGH    4096            /* and stops here */

struct victim { struct mm *mm; uint64_t va, pa; };
int  vm_pick(struct victim *v, int max, int pass);
extern uint8_t vm_mm_prot[MM_MAX];
struct uproc *ux_first(void);   /* linux.c: every program (next_all) */
void vm_swapout_done(struct victim *v, uint64_t slot, int ok);
uint64_t vm_pte_bits(uint32_t prot);
void vm_set_owner(uint64_t pa, struct mm *mm, uint64_t va);
int  vm_pool_low(void);

static struct {
    char path[128];
    vfs_file *vf;
    blk_dev *bd;
    uint64_t nslots, nfree, hint;
    uint8_t *ref;
    uint8_t *bounce;            /* BATCH pages */
    uint8_t *rabuf;             /* RA pages */
    /* a swap file whose every page has disk space: its extents
     * on sw.bd (the partition), so pages go to the disk directly, not
     * through the file system (as Linux does with swap files) */
    struct swext { uint64_t slot, lba, n; } *map;
    uint32_t nmap;
} sw;
static kspinlock sw_lock = KSPINLOCK_INIT;
static volatile int sw_on;
static struct waitq io_wq, kq;
static volatile int kicked;
static int reclaiming;
static uint64_t outs, ins, drops, ra_pages, oom_kills;
static void prot_refresh(int force);

void swap_totals(uint64_t *total, uint64_t *fr)
{
    *total = sw_on ? sw.nslots - 1 : 0;
    *fr = sw_on ? sw.nfree : 0;
}

/* no swap, or under 64 MiB of it free */
int swap_exhausted(void)
{
    return !sw_on || sw.nfree < 16384;
}

void swap_free_slot(uint64_t slot)
{
    kspin_lock(&sw_lock);
    if (sw_on && slot && slot < sw.nslots && sw.ref[slot] && sw.ref[slot] != 255) {
        if (--sw.ref[slot] == 0) sw.nfree++;
    }
    kspin_unlock(&sw_lock);
}

void swap_dup_slot(uint64_t slot)
{
    kspin_lock(&sw_lock);
    if (sw_on && slot && slot < sw.nslots && sw.ref[slot] && sw.ref[slot] < 254) sw.ref[slot]++;
    else if (sw_on && slot && slot < sw.nslots && sw.ref[slot]) sw.ref[slot] = 255;   /* never freed */
    kspin_unlock(&sw_lock);
}

/* n free slots in a row if possible, else as many as there are (one at a
 * time); returns the count, slots in out[] */
static int slots_alloc(uint64_t *out, int n)
{
    int got = 0;
    kspin_lock(&sw_lock);
    if (!sw_on || !sw.nfree) { kspin_unlock(&sw_lock); return 0; }
    uint64_t run = 0, start = 0;
    for (uint64_t k = 0; k < sw.nslots && got < n; k++) {
        uint64_t s = (sw.hint + k) % sw.nslots;
        if (!s) { run = 0; continue; }
        if (sw.ref[s]) { run = 0; continue; }
        if (!run) start = s;
        run++;
        if (run == (uint64_t)n) {
            for (int i = 0; i < n; i++) { out[i] = start + (uint64_t)i; sw.ref[start + (uint64_t)i] = 1; }
            got = n;
        }
        if (k > 65536 && !got) break;
    }
    if (!got) {
        for (uint64_t k = 0; k < sw.nslots && got < n; k++) {
            uint64_t s = (sw.hint + k) % sw.nslots;
            if (s && !sw.ref[s]) { out[got++] = s; sw.ref[s] = 1; }
        }
    }
    sw.nfree -= (uint64_t)got;
    if (got) sw.hint = out[got - 1] + 1;
    kspin_unlock(&sw_lock);
    return got;
}

/* CPU 0 tasks only.  A swap file's reads and writes go one at a time: the
 * XFS driver's metadata cache hands out buffers that another task's I/O can
 * replace while this one waits for the disk (that corrupted pages). */
static volatile int io_busy;
static struct waitq io_lockq;
static int sw_io(int wr, uint64_t slot, void *buf, uint32_t pages)
{
    if (sw.map) {
        uint8_t *b = buf;
        uint32_t lo = 0, hi = sw.nmap;
        while (hi - lo > 1) { uint32_t mid = (lo + hi) / 2; if (sw.map[mid].slot <= slot) lo = mid; else hi = mid; }
        for (uint32_t i = lo; pages && i < sw.nmap; i++) {
            const struct swext *x = &sw.map[i];
            if (slot < x->slot || slot >= x->slot + x->n) return -EIO;
            uint64_t k = x->slot + x->n - slot;
            if (k > pages) k = pages;
            uint64_t lba = x->lba + (slot - x->slot) * 8;
            int r = wr ? blk_write(sw.bd, lba, (uint32_t)k * 8, b) : blk_read(sw.bd, lba, (uint32_t)k * 8, b);
            if (r) return r;
            b += k * 4096; slot += k; pages -= (uint32_t)k;
        }
        return pages ? -EIO : 0;
    }
    if (sw.bd) {
        uint64_t lba = slot * 8;
        return wr ? blk_write(sw.bd, lba, pages * 8, buf) : blk_read(sw.bd, lba, pages * 8, buf);
    }
    while (io_busy) waitq_wait_ms(&io_lockq, 20);
    io_busy = 1;
    size_t n = (size_t)pages * 4096;
    ssize_t r = wr ? vfs_pwrite(sw.vf, buf, n, slot * 4096) : vfs_pread(sw.vf, buf, n, slot * 4096);
    io_busy = 0;
    waitq_wake_all(&io_lockq);
    return r == (ssize_t)n ? 0 : -EIO;
}

void swap_wait_io(void)
{
    if (task_in_main()) return;
    waitq_wait_ms(&io_wq, 20);
}

/* CPU 0 task: write up to `want` anonymous pages out (pass 0: not the
 * foreground app's); the number freed */
static int swap_out(int want, int pass)
{
    int freed = 0;
    struct victim v[BATCH];
    uint64_t slots[BATCH];
    while (freed < want) {
        int n = want - freed > BATCH ? BATCH : want - freed;
        int ns = slots_alloc(slots, n);
        if (!ns) break;
        int nv = vm_pick(v, ns, pass);
        if (nv < ns) {
            for (int i = nv; i < ns; i++) swap_free_slot(slots[i]);
        }
        if (!nv) break;
        int contig = 1;
        for (int i = 1; i < nv; i++) if (slots[i] != slots[0] + (uint64_t)i) contig = 0;
        int rc = 0;
        if (contig) {
            for (int i = 0; i < nv; i++) memcpy(sw.bounce + (size_t)i * 4096, (void *)(uintptr_t)v[i].pa, 4096);
            rc = sw_io(1, slots[0], sw.bounce, (uint32_t)nv);
        }
        for (int i = 0; i < nv; i++) {
            int ok;
            if (contig) ok = !rc;
            else {
                memcpy(sw.bounce, (void *)(uintptr_t)v[i].pa, 4096);
                ok = !sw_io(1, slots[i], sw.bounce, 1);
            }
            vm_swapout_done(&v[i], slots[i], ok);
            if (ok) { freed++; outs++; }
        }
        waitq_wake_all(&io_wq);
        if (rc) { klog(KLOG_ERR, "swap: write error %d on %s", rc, sw.path); break; }
    }
    return freed;
}

/* CPU 0 task: free up to `want` frames; the number freed.  the
 * order is (1) clean file pages nobody used lately (the shared file cache:
 * read again from the file when needed, nothing written), (2) anonymous
 * pages of programs in the background, written to swap, then the same two
 * for the foreground app (the focused window's process and its children). */
int swap_reclaim(int want)
{
    if (task_in_main()) return 0;
    if (reclaiming) { waitq_wait_ms(&io_wq, 20); return 1; }
    reclaiming = 1;
    prot_refresh(0);
    int freed = 0;
    for (int pass = 0; pass < 2 && freed < want; pass++) {
        int d = vm_drop_file(want - freed, pass);
        drops += (uint64_t)d;
        freed += d;
        if (freed < want && sw_on) freed += swap_out(want - freed, pass);
    }
    reclaiming = 0;
    waitq_wake_all(&io_wq);
    return freed;
}

/* CPU 0 task: bring the page at va back, with its swapped neighbours in the
 * same 2 MiB whose slots neighbour its slot, before and after it (
 * swap-out gives an address range a run of slots), in one read */
/* a swap read sleeps on the disk now, so two swap-ins (two
 * threads' faults) would share sw.rabuf: one at a time from the read to the
 * copy out of it */
static struct kmutex rabuf_mx;
int swap_in(struct mm *mm, uint64_t va)
{
    uint64_t pas[RA], bk[RA / 2];
    uint64_t base_slot = 0;
    int n = 0, back = 0;
    uint64_t pa0 = pm_alloc(FR_ANON, 1);
    if (!pa0) return -ENOMEM;
    kspin_lock(&mm->lock);
    uint64_t *pte = pte_walk(mm, va, 0);
    if (!pte || (*pte & PTE_P) || !(*pte & PTE_SWAP) || (*pte & (PTE_IOIN | PTE_IOOUT))) {
        kspin_unlock(&mm->lock);
        pm_free(pa0);
        return 0;
    }
    base_slot = *pte >> 12;
    *pte = (base_slot << 12) | PTE_IOIN;
    /* before it: pages whose slots come just before */
    for (int i = 1; i < RA / 2 && (uint64_t)i < base_slot; i++) {
        uint64_t a = va - (uint64_t)i * 4096;
        if ((a >> 21) != (va >> 21)) break;
        uint64_t *q = pte_walk(mm, a, 0);
        if (!q || *q != (((base_slot - (uint64_t)i) << 12) | PTE_SWAP)) break;
        uint64_t pa = pm_alloc(FR_ANON, 0);
        if (!pa) break;
        bk[back++] = pa;
        *q = ((base_slot - (uint64_t)i) << 12) | PTE_IOIN;
    }
    for (int i = 0; i < back; i++) pas[i] = bk[back - 1 - i];
    pas[back] = pa0;
    n = back + 1;
    /* after it */
    for (int i = 1; n < RA; i++) {
        uint64_t a = va + (uint64_t)i * 4096;
        if ((a >> 21) != (va >> 21)) break;
        uint64_t *q = pte_walk(mm, a, 0);
        if (!q || *q != (((base_slot + (uint64_t)i) << 12) | PTE_SWAP)) break;
        uint64_t pa = pm_alloc(FR_ANON, 0);
        if (!pa) break;
        pas[n++] = pa;
        *q = ((base_slot + (uint64_t)i) << 12) | PTE_IOIN;
    }
    uint64_t first = base_slot - (uint64_t)back, va0 = va - (uint64_t)back * 4096;
    mm->io++;
    kspin_unlock(&mm->lock);
    kmutex_lock(&rabuf_mx);
    int rc = sw_io(0, first, sw.rabuf, (uint32_t)n);
    kspin_lock(&mm->lock);
    uint8_t st[RA];                                     /* 1 in RAM now, 2 back to swap, 0 gone */
    for (int i = 0; i < n; i++) {
        uint64_t a = va0 + (uint64_t)i * 4096, slot = first + (uint64_t)i;
        uint64_t *q = pte_walk(mm, a, 0);
        struct vma *vm = mm_vma(mm, a);
        int ok = q && *q == ((slot << 12) | PTE_IOIN) && vm;
        st[i] = 0;
        if (ok && !rc) {
            memcpy((void *)(uintptr_t)pas[i], sw.rabuf + (size_t)i * 4096, 4096);
            vm_set_owner(pas[i], mm, a);
            *q = pas[i] | vm_pte_bits(vm->prot) | (i == back ? PTE_A : 0);
            mm->rss++;
            if (mm->swapped) mm->swapped--;
            st[i] = 1;
            ins++;
        } else if (ok) {
            *q = (slot << 12) | PTE_SWAP;               /* read error: leave it in swap */
            st[i] = 2;
        } else if (mm->swapped) {
            mm->swapped--;                              /* unmapped meanwhile */
        }
    }
    mm->io--;
    kspin_unlock(&mm->lock);
    kmutex_unlock(&rabuf_mx);
    ra_pages += (uint64_t)(n - 1);
    for (int i = 0; i < n; i++) {
        if (st[i] != 1) pm_free(pas[i]);
        if (st[i] != 2) swap_free_slot(first + (uint64_t)i);
    }
    waitq_wake_all(&io_wq);
    if (rc) klog(KLOG_ERR, "swap: read error %d on %s", rc, sw.path);
    return rc ? -EIO : 0;
}

void swap_kick(void)
{
    kicked = 1;
}

static int kpoll(void *arg)
{
    (void)arg;
    if (kicked) waitq_wake_all(&kq);
    return 0;
}

static void mem_watch(void);
static void kswapd(void *arg)
{
    (void)arg;
    for (;;) {
        if (!kicked) { waitq_wait_ms(&kq, 200); mem_watch(); continue; }
        kicked = 0;
        int guard = 0;
        while (vm_pool_low() && guard++ < 64) {
            if (swap_reclaim(BATCH) <= 0) break;
            task_yield();
        }
        mem_watch();
    }
}

/* the extents of sw.vf, if every page of it has disk space in
 * 4 KiB-aligned runs on a writable device; else none (I/O through the file
 * system, as before) */
static void file_map(uint64_t size)
{
    uint64_t pages = size / 4096, slot = 0;
    uint32_t cap = 0;
    blk_dev *dev = 0;
    while (slot < pages) {
        uint64_t lba, bytes;
        blk_dev *d;
        if (vfs_bmap(sw.vf, slot * 4096, &d, &lba, &bytes) || (dev && d != dev) || bytes < 4096) break;
        dev = d;
        uint64_t n = bytes / 4096;
        if (n > pages - slot) n = pages - slot;
        if (sw.nmap && sw.map[sw.nmap - 1].lba + sw.map[sw.nmap - 1].n * 8 == lba) sw.map[sw.nmap - 1].n += n;
        else {
            if (sw.nmap == cap) {
                cap = cap ? cap * 2 : 16;
                struct swext *m = krealloc(sw.map, cap * sizeof *m);
                if (!m) break;
                sw.map = m;
            }
            sw.map[sw.nmap].slot = slot; sw.map[sw.nmap].lba = lba; sw.map[sw.nmap].n = n;
            sw.nmap++;
        }
        slot += n;
    }
    if (slot < pages || !dev || blk_allow_write(dev, "swap")) {
        kmfree(sw.map);
        sw.map = 0; sw.nmap = 0;
        return;
    }
    sw.bd = dev;
    klog(KLOG_INFO, "swap: %s: %u extent%s on /dev/%s, paged directly", sw.path, sw.nmap, sw.nmap == 1 ? "" : "s", dev->name);
}

int swap_on(const char *path)
{
    if (sw_on) return -EBUSY;
    uint64_t size = 0;
    memset(&sw, 0, sizeof sw);
    strlcpy(sw.path, path, sizeof sw.path);
    blk_dev *bd = !strncmp(path, "/dev/", 5) ? blk_find(path) : 0;
    if (bd) {
        int r = blk_allow_write(bd, "swap");
        if (r) return r;
        sw.bd = bd;
        size = bd->sectors * 512;
    } else {
        int e;
        struct vfs_stat st;
        sw.vf = vfs_open(path, O_RDWR, 0, &e);
        if (!sw.vf) return e;
        if ((e = vfs_fstat(sw.vf, &st)) || !S_ISREG(st.mode)) {
            vfs_close(sw.vf);
            sw.vf = 0;
            return e ? e : -EINVAL;
        }
        size = st.size;
        file_map(size);
    }
    sw.nslots = size / 4096;
    if (sw.nslots < 256) { if (sw.vf) vfs_close(sw.vf); kmfree(sw.map); memset(&sw, 0, sizeof sw); return -EINVAL; }
    sw.ref = kzalloc(sw.nslots);
    sw.bounce = kmalloc(BATCH * 4096);
    sw.rabuf = kmalloc(RA * 4096);
    if (!sw.ref || !sw.bounce || !sw.rabuf) {
        kmfree(sw.ref); kmfree(sw.bounce); kmfree(sw.rabuf); kmfree(sw.map);
        if (sw.vf) vfs_close(sw.vf);
        memset(&sw, 0, sizeof sw);
        return -ENOMEM;
    }
    sw.ref[0] = 255;
    sw.nfree = sw.nslots - 1;
    sw.hint = 1;
    sw_on = 1;
    klog(KLOG_INFO, "swap: on %s, %llu MiB", path, (unsigned long long)(sw.nslots >> 8));
    return 0;
}

int swap_off(const char *path)
{
    if (!sw_on) return -EINVAL;
    if (path && strcmp(path, sw.path)) return -EINVAL;
    /* bring every swapped page back */
    for (uint32_t id = 1; id < 4096; id++) {
        struct mm *mm = mm_by_id(id);
        if (!mm) continue;
        for (int pass = 0; pass < 2; pass++) {
            kspin_lock(&mm->lock);
            struct vma *v = mm->vmas;
            uint64_t s = v ? v->start : 0, e = v ? v->end : 0;
            kspin_unlock(&mm->lock);
            while (v) {
                for (uint64_t a = s; a < e; a += 4096) {
                    kspin_lock(&mm->lock);
                    uint64_t *q = pte_walk(mm, a, 0);
                    int sw_e = q && !(*q & PTE_P) && (*q & PTE_SWAP);
                    kspin_unlock(&mm->lock);
                    if (sw_e) {
                        int r = swap_in(mm, a);
                        if (r) return r == -ENOMEM ? -ENOMEM : r;
                    }
                    if (!q) a = (a | 0x1FFFFF);
                }
                kspin_lock(&mm->lock);
                struct vma *n = mm->vmas;
                while (n && n->start < e) n = n->next;
                v = n;
                if (v) { s = v->start; e = v->end; }
                kspin_unlock(&mm->lock);
            }
        }
    }
    if (sw.nfree != sw.nslots - 1) return -EBUSY;
    sw_on = 0;
    if (sw.vf) vfs_close(sw.vf);
    kmfree(sw.ref); kmfree(sw.bounce); kmfree(sw.rabuf); kmfree(sw.map);
    klog(KLOG_INFO, "swap: off %s", sw.path);
    memset(&sw, 0, sizeof sw);
    return 0;
}

/* the installer: a swap file of `bytes` (at most a quarter of the free
 * space; none below 256 MiB).  preallocated (unwritten extents:
 * disk space, nothing written, reads as zeros), which takes well under a
 * second; only where the file system can't, written with zeros for up to
 * 40 s and the rest left sparse (blocks found on first swap-out). */
int swap_create_file(const char *path, uint64_t bytes)
{
    struct vfs_statfs fs;
    char dir[VFS_PATH_MAX];
    strlcpy(dir, path, sizeof dir);
    char *sl = strrchr(dir, '/');
    if (sl) sl[sl == dir ? 1 : 0] = 0;
    if (!vfs_statfs(dir, &fs) && bytes > fs.bavail * fs.bsize / 4) bytes = fs.bavail * fs.bsize / 4;
    bytes &= ~((1ull << 20) - 1);
    if (bytes < (256ull << 20)) { klog(KLOG_WARN, "swap: no room for %s", path); return -ENOSPC; }
    int e;
    vfs_file *f = vfs_open(path, O_RDWR | O_CREAT | O_TRUNC, 0600, &e);
    if (!f) return e;
    uint64_t t0 = clock_ms(), done = 0;
    int r = vfs_prealloc(f, bytes);
    if (!r) {
        r = vfs_fsync(f);
        vfs_close(f);
        if (r) { vfs_unlink(path); klog(KLOG_ERR, "swap: could not create %s: %d", path, r); return r; }
        klog(KLOG_INFO, "swap: created %s, %llu MiB (preallocated, nothing written) in %llu ms", path,
             (unsigned long long)(bytes >> 20), (unsigned long long)(clock_ms() - t0));
        return 0;
    }
    if (r != -EOPNOTSUPP) {     /* e.g. no room in one go: give back what it took */
        vfs_ftruncate(f, 0);
        klog(KLOG_WARN, "swap: preallocating %s: %d; writing zeros", path, r);
    }
    r = 0;
    uint8_t *z = kzalloc(1 << 20);
    if (!z) { vfs_close(f); return -ENOMEM; }
    while (done < bytes && clock_ms() - t0 < 40000) {
        ssize_t w = vfs_write(f, z, 1u << 20);
        if (w != (ssize_t)(1u << 20)) { r = w < 0 ? (int)w : -ENOSPC; break; }
        done += 1u << 20;
        task_yield();
    }
    kmfree(z);
    if (!r && done < bytes) r = vfs_ftruncate(f, bytes);
    if (!r) r = vfs_fsync(f);
    vfs_close(f);
    if (r) { vfs_unlink(path); klog(KLOG_ERR, "swap: could not create %s: %d", path, r); return r; }
    klog(KLOG_INFO, "swap: created %s, %llu MiB (%llu MiB written) in %llu ms", path,
         (unsigned long long)(bytes >> 20), (unsigned long long)(done >> 20), (unsigned long long)(clock_ms() - t0));
    return 0;
}

/* -------------------------------------------------------------- apps, foreground, OOM */
/* The programs as apps: an app is a program with the programs it started
 * (Firefox's content processes belong to Firefox), named after the topmost
 * program on the parent chain.  Built on CPU 0 and used without yielding
 * (a program that ends frees its mm). */
#define PT_MAX 256
struct papp {
    struct uproc *up;
    struct mm *mm;
    int pid, ppid, root, prot, fg;
    char name[32];
    struct vm_use u;
    uint64_t app_pages;                         /* root only: private + swapped pages of the whole app */
    int nproc;                                  /* root only */
};

static int ptab_build(struct papp *t, int max, int usage)
{
    int n = 0;
    for (struct uproc *up = ux_first(); up && n < max; up = up->next_all) {
        if (!up->mm || !up->p) continue;
        struct papp *a = &t[n++];
        memset(a, 0, sizeof *a);
        a->up = up;
        a->mm = up->mm;
        a->pid = proc_pid(up->p);
        a->ppid = proc_ppid(up->p);
        strlcpy(a->name, proc_name(up->p), sizeof a->name);
    }
    struct proc_info *pi = n ? kmalloc(sizeof *pi * PT_MAX) : 0;
    int np = pi ? proc_list(pi, PT_MAX) : 0;
    int fg = vm_foreground();
    for (int i = 0; i < n; i++) {
        int root = i, pp = t[i].ppid;
        t[i].fg = fg && t[i].pid == fg;
        t[i].prot = t[i].fg;
        for (int guard = 0; pp > 1 && guard < 64; guard++) {
            if (fg && pp == fg) t[i].prot = 1;
            int nx = -1;
            for (int j = 0; j < n; j++) if (t[j].pid == pp) { root = j; nx = t[j].ppid; break; }
            if (nx < 0) for (int k = 0; k < np; k++) if (pi[k].pid == pp) { nx = pi[k].ppid; break; }
            if (nx < 0 || nx == pp) break;
            pp = nx;
        }
        t[i].root = root;
    }
    kmfree(pi);
    if (usage) {
        for (int i = 0; i < n; i++) {
            vm_mm_usage(t[i].mm, &t[i].u);
            struct papp *r = &t[t[i].root];
            r->app_pages += t[i].u.priv + t[i].u.swapped;
            r->nproc++;
        }
    }
    return n;
}

/* vm_mm_prot[] from the foreground pid (at most every 500 ms unless forced) */
static void prot_refresh(int force)
{
    static uint64_t at;
    static int last_fg = -1;
    uint64_t now = clock_ms();
    int fg = vm_foreground();
    if (!force && fg == last_fg && now - at < 500) return;
    at = now;
    last_fg = fg;
    if (!fg) { memset(vm_mm_prot, 0, MM_MAX); return; }
    struct papp *t = kmalloc(sizeof *t * PT_MAX);
    if (!t) return;
    int n = ptab_build(t, PT_MAX, 0);
    memset(vm_mm_prot, 0, MM_MAX);
    for (int i = 0; i < n; i++) if (t[i].prot && t[i].mm->id < MM_MAX) vm_mm_prot[t[i].mm->id] = 1;
    kmfree(t);
}

static void human(uint64_t bytes, char *out, size_t cap)
{
    if (bytes >= (1000ull << 20)) ksnprintf(out, cap, "%llu.%llu GB", (unsigned long long)(bytes >> 30),
                                             (unsigned long long)((bytes & ((1ull << 30) - 1)) * 10 >> 30));
    else ksnprintf(out, cap, "%llu MB", (unsigned long long)(bytes >> 20));
}

/* the biggest apps (by what closing them frees: private + swapped), "Firefox 2.1 GB, cc 300 MB and foot 60 MB" */
static int top_apps_text(struct papp *t, int n, char *b, size_t cap, int max)
{
    int pick[3] = { -1, -1, -1 }, np = 0, o = 0;
    if (max > 3) max = 3;
    for (int k = 0; k < max; k++) {
        int best = -1;
        for (int i = 0; i < n; i++) {
            if (t[i].root != i || !t[i].app_pages) continue;
            int used = 0;
            for (int j = 0; j < np; j++) if (pick[j] == i) used = 1;
            if (!used && (best < 0 || t[i].app_pages > t[best].app_pages)) best = i;
        }
        if (best < 0) break;
        pick[np++] = best;
    }
    b[0] = 0;
    for (int j = 0; j < np; j++) {
        char h[24];
        human(t[pick[j]].app_pages * 4096, h, sizeof h);
        char nm[32];
        strlcpy(nm, t[pick[j]].name, sizeof nm);
        if (nm[0] >= 'a' && nm[0] <= 'z') nm[0] = (char)(nm[0] - 32);      /* "Firefox" */
        o += ksnprintf(b + o, cap - (size_t)o, "%s%s %s", j == 0 ? "" : j == np - 1 ? " and " : ", ", nm, h);
        if ((size_t)o >= cap) break;
    }
    return np;
}

/* the OOM handler (CPU 0 task, RAM and swap are full): end the biggest
 * program in the background (by private + swapped memory: what ending it
 * gives back).  Never the foreground app's own process nor the desktop
 * (the kernel); when only the foreground app is left, its biggest child (a
 * Firefox content process: one tab) goes.  One at a time: while the last
 * one is still ending (up to 3 s), nothing more. */
void oom_kill(void)
{
    static uint64_t last_ms;
    static int last_pid;
    uint64_t now = clock_ms();
    struct papp *t = kmalloc(sizeof *t * PT_MAX);
    if (!t) return;
    int n = ptab_build(t, PT_MAX, 1);
    for (int i = 0; i < n; i++)
        if (t[i].pid == last_pid && (t[i].up->oom || t[i].up->exiting) && now - last_ms < 3000) { kmfree(t); return; }
    int best = -1;
    for (int pass = 0; pass < 2 && best < 0; pass++) {
        for (int i = 0; i < n; i++) {
            if (t[i].up->exiting || t[i].up->oom || t[i].fg) continue;
            if (!pass && t[i].prot) continue;
            uint64_t sz = t[i].u.priv + t[i].u.swapped;
            if (best < 0 || sz > t[best].u.priv + t[best].u.swapped) best = i;
        }
    }
    if (best < 0) {
        static uint64_t said;
        if (now - said > 10000) { said = now; klog(KLOG_ERR, "oom: out of memory; only the foreground program is left: not ending it"); }
        kmfree(t);
        return;
    }
    struct papp *b = &t[best];
    b->up->oom = 1;
    last_pid = b->pid;
    last_ms = now;
    oom_kills++;
    klog(KLOG_ERR, "oom: out of memory (RAM and swap); killed pid %d (%s, app %s%s): %llu MiB private in RAM, %llu MiB in swap",
         b->pid, b->name, t[b->root].name, b->prot ? ", foreground app's child" : "", (unsigned long long)(b->u.priv >> 8),
         (unsigned long long)(b->u.swapped >> 8));
    char body[160], h[24];
    human((b->u.priv + b->u.swapped) * 4096, h, sizeof h);
    ksnprintf(body, sizeof body, "%s (%s) was ended to free memory: RAM and swap were full.", b->name, h);
    proc_kill(b->pid, SIGKILL);
    kmfree(t);
    ui_notify("Out of memory", body, UI_ICON_ERROR);
}

/* kswapd, at most 4 times a second: warn on the desktop when what is left of RAM,
 * the droppable file cache and swap falls under 10% of RAM + swap (at least
 * 384 MiB), well before the OOM killer acts; again after 60 s if still low,
 * and once more after it recovered (above 20%) and fell again */
static int mem_low;
static void mem_watch(void)
{
    static uint64_t next, warned_ms;
    uint64_t now = clock_ms();
    if (now < next) return;
    next = now + 250;
    uint64_t tot, fr, used, st, sf;
    pm_stats(&tot, &fr, &used);
    swap_totals(&st, &sf);
    uint64_t lim = pm_limit_pages();
    uint64_t more = lim > tot ? lim - tot : 0;           /* the arenas can still give this many */
    uint64_t left = fr + more + vm_cache_pages() + sf;
    uint64_t cap = lim + st;
    uint64_t lo = cap / 10, hi = cap / 5;
    if (lo < 98304) lo = 98304;                         /* 384 MiB */
    if (hi < lo * 2) hi = lo * 2;
    if (left > hi) { mem_low = 0; return; }
    if (left >= lo) return;
    if (mem_low && now - warned_ms < 60000) return;
    mem_low = 1;
    warned_ms = now;
    struct papp *t = kmalloc(sizeof *t * PT_MAX);
    if (!t) return;
    int n = ptab_build(t, PT_MAX, 1);
    char top[160], body[320], h[24];
    int k = top_apps_text(t, n, top, sizeof top, 3);
    kmfree(t);
    human(left * 4096, h, sizeof h);
    if (k) ksnprintf(body, sizeof body, "%s left. Biggest: %s. Close an app you don't need.", h, top);
    else ksnprintf(body, sizeof body, "%s left.", h);
    klog(KLOG_WARN, "mem: low memory: %llu MiB left (RAM free %llu MiB, file cache %llu MiB, swap free %llu MiB); biggest: %s",
         (unsigned long long)(left >> 8), (unsigned long long)((fr + more) >> 8),
         (unsigned long long)(vm_cache_pages() >> 8), (unsigned long long)(sf >> 8), k ? top : "-");
    ui_notify("Memory is low", body, UI_ICON_WARNING);
}

/* -------------------------------------------------------------- totals */
void vm_mem_summary(struct vm_summary *s)
{
    struct vm_frames c;
    struct heap_stats hs;
    uint64_t st, sf;
    vm_frame_counts(&c);
    heap_stats(&hs);
    swap_totals(&st, &sf);
    memset(s, 0, sizeof *s);
    uint64_t cache = vm_cache_pages();
    if (cache > c.other) cache = c.other;
    s->total = (uint64_t)mem_total_mb() << 20;
    s->free = c.free * 4096 + c.arena_free;
    if (s->free > s->total) s->free = s->total;
    s->used = s->total - s->free;
    s->programs = (c.total - c.free) * 4096;
    s->kernel = s->used > s->programs ? s->used - s->programs : 0;
    s->anon = c.anon * 4096;
    s->cache = cache * 4096;
    s->shm = (c.other - cache) * 4096;
    s->ptables = c.ptables * 4096;
    uint64_t spare = c.arena_free > c.reserve ? c.arena_free - c.reserve : 0;
    s->avail = c.free * 4096 + (c.pool_full ? 0 : spare) + s->cache;
    s->swap_total = st * 4096;
    s->swap_free = sf * 4096;
}

int vm_meminfo_text(char *b, size_t cap)
{
    struct vm_summary s;
    vm_mem_summary(&s);
#define KB(x) (unsigned long long)((x) >> 10)
    return ksnprintf(b, cap,
        "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\nBuffers:               0 kB\n"
        "Cached:         %8llu kB\nSwapCached:            0 kB\nAnonPages:      %8llu kB\nMapped:         %8llu kB\n"
        "Shmem:          %8llu kB\nKernel:         %8llu kB\nPageTables:     %8llu kB\nSwapTotal:      %8llu kB\n"
        "SwapFree:       %8llu kB\nCommitLimit:    %8llu kB\n",
        KB(s.total), KB(s.free), KB(s.avail), KB(s.cache), KB(s.anon), KB(s.cache), KB(s.shm), KB(s.kernel),
        KB(s.ptables), KB(s.swap_total), KB(s.swap_free), KB(s.total / 2 + s.swap_total));
#undef KB
}

/* -------------------------------------------------------------- reports */
void swap_mem_report(uint64_t *prog_bytes, uint64_t *sw_total, uint64_t *sw_free)
{
    uint64_t tot, fr, used, st, sf;
    pm_stats(&tot, &fr, &used);
    swap_totals(&st, &sf);
    *prog_bytes = used * 4096;
    *sw_total = st * 4096;
    *sw_free = sf * 4096;
}

static int swaps_text(char *b, size_t cap)
{
    int o = ksnprintf(b, cap, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    if (sw_on)
        o += ksnprintf(b + o, cap - (size_t)o, "%-40s%s\t%llu\t\t%llu\t\t-2\n", sw.path,
                       sw.bd && !sw.map ? "partition" : "file", (unsigned long long)((sw.nslots - 1) * 4),
                       (unsigned long long)((sw.nslots - 1 - sw.nfree) * 4));
    return o;
}

static ssize_t swaps_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    (void)ctx; (void)f;
    char t[512];
    int l = swaps_text(t, sizeof t);
    if (l > (int)sizeof t - 1) l = (int)sizeof t - 1;
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - off) n = (size_t)l - (size_t)off;
    memcpy(buf, t + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops swaps_ops = { .read = swaps_read };

static int swapon_main(int argc, char **argv)
{
    if (argc < 2 || !strcmp(argv[1], "-s") || !strcmp(argv[1], "--show")) {
        char t[512];
        swaps_text(t, sizeof t);
        out_str(1, t);
        return 0;
    }
    char abs[VFS_PATH_MAX];
    if (argv[1][0] == '/' && !strncmp(argv[1], "/dev/", 5)) strlcpy(abs, argv[1], sizeof abs);
    else if (p_abspath(argv[1], abs, sizeof abs)) { cmd_err("swapon", argv[1], -EINVAL); return 1; }
    int r = swap_on(abs);
    if (r) { cmd_err("swapon", argv[1], r); return 1; }
    p_printf("swapon: %s: %llu MiB of swap\n", abs, (unsigned long long)(sw.nslots >> 8));
    return 0;
}

static int swapoff_main(int argc, char **argv)
{
    if (argc < 2) return cmd_usage_err("swapoff", "usage: swapoff PATH | -a");
    int r = swap_off(!strcmp(argv[1], "-a") ? 0 : argv[1]);
    if (r) { cmd_err("swapoff", argv[1], r); return 1; }
    return 0;
}

static const struct proc_prog swapon_prog = { "swapon", swapon_main, "use a file or disk as swap",
    "usage: swapon [-s] [PATH]\n  PATH: a file (e.g. /swapfile) or a disk (/dev/sdb). With no PATH or -s: list.\n" };
static const struct proc_prog swapoff_prog = { "swapoff", swapoff_main, "stop using swap",
    "usage: swapoff PATH | -a\n" };

/* memstat [-a]: what every program and app has in RAM and swap, and the
 * totals.  RSS = pages mapped; PRIV = only this program's (what ending it
 * frees); SHARED = file and shared-memory pages and copy-on-write pages
 * shared with other programs; PSS = its share, a page shared by N counting
 * 1/N.  "file cache" says how much the shared libraries and other mapped
 * files take once, against the sum of what the programs map. */
static int memstat_main(int argc, char **argv)
{
    int apps_only = argc > 1 && !strcmp(argv[1], "-a");
    struct papp *t = kmalloc(sizeof *t * PT_MAX);
    if (!t) return 1;
    int n = ptab_build(t, PT_MAX, 1);
    uint64_t sum_file = 0, sum_rss = 0, sum_pss = 0, sum_priv = 0, sum_sw = 0;
    if (!apps_only) p_printf("  PID  PPID NAME             RSS(K)  PRIV(K) SHARED(K)   PSS(K)  SWAP(K) APP\n");
    for (int i = 0; i < n; i++) {
        struct vm_use *u = &t[i].u;
        sum_file += u->file;
        sum_rss += u->rss;
        sum_pss += u->pss_b;
        sum_priv += u->priv;
        sum_sw += u->swapped;
        if (apps_only) continue;
        p_printf("%5d %5d %-15.15s %8llu %8llu %9llu %8llu %8llu %s%s\n", t[i].pid, t[i].ppid, t[i].name,
                 (unsigned long long)(u->rss * 4), (unsigned long long)(u->priv * 4),
                 (unsigned long long)((u->rss - u->priv) * 4), (unsigned long long)(u->pss_b >> 10),
                 (unsigned long long)(u->swapped * 4), t[t[i].root].name, t[i].fg ? " [foreground]" : t[i].prot ? " [fg app]" : "");
    }
    p_printf("%sAPP              PROCS  PRIV+SWAP(K)\n", apps_only ? "" : "\n");
    for (int i = 0; i < n; i++)
        if (t[i].root == i)
            p_printf("%-16.16s %5d %13llu%s\n", t[i].name, t[i].nproc, (unsigned long long)(t[i].app_pages * 4),
                     t[i].prot ? "  [foreground]" : "");
    kmfree(t);
    struct vm_summary m;
    vm_mem_summary(&m);
    uint64_t cache = vm_cache_pages();
    p_printf("\nprograms: %d, RSS %llu MiB, PSS %llu MiB, private %llu MiB, swapped %llu MiB\n", n,
             (unsigned long long)(sum_rss >> 8), (unsigned long long)(sum_pss >> 20), (unsigned long long)(sum_priv >> 8),
             (unsigned long long)(sum_sw >> 8));
    p_printf("file cache: %llu MiB held once, mapped %llu MiB in all programs together (%llu.%llux shared)\n",
             (unsigned long long)(cache >> 8), (unsigned long long)(sum_file >> 8),
             (unsigned long long)(cache ? sum_file / cache : 0), (unsigned long long)(cache ? sum_file * 10 / cache % 10 : 0));
    p_printf("RAM %llu MiB: kernel %llu, programs' anonymous %llu, file cache %llu, shared memory %llu, page tables %llu, free %llu, available %llu\n",
             (unsigned long long)(m.total >> 20), (unsigned long long)(m.kernel >> 20), (unsigned long long)(m.anon >> 20),
             (unsigned long long)(m.cache >> 20), (unsigned long long)(m.shm >> 20), (unsigned long long)(m.ptables >> 20),
             (unsigned long long)(m.free >> 20), (unsigned long long)(m.avail >> 20));
    p_printf("swap %llu MiB, %llu MiB used; paged out %llu, in %llu (%llu read ahead), file pages dropped %llu, OOM kills %llu; foreground pid %d%s\n",
             (unsigned long long)(m.swap_total >> 20), (unsigned long long)((m.swap_total - m.swap_free) >> 20),
             (unsigned long long)outs, (unsigned long long)ins, (unsigned long long)ra_pages, (unsigned long long)drops,
             (unsigned long long)oom_kills, vm_foreground(), mem_low ? "; memory is LOW" : "");
    return 0;
}

/* memfg [PID]: the foreground process reclaim and the OOM killer spare (the
 * compositor sets it on focus changes; this is for tests) */
static int memfg_main(int argc, char **argv)
{
    if (argc > 1) {
        int pid = (int)kstrtol(argv[1], 0, 10);
        if (argv[1][0] < '0' || argv[1][0] > '9') {         /* a name: that app's topmost program */
            struct papp *t = kmalloc(sizeof *t * PT_MAX);
            int n = t ? ptab_build(t, PT_MAX, 0) : 0;
            pid = -1;
            for (int i = 0; i < n && pid < 0; i++) if (t[i].root == i && !strcmp(t[i].name, argv[1])) pid = t[i].pid;
            kmfree(t);
            if (pid < 0) { p_dprintf(2, "memfg: no program %s\n", argv[1]); return 1; }
        }
        vm_set_foreground(pid);
        prot_refresh(1);
    }
    p_printf("%d\n", vm_foreground());
    return 0;
}

static const struct proc_prog memstat_prog = { "memstat", memstat_main, "memory per program and app, shared vs private",
    "usage: memstat [-a]\n  -a: apps only. RSS mapped, PRIV this program's only, SHARED with others, PSS its share, SWAP.\n" };
static const struct proc_prog memfg_prog = { "memfg", memfg_main, "show or set the foreground process for memory reclaim",
    "usage: memfg [PID | NAME]\n  NAME: the topmost program of that name (an app).\n" };

static void swap_boot(void *arg)
{
    (void)arg;
    const char *p = kcmdline_get("swap");
    struct vfs_stat st;
    if (p && *p && strcmp(p, "off")) {
        int r = swap_on(p);
        if (r) klog(KLOG_WARN, "swap: %s: %d", p, r);
    } else if (!p && vfs_stat("/swapfile", &st) == 0 && S_ISREG(st.mode)) {
        int r = swap_on("/swapfile");
        if (r) klog(KLOG_WARN, "swap: /swapfile: %d", r);
    } else {
        klog(KLOG_INFO, "swap: none (no /swapfile)");
    }
}

void swap_init(void)
{
    proc_register(&swapon_prog);
    proc_register(&swapoff_prog);
    proc_register(&memstat_prog);
    proc_register(&memfg_prog);
    vfs_synth_node("/proc/swaps", S_IFREG | 0444, 0, &swaps_ops, 0);
    kloop_add("kswapd", kpoll, 0);
    task_spawn("kswapd", kswapd, 0, 32768);
    task_spawn("swapboot", swap_boot, 0, 16384);
}
