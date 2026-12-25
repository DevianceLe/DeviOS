/* lphook.c -- what live patches need in the core (livepatch.h).  The patcher itself is
 * the add-on livepatch.ko (livepatch.c).
 *
 * livepatch_step and livepatch_nmi are part of the stop: they are on a stack whenever a patch goes in, so they can
 * never be patched themselves. */
#include "livepatch.h"
#include "klib.h"
#include "debug.h"
#include "module.h"
#include "smp.h"

DV_NOPATCH(livepatch_step);
DV_NOPATCH(livepatch_nmi);

_Static_assert(LP_CPUS == SMP_MAX_CPUS, "livepatch.h: LP_CPUS");
struct livepatch_core livepatch_core;           /* all zero: 1 KB that is not in the image */
static const struct livepatch_ops *ops;
static struct module *owner;

void livepatch_provide(const struct livepatch_ops *o, struct module *m)
{
    ops = o;
    owner = o ? m : 0;
}

/* ------------------------------------------------------------ the calls */
int livepatch_apply_path(const char *path, int how, char *why, size_t cap)
{
    if (!ops) {
        ksnprintf(why, cap, "this start has no live patcher (the add-on livepatch.ko is not loaded)");
        return -ENODEV;
    }
    int rc = (int)mod_call(owner, (const void *)(uintptr_t)ops->apply_path, (long)(uintptr_t)path, how, (long)(uintptr_t)why, (long)cap);
    if (rc == -EFAULT) ksnprintf(why, cap, "the live patcher crashed");
    return rc;
}
const char *livepatch_base(void) { return livepatch_core.base[0] ? livepatch_core.base : "r0"; }
const char *livepatch_effective(void) { return livepatch_core.eff[0] ? livepatch_core.eff : livepatch_base(); }
int livepatch_count(void) { return livepatch_core.npatch; }

void livepatch_set_base(const char *rel)
{
    if (!rel || !rel[0] || !strcmp(rel, livepatch_effective())) return;
    if (!livepatch_core.npatch) strlcpy(livepatch_core.base, rel, sizeof livepatch_core.base);
    else if (ops) mod_call(owner, (const void *)(uintptr_t)ops->renamed, (long)(uintptr_t)rel, 0, 0, 0);
    klog(KLOG_INFO, "core: running %s (base %s patches %d)", livepatch_effective(), livepatch_base(), livepatch_core.npatch);
}

/* ------------------------------------------------------------ the stop */
void livepatch_step(void)
{
    void (*fn)(void *) = __atomic_load_n(&livepatch_core.run, __ATOMIC_ACQUIRE);
    if (!fn) return;
    fn(livepatch_core.arg);
    __atomic_store_n(&livepatch_core.run, 0, __ATOMIC_RELEASE);        /* the caller goes on: nothing of it is used here now */
}

int livepatch_nmi(struct dbg_regs *r)
{
    struct livepatch_core *c = &livepatch_core;
    int me = smp_cpu_index();
    if (me <= 0 || me >= LP_CPUS || !c->nmi_want[me]) return 0;
    c->nmi_rip[me] = r->rip;
    c->nmi_rsp[me] = r->rsp;
    c->nmi_cs[me] = r->cs;
    __atomic_store_n(&c->nmi_parked[me], 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&c->nmi_go, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    uint32_t a = 0, b, cx = 0, d;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(cx), "=d"(d) : : "memory");      /* the changed code is seen from here */
    c->nmi_parked[me] = 0;
    __atomic_store_n(&c->nmi_want[me], 0, __ATOMIC_RELEASE);
    return 1;
}

/* ------------------------------------------------------------ the memory of the patches */
static struct lp_code *codes;

void livepatch_code_add(struct lp_code *c)
{
    c->next = codes;
    __atomic_store_n(&codes, c, __ATOMIC_RELEASE);          /* a crash report on another CPU may walk the list */
}
void livepatch_code_del(struct lp_code *c)
{
    for (struct lp_code **pp = &codes; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    dma_free((void *)(uintptr_t)c->lo, c->hi - c->lo);
    kmfree(c->sym);
    kmfree(c);
}
void livepatch_module_gone(struct module *m)
{
    if (m == owner) livepatch_provide(0, 0);
    for (struct lp_code *c = codes, *n; c; c = n) {
        n = c->next;
        if (c->mod == m) livepatch_code_del(c);
    }
}
const struct lp_code *livepatch_code_at(uint64_t a)
{
    for (const struct lp_code *c = codes; c; c = c->next)
        if (a >= c->lo && a < c->hi) return c;
    return 0;
}
const char *livepatch_code_name(uint64_t a, uint64_t *off, uint32_t *size)
{
    const struct lp_code *c = livepatch_code_at(a);
    for (int i = 0; c && i < c->nsym; i++)
        if (a - c->lo >= c->sym[i].off && a - c->lo - c->sym[i].off < c->sym[i].size) {
            if (off) *off = a - c->lo - c->sym[i].off;
            if (size) *size = c->sym[i].size;
            return c->sym[i].name;
        }
    return 0;
}
int livepatch_format(uint64_t a, char *buf, size_t cap)
{
    const struct lp_code *c = livepatch_code_at(a);
    uint64_t off = 0;
    uint32_t size = 0;
    if (!c) return 0;
    const char *n = livepatch_code_name(a, &off, &size), *m = c->mod ? mod_name(c->mod) : "";
    if (!n) return ksnprintf(buf, cap, "%s%s(patch) 0x%llx", m, c->mod ? ":" : "", (unsigned long long)a);
    return ksnprintf(buf, cap, "%s%s%s(patch)+0x%llx/0x%x", m, c->mod ? ":" : "", n, (unsigned long long)off, size);
}
