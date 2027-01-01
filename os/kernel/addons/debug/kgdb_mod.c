/* kgdb_mod.c -- THE MODULE kgdb (kgdb.ko, package mod-kgdb): the kernel debugger.  gdb on another machine debugs the
 * running kernel, the core and its add-ons: breakpoints, single steps, registers, memory, the kernel's tasks as
 * threads.
 *
 * Off until asked: nothing loads it at start (no devices, in no list), and loaded it still does nothing until the
 * program dv-kgdb (user/kgdb/: gdb's protocol over TCP, only from the addresses /etc/devios/kgdb.conf names) says
 * "on" through /proc/kgdb.  That program is then its controller: every command but "status" and "off" must come
 * from it, and when it says nothing for 15 s (it ends, it hangs) the debugger turns itself off.  Off takes every
 * breakpoint out and lets every stopped task go on.  The log says when it goes on and off, who connects and what
 * kinds of commands came; never what memory holds.
 *
 * The breakpoints, stops and steps are kgdb_core.c; the core's side (the trap's way here, the breakpoint table that
 * outlives this add-on, the wait of a stopped task) is kdbhook.c; instruction lengths are kgdb_insn.c. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "module.h"
#include "modlive.h"
#include "livepatch.h"
#include "task.h"
#include "proc.h"
#include "ptext.h"
#include "clock.h"
#include "smp.h"
#include "mem.h"
#include "kdbhook.h"

/* ------------------------------------------------------------ what kgdb_core.c needs of the machine */
static void kg_serialise(void)
{
    uint32_t a = 0, b, c = 0, d;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d) : : "memory");
}
static uint64_t kg_dr6_read(void)
{
    uint64_t v;
    __asm__ volatile ("mov %%db6, %0" : "=r"(v));
    return v;
}
static void kg_dr6_clear(void)
{
    uint64_t v = 0xFFFF0FF0ull;
    __asm__ volatile ("mov %0, %%db6" : : "r"(v));
}

/* the page table entry that maps a (the tables in use; all of them identity-mapped below 4 GiB): its flags with
 * bit 63 standing for "a large page's PAT bit", 0 not mapped */
static uint64_t kg_pte(uint64_t a)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    uint64_t t = cr3 & 0x000FFFFFFFFFF000ull;
    for (int lvl = 3; lvl >= 0; lvl--) {
        if (t >= 0x100000000ull) return 0;
        uint64_t e = ((const volatile uint64_t *)(uintptr_t)t)[(a >> (12 + 9 * lvl)) & 511];
        if (!(e & 1)) return 0;
        if (lvl == 0) return e & 0xFFF;
        if (lvl < 3 && (e & 0x80)) return (e & 0x7F) | (e & 0x1000 ? 1ull << 63 : 0);
        t = e & 0x000FFFFFFFFFF000ull;
    }
    return 0;
}
/* the BIOS's map (stage 2 left it there; igfx_head.c reads it too): 1 [p, p+n) is RAM (usable, ACPI, NVS) */
static int kg_ram(uint64_t p, uint64_t n)
{
    const volatile uint32_t *hdr = (const volatile uint32_t *)(uintptr_t)E820_BLOCK;
    uint32_t cnt = hdr[0];
    if (hdr[1] != E820_MAGIC || !cnt || cnt > E820_MAX) return p >= 0x100000 && p + n <= mem_top();
    for (uint32_t i = 0; i < cnt; i++) {
        const volatile uint8_t *e = (const volatile uint8_t *)(uintptr_t)(E820_BLOCK + 8 + 24 * i);
        uint64_t base = *(const volatile uint64_t *)e, len = *(const volatile uint64_t *)(e + 8);
        uint32_t type = *(const volatile uint32_t *)(e + 16);
        if (type != E820_USABLE && type != E820_ACPI && type != E820_NVS) continue;
        if (p >= base && p + n <= base + len) return 1;
    }
    return 0;
}
#define KG_ALIAS 0xFFFFFFFF80000000ull       /* uentry's view of the kernel (phys + this) */
/* may the debugger read (write) [a, a+n): RAM, mapped, write-back (never a device's registers, never the screen) */
static int kg_mem_ok(uint64_t a, uint64_t n, int write)
{
    if (!n) return 1;
    if (a + n < a) return 0;
    for (uint64_t p = a & ~0xFFFull; p < a + n; p += 4096) {
        uint64_t lo = p < a ? a : p, hi = p + 4096 < a + n ? p + 4096 : a + n;
        uint64_t phys = lo >= KG_ALIAS ? lo - KG_ALIAS : lo;
        if (lo >= 0x0000800000000000ull && lo < KG_ALIAS) return 0;
        uint64_t f = kg_pte(lo);
        if (!(f & 1) || (f & 0x18) || (f >> 63)) return 0;          /* not present; PCD or PWT; a PAT type */
        if (write && !(f & 2)) return 0;
        if (!kg_ram(phys, hi - lo)) return 0;
    }
    return 1;
}

