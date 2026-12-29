/* debug.c -- the kernel log (levels, "[SSSSS.mmm] " timestamps, the 256 KB
 * ring, dmesg), the kernel command line, per-CPU
 * IST stacks, the boot stack's guard page, boot self-tests, the hang
 * watchdog and its NMI, and (DEBUG builds only) the deliberate crash
 * triggers.  See debug.h.
 *
 * Provider.
 *
 * THE LOG.  Every byte of the log goes through here: dbg_putc (io.h) calls
 * klog_putc for each character before it writes it to COM1, and klog()
 * formats whole lines.  At the first character of each line the prefix
 * "[SSSSS.mmm] " goes into the ring and to COM1, and a record {seq,
 * time, level, CPU, offset, length} is opened for dmesg.  klog() lines above
 * the console level (KLOG_DEBUG by default) go to the ring and dmesg only.
 * One spinlock covers the ring, the records and COM1, so whole klog() lines
 * never interleave; it is skipped when this CPU already holds it (an NMI
 * that logs) and broken after a bounded wait in the panic path.
 *
 * THE WATCHDOG runs on an application processor (smp_spawn_ap) that sleeps
 * on its own local-APIC timer (50 ms) and watches the heartbeat kloop_step
 * bumps on CPU 0; see debug_watchdog_start below. */
#include "debug.h"
#include "debug_int.h"
#include "klib.h"
#include "task.h"
#include "clock.h"
#include "io.h"
#include "smp.h"
#include "net.h"
#include "vfs.h"
#include "input.h"
#include "module.h"
#include "modlive.h"       /* mod_addr_format */
#include "modset.h"        /* mod_core_id */
#include "names.h"
#include "proc.h"
#include "livepatch.h"     /* livepatch_nmi */
#include "trywd.h"         /* a new core's try before the desktop */
#include "mem.h"           /* kalloc (debug_ap_reserve) */
#include "ptext.h"         /* /proc/ksyms */
#include "bootinfo.h"
#include "klogmirror.h"    /* image-root: the log where a warm restart keeps it */

volatile int debug_panic_cpu = -1;
volatile uint32_t debug_wd_fired;
volatile uint64_t debug_wd_stall_ms;

/* =================================================================== log */
#define RING_MASK (KLOG_RING_BYTES - 1)
#define NREC      8192
#define REC_OPEN  0xFFFFu

struct lrec {
    uint32_t off;            /* ring offset of the text (after the prefix) */
    uint32_t ts_ms;
    uint8_t  level, cpu;
    uint16_t len;            /* REC_OPEN while the line is being written */
};

static char ring[KLOG_RING_BYTES];
static volatile uint32_t ring_head;      /* bytes ever written */
static struct lrec recs[NREC];
static volatile uint32_t rec_next;       /* sequence number of the next line */
static uint32_t rec_open;                /* the char path's open line */
static uint32_t clear_seq;
static int at_bol = 1;
static int first_prefix = 1;
static int con_level = KLOG_INFO;
static uint32_t con_lines;
static volatile uint32_t last_ts;
static kspinlock log_lk = KSPINLOCK_INIT;
static volatile int log_owner = -1;
static volatile int log_panic;

static void com1_wait_putc(char c)
{
    int t = 200000;
    while (!(inb(0x3FD) & 0x20) && --t) { }
    outb(0x3F8, (uint8_t)c);
}

/* sweep3: COM1 without the wait.  Each character went out at the UART's pace:  the test PC's log, 422,000 lines in 8.6
 * hours (most of them the compositor's markers, a dozen lines for each new title of a window), cost it more than a tenth
 * of a CPU that way, and a line took 11 ms from a program's write to /dev/kmsg.  Once the main loop runs, the characters
 * wait in com1_q and go out as the UART takes them, after each line and at every pass of the main loop
 * (klog_com1_drain), never waiting; what does not fit is left out and counted.  Before the main loop, in a panic, and on
 * the character path (dbg_putc writes COM1 itself) it is the old way, everything out first. */
#define COM1_Q 16384u
static char com1_q[COM1_Q];
static uint32_t com1_qh, com1_qt;       /* characters put in, sent: ever */
static uint32_t com1_lost, com1_lost_said;
static int com1_fifo;                   /* the UART's 16-byte FIFO: 0 not looked yet, 1 on, -1 none */
uint32_t task_passes(void);             /* task.c */

static void com1_flush(void)            /* log lock held: all of it, waiting */
{
    while (com1_qh != com1_qt) com1_wait_putc(com1_q[com1_qt++ % COM1_Q]);
}

static void com1_putc(char c)
{
    if (log_panic || !task_passes()) {
        com1_flush();
        com1_wait_putc(c);
        return;
    }
    if (com1_qh - com1_qt >= COM1_Q) { com1_lost++; return; }
    com1_q[com1_qh++ % COM1_Q] = c;
}

/* log lock held: what the UART takes now */
static void com1_push(void)
{
    if (com1_qh == com1_qt) return;
    if (!com1_fifo && (inb(0x3FD) & 0x20)) {            /* nothing waits in the UART: turn its FIFO on */
        outb(0x3FA, 0x07);
        com1_fifo = (inb(0x3FA) & 0xC0) == 0xC0 ? 1 : -1;
    }
    while (com1_qh != com1_qt && (inb(0x3FD) & 0x20))
        for (int n = com1_fifo > 0 ? 16 : 1; n-- && com1_qh != com1_qt; )
            outb(0x3F8, (uint8_t)com1_q[com1_qt++ % COM1_Q]);
    if (com1_lost != com1_lost_said && COM1_Q - (com1_qh - com1_qt) >= 64) {
        char b[64];
        int n = ksnprintf(b, sizeof b, "\n[COM1: %u characters left out]\n", com1_lost - com1_lost_said);
        com1_lost_said = com1_lost;
        for (int i = 0; i < n; i++) com1_q[com1_qh++ % COM1_Q] = b[i];
    }
}

/* returns 1 if the lock was taken (and must be given back) */
static int log_lock(void)
{
    int me = smp_cpu_index();
    if (log_owner == me) return 0;          /* an NMI on top of our own logging */
    if (log_panic) {
        for (int i = 0; i < 2000000; i++) {
            if (kspin_trylock(&log_lk)) { log_owner = me; return 1; }
            __asm__ volatile ("pause");
        }
        return 0;                           /* a halted CPU holds it: go without */
    }
    kspin_lock(&log_lk);
    log_owner = me;
    return 1;
}

