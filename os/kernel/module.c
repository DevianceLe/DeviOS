/* module.c -- loadable kernel modules (module.h): the ELF64 relocatable
 * loader, the registry, reload with state, crash containment, autoload and
 * /proc/modules (modload ... modinfo: user/sys/modules.c).
 *
 * Provider.
 *
 * MEMORY.  A module's sections are laid out in one block from the DMA pool
 * (identity-mapped, below 4 GiB, freeable): the small code model needs every
 * address below 2 GiB, which the loader checks ("relocation out of range").
 * The ELF file itself is freed once the module is linked; a module keeps a
 * copy of its function names for crash reports.
 *
 * GUARDS.  mod_call() records the caller's callee-saved registers, stack and
 * return address (mod_gcall below, then a tail call into the module) in a
 * guard that lives in mod_call's frame, and lists it in guard_tab with the
 * task id.  On a CPU fault on CPU 0, mod_fault() looks for the innermost
 * guard of the current task above the faulting stack pointer; if there is
 * one, the fault frame is rewritten so the iretq lands at mod_call's return
 * point with rax = -EFAULT.  The module is marked dead; the "modules" poller
 * unloads it (its devices first lose bus mastering, so no DMA hits freed
 * memory).
 *
 * All of this runs on CPU 0 (the main loop and tasks); a module call on
 * another CPU is made without a guard.  One operation (load, unload,
 * reload) at a time: mod_busy.
 *
 * THE CONTRACT (modular-contract.md v1.1, section 2):
 *  - reload: the new file is read and linked first (a broken one leaves the
 *    old version running); old save_state -> remove + exit(handover) -> new
 *    init -> load_state -> probe.  If init or probe fails, or the new
 *    instance crashes within 60 s, it is unloaded and the previous version's
 *    bytes (kept with the instance) start again, with the same state when
 *    the hardware was still handed over: "module: FAILED <name>: <why>; back
 *    to the previous version".
 *  - a crash: the module is unloaded, then loaded again cold after 1 s, at
 *    most 3 times in 10 minutes ("module: <name> restarted after a crash
 *    (<n> of 3)"); a 4th crash in that time leaves it unloaded.
 *  - trust: on an installed drive a .ko loads only when its SHA-256 is in
 *    the installed build's signed manifest (update.c: upd_module_trusted);
 *    on boot media the modules came with the kernel.  module.unsigned=1
 *    (tests only) allows any.
 *  - markers (5.8): "module: load <name> <version> abi <hash> at <addr>
 *    size <n>", "module: unload <name>", "module: reload <name> <old> ->
 *    <new> state <adopted|cold> pause <ms> ms", "module: <name> crashed:
 *    <fault> at <sym>", "module: <name> restarted after a crash (<n> of
 *    3)", "module: FAILED <name>: <reason>". */
#include "module.h"
#include "drvmod.h"         /* mod_check_usb_intf, the busy hook */
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"
#include "pci.h"
#include "irq.h"         /* telefix: irq_activity */
#include "usb.h"
#include "update.h"
#include "ui.h"
#include "modlive.h"      /* live modules (MOD_F_LIVE) */
#include "bootmods.h"     /* the boot image's modules */
#include "modset.h"       /* each core's own module set */
#include "recovery.h"
#include "ptext.h"        /* /proc/modules, /proc/modset */
#include "livepatch.h"

/* ------------------------------------------------------------------ ELF */
struct e64_ehdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct e64_shdr {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
};
struct e64_sym {
    uint32_t name;
    uint8_t  info, other;
    uint16_t shndx;
    uint64_t value, size;
};
struct e64_rela {
    uint64_t offset, info;
    int64_t  addend;
};
#define ET_REL        1
#define EM_X86_64     62
#define SHT_PROGBITS  1
#define SHT_SYMTAB    2
#define SHT_STRTAB    3
#define SHT_RELA      4
#define SHT_NOBITS    8
#define SHT_REL       9
#define SHF_WRITE     0x1
#define SHF_ALLOC     0x2
#define SHN_UNDEF     0
#define SHN_LORESERVE 0xFF00
#define SHN_ABS       0xFFF1
#define SHN_COMMON    0xFFF2
#define STB_WEAK      2
#define STT_OBJECT    1
#define STT_FUNC      2
#define R_X86_64_NONE  0
#define R_X86_64_64    1
#define R_X86_64_PC32  2
#define R_X86_64_PLT32 4
#define R_X86_64_32    10
#define R_X86_64_32S   11
#define R_X86_64_PC64  24

#define MOD_FILE_MAX   (16u << 20)
#define MOD_ADDR_LIMIT 0x80000000ull      /* the small code model: below 2 GiB */
#define MOD_MAX_DEPS   8
#define MOD_MAX_DEV    8
#define MOD_MAX_POLL   8          /* 4: linux.ko has svc.c's too */
#define MOD_MAX_HOOKS  32         /* mod_on_gone: room for subsystems a live patch adds */

/* the core's export table (kexports.c) */
extern const struct kexport kexports[];
extern const int kexports_count;
/* the Linux layer's imports (kexports_ux.c; additive, outside KABI_HASH) */
extern const struct kexport kexports_ux[];
extern const int kexports_ux_count;
/* and the additive ones a live patch can add to (kexports_add.c) */
#include "kexports_add.h"
#include "fanguard.h"

static int kexports_added(void)
{
    int n = 0;
    for (const struct kexport *x = kexports_add(); x && x->name; x++) n++;
    return n;
}

/* --------------------------------------------------------------- state */
enum { M_LOADING = 1, M_LIVE, M_DEAD };

struct mres {                     /* a DMA block the module owns */
    struct mres *next;
    void   *p;
    size_t  size;
    int     inherited;            /* from the previous instance, until load_state takes it */
};
struct msym { uint32_t off, size, name; };

struct module {
    struct module *next;
    char     name[MOD_NAME_MAX];
    char     path[160];
    const struct mod_info *info;  /* inside the image */
    uint8_t *image;
    size_t   image_size;
    const struct kexport *exports;
    int      nexports;
    struct module *deps[MOD_MAX_DEPS];
    int      ndeps;
    int      users, dependents, inside, ntasks;
    int      state;
    const struct pci_dev *dev[MOD_MAX_DEV];
    int      ndev;
    struct { int (*fn)(void *); void *arg; } poll[MOD_MAX_POLL];
    int      npoll;
    struct mres *res;
    struct msym *syms;            /* functions, by offset */
    char    *symnames;
    int      nsyms;
    uint64_t loaded_ms;
    uint32_t instance;            /* 1 for the first load of this name, +1 per reload */
    /* live modules (modlive.h) */
    int      live;                /* MOD_F_LIVE */
    int      live_reason;         /* mod_live_reason */
    int      live_ran;            /* started once: its image is kept, never freed */
    int      pending_idle;        /* pending[] waits for the module to be idle (an incompatible version) */
    uint64_t pending_at;          /* else: retry then (a reload refused as busy) */
    int      pending_tries;
    struct lsec *lsec;            /* its data sections, where they are (adopted ones in an older image) */
    int      nlsec;
    struct lcopy *lcopy;          /* const objects to copy into their adopted place at start */
    int      nlcopy;
    char     why[128];            /* the crash, for modlist */
    uint8_t *src;                 /* the file's bytes: a restart after a crash, a rollback */
    size_t   srclen;
    uint8_t *prev;                /* after a reload: the previous version's bytes, kept 60 s */
    size_t   prevlen;
    char     prev_version[16];
    uint64_t reload_ms;           /* when this instance came by a reload (0: a load) */
    char     pending[160];        /* an update of its file waiting for its users (MOD_F_RELOAD_IDLE) */
    int      coresyms;            /* MOD_F_CORESYMS (kexports_add.h): links against ksyms too */
};

#define ROLLBACK_MS   60000       /* a crash this soon after a reload goes back to the previous version */
#define RESTART_MS    1000        /* a crashed module loads again cold after this */
#define CRASH_WINDOW  600000      /* at most 3 restarts in 10 minutes */
#define CRASH_MAX     3

static struct module *mods;
static int mod_busy;
static struct module *op_owner;   /* who took it by mod_op_begin */
static uint32_t n_loads, n_unloads, n_reloads, n_crashes;
static void (*gone_hooks[MOD_MAX_HOOKS])(struct module *m, int handover);
static int ngone;
static struct { char name[MOD_NAME_MAX]; uint32_t n; } inst_count[32];

/* the instance number of the next load of name (survives unloads) */
static uint32_t next_instance(const char *name)
{
    int i, free_at = -1;
    for (i = 0; i < 32; i++) {
        if (inst_count[i].name[0] && !strcmp(inst_count[i].name, name)) return ++inst_count[i].n;
        if (!inst_count[i].name[0] && free_at < 0) free_at = i;
    }
    if (free_at >= 0) {
        strlcpy(inst_count[free_at].name, name, MOD_NAME_MAX);
        inst_count[free_at].n = 1;
    }
    return 1;
}

const char *mod_name(const struct module *m) { return m ? m->name : "core"; }
int mod_alive(const struct module *m) { return m && m->state != M_DEAD; }

struct module *mod_find(const char *name)
{
    for (struct module *m = mods; m; m = m->next)
        if (!strcmp(m->name, name)) return m;
    return 0;
}

int mod_on_gone(void (*fn)(struct module *m, int handover))
{
    if (ngone >= MOD_MAX_HOOKS) return -ENOSPC;
    gone_hooks[ngone++] = fn;
    return 0;
}

/* ------------------------------------------- live modules
 * (modlive.h).  Per module name: where the running data lives (the sections
 * of the last instance that started), its state version, the core's
 * quiesce/resume/busy hooks, and the images kept (never freed). */
struct lsec { char *name; uint64_t addr, size; int kind; };      /* kind 1 a variable, 2 a named const object */
struct lcopy { const uint8_t *from; uint64_t to, size; };
struct kept_img { struct kept_img *next; char name[MOD_NAME_MAX]; uint8_t *image; uint64_t size; struct msym *syms; char *symnames; int nsyms; };
#define LIVE_MAX 16                      /* linux, net, desktop, update, swap, sound, acpi, ... */
static struct live_reg {
    char name[MOD_NAME_MAX];
    const struct mod_live_ops *ops;
    struct lsec *secs;
    int nsecs;
    uint32_t state_version;
    int crashed;                  /* the last instance crashed: the next one resets its locks */
    int nkept;
    uint64_t kept_bytes;
} live_regs[LIVE_MAX];
static struct kept_img *kept_imgs;

static struct live_reg *live_find(const char *name, int create)
{
    for (int i = 0; i < LIVE_MAX; i++)
        if (live_regs[i].name[0] && !strcmp(live_regs[i].name, name)) return &live_regs[i];
    if (!create) return 0;
    for (int i = 0; i < LIVE_MAX; i++)
        if (!live_regs[i].name[0]) {
            strlcpy(live_regs[i].name, name, MOD_NAME_MAX);
            return &live_regs[i];
        }
    return 0;
}

int mod_live_register(const char *name, const struct mod_live_ops *ops)
{
    struct live_reg *r = live_find(name, 1);
    if (!r) return -ENOSPC;
    r->ops = ops;
    return 0;
}

int mod_live_reason(const struct module *self) { return self ? self->live_reason : 0; }
int mod_live_state(const struct module *m) { return !m || !m->live ? 0 : m->state == M_DEAD ? 2 : 1; }

static int live_busy(struct module *m, char *msg, int cap)
{
    struct live_reg *r = m && m->live ? live_find(m->name, 0) : 0;
    return r && r->ops && r->ops->busy ? r->ops->busy(msg, cap) : 0;
}

static void live_resume(const char *name)
{
    struct live_reg *r = live_find(name, 0);
    if (r && r->ops && r->ops->resume) r->ops->resume();
}

static void lsec_free(struct lsec *s, int n)
{
    for (int i = 0; i < n && s; i++) kmfree(s[i].name);
    kmfree(s);
}

/* the module whose image holds addr, or 0 */
static struct module *mod_of_addr(uint64_t a)
{
    int n = 0;                                               /* a panic asks too: never round a broken list */
    for (struct module *m = mods; m && n < 200; m = m->next, n++)
        if (a >= (uint64_t)(uintptr_t)m->image && a < (uint64_t)(uintptr_t)m->image + m->image_size) return m;
    const struct lp_code *lc = livepatch_code_at(a);         /* a live patch's code */
    return lc ? lc->mod : 0;
}

/* a kept image (an earlier instance of a live module) that holds addr */
static struct kept_img *kept_of_addr(uint64_t a)
{
    for (struct kept_img *k = kept_imgs; k; k = k->next)
        if (a >= (uint64_t)(uintptr_t)k->image && a < (uint64_t)(uintptr_t)k->image + k->size) return k;
    return 0;
}

/* "e1000:e_rx+0x12" for an address inside a module */
static void mod_addr_fmt(uint64_t a, char *buf, int cap)
{
    struct module *m = mod_of_addr(a);
    if (livepatch_format(a, buf, (size_t)cap)) return;
    if (!m) {
        struct kept_img *k = kept_of_addr(a);             /* an older instance's code */
        if (k) {
            uint32_t off = (uint32_t)(a - (uint64_t)(uintptr_t)k->image);
            int best = -1;
            for (int i = 0; i < k->nsyms; i++)
                if (k->syms[i].off <= off && (best < 0 || k->syms[i].off > k->syms[best].off)) best = i;
            if (best >= 0)
                ksnprintf(buf, (size_t)cap, "%s(old):%s+0x%x", k->name, k->symnames + k->syms[best].name,
                          off - k->syms[best].off);
            else
                ksnprintf(buf, (size_t)cap, "%s(old)+0x%x", k->name, off);
            return;
        }
        ksym_format(a, buf, (size_t)cap);
        return;
    }
    uint32_t off = (uint32_t)(a - (uint64_t)(uintptr_t)m->image);
    int best = -1;
    for (int i = 0; i < m->nsyms; i++)
        if (m->syms[i].off <= off && (best < 0 || m->syms[i].off > m->syms[best].off)) best = i;
    if (best >= 0)
        ksnprintf(buf, (size_t)cap, "%s:%s+0x%x", m->name, m->symnames + m->syms[best].name, off - m->syms[best].off);
    else
        ksnprintf(buf, (size_t)cap, "%s+0x%x", m->name, off);
}

void mod_addr_format(uint64_t a, char *buf, int cap) { mod_addr_fmt(a, buf, cap); }
int mod_has_code(uint64_t a) { return mod_of_addr(a) != 0 || kept_of_addr(a) != 0; }

/* ------------------------------------------------------------- guards */
struct mod_guard {
    uint64_t rbx, rbp, r12, r13, r14, r15, rsp, rip, rflags;   /* mod_gcall's offsets */
    struct module *mod;
    struct live_reg *lr;          /* a live module: the name; mod may be gone when a waiting call ends */
    int tid;
    int faulted;
};
#define NGUARD 64
static struct { struct mod_guard *g; int tid; } guard_tab[NGUARD];
static int guard_full_logged;

/* long mod_gcall(struct mod_guard *g, const void *fn, long a, long b, long c, long d):
 * save the callee-saved registers, the stack pointer after our return and
 * the return address in *g, then jump to fn(a, b, c, d), which returns
 * straight to mod_gcall's caller. */
long mod_gcall(struct mod_guard *g, const void *fn, long a, long b, long c, long d);
__asm__(
    ".text\n"
    ".globl mod_gcall\n"
    ".type mod_gcall, @function\n"
    "mod_gcall:\n"
    "    mov %rbx, 0(%rdi)\n"
    "    mov %rbp, 8(%rdi)\n"
    "    mov %r12, 16(%rdi)\n"
    "    mov %r13, 24(%rdi)\n"
    "    mov %r14, 32(%rdi)\n"
    "    mov %r15, 40(%rdi)\n"
    "    lea 8(%rsp), %rax\n"
    "    mov %rax, 48(%rdi)\n"
    "    mov (%rsp), %rax\n"
    "    mov %rax, 56(%rdi)\n"
    "    pushfq\n"
    "    pop %rax\n"
    "    mov %rax, 64(%rdi)\n"
    "    mov %rsi, %rax\n"
    "    mov %rdx, %rdi\n"
    "    mov %rcx, %rsi\n"
    "    mov %r8, %rdx\n"
    "    mov %r9, %rcx\n"
    "    push %rax\n"
    "    ret\n"
    ".size mod_gcall, .-mod_gcall\n");