/* the section headers of a loaded add-on's file, with where each lies in its image (kfree *off) */
struct kg_secs { const uint8_t *file; size_t len; uint64_t base; int nsh; uint64_t *off; const uint8_t *sh; const char *names; };
static int kg_secs_get(struct module *m, struct kg_secs *s)
{
    struct mod_patch_info i;
    if (!m || mod_patch_info(m, &i)) return -ENODEV;
    if (i.len < 64) return -ENOEXEC;
    uint64_t shoff = *(const uint64_t *)(i.file + 0x28);
    int nsh = *(const uint16_t *)(i.file + 0x3C), shstr = *(const uint16_t *)(i.file + 0x3E);
    if (!nsh || shoff > i.len || (uint64_t)nsh * 64 > i.len - shoff || shstr >= nsh) return -ENOEXEC;
    s->file = i.file;
    s->len = i.len;
    s->base = i.lo;
    s->nsh = nsh;
    s->sh = i.file + shoff;
    uint64_t stroff = *(const uint64_t *)(s->sh + 64 * shstr + 0x18);
    s->names = stroff < i.len ? (const char *)i.file + stroff : "";
    s->off = (uint64_t *)kmalloc(sizeof(uint64_t) * (size_t)nsh);
    if (!s->off) return -ENOMEM;
    if (!mod_sec_layout(i.file, i.len, s->off, nsh)) {
        kmfree(s->off);
        return -ENOEXEC;
    }
    return 0;
}
#define SH_FLAGS(s, k) (*(const uint64_t *)((s)->sh + 64 * (k) + 0x08))
#define SH_SIZE(s, k)  (*(const uint64_t *)((s)->sh + 64 * (k) + 0x20))
#define SH_NAME(s, k)  (*(const uint32_t *)((s)->sh + 64 * (k)))

static int kg_mod_code(struct module *m, uint64_t a)
{
    struct kg_secs s;
    if (kg_secs_get(m, &s)) return 0;
    int yes = 0;
    for (int k = 1; k < s.nsh && !yes; k++)
        if ((SH_FLAGS(&s, k) & 6) == 6 && s.off[k] != ~0ull && a >= s.base + s.off[k] && a < s.base + s.off[k] + SH_SIZE(&s, k))
            yes = 1;
    kmfree(s.off);
    return yes;
}

#include "kgdb_insn.c"
#include "kgdb_core.c"

/* ------------------------------------------------------------ the controller */
static struct module *kg_self;
enum { C_READ, C_WRITE, C_REGS, C_SETREG, C_BREAK, C_UNBREAK, C_RESUME, C_STEP, C_LIST, C_N };
static const char *const kg_cname[C_N] = { "memory reads", "memory writes", "register reads", "register writes",
                                           "breakpoints set", "breakpoints taken out", "continues", "steps", "lists" };
static uint32_t kg_ccount[C_N];
static uint64_t kg_clog_ms;
static uint64_t kg_wlogged[W_N];

static int kg_ctl(void)
{
    if (!kg_armed) return -ENOTCONN;
    if (p_getpid() != kg_ctl_pid) return -EPERM;
    int tid = task_self(), free = -1;
    for (int i = 0; i < 8; i++) {
        if (kg_ctl_tids[i] == tid) { free = -2; break; }
        if (!kg_ctl_tids[i] && free == -1) free = i;
    }
    if (free >= 0) kg_ctl_tids[free] = tid;
    kg_ctl_ms = clock_ms();
    return 0;
}

static int kg_addr_word(const char *s, uint64_t *v)
{
    char *e;
    if (!s[0]) return -EINVAL;
    *v = kstrtoull(s, &e, 16);
    return *e ? -EINVAL : 0;
}
static int kg_hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* bytes as hex, a line */
static void kg_hex_out(struct ptext *t, const uint8_t *p, uint64_t n)
{
    static const char hx[] = "0123456789abcdef";
    char buf[257];
    for (uint64_t i = 0; i < n; i += 128) {
        int k = 0;
        for (uint64_t j = i; j < n && j < i + 128; j++) {
            buf[k++] = hx[p[j] >> 4];
            buf[k++] = hx[p[j] & 15];
        }
        buf[k] = 0;
        ptext_printf(t, "%s", buf);
    }
    ptext_printf(t, "\n");
}

