/* livepatch.c -- live patches of the running core.
 * See livepatch.h for the interface and modular contract 5.4 for the rules;
 * dvpatch.h describes the file.
 *
 * APPLYING, in the caller's task on CPU 0:
 *   1. the file: an ELF64 relocatable with a .dvlp info section; its loaded
 *      sections go to the patch arena (in .bss, so below 2 GiB like the rest
 *      of the core), its undefined symbols are the running core's, by ksyms
 *      v2 key: what earlier patches added first (newest first), then the
 *      base image's table;
 *   2. the checks: from_rel = the effective core, every function's key names
 *      a function of the running core with old_size bytes whose SHA-256
 *      (relocated fields zeroed, .dvlp.relmask) is old_hash -- taken from its
 *      live body, which is an earlier patch's copy when one replaced it --
 *      and, while no patch is applied, its address is old_addr;
 *   3. the stop: the task hands the work to task 0, which runs it between
 *      two main-loop passes (kloop_step calls livepatch_step), so every other
 *      CPU-0 task is parked at a yield.  smp_run brings each free AP out of
 *      user mode into its scheduler loop, where it waits with interrupts off;
 *      an AP busy with a long job (smp_spawn_ap: the watchdog, offloads) is
 *      held by an NMI instead (debug_nmi -> livepatch_nmi);
 *   4. the stack check: every word from each stack pointer to its stack top
 *      (task 0, every task, each AP; an NMI-held AP's RIP too) is compared
 *      with the functions being replaced (the old body and the live one).
 *      A hit: resume, retry on the next pass, for up to 10 s; then
 *      "deferred" and a retry every 60 s from a background task;
 *   5. the write: E9 rel32 over each old entry (the 5 bytes are kept for the
 *      revert), CPUID on every CPU (serialising), resume.  Target: < 1 ms.
 * REVERTING the newest patch is the same stop with its arena range as the
 * busy range and the kept bytes written back.  The arena space of a reverted
 * patch is not reused: pointers to its functions may still be stored.
 *
 * This whole file is DV_NOPATCH: the patcher cannot patch itself. */
#include "livepatch.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"
#include "task.h"
#include "smp.h"
#include "proc.h"
#include "vfs.h"
#include "tls.h"
#include "clock.h"

DV_NOPATCH_FILE;

#define LP_ARENA      (4u << 20)       /* patch code and data, never moved */
#define LP_MAX        64               /* patches applied at once */
#define LP_MAX_FUNCS  512
#define LP_RETRY_US   (10u * 1000000u)
#define LP_DEFER_MS   60000u
#define LP_REL_MAX    12
#define LP_MAX_STACKS 1024

/* the arena is taken (dma_alloc: below 4 GiB, and
 * checked below 2 GiB for the patch code's rel32 calls into the core) at the
 * first patch, not reserved at boot: most boots never apply one.  It is never
 * given back (see REVERTING above: pointers into it may still be stored). */
static uint8_t *lp_arena;
static uint32_t lp_used;

struct lp_redir {
    uint64_t entry;                 /* the old function */
    uint64_t body;                  /* its new body */
    uint32_t size;
    uint8_t  saved[5];              /* what was at entry before */
    const char *name;
};
struct lp_export { const char *key; uint64_t addr; uint32_t size; int func; };
struct lp_patch {
    char from[LP_REL_MAX], to[LP_REL_MAX];
    uint64_t lo, hi;                /* its arena range */
    int nredir, nexp;
    struct lp_redir *redir;
    struct lp_export *exp;
    char *names;                    /* the keys (kmalloc) */
    void (*post)(void);
};
static struct lp_patch lp_list[LP_MAX];
static int lp_n;                    /* applied, oldest first */
static char lp_base_rel[LP_REL_MAX] = "r0";
static int lp_busy;                 /* one apply or revert at a time */

/* ------------------------------------------------------------------ the stop */
struct lp_req {
    int op;                         /* 1 apply, 2 revert */
    int n;                          /* entries */
    uint64_t *entry;                /* where to write */
    uint8_t (*bytes)[5];            /* what to write */
    int nbusy;
    uint64_t *blo, *bhi;            /* ranges no CPU may be in */
    const char **bname;
    volatile int done;
    int result;                     /* 0 written, 1 busy, < 0 error */
    char busy[96];
    uint64_t pause_us;
};
static struct lp_req *volatile lp_pending;

static volatile int lp_arrived, lp_go;
static volatile uint64_t lp_ap_rsp[SMP_MAX_CPUS];
static volatile int lp_nmi_want[SMP_MAX_CPUS], lp_nmi_parked[SMP_MAX_CPUS];
static volatile uint64_t lp_nmi_rip[SMP_MAX_CPUS], lp_nmi_rsp[SMP_MAX_CPUS], lp_nmi_cs[SMP_MAX_CPUS];
static volatile int lp_nmi_go = 1;
static uint64_t lp_slo[LP_MAX_STACKS], lp_shi[LP_MAX_STACKS];

static void serialise(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0) : "memory");
    (void)a; (void)b; (void)c; (void)d;
}

static uint64_t cur_rsp(void)
{
    uint64_t sp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(sp));
    return sp;
}

/* is w inside a busy range?  ret: a return address (lo, hi]; else [lo, hi) */
static int hit(const struct lp_req *r, uint64_t w, int ret)
{
    for (int i = 0; i < r->nbusy; i++)
        if (ret ? (w > r->blo[i] && w <= r->bhi[i]) : (w >= r->blo[i] && w < r->bhi[i])) return i;
    return -1;
}

