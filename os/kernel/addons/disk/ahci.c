/* ahci.c -- THE MODULE ahci (ahci.ko): AHCI SATA disks (QEMU's ich9-ahci, the
 * test laptop's AMD FCH AHCI 1.3).  In the core's own image
 * (bootmods.h): blk_init loads it by name.
 *
 * One command slot per port, every command waited for with a clock.h
 * timeout.  a task SLEEPS while its command runs (the big
 * kernel lock and its CPU go to other tasks and programs); whoever sees the
 * command end reaps it (cmd_run, port_get); the controller's MSI wakes CPU
 * 0's halt when one ends (ahci.irq=0: the 1 kHz tick).  The main loop, AP
 * jobs and ahci.sleep=0 spin as before.  Per controller: BIOS/OS handoff, HBA
 * reset, AHCI mode on.  Per port with an ATA disk: stop, command list and
 * FIS area, spin-up, wait for the link (COMRESET if it does not come up),
 * start, IDENTIFY.  Reads and writes are READ/WRITE DMA EXT with up to 16
 * PRDs of 64 KiB (1 MiB per command); a buffer the HBA cannot reach (above
 * 4 GiB without 64-bit addressing, or odd-aligned) goes through a bounce
 * buffer.  A failed or timed-out command resets the port (COMRESET) and is
 * retried once.  Each disk is registered as sdX through blk_register. */
#include "blk.h"
#include "pci.h"
#include "clock.h"
#include "task.h"
#include "klib.h"
#include "debug.h"
#include "disk_int.h"
#include "irq.h"
#include "module.h"
#include "bootmods.h"      /* MOD_F_STAYS */

/* HBA registers (dword index) */
#define CAP   0
#define GHC   1
#define IS_   2
#define PI    3
#define CAP2  9
#define BOHC  10
/* port registers (dword index inside the port's 0x80 bytes) */
#define PCLB  0
#define PCLBU 1
#define PFB   2
#define PFBU  3
#define PIS   4
#define PIE   5
#define PCMD  6
#define PTFD  8
#define PSIG  9
#define PSSTS 10
#define PSCTL 11
#define PSERR 12
#define PCI_  14

#define CMD_ST  0x0001
#define CMD_SUD 0x0002
#define CMD_POD 0x0004
#define CMD_FRE 0x0010
#define CMD_FR  0x4000
#define CMD_CR  0x8000

#define NPRD 16
#define CHUNK_SECT 2048                /* 1 MiB per command */

struct ahba;
struct aport {
    blk_dev dev;
    volatile uint32_t *r;
    uint8_t *clb, *fb, *ct, *bounce;
    int s64;
    int no;
    struct ahba *h;
    /* the one command slot.  busy 0: free; 1: taken,
     * its owner is running (it fills the table, or spins on the command);
     * 2: a command in flight whose owner sleeps: whoever sees it end (its
     * owner's condition, a task that wants the port, the main loop) reaps it:
     * the result goes to *a_rc / *a_done and the port is free */
    kspinlock lk;
    volatile int busy;
    volatile uint32_t pis_seen;   /* PxIS bits the interrupt's ack cleared (a task file error among them) */
    int *a_rc;
    volatile int *a_done;
    int64_t a_end;                /* ms: timed out after */
    uint64_t a_min_us;            /* ahci.slow_*: not done before (tests) */
    uint8_t a_cmd;
    uint64_t a_lba;
};
/* a controller, for its MSI (a finished command wakes CPU 0's
 * halt at once instead of at the next 1 ms tick) */
struct ahba {
    volatile uint32_t *a;
    const struct pci_dev *pd;
    struct aport *ports[32];
    int irq;                      /* 0 not tried yet, 1 on, -1 polling */
};
/* the port interrupts: D2H register, PIO setup, DMA setup, set device bits FIS; overflow, interface
 * and host bus errors, task file error (no PhyRdy/connect changes: PxIS cannot clear those) */
#define PIE_MASK 0x7D00000Fu

static int64_t now_ms(void) { return (int64_t)clock_ms(); }

