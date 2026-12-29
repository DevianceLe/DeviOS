/* acpi_res.c -- part of i2c-hid (i2c_hid_mod.c includes it right after ../power/aml.c, acpi.ko's AML interpreter, which
 * this add-on compiles in for itself): what i2c-hid asks the firmware's ACPI tables.
 *
 *   ar_tables   the DSDT (from the FADT) and every SSDT the XSDT (else the RSDT) lists, as acpi.ko finds them
 *   ar_io_*     the interpreter's access to the machine: memory, ports (ACPICA's protected ones dropped, as Linux),
 *               PCI configuration space.  In probe mode (aml_set_probe) nothing is written, no port is read, and
 *               memory is read only below the PCI windows (no device register: some clear when read)
 *   ar_eval     a method or name with typed arguments (integers, a buffer, an empty package): what _DSM needs and
 *               aml_call does not have; the result as an integer, a string or a buffer
 *   ar_has_id   a device's _HID or _CID (a string, an EISA id, or a package of them) against a list of ids
 *   ar_walk     every device of the namespace
 *   ar_crs      a resource template: Memory32Fixed, IRQ / Extended IRQ, I2cSerialBusV2, GpioInt
 *
 * The AML is the firmware's: everything it says is checked before use (lengths, offsets, the strings' ends). */

/* ------------------------------------------------------------------ the machine, for the interpreter */
struct ar_io {
    int probe;
    uint64_t mmio_lo;           /* probe mode reads no memory from here up (the lowest 32-bit memory BAR) */
    uint64_t mapped;            /* above 4 GiB: the 2 MiB page last mapped */
    uint32_t dropped, writes;
};

static const uint16_t ar_ports[][2] = { { 0x00, 0x0F }, { 0x20, 0x21 }, { 0x40, 0x43 }, { 0x48, 0x4B }, { 0x70, 0x71 },
    { 0x74, 0x76 }, { 0x81, 0x83 }, { 0x87, 0x87 }, { 0x89, 0x8B }, { 0x8F, 0x8F }, { 0x90, 0x92 },
    { 0xA0, 0xA1 }, { 0xC0, 0xDF }, { 0x4D0, 0x4D1 }, { 0xCF8, 0xCFF } };
static int ar_prot(uint64_t p)
{
    for (unsigned i = 0; i < sizeof ar_ports / sizeof ar_ports[0]; i++) if (p >= ar_ports[i][0] && p <= ar_ports[i][1]) return 1;
    return 0;
}

static uint32_t ar_rd32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t ar_rd64(const volatile uint8_t *p) { return ar_rd32(p) | (uint64_t)ar_rd32(p + 4) << 32; }
static int ar_sig(const volatile uint8_t *p, const char *s) { return p[0] == s[0] && p[1] == s[1] && p[2] == s[2] && p[3] == s[3]; }

#ifndef AR_NO_MACHINE           /* the PC's test gives its own: the tables from files */
static volatile void *ar_mem(struct ar_io *s, uint64_t addr, int bytes)
{
    if (addr + (uint64_t)bytes > ((uint64_t)1 << 32)) {
        if (s->probe) return 0;
        uint64_t page = addr & ~(uint64_t)0x1FFFFF;
        if (page != s->mapped || ((addr + (uint64_t)bytes - 1) & ~(uint64_t)0x1FFFFF) != page) {
            if (mem_map_mmio(addr, (uint64_t)bytes)) return 0;
            s->mapped = page;
        }
    } else if (s->probe && (addr < 0x1000 || addr + (uint64_t)bytes > s->mmio_lo)) return 0;
    return (volatile void *)(uintptr_t)addr;
}