static void mod_dead(struct module *m, const char *why);

typedef long (*mod_fn4)(long a, long b, long c, long d);
static long mod_gcall_plain(const void *fn, long a, long b, long c, long d)
{
    return ((mod_fn4)(uintptr_t)fn)(a, b, c, d);
}

/* tasks are guarded on every CPU (programs' system calls run on all of them), so a crash in a
 * module's device file ends that call and restarts that module, not linux.ko.  A task inside a LIVE module
 * does not hold its reload up: the old image stays and the data is shared, so the call ends in the old
 * code; after it m may be gone (only the main loop's calls are counted, and those end before a reload). */
long mod_call(struct module *m, const void *fn, long a, long b, long c, long d)
{
    if (!fn) return -ENOSYS;
    int tid = task_self();
    if (!m || (!tid && smp_cpu_index() != 0))
        return mod_gcall_plain(fn, a, b, c, d);
    if (m->state == M_DEAD) return -ENODEV;
    if (tid > 0) {                       /* a module that calls itself round and round through the core: refuse at 16 deep */
        int deep = 0;                    /* (64+ nested calls filled the table, ran on unguarded and overflowed the task's stack) */
        for (int i = 0; i < NGUARD; i++)
            if (__atomic_load_n(&guard_tab[i].g, __ATOMIC_SEQ_CST) && guard_tab[i].tid == tid) deep++;
        if (deep >= 16) {
            if (!(guard_full_logged & 2)) { guard_full_logged |= 2; klog(KLOG_WARN, "module: %s: calls nest 16 deep in one task: refused", m->name); }
            return -ELOOP;
        }
    }
    struct mod_guard g;
    g.mod = m;
    g.lr = m->live ? live_find(m->name, 0) : 0;
    g.tid = tid;
    g.faulted = 0;
    int slot = -1, count = !m->live || !tid;
    for (int i = 0; i < NGUARD && slot < 0; i++) {
        struct mod_guard *none = 0;                          /* an interrupt on CPU 0 takes one too */
        if (__atomic_compare_exchange_n(&guard_tab[i].g, &none, &g, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) slot = i;
    }
    if (slot < 0) {
        if (!(guard_full_logged & 1)) { guard_full_logged |= 1; klog(KLOG_WARN, "module: guard table full: calls run unguarded"); }
        return mod_gcall_plain(fn, a, b, c, d);
    }
    guard_tab[slot].tid = tid;
    if (count) __atomic_add_fetch(&m->inside, 1, __ATOMIC_SEQ_CST);
    long r = mod_gcall(&g, fn, a, b, c, d);
    if (count) __atomic_sub_fetch(&m->inside, 1, __ATOMIC_SEQ_CST);
    guard_tab[slot].tid = -1;
    __atomic_store_n(&guard_tab[slot].g, (struct mod_guard *)0, __ATOMIC_SEQ_CST);
    if (g.faulted) r = -EFAULT;
    return r;
}

/* ------------------------------------------------------- the fault path */
static void mod_dead(struct module *m, const char *why)
{
    if (!m || m->state == M_DEAD) return;
    m->state = M_DEAD;
    strlcpy(m->why, why, sizeof m->why);
    n_crashes++;
    if (op_owner == m) mod_op_end();                         /* the patcher crashed with the module lock */
}

/* a crash its gate (uxcore.c) recovered from, on any CPU; the
 * modules poller then rolls it back or restarts it (with the same data) */
void mod_live_crashed(struct module *m, const char *why)
{
    if (!m || m->state == M_DEAD) return;
    klog(KLOG_ERR, "module: %s crashed: %s", m->name, why);
    mod_dead(m, why);
}

/* does the way from the fault to the guard `top` lead through the root's drivers? */
int mod_holds(const struct module *m, const void *p)
{
    return m && (uintptr_t)p >= (uintptr_t)m->image && (uintptr_t)p < (uintptr_t)m->image + m->image_size;
}
static int root_code(uint64_t a)
{
    struct module *m = mod_of_addr(a);
    return m && vfs_root_on(m);
}
int mod_root_below(const struct dbg_regs *r, uint64_t top)
{
    if (root_code(r->rip)) return 1;
    uint64_t bp = r->rbp;
    for (int k = 0; k < 40 && bp > r->rsp && bp + 16 <= top && !(bp & 7); k++) {
        if (root_code(*(uint64_t *)(uintptr_t)(bp + 8))) return 1;
        uint64_t up = *(uint64_t *)(uintptr_t)bp;
        if (up <= bp) break;
        bp = up;
    }
    return 0;
}

int mod_fault(struct dbg_regs *r)
{
    if ((r->cs & 3) || r->vec == 2 || r->vec == 8 || r->vec == 18) return 0;
    int tid = task_self();
    if (!tid && smp_cpu_index() != 0) return 0;              /* a task on any CPU */
    struct mod_guard *best = 0;
    for (int i = 0; i < NGUARD; i++) {
        struct mod_guard *g = guard_tab[i].g;
        uint64_t ga = (uint64_t)(uintptr_t)g;
        if (!g || guard_tab[i].tid != tid || ga <= r->rsp || ga - r->rsp > (8ull << 20)) continue;
        if (!best || g < best) best = g;
    }
    if (!best || mod_root_below(r, (uint64_t)(uintptr_t)best)) return 0;       /* the root's drivers: a panic */
    struct module *m = mod_of_addr(r->rip);
    struct kept_img *old = m ? 0 : kept_of_addr(r->rip);
    if (!m) m = old ? mod_find(old->name) : best->lr ? mod_find(best->lr->name) : best->mod;
    char at[96], why[160];
    mod_addr_fmt(r->rip, at, sizeof at);
    if (r->vec == 14)
        ksnprintf(why, sizeof why, "%s at %s, address 0x%llx", debug_vector_name((int)r->vec), at,
                  (unsigned long long)r->cr2);
    else
        ksnprintf(why, sizeof why, "%s at %s", debug_vector_name((int)r->vec), at);
    klog(KLOG_ERR, "module: %s crashed: %s", m ? m->name : "(a live one that is away)", why);
    /* the frames between the fault and the guard */
    uint64_t bp = r->rbp;
    for (int k = 0; k < 6 && bp > r->rsp && bp + 16 <= best->rsp && !(bp & 7); k++) {
        uint64_t ret = *(uint64_t *)(uintptr_t)(bp + 8);
        mod_addr_fmt(ret, at, sizeof at);
        klog(KLOG_ERR, "module:   called from %s", at);
        bp = *(uint64_t *)(uintptr_t)bp;
    }
    mod_dead(m, why);
    best->faulted = 1;
    r->rip = best->rip;
    r->rsp = best->rsp;
    r->rbx = best->rbx;
    r->rbp = best->rbp;
    r->r12 = best->r12;
    r->r13 = best->r13;
    r->r14 = best->r14;
    r->r15 = best->r15;
    r->rflags = best->rflags;
    r->rax = (uint64_t)(int64_t)-EFAULT;
    return 1;
}

/* ------------------------------------------------------------ resources */
void *mod_dma_alloc(struct module *m, size_t size, size_t align)
{
    void *p = dma_alloc(size, align);
    if (!p || !m) return p;
    struct mres *r = kmalloc(sizeof *r);
    if (!r) {
        dma_free(p, size);
        return 0;
    }
    r->p = p;
    r->size = size;
    r->inherited = 0;
    r->next = m->res;
    m->res = r;
    return p;
}

void mod_dma_free(struct module *m, void *p)
{
    if (!p) return;
    for (struct mres **pp = m ? &m->res : 0; pp && *pp; pp = &(*pp)->next)
        if ((*pp)->p == p) {
            struct mres *r = *pp;
            *pp = r->next;
            dma_free(r->p, r->size);
            kmfree(r);
            return;
        }
    klog(KLOG_WARN, "module: %s freed DMA memory it does not own (%p)", mod_name(m), p);
}

static void res_free(struct mres *r, int only_inherited, struct mres **keep)
{
    while (r) {
        struct mres *n = r->next;
        if (only_inherited && !r->inherited) {
            r->next = *keep;
            *keep = r;
        } else {
            dma_free(r->p, r->size);
            kmfree(r);
        }
        r = n;
    }
}

static uint64_t res_bytes(const struct module *m)
{
    uint64_t n = 0;
    for (const struct mres *r = m->res; r; r = r->next) n += r->size;
    return n;
}

int mod_poller_add(struct module *m, int (*fn)(void *arg), void *arg)
{
    if (!m || m->npoll >= MOD_MAX_POLL) return -ENOSPC;
    m->poll[m->npoll].fn = fn;
    m->poll[m->npoll].arg = arg;
    m->npoll++;
    return 0;
}

struct mtask { struct module *m; task_fn fn; void *arg; };
static void mod_task_tramp(void *a)
{
    struct mtask t = *(struct mtask *)a;
    kmfree(a);
    mod_call(t.m, (const void *)(uintptr_t)t.fn, (long)(uintptr_t)t.arg, 0, 0, 0);
    t.m->ntasks--;
}

int mod_task_spawn(struct module *m, const char *name, task_fn fn, void *arg, size_t stack)
{
    struct mtask *t = kmalloc(sizeof *t);
    if (!t) return -ENOMEM;
    t->m = m;
    t->fn = fn;
    t->arg = arg;
    if (m) m->ntasks++;
    int tid = task_spawn(name, mod_task_tramp, t, stack);
    if (tid < 0) {
        kmfree(t);
        if (m) m->ntasks--;
    }
    return tid;
}

void mod_get(struct module *m) { if (m) m->users++; }
void mod_put(struct module *m) { if (m && m->users > 0) m->users--; }

/* --------------------------------------------------------- ELF parsing */
struct pinfo {
    const uint8_t *b;
    size_t len;
    const struct e64_shdr *sh;
    int nsh;
    const char *shstr;
    uint64_t shstr_len;
    int modinfo, symtab, modexport;
    const struct mod_info *mi;
};

static int str_in(const char *s, size_t n) { return memchr(s, 0, n) != 0; }

static const char *sec_name(const struct pinfo *p, int i)
{
    uint32_t o = p->sh[i].name;
    return o < p->shstr_len ? p->shstr + o : "";
}

static int elf_parse(const uint8_t *b, size_t len, struct pinfo *p, char *msg, int cap)
{
    memset(p, 0, sizeof *p);
    p->b = b;
    p->len = len;
    p->modinfo = p->symtab = p->modexport = -1;
    const struct e64_ehdr *h = (const struct e64_ehdr *)b;
    if (len < sizeof *h || memcmp(h->ident, "\177ELF", 4)) {
        ksnprintf(msg, (size_t)cap, "not an ELF file");
        return -ENOEXEC;
    }
    if (h->ident[4] != 2 || h->ident[5] != 1 || h->type != ET_REL || h->machine != EM_X86_64) {
        ksnprintf(msg, (size_t)cap, "not an x86-64 relocatable object (.ko)");
        return -ENOEXEC;
    }
    if (h->shentsize != sizeof(struct e64_shdr) || !h->shnum || h->shoff > len ||
        (uint64_t)h->shnum * sizeof(struct e64_shdr) > len - h->shoff || h->shstrndx >= h->shnum) {
        ksnprintf(msg, (size_t)cap, "bad section table");
        return -ENOEXEC;
    }
    p->sh = (const struct e64_shdr *)(b + h->shoff);
    p->nsh = h->shnum;
    for (int i = 0; i < p->nsh; i++) {
        const struct e64_shdr *s = &p->sh[i];
        if (s->type != SHT_NOBITS && s->type != 0 && (s->offset > len || s->size > len - s->offset)) {
            ksnprintf(msg, (size_t)cap, "section %d runs past the end of the file", i);
            return -ENOEXEC;
        }
    }
    const struct e64_shdr *ss = &p->sh[h->shstrndx];
    if (ss->type != SHT_STRTAB || !ss->size || !str_in((const char *)b + ss->offset + ss->size - 1, 1)) {
        ksnprintf(msg, (size_t)cap, "bad section names");
        return -ENOEXEC;
    }
    p->shstr = (const char *)b + ss->offset;
    p->shstr_len = ss->size;
    for (int i = 0; i < p->nsh; i++) {
        const char *n = sec_name(p, i);
        if (!strcmp(n, ".modinfo")) p->modinfo = i;
        else if (!strcmp(n, ".modexport")) p->modexport = i;
        if (p->sh[i].type == SHT_SYMTAB) {
            if (p->symtab >= 0) {
                ksnprintf(msg, (size_t)cap, "more than one symbol table");
                return -ENOEXEC;
            }
            p->symtab = i;
        }
        if (p->sh[i].type == SHT_REL) {
            ksnprintf(msg, (size_t)cap, "REL relocations (only RELA is supported)");
            return -ENOEXEC;
        }
    }
    if (p->modinfo < 0 || p->sh[p->modinfo].type != SHT_PROGBITS ||
        p->sh[p->modinfo].size < sizeof(struct mod_info)) {
        ksnprintf(msg, (size_t)cap, "no .modinfo: not a DeviOS module");
        return -ENOEXEC;
    }
    const struct mod_info *mi = (const struct mod_info *)(b + p->sh[p->modinfo].offset);
    if (mi->magic != MOD_MAGIC || mi->info_version != MOD_INFO_VERSION) {
        ksnprintf(msg, (size_t)cap, "unknown .modinfo (magic %08x version %u)", mi->magic, mi->info_version);
        return -ENOEXEC;
    }
    if (!str_in(mi->abi, sizeof mi->abi) || !str_in(mi->name, sizeof mi->name) || !mi->name[0] ||
        !str_in(mi->version, sizeof mi->version) || !str_in(mi->desc, sizeof mi->desc) ||
        !str_in(mi->depends, sizeof mi->depends) || mi->npci > MOD_MAX_PCI || mi->nusb > MOD_MAX_USB) {
        ksnprintf(msg, (size_t)cap, "malformed .modinfo");
        return -ENOEXEC;
    }
    for (const char *c = mi->name; *c; c++)
        if (!k_isalnum(*c) && *c != '_' && *c != '-') {
            ksnprintf(msg, (size_t)cap, "bad module name");
            return -ENOEXEC;
        }
    if (p->symtab < 0) {
        ksnprintf(msg, (size_t)cap, "no symbol table");
        return -ENOEXEC;
    }
    p->mi = mi;
    return 0;
}

static int abi_ok(const struct mod_info *mi, char *msg, int cap)
{
    if (!strcmp(mi->abi, KABI_HASH)) return 1;
    ksnprintf(msg, (size_t)cap, "built for core ABI %s, this core is %s", mi->abi, KABI_HASH);
    return 0;
}

/* --------------------------------------------------------------- linking */
static const void *resolve(const char *name, struct module *self, struct module **from)
{
    *from = 0;
    for (int i = 0; i < kexports_count; i++)
        if (!strcmp(kexports[i].name, name)) return kexports[i].addr;
    for (const struct kexport *x = kexports_add(); x && x->name; x++)
        if (!strcmp(x->name, name)) return x->addr;
    for (int i = 0; i < kexports_ux_count; i++)        /* what linux.ko links against */
        if (kexports_ux[i].addr && !strcmp(kexports_ux[i].name, name)) return kexports_ux[i].addr;
    for (struct module *o = mods; o; o = o->next) {
        if (o == self || o->state != M_LIVE || !strcmp(o->name, self->name)) continue;
        for (int i = 0; i < o->nexports; i++)
            if (!strcmp(o->exports[i].name, name)) {
                *from = o;
                return o->exports[i].addr;
            }
    }
    if (self->coresyms) {           /* a test module may use any global of the core */
        uint64_t a = 0;
        int kind = 0;
        if (ksym_find(name, &a, 0, &kind) == 0 && a && !(kind & KSYM_LOCAL)) return (const void *)(uintptr_t)a;
    }
    return 0;
}

const void *mod_hook(const struct module *m, const char *name)
{
    if (!m || !m->info || !m->info->hooks) return 0;
    for (const struct mod_hook *h = m->info->hooks; h->name; h++)
        if (!strcmp(h->name, name)) return h->fn;
    return 0;
}

const void *mod_symbol(const char *name)
{
    struct module dummy, *from;
    memset(&dummy, 0, sizeof dummy);
    return resolve(name, &dummy, &from);
}

static int add_dep(struct module *m, struct module *d)
{
    for (int i = 0; i < m->ndeps; i++) if (m->deps[i] == d) return 0;
    if (m->ndeps >= MOD_MAX_DEPS) return -ENOSPC;
    m->deps[m->ndeps++] = d;
    return 0;
}

#define NO_OFF (~0ull)

/* .rodata.X holding exactly the object X, with only absolute
 * pointers in it (an ops table): a live module keeps its address */
static int live_named_obj(const struct pinfo *p, int i, const struct e64_sym *sym, int nsym, const char *str)
{
    const char *nm = sec_name(p, i);
    if (strncmp(nm, ".rodata.", 8) || !strncmp(nm, ".rodata.str", 11) || !strncmp(nm, ".rodata.cst", 11)) return 0;
    int found = 0;
    for (int k = 1; k < nsym && !found; k++)
        found = sym[k].shndx == i && (sym[k].info & 15) == STT_OBJECT && !sym[k].value &&
                sym[k].size == p->sh[i].size && !strcmp(str + sym[k].name, nm + 8);
    if (!found) return 0;
    for (int r = 0; r < p->nsh; r++) {
        if (p->sh[r].type != SHT_RELA || p->sh[r].info != (uint32_t)i) continue;
        const struct e64_rela *rl = (const struct e64_rela *)(p->b + p->sh[r].offset);
        for (uint64_t k = 0; k < p->sh[r].size / sizeof *rl; k++)
            if ((uint32_t)rl[k].info != R_X86_64_64 && (uint32_t)rl[k].info != R_X86_64_NONE) return 0;
    }
    return 1;
}

/* where a live module's sections go.  abs[i] starts as the
 * new image's address; a variable or named const object the running data
 * has (adopt) moves to its address (kind 3 / 4).  -EXDEV: incompatible. */
static int live_layout(const struct pinfo *p, struct module *m, const struct live_reg *adopt, uint64_t *abs,
                       uint8_t *kind, const struct e64_sym *sym, int nsym, const char *str, char *msg, int cap)
{
    const struct e64_shdr *sh = p->sh;
    int n = 0, nadopt = 0, ncopy = 0;
    if (adopt && adopt->nsecs && adopt->state_version != p->mi->state_version) {
        ksnprintf(msg, (size_t)cap, "the new version keeps its state differently (state version %u -> %u)",
                  adopt->state_version, p->mi->state_version);
        return -EXDEV;
    }
    for (int i = 0; i < p->nsh; i++) {
        if (!(sh[i].flags & SHF_ALLOC) || !sh[i].size || !abs[i]) continue;
        if (sh[i].flags & SHF_WRITE) kind[i] = 1;
        else if (live_named_obj(p, i, sym, nsym, str)) kind[i] = 2;
        if (kind[i]) n++;
    }
    for (int i = 1; i < nsym; i++)
        if (sym[i].shndx == SHN_COMMON) {
            ksnprintf(msg, (size_t)cap, "common symbol %s: build it with -fno-common", str + sym[i].name);
            return -ENOEXEC;
        }
    m->lsec = kcalloc((size_t)n + 1, sizeof *m->lsec);
    m->lcopy = kcalloc((size_t)n + 1, sizeof *m->lcopy);
    if (!m->lsec || !m->lcopy) return -ENOMEM;
    for (int i = 0; i < p->nsh; i++) {
        if (!kind[i]) continue;
        const char *nm = sec_name(p, i);
        const struct lsec *o = 0;
        for (int k = 0; adopt && k < adopt->nsecs && !o; k++)
            if (adopt->secs[k].kind == kind[i] && !strcmp(adopt->secs[k].name, nm)) o = &adopt->secs[k];
        uint64_t al = sh[i].addralign ? sh[i].addralign : 1;
        if (o && (o->size != sh[i].size || (o->addr & (al - 1)))) {
            if (kind[i] == 1) {
                ksnprintf(msg, (size_t)cap, "the new version changes the variable %s (%llu -> %llu bytes)", nm,
                          (unsigned long long)o->size, (unsigned long long)sh[i].size);
                return -EXDEV;
            }
            klog(KLOG_WARN, "module: %s: %s changed size: it gets a new address", m->name, nm);
            o = 0;
        }
        struct lsec *ls = &m->lsec[m->nlsec++];
        if (!(ls->name = kstrdup(nm))) return -ENOMEM;
        ls->size = sh[i].size;
        ls->kind = kind[i];
        if (o) {
            if (kind[i] == 2) {
                m->lcopy[ncopy].from = (const uint8_t *)(uintptr_t)abs[i];   /* the new contents, relocated in place */
                m->lcopy[ncopy].to = o->addr;
                m->lcopy[ncopy].size = o->size;
                ncopy++;
            }
            abs[i] = o->addr;
            kind[i] += 2;
            nadopt++;
        }
        ls->addr = abs[i];
    }
    m->nlcopy = ncopy;
    m->live_reason = nadopt ? (adopt->crashed ? 2 : 1) : 0;
    if (nadopt)
        klog(KLOG_INFO, "module: %s: %d of %d data sections adopted from the running version (%d const objects refreshed)",
             m->name, nadopt, n, ncopy);
    return 0;
}

/* where each allocated section goes in the image (off[], NO_OFF: not loaded); their size, NO_OFF: a bad file */
static uint64_t sec_layout(const struct pinfo *p, uint64_t *off, char *msg, int cap)
{
    uint64_t at = 0;
    for (int i = 0; i < p->nsh; i++) {
        off[i] = NO_OFF;
        if (!(p->sh[i].flags & SHF_ALLOC) || !p->sh[i].size) continue;
        uint64_t al = p->sh[i].addralign ? p->sh[i].addralign : 1;
        if (al > 4096 || (al & (al - 1))) {
            ksnprintf(msg, (size_t)cap, "section %s: alignment %llu", sec_name(p, i), (unsigned long long)al);
            return NO_OFF;
        }
        at = (at + al - 1) & ~(al - 1);
        off[i] = at;
        at += p->sh[i].size;
    }
    return at;
}

static int mod_link(const struct pinfo *p, struct module *m, const struct live_reg *adopt, char *msg, int cap)
{
    int rc = -ENOEXEC, nsh = p->nsh;
    const struct e64_shdr *sh = p->sh, *st = &sh[p->symtab];
    uint64_t *off = kcalloc((size_t)nsh, sizeof *off);
    uint64_t *sval = 0, *comoff = 0, *abs = 0;
    uint8_t *kind = 0;
    if (!off) return -ENOMEM;
    /* 1. layout: every allocated section, then COMMON symbols */
    uint64_t at = sec_layout(p, off, msg, cap);
    if (at == NO_OFF) goto out;
    if (st->entsize != sizeof(struct e64_sym) || st->size % sizeof(struct e64_sym) || st->link >= (uint32_t)nsh ||
        sh[st->link].type != SHT_STRTAB) {
        ksnprintf(msg, (size_t)cap, "bad symbol table");
        goto out;
    }
    int nsym = (int)(st->size / sizeof(struct e64_sym));
    const struct e64_sym *sym = (const struct e64_sym *)(p->b + st->offset);
    const char *str = (const char *)p->b + sh[st->link].offset;
    uint64_t strsz = sh[st->link].size;
    sval = kcalloc((size_t)nsym + 1, sizeof *sval);
    comoff = kcalloc((size_t)nsym + 1, sizeof *comoff);
    if (!sval || !comoff) { rc = -ENOMEM; goto out; }
    for (int i = 1; i < nsym; i++) {
        if (sym[i].name >= strsz || !str_in(str + sym[i].name, strsz - sym[i].name)) {
            ksnprintf(msg, (size_t)cap, "bad symbol name");
            goto out;
        }
        if (sym[i].shndx == SHN_COMMON) {
            uint64_t al = sym[i].value ? sym[i].value : 1;
            if (al > 4096 || (al & (al - 1))) al = 16;
            at = (at + al - 1) & ~(al - 1);
            comoff[i] = at;
            at += sym[i].size;
        }
    }
    m->image_size = (at + 15) & ~15ull;
    if (!m->image_size) m->image_size = 16;
    if (m->image_size > MOD_FILE_MAX) {
        ksnprintf(msg, (size_t)cap, "too big (%llu bytes)", (unsigned long long)m->image_size);
        goto out;
    }
    m->image = dma_alloc(m->image_size, 4096);
    if (!m->image) {
        ksnprintf(msg, (size_t)cap, "no memory for %llu bytes", (unsigned long long)m->image_size);
        rc = -ENOMEM;
        goto out;
    }
    uint64_t base = (uint64_t)(uintptr_t)m->image;
    if (base + m->image_size > MOD_ADDR_LIMIT) {
        ksnprintf(msg, (size_t)cap, "relocation out of range: memory at 0x%llx is above 2 GiB", (unsigned long long)base);
        goto out;
    }
    for (int i = 0; i < nsh; i++)
        if (off[i] != NO_OFF && sh[i].type != SHT_NOBITS)
            memcpy(m->image + off[i], p->b + sh[i].offset, sh[i].size);
    /* each section's address (a live module's adopted ones are elsewhere) */
    abs = kcalloc((size_t)nsh, sizeof *abs);
    kind = kcalloc((size_t)nsh, 1);
    if (!abs || !kind) { rc = -ENOMEM; goto out; }
    for (int i = 0; i < nsh; i++) abs[i] = off[i] == NO_OFF ? 0 : base + off[i];
    if (m->live && (rc = live_layout(p, m, adopt, abs, kind, sym, nsym, str, msg, cap))) goto out;
    rc = -ENOEXEC;
    /* 2. symbols */
    m->coresyms = (p->mi->flags & MOD_F_CORESYMS) != 0;
    int missing = 0, mo = 0;
    for (int i = 1; i < nsym; i++) {
        const struct e64_sym *s = &sym[i];
        const char *nm = str + s->name;
        if (s->shndx == SHN_UNDEF) {
            if (!nm[0]) continue;
            struct module *from;
            const void *a = resolve(nm, m, &from);
            if (!a && (s->info >> 4) != STB_WEAK) {
                if (!missing) mo = ksnprintf(msg, (size_t)cap, "needs");
                if (missing < 4 && mo < cap) mo += ksnprintf(msg + mo, (size_t)(cap - mo), "%s %s", missing ? "," : "", nm);
                missing++;
                continue;
            }
            if (from && add_dep(m, from)) {
                ksnprintf(msg, (size_t)cap, "too many dependencies");
                goto out;
            }
            sval[i] = (uint64_t)(uintptr_t)a;
        } else if (s->shndx == SHN_ABS) {
            sval[i] = s->value;
        } else if (s->shndx == SHN_COMMON) {
            sval[i] = base + comoff[i];
        } else if (s->shndx < SHN_LORESERVE && s->shndx < nsh) {
            sval[i] = off[s->shndx] == NO_OFF ? 0 : abs[s->shndx] + s->value;
        } else {
            ksnprintf(msg, (size_t)cap, "symbol %s in section %u", nm, s->shndx);
            goto out;
        }
    }
    if (missing) {
        if (missing > 4 && mo < cap) mo += ksnprintf(msg + mo, (size_t)(cap - mo), " (+%d more)", missing - 4);
        if (mo < cap)
            ksnprintf(msg + mo, (size_t)(cap - mo), ", which this core does not export yet (a newer core or core patch adds %s)",
                      missing > 1 ? "them" : "it");
        rc = -ENOENT;
        goto out;
    }
    /* 3. relocations */
    for (int i = 0; i < nsh; i++) {
        if (sh[i].type != SHT_RELA) continue;
        uint32_t t = sh[i].info;
        if (t >= (uint32_t)nsh || off[t] == NO_OFF) continue;           /* debug info, notes: not loaded */
        if (kind[t] == 3) continue;                    /* an adopted variable keeps its contents */
        if (sh[i].link != (uint32_t)p->symtab || sh[i].entsize != sizeof(struct e64_rela) ||
            sh[i].size % sizeof(struct e64_rela)) {
            ksnprintf(msg, (size_t)cap, "bad relocation section %s", sec_name(p, i));
            goto out;
        }
        const struct e64_rela *rl = (const struct e64_rela *)(p->b + sh[i].offset);
        uint64_t n = sh[i].size / sizeof *rl;
        for (uint64_t k = 0; k < n; k++) {
            uint32_t type = (uint32_t)rl[k].info, si = (uint32_t)(rl[k].info >> 32);
            uint64_t o = rl[k].offset;
            int w = type == R_X86_64_64 || type == R_X86_64_PC64 ? 8 : 4;
            if (type == R_X86_64_NONE) continue;
            if (si >= (uint32_t)nsym || o > sh[t].size || sh[t].size - o < (uint64_t)w) {
                ksnprintf(msg, (size_t)cap, "relocation %llu in %s out of bounds", (unsigned long long)k, sec_name(p, i));
                goto out;
            }
            uint64_t P = base + off[t] + o, S = sval[si];
            int64_t A = rl[k].addend;
            uint64_t v = S + (uint64_t)A;
            uint8_t *dst = m->image + off[t] + o;
            if (type == R_X86_64_64) {
                memcpy(dst, &v, 8);
            } else if (type == R_X86_64_PC64) {
                v -= P;
                memcpy(dst, &v, 8);
            } else if (type == R_X86_64_PC32 || type == R_X86_64_PLT32 || type == R_X86_64_32S) {
                if (type != R_X86_64_32S) v -= P;
                int64_t sv = (int64_t)v;
                if (sv < -0x80000000ll || sv > 0x7FFFFFFFll) {
                    ksnprintf(msg, (size_t)cap, "relocation out of range (type %u, symbol %s)", type,
                              str + sym[si].name);
                    goto out;
                }
                uint32_t v32 = (uint32_t)v;
                memcpy(dst, &v32, 4);
            } else if (type == R_X86_64_32) {
                if (v > 0xFFFFFFFFull) {
                    ksnprintf(msg, (size_t)cap, "relocation out of range (type 32, symbol %s)", str + sym[si].name);
                    goto out;
                }
                uint32_t v32 = (uint32_t)v;
                memcpy(dst, &v32, 4);
            } else {
                ksnprintf(msg, (size_t)cap, "relocation type %u is not supported", type);
                goto out;
            }
        }
    }
    /* 4. the module's own metadata, exports and function names */
    if (off[p->modinfo] == NO_OFF) {
        ksnprintf(msg, (size_t)cap, ".modinfo is not loaded");
        goto out;
    }
    m->info = (const struct mod_info *)(m->image + off[p->modinfo]);
    {
        const void *fp[6];
        fp[0] = (const void *)(uintptr_t)m->info->init;
        fp[1] = (const void *)(uintptr_t)m->info->exit;
        fp[2] = (const void *)(uintptr_t)m->info->probe;
        fp[3] = (const void *)(uintptr_t)m->info->remove;
        fp[4] = (const void *)(uintptr_t)m->info->save_state;
        fp[5] = (const void *)(uintptr_t)m->info->load_state;
        for (int i = 0; i < 6; i++) {
            uint64_t a = (uint64_t)(uintptr_t)fp[i];
            if (a && (a < base || a >= base + m->image_size)) {
                ksnprintf(msg, (size_t)cap, "an entry point lies outside the module");
                goto out;
            }
        }
    }
    if (p->modexport >= 0 && off[p->modexport] != NO_OFF) {
        m->exports = (const struct kexport *)(m->image + off[p->modexport]);
        m->nexports = (int)(sh[p->modexport].size / sizeof(struct kexport));
        for (int i = 0; i < m->nexports; i++) {
            uint64_t a = (uint64_t)(uintptr_t)m->exports[i].name;
            if (a < base || a >= base + m->image_size ||
                !str_in(m->exports[i].name, (size_t)(base + m->image_size - a))) {
                ksnprintf(msg, (size_t)cap, "bad export table");
                goto out;
            }
        }
    }
    int nf = 0;
    uint64_t names = 0;
    for (int i = 1; i < nsym; i++)
        if ((sym[i].info & 15) == STT_FUNC && sym[i].shndx < nsh && off[sym[i].shndx] != NO_OFF) {
            nf++;
            names += strlen(str + sym[i].name) + 1;
        }
    if (nf) {
        m->syms = kcalloc((size_t)nf, sizeof *m->syms);
        m->symnames = kmalloc((size_t)names);
        if (m->syms && m->symnames) {
            uint32_t no = 0;
            for (int i = 1; i < nsym; i++)
                if ((sym[i].info & 15) == STT_FUNC && sym[i].shndx < nsh && off[sym[i].shndx] != NO_OFF) {
                    struct msym *ms = &m->syms[m->nsyms++];
                    ms->off = (uint32_t)(off[sym[i].shndx] + sym[i].value);
                    ms->size = (uint32_t)sym[i].size;
                    ms->name = no;
                    size_t l = strlen(str + sym[i].name) + 1;
                    memcpy(m->symnames + no, str + sym[i].name, l);
                    no += (uint32_t)l;
                }
        }
    }
    rc = 0;
out:
    kmfree(off);
    kmfree(sval);
    kmfree(comoff);
    kmfree(abs);
    kmfree(kind);
    if (rc && m->image) {
        dma_free(m->image, m->image_size);
        m->image = 0;
    }
    if (rc && rc != -ENOMEM && rc != -ENOENT && rc != -EXDEV) rc = -ENOEXEC;
    return rc;
}

static void mod_free(struct module *m)
{
    struct kept_img *k = m->image && m->live_ran ? kzalloc(sizeof *k) : 0;
    if (k) {
        /* a live module's instance that ran stays in memory: files,
         * hooks and objects may still point at its code and strings, which stay
         * right (the data is shared); its names stay for crash reports */
        struct live_reg *r = live_find(m->name, 0);
        strlcpy(k->name, m->name, sizeof k->name);
        k->image = m->image;
        k->size = m->image_size;
        k->syms = m->syms;
        k->symnames = m->symnames;
        k->nsyms = m->nsyms;
        m->syms = 0;
        m->symnames = 0;
        k->next = kept_imgs;
        kept_imgs = k;
        if (r) {
            r->nkept++;
            r->kept_bytes += m->image_size;
        }
    } else if (m->image && !m->live_ran) {
        dma_free(m->image, m->image_size);
    }
    lsec_free(m->lsec, m->nlsec);
    kmfree(m->lcopy);
    kmfree(m->src);
    kmfree(m->prev);
    kmfree(m->syms);
    kmfree(m->symnames);
    kmfree(m);
}

/* --------------------------------------------------------------- devices */
static int pci_matches(const struct mod_info *mi, const struct pci_dev *d)
{
    for (int i = 0; i < mi->npci; i++) {
        const struct mod_pci_id *x = &mi->pci[i];
        if ((x->vendor == MOD_ANY_ID || x->vendor == d->vendor) &&
            (x->device == MOD_ANY_ID || x->device == d->device) &&
            (x->class_code == MOD_ANY_CLASS || x->class_code == d->class_code) &&
            (x->subclass == MOD_ANY_CLASS || x->subclass == d->subclass))
            return 1;
    }
    return 0;
}

/* Check if any USB device on the bus matches the module's USB ID table.
 * USB device descriptors store VID/PID as little-endian 16-bit values at
 * offsets 8 and 10 in the device descriptor (dd[8..9] and dd[10..11]). */
static int usb_matches(const struct mod_info *mi)
{
    if (!mi->nusb) return 0;
    /* the device list is the usbcore module's (none while it is not loaded) */
    struct usb_dev *const *devs = (struct usb_dev *const *)mod_symbol("usb_devs");
    for (struct usb_dev *d = devs ? *devs : 0; d; d = d->next) {
        if (d->gone || !d->dd[0]) continue;
        uint16_t vid = get_le16(d->dd + 8), pid = get_le16(d->dd + 10);
        for (int i = 0; i < mi->nusb; i++) {
            const struct mod_usb_id *x = &mi->usb[i];
            if ((x->vendor == MOD_ANY_ID || x->vendor == vid) &&
                (x->product == MOD_ANY_ID || x->product == pid))
                return 1;
        }
    }
    return 0;
}

static struct module *dev_owner(const struct pci_dev *d)
{
    for (struct module *m = mods; m; m = m->next)
        for (int i = 0; i < m->ndev; i++) if (m->dev[i] == d) return m;
    return 0;
}

static void bus_master_off(const struct pci_dev *d)
{
    pci_write16(d, 4, (uint16_t)(pci_read16(d, 4) & ~0x4u));
}

static int probe_dev(struct module *m, const struct pci_dev *d)
{
    if (!m->info->probe || m->ndev >= MOD_MAX_DEV || m->state == M_DEAD || dev_owner(d)) return 0;
    int r = (int)mod_call(m, (const void *)(uintptr_t)m->info->probe, (long)(uintptr_t)m, (long)(uintptr_t)d, 0, 0);
    if (r != 0) return 0;                                    /* 0 = bound */
    m->dev[m->ndev++] = d;
    klog(KLOG_INFO, "module: %s bound %02x:%02x.%x %04x:%04x", m->name, d->bus, d->dev, d->fn, d->vendor, d->device);
    return 1;
}

static void probe_all(struct module *m, const struct pci_dev *const *first, int nfirst)
{
    for (int i = 0; i < nfirst; i++) probe_dev(m, first[i]);
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        if (pci_matches(m->info, d)) probe_dev(m, d);
    }
}