static int wait_clear(volatile uint32_t *reg, uint32_t bits, int ms)
{
    int64_t end = now_ms() + ms;
    while (*reg & bits) {
        if (now_ms() > end) return -ETIMEDOUT;
        __asm__ volatile ("pause");
    }
    return 0;
}

static void port_stop(volatile uint32_t *r)
{
    r[PCMD] &= ~(uint32_t)CMD_ST;
    wait_clear(&r[PCMD], CMD_CR, 500);
    r[PCMD] &= ~(uint32_t)CMD_FRE;
    wait_clear(&r[PCMD], CMD_FR, 500);
}

/* The link is up: PxSERR is cleared now, not only before.  While its X bit (a device announced itself) is set, the
 * controller holds back the device's first answer and PxTFD stays 7F, busy for ever.  AMD's controllers and QEMU let it
 * through; Intel's do not (the test PC, no drive, the rescue screen). */
static int link_up(volatile uint32_t *r, int ms)
{
    int64_t end = now_ms() + ms;
    while ((r[PSSTS] & 0xF) != 3) {
        if (now_ms() > end) return 0;
        __asm__ volatile ("pause");
    }
    r[PSERR] = 0xFFFFFFFF;
    return 1;
}

static void comreset(volatile uint32_t *r)
{
    r[PSCTL] = (r[PSCTL] & ~0xFu) | 1;
    delay_us(2000);
    r[PSCTL] &= ~0xFu;
}

/* bring a port to "started": 0, or -ENODEV when no disk answers */
static int port_start(struct aport *p)
{
    volatile uint32_t *r = p->r;
    port_stop(r);
    uint64_t clb = (uintptr_t)p->clb, fb = (uintptr_t)p->fb;
    r[PCLB] = (uint32_t)clb; r[PCLBU] = (uint32_t)(clb >> 32);
    r[PFB] = (uint32_t)fb; r[PFBU] = (uint32_t)(fb >> 32);
    r[PSERR] = 0xFFFFFFFF;
    r[PIS] = 0xFFFFFFFF;
    r[PIE] = 0;
    r[PCMD] |= CMD_FRE | CMD_SUD | CMD_POD;
    if (!link_up(r, 1000)) {
        comreset(r);
        if (!link_up(r, 1500)) return -ENODEV;
    }
    if (wait_clear(&r[PTFD], 0x88, 5000)) {          /* BSY | DRQ */
        comreset(r);
        link_up(r, 1500);
        if (wait_clear(&r[PTFD], 0x88, 5000)) return -ETIMEDOUT;
    }
    r[PSERR] = 0xFFFFFFFF;
    r[PIS] = 0xFFFFFFFF;
    if (p->h && p->h->irq == 1) r[PIE] = PIE_MASK;
    r[PCMD] |= CMD_ST;
    return 0;
}

extern uint64_t ahci_cmds, ahci_wait_us, ahci_spin_us, ahci_sleep_us;     /* blk.c: linux.ko's cpu0 line */
/* ahci.slow_us=N ahci.slow_mbps=M make each command last at
 * least N us + its bytes at M MB/s, so QEMU behaves like the test laptop's hard
 * disk (~0.5 ms a command, ~100 MB/s); QEMU's own I/O throttling stalls the
 * CPU inside register reads instead */
static uint32_t slow_us, slow_mbps, slow_flush_ms;
static int slow_read;

/* the command in slot 0 started: table, PRDs, PxCI.  0, or -ETIMEDOUT (the
 * device stayed busy) */
