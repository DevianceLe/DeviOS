// SPDX-License-Identifier: MIT
/* nvdv_acpi.c -- what NVIDIA's core asks of the machine's ACPI firmware: is this a notebook, is it on mains power, and the
 * firmware's _DSM methods for the card, which hold a laptop's own power budget (NVPCF: the configurable TGP and Dynamic
 * Boost; GPS, NVIDIA's "platform request handler"; NBCI).
 *
 * THE GUIDE is NVIDIA's own Linux layer of 620.85.02, open-gpu-kernel-modules (MIT): kernel-open/nvidia/nv-acpi.c
 * (nv_acpi_dsm_method, nv_acpi_evaluate_dsm_method and its nv_acpi_extract_* for the answer, nv_acpi_get_powersource,
 * nv_acpi_is_battery_present, nv_acpi_d3cold_dsm_for_upstream_port) and nv.c (nv_is_chassis_notebook).  The answers have
 * the same form as there.  The AML runs in acpi.ko's interpreter, kernel/addons/power/aml.c, compiled in here as sensors.ko
 * does, on the DSDT and SSDTs that hwfacts.ko shows in /sys/firmware/acpi/tables/.  No EmbeddedControl space (sensors.ko
 * is the one that talks to the controller; two would interleave on its ports).
 *
 * WHAT EACH HOOK ANSWERS
 *   nv_is_chassis_notebook      SMBIOS's chassis type 9 or 10 (Linux's rule); with no SMBIOS (DeviOS's EFI start on the
 *                               ASUS laptops has none) the FADT's preferred power profile "Mobile"
 *   nv_acpi_is_battery_present  a device whose _BIX or _BIF says "rechargeable" (Linux's rule)
 *   nv_acpi_get_powersource     _PSR of the AC adapter (_HID ACPI0003, else any device with a _PSR): 1 mains
 *   nv_acpi_dsm_method          _DSM of the card's own node (found by its PCI address), or \_SB.NPCF._DSM for NVPCF
 *   nv_acpi_d3cold_dsm_...      _DSM of the node above the card's (its bridge), Arg3 an integer
 *   nv_acpi_methods_init        finds the nodes and says in one log line what is there; NVIF and WMMX are not offered
 * A DESKTOP (SMBIOS chassis desktop, tower ... or the FADT's Desktop, Workstation or a server) never gets a namespace:
 * "not a notebook, no battery, on mains", and every _DSM "not supported", as before this file.
 *
 * NOTHING IS WRITTEN.  Every write the firmware's code makes to a region (memory, I/O ports, PCI configuration) is refused,
 * and that evaluation stops: the driver gets "failed" for it, as it did from the stubs.  Its reads go through (memory
 * below 4 GiB, ports but ACPICA's protected ones, PCI configuration); names inside the namespace may change, as they
 * would under Linux.  So the firmware can hand over its tables and figures, and cannot switch the card off (JT, NVHG,
 * GPS's power control), move the CPU's limits (NVPCF 9, GPS's PPL/TRL/PPM/PPC sets: the owner allows no power-limit
 * changes) or send the processor's SMU a power-source message (ASUS's _PSR does through AMD's ALIB when its EC flag is
 * set).  Those functions are refused by name before they run, too.  One evaluation may take NA_RUN_MS. Nobody runs _REG
 * here, so the firmware answers 1, mains, without reading anything: the answer it gives any system before its EC driver.
 * /proc/driver/nvidia/devios says "(firmware's default)" then.  The owner keeps both on their chargers.
 *
 * NOT DONE: notifications.  DeviOS takes no ACPI events (no SCI, no GPEs; aml.c's Notify does nothing), so a change of
 * the power source or NVPCF's 0xC0 reaches the driver only when it asks again.  The one the card needs from the start, the
 * firmware's D-notifier D1 on mains, the layer gives itself ("the D-notifiers" below).  NVIF, WMMX, _ROM, _DDC, _DOD and the mux
 * stay stubs.  nvidia.acpi=0 (command line or /etc/devios/nvidia.conf) brings back the stubs' answers.
 *
 * ONE ANSWER IS ADDED TO: a notebook's configurable TGP from its NVPCF goes into GPS 0x20 and 0x2A ("the configurable TGP"). */
#include "nvdv_core.h"
#define frame aml_frame                  /* uproc.h has a struct frame of its own */
#include "../power/aml.c"
#undef frame
#include "nvdv_ctgp.h"

int nv_acpi_on = 1;

#define NA_RUN_MS   300                  /* one evaluation at most; past it reads are refused, a Stall no longer waits */
#define NA_ARENA_KB 8192                 /* past this the namespace is built again at the next call */
#define NA_TABLES   64
#define NA_SEEN     48

/* the machine for the interpreter: reads only */
static struct { uint64_t deadline; uint32_t refused, late; int sp; uint64_t at; } na_io;
static struct aml *na_a;
static void *na_tab[NA_TABLES];
static uint32_t na_tlen[NA_TABLES];
static int na_ntab, na_failed, na_busy;
static char na_why[96];
static int na_kind = -1;                 /* -1 not looked; 0 a desktop or server: nothing evaluated; 1 a notebook; 2 not known */
static int na_chassis = -1, na_profile = -1, na_battery = -1, na_ac = -1, na_ac_blind;
static struct aml_node *na_psr, *na_npcf, *na_gpu;
static int na_gbus = -1, na_gdev, na_gfn;
static uint32_t na_calls, na_fails, na_denied;
static struct { uint8_t g[4]; uint32_t sub; } na_seen[NA_SEEN];
static int na_nseen;

