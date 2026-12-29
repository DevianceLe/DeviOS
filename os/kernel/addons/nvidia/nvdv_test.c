// SPDX-License-Identifier: MIT
/* nvdv_test.c -- tests of the layer, no card needed: `echo "test NAME" > /proc/driver/nvidia/devios`.
 *   layer   memory, pages, locks between tasks, work queues, timers (step 6 is this; it touches no card)
 *   core    NVIDIA's core awake and asleep again, /dev/nvidiactl's version request
 *   edu     QEMU's edu device in the card's place (nvidia.id=1234:11e8): registers, its interrupt by MSI, its DMA
 *   limit   a call that never ends: it has to end after 1 s and the driver to be down
 *   spin    a loop with a spinlock held: it has to end after 5 s, before the watchdog
 *   fault   a wrong address: the call has to end, the computer to go on
 * The last three leave the driver down, as they should: unload it afterwards. */
#include "nvdv_core.h"

static struct ptext *out;
static int bad, good;
#define T(ok, ...) do { char b_[160]; int o_ = (ok); ksnprintf(b_, sizeof b_, __VA_ARGS__); if (o_) good++; else bad++; \
    if (out) { ptext_printf(out, "%s %s\n", o_ ? "ok" : "FAILED", b_); } \
    if (!o_ || nx.steps > ST_LOOK) NVLOG(o_ ? KLOG_INFO : KLOG_ERR, "test: %s %s", o_ ? "ok" : "FAILED", b_); } while (0)

/* ------------------------------------------------------------ memory and pages */
static long t_mem(void *a, void *b)
{
    (void)a; (void)b;
    void *s = 0, *l = 0;
    long before = nv_big_bytes();
    int r = os_alloc_mem(&s, 100) == NV_OK && os_alloc_mem(&l, 5u << 20) == NV_OK;
    if (r) { memset(s, 1, 100); memset(l, 2, 5u << 20); }
    os_free_mem(s);
    os_free_mem(l);
    T(r && nv_big_bytes() == before, "memory of the core: 100 bytes, 5 MiB");

    static NvU64 pte[4096];
    void *p = 0, *q = 0, *m = 0;
    uint64_t pg = nv_mem_pages();
    r = nv_alloc_pages(0, 512, 4096, 1, NV_MEMORY_CACHED, 1, 0, -1, pte, &p) == NV_OK;
    uint32_t *k = r ? nv_alloc_kernel_mapping(0, p, 3, 16, 500 * 4096, &m) : 0;
    T(r && k && (uint64_t)(uintptr_t)k == pte[0] + 3 * 4096 + 16 && !k[1000], "512 pages in a row, empty, seen by the kernel");
    r = nv_alloc_pages(0, 4096, 65536, 0, NV_MEMORY_WRITECOMBINED, 1, 0, -1, pte, &q) == NV_OK;
    int row = r;
    for (int i = 0; r && i < 4096; i++) if ((i & 15) && pte[i] != pte[i - 1] + 4096) row = 0;
    T(row, "4096 pages in pieces of 64 KiB");
    if (k) nv_free_kernel_mapping(0, p, k, m);
    if (r) { nv_inc_alloc_refcount(q); nv_free_pages(0, 4096, 0, 2, q); }
    T(!r || nv_mem_pages() == pg + 512 + 4096, "a second user keeps them");
    if (q) nv_dec_alloc_refcount(0, q);
    if (p) nv_free_pages(0, 512, 1, 0, p);
    T(nv_mem_pages() == pg, "all pages given back (%lld more than before)", (long long)(nv_mem_pages() - pg));
    char x[24];
    os_snprintf(x, sizeof x, "%s-%04x-%llu", "a", 0x2d04, 1ull << 40);
    T(!strcmp(x, "a-2d04-1099511627776"), "text: %s", x);
    return 0;
}

/* the second test PC's first start, 13733 pages in pieces of 2 MiB, into the list at the end of the core's own record
 * (MEMORY_DESCRIPTOR: 392 bytes, the list from byte 384 on, room for 13734), then the kernel's view of them, then all of
 * it given back.  The layer wrote 13824 entries: into the next block of the heap, which was its own list. */
