/* livepatch.c -- the live patcher: changed functions of the running core and of loaded add-ons are replaced while
 * everything keeps running.  The add-on livepatch.ko (the core's; kernel round
 * 3: add-ons too, and an add-on itself).  livepatch.h has the interface, lphook.c is the core's side, dvpatch.h
 * describes the file, modular contract 5.4 has the rules.
 *
 * APPLYING, in the caller's task:
 *   1. the target: the core, or the add-on the file names (info_version 2), with the module lock held;
 *   2. the file: an ELF64 relocatable with a .dvlp info section; its loaded sections go to memory of its own below
 *      2 GiB; its undefined symbols are the target's: what earlier patches of the target added first (newest first),
 *      then the core's symbol table (ksyms v2 keys), or the add-on's own symbols (from the .ko it was linked from,
 *      laid out as module.c did) and after them what the core and its other add-ons export;
 *   3. the checks: the target is the one the patch was made for (the core: from_rel is the effective release; an
 *      add-on: from_sha is its file, or what the last patch made of it), every function's key names a function with
 *      old_size bytes whose SHA-256 (relocated fields zeroed, .dvlp.relmask) is old_hash -- taken from its live
 *      body, which is an earlier patch's copy when one replaced it -- and, in a core without patches, at old_addr;
 *   4. the stop: the task hands the work to task 0, which runs it between two main-loop passes (kloop_step calls
 *      livepatch_step), so every other CPU-0 task is parked at a yield.  smp_run brings each free AP out of user mode
 *      into its scheduler loop, where it waits with interrupts off; an AP busy with a long job (smp_spawn_ap: the
 *      watchdog, offloads) is held by an NMI instead (debug_nmi -> livepatch_nmi);
 *   5. the stack check: is a function that is being replaced (the old body or the live one) in use on a stack: task
 *      0's, every task's, each AP's (an NMI-held AP: its RIP too)?  See calls().  If so: resume, retry on the next
 *      pass, for up to 10 s; then "deferred" and a retry every 60 s from a background task;
 *   6. the write: E9 rel32 over each old entry (the 5 bytes are kept for the revert), then the new initial values
 *      (DV_NEWVAL) and DV_ATPATCH's code, CPUID on every CPU (serialising), resume.  Target: < 1 ms.
 * REVERTING the newest patch of a target is the same stop with the patch's memory as the busy range and the kept bytes
 * written back.  Its memory stays until the restart (an add-on's: until the add-on goes): pointers to its functions
 * may still be stored.
 *
 * An add-on that is unloaded, reloaded or crashes takes its patches with it: the next instance comes from a file, so
 * after a crash the version it was loaded from runs again.  This file cannot be patched, only reloaded: the list is
 * the core's (livepatch_core.state), and the next version of the patcher goes on with it. */
#include "livepatch.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"
#include "task.h"
#include "smp.h"
#include "vfs.h"
#include "tls.h"
#include "clock.h"
#include "module.h"
#include "modlive.h"
#include "modset.h"
#include "ptext.h"
#include "kexports_add.h"

DV_NOPATCH_FILE;
_Static_assert(sizeof(struct dvlp_func) == 48 && sizeof(struct dvlp_info) == 200 && sizeof(struct dvlp_val) == 32, "the file's form (dvpatch.h)");

#define LP_STATE_V    1                /* struct lp_state and what it points at: raise it with any change */
#define LP_MAX        96               /* patches applied at once */
#define LP_MAX_FUNCS  512
#define LP_MAX_BYTES  (4u << 20)
#define LP_RETRY_US   (10u * 1000000u)
#define LP_REL_MAX    12
#define LP_MAX_STACKS 1024

struct lp_redir {
    uint64_t entry;                    /* the old function */
    uint64_t body;                     /* its new body */
    uint32_t size;                     /* of the new body */
    uint8_t  saved[5];                 /* what was at entry before */
    const char *name;
};
struct lp_export { const char *key; uint64_t addr; uint32_t size; int func; };
struct lp_val { uint64_t at; const uint8_t *with; uint32_t size; uint8_t *saved; };
struct lp_patch {
    char from[LP_REL_MAX], to[LP_REL_MAX];     /* the core's releases; an add-on's: 8 digits of each file's SHA-256 */
    struct module *m;                  /* 0: the core */
    char mod[MOD_NAME_MAX];
    uint32_t instance;                 /* of m */
    uint8_t from_sha[32], to_sha[32];
    struct lp_code *code;
    int nredir, nexp, nval, nrun;
    struct lp_redir *redir;
    struct lp_export *exp;
    struct lp_val *val;
    char *names;                       /* the keys */
    void (*const *run)(void);
    void (*post)(void);
};
struct lp_state {
    uint32_t version;
    int n;                             /* applied, oldest first */
    struct lp_patch list[LP_MAX];
};
static struct lp_state *S;
static struct module *self;
static int lp_busy;                    /* one apply or revert at a time */

/* ------------------------------------------------------------------ the stop */
struct lp_req {
    int undo;
    int n;                             /* entries */
    uint64_t *entry;                   /* where to write */
    uint8_t (*bytes)[5];               /* what to write */
    int nbusy;
    uint64_t *blo, *bhi;               /* ranges no CPU may be in */
    const char **bname;
    struct lp_patch *p;                /* its new values and its code for the stop */
    uint64_t own;                      /* the caller's stack below this is the patcher's own (OWN_STACK) */
    uint64_t *words;                   /* `stacks`: only look, at what is on the stacks */
    int nwords, maxwords;
    int result;                        /* 0 written, 1 busy, < 0 error */
    char busy[96];
    uint64_t pause_us;
};
static volatile int lp_arrived, lp_go;
static volatile uint64_t lp_ap_fp[SMP_MAX_CPUS];
static uint64_t lp_slo[LP_MAX_STACKS], lp_shi[LP_MAX_STACKS];
#define C (&livepatch_core)

static void serialise(void)
{
    uint32_t a = 0, b, c = 0, d;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d) : : "memory");
}

/* is w inside a busy range?  ret: a return address, so not the first byte.  (One past the end is what a call of a
 * function that never returns leaves behind: nothing comes back there, and it is where the next function starts.) */
static int hit(const struct lp_req *r, uint64_t w, int ret)
{
    for (int i = 0; i < r->nbusy; i++)
        if (w >= r->blo[i] + (ret != 0) && w < r->bhi[i]) return i;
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
        if (r->words) {
            if (w >= 0x100000 && w < 0x80000000ull && r->nwords < r->maxwords) r->words[r->nwords++] = w;
            continue;
        }
        if (w <= mn || w >= mx) continue;
        int k = hit(r, w, 1);
        if (k >= 0) {
            ksnprintf(r->busy, sizeof r->busy, "%s, on %s", r->bname[k], where);
            return 1;
        }
    }
    return 0;
}

/* A word on a stack that points into a function is not always a call in use.  What earlier calls left in the unused
 * places of a frame stays there for as long as the task sleeps: by scan() alone klog, kmfree or vfs_read would be busy
 * at every moment.  The kernel has frame pointers ([rbp] is the caller's rbp, [rbp + 8] the return address), and from
 * the innermost frame outwards those are all the calls there are.  Where a function without one comes (built with
 * -fomit-frame-pointer, assembly, unknown), every word from there to the stack's top counts again. */
static int has_frame(uint64_t w)
{
    static char b[192];
    mod_addr_format(w, b, sizeof b);                           /* name+0xoffset/0xsize */
    const char *plus = strrchr(b, '+');
    if (!plus || strncmp(plus, "+0x", 3)) return 0;
    for (uint64_t a = w - kstrtoull(plus + 1, 0, 16); a + 3 <= w; a++) {
        const uint8_t *c = (const uint8_t *)(uintptr_t)a;
        if (c[0] == 0x48 && c[1] == 0x89 && c[2] == 0xE5) return 1;                 /* mov %rsp, %rbp */
    }
    return 0;
}
/* slot: where the innermost return address is; bp: rbp of the function it returns into */
static int calls(struct lp_req *r, uint64_t slot, uint64_t bp, uint64_t hi, const char *where)
{
    for (int n = 0; slot >= 4096 && slot + 8 <= hi; n++) {
        uint64_t w = *(volatile uint64_t *)(uintptr_t)slot;
        if (scan(r, slot, slot + 8, where)) return 1;
        if (n > 200 || (bp & 7) || bp <= slot || bp + 16 > hi || !has_frame(w)) return scan(r, slot + 8, hi, where);
        slot = bp + 8;
        bp = *(volatile uint64_t *)(uintptr_t)bp;
    }
    return 0;
}
/* is a busy function in use on this stack?  slot, bp: as calls(); lo: where the live part of the stack starts */
static int in_use(struct lp_req *r, uint64_t lo, uint64_t slot, uint64_t bp, uint64_t hi, const char *where)
{
    if (!r->words && !scan(r, lo, hi, where)) return 0;         /* mostly: no such word at all */
    r->busy[0] = 0;
    return calls(r, slot, bp, hi, where);
}

