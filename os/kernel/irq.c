/* irq.c -- device interrupts: MSI, MSI-X or an 8259 line wakes the main
 * loop; the drivers' acks run in the main loop (irq.h has the model).
 *
 * Provider:  The stubs are in pm.asm's entry area
 * (irq_msi_N, irq_pic_L, irq_pending, irq_stub_addrs).
 *
 * Vectors: 0x50-0x5F MSI / MSI-X (16 sources), 0x20 + L for 8259 line L
 * (the line's gate is ours only while a source uses it; the old gate, the
 * plain PIC stub, is put back after).  Everything here runs on CPU 0 with
 * interrupts off (module probe, the main loop, shell tasks); the stubs only
 * touch irq_pending (lock or) and the 8259 mask of their own line. */
#include <stdint.h>
#include "irq.h"
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "module.h"
#include "ptext.h"

#define IRQ_MSI_BASE   0x50
#define IRQ_NMSI       16
#define IRQ_NSRC       16
#define IRQ_STUCK      100        /* unclaimed passes in a row on an 8259 line: masked for good */
#define ALIAS_DELTA    0x80000000ull

extern const uint64_t irq_stub_addrs[32];     /* pm.asm: 16 MSI stubs, then 16 8259 ones */
extern uint32_t irq_pending;                  /* pm.asm, in the entry area: only via its alias */
extern uint64_t idt_table[];                  /* pm.asm: 256 gates of 16 bytes */
volatile uint32_t *smp_lapic_base(void);      /* smp.c */

struct irq_src {
    int used, kind, n;                        /* n: MSI index, or the 8259 line */
    const struct pci_dev *d;
    irq_ack_fn ack;
    void *arg;
    struct module *owner;
    char name[24];
    uint32_t count, claimed;
    uint64_t t0;                              /* when it was set up (ms); 0 once the first interrupt came */
};
static struct irq_src src[IRQ_NSRC];
static int ready = -1;                        /* -1 not tried, 0 cannot, 1 ready */
static int msi_ok;                            /* CPU 0's xAPIC found: MSI possible */
static uint8_t bsp_apic;
static volatile uint32_t *pend;               /* irq_pending's alias */
static uint32_t msi_used;                     /* bit n: vector 0x50 + n taken */
static uint64_t pic_gate[16][2];              /* the gate a line had before it was ours */
static uint16_t pic_unclaimed[16];
static uint16_t pic_dead;                     /* lines masked for good (stuck) */

static uint64_t rdmsr64(uint32_t m)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
    return (uint64_t)hi << 32 | lo;
}

static uint64_t gate_addr(int v)
{
    uint64_t g0 = idt_table[v * 2], g1 = idt_table[v * 2 + 1];
    return (g0 & 0xFFFF) | ((g0 >> 48) & 0xFFFF) << 16 | (g1 & 0xFFFFFFFFull) << 32;
}
/* an interrupt gate (DPL 0, IST 0, kernel CS) to the stub's alias */
static void set_gate(int v, uint64_t addr)
{
    idt_table[v * 2 + 1] = addr >> 32;
    __asm__ volatile ("" ::: "memory");
    idt_table[v * 2] = (addr & 0xFFFF) | (uint64_t)0x08 << 16 | (uint64_t)0x8E << 40 | ((addr >> 16) & 0xFFFF) << 48;
}

static void pic_mask(int line, int on)
{
    uint16_t port = line < 8 ? 0x21 : 0xA1;
    uint8_t bit = (uint8_t)(1u << (line & 7));
    uint64_t f = kirq_save();
    uint8_t m = inb(port);
    outb(port, on ? (uint8_t)(m | bit) : (uint8_t)(m & ~bit));
    kirq_restore(f);
}

static int irq_poll(void *arg);
static void irq_gone(struct module *m, int handover);
static struct ptext_file irqs_file;