static int wanted(const struct mod_info *mi)
{
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        if (pci_matches(mi, d) && !dev_owner(d)) return 1;
    }
    if (usb_matches(mi)) return 1;
    return 0;
}

/* Forward declaration for listed() used in mod_check_usb_intf and autoload */
static int listed(const char *list, const char *name);
/* blacklisted, or not one a safe start or Recovery needs */
static int left_out(const char *deny, const char *name) { return listed(deny, name) || !recovery_module_ok(name); }

/* ------------------------------------------------------- each core's own module set
 * A core loads modules built for it.  KABI_HASH names the folder, but two
 * cores with the same ABI hash can still differ (new exports, changed
 * structures the modules share), and on an installed drive the slot with
 * the older core is the fallback for a new core's try (bootslot.h): it must
 * not load the newer core's modules.  So:
 *  - the core's id: FNV-1a 64 of its code and constants ([__kernel_start,
 *    __core_ro_end), header bytes 8..11 as zero: those hold the image's end,
 *    which a new boot module moves), taken before anything is live-patched;
 *    /proc/modset says it ("core <id>", "abi <KABI>", "dir <folder>");
 *  - MOD_DIR KABI_HASH "/core.id" names the core the installed modules are
 *    for (absent on older drives: the running core's);
 *  - before an update with a new core writes any module, the updater
 *    (pkg.c keep_core_modules) copies the running core's set to MOD_DIR
 *    "core-<id>/" with the installed release's signed manifest, and writes
 *    "next" into core.id;
 *    ("live <id>" once the new core's code went into core <id> as
 *    a live patch: that core loads the installed modules from then on);
 *  - mod_set_dir: when core.id names another core and "core-<my id>" exists,
 *    this core loads from there (the running core after such an update, and
 *    the fallback core after a failed try); else from MOD_DIR KABI_HASH.  A
 *    kept module is trusted by its set's signed manifest (trusted());
 *  - a core that starts with no kept set of its own takes the installed
 *    modules (core.id := its id); when a try confirms itself, every kept set
 *    goes (mod_sets_confirmed); after the fallback's rollback the updater
 *    hands the installed modules back to the running core (pkg.c). */