/* the stack an NMI-held AP was on: its pm.asm stack or its entry stack */
static uint64_t stack_top_of(uint64_t sp)
{
    uint64_t a = (uint64_t)(uintptr_t)ap_stacks, e = (uint64_t)(uintptr_t)ap_stacks_end;
    if (sp >= a && sp < e) return a + ((sp - a) / 16384 + 1) * 16384;
    return (sp & ~4095ull) + 4096;     /* elsewhere: to the end of its page */
}

/* an NMI can stop an AP in kernel mode still on a program's stack (pm.asm's syscall entry, before it
 * switches stacks); that stack is not mapped here.  Only the AP boot stacks, the IST stacks and the tasks' stacks are
 * scanned; the entry code itself is never patched. */
static int nmi_stack_known(uint64_t sp, int ntask)
{
    if (sp >= (uint64_t)(uintptr_t)ap_stacks && sp < (uint64_t)(uintptr_t)ap_stacks_end) return 1;
    if (debug_ist_cpu(sp) >= 0) return 1;
    for (int i = 0; i < ntask; i++) if (sp >= lp_slo[i] && sp < lp_shi[i]) return 1;
    return 0;
}

/* What the patcher left on its caller's stack are its own calls (none can be patched) and pointers it worked with,
 * into the very functions it is about to replace: not looked at. */
#define OWN_STACK ((uint64_t)(uintptr_t)__builtin_frame_address(0))

static int check_all(struct lp_req *r, int cpus)
{
    char where[32];
    /* task 0: here, in kloop_step, on the boot stack */
    const uint64_t *fp = __builtin_frame_address(0);
    if (in_use(r, (uint64_t)(uintptr_t)fp, (uint64_t)(uintptr_t)(fp + 1), fp[0], (uint64_t)(uintptr_t)__stack_top, "the main loop")) return 1;
    int n = task_stack_ranges(lp_slo, lp_shi, LP_MAX_STACKS);
    if (n < 0 || n > LP_MAX_STACKS) { ksnprintf(r->busy, sizeof r->busy, "too many tasks"); return 1; }
    for (int i = 0; i < n; i++) {
        uint64_t lo = lp_slo[i], hi = lp_shi[i];
        int c = 1;
        while (c < cpus && c < SMP_MAX_CPUS && !(C->nmi_parked[c] && C->nmi_rsp[c] >= lo && C->nmi_rsp[c] < hi)) c++;
        if (c < cpus && c < SMP_MAX_CPUS) continue;              /* it runs on that AP: below, from its rsp on */
        if (r->own > lo && r->own < hi) {                       /* the patcher's own task */
            const uint64_t *o = (const uint64_t *)(uintptr_t)r->own;
            if (in_use(r, r->own, r->own + 8, o[0], hi, "a kernel task")) return 1;
            continue;
        }
        /* parked in task_ctx_switch (task.c): r15 r14 r13 r12 rbx rbp flags, the return address */
        const uint64_t *f = (const uint64_t *)(uintptr_t)lo;
        if (in_use(r, lo, lo + 56, f[5], hi, "a kernel task")) return 1;
    }
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS; c++) {
        ksnprintf(where, sizeof where, "CPU %d", c);
        if (C->nmi_parked[c]) {
            int k = hit(r, C->nmi_rip[c], 0);
            if (k >= 0) { ksnprintf(r->busy, sizeof r->busy, "%s, running on CPU %d", r->bname[k], c); return 1; }
            if (r->words && r->nwords < r->maxwords) r->words[r->nwords++] = C->nmi_rip[c];
            if (!(C->nmi_cs[c] & 3) && nmi_stack_known(C->nmi_rsp[c], n) &&
                scan(r, C->nmi_rsp[c], stack_top_of(C->nmi_rsp[c]), where)) return 1;
        } else if (lp_ap_fp[c]) {
            const uint64_t *a = (const uint64_t *)(uintptr_t)lp_ap_fp[c];
            if (in_use(r, lp_ap_fp[c], lp_ap_fp[c] + 8, a[0], (uint64_t)(uintptr_t)ap_stacks + (uint64_t)c * 16384, where)) return 1;
        }
    }
    return 0;
}

static void write_all(struct lp_req *r)
{
    struct lp_patch *p = r->p;
    if (r->undo)
        for (int i = p->nval - 1; i >= 0; i--) memcpy((void *)(uintptr_t)p->val[i].at, p->val[i].saved, p->val[i].size);
    for (int i = 0; i < r->n; i++) {
        volatile uint8_t *e = (volatile uint8_t *)(uintptr_t)r->entry[i];
        for (int k = 0; k < 5; k++) e[k] = r->bytes[i][k];
    }
    if (r->undo) return;
    serialise();
    for (int i = 0; i < p->nval; i++) {
        memcpy(p->val[i].saved, (const void *)(uintptr_t)p->val[i].at, p->val[i].size);
        memcpy((void *)(uintptr_t)p->val[i].at, p->val[i].with, p->val[i].size);
    }
    for (int i = 0; i < p->nrun; i++) p->run[i]();
}

/* smp_run's job: part 0 (CPU 0) does the work while the others wait */
static void lp_rv(int part, int parts, void *arg)
{
    struct lp_req *r = arg;
    if (part) {
        int me = smp_cpu_index();
        if (me > 0 && me < SMP_MAX_CPUS) lp_ap_fp[me] = (uint64_t)(uintptr_t)__builtin_frame_address(0);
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
        if (__atomic_load_n(&C->nmi_want[c], __ATOMIC_ACQUIRE)) {
            r->result = -ETIME;
            ksnprintf(r->busy, sizeof r->busy, "CPU %d never answered the last NMI", c);
        }
    if (!r->result) __atomic_store_n(&C->nmi_go, 0, __ATOMIC_RELEASE);
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && !r->result; c++) {
        if (!smp_ap_running(c)) continue;
        C->nmi_want[c] = 1;
        held++;
        smp_send_nmi(c);
    }
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && held && !r->result; c++) {
        while (C->nmi_want[c] && !__atomic_load_n(&C->nmi_parked[c], __ATOMIC_ACQUIRE)) {
            if (clock_us() - t0 > 200000) { r->result = -ETIME; ksnprintf(r->busy, sizeof r->busy, "CPU %d did not stop", c); break; }
            __asm__ volatile ("pause");
        }
    }
    if (!r->result) {
        if (check_all(r, cpus)) r->result = 1;
        else if (!r->words) write_all(r);
    }
    serialise();
    __atomic_store_n(&lp_go, 1, __ATOMIC_RELEASE);
    /* nmi_go stays 1 until the next stop, so an NMI that comes late passes straight through */
    __atomic_store_n(&C->nmi_go, 1, __ATOMIC_RELEASE);
    uint64_t t1 = clock_us();
    for (int c = 1; c < cpus && c < SMP_MAX_CPUS && held; c++)
        while (__atomic_load_n(&C->nmi_want[c], __ATOMIC_ACQUIRE) && clock_us() - t1 < 200000) __asm__ volatile ("pause");
}

/* the main loop, between two passes (livepatch_step) */
static void lp_step(void *arg)
{
    struct lp_req *r = arg;
    uint64_t fl;
    for (int c = 0; c < SMP_MAX_CPUS; c++) lp_ap_fp[c] = 0;
    lp_arrived = 0;
    lp_go = 0;
    __asm__ volatile ("pushfq\n\tpop %0\n\tcli" : "=r"(fl) : : "memory");
    uint64_t t0 = clock_us();
    smp_run(lp_rv, r);
    r->pause_us = clock_us() - t0;
    if (fl & 0x200) __asm__ volatile ("sti");
}