/* the first irq_request: can we take interrupts at all? */
static int setup(void)
{
    if (ready >= 0) return ready;
    ready = 0;
    /* the stubs write irq_pending through the entry area's alias: only
     * once uentry_init has moved the gates there (it maps the alias) */
    if (gate_addr(0x40) < 0xFFFFFFFF80000000ull) {
        klog(KLOG_WARN, "irq: the entry area is not set up: no device interrupts (polling)");
        return 0;
    }
    uint64_t ab = rdmsr64(0x1B);
    volatile uint32_t *lapic = smp_lapic_base();
    if (!(ab & 0x100))
        klog(KLOG_WARN, "irq: not on the boot CPU: no MSI");
    else if ((ab & 0xC00) != 0x800 || !lapic)
        klog(KLOG_WARN, "irq: the local APIC is not in xAPIC mode (base %llx): no MSI", (unsigned long long)ab);
    else {
        bsp_apic = (uint8_t)(lapic[0x20 / 4] >> 24);
        msi_ok = 1;
    }
    static volatile uint64_t at;                /* through memory: a folded "symbol - 2 GiB" overflows PC32 */
    at = (uint64_t)(uintptr_t)&irq_pending;
    pend = (volatile uint32_t *)(uintptr_t)(at - ALIAS_DELTA);
    *pend = 0;
    for (int i = 0; i < IRQ_NMSI; i++)
        set_gate(IRQ_MSI_BASE + i, irq_stub_addrs[i] - ALIAS_DELTA);
    if (kloop_add("irq", irq_poll, 0)) return 0;
    mod_on_gone(irq_gone);
    ptext_add(&irqs_file, 0);
    ready = 1;
    klog(KLOG_INFO, "irq: device interrupts ready (MSI %s, CPU 0 APIC id %u; 8259 lines 5 9 10 11)",
         msi_ok ? "on" : "off", bsp_apic);
    return 1;
}

static int new_src(void)
{
    for (int i = 0; i < IRQ_NSRC; i++) if (!src[i].used) return i;
    return -1;
}

static int dev_shared(const struct pci_dev *d, int except)
{
    for (int i = 0; i < IRQ_NSRC; i++)
        if (i != except && src[i].used && src[i].d == d) return 1;
    return 0;
}

static void cmd_intx(const struct pci_dev *d, int disable)
{
    uint16_t c = pci_read16(d, 0x04);
    c = disable ? (uint16_t)(c | 0x400) : (uint16_t)(c & ~0x400);
    pci_write16(d, 0x04, c);
}

static uint32_t msi_addr(void) { return 0xFEE00000u | (uint32_t)bsp_apic << 12; }   /* fixed, physical */

static int msi_on(const struct pci_dev *d, int vec)
{
    int c = pci_find_cap(d, PCI_CAP_MSI);
    if (!c) return -ENODEV;
    uint16_t ctl = pci_read16(d, (uint16_t)(c + 2));
    pci_write16(d, (uint16_t)(c + 2), (uint16_t)(ctl & ~0x71u));   /* off, one vector */
    pci_write32(d, (uint16_t)(c + 4), msi_addr());
    if (ctl & 0x80) {                                                /* 64-bit address */
        pci_write32(d, (uint16_t)(c + 8), 0);
        pci_write16(d, (uint16_t)(c + 12), (uint16_t)vec);           /* edge, fixed */
        if (ctl & 0x100) pci_write32(d, (uint16_t)(c + 16), 0);      /* per-vector mask: unmasked */
    } else {
        pci_write16(d, (uint16_t)(c + 8), (uint16_t)vec);
        if (ctl & 0x100) pci_write32(d, (uint16_t)(c + 12), 0);
    }
    cmd_intx(d, 1);
    pci_write16(d, (uint16_t)(c + 2), (uint16_t)((ctl & ~0x70u) | 1));
    if (!(pci_read16(d, (uint16_t)(c + 2)) & 1)) return -EIO;
    return 0;
}

static void msi_off(const struct pci_dev *d)
{
    int c = pci_find_cap(d, PCI_CAP_MSI);
    if (c) pci_write16(d, (uint16_t)(c + 2), (uint16_t)(pci_read16(d, (uint16_t)(c + 2)) & ~1u));
}

static volatile uint32_t *msix_table(const struct pci_dev *d, int c, int *n)
{
    uint16_t ctl = pci_read16(d, (uint16_t)(c + 2));
    uint32_t t = pci_read32(d, (uint16_t)(c + 4));
    int bir = (int)(t & 7);
    if (bir > 5 || d->bar_io[bir] || !d->bar[bir]) return 0;
    volatile uint8_t *b = (volatile uint8_t *)pci_map_bar(d, bir);
    if (!b) return 0;
    *n = (ctl & 0x7FF) + 1;
    return (volatile uint32_t *)(b + (t & ~7u));
}

static int msix_on(const struct pci_dev *d, int vec)
{
    int c = pci_find_cap(d, PCI_CAP_MSIX), n = 0;
    if (!c) return -ENODEV;
    uint16_t ctl = pci_read16(d, (uint16_t)(c + 2));
    pci_write16(d, (uint16_t)(c + 2), (uint16_t)((ctl & ~0x8000u) | 0x4000u));    /* off, function masked */
    volatile uint32_t *tb = msix_table(d, c, &n);
    if (!tb) return -ENODEV;
    for (int i = 0; i < n && i < 2048; i++) tb[i * 4 + 3] |= 1;                    /* every entry masked */
    tb[0] = msi_addr();
    tb[1] = 0;
    tb[2] = (uint32_t)vec;
    tb[3] &= ~1u;                                                                   /* entry 0 unmasked */
    cmd_intx(d, 1);
    pci_write16(d, (uint16_t)(c + 2), (uint16_t)((ctl & ~0x4000u) | 0x8000u));    /* on, function unmasked */
    if (!(pci_read16(d, (uint16_t)(c + 2)) & 0x8000)) return -EIO;
    return 0;
}