#define MOD_KEPT     MOD_DIR "core-"
#define MOD_MARK     MOD_DIR KABI_HASH "/core.id"
extern const char __core_ro_end[];
static char core_id[17];
static char set_dir[64];
static uint64_t set_at;

const char *mod_core_id(void)
{
    if (!core_id[0]) {
        extern const uint8_t __kernel_start[];
        const uint8_t *p = __kernel_start;
        size_t n = (size_t)((const uint8_t *)__core_ro_end - p);
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < n; i++) {
            h ^= i >= 8 && i < 12 ? 0 : p[i];
            h *= 0x100000001b3ull;
        }
        ksnprintf(core_id, sizeof core_id, "%016llx", (unsigned long long)h);
    }
    return core_id;
}

/* MOD_MARK's first word into out (17 bytes): 1 read, 0 none */
static int set_mark(char *out)
{
    void *d = 0;
    size_t n = 0;
    out[0] = 0;
    if (vfs_read_all(MOD_MARK, &d, &n, 64) || !d) return 0;
    size_t k = 0;
    while (k < n && k < 16 && ((char *)d)[k] > ' ') { out[k] = ((char *)d)[k]; k++; }
    out[k] = 0;
    kmfree(d);
    return k > 0;
}

static int kept_exists(void)
{
    char kd[64];
    struct vfs_stat st;
    ksnprintf(kd, sizeof kd, MOD_KEPT "%s", mod_core_id());
    return !vfs_stat(kd, &st) && S_ISDIR(st.mode);
}

/* "live <id>": the updater brought the next core's code into this core as a live patch, so the installed
 * modules are right for it too, for as long as the patch is in (after a start without it: the kept ones again) */
static int set_live(void)
{
    char want[32];
    void *d = 0;
    size_t n = 0, l = (size_t)ksnprintf(want, sizeof want, "live %s\n", mod_core_id());
    if (!livepatch_count() || vfs_read_all(MOD_MARK, &d, &n, 64) || !d) return 0;
    int r = n == l && !memcmp(d, want, l);
    kmfree(d);
    return r;
}

/* the folder this core's modules load from (looked at again after 1 s) */
const char *mod_set_dir(void)
{
    uint64_t now = clock_ms();
    if (set_dir[0] && now - set_at < 1000) return set_dir;
    set_at = now;
    char mark[17], d[64];
    strlcpy(d, MOD_DIR KABI_HASH, sizeof d);
    if (set_mark(mark) && strcmp(mark, mod_core_id()) && !set_live() && kept_exists())
        ksnprintf(d, sizeof d, MOD_KEPT "%s", mod_core_id());
    if (strcmp(d, set_dir)) {
        if (strcmp(d, MOD_DIR KABI_HASH))
            klog(KLOG_NOTICE, "module: this core (%s) loads its own kept modules from %s (the installed ones are for "
                 "core %s)", mod_core_id(), d, mark);
        else if (set_dir[0])
            klog(KLOG_NOTICE, "module: this core (%s) loads the installed modules again (" MOD_DIR KABI_HASH ")",
                 mod_core_id());
        strlcpy(set_dir, d, sizeof set_dir);
    }
    return set_dir;
}
static int set_kept(void) { return strncmp(mod_set_dir(), MOD_KEPT, sizeof MOD_KEPT - 1) == 0; }

static void set_mark_write(const char *id, const char *why)
{
    char mark[17], line[24];
    if (vfs_root_kind() == VFS_ROOT_MEDIA) return;             /* boot media: one core, its own modules */
    if (set_mark(mark) && !strcmp(mark, id)) return;
    struct vfs_stat st;
    if (vfs_stat(MOD_DIR KABI_HASH, &st)) return;
    ksnprintf(line, sizeof line, "%s\n", id);
    int r = vfs_write_all(MOD_MARK, line, strlen(line));
    klog(r ? KLOG_WARN : KLOG_INFO, "module: the installed modules are core %s's (%s)%s%s", id, why,
         r ? ": cannot write " MOD_MARK ": " : "", r ? kstrerror(r) : "");
    set_at = 0;
}

/* module_init: a core with no kept set of its own takes the installed set */
static void set_boot(void)
{
    char mark[17];
    int have = set_mark(mark);
    if (have && strcmp(mark, mod_core_id()) && kept_exists()) return;   /* mod_set_dir says so when it is used */
    if (!have || strcmp(mark, mod_core_id())) set_mark_write(mod_core_id(), have ? "a new core" : "first start");
}

/* bootslot.c: this core's try confirmed itself: no older core falls back any more */
void mod_sets_confirmed(void)
{
    vfs_file *dir = vfs_open(MOD_DIR, O_RDONLY | O_DIRECTORY, 0, 0);
    struct vfs_dirent de;
    char names[4][24];
    int n = 0;
    while (dir && n < 4 && vfs_readdir(dir, &de) == 1)
        if (!strncmp(de.name, "core-", 5) && strlen(de.name) < sizeof names[0]) strlcpy(names[n++], de.name, sizeof names[0]);
    if (dir) vfs_close(dir);
    for (int i = 0; i < n; i++) {
        char d[64], f[200];
        ksnprintf(d, sizeof d, MOD_DIR "%s", names[i]);
        int nf = 0;
        /* taking a file out while reading the folder makes the read skip others (the
         * test laptop kept 4 of 9): read it again until a pass takes nothing out */
        for (int got = 1; got; ) {
            vfs_file *k = vfs_open(d, O_RDONLY | O_DIRECTORY, 0, 0);
            got = 0;
            while (k && vfs_readdir(k, &de) == 1) {
                if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
                ksnprintf(f, sizeof f, "%s/%s", d, de.name);
                if (!vfs_unlink(f)) got++;
            }
            if (k) vfs_close(k);
            nf += got;
        }
        int r = vfs_rmdir(d);
        klog(KLOG_NOTICE, "module: the kept modules of the older core (%s, %d files) go: this core confirmed itself%s%s",
             names[i] + 5, nf, r ? "; the folder stays: " : "", r ? kstrerror(r) : "");
    }
    set_mark_write(mod_core_id(), "confirmed");
}

/* Forward declaration for load_buf() used in mod_check_usb_intf */
static int load_buf(const uint8_t *b, size_t len, const char *path, int depth, struct module **out,
                    char *msg, int cap);

/* Forward declaration for read_file() used in mod_check_usb_intf */
static int read_file(const char *path, void **data, size_t *len, char *msg, int cap);

/* Forward declaration for mod_teardown() used in mod_check_usb_intf */
static void mod_teardown(struct module *m, int handover, struct mres **keep);

/* usbcore calls it for a device no driver took: load the add-on whose table has it (the autoload at start
 * runs before the USB devices are known).
 * with the classes of the device's interfaces no driver took, a table entry
 * with a class_code (not MOD_ANY_CLASS) matches only an interface of that class (and subclass) */
void mod_check_usb_intf(uint16_t vid, uint16_t pid, const uint8_t *cls, int ncls)
{
    const char *off = kcmdline_get("modules");
    if (off && !strcmp(off, "off")) return;
    const char *deny = kcmdline_get("modules.blacklist");
    if (!deny) deny = kcmdline_get("modules.deny");
    const char *sd = recovery_kept_dir();
    if (!sd) sd = mod_set_dir();
    vfs_file *dir = vfs_open(sd, O_RDONLY | O_DIRECTORY, 0, 0);
    if (!dir) return;
    struct vfs_dirent de;
    while (vfs_readdir(dir, &de) == 1) {
        size_t l = strlen(de.name);
        if (l < 4 || strcmp(de.name + l - 3, ".ko")) continue;
        char path[200];
        ksnprintf(path, sizeof path, "%s/%s", sd, de.name);
        void *b;
        size_t len;
        char msg[160];
        struct pinfo pi;
        if (read_file(path, &b, &len, msg, sizeof msg)) continue;
        if (elf_parse(b, len, &pi, msg, sizeof msg) || !abi_ok(pi.mi, msg, sizeof msg)) {
            kmfree(b);
            continue;
        }
        const struct mod_info *mi = pi.mi;
        if (mod_find(mi->name) || left_out(deny, mi->name)) { kmfree(b); continue; }
        /* does this module's USB table match the device? */
        int match = 0;
        for (int i = 0; i < mi->nusb; i++) {
            const struct mod_usb_id *x = &mi->usb[i];
            if ((x->vendor == MOD_ANY_ID || x->vendor == vid) &&
                (x->product == MOD_ANY_ID || x->product == pid)) {
                int cm = x->class_code == MOD_ANY_CLASS || !cls;
                for (int k = 0; !cm && k < ncls; k++) cm = cls[k] == x->class_code;
                if (cm) match = 1;
            }
        }
        if (!match) { kmfree(b); continue; }
        /* load it (load_buf copies what it needs; b stays alive until after) */
        struct module *m = 0;
        if (load_buf(b, len, path, 0, &m, msg, sizeof msg)) {
            klog(KLOG_WARN, "module: FAILED %s: %s", path, msg);
            kmfree(b);
            continue;
        }
        kmfree(b);
        if (!m->ndev && m->info->probe) {
            klog(KLOG_INFO, "module: %s found no device it drives; unloaded", m->name);
            mod_teardown(m, 0, 0);
        } else {
            klog(KLOG_INFO, "module: loaded %s for USB %04x:%04x", m->name, vid, pid);
        }
        break;   /* one module per USB device */
    }
    vfs_close(dir);
}

/* ------------------------------------------------------------ lifecycle */
static void list_add(struct module *m)
{
    struct module **pp = &mods;
    while (*pp) pp = &(*pp)->next;
    m->next = 0;
    *pp = m;
}