/* hand r to task 0 and wait for it (livepatch_step clears run): 0 written, 1 busy, < 0 error */
static int stop_once(struct lp_req *r)
{
    r->busy[0] = 0;
    C->arg = r;
    __atomic_store_n(&C->run, lp_step, __ATOMIC_RELEASE);
    while (__atomic_load_n(&C->run, __ATOMIC_ACQUIRE)) task_sleep_ms(1);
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

/* ------------------------------------------------------------------ the file */
#define SHT_RELA   4
#define SHT_NOBITS 8
#define SHF_ALLOC  2
#define NO_OFF     (~0ull)

struct lp_img {                        /* an ELF64 relocatable: the patch, an add-on's .ko */
    const uint8_t *f;
    size_t len;
    int shnum, shstr, symtab;
    const uint8_t *sh;
    const uint8_t *syms;
    uint32_t nsym;
    const char *strs;
    size_t strsz;
};

static const uint8_t *shdr(const struct lp_img *m, int i) { return m->sh + (size_t)i * 64; }
static uint64_t sh_off(const struct lp_img *m, int i) { return get_le64(shdr(m, i) + 24); }
static uint64_t sh_size(const struct lp_img *m, int i) { return get_le64(shdr(m, i) + 32); }
static uint32_t sh_type(const struct lp_img *m, int i) { return get_le32(shdr(m, i) + 4); }
static uint64_t sh_flags(const struct lp_img *m, int i) { return get_le64(shdr(m, i) + 8); }
static const uint8_t *symp(const struct lp_img *m, uint32_t k) { return m->syms + (size_t)k * 24; }

static const char *sec_name(const struct lp_img *m, int i)
{
    uint32_t n = get_le32(shdr(m, i));
    return n < sh_size(m, m->shstr) ? (const char *)m->f + sh_off(m, m->shstr) + n : "";
}
static const char *sym_name(const struct lp_img *m, uint32_t k)
{
    uint32_t n = get_le32(symp(m, k));
    return n < m->strsz ? m->strs + n : "";
}

static int fail(char *why, size_t cap, const char *what)
{
    ksnprintf(why, cap, "%s", what);
    return -EINVAL;
}

/* every name of a string table ends inside it: its last byte is 0 */
static int strings_ok(const struct lp_img *m, int i)
{
    uint64_t n = sh_size(m, i);
    return sh_type(m, i) != SHT_NOBITS && n && !m->f[sh_off(m, i) + n - 1];
}

static int img_open(struct lp_img *m, const uint8_t *f, size_t len, char *why, size_t cap)
{
    memset(m, 0, sizeof *m);
    m->f = f;
    m->len = len;
    if (len < 64 || memcmp(f, "\x7f" "ELF", 4) || f[4] != 2 || f[5] != 1 || get_le16(f + 16) != 1 || get_le16(f + 18) != 62)
        return fail(why, cap, "not an x86-64 ELF relocatable");
    uint64_t shoff = get_le64(f + 40);
    m->shnum = get_le16(f + 60);
    m->shstr = get_le16(f + 62);
    if (get_le16(f + 58) != 64 || !m->shnum || shoff > len || (uint64_t)m->shnum * 64 > len - shoff || m->shstr >= m->shnum)
        return fail(why, cap, "bad section table");
    m->sh = f + shoff;
    m->symtab = -1;
    for (int i = 1; i < m->shnum; i++) {
        if (sh_type(m, i) != SHT_NOBITS && (sh_off(m, i) > len || sh_size(m, i) > len - sh_off(m, i)))
            return fail(why, cap, "a section runs past the end");
        if (sh_type(m, i) == 2) m->symtab = i;
    }
    int strsec = m->symtab < 0 ? 0 : (int)get_le32(shdr(m, m->symtab) + 40);
    if (strsec <= 0 || strsec >= m->shnum || !strings_ok(m, strsec) || !strings_ok(m, m->shstr)) return fail(why, cap, "bad symbol table");
    m->syms = f + sh_off(m, m->symtab);
    m->nsym = (uint32_t)(sh_size(m, m->symtab) / 24);
    m->strs = (const char *)f + sh_off(m, strsec);
    m->strsz = sh_size(m, strsec);
    return 0;
}

/* ------------------------------------------------------------------ the target and its symbols */
struct lp_tgt {
    struct module *m;                  /* 0: the core */
    struct mod_patch_info mi;
    struct lp_img f;                   /* the .ko its image was linked from */
    uint64_t *off;                     /* where that one's sections lie in the image */
};

static struct lp_patch *newest(const struct module *m)
{
    for (int i = S->n - 1; i >= 0; i--) if (S->list[i].m == m) return &S->list[i];
    return 0;
}

/* what the target runs now: 0 when it is what p was made for, else why not */
static int from_ok(const struct lp_tgt *t, const struct lp_patch *p, char *why, size_t cap)
{
    const struct lp_patch *last = newest(t->m);
    if (!t->m) {                       /* by the core's id (a release that only changed other things has the same); version 1: by name */
        const char *id = last ? (const char *)last->to_sha : mod_core_id(), *want = (const char *)p->from_sha;
        if (want[0] && id[0] ? !strcmp(want, id) : !strcmp(p->from, livepatch_effective())) return 0;
        ksnprintf(why, cap, "made for %s %s, the running core is %s %s", p->from, want, livepatch_effective(), id);
        return -EINVAL;
    }
    uint8_t h[32];
    if (last) memcpy(h, last->to_sha, 32);
    else sha256(t->mi.file, t->mi.len, h);
    if (!memcmp(h, p->from_sha, 32)) return 0;
    if (!memcmp(h, p->to_sha, 32)) ksnprintf(why, cap, "%s runs this version already", p->mod);
    else ksnprintf(why, cap, "made for %s %s, the running one is %02x%02x%02x%02x", p->mod, p->from, h[0], h[1], h[2], h[3]);
    return -EINVAL;
}

static int tgt_open(struct lp_tgt *t, const char *mod, char *why, size_t cap)
{
    memset(t, 0, sizeof *t);
    if (!mod[0]) return 0;
    t->m = mod_find(mod);
    if (!t->m || mod_patch_info(t->m, &t->mi)) { ksnprintf(why, cap, "the add-on %s is not running", mod); return -ENOENT; }
    if (t->m == self) return fail(why, cap, "the live patcher cannot patch itself (it is reloaded instead)");
    if (t->mi.live) { ksnprintf(why, cap, "%s is swapped while it runs instead (modlive.h)", mod); return -EINVAL; }
    int rc = img_open(&t->f, t->mi.file, t->mi.len, why, cap);
    if (rc) return rc;
    t->off = kmalloc(sizeof(uint64_t) * (size_t)t->f.shnum);
    if (!t->off) return fail(why, cap, "out of memory");
    if (!mod_sec_layout(t->mi.file, t->mi.len, t->off, t->f.shnum)) return fail(why, cap, "the running add-on's file cannot be laid out");
    return 0;
}

/* a symbol of the add-on itself, by its key: its name, "file.c:name" for a static */
static int mod_key(const struct lp_tgt *t, const char *key, uint64_t *addr, uint32_t *size, int *func)
{
    const char *colon = strchr(key, ':'), *name = colon ? colon + 1 : key, *file = "";
    size_t fl = colon ? (size_t)(colon - key) : 0;
    int n = 0;
    for (uint32_t k = 1; k < t->f.nsym; k++) {
        const uint8_t *s = symp(&t->f, k);
        int type = s[4] & 15, shn = get_le16(s + 6);
        if (type == 4) {
            file = sym_name(&t->f, k);
            const char *sl = strrchr(file, '/');
            if (sl) file = sl + 1;
            continue;
        }
        if (type > 2 || !shn || shn >= t->f.shnum || t->off[shn] == NO_OFF || strcmp(sym_name(&t->f, k), name)) continue;
        int local = !(s[4] >> 4) && file[0];
        if (local != (colon != 0) || (local && (strlen(file) != fl || strncmp(file, key, fl)))) continue;
        *addr = t->mi.lo + t->off[shn] + get_le64(s + 8);
        *size = (uint32_t)get_le64(s + 16);
        *func = type == 2;
        n++;
    }
    return n == 1 ? 0 : n ? -EEXIST : -ENOENT;
}

/* a key of the running target: what its patches added (newest first), then its own symbols, then (an add-on) what
 * the core and the add-ons it uses export */
static int resolve_key(const struct lp_tgt *t, const char *key, uint64_t *addr, uint32_t *size, int *func)
{
    for (int p = S->n - 1; p >= 0; p--)
        for (int i = 0; S->list[p].m == t->m && i < S->list[p].nexp; i++)
            if (!strcmp(S->list[p].exp[i].key, key)) {
                if (!S->list[p].exp[i].addr) return -ENOENT;           /* a name that has no variable here */
                *addr = S->list[p].exp[i].addr;
                *size = S->list[p].exp[i].size;
                *func = S->list[p].exp[i].func;
                return 0;
            }
    if (t->m) {
        int rc = mod_key(t, key, addr, size, func);
        if (rc != -ENOENT) return rc;
        *addr = (uint64_t)(uintptr_t)mod_patch_import(t->m, key);
        *size = 0;
        *func = 0;
        return *addr ? 0 : -ENOENT;
    }
    int kind = 0;
    if (ksym_find(key, addr, size, &kind)) return -ENOENT;
    *func = (kind & KSYM_FUNC) != 0;
    return 0;
}

/* the body that runs today for the function at entry: the newest patch's copy, or the entry itself */
static uint64_t live_body(uint64_t entry, uint32_t *size)
{
    for (int p = S->n - 1; p >= 0; p--)
        for (int i = 0; i < S->list[p].nredir; i++)
            if (S->list[p].redir[i].entry == entry) {
                *size = S->list[p].redir[i].size;
                return S->list[p].redir[i].body;
            }
    return entry;
}

/* ------------------------------------------------------------------ load, link, check */
static void free_req(struct lp_req *r)
{
    kmfree(r->entry); kmfree(r->bytes); kmfree(r->blo); kmfree(r->bhi); kmfree(r->bname);
    memset(r, 0, sizeof *r);
}
/* code: its memory too (it never went in) */
static void free_patch(struct lp_patch *p, int code)
{
    kmfree(p->redir); kmfree(p->exp); kmfree(p->names);
    for (int i = 0; p->val && i < p->nval; i++) kmfree(p->val[i].saved);
    kmfree(p->val);
    if (code && p->code) {
        dma_free((void *)(uintptr_t)p->code->lo, p->code->hi - p->code->lo);
        kmfree(p->code->sym);
        kmfree(p->code);
    }
    memset(p, 0, sizeof *p);
}

/* the patch's sections into memory of their own; addr[i]: where section i is, 0 */
static int load_secs(const struct lp_img *m, struct lp_patch *pt, uint64_t *addr, char *why, size_t cap)
{
    uint64_t at = 0;
    uint8_t *mem = 0;
    for (int pass = 0; pass < 2; pass++) {
        at = 0;
        for (int i = 1; i < m->shnum; i++) {
            if (!(sh_flags(m, i) & SHF_ALLOC)) continue;
            uint64_t al = get_le64(shdr(m, i) + 48), sz = sh_size(m, i);
            if (al < 1) al = 1;
            if (al > 4096 || (al & (al - 1))) return fail(why, cap, "bad section alignment");
            at = (at + al - 1) & ~(al - 1);
            if (sz > LP_MAX_BYTES || at + sz > LP_MAX_BYTES) return fail(why, cap, "it is too big");
            if (pass) {
                addr[i] = (uint64_t)(uintptr_t)mem + at;
                if (sh_type(m, i) != SHT_NOBITS) memcpy(mem + at, m->f + sh_off(m, i), sz);
            }
            at += sz;
        }
        if (pass) break;
        at = (at + 4095) & ~4095ull;
        if (!at) return fail(why, cap, "it is empty");
        mem = dma_alloc(at, 4096);
        if (mem && (uint64_t)(uintptr_t)mem + at > 0x80000000ull) { dma_free(mem, at); mem = 0; }   /* rel32 calls */
        if (!mem) return fail(why, cap, "no memory for it below 2 GiB");
        memset(mem, 0, at);
        pt->code->lo = (uint64_t)(uintptr_t)mem;
        pt->code->hi = pt->code->lo + at;
    }
    return 0;
}

static int relocate(const struct lp_img *m, const uint64_t *addr, const uint64_t *symval, char *why, size_t cap)
{
    for (int i = 1; i < m->shnum; i++) {
        if (sh_type(m, i) != SHT_RELA) continue;
        int tgt = (int)get_le32(shdr(m, i) + 44);
        if (tgt <= 0 || tgt >= m->shnum || !addr[tgt]) continue;
        const uint8_t *rr = m->f + sh_off(m, i);
        uint64_t nr = sh_size(m, i) / 24, tsz = sh_size(m, tgt);
        for (uint64_t j = 0; j < nr; j++) {
            uint64_t off = get_le64(rr + j * 24), inf = get_le64(rr + j * 24 + 8);
            int64_t add = (int64_t)get_le64(rr + j * 24 + 16);
            uint32_t type = (uint32_t)inf, si = (uint32_t)(inf >> 32);
            uint64_t w = type == 1 ? 8 : 4;
            if (si >= m->nsym || off > tsz || tsz - off < w) return fail(why, cap, "bad relocation");
            uint64_t P = addr[tgt] + off;
            uint8_t *loc = (uint8_t *)(uintptr_t)P;
            int64_t v = (int64_t)(symval[si] + (uint64_t)add);
            if (type == 1) put_le64(loc, (uint64_t)v);
            else if (type == 2 || type == 4) {
                int64_t d = v - (int64_t)P;
                if (d != (int32_t)d) return fail(why, cap, "relocation out of range");
                put_le32(loc, (uint32_t)d);
            } else if (type == 10) {
                if ((uint64_t)v > 0xFFFFFFFFull) return fail(why, cap, "relocation out of range");
                put_le32(loc, (uint32_t)v);
            } else if (type == 11) {
                if (v != (int32_t)v) return fail(why, cap, "relocation out of range");
                put_le32(loc, (uint32_t)v);
            } else { ksnprintf(why, cap, "unsupported relocation type %u", type); return -EINVAL; }
        }
    }
    return 0;
}

/* function i of the patch: is the running one the one it replaces?  Fills the request's and the record's entry */
static int one_func(const struct lp_tgt *t, struct lp_patch *pt, struct lp_req *rq, const struct dvlp_func *fn, int i,
                    const uint8_t **mkp, const uint8_t *mend, char *why, size_t cap)
{
    const uint8_t *mk = *mkp;
    uint64_t a = 0;
    uint32_t sz = 0;
    int isfn = 0;
    if (resolve_key(t, fn->name, &a, &sz, &isfn) || !isfn) { ksnprintf(why, cap, "no function %s in the running code", fn->name); return -EINVAL; }
    for (int j = 0; j < i; j++) if (rq->entry[j] == a) { ksnprintf(why, cap, "%s twice", fn->name); return -EINVAL; }
    if (!t->m && !newest(0) && a != fn->old_addr) {
        ksnprintf(why, cap, "%s is at 0x%llx, not 0x%llx: the running core is not the %s build", fn->name,
                  (unsigned long long)a, (unsigned long long)fn->old_addr, pt->from);
        return -EINVAL;
    }
    uint32_t bsz = sz;
    uint64_t body = live_body(a, &bsz);
    if (fn->old_size < 5 || bsz != fn->old_size) { ksnprintf(why, cap, "%s: size %u, the patch expects %u", fn->name, bsz, fn->old_size); return -EINVAL; }
    /* old_hash over the live body, relocated fields zeroed */
    if (mend - mk < 4) return fail(why, cap, "short .dvlp.relmask");
    uint32_t nm = get_le32(mk);
    mk += 4;
    if ((uint64_t)(mend - mk) < (uint64_t)nm * 4) return fail(why, cap, "short .dvlp.relmask");
    uint8_t *tmp = kmalloc(fn->old_size), h[32];
    if (!tmp) return fail(why, cap, "out of memory");
    memcpy(tmp, (const void *)(uintptr_t)body, fn->old_size);
    for (uint32_t k = 0; k < nm; k++) {
        uint32_t e = get_le32(mk + 4 * k), o = e & 0xFFFFFF, w = e >> 24;
        for (uint32_t q = 0; q < w && o + q < fn->old_size; q++) tmp[o + q] = 0;
    }
    *mkp = mk + 4 * nm;
    sha256(tmp, fn->old_size, h);
    kmfree(tmp);
    if (memcmp(h, fn->old_hash, 16)) { ksnprintf(why, cap, "%s is not the function the patch was made for", fn->name); return -EINVAL; }
    uint64_t nb = (uint64_t)(uintptr_t)fn->new_fn;
    if (nb < pt->code->lo || nb >= pt->code->hi) { ksnprintf(why, cap, "%s: the new body is outside the patch", fn->name); return -EINVAL; }
    int64_t d = (int64_t)nb - (int64_t)(a + 5);
    if (d != (int32_t)d) return fail(why, cap, "jump out of range");
    struct lp_redir *rd = &pt->redir[i];
    rd->entry = a;
    rd->body = nb;
    rd->size = 0;                      /* from the symbol table (the exports, below) */
    rd->name = fn->name;
    memcpy(rd->saved, (const void *)(uintptr_t)a, 5);
    rq->entry[i] = a;
    rq->bytes[i][0] = 0xE9;
    put_le32(rq->bytes[i] + 1, (uint32_t)(int32_t)d);
    rq->blo[2 * i] = a;
    rq->bhi[2 * i] = a + (bsz > sz ? bsz : sz);
    rq->blo[2 * i + 1] = body;
    rq->bhi[2 * i + 1] = body + bsz;
    if (fn->flags & DVLP_FN_INUSE) {   /* only the bytes the jump goes over must be free: a CPU could be at the second instruction */
        rq->bhi[2 * i] = a + 5;
        rq->blo[2 * i + 1] = a;
        rq->bhi[2 * i + 1] = a + 5;
    }
    return 0;
}

/* the names that stay: what the patch adds (for later patches), its functions (for crash reports) */
static int keep_names(const struct lp_img *m, const uint64_t *symval, const struct dvlp_info *in, struct lp_patch *pt, struct lp_req *rq,
                      char *why, size_t cap)
{
    uint32_t ne = 0, nf = 0, nv = in->info_version == 2 ? in->nvals : 0;
    size_t nb = 0, fb = 0;
    for (uint32_t i = 0; i < nv; i++) if (!in->vals[i].size) { ne++; nb += strlen(in->vals[i].name) + 1; }
    for (uint32_t k = 1; k < m->nsym; k++) {
        const uint8_t *s = symp(m, k);
        const char *nm = sym_name(m, k), *co = strchr(nm, ':');
        if (!get_le16(s + 6) || !nm[0]) continue;
        if ((s[4] >> 4) == 1) { ne++; nb += strlen(nm) + 1; }
        if ((s[4] & 15) == 2) { nf++; fb += strlen(co ? co + 1 : nm) + 1; }
    }
    for (int i = 0; i < pt->nredir; i++) nb += strlen(pt->redir[i].name) + 1;
    pt->exp = kmalloc(sizeof(struct lp_export) * (ne + 1));
    pt->names = kmalloc(nb + 1);
    pt->code->sym = kmalloc(sizeof(struct lp_sym) * (nf + 1) + fb);
    if (!pt->exp || !pt->names || !pt->code->sym) return fail(why, cap, "out of memory");
    char *w = pt->names, *fw = (char *)(pt->code->sym + nf + 1);
    for (uint32_t k = 1; k < m->nsym; k++) {
        const uint8_t *s = symp(m, k);
        const char *nm = sym_name(m, k), *co = strchr(nm, ':');
        uint32_t size = (uint32_t)get_le64(s + 16);
        if (!get_le16(s + 6) || !nm[0]) continue;
        if ((s[4] >> 4) == 1) {
            struct lp_export *x = &pt->exp[pt->nexp++];
            size_t l = strlen(nm) + 1;
            memcpy(w, nm, l);
            x->key = w;
            w += l;
            x->addr = symval[k];
            x->size = size;
            x->func = (s[4] & 15) == 2;
        }
        if ((s[4] & 15) == 2) {
            struct lp_sym *f = &pt->code->sym[pt->code->nsym++];
            const char *bare = co ? co + 1 : nm;
            size_t l = strlen(bare) + 1;
            memcpy(fw, bare, l);
            f->name = fw;
            fw += l;
            f->off = (uint32_t)(symval[k] - pt->code->lo);
            f->size = size;
            for (int i = 0; i < pt->nredir; i++) if (pt->redir[i].body == symval[k]) pt->redir[i].size = size;
        }
    }
    for (uint32_t i = 0; i < nv; i++) {
        if (in->vals[i].size) continue;
        struct lp_export *x = &pt->exp[pt->nexp++];
        size_t l = strlen(in->vals[i].name) + 1;
        memcpy(w, in->vals[i].name, l);
        x->key = w;
        w += l;
        x->addr = (uint64_t)(uintptr_t)in->vals[i].at;
        x->size = 0;
        x->func = 0;
    }
    for (int i = 0; i < pt->nredir; i++) {
        size_t l = strlen(pt->redir[i].name) + 1;
        if (!pt->redir[i].size) { ksnprintf(why, cap, "%s: no size for the new body", pt->redir[i].name); return -EINVAL; }
        memcpy(w, pt->redir[i].name, l);
        pt->redir[i].name = w;
        rq->bname[2 * i] = rq->bname[2 * i + 1] = w;
        w += l;
    }
    return 0;
}

static void hex8(char *out, const uint8_t *h) { ksnprintf(out, LP_REL_MAX, "%02x%02x%02x%02x", h[0], h[1], h[2], h[3]); }

/* what the file says it is, before anything is loaded: its target, from and to */
static int prologue(const struct lp_img *m, int info, struct lp_patch *pt, int *flags, char *why, size_t cap)
{
    const uint8_t *b = m->f + sh_off(m, info);
    uint64_t n = sh_size(m, info);
    const struct dvlp_info *in = (const struct dvlp_info *)(const void *)b;     /* its pointers are not there yet */
    if (n < DVLP_INFO1 || in->magic != DVLP_MAGIC || !(in->info_version == 1 || (in->info_version == 2 && n >= sizeof *in)))
        return fail(why, cap, "bad .dvlp info");
    *flags = in->flags;
    memcpy(pt->from, in->from_rel, LP_REL_MAX);
    memcpy(pt->to, in->to_rel, LP_REL_MAX);
    pt->from[LP_REL_MAX - 1] = pt->to[LP_REL_MAX - 1] = 0;
    if (in->info_version == 2) {
        memcpy(pt->from_sha, in->from_sha, 32);
        memcpy(pt->to_sha, in->to_sha, 32);
        memcpy(pt->mod, in->mod, sizeof pt->mod);
        pt->mod[sizeof pt->mod - 1] = 0;
    }
    if (!pt->mod[0]) pt->from_sha[31] = pt->to_sha[31] = 0;          /* the core's ids: text */
    else {
        hex8(pt->from, pt->from_sha);
        hex8(pt->to, pt->to_sha);
    }
    char kabi[25];
    memcpy(kabi, in->kabi, 24);
    kabi[24] = 0;
    if (kabi[0] && strcmp(kabi, KABI_HASH)) { ksnprintf(why, cap, "it is for the add-on interface %s, this core has %s", kabi, KABI_HASH); return -EINVAL; }
    return 0;
}

/* load, link and check; fills the request and the record (not yet in the list).  0, or < 0 with why. */
static int prepare(const struct lp_img *m, int info, int mask, const struct lp_tgt *t, struct lp_patch *pt, struct lp_req *rq,
                   char *why, size_t cap)
{
    uint64_t *addr = kmalloc(sizeof(uint64_t) * (size_t)m->shnum), *symval = kmalloc(sizeof(uint64_t) * (m->nsym + 1));
    int rc = -ENOMEM;
    pt->code = kzalloc(sizeof *pt->code);
    if (!addr || !symval || !pt->code) { fail(why, cap, "out of memory"); goto out; }
    memset(addr, 0, sizeof(uint64_t) * (size_t)m->shnum);
    pt->m = pt->code->mod = t->m;
    pt->instance = t->mi.instance;
    if ((rc = from_ok(t, pt, why, cap))) goto out;
    if ((rc = load_secs(m, pt, addr, why, cap))) goto out;
    symval[0] = 0;
    for (uint32_t k = 1; k < m->nsym; k++) {
        const uint8_t *s = symp(m, k);
        int shn = get_le16(s + 6);
        const char *name = sym_name(m, k);
        symval[k] = 0;
        if (!shn) {
            uint32_t sz;
            int fn;
            if (name[0] && (s[4] >> 4) != 2 && resolve_key(t, name, &symval[k], &sz, &fn)) {
                ksnprintf(why, cap, "the running %s has no single %s", t->m ? "add-on" : "core", name);
                rc = -EINVAL;
                goto out;
            }
        } else if (shn < m->shnum && addr[shn]) symval[k] = addr[shn] + get_le64(s + 8);
        else if (shn == 0xFFF1) symval[k] = get_le64(s + 8);
    }
    if ((rc = relocate(m, addr, symval, why, cap))) goto out;

    /* the info, with its pointers */
    const struct dvlp_info *in = (const struct dvlp_info *)(uintptr_t)addr[info];
    int v2 = in->info_version == 2, n = (int)in->nfuncs, nval = v2 ? (int)in->nvals : 0;
    rc = -EINVAL;
    if (in->nfuncs > LP_MAX_FUNCS || (v2 && (in->nvals > LP_MAX_FUNCS || in->nruns > LP_MAX_FUNCS)) || (!n && !nval && !(v2 && in->nruns))) {
        fail(why, cap, "bad function count");
        goto out;
    }
    const uint8_t *mk = m->f + sh_off(m, mask), *mend = mk + sh_size(m, mask);
    if (mend - mk < 8 || memcmp(mk, "DVRM", 4) || get_le32(mk + 4) != in->nfuncs) { fail(why, cap, "bad .dvlp.relmask"); goto out; }
    mk += 8;
    pt->post = in->post;
    pt->run = v2 ? in->runs : 0;
    pt->nrun = v2 ? (int)in->nruns : 0;
    pt->redir = kcalloc((size_t)n + 1, sizeof(struct lp_redir));
    pt->val = kcalloc((size_t)nval + 1, sizeof(struct lp_val));
    rq->entry = kmalloc(sizeof(uint64_t) * (size_t)(n + 1));
    rq->bytes = kmalloc(5 * (size_t)(n + 1));
    rq->blo = kmalloc(sizeof(uint64_t) * 2 * (size_t)(n + 1));
    rq->bhi = kmalloc(sizeof(uint64_t) * 2 * (size_t)(n + 1));
    rq->bname = kmalloc(sizeof(char *) * 2 * (size_t)(n + 1));
    if (!pt->redir || !pt->val || !rq->entry || !rq->bytes || !rq->blo || !rq->bhi || !rq->bname) { fail(why, cap, "out of memory"); goto out; }
    for (int i = 0; i < n; i++) {
        if ((rc = one_func(t, pt, rq, &in->funcs[i], i, &mk, mend, why, cap))) goto out;
        pt->nredir = i + 1;
    }
    rc = -EINVAL;
    for (int i = 0; i < nval; i++) {
        const struct dvlp_val *v = &in->vals[i];
        uint64_t w = (uint64_t)(uintptr_t)v->with;
        if (!v->size) continue;                    /* only a name: keep_names */
        if (!v->at || v->size > 65536 || w < pt->code->lo || w + v->size > pt->code->hi) { fail(why, cap, "a bad new value"); goto out; }
        struct lp_val *nv = &pt->val[pt->nval++];
        nv->at = (uint64_t)(uintptr_t)v->at;
        nv->with = v->with;
        nv->size = v->size;
        if (!(nv->saved = kmalloc(v->size))) { fail(why, cap, "out of memory"); goto out; }
    }
    rq->n = n;
    rq->nbusy = 2 * n;
    rq->p = pt;
    if ((rc = keep_names(m, symval, in, pt, rq, why, cap))) goto out;
    if (in->pre && in->pre()) rc = fail(why, cap, "its pre() refused");
out:
    kmfree(addr);
    kmfree(symval);
    return rc;
}

/* ------------------------------------------------------------------ applying */
static const char *label(const struct lp_patch *p, char *b, size_t cap)        /* "ath10k 1a2b3c4d", "r187" */
{
    ksnprintf(b, cap, "%s%s%s", p->mod, p->mod[0] ? " " : "", p->to[0] ? p->to : "?");
    return b;
}

static void core_line(void)
{
    const struct lp_patch *p = newest(0);
    int n = 0;
    for (int i = 0; i < S->n; i++) n += !S->list[i].m;
    C->npatch = n;
    strlcpy(C->eff, p ? p->to : "", sizeof C->eff);
}
static const char *base(void) { return C->base[0] ? C->base : "r0"; }
static void log_running(void) { klog(KLOG_INFO, "core: running %s (base %s patches %d)", livepatch_effective(), base(), C->npatch); }
/* the core's patches changed: the log, and the updater's state.json (core.patches) */
static void core_changed(void)
{
    char *js = kmalloc(4096);
    size_t o = 0;
    log_running();
    if (!js) return;
    js[o++] = '[';
    for (int i = 0; i < S->n; i++)
        if (!S->list[i].m && o < 4000)               /* pkg.c st_patches */
            o += (size_t)ksnprintf(js + o, 64, "%s{\"from\": \"%s\", \"to\": \"%s\", \"funcs\": %d}", o > 1 ? ", " : "", S->list[i].from,
                                   S->list[i].to, S->list[i].nredir);
    js[o++] = ']';
    js[o] = 0;
    pkg_state_core(base(), livepatch_effective(), js);
    kmfree(js);
}

/* the patch is in: record it and log */
static void applied(struct lp_patch *pt, struct lp_req *rq)
{
    struct lp_patch *p = &S->list[S->n++];
    *p = *pt;
    memset(pt, 0, sizeof *pt);
    livepatch_code_add(p->code);
    klog(KLOG_INFO, "livepatch: applied %s%s%s -> %s funcs %d pause %llu us", p->mod, p->m ? " " : "", p->from, p->to, p->nredir,
         (unsigned long long)rq->pause_us);
    if (p->nval || p->nrun) klog(KLOG_INFO, "livepatch: with %d new initial values and %d pieces of code at the stop", p->nval, p->nrun);
    if (p->post) p->post();
    core_line();
    if (!p->m) core_changed();
}

/* deferred: tried again until it goes in (or what it is for has changed): soon at first, since what called the patcher
 * was on a stack too, then every 60 s */
struct lp_defer { struct lp_patch pt; struct lp_req rq; };
static void defer_task(void *arg)
{
    struct lp_defer *d = arg;
    char lb[48], why[160];
    label(&d->pt, lb, sizeof lb);
    d->rq.own = OWN_STACK;
    for (uint32_t ms = 1000;; ms = ms < 15000 ? ms * 4 : 60000) {
        task_sleep_ms(ms);
        if (lp_busy) continue;
        if (d->pt.m && mod_op_begin(self, why, sizeof why)) continue;
        lp_busy = 1;
        struct lp_tgt t;
        int rc = tgt_open(&t, d->pt.mod, why, sizeof why);
        kmfree(t.off);
        if (!rc && (t.m != d->pt.m || t.mi.instance != d->pt.instance)) rc = fail(why, sizeof why, "it was replaced meanwhile");
        if (!rc) rc = from_ok(&t, &d->pt, why, sizeof why);
        if (!rc && (rc = stop_retry(&d->rq, LP_RETRY_US)) < 0) strlcpy(why, d->rq.busy, sizeof why);
        if (!rc) applied(&d->pt, &d->rq);
        else if (rc < 0) klog(KLOG_ERR, "livepatch: FAILED %s: %s", lb, why);
        else klog(KLOG_WARN, "livepatch: deferred %s (busy: %s)", lb, d->rq.busy);
        lp_busy = 0;
        if (d->pt.m || (!rc && S->list[S->n - 1].m)) mod_op_end();
        if (rc <= 0) break;
    }
    free_patch(&d->pt, 1);
    free_req(&d->rq);
    kmfree(d);
}

static int apply(const uint8_t *file, size_t len, int how, char *why, size_t cap)
{
    struct lp_img m;
    struct lp_tgt t;
    char lb[48];
    int info = -1, mask = -1, flags = 0, locked = 0;
    struct lp_defer *d = kzalloc(sizeof *d);
    memset(&t, 0, sizeof t);
    if (!d) return fail(why, cap, "out of memory");
    d->rq.own = OWN_STACK;
    int rc = img_open(&m, file, len, why, cap);
    for (int i = 1; !rc && i < m.shnum; i++) {
        if (!strcmp(sec_name(&m, i), ".dvlp")) info = i;
        if (!strcmp(sec_name(&m, i), ".dvlp.relmask")) mask = i;
    }
    if (!rc && (info < 0 || mask < 0 || sh_type(&m, info) == SHT_NOBITS || sh_type(&m, mask) == SHT_NOBITS || !(sh_flags(&m, info) & SHF_ALLOC)))
        rc = fail(why, cap, "no .dvlp or .dvlp.relmask: not a live patch");
    if (!rc) rc = prologue(&m, info, &d->pt, &flags, why, cap);
    if (!rc && S->n == LP_MAX) { ksnprintf(why, cap, "%d patches applied: restart to clear them", LP_MAX); rc = -ENOSPC; }
    if (!rc && d->pt.mod[0] && (flags & DVLP_F_START) && !(how & LP_FORCE)) {
        ksnprintf(why, cap, "it changes code that runs when %s starts: a reload is better", d->pt.mod);
        kmfree(d);
        return -EXDEV;
    }
    if (!rc && d->pt.mod[0]) {
        rc = mod_op_begin(self, why, (int)cap);
        locked = !rc;
    }
    if (!rc) rc = tgt_open(&t, d->pt.mod, why, cap);
    if (!rc) rc = prepare(&m, info, mask, &t, &d->pt, &d->rq, why, cap);
    label(&d->pt, lb, sizeof lb);
    if (!rc && (rc = stop_retry(&d->rq, LP_RETRY_US)) < 0) strlcpy(why, d->rq.busy[0] ? d->rq.busy : "the CPUs could not be stopped", cap);
    if (!rc) {
        applied(&d->pt, &d->rq);
        why[0] = 0;
    } else if (rc > 0 && (how & LP_NOWAIT)) {
        ksnprintf(why, cap, "busy: %s", d->rq.busy);
        klog(KLOG_WARN, "livepatch: not now: %s (busy: %s)", lb, d->rq.busy);
        rc = -EBUSY;
    } else if (rc > 0) {
        ksnprintf(why, cap, "busy: %s", d->rq.busy);
        klog(KLOG_WARN, "livepatch: deferred %s (busy: %s)", lb, d->rq.busy);
        d->rq.p = &d->pt;
        if (mod_task_spawn(self, "livepatch-retry", defer_task, d, 0) >= 0) d = 0;
        else rc = -EBUSY;
    } else if ((how & LP_TRUSTED) && (!strncmp(why, "made for ", 9) || strstr(why, "runs this version already")))
        /* the updater's try of a patch made from another version than the one running (a release skipped, a reload refused, the
         * release's base was another machine's): no failure, the updater reloads the add-on or the core waits for the restart */
        klog(KLOG_INFO, "livepatch: not taken: %s: %s", lb, why);
    else klog(KLOG_ERR, "livepatch: FAILED %s: %s", lb, why);
    if (locked) mod_op_end();
    kmfree(t.off);
    if (d) {
        free_patch(&d->pt, 1);
        free_req(&d->rq);
        kmfree(d);
    }
    return rc;
}

/* the owner's own patch: these bytes are on the core's second list (modtrust.c, apps/keeper/own.h) */
static int listed(const char *path, const void *d, size_t n)
{
    int (*tr)(const char *, const void *, size_t, char *, size_t) =
        (int (*)(const char *, const void *, size_t, char *, size_t))(uintptr_t)mod_symbol("upd_module_trusted");
    char w[160];
    return tr && !strncmp(path, "/var/lib/devios/own/sets/", 25) && tr(path, d, n, w, sizeof w) == 1;
}

static int lp_apply_path(const char *path, int how, char *why, size_t cap)
{
    void *d;
    size_t n;
    int rc = 0;
    why[0] = 0;
    if (task_in_main()) { ksnprintf(why, cap, "called on the main loop"); return -EAGAIN; }
    else if (lp_busy) { ksnprintf(why, cap, "another patch is being applied"); return -EBUSY; }
    else if ((rc = vfs_read_all(path, &d, &n, 16u << 20)) < 0) ksnprintf(why, cap, "cannot read %s (%s)", path, kstrerror(rc));
    else if (!(how & LP_TRUSTED) && !kcmdline_has("livepatch.unsigned") && !listed(path, d, n)) {
        ksnprintf(why, cap, "an unsigned patch (allowed only with livepatch.unsigned=1)");
        kmfree(d);
        rc = -EPERM;
    }
    if (rc < 0) {
        klog(KLOG_ERR, "livepatch: FAILED ?: %s", why);
        return rc;
    }
    lp_busy = 1;
    rc = apply(d, n, how, why, cap);
    lp_busy = 0;
    kmfree(d);
    return rc;
}

static int lp_revert(const char *module, char *why, size_t cap)
{
    static const char *range_name = "the patch's own code";
    struct lp_tgt t;
    struct lp_req rq;
    int locked = 0, rc = 0;
    memset(&rq, 0, sizeof rq);
    memset(&t, 0, sizeof t);
    rq.own = OWN_STACK;
    why[0] = 0;
    if (task_in_main()) { ksnprintf(why, cap, "called on the main loop"); return -EAGAIN; }
    if (lp_busy) { ksnprintf(why, cap, "a patch is being applied"); return -EBUSY; }
    lp_busy = 1;
    if (module && module[0]) {
        rc = mod_op_begin(self, why, (int)cap);
        locked = !rc;
        if (!rc && !(t.m = mod_find(module))) { ksnprintf(why, cap, "%s is not loaded", module); rc = -ENOENT; }
    }
    struct lp_patch *p = rc ? 0 : newest(t.m);
    int n = p ? p->nredir : 0;
    if (!rc && !p) { ksnprintf(why, cap, "no patch is applied"); rc = -ENOENT; }
    if (!rc && p->nrun) { ksnprintf(why, cap, "it changed data with code of its own (DV_ATPATCH): only a restart takes it back"); rc = -EPERM; }
    if (!rc) {
        rq.entry = kmalloc(sizeof(uint64_t) * (size_t)(n + 1));
        rq.bytes = kmalloc(5 * (size_t)(n + 1));
        rq.blo = kmalloc(sizeof(uint64_t));
        rq.bhi = kmalloc(sizeof(uint64_t));
        rq.bname = kmalloc(sizeof(char *));
        if (!rq.entry || !rq.bytes || !rq.blo || !rq.bhi || !rq.bname) { ksnprintf(why, cap, "out of memory"); rc = -ENOMEM; }
    }
    if (!rc) {
        for (int i = n - 1, k = 0; i >= 0; i--, k++) {
            rq.entry[k] = p->redir[i].entry;
            memcpy(rq.bytes[k], p->redir[i].saved, 5);
        }
        rq.n = n;
        rq.blo[0] = p->code->lo;
        rq.bhi[0] = p->code->hi;
        rq.bname[0] = range_name;
        rq.nbusy = 1;
        rq.p = p;
        rq.undo = 1;
        rc = stop_retry(&rq, LP_RETRY_US);
        if (rc) {
            ksnprintf(why, cap, rc > 0 ? "busy: %s" : "%s", rq.busy);
            klog(KLOG_ERR, "livepatch: revert of %s refused: %s", p->to, why);
            if (rc > 0) rc = -EBUSY;
        }
    }
    if (!rc) {
        klog(KLOG_INFO, "livepatch: reverted %s%s%s -> %s funcs %d pause %llu us", p->mod, p->m ? " " : "", p->to, p->from, n,
             (unsigned long long)rq.pause_us);
        free_patch(p, 0);
        for (int i = (int)(p - S->list); i + 1 < S->n; i++) S->list[i] = S->list[i + 1];
        S->n--;
        core_line();
        if (!t.m) core_changed();
    }
    free_req(&rq);
    if (locked) mod_op_end();
    lp_busy = 0;
    return rc;
}

/* the running core, patches and all, is this release's (only other things changed since the last patch) */
static void lp_renamed(const char *rel)
{
    struct lp_patch *p = newest(0);
    if (p) strlcpy(p->to, rel, sizeof p->to);
    core_line();
}

/* an add-on goes: its patches with it (their memory: livepatch_code_gone) */
static void drop(int i)
{
    free_patch(&S->list[i], 0);
    for (; i + 1 < S->n; i++) S->list[i] = S->list[i + 1];
    S->n--;
}
static void lp_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = S->n - 1; i >= 0; i--) if (S->list[i].m == m) drop(i);
}