static int cmd_start(struct aport *p, uint8_t cmd, uint64_t lba, uint32_t count, void *buf, uint32_t bytes, int wr)
{
    volatile uint32_t *r = p->r;
    uint8_t *ct = p->ct;
    memset(ct, 0, 128 + NPRD * 16);
    uint8_t *f = ct;
    f[0] = 0x27; f[1] = 0x80; f[2] = cmd;
    f[4] = (uint8_t)lba; f[5] = (uint8_t)(lba >> 8); f[6] = (uint8_t)(lba >> 16);
    f[7] = 0x40;
    f[8] = (uint8_t)(lba >> 24); f[9] = (uint8_t)(lba >> 32); f[10] = (uint8_t)(lba >> 40);
    f[12] = (uint8_t)count; f[13] = (uint8_t)(count >> 8);
    int nprd = 0;
    uint64_t a = (uintptr_t)buf;
    while (bytes) {
        uint32_t n = bytes > 65536 ? 65536 : bytes;
        uint32_t *e = (uint32_t *)(ct + 128 + nprd * 16);
        e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32); e[2] = 0; e[3] = n - 1;
        a += n; bytes -= n; nprd++;
    }
    uint32_t *h = (uint32_t *)p->clb;
    h[0] = 5 | (wr ? 1u << 6 : 0) | (uint32_t)nprd << 16;
    h[1] = 0;
    h[2] = (uint32_t)(uintptr_t)ct; h[3] = (uint32_t)((uintptr_t)ct >> 32);
    __asm__ volatile ("mfence" ::: "memory");
    if (wait_clear(&r[PTFD], 0x88, 5000)) return -ETIMEDOUT;
    r[PIS] = 0xFFFFFFFF;
    p->pis_seen = 0;
    r[PCI_] = 1;
    return 0;
}

/* one command in slot 0, polled (the boot's IDENTIFY, the panic path):
 * 0, -EIO (device error) or -ETIMEDOUT */
static int issue1(struct aport *p, uint8_t cmd, uint64_t lba, uint32_t count, void *buf, uint32_t bytes, int wr)
{
    volatile uint32_t *r = p->r;
    if (cmd_start(p, cmd, lba, count, buf, bytes, wr)) return -ETIMEDOUT;
    /* nothing else may use the port while the command runs
     * (one command slot, one command table: another command written meanwhile
     * swaps the buffers under it -- wrong data written and read on the
     * test laptop).  that is what busy guards; this polled form is
     * only for the boot and the panic path */
    int64_t end = now_ms() + 10000, beat_at = now_ms() + 20;
    for (;;) {
        uint32_t is = r[PIS];
        if (is & (1u << 30)) break;                   /* task file error */
        if (!(r[PCI_] & 1)) {
            if (r[PTFD] & 1) break;
            r[PIS] = is;
            return 0;
        }
        int64_t t = now_ms();
        if (t > end) return -ETIMEDOUT;
        if (t > beat_at) { debug_heartbeat(); beat_at = t + 20; }
        __asm__ volatile ("pause");
    }
    klog(KLOG_ERR, "ahci: %s command %02x lba %llu failed tfd %08x serr %08x", p->dev.name, cmd,
         (unsigned long long)lba, r[PTFD], r[PSERR]);
    return -EIO;
}

static int recover(struct aport *p)
{
    klog(KLOG_WARN, "ahci: %s port %d reset", p->dev.name, p->no);
    blk_note_trouble(&p->dev, "port reset");          /* the updater checks what it wrote */
    port_stop(p->r);
    comreset(p->r);
    return port_start(p);
}

/* the running command finished?  With p->lk held.  1: it did (failed or
 * timed out too: then the port was reset first, so nothing DMAs into its
 * buffer afterwards), its owner has the result and the port is free */
static int reap(struct aport *p)
{
    volatile uint32_t *r = p->r;
    uint32_t is = r[PIS] | p->pis_seen;
    int rc;
    if (is & (1u << 30)) rc = -EIO;                   /* task file error */
    else if (!(r[PCI_] & 1)) { if (p->a_min_us && clock_us() < p->a_min_us) return 0; rc = (r[PTFD] & 1) ? -EIO : 0; }
    else if (now_ms() > p->a_end) rc = -ETIMEDOUT;
    else return 0;
    if (rc) {
        klog(KLOG_ERR, "ahci: %s command %02x lba %llu %s tfd %08x serr %08x", p->dev.name, p->a_cmd,
             (unsigned long long)p->a_lba, rc == -EIO ? "failed" : "timed out", r[PTFD], r[PSERR]);
        recover(p);
    } else r[PIS] = is;
    p->pis_seen = 0;
    if (p->h && p->h->irq == 1) p->h->a[IS_] = 1u << p->no;   /* the next command's MSI comes */
    *p->a_rc = rc;
    *p->a_done = 1;
    p->busy = 0;
    return 1;
}