static int ar_rd(void *h, int space, uint64_t addr, int bits, uint64_t *v)
{
    struct ar_io *s = h;
    int n = bits / 8;
    *v = 0;
    if (space == AML_SPACE_MEM) {
        volatile void *p = ar_mem(s, addr, n);
        if (!p) return -1;
        if (n == 1) *v = *(volatile uint8_t *)p;
        else if (n == 2) *v = *(volatile uint16_t *)p;
        else if (n == 4) *v = *(volatile uint32_t *)p;
        else *v = *(volatile uint64_t *)p;
        return 0;
    }
    if (space == AML_SPACE_IO) {
        if (s->probe || addr + (uint64_t)n > 0x10000) return -1;
        for (int i = 0; i < n; i++) {
            if (ar_prot(addr + (uint64_t)i)) { s->dropped++; continue; }
            *v |= (uint64_t)inb((uint16_t)(addr + (uint64_t)i)) << (8 * i);
        }
        return 0;
    }
    if (space == AML_SPACE_PCI) {
        struct pci_dev d;
        memset(&d, 0, sizeof d);
        d.bus = (uint8_t)(addr >> 20);
        d.dev = (uint8_t)((addr >> 15) & 31);
        d.fn = (uint8_t)((addr >> 12) & 7);
        uint16_t off = (uint16_t)(addr & 0xFFF);
        if (n == 1) *v = pci_read8(&d, off);
        else if (n == 2) *v = pci_read16(&d, off);
        else if (n == 4) *v = pci_read32(&d, off);
        else return -1;
        return 0;
    }
    return -1;
}

static int ar_wr(void *h, int space, uint64_t addr, int bits, uint64_t v)
{
    struct ar_io *s = h;
    int n = bits / 8;
    if (s->probe) return -1;
    s->writes++;
    if (space == AML_SPACE_MEM) {
        volatile void *p = ar_mem(s, addr, n);
        if (!p) return -1;
        if (n == 1) *(volatile uint8_t *)p = (uint8_t)v;
        else if (n == 2) *(volatile uint16_t *)p = (uint16_t)v;
        else if (n == 4) *(volatile uint32_t *)p = (uint32_t)v;
        else *(volatile uint64_t *)p = v;
        return 0;
    }
    if (space == AML_SPACE_IO) {
        if (addr + (uint64_t)n > 0x10000) return -1;
        for (int i = 0; i < n; i++) {
            if (ar_prot(addr + (uint64_t)i)) { s->dropped++; continue; }
            outb((uint16_t)(addr + (uint64_t)i), (uint8_t)(v >> (8 * i)));
        }
        return 0;
    }
    if (space == AML_SPACE_PCI) {
        struct pci_dev d;
        memset(&d, 0, sizeof d);
        d.bus = (uint8_t)(addr >> 20);
        d.dev = (uint8_t)((addr >> 15) & 31);
        d.fn = (uint8_t)((addr >> 12) & 7);
        uint16_t off = (uint16_t)(addr & 0xFFF);
        if (n == 1) pci_write8(&d, off, (uint8_t)v);
        else if (n == 2) pci_write16(&d, off, (uint16_t)v);
        else if (n == 4) pci_write32(&d, off, (uint32_t)v);
        else return -1;
        return 0;
    }
    return -1;
}

static void ar_stall(void *h, uint32_t us) { (void)h; delay_us(us); }
static void *ar_alloc(void *h, size_t n) { (void)h; return kmalloc(n); }
static void ar_release(void *h, void *p) { (void)h; kmfree(p); }

/* the lowest 32-bit memory BAR: probe mode reads memory below it only */
static uint64_t ar_mmio_lo(void)
{
    uint64_t lo = 0xFEC00000u;
    for (int i = 0; pci_get(i); i++) {
        const struct pci_dev *d = pci_get(i);
        for (int b = 0; b < 6; b++)
            if (d->bar_size[b] && !d->bar_io[b] && d->bar[b] && d->bar[b] < lo) lo = d->bar[b];
    }
    return lo;
}

/* ------------------------------------------------------------------ the tables */

static const volatile uint8_t *ar_rsdp_scan(uint32_t from, uint32_t to)
{
    for (uint32_t a = from; a + 20 <= to; a += 16) {
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)a;
        if (!ar_sig(p, "RSD ") || !ar_sig(p + 4, "PTR ")) continue;
        uint8_t sum = 0;
        for (int i = 0; i < 20; i++) sum = (uint8_t)(sum + p[i]);
        if (!sum) return p;
    }
    return 0;
}