/* ACPICA's protected ports (as s5prep.c): DMA, PIC, PIT, RTC, CMOS, the DMA pages, A20, ELCR, PCI's 0xCF8 */
static const uint16_t na_ports[][2] = { { 0x00, 0x0F }, { 0x20, 0x21 }, { 0x40, 0x43 }, { 0x48, 0x4B }, { 0x70, 0x71 },
    { 0x74, 0x76 }, { 0x81, 0x83 }, { 0x87, 0x87 }, { 0x89, 0x8B }, { 0x8F, 0x8F }, { 0x90, 0x92 },
    { 0xA0, 0xA1 }, { 0xC0, 0xDF }, { 0x4D0, 0x4D1 }, { 0xCF8, 0xCFF } };
static int na_prot(uint64_t p)
{
    for (unsigned i = 0; i < sizeof na_ports / sizeof na_ports[0]; i++) if (p >= na_ports[i][0] && p <= na_ports[i][1]) return 1;
    return 0;
}
static int na_late(void) { return na_io.deadline && clock_ms() > na_io.deadline; }

static int na_rd(void *h, int space, uint64_t addr, int bits, uint64_t *v)
{
    (void)h;
    int n = bits / 8;
    *v = 0;
    if (na_late()) { na_io.late++; return -1; }
    if (space == AML_SPACE_IO) {
        if (addr + (uint64_t)n > 0x10000) return -1;
        int prot = 0;
        for (int i = 0; i < n; i++) prot |= na_prot(addr + (uint64_t)i);
        if (!prot && n == 1) *v = inb((uint16_t)addr);
        else if (!prot && n == 2) *v = inw((uint16_t)addr);
        else if (!prot && n == 4) *v = inl((uint16_t)addr);
        else for (int i = 0; i < n; i++) if (!na_prot(addr + (uint64_t)i)) *v |= (uint64_t)inb((uint16_t)(addr + (uint64_t)i)) << (8 * i);
    } else if (space == AML_SPACE_MEM) {
        if (addr < 0x1000 || addr + (uint64_t)n > ((uint64_t)1 << 32)) return -1;   /* below 4 GiB everything is mapped (the MTRRs make the PCI windows uncached) */
        volatile void *p = (volatile void *)(uintptr_t)addr;
        if (n == 1) *v = *(volatile uint8_t *)p;
        else if (n == 2) *v = *(volatile uint16_t *)p;
        else if (n == 4) *v = *(volatile uint32_t *)p;
        else *v = *(volatile uint64_t *)p;
    } else if (space == AML_SPACE_PCI) {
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
    } else return -1;
    return 0;
}
static int na_wr(void *h, int space, uint64_t addr, int bits, uint64_t v)
{
    (void)h; (void)bits; (void)v;
    if (!na_io.refused++) { na_io.sp = space; na_io.at = addr; }
    return -1;
}
static void na_stall(void *h, uint32_t us) { (void)h; if (!na_late()) delay_us(us); }
static void *na_alloc(void *h, size_t n) { (void)h; return kmalloc(n); }
static void na_release(void *h, void *p) { (void)h; kmfree(p); }

/* ------------------------------------------------------------ what kind of machine (no AML) */
static const char *na_profile_name(int p)
{
    static const char *const nm[] = { "unspecified", "Desktop", "Mobile", "Workstation", "Enterprise Server", "SOHO Server", "Appliance PC", "Performance Server", "Tablet" };
    return p >= 0 && p <= 8 ? nm[p] : p < 0 ? "none" : "?";
}
static int na_machine(void)
{
    if (na_kind >= 0) return na_kind;
    void *t = 0;
    size_t n = 0;
    if (!vfs_read_all("/sys/firmware/dmi/tables/DMI", &t, &n, 1u << 20) && t) {     /* SMBIOS: the first type 3, its byte 5 */
        const uint8_t *b = t;
        for (size_t i = 0; i + 4 <= n; ) {
            uint8_t ty = b[i], len = b[i + 1];
            if (len < 4 || i + len > n || ty == 127) break;
            if (ty == 3 && len > 5) { na_chassis = b[i + 5] & 0x7F; break; }
            size_t j = i + len;
            while (j + 1 < n && (b[j] || b[j + 1])) j++;
            i = j + 2;
        }
    }
    if (t) kmfree(t);
    t = 0;
    n = 0;
    if (!vfs_read_all("/sys/firmware/acpi/tables/FACP", &t, &n, 4096) && t && n > 45) na_profile = ((const uint8_t *)t)[45];
    if (t) kmfree(t);
    int c = na_chassis, p = na_profile;
    int lap = c == 8 || c == 9 || c == 10 || c == 11 || c == 14 || c == 30 || c == 31 || c == 32 || (c <= 2 && (p == 2 || p == 8));
    int desk = c == 3 || c == 4 || c == 5 || c == 6 || c == 7 || c == 13 || c == 15 || c == 16 || c == 17 || c == 23 || c == 24 || c == 35 || c == 36 ||
               p == 1 || (p >= 3 && p <= 7);
    na_kind = lap ? 1 : desk ? 0 : 2;
    return na_kind;
}