/* a peer's address as the bridge says it: digits, dots, colons, hex, brackets only (what goes into the log) */
static int kg_peer_ok(const char *s)
{
    int n = 0;
    for (; s[n]; n++)
        if (n >= 63 || !(kg_hexval(s[n]) >= 0 || s[n] == '.' || s[n] == ':' || s[n] == '[' || s[n] == ']')) return 0;
    return n > 0;
}

static void kg_threads(struct ptext *t)
{
    int max = 1024;
    struct task_info *ti = (struct task_info *)kmalloc(sizeof *ti * (size_t)max);
    if (!ti) return;
    int n = task_list(ti, max);
    for (int i = 0; i < n; i++) {
        if (ti[i].state == 'Z') continue;
        struct task_dbg d;
        char fl[8];
        int k = 0;
        int dok = !task_dbg(ti[i].tid, &d);
        if (kg_is_parked(ti[i].tid)) fl[k++] = 'b';
        if (ti[i].tid == 0) fl[k++] = 'm';
        if (dok && d.running) fl[k++] = 'r';
        if (kg_is_ctl_task(ti[i].tid)) fl[k++] = 'd';
        if (!k) fl[k++] = '-';
        fl[k] = 0;
        ptext_printf(t, "%d %c %s\t%s\n", ti[i].tid, ti[i].state, fl, ti[i].name);
    }
    kmfree(ti);
}

static void kg_status(struct ptext *t)
{
    int nbp = 0;
    for (int i = 0; i < KDB_MAX_BP; i++) nbp += kdb_bps[i].state != KDB_BP_FREE;
    ptext_printf(t, "state %s\n", kg_armed ? "on" : "off");
    ptext_printf(t, "controller %d\n", kg_armed ? kg_ctl_pid : 0);
    ptext_printf(t, "breakpoints %d\n", nbp);
    ptext_printf(t, "stopped %d\n", kg_nparked());
    ptext_printf(t, "stops %llu\n", (unsigned long long)kg_nstops);
    ptext_printf(t, "force %d\n", kg_force);
    for (int w = 1; w < W_N; w++)
        if (kg_wtotal[w]) ptext_printf(t, "passed %s %llu\n", kg_wname[w], (unsigned long long)kg_wtotal[w]);
    if (kg_nnested) ptext_printf(t, "nested %llu\n", (unsigned long long)kg_nnested);
    if (kg_nstray) ptext_printf(t, "stray-steps %llu\n", (unsigned long long)kg_nstray);
    if (kg_nspurious) ptext_printf(t, "late-traps %llu\n", (unsigned long long)kg_nspurious);
    if (kg_nlost) ptext_printf(t, "lost-steps %llu\n", (unsigned long long)kg_nlost);
}

static void kg_hits(struct ptext *t)
{
    for (int i = 0; i < KDB_MAX_BP; i++) {
        if (kdb_bps[i].state == KDB_BP_FREE) continue;
        struct kg_bpx *x = &kg_bpx[i];
        ptext_printf(t, "%llx %llu %llu %llu %s", (unsigned long long)kdb_bps[i].addr, (unsigned long long)x->hits,
                     (unsigned long long)x->stops, (unsigned long long)x->passed, x->sym);
        for (int w = 1; w < W_N; w++)
            if (x->why[w]) ptext_printf(t, " %s=%llu", kg_wname[w], (unsigned long long)x->why[w]);
        ptext_printf(t, "\n");
    }
}

static void kg_off(const char *why)
{
    int was = kg_armed, nbp = 0, np = kg_nparked();
    for (int i = 0; i < KDB_MAX_BP; i++) nbp += kdb_bps[i].state != KDB_BP_FREE;
    kg_all_off();
    kg_ctl_pid = 0;
    for (int i = 0; i < 8; i++) kg_ctl_tids[i] = 0;
    if (was) klog(KLOG_INFO, "kgdb: off (%s): %d breakpoints out, %d stopped tasks go on", why, nbp, np);
}