static void log_unlock(int taken)
{
    if (!taken) return;
    log_owner = -1;
    kspin_unlock(&log_lk);
}

void klog_panic_mode(void) { log_panic = 1; }

static uint32_t now_ts(void)
{
    uint32_t t = clock_tsc_hz() ? (uint32_t)clock_ms() : 0;
    uint32_t l = last_ts;
    if (t < l) t = l;                       /* never backwards, across CPUs too */
    last_ts = t;
    return t;
}

/* image-root (klogmirror.h): the same bytes in the area devios.efi reserved, written back to RAM at once, so that the next start
 * finds them after a warm restart (a panic writes all caches back anyway: crashrec.c) */
static struct klog_mirror *klm;
static void klm_put(const char *s, uint32_t n)
{
    uint32_t h = klm->head;
    klm_write(klm, s, n);
    for (uint32_t o = h & ~63u; o < h + n; o += 64)
        __asm__ volatile ("clflush (%0)" : : "r"(klm_text(klm) + (o & (KLM_DATA - 1))) : "memory");
    __asm__ volatile ("clflush (%0)" : : "r"(klm) : "memory");
    __asm__ volatile ("mfence" : : : "memory");
}

static void ring_put(const char *s, uint32_t n)
{
    uint32_t h = ring_head;
    for (uint32_t i = 0; i < n; i++) ring[(h + i) & RING_MASK] = s[i];
    if (klm) klm_put(s, n);
    __atomic_store_n(&ring_head, h + n, __ATOMIC_RELEASE);
}

/* the area devios.efi handed over: the log so far into it, then every new byte */
static void klm_init(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    uint64_t at = *(const volatile uint64_t *)(uintptr_t)KLOG_MIRROR_AT;
    struct klog_mirror *m;
    if (klm || bi->magic != BOOTINFO_MAGIC || !(bi->flags & BI_KLOG) || (at & 4095) || !at || at + KLM_BYTES > 0x100000000ull) return;
    if (!(m = klm_valid((void *)(uintptr_t)at)) || m->writer) return;
    m->writer = 1;
    m->head = 0;
    uint32_t end = ring_head, o = end > KLOG_RING_BYTES ? end - KLOG_RING_BYTES : 0;
    klm = m;
    for (; o < end; o++) klm_put(&ring[o & RING_MASK], 1);
}

static int fmt_prefix(char *p, uint32_t ts)
{
    return ksnprintf(p, 24, "[%5u.%03u] ", ts / 1000, ts % 1000);
}

/* open a line: prefix into the ring (and COM1), a dmesg record */
static void line_open(int level, int cpu, int to_com1)
{
    char p[24];
    uint32_t ts = now_ts();
    int n = fmt_prefix(p, ts);
    if (to_com1) {
        if (first_prefix) com1_putc('\n');  /* stage 2 leaves its line open */
        for (int i = 0; i < n; i++) com1_putc(p[i]);
    }
    first_prefix = 0;
    ring_put(p, (uint32_t)n);
    uint32_t seq = rec_next;
    struct lrec *r = &recs[seq % NREC];
    r->off = ring_head;
    r->ts_ms = ts;
    r->level = (uint8_t)level;
    r->cpu = (uint8_t)cpu;
    r->len = REC_OPEN;
    rec_open = seq;
    __atomic_store_n(&rec_next, seq + 1, __ATOMIC_RELEASE);
}

static void line_close(void)
{
    struct lrec *r = &recs[rec_open % NREC];
    uint32_t len = ring_head - r->off;
    if (len && ring[(ring_head - 1) & RING_MASK] == '\n') len--;
    r->len = (uint16_t)(len > 0xFFFE ? 0xFFFE : len);
}

void klog_putc(char c)
{
    int lk = log_lock();
    if (at_bol) {
        line_open(KLOG_INFO, smp_cpu_index(), 1);
        at_bol = 0;
    }
    com1_flush();                           /* sweep3: dbg_putc writes c to COM1 itself, after this */
    ring_put(&c, 1);
    if (c == '\n') {
        line_close();
        at_bol = 1;
    }
    log_unlock(lk);
}

static void klog_line(int level, const char *s, uint32_t n)
{
    int lk = log_lock();
    int com = level <= con_level;
    if (!at_bol) {                          /* a dbg_print line is open: end it */
        ring_put("\n", 1);
        com1_putc('\n');
        line_close();
        at_bol = 1;
    }
    line_open(level, smp_cpu_index(), com);
    ring_put(s, n);
    ring_put("\n", 1);
    line_close();
    if (com) {
        for (uint32_t i = 0; i < n; i++) com1_putc(s[i]);
        com1_putc('\n');
        con_lines++;
        com1_push();                        /* sweep3 */
    }
    log_unlock(lk);
}

/* sweep3: the main loop's pass: COM1 takes what it can (no wait); nothing when another CPU is logging */
void klog_com1_drain(void)
{
    if (com1_qh == com1_qt || log_owner == smp_cpu_index() || !kspin_trylock(&log_lk)) return;
    log_owner = smp_cpu_index();
    com1_push();
    log_unlock(1);
}

void kvlog(int level, const char *fmt, __builtin_va_list ap)
{
    char buf[640];
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    if (level < KLOG_EMERG) level = KLOG_EMERG;
    if (level > KLOG_DEBUG) level = KLOG_DEBUG;
    int start = 0;
    for (int i = 0; i < n; i++)
        if (buf[i] == '\n') {
            klog_line(level, buf + start, (uint32_t)(i - start));
            start = i + 1;
        }
    if (start < n || n == 0)                    /* the trailing newline is optional */
        klog_line(level, buf + start, (uint32_t)(n - start));
}

void klog(int level, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvlog(level, fmt, ap);
    __builtin_va_end(ap);
}


uint32_t klog_end(void) { return __atomic_load_n(&ring_head, __ATOMIC_ACQUIRE); }
uint32_t klog_lines(void) { return rec_next; }
uint32_t klog_console_lines(void) { return con_lines; }
int  klog_console_level(void) { return con_level; }
void klog_set_console_level(int level) { con_level = KCLAMP(level, KLOG_EMERG, KLOG_DEBUG); }