static void msix_off(const struct pci_dev *d)
{
    int c = pci_find_cap(d, PCI_CAP_MSIX);
    if (c) pci_write16(d, (uint16_t)(c + 2), (uint16_t)(pci_read16(d, (uint16_t)(c + 2)) & ~0x8000u));
}

static int line_ok(int l) { return l == 5 || l == 9 || l == 10 || l == 11; }
static int line_users(int l, int except)
{
    int k = 0;
    for (int i = 0; i < IRQ_NSRC; i++)
        if (i != except && src[i].used && src[i].kind == IRQ_KIND_INTX && src[i].n == l) k++;
    return k;
}

static void devname(const struct pci_dev *d, char *b, size_t cap)
{
    ksnprintf(b, cap, "%02x:%02x.%u", d->bus, d->dev, d->fn);
}

int irq_request(const struct pci_dev *d, irq_ack_fn ack, void *arg, const char *name,
                struct module *owner, unsigned flags)
{
    char dn[16];
    if (!d || !ack) return -EINVAL;
    if (!name) name = "?";
    devname(d, dn, sizeof dn);
    if (setup() != 1) return -ENODEV;
    int h = new_src();
    if (h < 0) {
        klog(KLOG_WARN, "irq: %s %s FAILED: no free source (polling)", name, dn);
        return -ENOSPC;
    }
    struct irq_src *s = &src[h];
    memset(s, 0, sizeof *s);
    strlcpy(s->name, name, sizeof s->name);
    s->d = d; s->ack = ack; s->arg = arg; s->owner = owner;
    int r = -ENODEV;
    if (msi_ok && (~msi_used & 0xFFFF)) {
        int n = 0;
        while (msi_used & (1u << n)) n++;
        if (!(flags & IRQ_F_NO_MSI) && pci_find_cap(d, PCI_CAP_MSI)) {
            r = msi_on(d, IRQ_MSI_BASE + n);
            if (r) { msi_off(d); klog(KLOG_WARN, "irq: %s %s: MSI did not turn on (%d)", name, dn, r); }
            else s->kind = IRQ_KIND_MSI;
        }
        if (r && !(flags & IRQ_F_NO_MSIX) && pci_find_cap(d, PCI_CAP_MSIX)) {
            r = msix_on(d, IRQ_MSI_BASE + n);
            if (r) { msix_off(d); klog(KLOG_WARN, "irq: %s %s: MSI-X did not turn on (%d)", name, dn, r); }
            else s->kind = IRQ_KIND_MSIX;
        }
        if (!r) {
            s->n = n;
            msi_used |= 1u << n;
            __atomic_fetch_and(pend, ~(1u << n), __ATOMIC_SEQ_CST);
            s->used = 1;
            s->t0 = clock_ms() | 1;
            klog(KLOG_INFO, "irq: %s %s %s vector %#x to CPU 0 (APIC id %u)", name, dn,
                 s->kind == IRQ_KIND_MSI ? "MSI" : "MSI-X", IRQ_MSI_BASE + n, bsp_apic);
            return h;
        }
    }
    int l = d->irq_line;
    if (!(flags & IRQ_F_NO_INTX) && d->irq_pin && line_ok(l) && !(pic_dead & (1u << l))) {
        if (!line_users(l, -1)) {
            if (!(inb(l < 8 ? 0x21 : 0xA1) & (1u << (l & 7)))) {
                klog(KLOG_WARN, "irq: %s %s FAILED: line %d is already in use (polling)", name, dn, l);
                return -EBUSY;
            }
            pic_gate[l][0] = idt_table[(0x20 + l) * 2];
            pic_gate[l][1] = idt_table[(0x20 + l) * 2 + 1];
            set_gate(0x20 + l, irq_stub_addrs[16 + l] - ALIAS_DELTA);
        }
        cmd_intx(d, 0);
        s->kind = IRQ_KIND_INTX;
        s->n = l;
        s->used = 1;
        s->t0 = clock_ms() | 1;
        pic_unclaimed[l] = 0;
        __atomic_fetch_and(pend, ~(1u << (16 + l)), __ATOMIC_SEQ_CST);
        pic_mask(l, 0);
        klog(KLOG_INFO, "irq: %s %s legacy line %d (8259, pin %c)", name, dn, l, 'A' + d->irq_pin - 1);
        return h;
    }
    klog(KLOG_INFO, "irq: %s %s: no MSI%s, no usable legacy line (pin %d line %d): polling", name, dn,
         msi_ok ? "/MSI-X" : " (APIC)", d->irq_pin, l);
    return -ENODEV;
}