#define RADIX 13733u
static long t_radix(void *a, void *b)
{
    (void)a; (void)b;
    char *md = 0;
    void *p = 0, *m = 0;
    /* the heap gives whole pages, the first that fit: its gaps are filled first, so that the next blocks lie side by side */
    static char *f[400];
    int nf = 0, row = 0;
    while (nf < 400 && row < 3 && (f[nf] = kmalloc(27 * 4096 - 16))) { row = nf && f[nf] == f[nf - 1] + 27 * 4096 ? row + 1 : 0; nf++; }
    for (int i = 0; i < 3 && nf > 3; i++) kmfree(f[--nf]);
    if (os_alloc_mem((void **)&md, 392 + RADIX * 8) != NV_OK) { T(0, "no list"); return 0; }
    NvU64 *pte = (NvU64 *)(void *)(md + 384);
    int r = nv_alloc_pages(0, RADIX, 2u << 20, 0, NV_MEMORY_CACHED, 1, 0, -1, pte, &p) == NV_OK;
    char *k = r ? nv_alloc_kernel_mapping(0, p, 0, 0, (NvU64)RADIX * 4096, &m) : 0;
    T(r && k, "%u pages in pieces of 2 MiB, seen by the kernel in one piece", RADIX);
    if (k) { memset(k, 0x11, 4096); memset(k + (RADIX - 1) * 4096ull, 0x22, 4096); }
    T(k && *(uint8_t *)(uintptr_t)pte[0] == 0x11 && *(uint8_t *)(uintptr_t)pte[RADIX - 1] == 0x22, "the first and the last page are the right ones");
    if (k) nv_free_kernel_mapping(0, p, k, m);
    if (r) nv_free_pages(0, RADIX, 0, 0, p);
    os_free_mem(md);
    while (nf) kmfree(f[--nf]);
    T(row == 3, "given back");
    return 0;
}

/* ------------------------------------------------------------ locks between tasks */
static struct { void *mx, *rw, *sem, *spin; int in, most, sum, rd, wr, clash, left, order; } lk;
static long t_locker(void *a, void *b)
{
    (void)a; (void)b;
    for (int i = 0; i < 40; i++) {
        os_acquire_mutex(lk.mx);
        if (++lk.in > lk.most) lk.most = lk.in;
        int v = lk.sum;
        if (i & 1) os_schedule(); else os_delay_us(50);
        lk.sum = v + 1;
        lk.in--;
        os_release_mutex(lk.mx);
        if (i % 5 == 0) {
            os_acquire_rwlock_write(lk.rw);
            if (lk.rd || lk.wr) lk.clash++;
            lk.wr++;
            os_schedule();
            lk.wr--;
            os_release_rwlock_write(lk.rw);
        } else {
            os_acquire_rwlock_read(lk.rw);
            if (lk.wr) lk.clash++;
            lk.rd++;
            os_schedule();
            lk.rd--;
            os_release_rwlock_read(lk.rw);
        }
        NvU64 f = os_acquire_spinlock(lk.spin);
        if (os_semaphore_may_sleep()) lk.clash++;
        os_release_spinlock(lk.spin, f);
    }
    os_release_semaphore(lk.sem);
    return 0;
}
static void t_locktask(void *a) { nv_enter("test locks", CX_TASK, 20, t_locker, a, 0); lk.left--; }
static long t_locks(void *a, void *b)
{
    (void)a; (void)b;
    memset(&lk, 0, sizeof lk);
    os_alloc_mutex(&lk.mx);
    os_alloc_spinlock(&lk.spin);
    lk.rw = os_alloc_rwlock();
    lk.sem = os_alloc_semaphore(0);
    int n = 6;
    for (int i = 0; i < n; i++) { lk.left++; if (mod_task_spawn(nx.self, "nv-test", t_locktask, 0, 96 * 1024) < 0) lk.left--; }
    for (int i = 0; i < n; i++) os_acquire_semaphore(lk.sem);
    while (lk.left) os_schedule();
    T(lk.sum == n * 40 && lk.most == 1 && !lk.clash, "locks between %d tasks: %d of %d, %d at once, %d clashes", n, lk.sum, n * 40, lk.most, lk.clash);
    T(os_cond_acquire_semaphore(lk.sem) != NV_OK && os_cond_acquire_mutex(lk.mx) == NV_OK, "taking without waiting");
    os_free_mutex(lk.mx);
    os_free_spinlock(lk.spin);
    os_free_rwlock(lk.rw);
    os_free_semaphore(lk.sem);
    return 0;
}