static uint32_t ring_read(uint32_t *off, char *buf, uint32_t n)
{
    uint32_t end = klog_end(), o = *off;
    if ((int32_t)(end - o) <= 0) return 0;
    if (end - o > KLOG_RING_BYTES) { o = end - KLOG_RING_BYTES; *off = o; }
    uint32_t avail = end - o;
    if (n > avail) n = avail;
    for (uint32_t i = 0; i < n; i++) buf[i] = ring[(o + i) & RING_MASK];
    return n;
}

/* for a reader outside of the core */
uint32_t klog_read(uint32_t *off, char *buf, uint32_t n)
{
    return ring_read(off, buf, n);
}

int dmesg_read(uint32_t *cursor, struct klog_rec *rec, char *text, size_t cap)
{
    uint32_t seq = *cursor, next = __atomic_load_n(&rec_next, __ATOMIC_ACQUIRE);
    if (seq < clear_seq) seq = clear_seq;
    if (next > NREC && seq < next - NREC) seq = next - NREC;
    for (; seq < next; seq++) {
        struct lrec r = recs[seq % NREC];
        if (r.len == REC_OPEN) break;
        if (klog_end() - r.off > KLOG_RING_BYTES) continue;     /* text overwritten */
        rec->seq = seq;
        rec->ts_ms = r.ts_ms;
        rec->level = r.level;
        rec->cpu = r.cpu;
        rec->len = r.len;
        if (cap) {
            uint32_t n = r.len < cap - 1 ? r.len : (uint32_t)cap - 1;
            for (uint32_t i = 0; i < n; i++) text[i] = ring[(r.off + i) & RING_MASK];
            text[n] = 0;
        }
        *cursor = seq + 1;
        return 1;
    }
    *cursor = seq;
    return 0;
}

void dmesg_clear(void) { clear_seq = rec_next; }

int klog_tail(char lines[][160], int max)
{
    uint32_t next = rec_next, first = next > (uint32_t)max ? next - (uint32_t)max : 0;
    int n = 0;
    for (uint32_t s = first; s < next && n < max; s++) {
        struct lrec r = recs[s % NREC];
        if (r.len == REC_OPEN || klog_end() - r.off > KLOG_RING_BYTES) continue;
        int k = ksnprintf(lines[n], 160, "[%5u.%03u] ", r.ts_ms / 1000, r.ts_ms % 1000);
        uint32_t len = r.len;
        if (len > (uint32_t)(159 - k)) len = (uint32_t)(159 - k);
        for (uint32_t i = 0; i < len; i++) {
            char c = ring[(r.off + i) & RING_MASK];
            lines[n][k + i] = (c >= 0x20 && c < 0x7F) ? c : '.';
        }
        lines[n][k + len] = 0;
        n++;
    }
    return n;
}

/* ========================================================= command line */
static char cmd_line[1024];
static char cmd_buf[1024];
static const char *cmd_key[64], *cmd_val[64];
static int cmd_n;
static int cmd_from_fwcfg;

static void cmdline_set(const char *s, size_t n)
{
    if (n >= sizeof cmd_line) n = sizeof cmd_line - 1;
    size_t j = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        char c = s[i];
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if ((unsigned char)c < 0x20) continue;
        cmd_line[j++] = c;
    }
    while (j && cmd_line[j - 1] == ' ') j--;
    cmd_line[j] = 0;
    memcpy(cmd_buf, cmd_line, j + 1);
    cmd_n = 0;
    char *p = cmd_buf;
    while (*p && cmd_n < 64) {
        while (*p == ' ') *p++ = 0;
        if (!*p) break;
        cmd_key[cmd_n] = p;
        cmd_val[cmd_n] = "";
        while (*p && *p != ' ' && *p != '=') p++;
        if (*p == '=') { *p++ = 0; cmd_val[cmd_n] = p; while (*p && *p != ' ') p++; }
        cmd_n++;
    }
}

const char *kcmdline(void) { return cmd_line; }

const char *kcmdline_get(const char *key)
{
    for (int i = cmd_n - 1; i >= 0; i--)            /* the last one wins */
        if (!strcmp(cmd_key[i], key)) return cmd_val[i];
    return 0;
}

int kcmdline_has(const char *key) { return kcmdline_get(key) != 0; }

long kcmdline_int(const char *key, long dflt)
{
    const char *v = kcmdline_get(key);
    if (!v || !*v) return dflt;
    char *end;
    long r = kstrtol(v, &end, 0);
    return end == v ? dflt : r;
}

/* QEMU's fw_cfg, only under a hypervisor (real machines get no stray port
 * writes at 0x510). */
static int fwcfg_ok(void)
{
    static int state;                       /* 0 unknown, 1 yes, 2 no */
    if (state) return state == 1;
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    state = 2;
    if (!(c & (1u << 31))) return 0;
    outw(0x510, 0x0000);
    char sig[4];
    for (int i = 0; i < 4; i++) sig[i] = (char)inb(0x511);
    if (sig[0] == 'Q' && sig[1] == 'E' && sig[2] == 'M' && sig[3] == 'U') state = 1;
    return state == 1;
}

static long fwcfg_read1(const char *name, void *buf, size_t cap)
{
    if (!fwcfg_ok()) return -ENOENT;
    outw(0x510, 0x0019);
    uint8_t b4[4];
    for (int i = 0; i < 4; i++) b4[i] = inb(0x511);
    uint32_t count = get_be32(b4);
    for (uint32_t e = 0; e < count && e < 4096; e++) {
        uint8_t ent[64];
        for (int i = 0; i < 64; i++) ent[i] = inb(0x511);
        ent[63] = 0;
        if (strcmp((const char *)ent + 8, name)) continue;
        uint32_t size = get_be32(ent);
        uint16_t sel = get_be16(ent + 4);
        outw(0x510, sel);
        size_t n = size < cap ? size : cap;
        for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = inb(0x511);
        return (long)n;
    }
    return -ENOENT;
}

/* names.h: a QEMU command line that a tool outside the tree still writes
 * under the old prefix (the release tool's self-build passes the old cmdline
 * name to whichever builder it boots) keeps working for a release */
long kfwcfg_read(const char *name, void *buf, size_t cap)
{
    long n = fwcfg_read1(name, buf, cap);
    size_t l = strlen(NOW_FWCFG_PREFIX);
    if (n == -ENOENT && NAMES_MOVED && !strncmp(name, NOW_FWCFG_PREFIX, l)) {
        char old[64];
        ksnprintf(old, sizeof old, "%s%s", OLD_FWCFG_PREFIX, name + l);
        n = fwcfg_read1(old, buf, cap);
    }
    return n;
}