/* the DSDT and the SSDTs, as acpi.ko's s5_tables finds them: their count */
static int ar_tables(const uint8_t **list, uint32_t *lens, int cap)
{
    uint32_t ebda = (uint32_t)(*(volatile uint16_t *)0x40E) << 4;
    const volatile uint8_t *rsdp = 0;
    if (ebda >= 0x80000 && ebda < 0xA0000) rsdp = ar_rsdp_scan(ebda, ebda + 1024);
    if (!rsdp) rsdp = ar_rsdp_scan(0xE0000, 0x100000);
    if (!rsdp) return 0;
    uint64_t x = rsdp[15] >= 2 ? ar_rd64(rsdp + 24) : 0;
    int wide = x && x < ((uint64_t)1 << 32) && ar_sig((const volatile uint8_t *)(uintptr_t)x, "XSDT");
    uint64_t root = wide ? x : ar_rd32(rsdp + 16);
    if (!root || root >= ((uint64_t)1 << 32)) return 0;
    const volatile uint8_t *rt = (const volatile uint8_t *)(uintptr_t)root;
    uint32_t rlen = ar_rd32(rt + 4);
    if (rlen < 36 || rlen > 65536) return 0;
    uint32_t cnt = (rlen - 36) / (wide ? 8 : 4);
    int n = 1;                                      /* list[0]: the DSDT */
    list[0] = 0;
    for (uint32_t i = 0; i < cnt && n < cap; i++) {
        uint64_t t = wide ? ar_rd64(rt + 36 + 8 * i) : ar_rd32(rt + 36 + 4 * i);
        if (!t || t >= ((uint64_t)1 << 32)) continue;
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)t;
        uint32_t len = ar_rd32(p + 4);
        if (ar_sig(p, "FACP") && len >= 44 && !list[0]) {
            uint64_t d = len >= 148 ? ar_rd64(p + 140) : 0;
            if (!d) d = ar_rd32(p + 40);
            if (d && d < ((uint64_t)1 << 32) && ar_sig((const volatile uint8_t *)(uintptr_t)d, "DSDT")) {
                list[0] = (const uint8_t *)(uintptr_t)d;
                lens[0] = ar_rd32(list[0] + 4);
            }
            continue;
        }
        if (!ar_sig(p, "SSDT") || len < 36 || len > (16u << 20)) continue;
        list[n] = (const uint8_t *)(uintptr_t)t;
        lens[n++] = len;
    }
    if (!list[0]) return 0;
    return n;
}
#endif /* AR_NO_MACHINE */

/* ------------------------------------------------------------------ typed evaluation */
#define AR_INT 1
#define AR_STR 2
#define AR_BUF 3
#define AR_PKG 4
#define AR_VAL_MAX 512

struct ar_val { int t; uint64_t i; uint32_t len; uint8_t b[AR_VAL_MAX + 1]; };
struct ar_arg { int t; uint64_t i; const uint8_t *b; uint32_t len; };

static void ar_out(struct aml *a, const struct av *res, struct ar_val *out)
{
    struct av v;
    deref(a, res, &v);
    memset(out, 0, sizeof *out);
    if (v.t == AV_INT) { out->t = AR_INT; out->i = v.i; return; }
    if ((v.t == AV_STR || v.t == AV_BUF) && v.o) {
        out->t = v.t == AV_STR ? AR_STR : AR_BUF;
        out->len = v.o->len > AR_VAL_MAX ? AR_VAL_MAX : v.o->len;
        memcpy(out->b, v.o->b, out->len);
        out->b[out->len] = 0;
        return;
    }
    if (v.t == AV_PKG && v.o) { out->t = AR_PKG; out->len = v.o->len; }
}

/* path under scope (0: the root): a method run with argc typed arguments, or a named value.  1 done (*out), 0 absent,
 * -1 failed (aml_why) */
static int ar_eval(struct aml *a, struct aml_node *scope, const char *path, int argc, const struct ar_arg *argv,
                   struct ar_val *out)
{
    memset(out, 0, sizeof *out);
    struct aml_node *n = find_text(a, scope, path);
    if (!n) return 0;
    const uint8_t *spc = a->pc, *slim = a->lim;
    reset_run(a);
    struct av res;
    v_int(&res, 0);
    if (n->type == NT_METHOD) {
        struct av args[7];
        int k = n->mflags & 7;
        for (int i = 0; i < 7; i++) {
            v_int(&args[i], 0);
            if (i >= argc || i >= k) continue;
            if (argv[i].t == AR_INT) v_int(&args[i], argv[i].i);
            else if (argv[i].t == AR_BUF && !v_obj(a, &args[i], AV_BUF, argv[i].len)) am_copy(args[i].o->b, argv[i].b, argv[i].len);
            else if (argv[i].t == AR_PKG) v_obj(a, &args[i], AV_PKG, 0);
        }
        call(a, n, args, k, &res);
    } else if (n->type == NT_NAME) res = n->val;
    else { struct av r; ref_node(&r, n); deref(a, &r, &res); }
    a->pc = spc;
    a->lim = slim;
    if (a->err) return -1;
    ar_out(a, &res, out);
    return a->err ? -1 : 1;
}