/* /proc/kgdb: one command a write; the answer is what the same open file reads next */
static int kg_cmd(struct ptext *t, char *line)
{
    char *w[4];
    ptext_words(line, w, 4);
    const char *c = w[0];
    if (!strcmp(c, "status")) { kg_status(t); return 0; }
    if (!strcmp(c, "off")) {
        kg_off(kg_armed && p_getpid() == kg_ctl_pid ? "asked" : "asked by another program");
        return 0;
    }
    if (!strcmp(c, "on")) {
        int pid = p_getpid();
        if (pid <= 0) return -EPERM;
        if (kg_armed && pid != kg_ctl_pid && clock_ms() - kg_ctl_ms < KG_QUIET_MS) {
            ptext_printf(t, "the debugger program %d has it\n", kg_ctl_pid);
            return -EBUSY;
        }
        if (kg_armed && pid != kg_ctl_pid) kg_off("its program went quiet");
        int first = !kg_armed;
        kg_ctl_pid = pid;
        for (int i = 0; i < 8; i++) kg_ctl_tids[i] = 0;
        kg_ctl_ms = clock_ms();
        kg_armed = 1;
        kg_ctl();
        if (first) klog(KLOG_INFO, "kgdb: on (program %d): kernel tasks may stop at breakpoints until off or restart", pid);
        ptext_printf(t, "on %d\n", pid);
        return 0;
    }
    int rc = kg_ctl();
    if (rc) {
        ptext_printf(t, "%s\n", rc == -ENOTCONN ? "the kernel debugger is off" : "only the program that turned it on");
        return rc;
    }
    uint64_t a, n;
    if (!strcmp(c, "ping")) return 0;
    if (!strcmp(c, "hello") || !strcmp(c, "bye") || !strcmp(c, "refused")) {
        if (!kg_peer_ok(w[1])) return -EINVAL;
        klog(KLOG_INFO, c[0] == 'h' ? "kgdb: gdb connected from %s" : c[0] == 'b' ? "kgdb: gdb at %s left" :
                                      "kgdb: refused a connection from %s (not in /etc/devios/kgdb.conf)", w[1]);
        return 0;
    }
    if (!strcmp(c, "threads")) { kg_ccount[C_LIST]++; kg_threads(t); return 0; }
    if (!strcmp(c, "hits")) { kg_hits(t); return 0; }
    if (!strcmp(c, "events")) {
        struct kg_ev ev[48];
        int k = kg_events(ev, 48);
        for (int i = 0; i < k; i++) {
            if (ev[i].kind == KG_EV_STOP)
                ptext_printf(t, "stop %d %s %llx %d\n", ev[i].tid, ev[i].reason == KG_STOP_STEP ? "step" : "break",
                             (unsigned long long)ev[i].addr, ev[i].fresh);
            else if (ev[i].kind == KG_EV_REMOVED)
                ptext_printf(t, "removed %llx %s\n", (unsigned long long)ev[i].addr,
                             ev[i].why ? "on-the-debuggers-own-path" : "too-many-steps-at-once");
            else if (ev[i].kind == KG_EV_LEFT)
                ptext_printf(t, "left %d %llx\n", ev[i].tid, (unsigned long long)ev[i].addr);
            else
                ptext_printf(t, "ranon %d %llx %s\n", ev[i].tid, (unsigned long long)ev[i].addr,
                             ev[i].why > 0 && ev[i].why < W_N ? kg_wname[ev[i].why] : "?");
        }
        return 0;
    }
    if (!strcmp(c, "regs")) {
        uint64_t v[24];
        uint32_t av;
        kg_ccount[C_REGS]++;
        if (kg_addr_word(w[1], &a)) return -EINVAL;
        kspin_lock(&kg_lock);
        rc = kg_regs((int)a, v, &av);
        kspin_unlock(&kg_lock);
        if (rc) return rc;
        ptext_printf(t, "%x", av);
        for (int i = 0; i < 24; i++) ptext_printf(t, " %llx", (unsigned long long)v[i]);
        ptext_printf(t, "\n");
        return 0;
    }
    if (!strcmp(c, "setreg")) {
        uint64_t r, v;
        kg_ccount[C_SETREG]++;
        if (kg_addr_word(w[1], &a) || kg_addr_word(w[2], &r) || kg_addr_word(w[3], &v)) return -EINVAL;
        kspin_lock(&kg_lock);
        rc = kg_setreg((int)a, (int)r, v);
        kspin_unlock(&kg_lock);
        return rc;
    }
    if (!strcmp(c, "read")) {
        kg_ccount[C_READ]++;
        if (kg_addr_word(w[1], &a) || kg_addr_word(w[2], &n) || n > 2048) return -EINVAL;
        if (!kg_mem_ok(a, n, 0)) return -EFAULT;
        uint8_t m[2048];
        kg_code_copy(m, a, (int)n);               /* a breakpoint's 0xCC reads as the byte it covers */
        kg_hex_out(t, m, n);
        return 0;
    }
    if (!strcmp(c, "write")) {
        kg_ccount[C_WRITE]++;
        const char *h = w[2];
        size_t hl = strlen(h);
        if (kg_addr_word(w[1], &a) || !hl || (hl & 1)) return -EINVAL;
        n = hl / 2;
        if (!kg_mem_ok(a, n, 1) || (a < kg_self_hi && a + n > kg_self_lo)) return -EFAULT;
        for (uint64_t i = 0; i < n; i++)
            if (kg_hexval(h[2 * i]) < 0 || kg_hexval(h[2 * i + 1]) < 0) return -EINVAL;
        kspin_lock(&kg_lock);
        for (uint64_t i = 0; i < n; i++) {
            uint8_t b = (uint8_t)(kg_hexval(h[2 * i]) << 4 | kg_hexval(h[2 * i + 1]));
            int j = kg_bp_find(a + i);
            if (j >= 0) {
                kdb_bps[j].orig = b;                 /* a breakpoint there: it covers the new byte */
                if (kdb_bps[j].state == KDB_BP_LIFTED) *(volatile uint8_t *)(uintptr_t)(a + i) = b;
            } else *(volatile uint8_t *)(uintptr_t)(a + i) = b;
        }
        kspin_unlock(&kg_lock);
        kg_serialise();
        kg_lockcache_clear();
        return 0;
    }
    if (!strcmp(c, "break") || !strcmp(c, "unbreak")) {
        if (kg_addr_word(w[1], &a)) return -EINVAL;
        if (c[0] == 'u') { kg_ccount[C_UNBREAK]++; return kg_bp_clear(a); }
        char why[160];
        kg_ccount[C_BREAK]++;
        rc = kg_bp_set(a, why, (int)sizeof why);
        if (rc) ptext_printf(t, "%s\n", why);
        return rc;
    }
    if (!strcmp(c, "resume")) {
        /* resume STEP ONLY: tid to step one instruction or -1; -1: every stopped task the bridge has seen, else only
         * that one */
        char *e;
        long st = (long)kstrtoull(w[1][0] == '-' ? w[1] + 1 : w[1], &e, 10);
        if (w[1][0] == '-') st = -st;
        long on = (long)kstrtoull(w[2][0] == '-' ? w[2] + 1 : w[2], &e, 10);
        if (w[2][0] == '-') on = -on;
        kg_ccount[st >= 0 ? C_STEP : C_RESUME]++;
        ptext_printf(t, "%d\n", kg_resume((int)st, (int)on));
        return 0;
    }
    if (!strcmp(c, "force")) {
        kg_force = !strcmp(w[1], "on");
        kg_lockcache_clear();
        klog(KLOG_INFO, "kgdb: tasks %s stop where a spinlock may be held", kg_force ? "now also" : "no longer");
        return 0;
    }
    if (!strcmp(c, "sections") || !strcmp(c, "modfile")) {
        struct kg_secs s;
        kg_ccount[C_READ]++;
        rc = kg_secs_get(mod_find(w[1]), &s);
        if (rc) return rc;
        if (c[0] == 's') {
            /* every SHF_ALLOC section in the file's order (gdb pairs them so); one not loaded (empty) at the base */
            for (int k = 1; k < s.nsh; k++) {
                uint32_t nm = SH_NAME(&s, k);
                if (!(SH_FLAGS(&s, k) & 2)) continue;
                ptext_printf(t, "%d %llx %llx %llx %s\n", k, (unsigned long long)SH_FLAGS(&s, k),
                             (unsigned long long)(s.base + (s.off[k] == ~0ull ? 0 : s.off[k])),
                             (unsigned long long)SH_SIZE(&s, k), (const char *)s.names + nm);
            }
        } else {
            uint64_t off, len;
            if (kg_addr_word(w[2], &off) || kg_addr_word(w[3], &len) || len > 65536) { kmfree(s.off); return -EINVAL; }
            if (off > s.len) off = s.len;
            if (len > s.len - off) len = s.len - off;
            ptext_printf(t, "%llx ", (unsigned long long)s.len);
            kg_hex_out(t, s.file + off, len);
        }
        kmfree(s.off);
        return 0;
    }
    return -EINVAL;
}