/* ------------------------------------------------------------------ /proc/livepatch: the program livepatch
 * (user/sys/livepatch.c) writes its words there and prints the answer */
static void status(struct ptext *t, int all)
{
    ptext_printf(t, "core: running %s (base %s patches %d)\n", livepatch_effective(), base(), C->npatch);
    for (int i = 0; i < S->n; i++) {
        struct lp_patch *p = &S->list[i];
        ptext_printf(t, "  %s%s%s -> %s: %d functions, %d added symbols, %d new values, %llu bytes\n", p->mod, p->m ? " " : "", p->from,
                     p->to, p->nredir, p->nexp, p->nval + p->nrun, (unsigned long long)(p->code->hi - p->code->lo));
        for (int k = 0; all && k < p->nredir; k++)
            ptext_printf(t, "    %s 0x%llx -> 0x%llx\n", p->redir[k].name, (unsigned long long)p->redir[k].entry,
                         (unsigned long long)p->redir[k].body);
    }
}
static void lp_text(struct ptext *t) { status(t, 0); }

/* what is on a stack when all CPUs stop: such a function is busy for a patch.  n stops, 20 ms apart */
#define WORDS 65536
#define NAMES 1024
struct lp_seen { char name[72]; uint16_t stops, last; };
static int stacks(struct ptext *t, int n)
{
    struct lp_req rq;
    struct lp_seen *s = kcalloc(NAMES, sizeof *s);
    int ns = 0, rc = 0;
    memset(&rq, 0, sizeof rq);
    rq.own = OWN_STACK;
    rq.words = kmalloc(WORDS * sizeof *rq.words);
    rq.maxwords = WORDS;
    if (lp_busy) rc = -EBUSY;
    else if (!s || !rq.words) rc = -ENOMEM;
    for (int k = 1; !rc && k <= n; k++) {
        rq.nwords = 0;
        lp_busy = 1;
        rc = stop_once(&rq);
        lp_busy = 0;
        for (int i = 0; i < rq.nwords; i++) {
            char b[96];
            mod_addr_format(rq.words[i], b, sizeof b);
            char *plus = strrchr(b, '+');
            if (!plus || !strcmp(plus, "+0x0") || !strncmp(plus, "+0x0/", 5)) continue;       /* its start: a pointer, no call */
            *plus = 0;
            int j = 0;
            while (j < ns && strcmp(s[j].name, b)) j++;
            if (j == NAMES || (j == ns && strlen(b) >= sizeof s[0].name)) continue;
            if (j == ns) strlcpy(s[ns++].name, b, sizeof s[0].name);
            if (s[j].last != k) { s[j].last = (uint16_t)k; s[j].stops++; }
        }
        task_sleep_ms(20);
    }
    for (int want = n; !rc && want > 0; want--)
        for (int j = 0; j < ns; j++) if (s[j].stops == want) ptext_printf(t, "%d %s\n", want, s[j].name);
    kmfree(rq.words);
    kmfree(s);
    return rc;
}