/* a child object's value (no arguments): 1, 0 absent, -1 failed */
static int ar_child(struct aml *a, struct aml_node *dev, const char *name, struct ar_val *out)
{
    if (!child_of(dev, seg32((const uint8_t *)name))) { memset(out, 0, sizeof *out); return 0; }
    return ar_eval(a, dev, name, 0, 0, out);
}

/* an EISA id (_HID 0x0B03D041 = "PNP030B") as text */
static void ar_eisa(uint32_t v, char *s)
{
    uint16_t m = (uint16_t)((v & 0xFF) << 8 | (v >> 8 & 0xFF));
    static const char hx[] = "0123456789ABCDEF";
    s[0] = (char)('@' + ((m >> 10) & 31));
    s[1] = (char)('@' + ((m >> 5) & 31));
    s[2] = (char)('@' + (m & 31));
    s[3] = hx[(v >> 20) & 15]; s[4] = hx[(v >> 16) & 15];
    s[5] = hx[(v >> 28) & 15]; s[6] = hx[(v >> 24) & 15];
    s[7] = 0;
}

static int ar_id_in(const char *id, const char *const *ids)
{
    for (int i = 0; ids[i]; i++) if (!strcmp(id, ids[i])) return 1;
    return 0;
}

/* one id value (a string or an EISA integer) into text; 0 when it is neither */
static int ar_id_text(struct aml *a, const struct av *in, char *s, int cap)
{
    struct av v;
    deref(a, in, &v);
    if (v.t == AV_INT) { ar_eisa((uint32_t)v.i, s); return 1; }
    if (v.t == AV_STR && v.o) {
        int n = (int)v.o->len < cap - 1 ? (int)v.o->len : cap - 1;
        memcpy(s, v.o->b, (size_t)n);
        s[n] = 0;
        return 1;
    }
    return 0;
}

/* the device's _HID into hid (for the log; "" when none); 1 when _HID or one of its _CIDs is in ids */
static int ar_has_id(struct aml *a, struct aml_node *dev, const char *const *ids, char *hid, int cap)
{
    int hit = 0;
    char s[16];
    hid[0] = 0;
    const char *names[2] = { "_HID", "_CID" };
    for (int k = 0; k < 2; k++) {
        if (!child_of(dev, seg32((const uint8_t *)names[k]))) continue;
        const uint8_t *spc = a->pc, *slim = a->lim;
        reset_run(a);
        struct av res, r;
        struct aml_node *n = child_of(dev, seg32((const uint8_t *)names[k]));
        if (n->type == NT_METHOD) call(a, n, 0, 0, &res);
        else if (n->type == NT_NAME) res = n->val;
        else { a->pc = spc; a->lim = slim; continue; }
        a->pc = spc;
        a->lim = slim;
        if (a->err) { a->err = 0; continue; }
        deref(a, &res, &r);
        if (r.t == AV_PKG && r.o) {
            for (uint32_t i = 0; i < r.o->len && i < 16; i++)
                if (ar_id_text(a, &r.o->e[i], s, sizeof s) && ar_id_in(s, ids)) hit = 1;
        } else if (ar_id_text(a, &r, s, sizeof s)) {
            if (!k) strlcpy(hid, s, (size_t)cap);
            if (ar_id_in(s, ids)) hit = 1;
        }
        a->err = 0;
    }
    return hit;
}

/* every device below n, depth first */
static void ar_walk(struct aml *a, struct aml_node *n, int depth, void (*fn)(struct aml *a, struct aml_node *dev, void *ctx),
                    void *ctx)
{
    if (depth > 12) return;
    for (struct aml_node *c = n->child; c; c = c->next) {
        if (c->type == NT_DEVICE) fn(a, c, ctx);
        if (c->child && (c->type == NT_DEVICE || c->type == NT_SCOPE)) ar_walk(a, c, depth + 1, fn, ctx);
    }
}