/* ------------------------------------------------------------ work and timers */
static int seen, wrong;
static void t_item(void *a) { if ((int)(uintptr_t)a != seen) wrong++; seen++; if (!(seen % 50)) os_schedule(); }
static struct { uint64_t at[3]; int n, order[3]; } tt;
static void t_fire(void *a) { int i = (int)(uintptr_t)a; tt.at[i] = clock_us(); tt.order[tt.n++ % 3] = i; }
extern struct nv_nano_timer *nv_test_timer(void *event, void (*fn)(void *));
static long t_work(void *a, void *b)
{
    (void)a; (void)b;
    seen = wrong = 0;
    for (int i = 0; i < 300; i++) nv_queue_fn(&nv_q_all, t_item, (void *)(uintptr_t)i);
    os_flush_work_queue(0, 0);
    T(seen == 300 && !wrong, "300 pieces of work, in order: %d done, %d wrong", seen, wrong);
    memset(&tt, 0, sizeof tt);
    nv_nano_timer_t *t[3];
    static const int us[3] = { 8000, 1000, 4000 };
    for (int i = 0; i < 3; i++) t[i] = nv_test_timer((void *)(uintptr_t)i, t_fire);
    uint64_t t0 = clock_us();
    for (int i = 0; i < 3; i++) nv_start_nano_timer(0, t[i], (NvU64)us[i] * 1000);
    os_delay(30);
    int64_t late = 0;
    for (int i = 0; i < 3; i++) if ((int64_t)(tt.at[i] - t0) - us[i] > late) late = (int64_t)(tt.at[i] - t0) - us[i];
    T(tt.n == 3 && tt.order[0] == 1 && tt.order[1] == 2 && tt.order[2] == 0, "3 timers in order, %lld us late at most", (long long)late);
    nv_start_nano_timer(0, t[0], 2000000);
    nv_cancel_nano_timer(0, t[0]);
    os_delay(10);
    T(tt.n == 3, "a timer called off");
    for (int i = 0; i < 3; i++) nv_destroy_nano_timer(0, t[i]);
    uint64_t t1 = clock_us();
    os_delay_us(700);
    os_delay(5);
    t1 = clock_us() - t1;
    T(t1 >= 5700 && t1 < 60000, "waiting 5.7 ms took %llu us", (unsigned long long)t1);
    return 0;
}

/* ------------------------------------------------------------ the core */
static long t_core(void *a, void *b)
{
    (void)a; (void)b;
    T(nx.at >= ST_CORE, "NVIDIA's core is awake");
    nv_ioctl_rm_api_version_t v;
    memset(&v, 0, sizeof v);
    v.cmd = NV_RM_API_VERSION_CMD_STRICT;
    strlcpy(v.versionString, "620.85.02", sizeof v.versionString);
    NV_STATUS s = rm_perform_version_check(nv_stack(), &v, sizeof v);
    T(s == NV_OK && v.reply == NV_RM_API_VERSION_REPLY_RECOGNIZED, "it knows its version: %s (status %x, reply %u)", v.versionString, s, v.reply);
    strlcpy(v.versionString, "1.2.3", sizeof v.versionString);
    T(rm_perform_version_check(nv_stack(), &v, sizeof v) != NV_OK, "and refuses another one");
    return 0;
}