static void cmdline_apply(void)
{
    long lv = kcmdline_int("loglevel", -1);
    if (lv >= 0) klog_set_console_level((int)lv);
}

/* ============================================================ build id */
static char build_id[64];

const char *debug_build_id(void)
{
    /* from the core's own bytes, never the compile time: __DATE__ here made every
     * build's core differ, so each update waited for a restart as a "new core" */
    if (!build_id[0]) ksnprintf(build_id, sizeof build_id, "dev-%.10s", mod_core_id());
    return build_id;
}

void debug_set_build_id(const char *id)
{
    if (!id || !*id) return;
    strlcpy(build_id, id, sizeof build_id);
    klog(KLOG_INFO, "debug: build id %s", build_id);
}

/* The build number (DeviOS Build 101, 102...): the release tool gives every
 * build it puts live the next number and writes it into the release file
 * ("number=<n>" under "build=<id>"); 0 when there is none (a PC build, a
 * local rebuild, a release file from before the numbers). */
static int build_number;

int debug_build_number(void) { return build_number; }

void debug_set_build_number(int n)
{
    if (n <= 0 || n == build_number) return;
    build_number = n;
    klog(KLOG_INFO, "debug: build number %d", n);
}

/* "DeviOS Build 101", or "DeviOS build <id>" for a build without a number */
const char *debug_build_label(void)
{
    static char b[64];
    if (build_number > 0) ksnprintf(b, sizeof b, "DeviOS Build %d", build_number);
    else ksnprintf(b, sizeof b, "DeviOS build %s", debug_build_id());
    return b;
}

/* Every update counts as a new build: after one is applied with no
 * restart, the updater (pkg.c, update.c; updater.ko finds this through
 * mod_symbol) calls this, so the release file's build= and number= become
 * the running build at once.  Everything that shows the build reads it
 * through debug_build_*() when it draws (Settings > About, About, uname for
 * ring 3, /proc/version, the panic screen); the desktop corner (wm_stats.c)
 * reads the file itself.  1: the build changed, 0: the same, <0: no file.
 * Marker: "update: now DeviOS Build N (id)". */
