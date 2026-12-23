/* See debug.h. THE LOG. Every byte of the log goes through here: dbg_putc (io.h) calls klog_putc for each
 * character before it writes it to COM1, and klog() formats whole lines. At the first character of each line
 * the prefix "[SSSSS.mmm] " goes into the ring and to COM1, and a record {seq, time, level, CPU, offset,
 * length} is opened for dmesg. klog() lines above the console level (KLOG_DEBUG by default) go to the ring
 * and dmesg only. One spinlock covers the ring, the records and COM1, so whole klog() lines never
 * interleave; it is skipped when this CPU already holds it (an NMI that logs) and broken after a bounded
 * wait in the panic path. THE WATCHDOG runs on an application processor (smp_spawn_ap) that sleeps on its
 * own local-APIC timer (50 ms) and watches the heartbeat kloop_step bumps on CPU 0; see debug_watchdog_start
 * below. */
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
#include "modset.h"        /* mod_core_id */
#include "names.h"
#include "proc.h"
#include "livepatch.h"     /* livepatch_nmi */
#include "trywd.h"         /* a new core's try before the desktop */
#include "mem.h"           /* kalloc (debug_ap_reserve) */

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
static volatile int console_seen;

static void com1_putc(char c)
{
    int t = 200000;
    while (!(inb(0x3FD) & 0x20) && --t) { }
    outb(0x3F8, (uint8_t)c);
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

static void ring_put(const char *s, uint32_t n)
{
    uint32_t h = ring_head;
    for (uint32_t i = 0; i < n; i++) ring[(h + i) & RING_MASK] = s[i];
    __atomic_store_n(&ring_head, h + n, __ATOMIC_RELEASE);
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
    }
    log_unlock(lk);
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

void debug_log_raw(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) dbg_putc(s[i]);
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

uint32_t klog_read(uint32_t *off, char *buf, uint32_t n)
{
    if (!console_seen && debug_panic_cpu < 0) console_seen = 1;
    return ring_read(off, buf, n);
}

int debug_console_seen(void) { return console_seen; }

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

/* does the log (what is still in the ring) contain s? */
static int log_has(const char *s)
{
    static char buf[4096];
    size_t m = strlen(s);
    uint32_t end = klog_end(), off = end > KLOG_RING_BYTES ? end - KLOG_RING_BYTES : 0;
    while (off < end) {
        uint32_t o = off, n = ring_read(&o, buf, sizeof buf - 1);
        if (!n) break;
        buf[n] = 0;
        for (uint32_t i = 0; i < n; i++) if (!buf[i]) buf[i] = ' ';
        if (strstr(buf, s)) return 1;
        if (n < m || o + n >= end) break;
        off = o + n - (uint32_t)m;          /* overlap: a marker across two reads */
    }
    return 0;
}

int debug_console_expected(void)
{
    return 0;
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

/* 0 when there is none (a PC build, a local rebuild, a release file from before the numbers). */
static int build_number;

int debug_build_number(void) { return build_number; }

void debug_set_build_number(int n)
{
    if (n <= 0 || n == build_number) return;
    build_number = n;
    klog(KLOG_INFO, "debug: build number %d", n);
}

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

/* CPU 0 keeps pm.asm's TSS (selector 0x30); CPU i >= 1 gets dbg_tss[i] in the GDT slot pm.asm reserves at
 * 0x40 + (i - 1) * 16. */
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

/* is `name` in the comma-separated list?  "all" takes every test, "-name"
 *  leaves one out: selftest=all,-keytest */
static int in_list(const char *list, const char *name)
{
    size_t n = strlen(name);
    int in = 0;
    for (const char *p = list; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n + 1 && p[0] == '-' && !strncmp(p + 1, name, n)) return 0;
        if (l == n && !strncmp(p, name, n)) in = 1;
        if (l == 3 && !strncmp(p, "all", 3)) in = 1;
        if (!e) break;
        p = e + 1;
    }
    return in;
}

/* the self-tests are modules (mod-selftest: kernel/selftest*.c), not
 * core.  Load every selftest*.ko of this core before running; a missing or
 * failing one only loses its own tests ("FAIL not registered" if asked for). */
static void st_load_modules(void)
{
    int err = 0, n = 0;
    vfs_file *dir = vfs_open(MOD_DIR KABI_HASH, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!dir) { klog(KLOG_WARN, "selftest: no " MOD_DIR KABI_HASH " (%s): no test modules", kstrerror(err)); return; }
    struct vfs_dirent de;
    while (vfs_readdir(dir, &de) == 1) {
        size_t l = strlen(de.name);
        if (l < 11 || strncmp(de.name, "selftest", 8) || strcmp(de.name + l - 3, ".ko")) continue;
        char path[200], msg[160];
        struct module *m = 0;
        ksnprintf(path, sizeof path, MOD_DIR KABI_HASH "/%s", de.name);
        msg[0] = 0;
        int rc = mod_load(path, &m, msg, sizeof msg);
        if (rc == 0) n++;
        else if (rc != -EEXIST) klog(KLOG_WARN, "selftest: %s not loaded: %s", de.name, msg);
    }
    vfs_close(dir);
    klog(KLOG_INFO, "selftest: %d test modules loaded, %d tests", n, ntests);
}

struct st_run { selftest_fn fn; int rc; struct module *mod; };

static void st_one(void *arg)
{
    struct st_run *r = (struct st_run *)arg;
    r->rc = r->mod ? (int)mod_call(r->mod, (const void *)(uintptr_t)r->fn, 0, 0, 0, 0) : r->fn();
}

static void st_runner(void *arg)
{
    (void)arg;
    const char *list = kcmdline_get("selftest");
    int pass = 0, fail = 0;
    if (!list) return;
    st_load_modules();
    /* self-tests that live in a module nobody loaded (no such device): load it for them */
    static const char *const st_mods[][2] = { { "uvc", "uvcvideo" }, { "usbiso", "uvcvideo" } };
    for (size_t k = 0; k < KARRAY_SIZE(st_mods); k++) {
        int have = 0;
        for (int i = 0; i < ntests; i++) if (!strcmp(tests[i].name, st_mods[k][0])) have = 1;
        if (!have && in_list(list, st_mods[k][0]) && !(list[0] == 'a' && list[1] == 'l' && list[2] == 'l' && !list[3])) {
            char msg[120];
            if (mod_load(st_mods[k][1], 0, msg, sizeof msg))
                klog(KLOG_INFO, "selftest: %s: module %s: %s", st_mods[k][0], st_mods[k][1], msg);
        }
    }
    for (int i = 0; i < ntests; i++) {
        if (!in_list(list, tests[i].name)) continue;
        klog(KLOG_INFO, "selftest: %s start", tests[i].name);
        struct st_run r = { tests[i].fn, -1, tests[i].mod };
        int tid = task_spawn(tests[i].name, st_one, &r, 128 * 1024);
        int code = 0;
        if (tid < 0 || task_join(tid, &code) < 0) r.rc = tid < 0 ? tid : -EINTR;
        if (r.rc == 0) { pass++; klog(KLOG_INFO, "selftest: %s PASS", tests[i].name); }
        else { fail++; klog(KLOG_INFO, "selftest: %s FAIL rc=%d (%s)", tests[i].name, r.rc, kstrerror(r.rc)); }
    }
    /* names asked for that nobody registered */
    for (const char *p = list; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        int found = (l == 3 && !strncmp(p, "all", 3)) || (l && p[0] == '-');
        for (int i = 0; i < ntests && !found; i++)
            if (strlen(tests[i].name) == l && !strncmp(tests[i].name, p, l)) found = 1;
        if (!found && l) { fail++; klog(KLOG_INFO, "selftest: %.*s FAIL not registered", (int)l, p); }
        if (!e) break;
        p = e + 1;
    }
    klog(KLOG_INFO, "selftest: done pass=%d fail=%d", pass, fail);
}

/* ============================================================== watchdog */
static volatile uint64_t hb_count;
static volatile int wd_suspended;
static uint32_t wd_limit_ms;
static volatile int wd_cpu = -1;
static volatile int wd_judge;                  /* the desktop is up: CPU 0's heartbeat counts */

void debug_heartbeat(void) { hb_count++; }

void debug_watchdog_suspend(int on) { wd_suspended = on; hb_count++; }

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

static void wd_main(void *arg)
{
    (void)arg;
    int me = smp_cpu_index();
    int share = !kcmdline_int("watchdog.alone", 0) && me > 0;
    volatile uint32_t *L = smp_lapic_base();
    uint32_t per50 = 0;
    if (L) {                                  /* calibrate the APIC timer on the TSC */
        L[L_TMR_DIV / 4] = 0x3;               /* divide by 16 */
        L[L_LVT_TIMER / 4] = 0x41 | 0x10000;  /* masked, one shot */
        L[L_TMR_INIT / 4] = 0xFFFFFFFFu;
        uint64_t t0 = clock_us();
        while (clock_us() - t0 < 10000) __asm__ volatile ("pause");
        uint32_t used = 0xFFFFFFFFu - L[L_TMR_CUR / 4];
        per50 = used * 5;
        if (per50) {
            L[L_LVT_TIMER / 4] = 0x41 | 0x20000;      /* periodic, vector 0x41 */
            L[L_TMR_INIT / 4] = per50;
        }
    }
    uint64_t last = hb_count, since = clock_ms();
    if (!per50) share = 0;
    int sh = 0;                                     /* sharing now; on a try only from the desktop on, if a CPU can be spared */
    wd_next_ms = clock_ms() + 50;
    for (;;) {
        if (!sh && share && (wd_judge || smp_cpus() <= 2)) { sh = 1; sched_ap_away(me, 0); }
        if (sh) {
            if (!sched_ap_run(me, wd_due) && !task_ap_run(me)) {   /* nothing queued: wait for the timer or a wake-up */
                if ((L[L_LVT_TIMER / 4] & 0x10000) || (L[L_LVT_TIMER / 4] & 0xFF) != 0x41) {
                    L[L_TMR_DIV / 4] = 0x3;     /* a thread's slices took the timer: ours again */
                    L[L_LVT_TIMER / 4] = 0x41 | 0x20000;
                    L[L_TMR_INIT / 4] = per50;
                }
                if (!wd_due(me)) {
                    uint64_t t0 = clock_us();
                    __asm__ volatile ("sti\n\thlt\n\tcli" ::: "memory");
                    sched_ap_idle_time(me, clock_us() - t0);
                }
                if (!wd_due(me)) continue;
            }
            wd_next_ms = clock_ms() + 50;       /* the check below runs now */
        } else if (per50) __asm__ volatile ("sti\n\thlt\n\tcli" ::: "memory");
        else { uint64_t t = clock_us(); while (clock_us() - t < 50000) __asm__ volatile ("pause"); }
        if (debug_panic_cpu < 0) trywd_ap_check();
        if (debug_panic_cpu >= 0) { trywd_park(me); park(); }
        uint64_t now = clock_ms();
        if (hb_count != last || wd_suspended || !wd_judge) { last = hb_count; since = now; continue; }
        if (now - since < wd_limit_ms) continue;
        debug_wd_stall_ms = now - since;
        __atomic_store_n(&debug_wd_fired, 1, __ATOMIC_SEQ_CST);
        klog(KLOG_ERR, "watchdog: no heartbeat from CPU 0 for %u ms, sending it an NMI",
             (unsigned)debug_wd_stall_ms);
        smp_send_nmi(0);
        uint64_t t = clock_ms();
        while (clock_ms() - t < 2000 && debug_panic_cpu < 0 && debug_wd_fired)
            __asm__ volatile ("pause");
        if (debug_panic_cpu >= 0) park();     /* CPU 0 took it: its panic stops us */
        panic_from_watchdog_cpu(clock_ms() - since);
    }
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
        ksym_format(r->rip, sym, sizeof sym);
        ksnprintf(what, sizeof what, "watchdog: CPU 0 stopped responding for %u ms in %s",
                  (unsigned)debug_wd_stall_ms, sym);
        panic_core(what, r, -3, r->rbp);         /* -3: the watchdog, with CPU 0's registers */
    }
    if (debug_panic_cpu == me) return;
    char sym[96];
    ksym_format(r->rip, sym, sizeof sym);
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
static uint64_t console_since;

/* cmdline debug.trigger: 2 s after the desktop is up; */
static void dbg_trig_timer(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    int wait_console = debug_console_expected();
    if (wait_console && debug_console_seen() && !console_since) console_since = now;
    if (now - up_ms >= 2000 && (!wait_console || (console_since && now - console_since >= 3000))) {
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

static int dbg_cmd_main(int argc, char **argv)
{
    int what = argc >= 2 ? dbg_trig_by_name(argv[1]) : 0;
    if (!what) {
        p_dprintf(2, "usage: debug panic|pagefault|gpf|divzero|overflow|hang|assert\n");
        return 2;
    }
    p_printf("debug: crashing the kernel on purpose (%s)\n", argv[1]);
    return debug_trigger(what) ? 1 : 0;
}

static const struct proc_prog dbg_prog = {
    "debug", dbg_cmd_main, "crash the kernel on purpose (DEBUG builds only)",
    "usage: debug panic|pagefault|gpf|divzero|overflow|hang|assert\n"
    "Crashes the kernel the named way, to test the panic screen, the log\n"
    "flush to the PC and the watchdog.  Only in kernels built with make DEBUG=1.\n"
};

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
    proc_register(&dbg_prog);
}
#else
int debug_notrigger(int what)
{
    (void)what;
    return -ENOSYS;                         /* release build: no crash triggers */
}
#endif /* DEBUG */

/* ========================================================== ksym command
 * `ksym KEY...` and `ksym 0xADDR...`: the running kernel's symbol table
 * (ksyms v2, kernel/ksyms.c), the way a live patch resolves symbols. */
static const char *ksym_kind_str(int kind)
{
    switch (kind & (KSYM_FUNC | KSYM_OBJECT | KSYM_LOCAL)) {
    case KSYM_FUNC: return "function, global";
    case KSYM_FUNC | KSYM_LOCAL: return "function, local";
    case KSYM_OBJECT: return "object, global";
    case KSYM_OBJECT | KSYM_LOCAL: return "object, local";
    }
    return "?";
}

static void ksym_show(uint32_t k)
{
    uint64_t a = 0;
    uint32_t s = 0;
    int kind = 0;
    char key[256];
    ksym_sym(k, &a, &s, &kind, key, sizeof key);
    p_printf("%s = 0x%016llx size 0x%x (%s%s)\n", key, (unsigned long long)a, s, ksym_kind_str(kind),
             (kind & KSYM_AMBIG) ? ", ambiguous" : "");
}

static int ksym_main(int argc, char **argv)
{
    if (argc < 2) {
        p_dprintf(2, "usage: ksym NAME|FILE.c:NAME|0xADDRESS...\n");
        return 2;
    }
    int rc = 0;
    char key[256];
    for (int i = 1; i < argc; i++) {
        const char *w = argv[i];
        if (w[0] == '0' && (w[1] == 'x' || w[1] == 'X')) {
            char *end = 0;
            uint64_t a = kstrtoull(w, &end, 0), off = 0;
            if (!end || *end) { p_dprintf(2, "ksym: %s: not an address\n", w); rc = 1; continue; }
            int k = ksym_lookup_any(a, &off);
            if (k < 0) { p_printf("0x%016llx: no function or object here\n", (unsigned long long)a); rc = 1; continue; }
            uint32_t s = 0;
            int kind = 0;
            ksym_sym((uint32_t)k, 0, &s, &kind, key, sizeof key);
            p_printf("0x%016llx = %s+0x%llx/0x%x (%s)\n", (unsigned long long)a, key, (unsigned long long)off, s,
                     ksym_kind_str(kind));
            continue;
        }
        uint64_t a = 0;
        uint32_t s = 0;
        int kind = 0;
        int r = ksym_find(w, &a, &s, &kind);
        if (!r) {
            p_printf("%s = 0x%016llx size 0x%x (%s)\n", w, (unsigned long long)a, s, ksym_kind_str(kind));
            continue;
        }
        rc = 1;
        if (r == -EEXIST) {
            p_printf("ksym: %s: ambiguous (not in name lookup):\n", w);
            for (uint32_t k = (uint32_t)ksym_key_index(w); k < ksym_nsyms(); k++) {
                ksym_sym(k, 0, 0, 0, key, sizeof key);
                if (strcmp(key, w)) break;
                p_printf("  ");
                ksym_show(k);
            }
            continue;
        }
        /* not a key: the statics with that bare name */
        int hits = 0;
        size_t wl = strlen(w);
        for (uint32_t k = 0; k < ksym_nsyms(); k++) {
            ksym_sym(k, 0, 0, 0, key, sizeof key);
            const char *c = strchr(key, ':');
            if (!c || strlen(c + 1) != wl || strcmp(c + 1, w)) continue;
            if (!hits++) p_printf("ksym: %s: no such key; statics with that name:\n", w);
            p_printf("  ");
            ksym_show(k);
        }
        if (!hits) p_printf("ksym: %s: no such symbol\n", w);
    }
    return rc;
}

static const struct proc_prog ksym_prog = {
    "ksym", ksym_main, "look up the running kernel's symbols",
    "usage: ksym NAME|FILE.c:NAME|0xADDRESS...\n"
    "Looks NAME up in the kernel's symbol table (ksyms v2): its address, size\n"
    "and kind.  A global is found by its name (kern_main), a static by\n"
    "FILE.c:NAME (net_ip.c:arp_age; a function's static as the compiler names\n"
    "it, wm.c:counter.0).  0xADDRESS names the function or data object there.\n"
    "Exit status 1 when something was not found.\n"
};

/* ============================================================ desktop up */
void net_cmdline_reapply(void);                 /* nethook.c */
void debug_desktop_up(void)
{
    static int done;
    if (done) return;
    done = 1;
    if (!cmd_from_fwcfg) {
        void *data = 0;
        size_t len = 0;
        const char *from = NOW_ETC_DIR "/cmdline";
        int rc = vfs_read_all(from, &data, &len, 4096);
        if (rc && NAMES_MOVED) {                        /* media an older tool made (names.h) */
            from = OLD_ETC_DIR "/cmdline";
            rc = vfs_read_all(from, &data, &len, 4096);
        }
        if (rc == 0 && data) {
            cmdline_set((const char *)data, len);
            kmfree(data);
            cmdline_apply();
            klog(KLOG_INFO, "debug: cmdline \"%s\" (from %s)", cmd_line, from);
        }
    }
    net_cmdline_reapply();
    debug_watchdog_start();
    trywd_off("the desktop is up");
    proc_register(&ksym_prog);
    if (kcmdline_get("selftest") && task_spawn("selftest", st_runner, 0, 32 * 1024) < 0)
        klog(KLOG_ERR, "selftest: cannot start the runner task");
#ifdef DEBUG
    dbg_debug_up();
#endif
}