/* ------------------------------------------------------------ the poller: the log, the controller's silence, stray lifts */
static int kg_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (kg_armed && now - kg_ctl_ms > KG_QUIET_MS) kg_off("its program said nothing for 15 s");
    kg_sweep();
    /* new stops, and breakpoints that had to go */
    for (int i = 0; i < KG_MAX_PARK; i++) {
        struct kg_park *p = &kg_parks[i];
        if (!p->used || p->logged) continue;
        p->logged = 1;
        char where[96];
        mod_addr_format(p->addr, where, (int)sizeof where);
        klog(KLOG_INFO, "kgdb: task %d stopped at %s (%s)", p->tid, where, p->reason == KG_STOP_STEP ? "step" : "breakpoint");
    }
    if (now - kg_clog_ms < 10000) return 0;
    kg_clog_ms = now;
    char b[400];
    int k = 0;
    for (int c = 0; c < C_N; c++)
        if (kg_ccount[c]) {
            k += ksnprintf(b + k, sizeof b - (size_t)k, "%s%u %s", k ? ", " : "", kg_ccount[c], kg_cname[c]);
            kg_ccount[c] = 0;
        }
    if (k) klog(KLOG_INFO, "kgdb: commands in the last 10 s: %s", b);
    k = 0;
    for (int w = 1; w < W_N; w++)
        if (kg_wtotal[w] != kg_wlogged[w]) {
            k += ksnprintf(b + k, sizeof b - (size_t)k, "%s%llu %s", k ? ", " : "",
                           (unsigned long long)(kg_wtotal[w] - kg_wlogged[w]), kg_wname[w]);
            kg_wlogged[w] = kg_wtotal[w];
        }
    if (k) klog(KLOG_INFO, "kgdb: breakpoints passed without a stop (where a task may not stop): %s", b);
    return 0;
}