static int lp_cmd(struct ptext *t, char *line)
{
    char why[200] = "", *w[2];
    ptext_words(line, w, 2);                       /* the second one keeps the rest: a file name may have blanks */
    if (!w[0][0] || !strcmp(w[0], "status")) {
        status(t, !strcmp(w[1], "-v"));
        return 0;
    }
    if (!strcmp(w[0], "stacks")) {
        long n = w[1][0] ? kstrtol(w[1], 0, 10) : 20;
        return stacks(t, n < 1 ? 1 : n > 200 ? 200 : (int)n);
    }
    int undo = !strcmp(w[0], "revert"), force = !strcmp(w[0], "force"), rc;
    if (!undo && ((strcmp(w[0], "apply") && !force) || !w[1][0])) {
        ptext_printf(t, "usage: livepatch [status [-v] | apply FILE.dvlp | force FILE.dvlp | revert [ADD-ON] | stacks [N]]\n"
                        "force: also when some of the changed code only runs at an add-on's start\n");
        return -EINVAL;
    }
    rc = undo ? lp_revert(w[1], why, sizeof why) : lp_apply_path(w[1], force ? LP_FORCE : 0, why, sizeof why);
    if (!rc) ptext_printf(t, "livepatch: %s; core: running %s\n", undo ? "reverted" : "applied", livepatch_effective());
    else ptext_printf(t, "livepatch: %s%s: %s\n", undo ? "revert " : "", rc > 0 ? "deferred" : "FAILED", why);
    return !rc ? 0 : rc > 0 ? -EBUSY : -EIO;
}
static struct ptext_file proc_file = { "/proc/livepatch", lp_text, lp_cmd, 1, 0 };