static int scan(struct lp_req *r, uint64_t lo, uint64_t hi, const char *where)
{
    uint64_t mn = ~0ull, mx = 0;
    for (int i = 0; i < r->nbusy; i++) {
        if (r->blo[i] < mn) mn = r->blo[i];
        if (r->bhi[i] > mx) mx = r->bhi[i];
    }
    lo &= ~7ull;
    for (uint64_t p = lo; p + 8 <= hi; p += 8) {
        uint64_t w = *(volatile uint64_t *)(uintptr_t)p;
        if (w <= mn || w > mx) continue;
        int k = hit(r, w, 1);
        if (k >= 0) {
            ksnprintf(r->busy, sizeof r->busy, "%s, on %s", r->bname[k], where);
            return 1;
        }
    }
    return 0;
}

/* the stack an NMI-held AP was on: its pm.asm stack or its entry stack */
static uint64_t stack_top_of(uint64_t sp)
{
    uint64_t a = (uint64_t)(uintptr_t)ap_stacks, e = (uint64_t)(uintptr_t)ap_stacks_end;
    if (sp >= a && sp < e) return a + ((sp - a) / 16384 + 1) * 16384;
    return (sp & ~4095ull) + 4096;           /* elsewhere: to the end of its page */
}

/* an NMI can stop an AP in kernel mode still on a program's
 * stack (pm.asm's syscall entry, before it switches stacks); that stack is
 * not mapped here (a #PF in scan killed the lptest run).  Only the AP boot
 * stacks, the IST stacks and the tasks' stacks are scanned; the entry code
 * itself is never patched. */
static int nmi_stack_known(uint64_t sp, int ntask)
{
    if (sp >= (uint64_t)(uintptr_t)ap_stacks && sp < (uint64_t)(uintptr_t)ap_stacks_end) return 1;
    if (debug_ist_cpu(sp) >= 0) return 1;
    for (int i = 0; i < ntask; i++) if (sp >= lp_slo[i] && sp < lp_shi[i]) return 1;
    return 0;
}

static int check_all(struct lp_req *r, int cpus)
{
    char where[32];
    /* task 0: here, in kloop_step, on the boot stack */
    if (scan(r, cur_rsp(), (uint64_t)(uintptr_t)__stack_top, "the main loop")) return 1;
    int n = task_stack_ranges(lp_slo, lp_shi, LP_MAX_STACKS);
    if (n < 0 || n > LP_MAX_STACKS) { ksnprintf(r->busy, sizeof r->busy, "too many tasks"); return 1; }
    for (int i = 0; i < n; i++)
        if (scan(r, lp_slo[i], lp_shi[i], "a kernel task")) return 1;
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS; c++) {
        ksnprintf(where, sizeof where, "CPU %d", c);
        if (lp_nmi_parked[c]) {
            int k = hit(r, lp_nmi_rip[c], 0);
            if (k >= 0) { ksnprintf(r->busy, sizeof r->busy, "%s, running on CPU %d", r->bname[k], c); return 1; }
            if (!(lp_nmi_cs[c] & 3) && nmi_stack_known(lp_nmi_rsp[c], n) &&
                scan(r, lp_nmi_rsp[c], stack_top_of(lp_nmi_rsp[c]), where)) return 1;
        } else if (lp_ap_rsp[c]) {
            if (scan(r, lp_ap_rsp[c], (uint64_t)(uintptr_t)ap_stacks + (uint64_t)c * 16384, where)) return 1;
        }
    }
    return 0;
}

/* smp_run's job: part 0 (CPU 0) does the work while the others wait */
static void lp_rv(int part, int parts, void *arg)
{
    struct lp_req *r = arg;
    if (part) {
        int me = smp_cpu_index();
        if (me > 0 && me < SMP_MAX_CPUS) lp_ap_rsp[me] = cur_rsp();
        __atomic_add_fetch(&lp_arrived, 1, __ATOMIC_SEQ_CST);
        while (!__atomic_load_n(&lp_go, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
        serialise();
        return;
    }
    int cpus = smp_cpus(), held = 0;
    uint64_t t0 = clock_us();
    r->result = 0;
    while (__atomic_load_n(&lp_arrived, __ATOMIC_ACQUIRE) < parts - 1) {
        if (clock_us() - t0 > 200000) { r->result = -ETIME; ksnprintf(r->busy, sizeof r->busy, "a CPU did not stop"); break; }
        __asm__ volatile ("pause");
    }
    /* APs busy with a long job: an NMI holds them */
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && !r->result; c++)
        if (__atomic_load_n(&lp_nmi_want[c], __ATOMIC_ACQUIRE)) {
            r->result = -ETIME;
            ksnprintf(r->busy, sizeof r->busy, "CPU %d never answered the last NMI", c);
        }
    if (!r->result) __atomic_store_n(&lp_nmi_go, 0, __ATOMIC_RELEASE);
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && !r->result; c++) {
        if (!smp_ap_running(c)) continue;
        lp_nmi_want[c] = 1;
        held++;
        smp_send_nmi(c);
    }
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && held && !r->result; c++) {
        while (lp_nmi_want[c] && !__atomic_load_n(&lp_nmi_parked[c], __ATOMIC_ACQUIRE)) {
            if (clock_us() - t0 > 200000) { r->result = -ETIME; ksnprintf(r->busy, sizeof r->busy, "CPU %d did not stop", c); break; }
            __asm__ volatile ("pause");
        }
    }
    if (!r->result) {
        if (check_all(r, cpus)) r->result = 1;
        else {
            for (int i = 0; i < r->n; i++) {
                volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)r->entry[i];
                for (int k = 0; k < 5; k++) p[k] = r->bytes[i][k];
            }
        }
    }
    serialise();
    __atomic_store_n(&lp_go, 1, __ATOMIC_RELEASE);
    /* lp_nmi_go stays 1 until the next stop, so an NMI that comes late
     * passes straight through */
    __atomic_store_n(&lp_nmi_go, 1, __ATOMIC_RELEASE);
    uint64_t t1 = clock_us();
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && held; c++)
        while (__atomic_load_n(&lp_nmi_want[c], __ATOMIC_ACQUIRE) && clock_us() - t1 < 200000) __asm__ volatile ("pause");
}