static void list_del(struct module *m)
{
    for (struct module **pp = &mods; *pp; pp = &(*pp)->next)
        if (*pp == m) { *pp = m->next; return; }
}

/* init, load_state, probe.  On failure the caller tears m down. */
static int mod_start(struct module *m, const void *state, long slen, uint32_t sver,
                     const struct pci_dev *const *olddev, int nold, int *kept, char *msg, int cap)
{
    const struct mod_info *mi = m->info;
    *kept = 0;
    m->state = M_LOADING;
    if (mi->init) {
        int r = (int)mod_call(m, (const void *)(uintptr_t)mi->init, (long)(uintptr_t)m, 0, 0, 0);
        if (r < 0) {
            ksnprintf(msg, (size_t)cap, "init failed: %s", r == -EFAULT ? "it crashed" : kstrerror((int)r));
            return (int)r;
        }
    }
    if (state && mi->load_state) {
        int r = (int)mod_call(m, (const void *)(uintptr_t)mi->load_state, (long)(uintptr_t)m, (long)(uintptr_t)state,
                          slen, (long)sver);
        *kept = r == 0;
        if (r && r != -EFAULT)
            klog(KLOG_WARN, "module: %s did not take the saved state (version %u): %s; starting cold", m->name,
                 sver, kstrerror((int)r));
    }
    struct mres *keep = 0;
    if (*kept) {
        for (struct mres *r = m->res; r; r = r->next) r->inherited = 0;
    } else {
        for (int i = 0; i < nold; i++) bus_master_off(olddev[i]);   /* the old DMA must stop first */
        res_free(m->res, 1, &keep);
        m->res = keep;
    }
    if (m->state == M_DEAD) {
        ksnprintf(msg, (size_t)cap, "it crashed while starting");
        return -EFAULT;
    }
    m->state = M_LIVE;
    probe_all(m, olddev, nold);
    if (m->state == M_DEAD) {
        ksnprintf(msg, (size_t)cap, "it crashed while binding its devices");
        return -EFAULT;
    }
    return 0;
}

/* Take m down: remove, exit (unless it crashed), the subsystems' hooks,
 * bus mastering off (unless handover), drop its dependencies, its
 * resources (into *keep on a handover), its memory. */
static void mod_teardown(struct module *m, int handover, struct mres **keep)
{
    const struct mod_info *mi = m->info;
    int crashed = m->state == M_DEAD;
    if (!crashed && mi) {
        for (int i = m->ndev - 1; i >= 0; i--)
            if (mi->remove)
                mod_call(m, (const void *)(uintptr_t)mi->remove, (long)(uintptr_t)m, (long)(uintptr_t)m->dev[i],
                         handover, 0);
        if (mi->exit) mod_call(m, (const void *)(uintptr_t)mi->exit, (long)(uintptr_t)m, handover, 0, 0);
    }
    if (m->state == M_DEAD && !crashed) handover = 0;      /* it crashed on its way out */
    /* a provider module (usbcore) registers a gone hook too: it goes with its code */
    for (int i = 0; i < ngone;) {
        if (mod_of_addr((uintptr_t)gone_hooks[i]) == m) {
            for (int j = i; j < ngone - 1; j++) gone_hooks[j] = gone_hooks[j + 1];
            ngone--;
        } else i++;
    }
    for (int i = 0; i < ngone; i++) gone_hooks[i](m, handover);
    if (!handover)
        for (int i = 0; i < m->ndev; i++) bus_master_off(m->dev[i]);
    for (int i = 0; i < m->ndeps; i++) m->deps[i]->dependents--;
    m->ndeps = 0;
    if (keep && handover) {
        for (struct mres *r = m->res; r; r = r->next) r->inherited = 1;
        *keep = m->res;
    } else {
        if (keep) *keep = 0;
        res_free(m->res, 0, 0);
    }
    m->res = 0;
    list_del(m);
    livepatch_module_gone(m);
    mod_free(m);
}

/* the module's own "busy" hook: nonzero = not now, msg says why */
static int hook_busy(struct module *m, int reload, char *msg, int cap)
{
    if (m->info && (m->info->flags & MOD_F_STAYS)) {         /* bootmods.h */
        ksnprintf(msg, (size_t)cap, "it is part of the core's image: a new version takes over at the next start");
        return -EBUSY;
    }
    const void *h = m->state == M_LIVE ? mod_hook(m, "busy") : 0;
    if (!h) return 0;
    msg[0] = 0;
    int rc = (int)mod_call(m, h, (long)(uintptr_t)m, reload, (long)(uintptr_t)msg, cap);
    if (rc && !msg[0]) ksnprintf(msg, (size_t)cap, "busy (it says so)");
    return rc ? -EBUSY : 0;
}

static int busy_why(struct module *m, char *msg, int cap)
{
    if (hook_busy(m, 0, msg, cap)) return -EBUSY;
    if (m->dependents) {
        int o = ksnprintf(msg, (size_t)cap, "in use by");
        for (struct module *x = mods; x; x = x->next)
            for (int i = 0; i < x->ndeps; i++)
                if (x->deps[i] == m && o < cap) o += ksnprintf(msg + o, (size_t)(cap - o), " %s", x->name);
        return -EBUSY;
    }
    if (m->users) {
        ksnprintf(msg, (size_t)cap, "in use (%d users%s)", m->users,
                  (m->info->flags & MOD_F_RELOAD_IDLE) ? ": open files" : "");
        return -EBUSY;
    }
    if (m->inside || m->ntasks) {
        ksnprintf(msg, (size_t)cap, "busy: %d tasks inside it, %d of its own", m->inside, m->ntasks);
        return -EBUSY;
    }
    if (live_busy(m, msg, cap) > 0) return -EBUSY;      /* e.g. Linux programs running */
    return 0;
}

static int op_begin(char *msg, int cap)
{
    if (mod_busy) {
        if (task_in_main()) {
            ksnprintf(msg, (size_t)cap, "another module operation is running");
            return -EBUSY;
        }
        uint64_t t0 = clock_ms();
        while (mod_busy && clock_ms() - t0 < 10000) task_sleep_ms(10);
        if (mod_busy) {
            ksnprintf(msg, (size_t)cap, "another module operation is running");
            return -EBUSY;
        }
    }
    mod_busy = 1;
    return 0;
}
static void op_end(void) { mod_busy = 0; }

/* ---- what the live patcher needs of a loaded module (livepatch.h) */
int mod_op_begin(struct module *who, char *msg, int cap)
{
    int rc = op_begin(msg, cap);
    if (!rc) op_owner = who;
    return rc;
}
void mod_op_end(void)
{
    op_owner = 0;
    op_end();
}
int mod_patch_info(struct module *m, struct mod_patch_info *i)
{
    if (!m || m->state != M_LIVE || !m->src) return -ENODEV;
    *i = (struct mod_patch_info){ m->src, m->srclen, (uint64_t)(uintptr_t)m->image, (uint64_t)(uintptr_t)m->image + m->image_size,
                                  m->instance, m->live };
    return 0;
}
const void *mod_patch_import(struct module *m, const char *name)
{
    struct module *from;
    const void *a = resolve(name, m, &from);
    for (int i = 0; from && i < m->ndeps; i++) if (m->deps[i] == from) return a;
    return from ? 0 : a;
}
uint64_t mod_sec_layout(const uint8_t *file, size_t len, uint64_t *off, int nsh)
{
    struct pinfo p;
    char msg[80];
    if (elf_parse(file, len, &p, msg, sizeof msg) || p.nsh != nsh) return 0;
    uint64_t n = sec_layout(&p, off, msg, sizeof msg);
    return n == NO_OFF ? 0 : n;
}

/* a core swap's last step before its jump.  Every module's
 * devices stop as an unload stops them (remove with handover 0: the DMA
 * halted, the sound controller in reset, a GPU's display back on the VBE
 * framebuffer with its engines halted); nothing is freed, since the old core's
 * memory is the new core's free memory.  coreswap.c turns bus mastering off
 * after.  The module lock stays taken: the old core runs no module operation
 * again.  Returns the devices stopped, or -EBUSY (then only bus mastering
 * goes off, as before).  (On the test laptop, bus mastering off alone left the AMD
 * HD audio controller's DMA stuck in the new core: CORB/RIRB silent, its
 * stream not moving.) */
int mod_quiesce_all(void)
{
    char msg[80];
    int n = 0;
    if (op_begin(msg, sizeof msg)) return -EBUSY;
    for (struct module *m = mods; m; m = m->next) {
        const struct mod_info *mi = m->info;
        if (m->state == M_DEAD || !mi || !mi->remove) continue;
        for (int i = m->ndev - 1; i >= 0; i--, n++)
            mod_call(m, (const void *)(uintptr_t)mi->remove, (long)(uintptr_t)m, (long)(uintptr_t)m->dev[i], 0, 0);
    }
    return n;
}

static int read_file(const char *path, void **data, size_t *len, char *msg, int cap)
{
    int rc = vfs_read_all(path, data, len, MOD_FILE_MAX);
    if (rc < 0) ksnprintf(msg, (size_t)cap, "%s: %s", path, kstrerror(rc));
    return rc < 0 ? rc : 0;
}

/* the path of module `name`: its own file in this core's directory, else
 * the .ko there whose .modinfo carries that name */
static int find_file(const char *name, char *path, int pcap)
{
    struct vfs_stat st;
    const char *sd = mod_set_dir(), *kd = recovery_kept_dir();
    if (kd) {                                               /* Recovery takes the kept one first */
        ksnprintf(path, (size_t)pcap, "%s/%s.ko", kd, name);
        if (!vfs_stat(path, &st)) return 0;
    }
    ksnprintf(path, (size_t)pcap, "%s/%s.ko", sd, name);
    if (!vfs_stat(path, &st)) return 0;
    int err;
    vfs_file *dir = vfs_open(sd, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!dir) return -ENOENT;
    struct vfs_dirent de;
    int found = -ENOENT;
    while (found && vfs_readdir(dir, &de) == 1) {
        size_t l = strlen(de.name);
        if (l < 4 || strcmp(de.name + l - 3, ".ko")) continue;
        char p2[200], m2[8];
        void *b;
        size_t len;
        struct pinfo pi;
        ksnprintf(p2, sizeof p2, "%s/%s", sd, de.name);
        if (vfs_read_all(p2, &b, &len, MOD_FILE_MAX) < 0) continue;
        if (!elf_parse(b, len, &pi, m2, sizeof m2) && !strcmp(pi.mi->name, name)) {
            strlcpy(path, p2, (size_t)pcap);
            found = 0;
        }
        kmfree(b);
    }
    vfs_close(dir);
    return found;
}

/* set while mod_boot_init loads the core's own boot modules */
static int boot_loading;

/* trust: 1 when the file may load */
static int trusted(const char *path, const void *b, size_t len, char *msg, int cap)
{
    if (boot_loading && !strncmp(path, "boot:", 5)) return 1;   /* part of the core's image, trusted as the core is */
    if (!strncmp(path, MOD_KEPT, sizeof MOD_KEPT - 1) || recovery_kept_path(path)) {       /* a kept set: its own signed manifest */
        const char *base = strrchr(path, '/');
        char dir[64], canon[200], why[160];
        size_t dl = (size_t)(base - path);
        if (dl >= sizeof dir) dl = sizeof dir - 1;
        memcpy(dir, path, dl);
        dir[dl] = 0;
        ksnprintf(canon, sizeof canon, MOD_DIR KABI_HASH "%s", base);
        why[0] = 0;
        if (kcmdline_int("module.unsigned", 0) || upd_module_trusted_kept(dir, canon, b, len, why, sizeof why) == 1) return 1;
        ksnprintf(msg, (size_t)cap, "not trusted: %s", why);
        return 0;
    }
    if (kcmdline_int("module.unsigned", 0)) return 1;
    char why[120];
    if (upd_module_trusted(path, b, len, why, sizeof why) == 1) return 1;
    ksnprintf(msg, (size_t)cap, "not trusted: %s", why);
    return 0;
}

/* Parse, check and link the bytes of one module into a new (unlisted)
 * instance that keeps a copy of the bytes. */
static int link_new(const uint8_t *b, size_t len, const char *path, const char *want, struct module **out,
                    char *msg, int cap)
{
    struct pinfo pi;
    *out = 0;
    int rc = elf_parse(b, len, &pi, msg, cap);
    if (rc) return rc;
    if (!abi_ok(pi.mi, msg, cap)) return -ENOEXEC;
    if (want && strcmp(pi.mi->name, want)) {
        ksnprintf(msg, (size_t)cap, "%s holds module %s, not %s", path, pi.mi->name, want);
        return -EINVAL;
    }
    struct module *m = kzalloc(sizeof *m);
    if (!m) return -ENOMEM;
    strlcpy(m->name, pi.mi->name, sizeof m->name);
    strlcpy(m->path, path, sizeof m->path);
    /* a live module links against the running version's data */
    m->live = (pi.mi->flags & MOD_F_LIVE) != 0;
    struct live_reg *lr = m->live ? live_find(m->name, 0) : 0;
    rc = mod_link(&pi, m, lr && lr->nsecs ? lr : 0, msg, cap);
    if (rc == -EXDEV) {
        char bm[96];
        if (lr && lr->ops && lr->ops->busy && lr->ops->busy(bm, sizeof bm) > 0) {
            mod_free(m);
            return rc;                                  /* the caller waits until it is idle */
        }
        klog(KLOG_INFO, "module: %s: %s; nothing uses it, so it starts with fresh data", m->name, msg);
        lsec_free(m->lsec, m->nlsec);
        kmfree(m->lcopy);
        m->lsec = 0;
        m->lcopy = 0;
        m->nlsec = m->nlcopy = 0;
        rc = mod_link(&pi, m, 0, msg, cap);
    }
    if (!rc && !(m->src = kmalloc(len))) rc = -ENOMEM;
    if (rc) {
        mod_free(m);
        return rc;
    }
    memcpy(m->src, b, len);
    m->srclen = len;
    *out = m;
    return 0;
}

/* list a linked instance and start it (cold, or with a state and the
 * previous instance's resources); torn down on failure */
/* a live instance about to start: its const objects go into
 * their adopted places, and its sections become what the next version adopts */
static void live_commit(struct module *m)
{
    for (int i = 0; i < m->nlcopy; i++) {
        const struct lcopy *c = &m->lcopy[i];
        uint64_t n = c->size, o = 0;
        if (!(c->to & 7) && !((uintptr_t)c->from & 7))
            for (; n - o >= 8; o += 8)
                __atomic_store_n((uint64_t *)(uintptr_t)(c->to + o), *(const uint64_t *)(c->from + o), __ATOMIC_RELEASE);
        if (o < n) memcpy((void *)(uintptr_t)(c->to + o), c->from + o, (size_t)(n - o));
    }
    struct live_reg *r = live_find(m->name, 1);
    if (!r) return;
    struct lsec *s = kcalloc((size_t)m->nlsec + 1, sizeof *s);
    if (!s) return;
    for (int i = 0; i < m->nlsec; i++) {
        s[i] = m->lsec[i];
        s[i].name = kstrdup(m->lsec[i].name);
    }
    lsec_free(r->secs, r->nsecs);
    r->secs = s;
    r->nsecs = m->nlsec;
    r->state_version = m->info->state_version;
    m->live_ran = 1;
}

static int start_new(struct module *m, const void *st, long slen, uint32_t sver, struct mres *inh,
                     const struct pci_dev *const *old, int nold, int *kept, char *msg, int cap)
{
    if (m->live) live_commit(m);
    m->res = inh;
    m->instance = next_instance(m->name);
    m->loaded_ms = clock_ms();
    list_add(m);
    for (int i = 0; i < m->ndeps; i++) m->deps[i]->dependents++;
    int rc = mod_start(m, st, slen, sver, old, nold, kept, msg, cap);
    if (m->live) {
        struct live_reg *r = live_find(m->name, 0);
        if (r) r->crashed = 0;
        if (r && rc && !m->live_reason) {         /* it started with data of its own and did not get through its */
            lsec_free(r->secs, r->nsecs);         /* init: nothing in them is set up, the next version begins with its own */
            r->secs = 0;
            r->nsecs = 0;
        }
    }
    if (!rc && nold && m->ndev < nold) {
        ksnprintf(msg, (size_t)cap, "it bound %d of the %d devices the previous instance drove", m->ndev, nold);
        rc = -ENODEV;
    }
    return rc;
}