/* may this caller sleep on the disk? A task, unless
 * ahci.sleep=0 (the old way: spin) */
static int sleepy(void)
{
    static int on = 1;
    static uint64_t read_ms;
    if (task_in_main()) return 0;
    uint64_t t = clock_ms();
    if (!read_ms || t - read_ms > 2000) { read_ms = t | 1; on = (int)kcmdline_int("ahci.sleep", 1); }
    return on;
}

static int port_free(void *arg)
{
    struct aport *p = arg;
    kspin_lock(&p->lk);
    if (p->busy == 2) reap(p);
    int f = !p->busy;
    kspin_unlock(&p->lk);
    return f;
}

/* take the port (busy 1): a running command reaped once it is done; meanwhile
 * a task sleeps (sl), anything else spins */
static void port_get(struct aport *p, int sl)
{
    uint64_t t0 = 0, s0 = 0, hl = 0;
    for (;;) {
        kspin_lock(&p->lk);
        if (p->busy == 2) reap(p);
        if (!p->busy) {
            p->busy = 1;
            kspin_unlock(&p->lk);
            if (t0) __atomic_add_fetch(&ahci_spin_us, clock_us() - t0 - hl, __ATOMIC_RELAXED);
            if (t0 && smp_cpu_index() == 0) task_main_waited("a busy disk port", clock_us() - t0);
            if (hl) __atomic_add_fetch(&ahci_sleep_us, hl, __ATOMIC_RELAXED);
            if (s0) __atomic_add_fetch(&ahci_sleep_us, clock_us() - s0, __ATOMIC_RELAXED);
            return;
        }
        kspin_unlock(&p->lk);
        if (sl) {
            if (!s0) s0 = clock_us();
            if (!task_io_wait(port_free, p, 0)) continue;
        }
        if (!t0) t0 = clock_us();
        debug_heartbeat();
        hl += task_main_disk_halt();  /* the main loop: halted, the big lock let go; else a pause */
    }
}

static void port_put(struct aport *p)
{
    kspin_lock(&p->lk);
    p->busy = 0;
    kspin_unlock(&p->lk);
}

static void irq_setup(struct ahba *h);
struct cwait { struct aport *p; volatile int *done; };
static int cmd_done(void *arg)
{
    struct cwait *w = arg;
    if (*w->done) return 1;
    struct aport *p = w->p;
    kspin_lock(&p->lk);
    if (!*w->done && p->busy == 2 && p->a_done == w->done) reap(p);
    kspin_unlock(&p->lk);
    return *w->done;
}

/* a command on the port the caller took (port_get); the port is free again
 * when it returns.  sl: the caller sleeps while the disk works (after a
 * short spin: a fast disk or the drive's cache is done before a sleep pays
 * off), else it spins.  Never returns before the command ended or the port
 * was reset: the buffer is the caller's again. */