int debug_build_reload(void)
{
    void *d;
    size_t n;
    char id[64] = "";
    int num = 0;
    if (vfs_read_all(NOW_RELEASE, &d, &n, 4096)) return -1;
    for (const char *l = d; l && *l; ) {
        if (!strncmp(l, "number=", 7)) num = (int)kstrtol(l + 7, 0, 10);
        else if (!strncmp(l, "build=", 6)) {
            size_t k = 0;
            for (const char *v = l + 6; *v && *v != '\n' && *v != '\r' && *v != ' ' && k + 1 < sizeof id; v++) id[k++] = *v;
            id[k] = 0;
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    int ch = 0;
    if (id[0] && strcmp(id, build_id)) {
        strlcpy(build_id, id, sizeof build_id);
        ch = 1;
    }
    if (num < 0) num = 0;
    if (num != build_number && (num > 0 || ch)) {      /* a new id without number= drops the old number */
        build_number = num;
        ch = 1;
    }
    if (ch) klog(KLOG_NOTICE, "update: now %s (%s)", debug_build_label(), debug_build_id());
    return ch;
}

/* ================================================== IST stacks, per-CPU TSS
 * The IDT is shared by every CPU, so every CPU needs a TSS whose IST
 * pointers lead to its own stacks: IST1 #DF, IST2 NMI, IST3 #MC.  CPU 0
 * keeps pm.asm's TSS (selector 0x30); CPU i >= 1 gets dbg_tss[i] in the GDT
 * slot pm.asm reserves at 0x40 + (i - 1) * 16. */
struct tss64 {
    uint32_t r0;
    uint64_t rsp0, rsp1, rsp2, r1;
    uint64_t ist[7];
    uint64_t r2;
    uint16_t r3, iomap;
} __attribute__((packed));

#define IST_BYTES 16384
extern struct tss64 tss;                  /* pm.asm: CPU 0 */
extern uint64_t gdt[];                    /* pm.asm */
extern uint64_t idt_table[];              /* pm.asm */
void ipi_stub(void);                      /* pm.asm: EOI only */

/* CPU 0's three IST stacks are static (they must
 * work from the first instruction); the APs' are reserved at smp_init for the
 * CPUs that exist (debug_ap_reserve), not for SMP_MAX_CPUS in .bss.  Below
 * 1 GiB (the low arena at boot): uentry.c maps them at their aliases. */
static uint8_t ist0[3][IST_BYTES] __attribute__((aligned(16)));
static uint8_t *ist_ap;                   /* AP i: ist_ap + (i - 1) * 3 * IST_BYTES */
static int ist_nap;
static struct tss64 dbg_tss[SMP_MAX_CPUS] __attribute__((aligned(16)));
uint64_t ap_stack_lo, ap_stack_hi;        /* pm.asm ap_entry64, debug_int.h */

int debug_ap_reserve(int nap)
{
    if (ist_ap) return ist_nap;
    if (nap > SMP_MAX_CPUS - 1) nap = SMP_MAX_CPUS - 1;
    if (nap <= 0) return 0;
    uint64_t ist_sz = (uint64_t)nap * 3 * IST_BYTES, stk_sz = (uint64_t)nap << 14;
    uint8_t *m = kalloc((uint32_t)(ist_sz + stk_sz + 4096));
    if (!m) return -ENOMEM;
    m = (uint8_t *)(((uint64_t)(uintptr_t)m + 4095) & ~4095ull);
    if ((uint64_t)(uintptr_t)m + ist_sz + stk_sz > 0x40000000ull)
        klog(KLOG_WARN, "debug: AP stacks at %p reach past 1 GiB (no user-space alias)", (void *)m);
    ist_ap = m;
    ist_nap = nap;
    ap_stack_lo = (uint64_t)(uintptr_t)m + ist_sz;
    ap_stack_hi = ap_stack_lo + stk_sz;
    return nap;
}

static uint8_t *ist_base(int cpu)
{
    if (!cpu) return &ist0[0][0];
    return cpu <= ist_nap ? ist_ap + (uint64_t)(cpu - 1) * 3 * IST_BYTES : 0;
}

int debug_ist_cpu(uint64_t sp)
{
    uint64_t b = (uint64_t)(uintptr_t)ist0;
    if (sp >= b && sp < b + sizeof ist0) return 0;
    b = (uint64_t)(uintptr_t)ist_ap;
    if (ist_ap && sp >= b && sp < b + (uint64_t)ist_nap * 3 * IST_BYTES) return (int)((sp - b) / (3 * IST_BYTES)) + 1;
    return -1;
}

int debug_ist_range(uint64_t sp, uint64_t *lo, uint64_t *hi)
{
    uint64_t b = (uint64_t)(uintptr_t)ist0, e = b + sizeof ist0;
    if (sp < b || sp >= e) {
        b = (uint64_t)(uintptr_t)ist_ap;
        e = b + (uint64_t)ist_nap * 3 * IST_BYTES;
        if (!ist_ap || sp < b || sp >= e) return 0;
    }
    *lo = b + (sp - b) / IST_BYTES * IST_BYTES;
    *hi = *lo + IST_BYTES;
    return 1;
}

void debug_cpu_init(int cpu)
{
    if (cpu < 0 || cpu >= SMP_MAX_CPUS) return;
    struct tss64 *t = cpu ? &dbg_tss[cpu] : &tss;
    uint8_t *ib = ist_base(cpu);
    if (!ib) {                              /* cannot happen: pm.asm parks APs without stacks */
        dbg_print("debug: no IST stacks for this CPU; parked\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    for (int k = 0; k < 3; k++)
        t->ist[k] = (uint64_t)(uintptr_t)(ib + (uint64_t)(k + 1) * IST_BYTES);
    if (!cpu) return;                       /* CPU 0's TR is loaded already */
    t->rsp0 = t->ist[0];
    t->iomap = sizeof *t;
    uint64_t base = (uint64_t)(uintptr_t)t, lim = sizeof *t - 1;
    int slot = (0x40 + (cpu - 1) * 16) / 8;
    gdt[slot] = (lim & 0xFFFF) | (base & 0xFFFFFF) << 16 | (uint64_t)0x89 << 40 |
                ((lim >> 16) & 0xF) << 48 | ((base >> 24) & 0xFF) << 56;
    gdt[slot + 1] = base >> 32;
    uint16_t sel = (uint16_t)(slot * 8);
    __asm__ volatile ("ltr %0" :: "r"(sel));
}

static void idt_gate(int v, uint64_t addr, int ist)
{
    idt_table[v * 2] = (addr & 0xFFFF) | ((uint64_t)0x08 << 16) | ((uint64_t)ist << 32) |
                       ((uint64_t)0x8E << 40) | ((addr >> 16) & 0xFFFF) << 48;
    idt_table[v * 2 + 1] = addr >> 32;
}

static void idt_set_ist(int v, int ist)
{
    idt_table[v * 2] = (idt_table[v * 2] & ~((uint64_t)7 << 32)) | (uint64_t)ist << 32;
}

/* ===================================================== boot stack guard
 * The boot CPU's 256 KiB stack sits right above .bss with nothing between.
 * Its lowest page is unmapped (the 2 MiB page around it is split into 4 KiB
 * pages), so running off the bottom faults instead of eating .bss: a #PF
 * that cannot push its frame, i.e. a #DF on IST1 and the panic screen. */
extern uint64_t pt_pd[];                  /* pm.asm, mem.c fills it */
static uint64_t guard_pt[512] __attribute__((aligned(4096)));
static uint64_t guard_addr;

uint64_t debug_guard_page(void) { return guard_addr; }

static void guard_init(void)
{
    uint64_t g = (uint64_t)(uintptr_t)__stack_bottom;
    uint64_t base = g & ~0x1FFFFFull;
    if (g & 0xFFF || base >= 0x100000000ull) return;
    uint64_t *pde = &pt_pd[(base >> 30) * 512 + ((base >> 21) & 511)];
    if (!(*pde & 1) || !(*pde & 0x80)) return;        /* not a 2 MiB page */
    uint64_t flags = *pde & 0x1F;                     /* P RW US PWT PCD */
    for (int i = 0; i < 512; i++) guard_pt[i] = (base + (uint64_t)i * 4096) | flags;
    guard_pt[(g - base) >> 12] = 0;
    *pde = (uint64_t)(uintptr_t)guard_pt | (flags & 7);
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0\n\tmov %0, %%cr3" : "=r"(cr3) :: "memory");
    guard_addr = g;
}

/* ============================================================ debug_init */
void debug_init(void)
{
    klm_init();
    heap_init();
    debug_cpu_init(0);
    idt_set_ist(8, 1);                      /* #DF */
    idt_set_ist(2, 2);                      /* NMI (pm.asm's nmi_entry) */
    idt_set_ist(18, 3);                     /* #MC */
    idt_gate(0x41, (uint64_t)(uintptr_t)ipi_stub, 0);   /* the watchdog CPU's APIC timer */
    guard_init();
    static char fw[1024];
    long n = kfwcfg_read("opt/devios/cmdline", fw, sizeof fw - 1);
    if (n > 0) { cmdline_set(fw, (size_t)n); cmd_from_fwcfg = 1; }
    cmdline_apply();
    klog(KLOG_INFO, "debug: build %s, %u symbols, cmdline \"%s\"", debug_build_id(), ksym_count(), cmd_line);
    klog(KLOG_DEBUG, "debug: IST stacks %p, boot stack guard page %p, symbol table %u bytes, %u keys",
         (void *)ist0, (void *)(uintptr_t)guard_addr, ksym_table_bytes(), ksym_nsyms());
}

/* ============================================================ self-tests */
#define MAX_TESTS 64
static struct { const char *name; selftest_fn fn; struct module *mod; } tests[MAX_TESTS];
static int ntests;

void debug_selftest_register(const char *name, selftest_fn fn) { debug_selftest_register_mod(name, fn, 0); }

/* a module's test runs through its guard and goes with the module */
static void st_mod_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = 0; i < ntests; i++)
        if (tests[i].mod == m) {
            for (int k = i + 1; k < ntests; k++) tests[k - 1] = tests[k];
            ntests--;
            i--;
        }
}

void debug_selftest_register_mod(const char *name, selftest_fn fn, struct module *owner)
{
    static int hooked;
    if (owner && !hooked) hooked = mod_on_gone(st_mod_gone) == 0;
    if (ntests < MAX_TESTS) {
        tests[ntests].name = name;
        tests[ntests].fn = fn;
        tests[ntests].mod = owner;
        ntests++;
    }
}

void debug_selftest_unregister(selftest_fn fn)
{
    for (int i = 0; i < ntests; i++)
        if (tests[i].fn == fn) {
            for (int k = i + 1; k < ntests; k++) tests[k - 1] = tests[k];
            ntests--;
            i--;
        }
}

int debug_selftest_get(int i, const char **name, selftest_fn *fn, struct module **owner)
{
    if (i < 0 || i >= ntests) return -ENOENT;
    *name = tests[i].name;
    *fn = tests[i].fn;
    *owner = tests[i].mod;
    return 0;
}

/* ============================================================== watchdog */
static volatile uint64_t hb_count;
static uint32_t wd_limit_ms;
static volatile int wd_cpu = -1;
static volatile int wd_judge;                  /* the desktop is up: CPU 0's heartbeat counts */

void debug_heartbeat(void) { hb_count++; }


int debug_watchdog_cpu(void) { return wd_cpu; }

static __attribute__((noreturn)) void park(void)
{
    for (;;) __asm__ volatile ("cli\n\thlt");
}

#define L_LVT_TIMER 0x320
#define L_TMR_INIT  0x380
#define L_TMR_CUR   0x390
#define L_TMR_DIV   0x3E0

/* the watchdog's CPU also runs program threads (it used to sit
 * out, one CPU of 8 lost to programs).  sched_ap_run (uentry.c) runs them
 * until the queue is empty or wd_due says the 50 ms check is due -- it asks
 * at every slice tick, so a busy thread delays the check by at most 10 ms --
 * then the watchdog re-arms its own timer, checks, and halts until its
 * timer or a wake-up for a queued thread.  watchdog.alone=1: the old way. */
int sched_ap_run(int cpu, int (*job)(int cpu));     /* uentry.c */
void sched_ap_away(int cpu, int away);
void sched_ap_idle_time(int cpu, uint64_t us);
int task_ap_run(int cpu);                           /* task.c: kernel tasks CPU 0 offered */
static volatile uint64_t wd_next_ms;
static int wd_due(int cpu) { (void)cpu; return clock_ms() >= wd_next_ms || debug_panic_cpu >= 0; }

struct wd_loop {
    int me, share, sh;                      /* sh: sharing now; on a try only from the desktop on, if a CPU can be spared */
    volatile uint32_t *L;
    uint32_t per50;                         /* the APIC timer's 50 ms, 0: none */
    uint64_t last, since;
};

/* one round: wait for the 50 ms (running threads meanwhile), then look.  wd_main, below it on the stack, is the old one
 * until the restart.  This one is in use at nearly every stop, but not for long: a change of it goes in with DV_INUSE_OK,
 * as ap_round's in smp.c */
/* a main loop that waits for something for ever and beats meanwhile (a disk's wait does, up to about two minutes) stands still all the same */
#define PASS_MOST_MS 130000u
uint32_t task_passes(void);                         /* task.c */
static uint32_t pass_was;
static uint64_t pass_at;
DV_NOPATCH(wd_round);
DV_INUSE_OK(wd_round, "it also counts the main loop's passes; a round that runs now ends in the old code");
static __attribute__((noinline)) void wd_round(struct wd_loop *w)
{
    int me = w->me;
    volatile uint32_t *L = w->L;
    if (!w->sh && w->share && (wd_judge || smp_cpus() <= 2)) { w->sh = 1; sched_ap_away(me, 0); }
    if (w->sh) {
        if (!sched_ap_run(me, wd_due) && !task_ap_run(me)) {   /* nothing queued: wait for the timer or a wake-up */
            if ((L[L_LVT_TIMER / 4] & 0x10000) || (L[L_LVT_TIMER / 4] & 0xFF) != 0x41) {
                L[L_TMR_DIV / 4] = 0x3;     /* a thread's slices took the timer: ours again */
                L[L_LVT_TIMER / 4] = 0x41 | 0x20000;
                L[L_TMR_INIT / 4] = w->per50;
            }
            if (!wd_due(me)) {
                uint64_t t0 = clock_us();
                __asm__ volatile ("sti\n\thlt\n\tcli" ::: "memory");
                sched_ap_idle_time(me, clock_us() - t0);
            }
            if (!wd_due(me)) return;
        }
        wd_next_ms = clock_ms() + 50;       /* the check below runs now */
    } else if (w->per50) __asm__ volatile ("sti\n\thlt\n\tcli" ::: "memory");
    else { uint64_t t = clock_us(); while (clock_us() - t < 50000) __asm__ volatile ("pause"); }
    if (debug_panic_cpu < 0) trywd_ap_check();
    if (debug_panic_cpu >= 0) { trywd_park(me); park(); }
    uint64_t now = clock_ms();
    uint32_t passes = task_passes();
    if (passes != pass_was || !wd_judge) { pass_was = passes; pass_at = now; }
    int stands = now - pass_at >= PASS_MOST_MS;
    if (!stands && (hb_count != w->last || !wd_judge)) { w->last = hb_count; w->since = now; return; }
    if (!stands && now - w->since < wd_limit_ms) return;
    debug_wd_stall_ms = stands ? now - pass_at : now - w->since;
    if (stands) klog(KLOG_ERR, "watchdog: the main loop beats, but has not come round for %u ms", (unsigned)debug_wd_stall_ms);
    __atomic_store_n(&debug_wd_fired, 1, __ATOMIC_SEQ_CST);
    klog(KLOG_ERR, "watchdog: no heartbeat from CPU 0 for %u ms, sending it an NMI",
         (unsigned)debug_wd_stall_ms);
    smp_send_nmi(0);
    uint64_t t = clock_ms();
    while (clock_ms() - t < 2000 && debug_panic_cpu < 0 && debug_wd_fired)
        __asm__ volatile ("pause");
    if (debug_panic_cpu >= 0) park();       /* CPU 0 took it: its panic stops us */
    panic_from_watchdog_cpu(clock_ms() - w->since);
}

DV_NOPATCH(wd_main);
static void wd_main(void *arg)
{
    (void)arg;
    struct wd_loop w = { smp_cpu_index(), 0, 0, smp_lapic_base(), 0, 0, 0 };
    volatile uint32_t *L = w.L;
    w.share = !kcmdline_int("watchdog.alone", 0) && w.me > 0;
    if (L) {                                  /* calibrate the APIC timer on the TSC */
        L[L_TMR_DIV / 4] = 0x3;               /* divide by 16 */
        L[L_LVT_TIMER / 4] = 0x41 | 0x10000;  /* masked, one shot */
        L[L_TMR_INIT / 4] = 0xFFFFFFFFu;
        uint64_t t0 = clock_us();
        while (clock_us() - t0 < 10000) __asm__ volatile ("pause");
        uint32_t used = 0xFFFFFFFFu - L[L_TMR_CUR / 4];
        w.per50 = used * 5;
        if (w.per50) {
            L[L_LVT_TIMER / 4] = 0x41 | 0x20000;      /* periodic, vector 0x41 */
            L[L_TMR_INIT / 4] = w.per50;
        }
    }
    w.last = hb_count;
    w.since = clock_ms();
    if (!w.per50) w.share = 0;
    wd_next_ms = clock_ms() + 50;
    for (;;) wd_round(&w);
}

int debug_watchdog_early(void)
{
    if (wd_cpu < 0) wd_cpu = smp_spawn_ap(wd_main, 0);
    return wd_cpu;
}

void debug_watchdog_start(void)
{
    static int started;
    if (started) return;
    started = 1;
    long ms = kcmdline_int("watchdog", 10000);
    if (ms <= 0) { klog(KLOG_INFO, "watchdog: off (watchdog=0)"); return; }
    wd_limit_ms = ms < 500 ? 500 : (uint32_t)ms;
    hb_count++;
    wd_judge = 1;
    int cpu = debug_watchdog_early();         /* on a try it runs already */
    if (cpu < 0) { klog(KLOG_INFO, "watchdog: off (no free CPU)"); return; }
    klog(KLOG_INFO, "watchdog: on CPU %d, limit %u ms", cpu, wd_limit_ms);
}

/* ================================================================== NMI */
DV_NOPATCH(debug_nmi);
void debug_nmi(struct dbg_regs *r)
{
    int me = smp_cpu_index();
    if (debug_panic_cpu >= 0 && debug_panic_cpu != me) {
        trywd_park(me);
        park();                               /* smp_halt_others */
    }
    if (me == 0 && trywd_nmi(r)) return;
    if (livepatch_nmi(r)) return;             /* held while a live patch goes in */
    if (me == 0 && debug_wd_fired && debug_panic_cpu < 0) {
        char sym[96], what[200];
        mod_addr_format(r->rip, sym, sizeof sym);
        ksnprintf(what, sizeof what, "watchdog: CPU 0 stopped responding for %u ms in %s",
                  (unsigned)debug_wd_stall_ms, sym);
        panic_core(what, r, -3, r->rbp);         /* -3: the watchdog, with CPU 0's registers */
    }
    if (debug_panic_cpu == me) return;
    char sym[96];
    mod_addr_format(r->rip, sym, sizeof sym);
    klog(KLOG_WARN, "nmi: unexpected NMI on CPU %d at %s (port 0x61 = 0x%02x), ignored", me, sym, inb(0x61));
}

/* ================================================== DEBUG crash triggers */
#ifdef DEBUG
#define DBG_PF_ADDR 0x00005EAD00000000ull     /* canonical, PML4 slot 189: never mapped */

static const char *const trig_name[] = {
    "", "panic", "pagefault", "gpf", "divzero", "overflow", "hang", "assert"
};

static __attribute__((noinline)) void dbg_hang_loop(void)
{
    __asm__ volatile ("cli");
    for (;;) __asm__ volatile ("pause" ::: "memory");
}

static __attribute__((noinline, optimize("no-optimize-sibling-calls"))) int dbg_recurse(int depth)
{
    volatile char pad[1024];
    pad[0] = (char)depth;
    pad[1023] = (char)depth;
    return dbg_recurse(depth + 1) + pad[0] + pad[1023];
}

static void dbg_trig_deferred(void *arg)
{
    debug_trigger((int)(uintptr_t)arg);
}

int debug_trigger(int what)
{
    if (what < 1 || what > 7) return -EINVAL;
    /* the stack overflow and the hang are meant for task 0's boot stack */
    if ((what == DEBUG_TRIG_OVERFLOW || what == DEBUG_TRIG_HANG) && (task_self() != 0 || smp_cpu_index() != 0)) {
        ktimer_start(0, dbg_trig_deferred, (void *)(uintptr_t)what);
        return 0;
    }
    klog(KLOG_WARN, "debug: trigger %s", trig_name[what]);
    switch (what) {
    case DEBUG_TRIG_PANIC:
        panic("debug trigger");
    case DEBUG_TRIG_PAGEFAULT:
        klog(KLOG_WARN, "debug: reading 0x%016llx (not mapped)", DBG_PF_ADDR);
        return (int)*(volatile uint64_t *)(uintptr_t)DBG_PF_ADDR;
    case DEBUG_TRIG_GPF:
        klog(KLOG_WARN, "debug: reading 0x8000000000000000 (not canonical)");
        return (int)*(volatile uint64_t *)(uintptr_t)0x8000000000000000ull;
    case DEBUG_TRIG_DIVZERO: {
        uint32_t q, zero = 0;
        __asm__ volatile ("xor %%edx, %%edx\n\tdivl %2" : "=a"(q) : "a"(1u), "r"(zero) : "rdx");
        return (int)q;
    }
    case DEBUG_TRIG_OVERFLOW:
        return dbg_recurse(0);
    case DEBUG_TRIG_HANG:
        dbg_hang_loop();
        return 0;
    case DEBUG_TRIG_ASSERT: {
        volatile int two = 2;
        assert(two + two == 5);
        return 0;
    }
    }
    return -EINVAL;
}

static int dbg_trig_by_name(const char *s)
{
    for (int i = 1; i <= 7; i++)
        if (!strcmp(s, trig_name[i])) return i;
    return 0;
}

static uint64_t up_ms;
static int trig_what;

/* cmdline debug.trigger: 2 s after the desktop is up */
static void dbg_trig_timer(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (now - up_ms >= 2000) {
        klog(KLOG_WARN, "debug: debug.trigger=%s firing", trig_name[trig_what]);
        debug_trigger(trig_what);
        return;
    }
    ktimer_start(250, dbg_trig_timer, 0);
}

static int dbg_hotkey(const struct input_event *ev, void *arg)
{
    (void)arg;
    if (ev->type != INPUT_KEY || !ev->key.down || ev->key.code != KEY_F12) return 0;
    uint16_t m = ev->key.mods;
    if (!(m & MOD_CTRL) || !(m & MOD_ALT) || !(m & MOD_SHIFT)) return 0;
    ktimer_start(0, dbg_trig_deferred, (void *)(uintptr_t)DEBUG_TRIG_PANIC);
    return 1;
}

/* /proc/debug (ptext.h): `dvsys debug NAME` writes the trigger's name */
static int dbg_cmd(struct ptext *t, char *line)
{
    (void)t;
    return debug_trigger(dbg_trig_by_name(line));
}
static struct ptext_file dbg_file = { .path = "/proc/debug", .cmd = dbg_cmd, .own_task = 1 };

static void dbg_debug_up(void)
{
    up_ms = clock_ms();
    const char *t = kcmdline_get("debug.trigger");
    if (t && *t) {
        trig_what = dbg_trig_by_name(t);
        if (trig_what) {
            klog(KLOG_WARN, "debug: debug.trigger=%s armed", t);
            ktimer_start(250, dbg_trig_timer, 0);
        } else {
            klog(KLOG_WARN, "debug: debug.trigger=%s: unknown trigger", t);
        }
    }
    int r = input_add_filter(dbg_hotkey, 0);
    klog(KLOG_DEBUG, "debug: Ctrl+Alt+Shift+F12 hotkey %s", r < 0 ? "not available" : "on");
    ptext_add(&dbg_file, 0);
}
#endif /* DEBUG */

/* ============================================================ /proc/ksyms (ptext.h) */
/* every symbol of the core, "ADDRESS SIZE KIND KEY", in the order of the keys (ksyms.c); ksym is user/sys/ksym.c */
static void ksyms_text(struct ptext *t)
{
    char key[256];
    uint64_t a;
    uint32_t s;
    int kind;
    for (uint32_t k = 0; ksym_sym(k, &a, &s, &kind, key, sizeof key) == 0; k++)
        ptext_printf(t, "%llx %x %d %s\n", (unsigned long long)a, s, kind, key);
}
/* an address (hexadecimal): the function or data object there, "OFFSET SIZE KIND KEY" */
static int ksyms_cmd(struct ptext *t, char *line)
{
    char key[256];
    uint64_t off = 0;
    uint32_t s = 0;
    int kind = 0, k = ksym_lookup_any(kstrtoull(line, 0, 16), &off);
    if (k < 0) return -ENOENT;
    ksym_sym((uint32_t)k, 0, &s, &kind, key, sizeof key);
    ptext_printf(t, "%llx %x %d %s\n", (unsigned long long)off, s, kind, key);
    return 0;
}
static struct ptext_file ksyms_file = { .path = "/proc/ksyms", .text = ksyms_text, .cmd = ksyms_cmd };

/* ============================================================ desktop up */
void net_cmdline_reapply(void);                 /* nethook.c */
/* security fix: module.unsigned=1 turns the modules' signatures off (module.c), and the file below is one that programs can
 * write.  So only the boot's own command line may say it: the file's word is left out, the boot's (if it had one) stays.
 * A copy of the file's text without it, the boot's added at the end; 0: no memory (then the file is not used at all). */
static char *cmdline_boot_only(const char *s, size_t n, size_t *out)
{
    static const char key[] = "module.unsigned";
    const size_t kl = sizeof key - 1;
    const char *boot = kcmdline_get(key);                   /* before cmdline_set: it points into cmd_buf */
    char *o = kmalloc(n + kl + 40);
    size_t k = 0, i = 0;
    if (!o) return 0;
    while (i < n && s[i]) {
        while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++;
        size_t j = i;
        while (j < n && s[j] && s[j] != ' ' && s[j] != '\n' && s[j] != '\r' && s[j] != '\t') j++;
        size_t w = j - i;
        int drop = w >= kl && !memcmp(s + i, key, kl) && (w == kl || s[i + kl] == '=');
        if (drop) klog(KLOG_WARN, "debug: %s in " NOW_ETC_DIR "/cmdline does not count: only the boot's command line may say it", key);
        else if (w) { if (k) o[k++] = ' '; memcpy(o + k, s + i, w); k += w; }
        i = j;
    }
    if (boot) k += (size_t)ksnprintf(o + k, kl + 40, "%s%s=%.20s", k ? " " : "", key, boot);
    o[k] = 0;
    *out = k;
    return o;
}
/* what only a word on the command line asks for is an add-on: selftest_run.c, buildhook.c */
static void addon_for(int wanted, const char *mod, const char *missing)
{
    char msg[160] = "";
    if (wanted && mod_load(mod, 0, msg, sizeof msg)) klog(KLOG_ERR, "%s: %s", missing, msg);
}
void debug_desktop_up(void)
{
    static int done;
    if (done) return;
    done = 1;
    int rebuild = 0;                                    /* that word in the file counts beside QEMU's own line too */
    void *data = 0;
    size_t len = 0;
    const char *from = NOW_ETC_DIR "/cmdline";
    int rc = vfs_read_all(from, &data, &len, 4096);
    if (rc && NAMES_MOVED) {                            /* media an older tool made (names.h) */
        from = OLD_ETC_DIR "/cmdline";
        rc = vfs_read_all(from, &data, &len, 4096);
    }
    if (rc == 0 && data) {
        rebuild = strstr((const char *)data, "selfbuild.rebuild=") != 0;
        if (!cmd_from_fwcfg) {
            size_t fn = 0;
            char *f = cmdline_boot_only((const char *)data, len, &fn);      /* security fix: not module.unsigned */
            if (f) { cmdline_set(f, fn); kmfree(f); }
            cmdline_apply();
            klog(KLOG_INFO, "debug: cmdline \"%s\" (from %s)", cmd_line, from);
        }
        kmfree(data);
    }
    net_cmdline_reapply();
    debug_watchdog_start();
    trywd_off("the desktop is up");
    ptext_add(&ksyms_file, 0);
    addon_for(kcmdline_has("selftest"), "selftest-run", "selftest: done pass=0 fail=1: nothing ran, the add-on is missing (package mod-selftest)");
    int sb = kcmdline_has("selfbuild");
    addon_for(sb, "selfbuild", "selfbuild: FAILED start: the add-on is missing (package mod-selfbuild)");
    addon_for(!sb && (rebuild || kcmdline_has("selfbuild.rebuild")), "selfbuild", "devios-rebuild: FAILED start: the add-on is missing (package mod-selfbuild)");
#ifdef DEBUG
    dbg_debug_up();
#endif
}