/* ------------------------------------------------------------ the namespace */
static void na_close(void)
{
    if (na_a) aml_close(na_a);
    na_a = 0;
    for (int i = 0; i < na_ntab; i++) kmfree(na_tab[i]);
    na_ntab = 0;
    na_psr = na_npcf = na_gpu = 0;
    na_gbus = -1;
}

/* node n: a method run with args (as many as it takes; the rest 0), or a named value.  *out the value (a reference followed);
 * *ret 1 when a method returned one.  1 done, -1 failed (aml_why) */
static int na_eval(struct aml_node *n, const struct av *args, int nargs, struct av *out, int *ret)
{
    struct aml *a = na_a;
    const uint8_t *spc = a->pc, *slim = a->lim;
    reset_run(a);
    na_io.deadline = clock_ms() + NA_RUN_MS;
    na_io.refused = 0;
    struct av res;
    v_int(&res, 0);
    int returned = 1;
    n = alias_of(n);
    if (n->type == NT_METHOD) {
        struct av av[7];
        int k = n->mflags & 7;
        for (int i = 0; i < 7; i++) { if (i < nargs && i < k) av[i] = args[i]; else v_int(&av[i], 0); }
        a->frames[1].flow = 0;
        call(a, n, av, k, &res);
        returned = n->native || a->frames[1].flow == FLOW_RETURN;     /* frames[1] is the outermost call's (call() in aml.c) */
    } else if (n->type == NT_NAME) res = n->val;
    else { struct av r; ref_node(&r, n); deref(a, &r, &res); }
    a->pc = spc;
    a->lim = slim;
    if (!a->err) deref(a, &res, out);
    na_io.deadline = 0;
    if (ret) *ret = returned;
    return a->err ? -1 : 1;
}
static int na_int(struct aml_node *n, uint64_t *v)          /* 1, -1 */
{
    struct av o;
    if (na_eval(n, 0, 0, &o, 0) < 0) return -1;
    *v = to_int(na_a, &o);
    return na_a->err ? -1 : 1;
}
static struct aml_node *na_child(struct aml_node *n, const char *name) { return n ? alias_of(child_of(n, seg32((const uint8_t *)name))) : 0; }

/* the device's _HID is id (a string; a PNP id of 7 also as its EISA number) */
static int na_hid(struct aml_node *dev, const char *id)
{
    struct aml_node *c = na_child(dev, "_HID");
    struct av v;
    if (!c || na_eval(c, 0, 0, &v, 0) < 0) return 0;
    uint32_t len = (uint32_t)am_strlen(id);
    if (v.t == AV_INT) return len == 7 && (uint32_t)v.i == eisa(id);
    return v.t == AV_STR && v.o && v.o->len == len && !memcmp(v.o->b, id, len);
}

/* a rechargeable battery: its _BIX (technology at 4) or _BIF (at 3) */
static int na_bat(struct aml_node *dev)
{
    static const char *const m[2] = { "_BIX", "_BIF" };
    for (int k = 0; k < 2; k++) {
        struct aml_node *c = na_child(dev, m[k]);
        struct av v;
        if (!c || na_eval(c, 0, 0, &v, 0) < 0 || v.t != AV_PKG || !v.o) continue;
        uint32_t at = k ? 3 : 4;
        if (at >= v.o->len) continue;
        struct av e;
        deref(na_a, &v.o->e[at], &e);
        if (!na_a->err && e.t == AV_INT && e.i == 1) return 1;
    }
    return 0;
}

static void na_walk(struct aml_node *n, int depth, struct aml_node **ac, struct aml_node **anypsr, int bat)
{
    if (depth > 12) return;
    for (struct aml_node *c = n->child; c; c = c->next) {
        if (c->type == NT_DEVICE) {
            struct aml_node *psr = na_child(c, "_PSR");
            if (psr && !*anypsr) *anypsr = psr;
            if (psr && !*ac && na_hid(c, "ACPI0003")) *ac = psr;
            if (bat && na_battery != 1 && (na_child(c, "_BIX") || na_child(c, "_BIF")) && na_bat(c)) na_battery = 1;
        }
        if (c->child) na_walk(c, depth + 1, ac, anypsr, bat);
    }
}

/* the tables (the DSDT, then SSDT1, SSDT2 ... as hwfacts.ko names them) into a namespace, once: 0, -1 (na_why) */
static int na_open(void)
{
    if (na_a) {
        struct aml_stats st;
        aml_stats(na_a, &st);
        if (st.arena_kb <= NA_ARENA_KB) return 0;
        na_close();
    }
    if (na_failed) return -1;
    char p[48];
    for (int i = 0, miss = 0; i <= 64 && na_ntab < NA_TABLES && miss < 4; i++) {
        if (i) ksnprintf(p, sizeof p, "/sys/firmware/acpi/tables/SSDT%d", i);
        else ksnprintf(p, sizeof p, "/sys/firmware/acpi/tables/DSDT");
        void *t = 0;
        size_t n = 0;
        if (vfs_read_all(p, &t, &n, 4u << 20) < 0 || n < 36) {
            if (t) kmfree(t);
            if (!i) { ksnprintf(na_why, sizeof na_why, "the DSDT does not read (hwfacts.ko)"); na_failed = 1; return -1; }
            miss++;
            continue;
        }
        miss = 0;
        na_tab[na_ntab] = t;
        na_tlen[na_ntab++] = (uint32_t)n;
    }
    struct aml_io io = { &na_io, na_rd, na_wr, na_stall, na_alloc, na_release };
    struct aml *a = aml_open(&io);
    if (!a) { na_close(); ksnprintf(na_why, sizeof na_why, "no memory for the AML interpreter"); na_failed = 1; return -1; }
    for (int i = 0; i < na_ntab; i++) {
        aml_load(a, na_tab[i], na_tlen[i]);
        nv_breathe();
    }
    na_a = a;
    struct aml_node *ac = 0, *anypsr = 0;
    na_walk(a->root, 0, &ac, &anypsr, na_battery < 0);
    if (na_battery < 0) na_battery = 0;
    na_psr = ac ? ac : anypsr;
    na_npcf = aml_find(a, 0, "\\_SB.NPCF");
    if (na_npcf && na_npcf->type != NT_DEVICE) na_npcf = 0;
    return 0;
}