#define SPIN_US 40
static int cmd_run(struct aport *p, uint8_t cmd, uint64_t lba, uint32_t count, void *buf, uint32_t bytes, int wr, int sl)
{
    if (!slow_read) {
        slow_read = 1;
        slow_us = (uint32_t)kcmdline_int("ahci.slow_us", 0);
        slow_mbps = (uint32_t)kcmdline_int("ahci.slow_mbps", 0);
        slow_flush_ms = (uint32_t)kcmdline_int("ahci.slow_flush_ms", 0);   /* a FLUSH CACHE lasts this long */
    }
    uint64_t t0 = clock_us();
    if (cmd_start(p, cmd, lba, count, buf, bytes, wr)) {
        port_put(p);
        return -ETIMEDOUT;
    }
    volatile int done = 0;
    int rc = 0;
    kspin_lock(&p->lk);
    p->a_rc = &rc;
    p->a_done = &done;
    p->a_end = now_ms() + (cmd == 0xEA ? 30000 : 10000);
    p->a_min_us = slow_us || slow_mbps || (cmd == 0xEA && slow_flush_ms) ?
                  t0 + slow_us + (slow_mbps ? bytes / slow_mbps : 0) + (cmd == 0xEA ? slow_flush_ms * 1000ull : 0) : 0;
    p->a_cmd = cmd;
    p->a_lba = lba;
    kspin_unlock(&p->lk);
    __atomic_add_fetch(&ahci_cmds, 1, __ATOMIC_RELAXED);
    uint64_t spin_to = sl ? (p->a_min_us > t0 + SPIN_US ? t0 : t0 + SPIN_US) : ~0ull, beat = t0, hl = 0;
    for (;;) {
        kspin_lock(&p->lk);
        reap(p);
        kspin_unlock(&p->lk);
        if (done) break;
        uint64_t t = clock_us();
        if (t >= spin_to) break;
        if (t - beat > 20000) { debug_heartbeat(); beat = t; }
        if (t - t0 > SPIN_US) hl += task_main_disk_halt();   /* the main loop: halted, the big lock let go; else a pause */
        else __asm__ volatile ("pause");
    }
    uint64_t t1 = clock_us();
    __atomic_add_fetch(&ahci_spin_us, t1 - t0 - hl, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ahci_sleep_us, hl, __ATOMIC_RELAXED);
    if (!sl && smp_cpu_index() == 0) task_main_waited(cmd == 0xEA ? "a FLUSH CACHE" : wr ? "a disk write" : "a disk read", t1 - t0);
    if (!done) {
        /* sleep: anyone may reap it from here (busy 2) */
        if (p->h && !p->h->irq) irq_setup(p->h);
        kspin_lock(&p->lk);
        if (!done) p->busy = 2;
        kspin_unlock(&p->lk);
        struct cwait w = { p, &done };
        while (!done)
            if (task_io_wait(cmd_done, &w, p->a_min_us > clock_us() ? p->a_min_us : 0)) {
                /* cannot sleep after all: spin */
                debug_heartbeat();
                __asm__ volatile ("pause");
            }
        __atomic_add_fetch(&ahci_sleep_us, clock_us() - t1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&ahci_wait_us, clock_us() - t0, __ATOMIC_RELAXED);
    return rc;
}

/* the port reset by its owner (a retry) */
static int port_reset(struct aport *p)
{
    port_get(p, sleepy());
    int rc = recover(p);
    port_put(p);
    return rc;
}

static int rw(blk_dev *d, uint64_t lba, uint32_t count, void *buf, int wr)
{
    struct aport *p = d->drv;
    uint8_t *b = buf;
    while (count) {
        uint32_t n = count > CHUNK_SECT ? CHUNK_SECT : count;
        uint64_t a = (uintptr_t)b;
        int direct = !(a & 1) && (p->s64 || a + (uint64_t)n * 512 <= 0x100000000ull);
        if (!direct && n > 128) n = 128;              /* the 64 KiB bounce buffer */
        void *io = direct ? b : p->bounce;
        /* through the bounce buffer nothing sleeps: the port is
         * held from the copy in to the copy out, so no other command uses it */
        int sl = direct && sleepy();
        int rc = -EIO, fk = wr ? blk_fault_take(d, lba, n) : 0;   /* QEMU test faults */
        if (fk == 2) { lba += n; count -= n; b += (size_t)n * 512; continue; }
        for (int tries = 0; tries < 2 && rc; tries++) {
            /* a real failure reset the port already (reap); a test fault resets it here */
            if (tries && fk == 1 && port_reset(p)) break;
            if (fk == 1 && !tries) { rc = -ETIMEDOUT; continue; }
            port_get(p, sl);
            if (!direct && wr) memcpy(io, b, (size_t)n * 512);
            rc = cmd_run(p, wr ? 0x35 : 0x25, lba, n, io, n * 512, wr, sl);
            if (!rc && !direct && !wr) memcpy(b, io, (size_t)n * 512);   /* no sleep since the command ended */
        }
        if (rc) return rc;
        lba += n; count -= n; b += (size_t)n * 512;
    }
    return 0;
}

static int a_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf) { return rw(d, lba, count, buf, 0); }
static int a_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf) { return rw(d, lba, count, (void *)buf, 1); }
/* FLUSH CACHE (a hard disk with a full write cache takes 100+ ms);
 * like every command, a task sleeps on it */