static void log_load(const struct module *m)
{
    klog(KLOG_INFO, "module: load %s %s abi %s at %p size %llu (%d devices)", m->name, m->info->version,
         m->info->abi, (void *)m->image, (unsigned long long)m->image_size, m->ndev);
}

static int load_buf(const uint8_t *b, size_t len, const char *path, int depth, struct module **out,
                    char *msg, int cap);

static int load_file(const char *name, int depth, struct module **out, char *msg, int cap)
{
    char path[200];
    void *b;
    size_t len;
    if (strchr(name, '/')) strlcpy(path, name, sizeof path);
    else if (find_file(name, path, sizeof path)) {
        ksnprintf(msg, (size_t)cap, "no module %s in %s", name, mod_set_dir());
        return -ENOENT;
    }
    int rc = read_file(path, &b, &len, msg, cap);
    if (rc) return rc;
    rc = load_buf(b, len, path, depth, out, msg, cap);
    kmfree(b);
    return rc;
}

/* an add-on whose installed file does not load (an update that was cut off between the files and their
 * signed list, a damaged file, a version that does not start) comes from the copies Recovery keeps of the last good
 * start; in Recovery, which took the kept one first (find_file), from the installed file. */
static void other_note(const char *name, const char *path)
{
    klog(KLOG_WARN, "module: %s: loaded from %s instead", name, path);
    if (recovery_kept_path(path)) recovery_keep_not(name);
}
static int load_name(const char *name, int depth, struct module **out, char *msg, int cap)
{
    int rc = load_file(name, depth, out, msg, cap);
    if (!rc || rc == -EEXIST || strchr(name, '/')) return rc;
    char p[200], m2[160];
    ksnprintf(p, sizeof p, "%s/%s.ko", recovery_kept_dir() ? mod_set_dir() : recovery_kept_files(), name);
    if (p[0] != '/' || load_file(p, depth, out, m2, sizeof m2)) return rc;
    klog(KLOG_ERR, "module: FAILED %s: %s", name, msg);
    other_note(name, p);
    return 0;
}

static int load_buf(const uint8_t *b, size_t len, const char *path, int depth, struct module **out,
                    char *msg, int cap)
{
    struct pinfo pi;
    int rc = elf_parse(b, len, &pi, msg, cap);
    if (rc) return rc;
    if (!abi_ok(pi.mi, msg, cap)) return -ENOEXEC;
    if (mod_find(pi.mi->name)) {
        ksnprintf(msg, (size_t)cap, "%s is already loaded", pi.mi->name);
        return -EEXIST;
    }
    if (!trusted(path, b, len, msg, cap)) return -EPERM;
    /* dependencies first */
    {
        char deps[64], *s = deps;
        strlcpy(deps, pi.mi->depends, sizeof deps);
        while (*s) {
            while (*s == ' ') s++;
            char *e = s;
            while (*e && *e != ' ') e++;
            char c = *e;
            *e = 0;
            if (*s && !mod_find(s)) {
                if (depth >= 4) {
                    ksnprintf(msg, (size_t)cap, "dependencies nest too deep at %s", s);
                    return -ELOOP;
                }
                char m2[120];
                rc = load_name(s, depth + 1, 0, m2, sizeof m2);
                if (rc) {
                    ksnprintf(msg, (size_t)cap, "needs %s: %s", s, m2);
                    return rc;
                }
            }
            *e = c;
            s = e;
        }
    }
    struct module *m;
    rc = link_new(b, len, path, 0, &m, msg, cap);
    if (rc) return rc;
    int kept;
    rc = start_new(m, 0, 0, 0, 0, 0, 0, &kept, msg, cap);
    if (rc) {
        mod_teardown(m, 0, 0);
        return rc;
    }
    n_loads++;
    log_load(m);
    if (out) *out = m;
    return 0;
}

/* ------------------------------------------------ boot modules
 * The core's boot image ends in an archive of modules (bootmods.h): drivers
 * needed before the root can be read (the disks, XFS).  Loaded with the core's
 * trust; their path is "boot:<name>".  modules.blacklist applies; modules=off
 * does not (the root needs them).
 * a driver with its own moment in the start is loaded there, by
 * name; mod_boot_init, before vfs_init, takes the rest. */
static uint32_t boot_tried;         /* by entry: loaded, or failed once and not tried again */
static int boot_loaded;

/* the archive, or 0 entries (said once) */
static int boot_entries(void)
{
    static int said;
    int n = bundle_count();
    if (n < 0 && !said) {
        said = 1;
        if (n == -ENOENT) klog(KLOG_WARN, "module: this core's image carries no boot modules");
        else klog(KLOG_ERR, "module: the boot image's module list is damaged; none loaded");
    }
    return n < 0 ? 0 : n;
}

static int boot_entry_load(int i)
{
    char name[BOOTMODS_NAME], path[40], msg[160];
    uint32_t len = 0;
    if (boot_tried >> i & 1) return 0;
    boot_tried |= 1u << i;
    const void *p = bundle_entry((uint32_t)i, name, &len);
    if (!strcmp(name, BOOTMODS_KSYMS)) return 0;
    const char *deny = kcmdline_get("modules.blacklist");
    if (!deny) deny = kcmdline_get("modules.deny");
    if (listed(deny, name)) {
        klog(KLOG_INFO, "module: %s not loaded (modules.blacklist)", name);
        return -EPERM;
    }
    int rc = -EIO;
    strlcpy(msg, "outside the boot image", sizeof msg);
    ksnprintf(path, sizeof path, "boot:%s", name);
    boot_loading = 1;
    if (p) rc = load_buf(p, len, path, 0, 0, msg, sizeof msg);
    boot_loading = 0;
    if (rc) klog(KLOG_ERR, "module: FAILED boot module %s: %s", name, msg);
    else boot_loaded++;
    return rc;
}

int mod_boot_load(const char *name)
{
    mod_core_id();              /* the code as loaded, before anything patches it */
    int i = boot_entries() ? bundle_find(name) : -1;
    if (i < 0) {
        klog(KLOG_ERR, "module: FAILED boot module %s: not in the core's image", name);
        return -ENOENT;
    }
    return boot_entry_load(i);
}

int mod_boot_init(void)
{
    mod_core_id();
    uint64_t t0 = clock_ms();
    int n = boot_entries();
    for (int i = 0; i < n; i++) boot_entry_load(i);
    klog(KLOG_INFO, "module: %d boot modules from the core's image (the last ones in %u ms)", boot_loaded,
         (unsigned)(clock_ms() - t0));
    return boot_loaded;
}

int mod_load(const char *arg, struct module **out, char *msg, int cap)
{
    int rc = op_begin(msg, cap);
    if (rc) return rc;
    rc = load_name(arg, 0, out, msg, cap);
    op_end();
    if (rc) klog(KLOG_WARN, "module: FAILED %s: %s", arg, msg);
    return rc;
}

int mod_unload(const char *name, char *msg, int cap)
{
    int rc = op_begin(msg, cap);
    if (rc) return rc;
    struct module *m = mod_find(name);
    if (!m) {
        ksnprintf(msg, (size_t)cap, "%s is not loaded", name);
        rc = -ENOENT;
    } else if (!(rc = busy_why(m, msg, cap))) {
        mod_teardown(m, 0, 0);
        n_unloads++;
        klog(KLOG_INFO, "module: unload %s", name);
    }
    op_end();
    return rc;
}

/* What a reload must not touch: importers point into its image, a task is
 * running in its code.  (Users of its handles need not wait: contract 2.4.) */
static int reload_busy(struct module *m, char *msg, int cap)
{
    if (hook_busy(m, 1, msg, cap)) return -EBUSY;
    if (m->users && (m->info->flags & MOD_F_RELOAD_IDLE)) {   /* open files it cannot hand over */
        ksnprintf(msg, (size_t)cap, "in use (%d users: open files whose state it cannot hand over); "
                  "it reloads once they are closed", m->users);
        return -EBUSY;
    }
    if (m->dependents) {
        int o = ksnprintf(msg, (size_t)cap, "in use by");
        for (struct module *x = mods; x; x = x->next)
            for (int i = 0; i < x->ndeps; i++)
                if (x->deps[i] == m && o < cap) o += ksnprintf(msg + o, (size_t)(cap - o), " %s", x->name);
        return -EBUSY;
    }
    if (m->inside || m->ntasks) {
        ksnprintf(msg, (size_t)cap, "busy: %d tasks inside it, %d of its own", m->inside, m->ntasks);
        return -EBUSY;
    }
    if (m->state == M_DEAD) {
        ksnprintf(msg, (size_t)cap, "it crashed; it restarts by itself (or modload %s)", m->name);
        return -EBUSY;
    }
    return 0;
}

static void pause_fmt(uint64_t us, char *b, int cap)
{
    ksnprintf(b, (size_t)cap, "%u.%03u", (unsigned)(us / 1000), (unsigned)(us % 1000));
}

/* The previous version's bytes start again after a failed reload: with the
 * saved state and the hardware when the failed instance handed them back,
 * else cold.  0 or -errno. */
static int rollback(const char *name, const char *from, uint8_t *bytes, size_t len, const char *path, const void *st, long slen,
                    uint32_t sver, struct mres *inh, const struct pci_dev *const *old, int nold, char *msg, int cap)
{
    struct module *o;
    char m2[160];
    int kept;
    int rc = link_new(bytes, len, path, name, &o, m2, sizeof m2);
    kmfree(bytes);
    if (!rc) {
        rc = start_new(o, st, slen, sver, inh, old, nold, &kept, m2, sizeof m2);
        inh = 0;
        if (rc) mod_teardown(o, 0, 0);
    }
    if (inh) res_free(inh, 0, 0);
    if (rc) {
        klog(KLOG_ERR, "module: FAILED %s: the previous version did not start either: %s", name, m2);
        ksnprintf(msg, (size_t)cap, "the previous version did not start either: %s", m2);
        return rc;
    }
    klog(KLOG_INFO, "module: reload %s %s -> %s state %s pause 0 ms (back to the previous version)", name, from,
         o->info->version, kept || o->live ? "adopted" : "cold");      /* a live one keeps its data */
    log_load(o);
    return 0;
}

/* the reload of a live module (modlive.h): link against the
 * running data, quiesce, swap, resume.  No save_state: the data is shared. */
static int reload_live(struct module *m, const char *path, char *msg, int cap)
{
    char name[MOD_NAME_MAX];
    strlcpy(name, m->name, sizeof name);
    struct live_reg *lr = live_find(name, 0);
    void *b;
    size_t len;
    int rc = read_file(path, &b, &len, msg, cap);
    if (rc) return rc;
    struct module *n = 0;
    if (!trusted(path, b, len, msg, cap)) rc = -EPERM;
    else rc = link_new(b, len, path, name, &n, msg, cap);
    kmfree(b);
    if (rc == -EXDEV) {
        /* its data changed shape: it takes over once nothing uses the module */
        strlcpy(m->pending, path, sizeof m->pending);
        m->pending_idle = 1;
        klog(KLOG_INFO, "module: %s: %s; it takes over when nothing uses %s (or at the next start)", name, msg, name);
        int o = (int)strlen(msg);
        if (o < cap) ksnprintf(msg + o, (size_t)(cap - o), "; it takes over when nothing uses %s", name);
        return -EBUSY;
    }
    if (rc) {
        klog(KLOG_ERR, "module: FAILED %s: %s; the running version stays", name, msg);
        return rc;
    }
    uint64_t t0 = clock_us();
    if (lr && lr->ops && lr->ops->quiesce && (rc = lr->ops->quiesce(msg, cap, 0))) {
        mod_free(n);                                     /* never ran: nothing points at it */
        klog(KLOG_WARN, "module: reload %s refused: %s; the running version stays", name, msg);
        return rc;
    }
    uint64_t t1 = clock_us();
    char oldver[16];
    strlcpy(oldver, m->info->version, sizeof oldver);
    uint8_t *oldsrc = m->src;
    size_t oldlen = m->srclen;
    m->src = 0;
    mod_teardown(m, 1, 0);
    m = 0;
    int kept;
    rc = start_new(n, 0, -1, 0, 0, 0, 0, &kept, msg, cap);
    char ps[24], qs[24];
    pause_fmt(clock_us() - t1, ps, sizeof ps);
    pause_fmt(t1 - t0, qs, sizeof qs);
    if (rc) {
        char why[160], newver[16];
        strlcpy(newver, n->info->version, sizeof newver);
        strlcpy(why, msg, sizeof why);
        mod_teardown(n, 1, 0);
        klog(KLOG_ERR, "module: FAILED %s: %s; back to the previous version", name, why);
        rc = rollback(name, newver, oldsrc, oldlen, path, 0, -1, 0, 0, 0, 0, msg, cap);
        live_resume(name);
        if (!rc) ksnprintf(msg, (size_t)cap, "the new version failed (%s); back to the previous version %s", why, oldver);
        return -EIO;
    }
    live_resume(name);
    n->prev = oldsrc;
    n->prevlen = oldlen;
    strlcpy(n->prev_version, oldver, sizeof n->prev_version);
    n->reload_ms = clock_ms();
    n_reloads++;
    klog(KLOG_INFO, "module: reload %s %s -> %s state adopted pause %s ms (quiesce %s ms, instance %u)", name, oldver,
         n->info->version, ps, qs, n->instance);
    ksnprintf(msg, (size_t)cap, "%s -> %s, state adopted, pause %s ms (quiesce %s ms)", oldver, n->info->version, ps, qs);
    return 0;
}

static int reload_one(const char *name, const char *newpath, int cold, char *msg, int cap);

/* MOD_F_CASCADE.  A provider's reload with modules that use
 * it: they go first (each must be free to: busy_why), the provider reloads,
 * then they are loaded again from their files (cold: a USB device is
 * enumerated again anyway).  Only direct users that nothing else uses. */
#define CASCADE_MAX 8
static int reload_locked(const char *name, const char *newpath, int cold, char *msg, int cap)
{
    struct module *m = mod_find(name);
    if (!m || !m->dependents || !m->info || !(m->info->flags & MOD_F_CASCADE) || m->live)
        return reload_one(name, newpath, cold, msg, cap);
    struct module *users[CASCADE_MAX];
    int n = 0, rc = 0;
    for (struct module *x = mods; x && !rc; x = x->next)
        for (int i = 0; i < x->ndeps; i++) {
            if (x->deps[i] != m) continue;
            if (n >= CASCADE_MAX) { ksnprintf(msg, (size_t)cap, "used by more than %d modules", CASCADE_MAX); rc = -EBUSY; break; }
            char why[120];
            if (x->dependents || x->live || busy_why(x, why, sizeof why)) {
                ksnprintf(msg, (size_t)cap, "%s uses it and cannot go now (%s); it takes over at the next start",
                          x->name, x->dependents ? "other modules use it" : x->live ? "a live module" : why);
                rc = -EBUSY;
                break;
            }
            users[n++] = x;
            break;
        }
    if (rc) return rc;
    char names[CASCADE_MAX][MOD_NAME_MAX], paths[CASCADE_MAX][160];
    for (int i = 0; i < n; i++) {
        strlcpy(names[i], users[i]->name, sizeof names[i]);
        strlcpy(paths[i], users[i]->path, sizeof paths[i]);
        mod_teardown(users[i], 0, 0);
        n_unloads++;
    }
    klog(KLOG_INFO, "module: reload %s: %d module%s that use it unloaded first", name, n, n == 1 ? "" : "s");
    rc = reload_one(name, newpath, cold, msg, cap);
    for (int i = 0; i < n; i++) {
        char m2[160];
        /* the file again (an update may have replaced it too), by name when it moved */
        struct vfs_stat st;
        int r = load_name(vfs_stat(paths[i], &st) ? names[i] : paths[i], 0, 0, m2, sizeof m2);
        if (r && r != -EEXIST) klog(KLOG_ERR, "module: FAILED %s after %s's reload: %s", names[i], name, m2);
    }
    return rc;
}