/* in: 0 when the namespace may be used now (the caller then calls na_leave) */
static int na_enter(void)
{
    if (!nv_acpi_on || na_busy || na_machine() == 0 || !nv_may_sleep()) return -1;
    na_busy = 1;
    if (na_open()) { na_busy = 0; return -1; }
    return 0;
}
static void na_leave(void) { na_busy = 0; }

/* the node of the card at bus:dev.fn, found once */
static struct aml_node *na_card(nv_state_t *nv)
{
    int b = nv ? nv->pci_info.bus : nv_card.pci_info.bus, d = nv ? nv->pci_info.slot : nv_card.pci_info.slot, f = nv ? nv->pci_info.function : 0;
    if (na_gbus != b || na_gdev != d || na_gfn != f) {
        reset_run(na_a);
        na_io.deadline = clock_ms() + NA_RUN_MS;
        na_gpu = aml_pci_node(na_a, b, d, f);
        na_io.deadline = 0;
        na_gbus = b;
        na_gdev = d;
        na_gfn = f;
    }
    return na_gpu;
}

static void na_path(struct aml_node *n, char *b, int cap)
{
    if (!n || aml_path(n, b, cap) <= 0) strlcpy(b, "-", (size_t)cap);
}

/* ------------------------------------------------------------ _DSM */
static const uint8_t g_prh[16] = { 0x01, 0x2d, 0x13, 0xa3, 0xda, 0x8c, 0xba, 0x49, 0xa5, 0x2e, 0xbc, 0x9d, 0x46, 0xdf, 0x6b, 0x81 };
static const uint8_t g_jt[16] = { 0x51, 0xa3, 0xec, 0xcb, 0x7b, 0x06, 0x24, 0x49, 0x9c, 0xbd, 0xb4, 0x6b, 0x00, 0xb8, 0x6f, 0x34 };
static const uint8_t g_nvhg[16] = { 0xa0, 0xa0, 0x95, 0x9d, 0x60, 0x00, 0x48, 0x4d, 0xb3, 0x4d, 0x7e, 0x5f, 0xea, 0x12, 0x9f, 0xd4 };
static const uint8_t g_nvop[16] = { 0xf8, 0xd8, 0x86, 0xa4, 0xda, 0x0b, 0x1b, 0x47, 0xa7, 0x2b, 0x60, 0x42, 0xa6, 0xb5, 0xbe, 0xe0 };
static const uint8_t g_nvpcf[16] = { 0x10, 0x97, 0xb4, 0x36, 0x83, 0x24, 0xe7, 0x11, 0x95, 0x98, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66 };
static const uint8_t g_nbci[16] = { 0x75, 0x0b, 0xa5, 0xd4, 0xc7, 0x65, 0xf7, 0x46, 0xbf, 0xb7, 0x41, 0x51, 0x4c, 0xea, 0x02, 0x44 };

static const char *na_gname(const uint8_t *g)
{
    return !memcmp(g, g_prh, 16) ? "GPS" : !memcmp(g, g_jt, 16) ? "JT" : !memcmp(g, g_nvhg, 16) ? "NVHG" : !memcmp(g, g_nvop, 16) ? "NVOP" :
           !memcmp(g, g_nvpcf, 16) ? "NVPCF" : !memcmp(g, g_nbci, 16) ? "NBCI" : 0;
}

/* functions that would switch the card's power, or set the CPU's limits or the system's power mode: never asked here */
static const char *na_deny(const uint8_t *g, NvU32 rev, NvU32 sub)
{
    if (!memcmp(g, g_prh, 16))
        return sub == 0x1C ? "the card's power control" : sub == 0x22 || sub == 0x25 || sub == 0x27 || sub == 0x29 ? "a CPU limit or the power mode" : 0;
    if (!memcmp(g, g_jt, 16) || !memcmp(g, g_nvhg, 16)) return sub == 3 ? "the card's power control" : 0;
    if (!memcmp(g, g_nvop, 16)) return sub == 0x1A || sub == 0x1B ? "Optimus's power state" : 0;
    if (!memcmp(g, g_nvpcf, 16)) return sub == 9 && rev < 0x300 ? "the CPU's power limit" : 0;
    return 0;
}