static int a_flush(blk_dev *d)
{
    struct aport *p = d->drv;
    int rc = -EIO;
    for (int tries = 0; tries < 2 && rc; tries++) {
        int sl = sleepy();
        port_get(p, sl);
        rc = cmd_run(p, 0xEA, 0, 0, 0, 0, 0, sl);
    }
    return rc;
}

/* the controller's MSI wakes CPU 0's halt when a command
 * ends (the irq poller's ack clears the ports' PxIS; reap reads what it
 * cleared from pis_seen).  Tried at the first sleep (the entry area is up
 * by then); ahci.irq=0 or no MSI: CPU 0's 1 kHz tick sees it instead. */
static int ahci_ack(void *arg)
{
    struct ahba *h = arg;
    uint32_t is = h->a[IS_];
    if (!is) return 0;
    for (int i = 0; i < 32; i++) {
        struct aport *p = h->ports[i];
        if (!(is & (1u << i)) || !p) continue;
        uint32_t v = p->r[PIS];
        p->pis_seen |= v;
        p->r[PIS] = v;
    }
    h->a[IS_] = is;
    return 1;
}

static void irq_setup(struct ahba *h)
{
    h->irq = -1;
    if (!kcmdline_int("ahci.irq", 1) || irq_request(h->pd, ahci_ack, h, "ahci", 0, IRQ_F_NO_INTX) < 0) return;
    h->irq = 1;
    for (int i = 0; i < 32; i++)
        if (h->ports[i]) h->ports[i]->r[PIE] = PIE_MASK;
    h->a[GHC] |= 2u;                                  /* interrupts on */
}

/* the panic path's write (crashrec.c): interrupts off, the other
 * CPUs halted, so no lock is taken (a halted CPU may hold the port's) and
 * nothing yields.  A command a halted CPU left running gets 3 s to finish
 * (its command table is reused only after that); then one polled write in
 * slot 0 and a FLUSH CACHE.  buf must be DMA-able (the kernel image's bss). */
static int a_panic_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    if (!count || count > 128) return -EINVAL;
    struct aport *p = (struct aport *)d;
    if (!p->s64 && (uint64_t)(uintptr_t)buf + count * 512ull > 0x100000000ull) return -EINVAL;
    if (wait_clear(&p->r[PCI_], 1, 3000)) return -EBUSY;
    int rc = issue1(p, 0x35, lba, count, (void *)buf, count * 512, 1);
    if (!rc) rc = issue1(p, 0xEA, 0, 0, 0, 0, 0);
    return rc;
}

static const struct blk_ops aops = { a_read, a_write, a_flush, a_panic_write };

static void idstr(const uint16_t *id, int w0, int nw, char *out)
{
    int n = 0;
    for (int w = w0; w < w0 + nw; w++) { out[n++] = (char)(id[w] >> 8); out[n++] = (char)id[w]; }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    int s = 0;
    while (out[s] == ' ') s++;
    if (s) memmove(out, out + s, (size_t)(n - s + 1));
}

/* the per-port DMA areas; 0 when out of memory */
static struct aport *port_alloc(struct ahba *h, volatile uint32_t *abar, int no, int s64)
{
    struct aport *p = kzalloc(sizeof *p);
    if (!p) return 0;
    p->h = h;
    p->r = (volatile uint32_t *)((volatile uint8_t *)abar + 0x100 + no * 0x80);
    p->no = no; p->s64 = s64;
    p->clb = dma_alloc(1024, 1024);
    p->fb = dma_alloc(256, 256);
    p->ct = dma_alloc(128 + NPRD * 16, 128);
    p->bounce = dma_alloc(65536, 4096);
    if (!p->clb || !p->fb || !p->ct || !p->bounce) {
        dma_free(p->clb, 1024); dma_free(p->fb, 256); dma_free(p->ct, 128 + NPRD * 16); dma_free(p->bounce, 65536);
        kmfree(p);
        return 0;
    }
    return p;
}