static void src_free(int h, const char *why)
{
    struct irq_src *s = &src[h];
    if (!s->used) return;
    s->used = 0;
    if (s->kind == IRQ_KIND_MSI || s->kind == IRQ_KIND_MSIX) {
        if (!dev_shared(s->d, h)) {
            if (s->kind == IRQ_KIND_MSI) msi_off(s->d);
            else msix_off(s->d);
        }
        msi_used &= ~(1u << s->n);
    } else if (s->kind == IRQ_KIND_INTX && !line_users(s->n, h)) {
        int l = s->n;
        pic_mask(l, 1);
        idt_table[(0x20 + l) * 2 + 1] = pic_gate[l][1];
        idt_table[(0x20 + l) * 2] = pic_gate[l][0];
    }
    klog(KLOG_INFO, "irq: %s released (%s, %u interrupts)", s->name, why, s->count);
}

void irq_free(int h)
{
    if (h < 0 || h >= IRQ_NSRC) return;
    src_free(h, "freed");
}


static void irq_gone(struct module *m, int handover)
{
    (void)handover;
    for (int i = 0; i < IRQ_NSRC; i++)
        if (src[i].used && src[i].owner == m) src_free(i, "its module went away");
}

static int call_ack(struct irq_src *s)
{
    s->count++;
    if (s->t0) {
        klog(KLOG_INFO, "irq: %s first interrupt %llu ms after setup", s->name,
             (unsigned long long)(clock_ms() - (s->t0 & ~1ull)));
        s->t0 = 0;
    }
    int r = (int)mod_call(s->owner, (const void *)(uintptr_t)s->ack, (long)(uintptr_t)s->arg, 0, 0, 0);
    if (r > 0) { s->claimed++; return 1; }
    return 0;
}

/* telefix: changes whenever a device interrupt came (module.c runs the add-ons' pollers at once then, not at the next tick) */
static uint32_t irq_wakes;
uint32_t irq_activity(void)
{
    return irq_wakes + (pend && __atomic_load_n(pend, __ATOMIC_RELAXED) ? 1 : 0);
}

/* the main loop's half: acks, 8259 lines unmasked again */
static int irq_poll(void *arg)
{
    (void)arg;
    uint32_t p = __atomic_exchange_n(pend, 0, __ATOMIC_SEQ_CST);
    if (!p) return 0;
    irq_wakes++;
    for (int i = 0; i < IRQ_NSRC; i++) {
        struct irq_src *s = &src[i];
        if (s->used && (s->kind == IRQ_KIND_MSI || s->kind == IRQ_KIND_MSIX) && (p & (1u << s->n)))
            call_ack(s);
    }
    for (int l = 0; l < 16; l++) {
        if (!(p & (1u << (16 + l)))) continue;
        int users = 0, claimed = 0;
        for (int i = 0; i < IRQ_NSRC; i++) {
            struct irq_src *s = &src[i];
            if (!s->used || s->kind != IRQ_KIND_INTX || s->n != l) continue;
            users++;
            claimed |= call_ack(s);
        }
        if (!users) continue;                         /* freed meanwhile: stays masked */
        if (claimed) pic_unclaimed[l] = 0;
        else if (++pic_unclaimed[l] >= IRQ_STUCK) {
            pic_dead |= (uint16_t)(1u << l);
            klog(KLOG_WARN, "irq: line %d is stuck (%d unclaimed interrupts in a row): masked, back to polling",
                 l, IRQ_STUCK);
            for (int i = 0; i < IRQ_NSRC; i++)
                if (src[i].used && src[i].kind == IRQ_KIND_INTX && src[i].n == l) src_free(i, "stuck line");
            continue;
        }
        pic_mask(l, 0);
    }
    return 0;
}

/* /proc/irqs, for the irqstat command (user/sys/irqstat.c): "name device kind vector interrupts claimed", then
 * "stuck <mask>" when lines were masked for good */
static void irqs_text(struct ptext *t)
{
    for (int i = 0; i < IRQ_NSRC; i++) {
        struct irq_src *s = &src[i];
        char dn[16];
        if (!s->used) continue;
        devname(s->d, dn, sizeof dn);
        ptext_printf(t, "%s %s %d %d %u %u\n", s->name, dn, s->kind,
                     s->n + (s->kind == IRQ_KIND_INTX ? 0x20 : IRQ_MSI_BASE), s->count, s->claimed);
    }
    if (pic_dead) ptext_printf(t, "stuck %u\n", pic_dead);
}
static struct ptext_file irqs_file = { "/proc/irqs", irqs_text, 0, 0 };