/* one log line for each function, the first time */
static void na_note(const uint8_t *g, NvU32 sub, int lvl, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void na_note(const uint8_t *g, NvU32 sub, int lvl, const char *fmt, ...)
{
    for (int i = 0; i < na_nseen; i++) if (!memcmp(na_seen[i].g, g, 4) && na_seen[i].sub == sub) return;
    if (na_nseen < NA_SEEN) { memcpy(na_seen[na_nseen].g, g, 4); na_seen[na_nseen++].sub = sub; }
    else return;
    char what[96], nm[24];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    const char *gn = na_gname(g);
    if (gn) strlcpy(nm, gn, sizeof nm);
    else ksnprintf(nm, sizeof nm, "%02x%02x%02x%02x", g[3], g[2], g[1], g[0]);
    NVLOG(lvl, "ACPI _DSM %s %#x: %s", nm, (unsigned)sub, what);
}

/* nv_acpi_extract_object: an integer (4 bytes, 8 when it needs them), a buffer, a package of those one after the other */
static NV_STATUS na_put(const struct av *v0, uint8_t *buf, uint32_t cap, uint32_t *size, int depth)
{
    struct av v;
    deref(na_a, v0, &v);
    *size = 0;
    if (na_a->err) return NV_ERR_NOT_SUPPORTED;
    if (v.t == AV_INT) {
        uint32_t n = v.i & ~0xFFFFFFFFull ? 8 : 4;
        *size = n;
        if (cap < n) return NV_ERR_BUFFER_TOO_SMALL;
        memcpy(buf, &v.i, n);
        return NV_OK;
    }
    if (v.t == AV_BUF && v.o) {
        *size = v.o->len;
        if (cap < v.o->len) return NV_ERR_BUFFER_TOO_SMALL;
        memcpy(buf, v.o->b, v.o->len);
        return NV_OK;
    }
    if (v.t == AV_PKG && v.o) {
        if (depth > 4) return NV_ERR_NOT_SUPPORTED;
        NV_STATUS st = NV_OK;
        uint32_t el = 0;
        for (uint32_t i = 0; i < v.o->len; i++) {
            buf += el;
            cap -= el;
            st = na_put(&v.o->e[i], buf, cap, &el, depth + 1);
            if (st != NV_OK) break;
            *size += el;
        }
        return st;
    }
    return v.t == AV_NONE ? NV_OK : NV_ERR_NOT_SUPPORTED;
}

/* _DSM(guid, rev, sub, arg3) of dev, as nv_acpi_evaluate_dsm_method; arg3 a buffer of n bytes, or (isint) an integer */
static NV_STATUS na_dsm(struct aml_node *dev, const uint8_t *guid, NvU32 rev, NvU32 sub, const void *arg3, NvU16 n, int isint, NvU32 *outStatus, void *out, NvU16 *pSize)
{
    char path[64];
    na_calls++;
    struct aml_node *m = na_child(dev, "_DSM");
    if (!m) { na_path(dev, path, sizeof path); na_note(guid, sub, KLOG_INFO, "%s has no _DSM", path); return NV_ERR_OPERATING_SYSTEM; }
    const char *no = na_deny(guid, rev, sub);
    if (no) { na_denied++; na_note(guid, sub, KLOG_INFO, "not asked: %s", no); return NV_ERR_NOT_SUPPORTED; }
    struct av args[4];
    if (v_obj(na_a, &args[0], AV_BUF, 16)) return NV_ERR_NO_MEMORY;
    am_copy(args[0].o->b, guid, 16);
    v_int(&args[1], rev);
    v_int(&args[2], sub);
    if (isint) v_int(&args[3], *(const NvU32 *)arg3);
    else { if (v_obj(na_a, &args[3], AV_BUF, n)) return NV_ERR_NO_MEMORY; am_copy(args[3].o->b, arg3, n); }
    struct av r;
    int ret = 0;
    if (na_eval(m, args, 4, &r, &ret) < 0) {
        na_fails++;
        if (na_io.refused) na_note(guid, sub, KLOG_NOTICE, "stopped: it would write %s %#llx (refused)", na_io.sp == AML_SPACE_MEM ? "memory" : na_io.sp == AML_SPACE_IO ? "port" : na_io.sp == AML_SPACE_PCI ? "PCI configuration" : "space", (unsigned long long)na_io.at);
        else na_note(guid, sub, KLOG_NOTICE, "failed: %s", aml_why(na_a));
        return NV_ERR_OPERATING_SYSTEM;
    }
    if (!ret) { *pSize = 0; na_note(guid, sub, KLOG_INFO, "no answer"); return NV_OK; }
    if (outStatus) {
        if (r.t == AV_BUF && r.o && r.o->len >= 4) *outStatus = (NvU32)r.o->b[0] | (NvU32)r.o->b[1] << 8 | (NvU32)r.o->b[2] << 16 | (NvU32)r.o->b[3] << 24;
        else *outStatus = (NvU32)to_int(na_a, &r);
    }
    uint32_t size = 0;
    NV_STATUS st = na_put(&r, out, *pSize, &size, 0);
    *pSize = (NvU16)size;
    if (st != NV_OK) na_note(guid, sub, KLOG_NOTICE, "an answer of type %d does not fit (%u bytes, %#x)", r.t, size, st);
    else if (r.t == AV_INT) na_note(guid, sub, KLOG_INFO, "%#llx", (unsigned long long)r.i);
    else na_note(guid, sub, KLOG_INFO, "%u bytes", size);
    return st;
}

/* ------------------------------------------------------------ the configurable TGP
 * A notebook's firmware gives the card's power budget above its base in NVPCF (\_SB.NPCF): the configurable TGP (cTGP) and
 * Dynamic Boost.  NVIDIA's core does not apply NVPCF's numbers by itself: under Linux nvidia-powerd does, which DeviOS does not
 * have.  It applies a cTGP itself only when the firmware offers one in GPS (nvdv_ctgp.h: PSHARESTATUS bit 20, then PSHAREPARAMS
 * with the offset; bit 22 asks for the mode to be on), and then sends it to the card's firmware once, at the start. Byte 36 of
 * 0x2A stays 0), and its NVPCF
 * gives +50 W on mains (ACBT 400 in 1/8 W): base 50 + 50 = 100 W of the card's 115 W maximum.  So on a notebook on mains whose
 * NVPCF gives a positive offset there, the layer adds that offer to the firmware's GPS answers: "I'm ok with that adjustment to
 * the laptops").  No clock is touched.  Dynamic Boost (+15 W more, shifted from the processor) needs nvidia-powerd's loop and
 * is not given.  nvidia.ctgp=0 (command line or /etc/devios/nvidia.conf): not offered. */
int nv_ctgp_on = 1;
static int32_t na_ctgp = -1;            /* milliwatts offered; 0 none; -1 not looked at */
static int na_ctgp_said, na_ctgp_taken;
static char na_ctgp_why[96];

static NV_STATUS na_psr_read(NvU32 *ac);

/* inside na_enter: what the firmware's NVPCF gives on mains, and whether it may be offered */
static void na_ctgp_look(void)
{
    na_ctgp = 0;
    NvU32 ac = 0;
    if (!nv_ctgp_on) strlcpy(na_ctgp_why, "nvidia.ctgp=0", sizeof na_ctgp_why);
    else if (na_machine() != 1) strlcpy(na_ctgp_why, "not a notebook", sizeof na_ctgp_why);
    else if ((na_ac < 0 && na_psr_read(&ac) != NV_OK) || na_ac != 1)
        strlcpy(na_ctgp_why, na_ac ? "the power source is not known" : "on battery: the offset is for mains", sizeof na_ctgp_why);
    else if (!na_npcf || !na_child(na_npcf, "_DSM")) strlcpy(na_ctgp_why, "the firmware has no NVPCF", sizeof na_ctgp_why);
    else {
        uint8_t q[CTGP_NPCF_ASK], r[64];
        NvU16 n = sizeof r;
        memset(r, 0, sizeof r);
        ctgp_npcf_ask(q, 0x25);
        if (na_dsm(na_npcf, g_nvpcf, 0x200, 2, q, sizeof q, 0, 0, r, &n) != NV_OK) strlcpy(na_ctgp_why, "NVPCF's dynamic parameters (function 2) did not answer", sizeof na_ctgp_why);
        else if (!(na_ctgp = (int32_t)ctgp_npcf_mw(r, n))) strlcpy(na_ctgp_why, "NVPCF gives no configurable TGP on mains", sizeof na_ctgp_why);
    }
    if (na_ctgp) NVLOG(KLOG_INFO, "ACPI: the firmware's configurable TGP, +%d W on mains (NVPCF), offered to NVIDIA's core in GPS 0x20 and 0x2A", na_ctgp / 1000);
    else NVLOG(KLOG_INFO, "ACPI: no configurable TGP offered: %s", na_ctgp_why);
}

/* inside na_enter, after GPS function sub answered */
static void na_ctgp_offer(NvU32 sub, NvU32 in0, void *out, NvU16 *pSize, NvU16 cap)
{
    if (sub != CTGP_PSHARESTATUS && sub != CTGP_PSHAREPARAMS) return;
    if (na_ctgp < 0) na_ctgp_look();
    if (na_ctgp <= 0 || !ctgp_offer(sub, in0, out, pSize, cap, (uint32_t)na_ctgp)) return;
    if (sub == CTGP_PSHAREPARAMS && !na_ctgp_taken++)
        NVLOG(KLOG_INFO, "ACPI: configurable TGP +%d W given to the card at the start (GPS 0x2A; NVIDIA's core passes it on as CONFIGURE_TURBO_V2)", na_ctgp / 1000);
    na_ctgp_said = 1;
}

NV_STATUS NV_API_CALL nv_acpi_dsm_method(nv_state_t *nv, NvU8 *guid, NvU32 rev, NvBool nvpcf, NvU32 sub, void *in, NvU16 insize,
                                         NvU32 *outStatus, void *out, NvU16 *pSize)
{
    if (!guid || !in || insize > 1024 || !out || !pSize) return NV_ERR_INVALID_ARGUMENT;
    if (na_enter()) return NV_ERR_NOT_SUPPORTED;
    NvU32 in0 = 0;                                                      /* NVIDIA's core asks and gets the answer in one buffer */
    NvU16 cap = *pSize;
    if (insize >= 4) memcpy(&in0, in, 4);
    struct aml_node *dev = nvpcf ? na_npcf : na_card(nv);
    NV_STATUS st = !dev ? (nvpcf ? NV_ERR_OPERATING_SYSTEM : NV_ERR_INVALID_ARGUMENT) :
                   na_dsm(dev, guid, rev, sub, in, insize, 0, outStatus, out, pSize);
    if (st == NV_OK && !nvpcf && !memcmp(guid, g_prh, 16)) na_ctgp_offer(sub, in0, out, pSize, cap);
    na_leave();
    return st;
}

NV_STATUS NV_API_CALL nv_acpi_d3cold_dsm_for_upstream_port(nv_state_t *nv, NvU8 *guid, NvU32 rev, NvU32 sub, NvU32 *data)
{
    if (!guid || !data) return NV_ERR_INVALID_ARGUMENT;
    if (na_enter()) return NV_ERR_NOT_SUPPORTED;
    struct aml_node *gpu = na_card(nv), *up = gpu ? aml_parent(gpu) : 0;
    NV_STATUS st = NV_ERR_INVALID_ARGUMENT;
    if (up && up->type == NT_DEVICE) {
        NvU32 o = 0;
        NvU16 n = sizeof o;
        st = na_dsm(up, guid, rev, sub, data, sizeof *data, 1, 0, &o, &n);
        if (st == NV_OK) *data = o;
    }
    na_leave();
    return st;
}

/* ------------------------------------------------------------ the D-notifiers
 * A notebook's firmware sets the card's performance level with Notify(card, 0xD1..0xD5): D1 no limit, D2..D5 lower ones
 * (Linux: nv-acpi.c's notify handler, rm_acpi_notify, RmHandleDNotifierEvent: NV2080_CTRL_CMD_PERF_SET_AUX_POWER_STATE P0..P4),
 * and the driver answers through the GPS callbacks function (0x13, the post-power-state notice).  DeviOS takes no ACPI events,
 * so no such notice ever reaches the card, which then stays at the level its firmware starts with. It repeats the notice until
 * GPS 0x13 has answered.  So at the start, on a notebook on mains whose firmware has that handshake, the layer gives the card
 * D1, as that firmware's first Notify would (nvidia.dnotify=0: not), and `dnotify N` in /proc/driver/nvidia/devios gives Dn
 * by hand. */
int nv_dnotify_on = 1;
static int na_dn = -1, na_dn_hand;      /* the last D-notifier given (0xD1..0xD5), 0 none, -1 not looked at; by hand */
static char na_dn_why[96];

/* the firmware's GPS lists function sub (function 0's bit list) */
static int na_gps_has(struct aml_node *gpu, unsigned sub)
{
    uint8_t out[16];
    NvU32 in = 0;
    NvU16 n = sizeof out;
    memset(out, 0, sizeof out);
    if (na_dsm(gpu, g_prh, 0x200, 0, &in, sizeof in, 0, 0, out, &n) != NV_OK) return 0;
    return sub / 8 < n && (out[sub / 8] >> (sub % 8) & 1);
}

/* 0xD1 to give at the start, 0 not (na_dn_why says why) */
static int na_dnotify_start(void)
{
    if (!nv_dnotify_on) { strlcpy(na_dn_why, "nvidia.dnotify=0", sizeof na_dn_why); return 0; }
    if (!nv_acpi_on || na_machine() != 1) { strlcpy(na_dn_why, "not a notebook", sizeof na_dn_why); return 0; }
    if (na_ac < 0) { NvU32 ac = 0; if (nv_acpi_get_powersource(&ac) != NV_OK) na_ac = -1; }
    if (na_ac != 1) { strlcpy(na_dn_why, na_ac ? "the power source is not known" : "on battery: the firmware's own table decides", sizeof na_dn_why); return 0; }
    if (na_enter()) { strlcpy(na_dn_why, "the firmware's tables are not there", sizeof na_dn_why); return 0; }
    struct aml_node *gpu = na_card(0);
    int has = gpu && na_child(gpu, "_DSM") && na_gps_has(gpu, 0x13);
    na_leave();
    if (!has) { strlcpy(na_dn_why, "the firmware has no D-notifier handshake (GPS 0x13)", sizeof na_dn_why); return 0; }
    return 0xD1;
}

/* nvdv_start.c, inside the start's call into the core, right after rm_request_dnotifier_state */
void nv_dnotify_start(nvidia_stack_t *sp)
{
    int ev = na_dnotify_start();
    na_dn = ev;
    na_dn_hand = 0;
    if (!ev) { NVLOG(KLOG_INFO, "ACPI: no D-notifier given at the start: %s", na_dn_why); return; }
    rm_acpi_notify(sp, &nv_card, (NvU32)ev);
    NVLOG(KLOG_INFO, "ACPI: D-notifier D%d given at the start (mains), as the firmware's Notify(card, %#x) would: DeviOS takes no ACPI events", ev - 0xD0, ev);
}

static long na_dn_run(void *a, void *b) { (void)b; rm_acpi_notify(nv_stack(), &nv_card, (NvU32)(uintptr_t)a); return 0; }

/* `dnotify N` (1 to 5), at step 11 */
int nv_dnotify(const char *v)
{
    if (v[0] < '1' || v[0] > '5' || v[1]) { NVLOG(KLOG_WARN, "dnotify: say 1 (no limit) to 5: nothing was given"); return -EINVAL; }
    if (!nvdv_ready()) { NVLOG(KLOG_WARN, "dnotify: the card is not ready: nothing was given"); return -ENODEV; }
    if (!nv_acpi_on || na_machine() != 1) { NVLOG(KLOG_WARN, "dnotify: only for a notebook's card: nothing was given"); return -ENODEV; }
    int ev = 0xD0 + (v[0] - '0');
    long r = nv_enter("dnotify", CX_TASK, 0, na_dn_run, (void *)(uintptr_t)ev, 0);
    if (r) return (int)r;
    na_dn = ev;
    na_dn_hand = 1;
    NVLOG(KLOG_INFO, "ACPI: D-notifier D%d given by hand", ev - 0xD0);
    return 0;
}

/* ------------------------------------------------------------ the machine */
NV_STATUS NV_API_CALL nv_acpi_get_powersource(NvU32 *ac_plugged)
{
    if (!ac_plugged) return NV_ERR_INVALID_ARGUMENT;
    if (!nv_acpi_on) return NV_ERR_NOT_SUPPORTED;
    if (na_machine() == 0) { *ac_plugged = 1; return NV_OK; }          /* a desktop: mains */
    if (na_enter()) return NV_ERR_NOT_SUPPORTED;
    NV_STATUS st = na_psr_read(ac_plugged);
    na_leave();
    return st;
}

/* inside na_enter: the firmware's _PSR, into na_ac */
static NV_STATUS na_psr_read(NvU32 *ac_plugged)
{
    NV_STATUS st = NV_ERR_INVALID_ARGUMENT;                             /* no _PSR anywhere (Linux's answer) */
    if (na_psr) {
        uint32_t r0 = na_a->reads;
        uint64_t v = 0;
        st = NV_ERR_GENERIC;
        if (na_int(na_psr, &v) > 0) {
            int ac = v == 1, blind = na_a->reads == r0;
            if (ac != na_ac || blind != na_ac_blind) {
                char path[64];
                na_path(na_psr, path, sizeof path);
                NVLOG(KLOG_INFO, "ACPI: power source %s (%s = %llu%s)", ac ? "mains" : "battery", path, (unsigned long long)v,
                      blind ? ", the firmware's default: nothing read" : "");
            }
            na_ac = ac;
            na_ac_blind = blind;
            *ac_plugged = (NvU32)ac;
            st = NV_OK;
        } else NVLOG(KLOG_NOTICE, "ACPI: _PSR failed: %s", na_io.refused ? "it would write (refused)" : aml_why(na_a));
    }
    return st;
}

NvBool NV_API_CALL nv_is_chassis_notebook(void)
{
    if (!nv_acpi_on) return NV_FALSE;
    na_machine();
    return na_chassis == 9 || na_chassis == 10 || (na_chassis < 0 && na_profile == 2);
}

NvBool NV_API_CALL nv_acpi_is_battery_present(void)
{
    if (!nv_acpi_on || na_machine() == 0) return NV_FALSE;
    if (na_battery < 0 && !na_enter()) na_leave();                      /* na_open looks for it */
    return na_battery == 1;
}

void NV_API_CALL nv_acpi_methods_init(NvU32 *handlesPresent)
{
    if (!handlesPresent) return;
    *handlesPresent = 0;                                                /* NVIF and WMMX: not offered */
    if (!nv_acpi_on) { NVLOG(KLOG_INFO, "ACPI: off (nvidia.acpi=0): the card's _DSM and the power source are not asked"); return; }
    int k = na_machine();
    if (k == 0) {
        NVLOG(KLOG_INFO, "ACPI: a desktop (chassis %d, FADT %s): not a notebook, on mains, no _DSM asked", na_chassis, na_profile_name(na_profile));
        return;
    }
    if (na_enter()) { NVLOG(KLOG_NOTICE, "ACPI: not looked at: %s", na_why[0] ? na_why : "not now"); return; }
    struct aml_node *gpu = na_card(0);
    char pg[64], pp[64], pn[64];
    na_path(gpu, pg, sizeof pg);
    na_path(na_psr ? na_psr->parent : 0, pp, sizeof pp);
    na_path(na_npcf, pn, sizeof pn);
    struct aml_stats st;
    aml_stats(na_a, &st);
    NVLOG(KLOG_INFO, "ACPI: %s (chassis %d, FADT %s), battery %s; the card %s%s, power source %s, NVPCF %s; %u tables, %u KiB, writes refused",
          k == 1 ? "a notebook" : "not known as a notebook", na_chassis, na_profile_name(na_profile), na_battery == 1 ? "yes" : "no",
          pg, gpu && na_child(gpu, "_DSM") ? " (_DSM)" : "", pp, pn, st.tables, st.arena_kb);
    na_leave();
}

void NV_API_CALL nv_acpi_methods_uninit(void)
{
    if (na_busy) return;
    na_close();
}

/* nvdv_mod.c's unload; nvdv_start.c's text */
void nv_acpi_end(void) { if (!na_busy) na_close(); }

void nv_acpi_text(struct ptext *t)
{
    if (!nv_acpi_on) { ptext_printf(t, "acpi off\n"); return; }
    const char *k = na_kind < 0 ? "not looked at" : na_kind == 0 ? "desktop" : na_kind == 1 ? "notebook" : "unknown";
    ptext_printf(t, "acpi %s chassis %d profile %s battery %d ac %d%s namespace %s dsm %u failed %u refused %u\n", k, na_chassis,
                 na_profile_name(na_profile), na_battery, na_ac, na_ac_blind ? " (firmware's default)" : "", na_a ? "open" : na_failed ? na_why : "closed",
                 na_calls, na_fails, na_denied);
    if (na_dn > 0) ptext_printf(t, "dnotify D%d %s\n", na_dn - 0xD0, na_dn_hand ? "by hand" : "at the start");
    else if (!na_dn) ptext_printf(t, "dnotify none: %s\n", na_dn_why);
    if (na_ctgp > 0) ptext_printf(t, "ctgp +%d W offered%s\n", na_ctgp / 1000, na_ctgp_taken ? ", given at the start" : na_ctgp_said ? ", not asked for yet" : "");
    else if (!na_ctgp) ptext_printf(t, "ctgp none: %s\n", na_ctgp_why);
}