int livepatch_nmi(struct dbg_regs *r)
{
    int me = smp_cpu_index();
    if (me <= 0 || me >= SMP_MAX_CPUS || !lp_nmi_want[me]) return 0;
    lp_nmi_rip[me] = r->rip;
    lp_nmi_rsp[me] = r->rsp;
    lp_nmi_cs[me] = r->cs;
    __atomic_store_n(&lp_nmi_parked[me], 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&lp_nmi_go, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    serialise();
    lp_nmi_parked[me] = 0;
    __atomic_store_n(&lp_nmi_want[me], 0, __ATOMIC_RELEASE);
    return 1;
}

void livepatch_step(void)
{
    struct lp_req *r = lp_pending;
    if (!r) return;
    lp_pending = 0;
    for (int c = 0; c < SMP_MAX_CPUS; c++) lp_ap_rsp[c] = 0;
    lp_arrived = 0;
    lp_go = 0;
    uint64_t t0 = clock_us();
    smp_run(lp_rv, r);
    r->pause_us = clock_us() - t0;
    __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
}

/* hand r to task 0 and wait for it: 0 written, 1 busy, < 0 error */
static int stop_once(struct lp_req *r)
{
    r->done = 0;
    r->busy[0] = 0;
    lp_pending = r;
    while (!__atomic_load_n(&r->done, __ATOMIC_ACQUIRE)) task_sleep_ms(1);
    return r->result;
}

/* retry while busy, up to limit_us; 0, 1 still busy, < 0 */
static int stop_retry(struct lp_req *r, uint64_t limit_us)
{
    uint64_t t0 = clock_us();
    for (;;) {
        int rc = stop_once(r);
        if (rc <= 0) return rc;
        if (clock_us() - t0 >= limit_us) return 1;
        task_sleep_ms(2);
    }
}

/* ------------------------------------------------------------------ symbols */
const char *livepatch_effective(void) { return lp_n ? lp_list[lp_n - 1].to : lp_base_rel; }
const char *livepatch_base(void) { return lp_base_rel; }
int livepatch_count(void) { return lp_n; }

static void log_running(void)
{
    klog(KLOG_INFO, "core: running %s (base %s patches %d)", livepatch_effective(), lp_base_rel, lp_n);
}

int pkg_state_core(const char *base, const char *effective, const char *patches_json) __attribute__((weak));
static void state_changed(void)
{
    char js[64 * 64];
    size_t o = 0;
    if (!pkg_state_core) return;
    o += (size_t)ksnprintf(js + o, sizeof js - o, "[");
    for (int i = 0; i < lp_n && o + 64 < sizeof js; i++)
        o += (size_t)ksnprintf(js + o, sizeof js - o, "%s{\"from\": \"%s\", \"to\": \"%s\", \"funcs\": %d}", i ? ", " : "",
                               lp_list[i].from, lp_list[i].to, lp_list[i].nredir);
    ksnprintf(js + o, sizeof js - o, "]");
    pkg_state_core(lp_base_rel, livepatch_effective(), js);
}

/* a key of the running core: what patches added (newest first), then ksyms */
static int resolve_key(const char *key, uint64_t *addr, uint32_t *size, int *func)
{
    for (int p = lp_n - 1; p >= 0; p--)
        for (int i = 0; i < lp_list[p].nexp; i++)
            if (!strcmp(lp_list[p].exp[i].key, key)) {
                *addr = lp_list[p].exp[i].addr;
                *size = lp_list[p].exp[i].size;
                *func = lp_list[p].exp[i].func;
                return 0;
            }
    int kind = 0;
    if (ksym_find(key, addr, size, &kind)) return -ENOENT;
    *func = (kind & KSYM_FUNC) != 0;
    return 0;
}

/* the body that runs today for the function at entry: the newest patch's
 * copy, or the entry itself */
static uint64_t live_body(uint64_t entry, uint32_t *size)
{
    for (int p = lp_n - 1; p >= 0; p--)
        for (int i = 0; i < lp_list[p].nredir; i++)
            if (lp_list[p].redir[i].entry == entry) {
                *size = lp_list[p].redir[i].size;
                return lp_list[p].redir[i].body;
            }
    return entry;
}

/* ------------------------------------------------------------------ the file */
#define SHT_RELA   4
#define SHT_NOBITS 8
#define SHF_ALLOC  2

struct lp_img {
    const uint8_t *f;
    size_t len;
    uint16_t shnum;
    const uint8_t *sh;
    uint64_t *addr;                 /* per section: where it was loaded, 0 */
    const uint8_t *syms;
    uint32_t nsym;
    const char *strs;
    size_t strsz;
    uint64_t *symval;
};

static const uint8_t *shdr(const struct lp_img *m, int i) { return m->sh + (size_t)i * 64; }
static uint64_t sh_off(const struct lp_img *m, int i) { return get_le64(shdr(m, i) + 24); }
static uint64_t sh_size(const struct lp_img *m, int i) { return get_le64(shdr(m, i) + 32); }
static uint32_t sh_type(const struct lp_img *m, int i) { return get_le32(shdr(m, i) + 4); }
static uint64_t sh_flags(const struct lp_img *m, int i) { return get_le64(shdr(m, i) + 8); }

static const char *sec_name(const struct lp_img *m, int i, int shstr)
{
    uint32_t n = get_le32(shdr(m, i));
    uint64_t o = sh_off(m, shstr), s = sh_size(m, shstr);
    return n < s ? (const char *)m->f + o + n : "";
}

static int fail(char *why, size_t cap, const char *what)
{
    ksnprintf(why, cap, "%s", what);
    return -EINVAL;
}

static int arena_get(char *why, size_t cap)
{
    if (lp_arena) return 0;
    uint8_t *a = dma_alloc(LP_ARENA, 4096);
    if (a && (uint64_t)(uintptr_t)a + LP_ARENA > 0x80000000ull) {
        dma_free(a, LP_ARENA);
        a = 0;
    }
    if (!a) return fail(why, cap, "no memory for the patch arena (4 MiB below 2 GiB)");
    lp_arena = a;
    klog(KLOG_INFO, "livepatch: arena %u KiB at %p", LP_ARENA / 1024, (void *)a);
    return 0;
}

/* load, link and check; fills the request and the patch record (not yet in
 * lp_list).  0, or < 0 with why. */
static int prepare(const uint8_t *f, size_t len, struct lp_patch *pt, struct lp_req *rq, char *why, size_t cap)
{
    struct lp_img m;
    memset(&m, 0, sizeof m);
    m.f = f;
    m.len = len;
    if (len < 64 || memcmp(f, "\x7f" "ELF", 4) || f[4] != 2 || f[5] != 1 || get_le16(f + 16) != 1 || get_le16(f + 18) != 62)
        return fail(why, cap, "not an x86-64 ELF relocatable");
    uint64_t shoff = get_le64(f + 40);
    m.shnum = get_le16(f + 60);
    int shstr = get_le16(f + 62);
    if (get_le16(f + 58) != 64 || !m.shnum || shoff + (uint64_t)m.shnum * 64 > len || shstr >= m.shnum)
        return fail(why, cap, "bad section table");
    m.sh = f + shoff;
    int symtab = -1, info = -1, mask = -1;
    for (int i = 1; i < m.shnum; i++) {
        if (sh_type(&m, i) != SHT_NOBITS && sh_off(&m, i) + sh_size(&m, i) > len) return fail(why, cap, "a section runs past the end");
        if (sh_type(&m, i) == 2) symtab = i;
        const char *nm = sec_name(&m, i, shstr);
        if (!strcmp(nm, ".dvlp")) info = i;
        if (!strcmp(nm, ".dvlp.relmask")) mask = i;
    }
    if (symtab < 0 || info < 0 || mask < 0) return fail(why, cap, "no .dvlp, .dvlp.relmask or symbol table: not a live patch");
    m.syms = f + sh_off(&m, symtab);
    m.nsym = (uint32_t)(sh_size(&m, symtab) / 24);
    int strsec = (int)get_le32(shdr(&m, symtab) + 40);
    if (strsec <= 0 || strsec >= m.shnum) return fail(why, cap, "bad symbol table");
    m.strs = (const char *)f + sh_off(&m, strsec);
    m.strsz = sh_size(&m, strsec);
    m.addr = kmalloc(sizeof(uint64_t) * m.shnum);
    m.symval = kmalloc(sizeof(uint64_t) * (m.nsym + 1));
    if (!m.addr || !m.symval) { kmfree(m.addr); kmfree(m.symval); return fail(why, cap, "out of memory"); }
    memset(m.addr, 0, sizeof(uint64_t) * m.shnum);
    int rc = -EINVAL;
    uint32_t used0 = lp_used, at = lp_used;
    if (arena_get(why, cap)) { rc = -ENOMEM; goto out; }

    /* 1. sections into the arena */
    for (int i = 1; i < m.shnum; i++) {
        if (!(sh_flags(&m, i) & SHF_ALLOC)) continue;
        uint64_t al = get_le64(shdr(&m, i) + 48), sz = sh_size(&m, i);
        if (al < 1) al = 1;
        if (al > 4096 || (al & (al - 1))) { fail(why, cap, "bad section alignment"); goto out; }
        at = (uint32_t)((at + al - 1) & ~(al - 1));
        if (sz > LP_ARENA - at) { fail(why, cap, "the patch arena is full (restart to clear it)"); goto out; }
        m.addr[i] = (uint64_t)(uintptr_t)(lp_arena + at);
        if (sh_type(&m, i) == SHT_NOBITS) memset(lp_arena + at, 0, sz);
        else memcpy(lp_arena + at, f + sh_off(&m, i), sz);
        at += (uint32_t)sz;
    }
    pt->lo = (uint64_t)(uintptr_t)(lp_arena + used0);
    pt->hi = (uint64_t)(uintptr_t)(lp_arena + at);

    /* 2. symbols */
    for (uint32_t k = 1; k < m.nsym; k++) {
        const uint8_t *s = m.syms + (size_t)k * 24;
        uint32_t nm = get_le32(s);
        uint16_t shn = get_le16(s + 6);
        const char *name = nm < m.strsz ? m.strs + nm : "";
        if (shn == 0) {
            if (!name[0]) { m.symval[k] = 0; continue; }
            uint64_t a; uint32_t sz; int fn;
            if (resolve_key(name, &a, &sz, &fn)) { ksnprintf(why, cap, "the running core has no single %s", name); goto out; }
            m.symval[k] = a;
        } else if (shn < m.shnum && m.addr[shn]) {
            m.symval[k] = m.addr[shn] + get_le64(s + 8);
        } else if (shn == 0xFFF1) {
            m.symval[k] = get_le64(s + 8);
        } else m.symval[k] = 0;
    }

    /* 3. relocations */
    for (int i = 1; i < m.shnum; i++) {
        if (sh_type(&m, i) != SHT_RELA) continue;
        int tgt = (int)get_le32(shdr(&m, i) + 44);
        if (tgt <= 0 || tgt >= m.shnum || !m.addr[tgt]) continue;
        const uint8_t *rr = f + sh_off(&m, i);
        uint64_t nr = sh_size(&m, i) / 24, tsz = sh_size(&m, tgt);
        for (uint64_t j = 0; j < nr; j++) {
            uint64_t off = get_le64(rr + j * 24), inf = get_le64(rr + j * 24 + 8);
            int64_t add = (int64_t)get_le64(rr + j * 24 + 16);
            uint32_t type = (uint32_t)inf, si = (uint32_t)(inf >> 32);
            if (si >= m.nsym || off + 8 > tsz + (type == 1 ? 0 : 4)) { fail(why, cap, "bad relocation"); goto out; }
            uint64_t S = m.symval[si], P = m.addr[tgt] + off;
            uint8_t *loc = (uint8_t *)(uintptr_t)P;
            int64_t v = (int64_t)(S + (uint64_t)add);
            if (type == 1) put_le64(loc, (uint64_t)v);
            else if (type == 2 || type == 4) {
                int64_t d = v - (int64_t)P;
                if (d != (int32_t)d) { fail(why, cap, "relocation out of range"); goto out; }
                put_le32(loc, (uint32_t)d);
            } else if (type == 10) {
                if ((uint64_t)v > 0xFFFFFFFFull) { fail(why, cap, "relocation out of range"); goto out; }
                put_le32(loc, (uint32_t)v);
            } else if (type == 11) {
                if (v != (int32_t)v) { fail(why, cap, "relocation out of range"); goto out; }
                put_le32(loc, (uint32_t)v);
            } else { ksnprintf(why, cap, "unsupported relocation type %u", type); goto out; }
        }
    }

    /* 4. the info */
    const struct dvlp_info *in = (const struct dvlp_info *)(uintptr_t)m.addr[info];
    if (in->magic != DVLP_MAGIC || in->info_version != 1) { fail(why, cap, "bad .dvlp info"); goto out; }
    memcpy(pt->from, in->from_rel, LP_REL_MAX);
    memcpy(pt->to, in->to_rel, LP_REL_MAX);
    pt->from[LP_REL_MAX - 1] = pt->to[LP_REL_MAX - 1] = 0;
    pt->post = in->post;
    if (strcmp(pt->from, livepatch_effective())) {
        ksnprintf(why, cap, "made for %s, the running core is %s", pt->from, livepatch_effective());
        goto out;
    }
    if (!in->nfuncs || in->nfuncs > LP_MAX_FUNCS) { fail(why, cap, "bad function count"); goto out; }
    const uint8_t *mk = f + sh_off(&m, mask), *mend = mk + sh_size(&m, mask);
    if (mend - mk < 8 || memcmp(mk, "DVRM", 4) || get_le32(mk + 4) != in->nfuncs) { fail(why, cap, "bad .dvlp.relmask"); goto out; }
    mk += 8;
    int n = (int)in->nfuncs;
    pt->redir = kmalloc(sizeof(struct lp_redir) * (size_t)n);
    rq->entry = kmalloc(sizeof(uint64_t) * (size_t)n);
    rq->bytes = kmalloc(5 * (size_t)n);
    rq->blo = kmalloc(sizeof(uint64_t) * 2 * (size_t)n);
    rq->bhi = kmalloc(sizeof(uint64_t) * 2 * (size_t)n);
    rq->bname = kmalloc(sizeof(char *) * 2 * (size_t)n);
    if (!pt->redir || !rq->entry || !rq->bytes || !rq->blo || !rq->bhi || !rq->bname) { fail(why, cap, "out of memory"); goto out; }
    for (int i = 0; i < n; i++) {
        const struct dvlp_func *fn = &in->funcs[i];
        uint64_t a; uint32_t sz; int isfn;
        if (resolve_key(fn->name, &a, &sz, &isfn) || !isfn) { ksnprintf(why, cap, "no function %s in the running core", fn->name); goto out; }
        for (int j = 0; j < i; j++) if (rq->entry[j] == a) { ksnprintf(why, cap, "%s twice", fn->name); goto out; }
        if (!lp_n && a != fn->old_addr) {
            ksnprintf(why, cap, "%s is at 0x%llx, not 0x%llx: the running core is not the %s build", fn->name,
                      (unsigned long long)a, (unsigned long long)fn->old_addr, pt->from);
            goto out;
        }
        uint32_t bsz = sz;
        uint64_t body = live_body(a, &bsz);
        if (fn->old_size < 5 || bsz != fn->old_size) { ksnprintf(why, cap, "%s: size %u, the patch expects %u", fn->name, bsz, fn->old_size); goto out; }
        /* old_hash over the live body, relocated fields zeroed */
        if (mend - mk < 4) { fail(why, cap, "short .dvlp.relmask"); goto out; }
        uint32_t nm = get_le32(mk);
        mk += 4;
        if ((uint64_t)(mend - mk) < (uint64_t)nm * 4) { fail(why, cap, "short .dvlp.relmask"); goto out; }
        uint8_t *tmp = kmalloc(fn->old_size);
        if (!tmp) { fail(why, cap, "out of memory"); goto out; }
        memcpy(tmp, (const void *)(uintptr_t)body, fn->old_size);
        for (uint32_t k = 0; k < nm; k++) {
            uint32_t e = get_le32(mk + 4 * k), o = e & 0xFFFFFF, w = e >> 24;
            for (uint32_t q = 0; q < w && o + q < fn->old_size; q++) tmp[o + q] = 0;
        }
        mk += 4 * nm;
        uint8_t h[32];
        sha256(tmp, fn->old_size, h);
        kmfree(tmp);
        if (memcmp(h, fn->old_hash, 16)) { ksnprintf(why, cap, "%s is not the function the patch was made for", fn->name); goto out; }
        uint64_t nb = (uint64_t)(uintptr_t)fn->new_fn;
        if (nb < pt->lo || nb >= pt->hi) { ksnprintf(why, cap, "%s: the new body is outside the patch", fn->name); goto out; }
        int64_t d = (int64_t)nb - (int64_t)(a + 5);
        if (d != (int32_t)d) { fail(why, cap, "jump out of range"); goto out; }
        struct lp_redir *rd = &pt->redir[i];
        rd->entry = a;
        rd->body = nb;
        rd->size = fn->old_size;
        rd->name = fn->name;
        memcpy(rd->saved, (const void *)(uintptr_t)a, 5);
        rq->entry[i] = a;
        rq->bytes[i][0] = 0xE9;
        put_le32(rq->bytes[i] + 1, (uint32_t)(int32_t)d);
        rq->blo[2 * i] = a;
        rq->bhi[2 * i] = a + fn->old_size;
        rq->bname[2 * i] = fn->name;
        rq->blo[2 * i + 1] = body;
        rq->bhi[2 * i + 1] = body + fn->old_size;
        rq->bname[2 * i + 1] = fn->name;
    }
    pt->nredir = n;
    rq->n = n;
    rq->nbusy = 2 * n;
    rq->op = 1;

    /* 5. what the patch adds, for later patches */
    {
        uint32_t ne = 0, nb = 0;
        int firstg = (int)get_le32(shdr(&m, symtab) + 44);
        for (uint32_t k = (uint32_t)firstg; k < m.nsym; k++) {
            const uint8_t *s = m.syms + (size_t)k * 24;
            if (get_le16(s + 6) && (s[4] >> 4) == 1) { ne++; nb += (uint32_t)strlen(m.strs + get_le32(s)) + 1; }
        }
        for (int i = 0; i < n; i++) nb += (uint32_t)strlen(in->funcs[i].name) + 1;
        pt->exp = kmalloc(sizeof(struct lp_export) * (ne + 1));
        pt->names = kmalloc(nb + 1);
        if (!pt->exp || !pt->names) { fail(why, cap, "out of memory"); goto out; }
        char *w = pt->names;
        for (uint32_t k = (uint32_t)firstg; k < m.nsym; k++) {
            const uint8_t *s = m.syms + (size_t)k * 24;
            if (!get_le16(s + 6) || (s[4] >> 4) != 1) continue;
            struct lp_export *x = &pt->exp[pt->nexp++];
            size_t l = strlen(m.strs + get_le32(s)) + 1;
            memcpy(w, m.strs + get_le32(s), l);
            x->key = w;
            w += l;
            x->addr = m.symval[k];
            x->size = (uint32_t)get_le64(s + 16);
            x->func = (s[4] & 15) == 2;
        }
        for (int i = 0; i < n; i++) {
            size_t l = strlen(in->funcs[i].name) + 1;
            memcpy(w, in->funcs[i].name, l);
            pt->redir[i].name = w;
            rq->bname[2 * i] = rq->bname[2 * i + 1] = w;
            w += l;
        }
    }
    if (in->pre && in->pre()) { fail(why, cap, "its pre() refused"); goto out; }
    lp_used = at;
    rc = 0;
out:
    if (rc) lp_used = used0;
    kmfree(m.addr);
    kmfree(m.symval);
    return rc;
}

static void free_req(struct lp_req *r)
{
    kmfree(r->entry); kmfree(r->bytes); kmfree(r->blo); kmfree(r->bhi); kmfree(r->bname);
    memset(r, 0, sizeof *r);
}

static void free_patch(struct lp_patch *p)
{
    kmfree(p->redir); kmfree(p->exp); kmfree(p->names);
    memset(p, 0, sizeof *p);
}

/* the patch is in: record it and log */
static void applied(struct lp_patch *pt, struct lp_req *rq)
{
    lp_list[lp_n++] = *pt;
    memset(pt, 0, sizeof *pt);
    struct lp_patch *p = &lp_list[lp_n - 1];
    klog(KLOG_INFO, "livepatch: applied %s -> %s funcs %d pause %llu us", p->from, p->to, p->nredir,
         (unsigned long long)rq->pause_us);
    if (p->post) p->post();
    log_running();
    state_changed();
}

/* deferred: retry every 60 s until it goes in (or the running core moves on) */
struct lp_defer { struct lp_patch pt; struct lp_req rq; };
static void defer_task(void *arg)
{
    struct lp_defer *d = arg;
    for (;;) {
        task_sleep_ms(LP_DEFER_MS);
        if (strcmp(d->pt.from, livepatch_effective())) {
            klog(KLOG_ERR, "livepatch: FAILED %s: the running core moved on to %s", d->pt.to, livepatch_effective());
            break;
        }
        if (lp_busy) continue;
        lp_busy = 1;
        int rc = stop_retry(&d->rq, LP_RETRY_US);
        if (rc == 0) { applied(&d->pt, &d->rq); lp_busy = 0; break; }
        lp_busy = 0;
        if (rc < 0) { klog(KLOG_ERR, "livepatch: FAILED %s: %s", d->pt.to, d->rq.busy); break; }
        klog(KLOG_WARN, "livepatch: deferred %s (busy: %s)", d->pt.to, d->rq.busy);
    }
    free_patch(&d->pt);
    free_req(&d->rq);
    kmfree(d);
}

static void refresh_base(void);
int livepatch_apply(const uint8_t *file, size_t len, int trusted, char *why, size_t cap)
{
    static struct lp_patch pt;
    static struct lp_req rq;
    char to[LP_REL_MAX] = "?";
    if (!trusted && !kcmdline_has("livepatch.unsigned")) {
        ksnprintf(why, cap, "an unsigned patch (allowed only with livepatch.unsigned=1)");
        klog(KLOG_ERR, "livepatch: FAILED ?: %s", why);
        return -EPERM;
    }
    if (task_in_main()) { ksnprintf(why, cap, "called on the main loop"); return -EAGAIN; }
    if (lp_busy) { ksnprintf(why, cap, "another patch is being applied"); return -EBUSY; }
    if (lp_n == LP_MAX) { ksnprintf(why, cap, "%d patches applied: restart to clear them", LP_MAX); return -ENOSPC; }
    lp_busy = 1;
    if (lp_n == 0) refresh_base();          /* the updater may have adopted or moved the core since boot */
    memset(&pt, 0, sizeof pt);
    memset(&rq, 0, sizeof rq);
    int rc = prepare(file, len, &pt, &rq, why, cap);
    if (rc) {
        if (pt.to[0]) memcpy(to, pt.to, LP_REL_MAX);
        klog(KLOG_ERR, "livepatch: FAILED %s: %s", to, why);
        free_patch(&pt);
        free_req(&rq);
        lp_busy = 0;
        return rc;
    }
    rc = stop_retry(&rq, LP_RETRY_US);
    if (rc == 0) {
        applied(&pt, &rq);
        free_req(&rq);
        lp_busy = 0;
        why[0] = 0;
        return 0;
    }
    if (rc < 0) {
        ksnprintf(why, cap, "%s", rq.busy[0] ? rq.busy : "the CPUs could not be stopped");
        klog(KLOG_ERR, "livepatch: FAILED %s: %s", pt.to, why);
        lp_used = (uint32_t)(pt.lo - (uint64_t)(uintptr_t)lp_arena);
        free_patch(&pt);
        free_req(&rq);
        lp_busy = 0;
        return rc;
    }
    ksnprintf(why, cap, "busy: %s", rq.busy);
    klog(KLOG_WARN, "livepatch: deferred %s (busy: %s)", pt.to, rq.busy);
    struct lp_defer *d = kmalloc(sizeof *d);
    if (d) {
        d->pt = pt;
        d->rq = rq;
        memset(&pt, 0, sizeof pt);
        memset(&rq, 0, sizeof rq);
        if (task_spawn("livepatch-retry", defer_task, d, 0) < 0) { free_patch(&d->pt); free_req(&d->rq); kmfree(d); }
    } else {
        free_patch(&pt);
        free_req(&rq);
    }
    lp_busy = 0;
    return 1;
}

int livepatch_apply_path(const char *path, int trusted, char *why, size_t cap)
{
    void *d;
    size_t n;
    int rc = vfs_read_all(path, &d, &n, 16u << 20);
    if (rc) {
        ksnprintf(why, cap, "cannot read %s (%d)", path, rc);
        klog(KLOG_ERR, "livepatch: FAILED ?: %s", why);
        return rc;
    }
    rc = livepatch_apply(d, n, trusted, why, cap);
    kmfree(d);
    return rc;
}

int livepatch_revert(char *why, size_t cap)
{
    if (task_in_main()) { ksnprintf(why, cap, "called on the main loop"); return -EAGAIN; }
    if (!lp_n) { ksnprintf(why, cap, "no patch is applied"); return -ENOENT; }
    if (lp_busy) { ksnprintf(why, cap, "a patch is being applied"); return -EBUSY; }
    lp_busy = 1;
    struct lp_patch *p = &lp_list[lp_n - 1];
    struct lp_req rq;
    static const char *range_name = "the patch's own code";
    memset(&rq, 0, sizeof rq);
    rq.entry = kmalloc(sizeof(uint64_t) * (size_t)p->nredir);
    rq.bytes = kmalloc(5 * (size_t)p->nredir);
    rq.blo = kmalloc(sizeof(uint64_t));
    rq.bhi = kmalloc(sizeof(uint64_t));
    rq.bname = kmalloc(sizeof(char *));
    if (!rq.entry || !rq.bytes || !rq.blo || !rq.bhi || !rq.bname) {
        free_req(&rq);
        lp_busy = 0;
        ksnprintf(why, cap, "out of memory");
        return -ENOMEM;
    }
    for (int i = p->nredir - 1, k = 0; i >= 0; i--, k++) {
        rq.entry[k] = p->redir[i].entry;
        memcpy(rq.bytes[k], p->redir[i].saved, 5);
    }
    rq.n = p->nredir;
    rq.blo[0] = p->lo;
    rq.bhi[0] = p->hi;
    rq.bname[0] = range_name;
    rq.nbusy = 1;
    rq.op = 2;
    int rc = stop_retry(&rq, LP_RETRY_US);
    if (rc) {
        ksnprintf(why, cap, rc > 0 ? "busy: %s" : "%s", rq.busy);
        klog(KLOG_ERR, "livepatch: revert of %s refused: %s", p->to, why);
        free_req(&rq);
        lp_busy = 0;
        return rc > 0 ? -EBUSY : rc;
    }
    klog(KLOG_INFO, "livepatch: reverted %s -> %s funcs %d pause %llu us", p->to, p->from, p->nredir,
         (unsigned long long)rq.pause_us);
    free_req(&rq);
    free_patch(p);
    lp_n--;
    lp_busy = 0;
    log_running();
    state_changed();
    why[0] = 0;
    return 0;
}

/* ------------------------------------------------------------------ the command */
static int lp_main(int argc, char **argv)
{
    char why[200];
    if (argc < 2 || !strcmp(argv[1], "status")) {
        p_printf("core: running %s (base %s patches %d); patch arena %u of %u KiB used\n", livepatch_effective(),
                 lp_base_rel, lp_n, lp_used / 1024, LP_ARENA / 1024);
        for (int i = 0; i < lp_n; i++) {
            struct lp_patch *p = &lp_list[i];
            p_printf("  %s -> %s: %d functions, %d added symbols, %llu bytes\n", p->from, p->to, p->nredir, p->nexp,
                     (unsigned long long)(p->hi - p->lo));
            if (argc > 2 && !strcmp(argv[2], "-v"))
                for (int k = 0; k < p->nredir; k++)
                    p_printf("    %s 0x%llx -> 0x%llx\n", p->redir[k].name, (unsigned long long)p->redir[k].entry,
                             (unsigned long long)p->redir[k].body);
        }
        return 0;
    }
    if (!strcmp(argv[1], "apply") && argc == 3) {
        int rc = livepatch_apply_path(argv[2], 0, why, sizeof why);
        if (rc == 0) { p_printf("livepatch: applied; core: running %s\n", livepatch_effective()); return 0; }
        p_printf("livepatch: %s: %s\n", rc > 0 ? "deferred" : "FAILED", why);
        return rc > 0 ? 2 : 1;
    }
    if (!strcmp(argv[1], "revert") && argc == 2) {
        int rc = livepatch_revert(why, sizeof why);
        if (rc == 0) { p_printf("livepatch: reverted; core: running %s\n", livepatch_effective()); return 0; }
        p_printf("livepatch: revert FAILED: %s\n", why);
        return 1;
    }
    p_printf("usage: livepatch [status [-v] | apply FILE.dvlp | revert]\n");
    return 1;
}

static const struct proc_prog lp_prog = {
    "livepatch", lp_main, "apply, revert or list live patches of the running core",
    "livepatch                  the running core and its patches (status -v: every function)\n"
    "livepatch apply FILE.dvlp  patch the running core (needs livepatch.unsigned=1 unless the package manager does it)\n"
    "livepatch revert           take the newest patch back out\n"
};

/* a fresh install gets it when the first check adopts the packages), else /etc/devios-release's core= line.
 * Read at boot and again before a patch when none is applied yet. */
static int take_rel(const char *s)
{
    size_t k = 0;
    char r[LP_REL_MAX];
    while (s[k] && s[k] != '"' && s[k] != '\n' && s[k] != '\r' && s[k] != ' ' && k + 1 < LP_REL_MAX) { r[k] = s[k]; k++; }
    if (!k) return 0;
    r[k] = 0;
    memcpy(lp_base_rel, r, k + 1);
    return 1;
}
static void refresh_base(void)
{
    void *d;
    size_t n;
    const char *b = kcmdline_get("livepatch.base");
    if (b && b[0] && take_rel(b)) return;
    if (!vfs_read_all("/var/lib/dvpkg/state.json", &d, &n, 1u << 20)) {
        char *z = kmalloc(n + 1);
        int got = 0;
        if (z) {
            memcpy(z, d, n);
            z[n] = 0;
            const char *c = strstr(z, "\"core\"");
            const char *s = c ? strstr(c, "\"base\"") : 0;
            if (s) {
                s += 6;
                while (*s == ' ' || *s == ':') s++;
                if (*s == '"') got = take_rel(s + 1);
            }
            kmfree(z);
        }
        kmfree(d);
        if (got) return;
    }
    if (!vfs_read_all("/etc/devios-release", &d, &n, 4096)) {
        char *z = kmalloc(n + 1);
        if (z) {
            memcpy(z, d, n);
            z[n] = 0;
            const char *s = strstr(z, "core=");
            if (s) take_rel(s + 5);
            kmfree(z);
        }
        kmfree(d);
    }
}

/* pkg_init (update_init, after livepatch_init): the core this boot runs,
 * from the installed release's core package */
void livepatch_set_base(const char *rel)
{
    if (lp_n || !rel || !rel[0] || !strcmp(rel, lp_base_rel)) return;
    take_rel(rel);
    log_running();
}

void livepatch_init(void)
{
    refresh_base();
    proc_register(&lp_prog);
    log_running();
}