static int reload_one(const char *name, const char *newpath, int cold, char *msg, int cap)
{
    struct module *m = mod_find(name);
    if (!m) {
        ksnprintf(msg, (size_t)cap, "%s is not loaded", name);
        return -ENOENT;
    }
    int rc = reload_busy(m, msg, cap);
    if (rc) return rc;
    /* 1. the new file first: if it is broken, the old version keeps running */
    char path[200];
    void *b;
    size_t len;
    struct vfs_stat vst;
    if (newpath) strlcpy(path, newpath, sizeof path);
    else if (vfs_stat(m->path, &vst) || find_file(name, path, sizeof path)) strlcpy(path, m->path, sizeof path);
    else if (!vfs_stat(m->path, &vst)) strlcpy(path, m->path, sizeof path);
    if (m->live) return reload_live(m, path, msg, cap);
    rc = read_file(path, &b, &len, msg, cap);
    if (rc) return rc;
    struct module *n = 0;
    if (!trusted(path, b, len, msg, cap)) rc = -EPERM;
    else rc = link_new(b, len, path, name, &n, msg, cap);
    kmfree(b);
    if (rc) {
        klog(KLOG_ERR, "module: FAILED %s: %s; the running version stays", name, msg);
        return rc;
    }
    /* 2. save, take the old one down (its bytes stay for a rollback) */
    char oldver[16];
    strlcpy(oldver, m->info->version, sizeof oldver);
    uint8_t *oldsrc = m->src;
    size_t oldlen = m->srclen;
    m->src = 0;
    uint64_t t0 = clock_us();
    void *st = 0;
    long slen = -1;
    uint32_t sver = m->info->state_version;
    if (!cold && m->info->save_state && (st = kmalloc(MOD_STATE_MAX))) {
        slen = mod_call(m, (const void *)(uintptr_t)m->info->save_state, (long)(uintptr_t)m, (long)(uintptr_t)st,
                        MOD_STATE_MAX, 0);
        if (slen > MOD_STATE_MAX || m->state == M_DEAD) slen = -1;
    }
    int handover = slen >= 0;
    const struct pci_dev *old[MOD_MAX_DEV];
    int nold = m->ndev;
    for (int i = 0; i < nold; i++) old[i] = m->dev[i];
    struct mres *inh = 0;
    mod_teardown(m, handover, &inh);
    m = 0;
    /* 3. the new instance: init, load_state, probe */
    int kept;
    rc = start_new(n, handover ? st : 0, slen, sver, inh, old, nold, &kept, msg, cap);
    uint64_t us = clock_us() - t0;
    char ps[24];
    pause_fmt(us, ps, sizeof ps);
    if (rc) {
        /* 4. back to the previous version, with the state if the hardware is still handed over */
        int crashed = n->state == M_DEAD, keepres = handover && !crashed;
        struct mres *inh2 = 0;
        char why[160], newver[16];
        void *st2 = 0;
        long slen2 = -1;
        uint32_t sver2 = 0;
        strlcpy(newver, n->info->version, sizeof newver);
        strlcpy(why, msg, sizeof why);
        if (keepres && n->ndev > 0) {
            /* it had taken the hardware over (and moved its rings on): the
             * state to go back with is the new instance's own, or none */
            if (n->info->save_state && (st2 = kmalloc(MOD_STATE_MAX))) {
                slen2 = mod_call(n, (const void *)(uintptr_t)n->info->save_state, (long)(uintptr_t)n,
                                 (long)(uintptr_t)st2, MOD_STATE_MAX, 0);
                if (slen2 > MOD_STATE_MAX || n->state == M_DEAD) slen2 = -1;
            }
            if (slen2 < 0) keepres = 0;
            sver2 = n->info->state_version;
        }
        if (!keepres)                                        /* the old DMA must stop before its memory goes */
            for (int i = 0; i < nold; i++) bus_master_off(old[i]);
        mod_teardown(n, keepres, &inh2);
        klog(KLOG_ERR, "module: FAILED %s: %s; back to the previous version", name, why);
        /* the saved state goes back too, unless the new instance crashed (the
         * hardware it had may be anywhere: the previous version starts cold) */
        if (!keepres)
            rc = rollback(name, newver, oldsrc, oldlen, path, 0, -1, 0, inh2, old, nold, msg, cap);
        else if (st2)
            rc = rollback(name, newver, oldsrc, oldlen, path, st2, slen2, sver2, inh2, old, nold, msg, cap);
        else
            rc = rollback(name, newver, oldsrc, oldlen, path, st, slen, sver, inh2, old, nold, msg, cap);
        if (!rc) ksnprintf(msg, (size_t)cap, "the new version failed (%s); back to the previous version %s", why, oldver);
        kmfree(st2);
        kmfree(st);
        return -EIO;
    }
    kmfree(st);
    n->prev = oldsrc;
    n->prevlen = oldlen;
    strlcpy(n->prev_version, oldver, sizeof n->prev_version);
    n->reload_ms = clock_ms();
    n_reloads++;
    klog(KLOG_INFO, "module: reload %s %s -> %s state %s pause %s ms (instance %u, %d devices)", name, oldver,
         n->info->version, kept ? "adopted" : "cold", ps, n->instance, n->ndev);
    ksnprintf(msg, (size_t)cap, "%s -> %s, state %s, pause %s ms", oldver, n->info->version, kept ? "adopted" : "cold", ps);
    return 0;
}

static int reload_opt(const char *name, const char *path, int cold, char *msg, int cap)
{
    int rc = op_begin(msg, cap);
    if (rc) return rc;
    rc = reload_locked(name, path, cold, msg, cap);
    op_end();
    return rc;
}


/* --------------------------------------------- crashes: restart, rollback */
static struct {
    char     name[MOD_NAME_MAX];
    uint64_t crash_ms[CRASH_MAX + 1];       /* the last crashes, newest first */
    uint8_t *bytes;                         /* a pending restart: the bytes and when */
    size_t   len;
    char     path[160];
    uint64_t at;
    uint8_t  other;                         /* other_version()'s places tried in this start */
} crashes[8];

static int crash_slot(const char *name)
{
    int free_at = -1;
    for (int i = 0; i < 8; i++) {
        if (crashes[i].name[0] && !strcmp(crashes[i].name, name)) return i;
        if (!crashes[i].name[0] && free_at < 0) free_at = i;
    }
    if (free_at < 0) free_at = 0;
    kmfree(crashes[free_at].bytes);
    memset(&crashes[free_at], 0, sizeof crashes[free_at]);
    strlcpy(crashes[free_at].name, name, MOD_NAME_MAX);
    return free_at;
}

static int crashes_recent(int k, uint64_t now)
{
    int n = 0;
    for (int i = 0; i <= CRASH_MAX; i++)
        if (crashes[k].crash_ms[i] && now - crashes[k].crash_ms[i] < CRASH_WINDOW) n++;
    return n;
}

/* a live add-on that crashes again and again (in a task: this reads files): a version that was good before takes its place,
 * each once in a start: Recovery's kept copy, then the file the last update replaced.  For update.ko: without it no update comes in
 * that could cure it. */
static int other_version(int k, const uint8_t *bad, size_t badlen)
{
    char name[MOD_NAME_MAX], canon[120], p[240], msg[160];
    strlcpy(name, crashes[k].name, sizeof name);
    ksnprintf(canon, sizeof canon, MOD_DIR KABI_HASH "/%s.ko", name);
    for (int i = 0; i < 2; i++) {
        void *b;
        size_t n;
        if (crashes[k].other >> i & 1) continue;
        crashes[k].other |= (uint8_t)(1 << i);
        if (i) ksnprintf(p, sizeof p, "/var/lib/dvpkg/previous/mod-%s/files%s", name, canon);
        else ksnprintf(p, sizeof p, "%s/%s.ko", recovery_kept_files(), name);
        if (read_file(p, &b, &n, msg, sizeof msg)) continue;
        int same = n == badlen && !memcmp(b, bad, n), rc = same ? -EEXIST : load_buf(b, n, i ? canon : p, 0, 0, msg, sizeof msg);
        kmfree(b);
        if (!rc) {
            memset(crashes[k].crash_ms, 0, sizeof crashes[k].crash_ms);
            klog(KLOG_ERR, "module: FAILED %s: its version keeps crashing; the one from %s takes its place", name, p);
            return 0;
        }
        if (!same) klog(KLOG_WARN, "module: FAILED %s: %s", p, msg);
    }
    return -ENOENT;
}

static void notify_stopped(const char *name)
{
    char body[160];
    if (!strcmp(name, "update")) {
        ui_notify("Updates are off", "The part that installs updates stopped after a problem. Restart the computer to try again; "
                  "F8 at the start opens Recovery, which can go back to the version before.", UI_ICON_WARNING);
        return;
    }
    const char *what = !strcmp(name, "snd-hda") ? "The sound driver" : (!strcmp(name, "e1000") || !strcmp(name, "rtl81xx"))
                                                                          ? "The network driver" : "A driver";
    ksnprintf(body, sizeof body, "%s (%s) stopped after a problem. Open a terminal and run modload %s to try again.",
              what, name, name);
    ui_notify("Driver stopped", body, UI_ICON_WARNING);
}

/* m crashed and nobody is inside it: unload it, then roll back (a crash
 * within 60 s of its reload) or restart it cold after 1 s */
static void crashed(struct module *m)
{
    char name[MOD_NAME_MAX], why[128], path[160], prever[16], ver[16];
    uint64_t now = clock_ms();
    int live = m->live;
    strlcpy(name, m->name, sizeof name);
    recovery_keep_not(name);                /* this file does not go into Recovery's kept set */
    strlcpy(ver, m->info ? m->info->version : "?", sizeof ver);
    strlcpy(why, m->why, sizeof why);
    strlcpy(path, m->path, sizeof path);
    strlcpy(prever, m->prev_version, sizeof prever);
    uint8_t *prev = 0, *src = m->src;
    size_t prevlen = m->prevlen, srclen = m->srclen;
    uint64_t rms = m->reload_ms;
    if (m->prev && m->reload_ms && now - m->reload_ms < ROLLBACK_MS) {
        prev = m->prev;
        m->prev = 0;
    }
    m->src = 0;
    mod_teardown(m, 0, 0);
    if (prev) {
        char msg[160];
        klog(KLOG_ERR, "module: FAILED %s: it crashed %u s after its reload (%s); back to the previous version %s",
             name, (unsigned)((now - rms) / 1000), why, prever);
        kmfree(src);
        rollback(name, ver, prev, prevlen, path, 0, -1, 0, 0, 0, 0, msg, sizeof msg);
        return;
    }
    int k = crash_slot(name);
    for (int i = CRASH_MAX; i > 0; i--) crashes[k].crash_ms[i] = crashes[k].crash_ms[i - 1];
    crashes[k].crash_ms[0] = now;
    int n = crashes_recent(k, now);
    if (n > CRASH_MAX && live && !task_in_main() && !other_version(k, src, srclen)) {
        kmfree(src);
        return;
    }
    if (n > CRASH_MAX) {
        klog(KLOG_ERR, "module: FAILED %s: %d crashes in 10 minutes; it stays unloaded (modload %s to try again)", name,
             n, name);
        notify_stopped(name);
        kmfree(src);
        return;
    }
    kmfree(crashes[k].bytes);
    crashes[k].bytes = src;
    crashes[k].len = srclen;
    strlcpy(crashes[k].path, path, sizeof crashes[k].path);
    crashes[k].at = now + RESTART_MS;
    klog(KLOG_WARN, "module: %s unloaded after its crash; it starts again in 1 s", name);
}

static void restarts(void)
{
    uint64_t now = clock_ms();
    for (int k = 0; k < 8; k++) {
        if (!crashes[k].bytes || now < crashes[k].at) continue;
        uint8_t *b = crashes[k].bytes;
        crashes[k].bytes = 0;
        struct module *m;
        char msg[160];
        int kept, rc;
        if (mod_find(crashes[k].name)) {                     /* loaded again meanwhile */
            kmfree(b);
            continue;
        }
        mod_busy = 1;
        rc = link_new(b, crashes[k].len, crashes[k].path, crashes[k].name, &m, msg, sizeof msg);
        kmfree(b);
        if (!rc && (rc = start_new(m, 0, 0, 0, 0, 0, 0, &kept, msg, sizeof msg))) mod_teardown(m, 0, 0);
        mod_busy = 0;
        if (rc)
            klog(KLOG_ERR, "module: FAILED %s: the restart after its crash: %s", crashes[k].name, msg);
        else {
            klog(KLOG_WARN, "module: %s restarted after a crash (%d of %d)", crashes[k].name,
                 crashes_recent(k, now), CRASH_MAX);
            log_load(m);
        }
        if (!rc && m->live) live_resume(m->name);
    }
}

/* a live module crashed: in a task (the quiesce waits), get
 * everyone out, then roll back or restart it with the same data (crashed()) */
static void live_crash_task(void *arg)
{
    struct module *m = arg;
    char name[MOD_NAME_MAX], msg[160];
    strlcpy(name, m->name, sizeof name);
    struct live_reg *lr = live_find(name, 0);
    if (lr && lr->ops && lr->ops->quiesce) lr->ops->quiesce(msg, sizeof msg, 1);
    if (lr) lr->crashed = 1;
    crashed(m);
    live_resume(name);                  /* a restart in 1 s opens the gate itself when it registers */
    mod_busy = 0;
}

/* --------------------------------------------- the poller and the reaper */
static void reap(void)
{
    static uint64_t guards_ms;                               /* discord-perf: each guard a walk of every task, each pass: 20 times a second is enough */
    uint64_t now = clock_ms();
    if (now - guards_ms >= 50) {
        guards_ms = now;
        for (int i = 0; i < NGUARD; i++)                     /* guards of tasks that ended inside a module */
            if (guard_tab[i].g && guard_tab[i].tid > 0 && !task_alive(guard_tab[i].tid)) guard_tab[i].g = 0;
    }
    if (mod_busy) return;
    for (struct module *m = mods; m; m = m->next)           /* the rollback window is over */
        if (m->prev && now - m->reload_ms >= ROLLBACK_MS) {
            kmfree(m->prev);
            m->prev = 0;
        }
    for (struct module *m = mods; m; m = m->next) {
        if (m->state != M_DEAD || m->inside || m->ntasks) continue;
        mod_busy = 1;
        /* its dependents first: their imports point into it */
        for (int again = 1; again;) {
            again = 0;
            for (struct module *x = mods; x; x = x->next)
                for (int i = 0; i < x->ndeps; i++)
                    if (x->deps[i] == m && !x->dependents && !x->inside && !x->ntasks) {
                        klog(KLOG_WARN, "module: unload %s: it uses %s, which crashed", x->name, m->name);
                        mod_teardown(x, 0, 0);
                        again = 1;
                        goto next;
                    }
        next:;
        }
        if (!m->dependents && m->live) {                     /* a live module: in a task */
            if (task_spawn("modcrash", live_crash_task, m, 32 * 1024) >= 0) return;   /* it clears mod_busy */
            klog(KLOG_ERR, "module: %s: no task for its crash; handled here", m->name);
        }
        if (!m->dependents) crashed(m);
        mod_busy = 0;
        return;                                              /* the list changed */
    }
    restarts();
}

/* an update that waited for a module's users (MOD_F_RELOAD_IDLE), in its own task */
struct pend_rl { char name[MOD_NAME_MAX], path[160]; };
static int pend_running;
/* a live module's reload was refused as busy: try again in 5 s, up to 12 times */
static void live_retry(const char *name, const char *path, int rc)
{
    struct module *m = mod_find(name);
    if (rc != -EBUSY || !m || !m->live || m->pending[0]) return;
    if (++m->pending_tries > 12) {
        klog(KLOG_ERR, "module: update %s: still busy after 12 tries; it takes over at the next start", name);
        return;
    }
    strlcpy(m->pending, path, sizeof m->pending);
    m->pending_idle = 0;
    m->pending_at = clock_ms() + 5000;
    klog(KLOG_INFO, "module: update %s: busy, tries again in 5 s (%d of 12)", name, m->pending_tries);
}

static void pending_task(void *arg)
{
    struct pend_rl *p = arg;
    char msg[160];
    set_at = 0;                 /* an update with a new core may have come meanwhile: then the file is that core's */
    if (!set_kept()) {
        int rc = reload_opt(p->name, p->path, 0, msg, sizeof msg);
        klog(rc ? KLOG_ERR : KLOG_INFO, "module: update %s (it waited for its users): %s", p->name, rc ? msg : "reloaded");
        live_retry(p->name, p->path, rc);
    }
    kmfree(p);
    pend_running = 0;
}
static void pending_reloads(void)
{
    if (mod_busy || pend_running) return;
    for (struct module *m = mods; m; m = m->next) {
        if (!m->pending[0] || m->users || m->inside || m->ntasks || m->state != M_LIVE) continue;
        if (m->live) {
            char bm[96];
            if (m->pending_idle ? live_busy(m, bm, sizeof bm) > 0 : clock_ms() < m->pending_at) continue;
        }
        struct pend_rl *p = kzalloc(sizeof *p);
        if (!p) return;
        strlcpy(p->name, m->name, sizeof p->name);
        strlcpy(p->path, m->pending, sizeof p->path);
        m->pending[0] = 0;
        pend_running = 1;
        if (task_spawn("modreload", pending_task, p, 32 * 1024) < 0) { pend_running = 0; kmfree(p); }
        return;
    }
}