/* ------------------------------------------------------------ edu: registers, MSI, DMA */
#define EDU_ID    0
#define EDU_LIVE  1
#define EDU_FACT  2
#define EDU_STAT  8
#define EDU_ISTAT 9
#define EDU_RAISE 24
#define EDU_ACK   25
static volatile uint32_t *edu;
static int edu_irqs, edu_isr;
static uint32_t edu_last;
extern void (*nv_irq_test)(void);
static void edu_irq(void)
{
    edu_isr = os_is_isr() && !os_semaphore_may_sleep() && os_get_cpu_number() != 0;
    edu_last = edu[EDU_ISTAT];
    edu[EDU_ACK] = edu_last;
    edu_irqs++;
}
static int edu_idle(void *a) { (void)a; return !(*(volatile uint32_t *)((volatile char *)edu + 0x98) & 1); }
static int edu_came(void *a) { return edu_irqs >= *(int *)a; }
static void edu_dma(uint64_t from, uint64_t to, uint32_t n, uint32_t cmd)
{
    volatile uint32_t *d = (volatile uint32_t *)((volatile char *)edu + 0x80);
    d[0] = (uint32_t)from; d[1] = (uint32_t)(from >> 32);
    d[2] = (uint32_t)to;   d[3] = (uint32_t)(to >> 32);
    d[4] = n;              d[5] = 0;
    d[6] = cmd | 1;
}
static long t_edu(void *a, void *b)
{
    (void)a; (void)b;
    edu = os_map_kernel_space(nx.d->bar[0], nx.d->bar_size[0], NV_MEMORY_UNCACHED);
    pci_enable(nx.d, PCI_EN_MEM | PCI_EN_MASTER);
    edu[EDU_LIVE] = 0x12345678;
    T(edu[EDU_LIVE] == ~0x12345678u, "a register written and read: %x", edu[EDU_LIVE]);
    nv_irq_test = edu_irq;
    int r = nv_irq_start(), want = 1;
    T(!r, "its interrupt by MSI (%d)", r);
    if (r) return 0;
    uint64_t t = clock_us();
    edu[EDU_RAISE] = 0x55;
    nv_wait(edu_came, &want, clock_us() + 2000000);
    T(edu_irqs == 1 && edu_last == 0x55 && edu_isr, "an interrupt after %llu us, as interrupt %d", (unsigned long long)(clock_us() - t), edu_isr);
    edu[EDU_STAT] = 0x80;
    edu[EDU_FACT] = 10;
    want = 2;
    nv_wait(edu_came, &want, clock_us() + 2000000);
    T(edu_irqs == 2 && edu[EDU_FACT] == 3628800, "it computes and calls back: %u", edu[EDU_FACT]);

    /* pages of the layer, written and read by the device */
    void *p = 0;
    NvU64 pa[2];
    if (nv_alloc_pages(0, 2, 4096, 1, NV_MEMORY_CACHED, 1, 0, -1, pa, &p) != NV_OK) { T(0, "no pages"); return 0; }
    uint32_t *x = nv_alloc_kernel_mapping(0, p, 0, 0, 8192, 0);
    for (int i = 0; i < 1024; i++) x[i] = (uint32_t)i * 2654435761u;
    edu_dma(pa[0], 0x40000, 4096, 0);
    r = nv_wait(edu_idle, 0, clock_us() + 3000000);
    edu_dma(0x40000, pa[0] + 4096, 4096, 2 | 4);
    want = 3;
    r |= nv_wait(edu_came, &want, clock_us() + 3000000);
    T(!r && !memcmp(x, x + 1024, 4096), "4096 bytes read and written by the device, address %llx", (unsigned long long)pa[0]);
    nv_free_pages(0, 2, 1, 0, p);

    /* the card's windows cannot be moved, resized or closed, and no other device be changed */
    void *h = os_pci_init_handle(0, nx.d->bus, nx.d->dev, nx.d->fn, 0, 0), *o = 0;
    for (int i = 0; !o && i < pci_count(); i++) if (pci_get(i) != nx.d) o = (void *)(uintptr_t)pci_get(i);
    uint32_t b0 = pci_read32(nx.d, 0x10), b1 = pci_read32(nx.d, 0x14), cmd = pci_read32(nx.d, 4), ln = pci_read32(nx.d, 0x3C);
    uint32_t oc = o ? pci_read32(o, 4) : 0;
    os_pci_write_dword(h, 0x10, 0xFFFFFFFFu);
    os_pci_write_dword(h, 0x14, 0xE0000000u);
    os_pci_write_word(h, 0x12, 0);
    os_pci_write_byte(h, 0x13, 0);
    os_pci_write_word(h, 4, 0);
    os_pci_write_byte(h, 4, 0);
    if (o) os_pci_write_word(o, 4, (NvU16)(oc ^ 4));
    T(h == nx.d && o && pci_read32(nx.d, 0x10) == b0 && pci_read32(nx.d, 0x14) == b1 && (NvU16)pci_read32(nx.d, 4) == (NvU16)cmd && pci_read32(o, 4) == oc,
      "the windows stay (%x), another device too", b0);
    os_pci_write_byte(h, 0x3C, (NvU8)(ln ^ 1));
    T((NvU8)pci_read32(nx.d, 0x3C) == (NvU8)(ln ^ 1), "what may be written is written");
    pci_write8(nx.d, 0x3C, (uint8_t)ln);
    return 0;
}