static void port_drop(struct aport *p)
{
    if (p->h && p->h->ports[p->no] == p) p->h->ports[p->no] = 0;
    port_stop(p->r);
    dma_free(p->clb, 1024); dma_free(p->fb, 256); dma_free(p->ct, 128 + NPRD * 16); dma_free(p->bounce, 65536);
    kmfree(p);
}

/* a port whose link is up: start it, IDENTIFY, register the disk */
static void port_finish(struct aport *p)
{
    volatile uint32_t *r = p->r;
    int no = p->no;
    link_up(r, 0);
    if (wait_clear(&r[PTFD], 0x88, 5000)) {          /* BSY | DRQ */
        comreset(r);
        link_up(r, 1500);
        if (wait_clear(&r[PTFD], 0x88, 5000)) {
            klog(KLOG_WARN, "ahci: port %d stays busy (tfd %08x)", no, r[PTFD]);
            port_drop(p);
            return;
        }
    }
    r[PSERR] = 0xFFFFFFFF;
    r[PIS] = 0xFFFFFFFF;
    r[PCMD] |= CMD_ST;
    uint32_t sig = r[PSIG];
    if (sig != 0x00000101) {
        klog(KLOG_INFO, "ahci: port %d signature %08x: not a disk", no, sig);
        port_drop(p);
        return;
    }
    uint16_t *id = (uint16_t *)p->bounce;
    strlcpy(p->dev.name, "sd?", sizeof p->dev.name);
    if (issue1(p, 0xEC, 0, 0, id, 512, 0)) {
        klog(KLOG_ERR, "ahci: port %d does not say what it is (tfd %08x serr %08x is %08x cmd %08x)", no, r[PTFD], r[PSERR], r[PIS], r[PCMD]);
        port_drop(p);
        return;
    }
    uint64_t secs = (id[83] & (1u << 10)) ? get_le64(&id[100]) : get_le32(&id[60]);
    uint32_t ss = 512;
    if ((id[106] & 0xC000) == 0x4000 && (id[106] & (1u << 12)))
        ss = get_le32(&id[117]) * 2;
    blk_dev *d = &p->dev;
    d->bus = BLK_BUS_AHCI;
    d->sector_size = ss;
    d->sectors = secs;
    idstr(id, 27, 20, d->model);
    idstr(id, 10, 10, d->serial);
    d->ops = &aops;
    d->drv = p;
    /* the serial number stays in blk_dev (blk.h) but out of the log, which
     * the netboot server keeps and shows */
    klog(KLOG_INFO, "ahci: port %d disk \"%s\" %llu sectors, lba48 %d, %s Gb/s", no, d->model,
         (unsigned long long)secs, !!(id[83] & (1u << 10)),
         ((r[PSSTS] >> 4) & 0xF) == 3 ? "6" : ((r[PSSTS] >> 4) & 0xF) == 2 ? "3" : "1.5");
    p->h->ports[no] = p;
    if (blk_register(d)) port_drop(p);
}

/* wait (all ports at once) until every port's link is up, or ms pass */
static void wait_links(struct aport **ps, int np, int ms)
{
    int64_t end = now_ms() + ms;
    for (;;) {
        int down = 0;
        for (int i = 0; i < np; i++) if (ps[i] && (ps[i]->r[PSSTS] & 0xF) != 3) down++;
        if (!down || now_ms() > end) return;
        __asm__ volatile ("pause");
    }
}