/* ------------------------------------------------------------------ start */
/* The running core's release (the patches' first `from`): the command line's livepatch.base (tests), else state.json's
 * core.base (the updater; a fresh install gets it when the first check adopts the packages), else the core= line of
 * /etc/devios-release.  The updater says it again when it starts (livepatch_set_base). */
static int take_rel(const char *s)
{
    size_t k = 0;
    char r[LP_REL_MAX];
    while (s[k] && !strchr("\"\n\r ", s[k]) && k + 1 < LP_REL_MAX) { r[k] = s[k]; k++; }
    if (!k) return 0;
    r[k] = 0;
    memcpy(C->base, r, k + 1);
    return 1;
}
static char *text_of(const char *path, size_t max)
{
    void *d;
    size_t n;
    if (vfs_read_all(path, &d, &n, max) < 0) return 0;
    char *z = kmalloc(n + 1);
    if (z) { memcpy(z, d, n); z[n] = 0; }
    kmfree(d);
    return z;
}
static void find_base(void)
{
    const char *b = kcmdline_get("livepatch.base"), *s = 0;
    if (b && take_rel(b)) return;
    char *z = text_of("/var/lib/dvpkg/state.json", 1u << 20);
    if (z && (s = strstr(z, "\"core\"")) && (s = strstr(s, "\"base\""))) {
        s += 6;
        while (*s == ' ' || *s == ':') s++;
    }
    int got = s && *s == '"' && take_rel(s + 1);
    kmfree(z);
    if (got || !(z = text_of("/etc/devios-release", 4096))) return;
    if ((s = strstr(z, "core="))) take_rel(s + 5);
    kmfree(z);
}