/* ------------------------------------------------------------ the module */
static const struct kdb_ops kg_ops = { KDB_VERSION, sizeof(struct kdb_ops), kg_trap };
static struct ptext_file kg_file;

static int kg_init(struct module *self)
{
    kg_self = self;
    kg_armed = 0;
    kg_force = 0;
    kg_ctl_pid = 0;
    kg_nnotes = 0;
    struct mod_patch_info i;
    if (!mod_patch_info(self, &i)) { kg_self_lo = i.lo; kg_self_hi = i.hi; }
    uint64_t a, b;
    uint32_t sz;
    int kind;
    /* pm.asm's code, the entry stubs and the fault path among it: from the start to the end of the entry area */
    kg_ent_lo = 0;
    kg_ent_hi = 0x200000;
    if (!ksym_find("uentry_text_end", &b, &sz, &kind)) kg_ent_hi = b;
    else klog(KLOG_WARN, "kgdb: no uentry_text_end: no breakpoints below 0x%llx", (unsigned long long)kg_ent_hi);
    (void)a;
    int rc = kdb_provide(&kg_ops, self);
    if (rc) return rc;
    kg_file = (struct ptext_file){ "/proc/kgdb", kg_status, kg_cmd, 0, 0 };
    ptext_add(&kg_file, self);
    mod_poller_add(self, kg_poll, 0);
    klog(KLOG_INFO, "kgdb: loaded, off (dv-kgdb on turns it on for this boot)");
    return 0;
}

static int kg_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    (void)reload;
    if (kg_armed) { strlcpy(msg, "the kernel debugger is on (dv-kgdb off first)", (size_t)cap); return -EBUSY; }
    if (kg_nparked()) { strlcpy(msg, "stopped tasks are still on their way", (size_t)cap); return -EBUSY; }
    return 0;
}
static void kg_exit(struct module *self, int handover)
{
    (void)handover;
    kg_off("unloaded");
    kdb_provide(0, self);
}
static const struct mod_hook kg_hooks[] = { { "busy", (const void *)kg_busy }, { 0, 0 } };

#ifndef KGDBKO_VERSION
#define KGDBKO_VERSION "1.0"
#endif
MOD_INFO_BEGIN("kgdb", KGDBKO_VERSION, "Kernel debugger: gdb debugs the running kernel")
    .init = kg_init,
    .exit = kg_exit,
    .hooks = kg_hooks,
MOD_INFO_END