static void hba_init(const struct pci_dev *pd)
{
    pci_enable(pd, PCI_EN_MEM | PCI_EN_MASTER);
    volatile uint32_t *a = (volatile uint32_t *)pci_map_bar(pd, 5);
    if (!a) return;
    uint32_t cap = a[CAP];
    klog(KLOG_INFO, "ahci: %02x:%02x.%d %04x:%04x abar %llx version %x cap %08x ports %08x", pd->bus, pd->dev,
         pd->fn, pd->vendor, pd->device, (unsigned long long)pd->bar[5], a[4], cap, a[PI]);
    a[GHC] |= 1u << 31;                               /* AHCI mode */
    if (a[CAP2] & 1) {                                /* BIOS/OS handoff */
        a[BOHC] |= 2;
        int64_t end = now_ms() + 50;
        while ((a[BOHC] & 1) && now_ms() < end) { }
        if (a[BOHC] & 0x10) { end = now_ms() + 2000; while ((a[BOHC] & 1) && now_ms() < end) { } }
    }
    struct ahba *h = kzalloc(sizeof *h);           /* for the MSI */
    if (!h) return;
    h->a = a;
    h->pd = pd;
    uint32_t pi = a[PI];
    int64_t t0 = now_ms();
    a[GHC] |= 1;                                      /* HBA reset */
    if (wait_clear(&a[GHC], 1, 1000)) klog(KLOG_WARN, "ahci: HBA reset timed out");
    a[GHC] |= 1u << 31;
    a[GHC] &= ~2u;                                    /* no interrupts: we poll */
    if (!a[PI]) a[PI] = pi;                           /* some HBAs want PI written back */
    a[IS_] = 0xFFFFFFFF;
    /* every port at once: spin up and power on, then wait for the links
     * together (an empty port costs no more than the slowest disk) */
    struct aport *ps[32];
    int np = 0;
    for (int i = 0; i < 32; i++) {
        if (!(a[PI] & (1u << i))) continue;
        struct aport *p = port_alloc(h, a, i, !!(cap & (1u << 31)));
        if (!p) continue;
        volatile uint32_t *r = p->r;
        port_stop(r);
        uint64_t clb = (uintptr_t)p->clb, fb = (uintptr_t)p->fb;
        r[PCLB] = (uint32_t)clb; r[PCLBU] = (uint32_t)(clb >> 32);
        r[PFB] = (uint32_t)fb; r[PFBU] = (uint32_t)(fb >> 32);
        r[PSERR] = 0xFFFFFFFF;
        r[PIS] = 0xFFFFFFFF;
        r[PIE] = 0;
        r[PCMD] |= CMD_FRE | CMD_SUD | CMD_POD;
        ps[np++] = p;
    }
    wait_links(ps, np, 300);
    /* links still down: one COMRESET for all of them, then up to 1 s more */
    int again = 0;
    for (int i = 0; i < np; i++)
        if ((ps[i]->r[PSSTS] & 0xF) != 3) { ps[i]->r[PSCTL] = (ps[i]->r[PSCTL] & ~0xFu) | 1; again = 1; }
    if (again) {
        delay_us(2000);
        for (int i = 0; i < np; i++)
            if ((ps[i]->r[PSSTS] & 0xF) != 3) ps[i]->r[PSCTL] &= ~0xFu;
        wait_links(ps, np, 1000);
    }
    for (int i = 0; i < np; i++) {
        if ((ps[i]->r[PSSTS] & 0xF) == 3) port_finish(ps[i]);
        else port_drop(ps[i]);
    }
    klog(KLOG_INFO, "ahci: %02x:%02x.%d ready in %lld ms", pd->bus, pd->dev, pd->fn, (long long)(now_ms() - t0));
}

/* finds its controllers itself: they are wanted now, not at the autoload */
static int ahci_mod_init(struct module *self)
{
    (void)self;
    for (int i = 0;; i++) {
        const struct pci_dev *pd = pci_find_class(0x01, 0x06, 0x01, i);
        if (!pd) return 0;
        hba_init(pd);
    }
}

MOD_INFO_BEGIN("ahci", "1.0", "AHCI SATA disks")
    .init = ahci_mod_init,
    .flags = MOD_F_STAYS,
MOD_INFO_END