/* ------------------------------------------------------------------ resource templates */
#define AR_SRC_MAX 48
struct ar_res {
    uint64_t mem;               /* the first Memory32Fixed / Memory32 */
    uint32_t mem_len;
    int irq;                    /* the first IRQ or Extended IRQ, -1 none */
    int i2c;                    /* an I2cSerialBus */
    uint16_t i2c_addr;
    uint32_t i2c_speed;
    uint8_t i2c_10bit;
    char i2c_src[AR_SRC_MAX];
    int gpio;                   /* a GpioInt */
    uint16_t gpio_pin, gpio_flags;   /* flags: bit 0 edge (else level), bits 1-2 active 0 high, 1 low, 2 both */
    uint8_t gpio_pull;          /* 0 default, 1 up, 2 down, 3 none */
    char gpio_src[AR_SRC_MAX];
};

static uint16_t ar_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* a NUL-ended string at off inside a descriptor of len bytes */
static void ar_str(const uint8_t *d, uint32_t len, uint32_t off, char *out)
{
    out[0] = 0;
    if (off >= len) return;
    uint32_t k = 0;
    while (off + k < len && d[off + k] && k < AR_SRC_MAX - 1) { out[k] = (char)d[off + k]; k++; }
    out[k] = 0;
}

/* Reads a resource template: 1 (r filled with what it has), 0 malformed */
static int ar_crs(const uint8_t *b, uint32_t n, struct ar_res *r)
{
    memset(r, 0, sizeof *r);
    r->irq = -1;
    for (uint32_t i = 0; i < n; ) {
        uint8_t t = b[i];
        if (!(t & 0x80)) {                                  /* small item */
            uint32_t len = t & 7, tag = (t >> 3) & 15;
            if (i + 1 + len > n) return 0;
            if (tag == 15) return 1;                        /* End Tag */
            if (tag == 4 && len >= 2 && r->irq < 0) {       /* IRQ: a mask */
                uint16_t m = ar_le16(b + i + 1);
                for (int q = 0; q < 16; q++) if (m & (1 << q)) { r->irq = q; break; }
            }
            i += 1 + len;
            continue;
        }
        if (i + 3 > n) return 0;
        uint32_t len = ar_le16(b + i + 1), type = t & 0x7F;
        if (i + 3 + len > n) return 0;
        const uint8_t *d = b + i;                           /* the descriptor, from its tag byte */
        uint32_t dl = 3 + len;
        if (type == 0x06 && len >= 9 && !r->mem) {          /* Memory32Fixed */
            r->mem = ar_rd32(d + 4);
            r->mem_len = ar_rd32(d + 8);
        } else if (type == 0x05 && len >= 17 && !r->mem) {  /* Memory32: minimum, length */
            r->mem = ar_rd32(d + 4);
            r->mem_len = ar_rd32(d + 16);
        } else if (type == 0x09 && len >= 6 && r->irq < 0 && d[4]) {   /* Extended IRQ */
            r->irq = (int)ar_rd32(d + 5);
        } else if (type == 0x0E && len >= 12 && d[5] == 1 && !r->i2c) { /* Serial bus: I2C */
            uint32_t tdl = ar_le16(d + 10);
            if (tdl >= 6 && 12 + tdl <= dl) {
                r->i2c = 1;
                r->i2c_10bit = (uint8_t)(d[7] & 1);
                r->i2c_speed = ar_rd32(d + 12);
                r->i2c_addr = ar_le16(d + 16);
                ar_str(d, dl, 12 + tdl, r->i2c_src);
            }
        } else if (type == 0x0C && len >= 20 && d[4] == 0 && !r->gpio) { /* GPIO connection, interrupt */
            uint32_t pt = ar_le16(d + 14), src = ar_le16(d + 17), vend = ar_le16(d + 19);
            uint32_t pins_end = src > pt ? src : vend > pt ? vend : dl;
            if (pt >= 23 && pt + 2 <= dl && pt + 2 <= pins_end) {
                r->gpio = 1;
                r->gpio_flags = ar_le16(d + 7);
                r->gpio_pull = d[9];
                r->gpio_pin = ar_le16(d + pt);
                ar_str(d, dl, src, r->gpio_src);
            }
        }
        i += dl;
    }
    return 1;
}