/* discord-perf: what each add-on's pollers cost CPU 0, for the cpu0 report (task.c's kloop_top_text).  The poller
 * "modules" took 32 us a pass on the test laptop, 20% of CPU 0, and nothing said whose.  By place in the list of
 * modules; a slot whose module changed starts again. */
#define MPOLL_N 48
static struct { const struct module *m; char name[MOD_NAME_MAX]; uint64_t us; } mpoll[MPOLL_N];
static uint64_t mpoll_self_us, mpoll_passes;
int mod_poll_text(char *b, size_t cap);
int mod_poll_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, " (%llu passes; its own %llu", (unsigned long long)mpoll_passes, (unsigned long long)(mpoll_self_us / 1000));
    for (int k = 0; k < 6; k++) {
        int best = -1;
        for (int i = 0; i < MPOLL_N; i++)
            if (mpoll[i].m && mpoll[i].us >= 1000 && (best < 0 || mpoll[i].us > mpoll[best].us)) best = i;
        if (best < 0 || (size_t)l + 40 > cap) break;
        l += ksnprintf(b + l, cap - (size_t)l, " %s:%llu", mpoll[best].name, (unsigned long long)(mpoll[best].us / 1000));
        mpoll[best].us = 0;
    }
    for (int i = 0; i < MPOLL_N; i++) mpoll[i].us = 0;
    mpoll_self_us = mpoll_passes = 0;
    if ((size_t)l + 2 < cap) l += ksnprintf(b + l, cap - (size_t)l, ")");
    return l;
}

/* telefix: the main loop goes round once for every wake-up (7,800 a second on the test PC, 3,800 on the idle laptop), and each round
 * called every add-on's poller through mod_call: 8.0 s of CPU 0 in 30 s on the test PC.  Now a round that a program's wake-up brings runs
 * them only when 0.9 ms went by (so each 1 kHz tick still does); a device interrupt, and a poller that said it has more to do, run
 * them at once */
static int mod_kloop(void *arg)
{
    (void)arg;
    static uint64_t ran_us;
    static uint32_t irqs;
    static int was_busy;
    uint64_t t0 = clock_us();
    uint32_t ia = irq_activity();
    if (!was_busy && ia == irqs && t0 - ran_us < 900) return 0;
    ran_us = t0;
    irqs = ia;
    int busy = 0, i = 0;
    reap();
    pending_reloads();
    fanguard_tick();                     /* fans back to the BIOS if the sensors module went quiet */
    mpoll_passes++;
    mpoll_self_us += clock_us() - t0;
    for (struct module *m = mods; m; m = m->next, i++) {
        if (m->state != M_LIVE || !m->npoll) continue;
        uint64_t p0 = clock_us();
        for (int k = 0; k < m->npoll; k++)
            if ((int)mod_call(m, (const void *)(uintptr_t)m->poll[k].fn, (long)(uintptr_t)m->poll[k].arg, 0, 0, 0) > 0)
                busy = 1;
        if (i < MPOLL_N) {
            if (mpoll[i].m != m) { mpoll[i].m = m; strlcpy(mpoll[i].name, m->name, sizeof mpoll[i].name); mpoll[i].us = 0; }
            mpoll[i].us += clock_us() - p0;
        }
    }
    was_busy = busy;
    return busy;
}

/* ------------------------------------------------------------- autoload */
static int listed(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *s = list; s && *s;) {
        const char *e = strchr(s, ',');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == n && !strncmp(s, name, n)) return 1;
        s = e ? e + 1 : 0;
    }
    return 0;
}

/* The parts of the system that are add-ons, in this order and before the drivers (which use them).
 * The machine starts without each of them (its hook in the core answers: docs/small-core.md); the log says what this
 * start lacks then.  load_name also takes the other copy of a file that does not load (Recovery's, or the installed one). */
static int load_parts(const char *deny)
{
    static const char *const part[][2] = {
        { "acpi", "it cannot switch itself off, no power button" }, { "swap", "no swap" },
        { "sound", "no sound" }, { "hwfacts", "the hardware report lacks the firmware's facts" },
        { "net", "this start has no network" }, { "desktop", "this start has no desktop" },
        { "livepatch", "a new core or driver waits for a restart" }, { "update", "this start cannot take updates" } };
    int n = 0;
    for (size_t i = 0; i < KARRAY_SIZE(part); i++) {
        char msg[160];
        if (left_out(deny, part[i][0])) klog(KLOG_WARN, "module: %s not loaded: %s", part[i][0], part[i][1]);
        else if (load_name(part[i][0], 0, 0, msg, sizeof msg)) klog(KLOG_ERR, "module: FAILED %s: %s; %s", part[i][0], msg, part[i][1]);
        else n++;
    }
    return n;
}

static void autoload(void)
{
    const char *off = kcmdline_get("modules");
    if (off && !strcmp(off, "off")) {
        klog(KLOG_INFO, "module: autoload off (modules=off)");
        return;
    }
    const char *deny = kcmdline_get("modules.blacklist");
    if (!deny) deny = kcmdline_get("modules.deny");
    uint64_t t0 = clock_ms();
    int err, nfiles = 0, nloaded = 0;
    nloaded += load_parts(deny);
    /* Recovery's kept set, then the installed one; else the installed one, then the kept one for what failed */
    const char *rk = recovery_kept_dir();
    int nfailed = 0;
    for (int pass = 0; pass < 2; pass++) {
    const char *sd = rk ? (pass ? mod_set_dir() : rk) : !pass ? mod_set_dir() : nfailed ? recovery_kept_files() : "";
    if (!sd[0]) break;
    vfs_file *dir = vfs_open(sd, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!dir) {
        klog(KLOG_WARN, "module: no %s (%s): no driver modules", sd, kstrerror(err));
    } else {
        struct vfs_dirent de;
        while (vfs_readdir(dir, &de) == 1) {
            size_t l = strlen(de.name);
            if (l < 4 || strcmp(de.name + l - 3, ".ko")) continue;
            char path[200], msg[160];
            void *b;
            size_t len;
            struct pinfo pi;
            nfiles++;
            ksnprintf(path, sizeof path, "%s/%s", sd, de.name);
            if (read_file(path, &b, &len, msg, sizeof msg)) {
                klog(KLOG_WARN, "module: FAILED %s", msg);
                nfailed++;
                continue;
            }
            if (elf_parse(b, len, &pi, msg, sizeof msg) || !abi_ok(pi.mi, msg, sizeof msg)) {
                klog(KLOG_WARN, "module: FAILED %s: %s", path, msg);
                nfailed++;
            } else if (left_out(deny, pi.mi->name)) {
                klog(KLOG_INFO, "module: %s not loaded (modules.blacklist)", pi.mi->name);
            } else if (!mod_find(pi.mi->name) && wanted(pi.mi)) {
                struct module *m = 0;
                if (load_buf(b, len, path, 0, &m, msg, sizeof msg)) {
                    klog(KLOG_WARN, "module: FAILED %s: %s", path, msg);
                    nfailed++;
                } else if (!m->ndev && m->info->probe) {
                    klog(KLOG_INFO, "module: %s found no device it drives; unloaded", m->name);
                    mod_teardown(m, 0, 0);
                } else {
                    nloaded++;
                    if (pass && !rk) other_note(m->name, path);
                }
            }
            kmfree(b);
        }
        vfs_close(dir);
    }
    }
    /* always loaded: /etc/devios/modules (one name per line) and modules.load=a,b */
    char *conf = 0;
    size_t clen = 0;
    if (vfs_read_all("/etc/devios/modules", (void **)&conf, &clen, 4096) < 0) conf = 0;
    for (int pass = 0; pass < 2; pass++) {
        const char *s = pass ? kcmdline_get("modules.load") : conf;
        char sep = pass ? ',' : '\n';
        while (s && *s) {
            const char *e = strchr(s, sep);
            char name[MOD_NAME_MAX], msg[160];
            size_t l = e ? (size_t)(e - s) : strlen(s);
            while (l && (s[l - 1] == ' ' || s[l - 1] == '\r' || s[l - 1] == '\t')) l--;
            while (l && (*s == ' ' || *s == '\t')) { s++; l--; }
            if (l && l < sizeof name && *s != '#') {
                memcpy(name, s, l);
                name[l] = 0;
                if (left_out(deny, name)) klog(KLOG_INFO, "module: %s not loaded (modules.blacklist)", name);
                else if (!mod_find(name)) {
                    if (load_name(name, 0, 0, msg, sizeof msg)) klog(KLOG_WARN, "module: FAILED %s: %s", name, msg);
                    else nloaded++;
                }
            }
            s = e ? e + 1 : 0;
        }
    }
    kmfree(conf);
    int ndev = 0;
    for (struct module *m = mods; m; m = m->next) ndev += m->ndev;
    klog(KLOG_INFO, "module: autoload %d modules for %d devices (%d files) in %u ms", nloaded, ndev, nfiles,
         (unsigned)(clock_ms() - t0));
}

/* ------------------------------------------------------------- updates */
int mod_update_hook(const char *path)
{
    static const char dir[] = MOD_DIR KABI_HASH "/";
    size_t l = strlen(path);
    if (strncmp(path, dir, sizeof dir - 1) || l < 4 || strcmp(path + l - 3, ".ko")) return 0;
    set_at = 0;                 /* the updater may just have changed the mark */
    if (set_kept()) {           /* the installed modules are the next core's now */
        klog(KLOG_INFO, "module: update %s: for the next core; this core keeps its own (%s) until the restart", path,
             mod_set_dir());
        return 0;
    }
    void *b;
    size_t len;
    char msg[160];
    struct pinfo pi;
    int rc = read_file(path, &b, &len, msg, sizeof msg);
    if (rc) return rc;
    rc = elf_parse(b, len, &pi, msg, sizeof msg);
    char name[MOD_NAME_MAX];
    if (!rc) strlcpy(name, pi.mi->name, sizeof name);
    int want = !rc && wanted(pi.mi);
    kmfree(b);
    if (rc) {
        klog(KLOG_WARN, "module: update %s: %s", path, msg);
        return rc;
    }
    struct module *cur = mod_find(name);
    if (cur && cur->users && (cur->info->flags & MOD_F_RELOAD_IDLE)) {
        /* open files hold it: the update waits for them (mod_kloop starts it) */
        strlcpy(cur->pending, path, sizeof cur->pending);
        klog(KLOG_INFO, "module: update %s: waits until its %d users are gone (open files), then reloads",
             name, cur->users);
        rc = 0;
    } else if (cur) {
        if (cur->live) cur->pending_tries = 0;
        rc = reload_opt(name, path, 0, msg, sizeof msg);
        klog(rc ? KLOG_ERR : KLOG_INFO, "module: update %s: %s", name, rc ? msg : "reloaded");
        live_retry(name, path, rc);                          /* busy now: again in 5 s */
        if (rc == -EBUSY && mod_find(name) && mod_find(name)->live && mod_find(name)->pending[0]) rc = 0;
    } else if (want) {
        rc = mod_load(path, 0, msg, sizeof msg);
        klog(rc ? KLOG_ERR : KLOG_INFO, "module: update %s: new driver %s", name, rc ? msg : "loaded");
    }
    return rc;
}

/* ------------------------------------------------------------ /proc/modules, /proc/modset (ptext.h) */
/* one line per module, Linux's columns -- name, size, users, the modules it uses (or -), state, load address --
 * then its version, the devices it drives, its DMA memory, its instance and, of a crashed one, why.  The commands
 * modload ... modinfo are user/sys/modules.c. */
static void procmods_text(struct ptext *t)
{
    for (struct module *m = mods; m; m = m->next) {
        char uses[64] = "-", devs[64] = "-";
        int u = 0, d = 0;
        for (int i = 0; i < m->ndeps && u < (int)sizeof uses; i++)
            u += ksnprintf(uses + u, sizeof uses - (size_t)u, "%s%s", i ? "," : "", m->deps[i]->name);
        for (int i = 0; i < m->ndev && d < (int)sizeof devs; i++)
            d += ksnprintf(devs + d, sizeof devs - (size_t)d, "%s%02x:%02x.%x", i ? "," : "", m->dev[i]->bus,
                           m->dev[i]->dev, m->dev[i]->fn);
        ptext_printf(t, "%s %llu %d %s %s 0x%llx %s %s %llu %u %s\n", m->name, (unsigned long long)m->image_size,
                     m->dependents + m->users, uses, m->state == M_LIVE ? "Live" : m->state == M_DEAD ? "Dead" : "Loading",
                     (unsigned long long)(uintptr_t)m->image, m->info ? m->info->version : "?", devs,
                     (unsigned long long)res_bytes(m), m->instance, m->state == M_DEAD ? m->why : "");
    }
}
/* "load NAME|FILE" (the answer: name, version, bytes, devices), "unload NAME", "reload NAME [FILE]", "coldreload NAME
 * [FILE]" (the answers, and any error's: a sentence), "stat" (the loader's counters) */
static int procmods_cmd(struct ptext *t, char *line)
{
    char *w[2], *f[2], msg[200] = "";
    struct module *m;
    int rc = -EINVAL;
    ptext_words(line, w, 2);
    if (!strcmp(w[0], "stat")) {
        struct heap_stats hs;
        uint64_t used, all, copies = 0;
        heap_stats(&hs);
        dma_stats(&used, &all);
        for (m = mods; m; m = m->next) copies += m->srclen + (m->prev ? m->prevlen : 0);
        ptext_printf(t, "core %d %d %u %u %u %u\nmemory %llu %llu %llu %u %u %llu\n", kexports_count, kexports_added(), n_loads,
                     n_unloads, n_reloads, n_crashes, (unsigned long long)used, (unsigned long long)all,
                     (unsigned long long)hs.used_bytes, hs.allocs, hs.frees, (unsigned long long)copies);
        for (int i = 0; i < LIVE_MAX; i++)
            if (live_regs[i].name[0] && live_regs[i].nkept)
                ptext_printf(t, "kept %s %d %llu\n", live_regs[i].name, live_regs[i].nkept, (unsigned long long)live_regs[i].kept_bytes);
        return 0;
    }
    if (!strcmp(w[0], "load")) {
        rc = mod_load(w[1], &m, msg, sizeof msg);
        if (!rc) ksnprintf(msg, sizeof msg, "%s %s %llu %d", m->name, m->info->version, (unsigned long long)m->image_size, m->ndev);
    } else if (!strcmp(w[0], "unload")) rc = mod_unload(w[1], msg, sizeof msg);
    else if (!strcmp(w[0], "reload") || !strcmp(w[0], "coldreload")) {
        ptext_words(w[1], f, 2);
        rc = reload_opt(f[0], f[1][0] ? f[1] : 0, w[0][0] == 'c', msg, sizeof msg);
    }
    ptext_printf(t, "%s\n", msg);
    return rc;
}
static struct ptext_file procmods_file = { .path = "/proc/modules", .text = procmods_text, .cmd = procmods_cmd, .own_task = 1 };

/* which module set is this core's (pkg.c, modinfo); "kept": Recovery takes modules from there first */
static void modset_text(struct ptext *t)
{
    const char *kept = recovery_kept_dir();
    ptext_printf(t, "core %s\nabi %s\ndir %s\n", mod_core_id(), KABI_HASH, mod_set_dir());
    if (kept) ptext_printf(t, "kept %s\n", kept);
}
static struct ptext_file modset_file = { .path = "/proc/modset", .text = modset_text };

/* ----------------------------------------------------------------- init */
void module_init(void)
{
    ptext_add(&procmods_file, 0);
    ptext_add(&modset_file, 0);
    kloop_add("modules", mod_kloop, 0);
    klog(KLOG_INFO, "module: core ABI %s, %d exports + %d added, " MOD_DIR KABI_HASH "/", KABI_HASH, kexports_count,
         kexports_added());
    if (kcmdline_int("module.unsigned", 0)) klog(KLOG_WARN, "module: WARNING unsigned modules allowed");
    klog(KLOG_INFO, "module: core id %s", mod_core_id());
    set_boot();                 /* which module set is this core's */
    autoload();
}