/* ------------------------------------------------------------ what must end by itself */
static int no(void *a) { (void)a; return 0; }
static long t_limit(void *a, void *b) { (void)a; (void)b; nv_wait(no, 0, 0); return 0; }
static long t_loop(void *a, void *b) { (void)a; (void)b; extern void os_dv_breathe(int); for (;;) os_dv_breathe(1); return 0; }
static long t_spin(void *a, void *b) { (void)a; (void)b; void *l; os_alloc_spinlock(&l); os_acquire_spinlock(l); return t_loop(0, 0); }
static long t_fault(void *a, void *b) { (void)a; (void)b; *(volatile int *)0xdead000000001000ull = 1; return 0; }

/* ------------------------------------------------------------ each allocation and mapping fails once
 * One round: the core awake, a card made of memory (nvdv_fake.c), its start as far as it goes, and back to step 4.  After
 * each round nothing may be left, nothing given back twice, nothing written past its end, and the driver not down. */
struct left { uint64_t pages, frames; long big, small; };
static struct left left(void) { return (struct left){ nv_mem_pages(), nv_frames_held(), nv_big_bytes(), nv_small_blocks() }; }
static int round_go(int from, long n, int on, int *at, uint64_t *us)
{
    uint64_t t0 = clock_us();
    int r = 0, s = ST_CORE;
    nx.at = ST_LAYER;
    nx.failed = nx.spoiled = 0;
    nv_fake_reset();
    for (; s <= ST_START; s++) {
        if (s == from) nv_fail_set(n, on);
        if ((r = core_step(s))) break;
        nx.at = s;
    }
    *at = s;
    *us = clock_us() - t0;
    long fired = nv_fail_fired();
    if (n >= 0) nv_fail_set(0, 0);
    if (nx.at < ST_LAYER) nx.at = ST_LAYER;
    nx.spoiled = 0;
    core_stop();
    return (int)fired;
}
/* "start": one round without a failure; "failing-A-B": from step 8 on, failures number A to B; "failing7-A-B": from step 7 on;
 * a + behind it: all after the first fail too */