static const struct livepatch_ops lp_ops = { lp_apply_path, lp_renamed };

static int lp_init(struct module *m)
{
    self = m;
    S = C->state;
    if (S && S->version != LP_STATE_V) {
        klog(KLOG_WARN, "livepatch: this version keeps its list of patches differently (%u, not %u): it takes over at the next start",
             LP_STATE_V, S->version);
        return -EBUSY;
    }
    if (!S && !(S = kzalloc(sizeof *S))) return -ENOMEM;
    S->version = LP_STATE_V;
    C->state = S;
    for (int i = S->n - 1; i >= 0; i--) {          /* add-ons that went while there was no patcher */
        struct mod_patch_info mi;
        struct lp_patch *p = &S->list[i];
        if (p->m && (mod_find(p->mod) != p->m || mod_patch_info(p->m, &mi) || mi.instance != p->instance)) drop(i);
    }
    int rc = mod_on_gone(lp_gone);
    if (rc) return rc;
    if (!S->n && !C->base[0]) find_base();
    core_line();
    log_running();
    livepatch_provide(&lp_ops, m);
    ptext_add(&proc_file, m);
    return 0;
}
static void lp_exit(struct module *m, int handover)
{
    (void)m; (void)handover;
    livepatch_provide(0, 0);
}
/* the loader asks before an unload or a reload: not while a patch goes in */
static int lp_busy_hook(struct module *m, int reload, char *msg, int cap)
{
    (void)m; (void)reload;
    if (lp_busy) ksnprintf(msg, (size_t)cap, "a live patch goes in");
    return lp_busy;
}
static const struct mod_hook lp_hooks[] = { { "busy", (const void *)(uintptr_t)lp_busy_hook }, { 0, 0 } };
MOD_INFO_BEGIN("livepatch", "1.0", "live patches of the core and of loaded add-ons")
    .init = lp_init, .exit = lp_exit, .hooks = lp_hooks,
MOD_INFO_END