static int t_rounds(const char *w)
{
    int from = w[7] == '7' ? ST_CORE : ST_CARD, on = strchr(w, '+') != 0, at;
    uint64_t us;
    if (nv_fake_on()) { T(0, "only in the place of QEMU's edu device (nvidia.id=1234:11e8), and with enough memory"); return 1; }
    if (nx.at < ST_LOOK || nx.running) { T(0, "steps 1 to 4 first"); return 1; }
    core_stop();
    struct left was = left(), now;
    uint64_t nr = nv_small_nr();
    if (!strcmp(w, "start")) {
        round_go(ST_CORE, -1, 0, &at, &us);
        nv_small_list(nr, 8);
        now = left();
        T(at >= ST_START && !nx.down, "one start: as far as step %d, %llu ms", at, (unsigned long long)(us / 1000));
        T(!memcmp(&now, &was, sizeof now), "nothing is left: %lld pages, %lld frames, %ld bytes, %ld blocks", (long long)(now.pages - was.pages), (long long)(now.frames - was.frames), now.big - was.big, now.small - was.small);
        return 1;
    }
    const char *p = strchr(w, '-');
    char *e = 0;
    long a = p ? (long)kstrtoul(p + 1, &e, 0) : 1, z = e && *e == '-' ? (long)kstrtoul(e + 1, 0, 0) : a, done = 0, lost = 0, steps[12] = { 0 };
    for (long n = a; n <= z && !nx.down; n++) {
        nr = nv_small_nr();
        NVLOG(KLOG_INFO, "round %ld%s", n, on ? "+" : "");
        if (!round_go(from, n, on, &at, &us)) { T(1, "number %ld was never reached: that was all", n); break; }
        now = left();
        done++;
        T(!nx.down, "number %ld (%s, step %d): the driver is %s", n, nv_fail_what(), at, nx.down ? "down" : "up");
        steps[at < 12 ? at : 11]++;
        if (memcmp(&now, &was, sizeof now)) {
            if (lost < 12) nv_small_list(nr, 4);
            if (lost++ < 12) T(0, "number %ld (%s, step %d): left %lld pages, %lld frames, %ld bytes, %ld blocks", n, nv_fail_what(), at, (long long)(now.pages - was.pages), (long long)(now.frames - was.frames), now.big - was.big, now.small - was.small);
            was = now;
        }
    }
    T(!lost, "%ld failures one after the other%s, %ld lost something; the round ended in step 7: %ld, 8: %ld, 9: %ld, 10: %ld", done, on ? ", each with all after it" : "", lost, steps[7], steps[8], steps[9], steps[10]);
    return 1;
}

int core_test(struct ptext *t, const char *what)
{
    static const struct { const char *n; nv_fn f; const char *g; } tab[] = {
        { "memory", t_mem, "layer" }, { "radix", t_radix, "layer" }, { "locks", t_locks, "layer" }, { "work", t_work, "layer" }, { "edu", t_edu, 0 },
        { "limit", t_limit, 0 }, { "loop", t_loop, 0 }, { "spin", t_spin, 0 }, { "fault", t_fault, 0 },
    };
    int ran = 0;
    out = t;
    good = bad = 0;
    if (!strcmp(what, "core")) {
        int was = nx.at;
        ran = 1;
        if (was < ST_CORE && core_step(ST_CORE)) bad++;
        if (!bad) nv_enter("test core", CX_TASK, 0, t_core, 0, 0);
        if (was < ST_CORE && nx.at == ST_CORE) T(!core_stop(), "it sleeps again, %llu pages and %ld bytes left", (unsigned long long)nv_mem_pages(), nv_big_bytes());
        nx.at = was;
    }
    if (!strcmp(what, "start") || !strncmp(what, "failing", 7)) ran = t_rounds(what);
    for (unsigned i = 0; i < sizeof tab / sizeof *tab; i++) {
        if (strcmp(what, tab[i].n) && (!tab[i].g || strcmp(what, tab[i].g))) continue;
        if (tab[i].f == t_edu && (!nx.d || nx.id_vendor != 0x1234)) { T(0, "edu: not in the card's place"); break; }
        ran = 1;
        uint64_t t0 = clock_us();
        long r = nv_enter(tab[i].n, CX_TASK, tab[i].g ? 60 : tab[i].f == t_edu ? 20 : 1, tab[i].f, 0, 0);
        if (tab[i].f == t_edu) { nv_irq_stop(); nv_irq_test = 0; }
        long want = tab[i].f == t_fault ? -EFAULT : tab[i].f == t_limit || tab[i].f == t_loop || tab[i].f == t_spin ? -ETIMEDOUT : 0;
        if (want) T(r == want && nx.down, "%s ended by itself with %ld after %llu ms, the driver is down", tab[i].n, r, (unsigned long long)((clock_us() - t0) / 1000));
        else if (r) T(0, "%s ended with %ld after %llu ms", tab[i].n, r, (unsigned long long)((clock_us() - t0) / 1000));
    }
    if (t) ptext_printf(t, "%s\n", !ran ? "no such test" : bad ? "not all passed" : "all passed");
    NVLOG(bad ? KLOG_ERR : KLOG_INFO, "test %s: %d ok, %d failed", what, good, bad);
    out = 0;
    return !ran ? -EINVAL : bad ? -EIO : 0;
}
