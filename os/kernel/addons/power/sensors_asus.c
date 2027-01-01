/* sensors_asus.c -- part of the module "sensors" (included by sensors.c): the fans of an ASUS laptop, read through its embedded controller's
 * I/O window and set through ASUS's own WMI method as custom fan curves.
 *
 * Reading.  Their ITE controller's ACPI region IT55 is SystemIO 0x500, 256 bytes; the DSDT names the bytes FA1L/FA1H (the CPU fan), FA2L/FA2H
 * (the graphics card's) and FA3L/FA3H (the middle one): each the speed in rpm, low byte and high byte, which ASUS's own WMI method (WMNB DSTS
 * 0x00110013, 0x00110014, 0x00110031) divides by 100 for Linux's asus-wmi.  DeviOS reads the two bytes as that method does.  Nothing is
 * assumed: the ports come from the DSDT itself (/sys/firmware/acpi/tables/DSDT, which hwfacts.ko shows; until it is there the look is tried
 * again at each pass for a minute).  Only a DSDT of OEM "_ASUS_" whose one SystemIO region holds at least FA1L and FA1H byte-wide is used.
 * Reading these ports has no effect on the controller: they are its RAM as the firmware's own AML reads it.  Off with sensors.sio=0, as the
 * board chips; never on a Dell nor under a hypervisor.
 *
 * Fan control (asusfans), as Linux's asus-wmi does it (drivers/platform/x86/asus-wmi.c, GPL-2.0: its custom fan curves; the method
 * ids and device ids below are its):
 *   - the tables (DSDT and SSDTs, from hwfacts.ko's files) are loaded into acpi.ko's AML interpreter, compiled in here with EmbeddedControl
 *     space (AML_WITH_EC: the controller's bytes through its _CRS ports, 0x62/0x66, the ACPI EC protocol; the EC device's _REG(3, 1) is run
 *     dry in this private namespace, as Linux tells it once it serves that space: its flags set, nothing written).  One session per batch of
 *     calls, closed after it;
 *   - ASUS's WMI device (the method WMNB, 3 arguments: instance, method id, a 24-byte buffer of DWORDs) answers DSTS (device status; DCTS where
 *     the device's _UID is "ASUSWMI") and DEVS (set a device);
 *   - the firmware's curves: DSTS 0x00110024 (CPU), 0x00110025 (GPU), 0x00110032 (Mid) with the curve's mode argument give a 16-byte buffer:
 *     8 temperatures (C), then 8 duties (percent).  Read for the three throttle modes (balanced, turbo, silent; the argument swaps the last
 *     two, as asus-wmi); the mode in effect is DSTS 0x00120075's (READ only: DeviOS never sets the throttle policy or any performance mode, it
 *     moves the power limits; the owner forbids power-limit changes);
 *   - a level is a custom curve per fan, DEVS with the same device id and the points packed 4 to a DWORD: high = 100% at every point; low = the
 *     firmware's duties x 3/4, never under its own lowest running duty, 0 only where the firmware's is 0; every point from 80 C at 100% in every
 *     curve DeviOS writes; the firmware's temperatures kept; auto (and unload, a level that did not take, no reading) = the firmware's default
 *     curve of the mode in effect written back (asus-wmi's own fallback; switching the custom curves off would take a throttle-policy write,
 *     which is not done), and nothing at all when DeviOS never wrote one;
 *   - safe to meet untried firmware: control is offered only when DSTS gives a sane curve for the CPU fan, and each fan's DEVS has passed a dry
 *     run at the start (the method run with every write kept in a journal, not done: reads see the journal; a write to PCI configuration
 *     space or a run that stops refuses that fan).  A DEVS that fails, a fan at 0 rpm while its curve gives it 30% or more, or high that
 *     moves no fan within 20 s: the firmware's curves back and the level held (sensors.c's "the level did not take").  Curves DeviOS wrote
 *     are noted in /var/lib/devios/asusfans.state: the next start (after a crash, a restart) writes the firmware's back first.
 *     sensors.asusfan=0: read only, as before;
 *   - `sensors curve` shows the firmware's curves; `sensors curve learn` (about a minute, loud) holds flat curves from 100% down to each fan's
 *     lowest running duty, each step until the speed settles (6 s at most), and writes /var/lib/devios/fancurves.json (fans-contract format);
 *     it stops with the curves back when the CPU reaches 80 C or a fan stops reading.
 * The default since asusfans2: the fans' full-speed switch, not the custom curves (ac_sw_probe says why); the curves above
 * only with sensors.asuscurves=1.
 * Log: "sensors: ASUS embedded controller ...", "sensors: ASUS fans: ..." or "sensors: ASUS fan curves through WMI ...", one line per
 * level change (sensors.c). */

#define ASUS_NFAN 3
static uint16_t asus_lo[ASUS_NFAN], asus_hi[ASUS_NFAN];  /* each fan's two ports; 0: this one is not named */
static int asus_on, asus_tries;
static char asus_region[5];
static uint16_t asus_base;
static const char *const asus_lab[ASUS_NFAN] = { "CPU Fan", "GPU Fan", "Mid Fan" };
static const char *const asus_byte[ASUS_NFAN][2] = { { "FA1L", "FA1H" }, { "FA2L", "FA2H" }, { "FA3L", "FA3H" } };
/* What feeds the test laptop, as the controller sees it (laptop-cap): the same region's ACIN (1 bit: the round "barrel" adapter),
 * PDIN (16 bits: not 0 while USB-C power delivery feeds it) and PDWA (8 bits: that contract's watts), the fields the firmware's own SACM,
 * ISPD, ADTM and WMNB's DSTS 0x0012006C read.  On USB-C alone ASUS's firmware holds the graphics card back (ADTM: D2 at 45 W or less), and
 * its controller can brake it (docs/nvidia.md, "The laptops' slow cards").  Read only, as the fan bytes; 0: not named in this DSDT. */
#define ASUS_NPW 3
static const struct { const char *nm; uint32_t bits; } asus_pw[ASUS_NPW] = { { "ACIN", 1 }, { "PDIN", 16 }, { "PDWA", 8 } };
static uint16_t asus_pw_port[ASUS_NPW];
static uint8_t asus_pw_bit[ASUS_NPW];

/* AML's PkgLength at d[i]: the length, *used its bytes; 0 when it runs past n */
static uint32_t aml_pkg(const uint8_t *d, size_t n, size_t i, size_t *used)
{
    if (i >= n) return 0;
    int k = d[i] >> 6;
    uint32_t v = k ? d[i] & 0x0F : d[i] & 0x3F;
    if (i + (size_t)k >= n) return 0;
    for (int j = 0; j < k; j++) v |= (uint32_t)d[i + 1 + (size_t)j] << (4 + 8 * j);
    *used = (size_t)k + 1;
    return v;
}
static int seg_ok(const uint8_t *s) { for (int i = 0; i < 4; i++) if (!((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_')) return 0; return 1; }
/* past a NameString at d[i] (0 when it is none); seg its last NameSeg */
static size_t aml_name(const uint8_t *d, size_t n, size_t i, char seg[5])
{
    while (i < n && (d[i] == '\\' || d[i] == '^')) i++;
    if (i >= n) return 0;
    size_t c = 1, at = i;
    if (d[i] == 0x2E) { c = 2; at = i + 1; }
    else if (d[i] == 0x2F) { if (i + 1 >= n) return 0; c = d[i + 1]; at = i + 2; }
    if (!c || at + 4 * c > n) return 0;
    for (size_t k = 0; k < c; k++) if (!seg_ok(d + at + 4 * k)) return 0;
    memcpy(seg, d + at + 4 * (c - 1), 4);
    seg[4] = 0;
    return at + 4 * c;
}
static size_t aml_int(const uint8_t *d, size_t n, size_t i, uint64_t *v)   /* past an integer constant, 0 when it is none */
{
    if (i >= n) return 0;
    switch (d[i]) {
    case 0x00: *v = 0; return i + 1;
    case 0x01: *v = 1; return i + 1;
    case 0x0A: if (i + 1 >= n) return 0; *v = d[i + 1]; return i + 2;
    case 0x0B: if (i + 2 >= n) return 0; *v = (uint64_t)d[i + 1] | (uint64_t)d[i + 2] << 8; return i + 3;
    case 0x0C: if (i + 4 >= n) return 0; *v = (uint64_t)d[i + 1] | (uint64_t)d[i + 2] << 8 | (uint64_t)d[i + 3] << 16 | (uint64_t)d[i + 4] << 24; return i + 5;
    }
    return 0;
}
/* the SystemIO regions (OperationRegion, space 1, constant address and length) and the byte offsets of FAnL/FAnH in Fields over them.
 * 1: FA1L and FA1H found in one region; the ports in asus_lo/asus_hi */
static int asus_parse(const uint8_t *d, size_t n)
{
    struct { char name[5]; uint64_t base, len; int dup; } rg[16];
    int nrg = 0, off[ASUS_NFAN][2];
    char in[ASUS_NFAN][2][5];
    long pwoff[ASUS_NPW];
    char pwin[ASUS_NPW][5];
    for (int f = 0; f < ASUS_NFAN; f++) for (int b = 0; b < 2; b++) { off[f][b] = -1; in[f][b][0] = 0; }
    for (int k = 0; k < ASUS_NPW; k++) { pwoff[k] = -1; pwin[k][0] = 0; }
    for (int pass = 0; pass < 2; pass++)                     /* the regions first, then the Fields over them */
    for (size_t i = 36; i + 2 < n; i++) {
        if (d[i] != 0x5B || d[i + 1] != (pass ? 0x81 : 0x80)) continue;
        char seg[5];
        if (!pass) {                                         /* OperationRegion (name, space, address, length) */
            uint64_t a, l;
            size_t j = aml_name(d, n, i + 2, seg), k;
            if (!j || j >= n || d[j] != 1 || !(k = aml_int(d, n, j + 1, &a)) || !aml_int(d, n, k, &l) || a > 0xFFFF || !l || a + l > 0x10000) continue;
            int at = -1;
            for (int r = 0; r < nrg; r++) if (!strcmp(rg[r].name, seg)) at = r;
            if (at >= 0) { if (rg[at].base != a || rg[at].len != l) rg[at].dup = 1; continue; }
            if (nrg == 16) continue;
            memcpy(rg[nrg].name, seg, 5);
            rg[nrg].base = a;
            rg[nrg].len = l;
            rg[nrg++].dup = 0;
            continue;
        }
        size_t used, j;                                      /* Field (region, flags) { name bits, Offset (..) ... } */
        uint32_t len = aml_pkg(d, n, i + 2, &used);
        size_t end = i + 2 + len;
        if (!len || end > n || !(j = aml_name(d, n, i + 2 + used, seg)) || j >= end) continue;
        int io = 0;
        for (int r = 0; r < nrg; r++) io |= !strcmp(rg[r].name, seg) && !rg[r].dup;
        if (!io) continue;                                   /* not over a SystemIO region of one address */
        uint64_t bit = 0;
        int ok = 1;
        for (size_t p = j + 1; p < end && ok; ) {
            if (d[p] == 0x00) { uint32_t l = aml_pkg(d, n, p + 1, &used); bit += l; p += 1 + used; continue; }    /* reserved bits (Offset) */
            if (d[p] == 0x01) { p += 3; continue; }                                                              /* AccessAs */
            if (d[p] == 0x03) { p += 4; continue; }                                                              /* extended AccessAs */
            if (d[p] == 0x02 || p + 4 >= end || !seg_ok(d + p)) { ok = 0; break; }                               /* a Connection: not this kind */
            uint32_t l = aml_pkg(d, n, p + 4, &used);
            for (int f = 0; f < ASUS_NFAN; f++)
                for (int b = 0; b < 2; b++)
                    if (!memcmp(d + p, asus_byte[f][b], 4) && l == 8 && !(bit & 7) && bit / 8 < 256) { off[f][b] = (int)(bit / 8); memcpy(in[f][b], seg, 5); }
            for (int k = 0; k < ASUS_NPW; k++)                                                                   /* the first of each name */
                if (pwoff[k] < 0 && !memcmp(d + p, asus_pw[k].nm, 4) && l == asus_pw[k].bits && (l == 1 || !(bit & 7)) && bit / 8 < 256) {
                    pwoff[k] = (long)bit;
                    memcpy(pwin[k], seg, 5);
                }
            bit += l;
            p += 4 + used;
        }
    }
    int r1 = -1;
    for (int r = 0; r < nrg; r++) if (in[0][0][0] && !strcmp(rg[r].name, in[0][0]) && !rg[r].dup) r1 = r;
    if (r1 < 0 || off[0][1] < 0 || strcmp(in[0][1], in[0][0])) return 0;
    memcpy(asus_region, rg[r1].name, 5);
    asus_base = (uint16_t)rg[r1].base;
    for (int f = 0; f < ASUS_NFAN; f++) {
        asus_lo[f] = asus_hi[f] = 0;
        if (off[f][0] < 0 || off[f][1] < 0 || strcmp(in[f][0], rg[r1].name) || strcmp(in[f][1], rg[r1].name)) continue;
        if ((uint64_t)off[f][0] >= rg[r1].len || (uint64_t)off[f][1] >= rg[r1].len) continue;
        asus_lo[f] = (uint16_t)(rg[r1].base + (uint64_t)off[f][0]);
        asus_hi[f] = (uint16_t)(rg[r1].base + (uint64_t)off[f][1]);
    }
    for (int k = 0; k < ASUS_NPW; k++) {
        asus_pw_port[k] = 0;
        if (pwoff[k] < 0 || strcmp(pwin[k], rg[r1].name) || (uint64_t)pwoff[k] / 8 + (asus_pw[k].bits + 7) / 8 > rg[r1].len) continue;
        asus_pw_port[k] = (uint16_t)(rg[r1].base + (uint64_t)pwoff[k] / 8);
        asus_pw_bit[k] = (uint8_t)(pwoff[k] & 7);
    }
    return 1;
}

static void asus_fans(void)
{
    for (int i = 0; i < nfan; i++) {
        int k = fan_idx[i];
        int v = inb(asus_lo[k]) | inb(asus_hi[k]) << 8;
        fan_rpm[i] = v == 0xFFFF || v > 30000 ? -1 : v;       /* the controller's speed, rpm (0: it stands still) */
        if (fan_rpm[i] > 0) fan_vis[i] = 1;
    }
}

/* "Power in: ..." (without the newline): the adapter and USB-C power as the controller's bytes say; 0 chars when they are not named */
static int asus_power_text(char *b, size_t cap, int n)
{
    if (!asus_on || !asus_pw_port[0] || !asus_pw_port[1]) return n;
    int barrel = inb(asus_pw_port[0]) >> asus_pw_bit[0] & 1;
    int pd = inb(asus_pw_port[1]) | inb((uint16_t)(asus_pw_port[1] + 1)) << 8;
    int w = asus_pw_port[2] ? inb(asus_pw_port[2]) : -1;
    if (pd == 0xFFFF) return cat(b, cap, n, "Power in: the controller does not answer");
    n = cat(b, cap, n, "Power in: %s", barrel ? "the round adapter" : pd ? "USB-C only" : "battery (no adapter seen)");
    if (pd) n = w >= 0 ? cat(b, cap, n, "%sUSB-C power delivery %d W", barrel ? ", and " : ", ", w) : cat(b, cap, n, "%sUSB-C power delivery", barrel ? ", and " : ", ");
    if (!barrel) n = cat(b, cap, n, " (the firmware holds the graphics card back without the round adapter)");
    return n;
}

static void asus_start(void)
{
    if (asus_on || nct_ix || ite_ix || asus_tries > 30) return;
    asus_tries++;
    void *t = 0;
    size_t n = 0;
    if (vfs_read_all("/sys/firmware/acpi/tables/DSDT", &t, &n, 4u << 20) < 0) return;      /* hwfacts.ko not there yet: again at the next pass */
    asus_tries = 99;
    int ok = n > 36 && !memcmp((const char *)t + 10, "_ASUS_", 6) && asus_parse((const uint8_t *)t, n);
    kmfree(t);
    if (!ok) return;
    asus_on = 1;
    fan_src = SRC_ASUS;                                       /* fan_ctl stays 0: the controller runs them */
    nfan = 0;
    for (int k = 0; k < ASUS_NFAN; k++) {
        if (!asus_lo[k]) continue;
        fan_idx[nfan] = k;
        fan_rpm[nfan] = -1;
        fan_lab[nfan] = asus_lab[k];
        nfan++;
    }
    asus_fans();
    char fl[128] = "";
    int m = 0;
    for (int i = 0; i < nfan; i++) m = cat(fl, sizeof fl, m, "%sfan%d %d rpm (%s)", i ? ", " : "", fan_idx[i] + 1, fan_rpm[i], fan_lab[i]);
    klog(KLOG_INFO, "sensors: ASUS embedded controller, region %s at %#x (read only, it runs the fans); fans %d: %s", asus_region, asus_base, nfan, fl);
    char pw[160] = "";
    if (asus_power_text(pw, sizeof pw, 0)) klog(KLOG_INFO, "sensors: ASUS %s", pw);
}

/* ------------------------------------------------------------ fan control: custom fan curves through ASUS's WMI method */
static int cpu_mc(void);
#define AML_WITH_EC 1
#include "aml.c"

#define AW_DSTS 0x53545344u                /* "DSTS": device status (asus-wmi's ASUS_WMI_METHODID_DSTS) */
#define AW_DCTS 0x53544344u                /* "DCTS": the same where the WMI device's _UID is "ASUSWMI" */
#define AW_DEVS 0x53564544u                /* "DEVS": set a device */
#define AW_UNSUPPORTED 0xFFFFFFFEu
#define AW_PRESENT 0x00010000u
#define AW_THROTTLE 0x00120075u            /* the throttle thermal policy: read, NEVER set (it moves the power limits) */
#define AC_HOT 80                          /* from this temperature every curve DeviOS writes runs the fan at 100% */
#define AC_MARK "/var/lib/devios/asusfans.state"
#define AC_LEARNED "/var/lib/devios/fancurves.json"
static const uint32_t ac_dev[ASUS_NFAN] = { 0x00110024, 0x00110025, 0x00110032 };   /* asus-wmi: the CPU, GPU and MID fan curves */
static const uint32_t ac_ctl[ASUS_NFAN] = { 0x00110013, 0x00110014, 0x00110031 };   /* asus-wmi: CPU_FAN_CTRL, GPU_FAN_CTRL, MID_FAN_CTRL */
#define AW_FULL 0x00080000u                /* DSTS of a fan's switch: bit 19, full speed is on (asus-wmi's note on CPU_FAN_CTRL) */
static const char *const ac_mode_nm[3] = { "balanced", "turbo", "silent" };          /* the throttle policy's 0, 1, 2 */
static const uint32_t ac_mode_arg[3] = { 0, 2, 1 };       /* the curve's mode argument: turbo and silent swapped (asus-wmi) */
static const char *const ac_short[ASUS_NFAN] = { "CPU", "GPU", "Mid" };

static int ac_state;                      /* 0 not looked at yet, 1 the curves are DeviOS's to set, -1 not here, -2 given up (ac_why) */
static char ac_why[120];
static int ac_has, ac_written, ac_mark_on, ac_mode, ac_mode_raw = -1, ac_judge, ac_down;
static int ac_sw;                         /* 1: control is the fans' full-speed switch (the default), 0: custom curves (sensors.asuscurves=1) */
static uint8_t ac_fw[3][ASUS_NFAN][16];    /* the firmware's default curves by throttle mode; [ac_mode] is the one in effect */
static int ac_fwok[3];                     /* by mode: the fans whose curve read and is sane */
static uint32_t ac_dsts = AW_DSTS;
static uint64_t ac_t_set;
static int ac_zero[ASUS_NFAN], ac_rpm_set[ASUS_NFAN];

/* the machine for the interpreter: memory, ports (ACPICA's protected ones dropped, as Linux), PCI configuration (read only), the
 * embedded controller.  A dry run (dry) does no write: each is kept, byte by byte, and later reads see it */
#define AC_JMAX 256
struct ac_io {
    int dry, bad;                          /* bad: 1 a PCI configuration write asked, 2 the journal full */
    int raw;                               /* a dry run whose reads stay the machine's own (a command port reads its status, not the write) */
    int nj;
    uint32_t nw[4];                        /* writes asked, by space (memory, I/O, PCI, EC) */
    uint16_t ec_data, ec_cmd;
    uint64_t mapped;
    uint64_t deadline;                     /* clock_ms: an evaluation past it gets no more I/O (ac_run) */
    struct { uint64_t a; uint8_t sp, v; } j[AC_JMAX];
};
/* One evaluation may take AC_RUN_MS at most. During the live reload of sensors.ko a method
 * polled the embedded controller, each step close to its 50 ms, and CPU 0 sat 10 s in ac_rd: the watchdog's panic, a
 * restart.  Past the time every read and write is refused, which ends the evaluation ("the machine refused ..."), and a
 * Sleep or Stall no longer waits. */
#define AC_RUN_MS 300
static int ac_late(const struct ac_io *s) { return s->deadline && clock_ms() > s->deadline; }
struct ac_sess {
    struct aml *a;
    struct aml_node *wmnb;
    void *tab[48];
    uint32_t tlen[48];
    int ntab;
    struct ac_io io;
};

static const uint16_t ac_ports[][2] = { { 0x00, 0x0F }, { 0x20, 0x21 }, { 0x40, 0x43 }, { 0x48, 0x4B }, { 0x70, 0x71 },
    { 0x74, 0x76 }, { 0x81, 0x83 }, { 0x87, 0x87 }, { 0x89, 0x8B }, { 0x8F, 0x8F }, { 0x90, 0x92 },
    { 0xA0, 0xA1 }, { 0xC0, 0xDF }, { 0x4D0, 0x4D1 }, { 0xCF8, 0xCFF } };
static int ac_prot(uint64_t p)
{
    for (unsigned i = 0; i < sizeof ac_ports / sizeof ac_ports[0]; i++) if (p >= ac_ports[i][0] && p <= ac_ports[i][1]) return 1;
    return 0;
}

#ifdef SENSORS_HOSTTEST
static volatile void *ac_mem(struct ac_io *s, uint64_t addr, int n) { (void)s; (void)addr; (void)n; return 0; }
#else
static volatile void *ac_mem(struct ac_io *s, uint64_t addr, int n)
{
    if (addr + (uint64_t)n > ((uint64_t)1 << 32)) {             /* below 4 GiB everything is mapped */
        uint64_t page = addr & ~(uint64_t)0x1FFFFF;
        if (page != s->mapped || ((addr + (uint64_t)n - 1) & ~(uint64_t)0x1FFFFF) != page) {
            if (mem_map_mmio(addr, (uint64_t)n)) return 0;
            s->mapped = page;
        }
    }
    return (volatile void *)(uintptr_t)addr;
}
#endif

/* the ACPI embedded controller protocol, polled: read 0x80 addr -> data; write 0x81 addr data.  50 ms at most a step */
static int ac_ec_wait(struct ac_io *s, int full)
{
    for (int i = 0; i < 5000 && !ac_late(s); i++) {
        uint8_t st = inb(s->ec_cmd);
        if (full ? (st & 1) : !(st & 2)) return 0;
        delay_us(10);
    }
    return -1;
}
static int ac_ec1(struct ac_io *s, int wr, uint8_t addr, uint8_t *v);
/* acpi.ko's OS mode (osmode.c) reads the controller's events through the same ports: its lock around each transaction, when
 * acpi.ko has it (an older acpi.ko does not, and nothing else talks to the controller then) */
static int ac_ec(struct ac_io *s, int wr, uint8_t addr, uint8_t *v)
{
#ifdef SENSORS_HOSTTEST
    return ac_ec1(s, wr, addr, v);
#else
    int (*lk)(void) = (int (*)(void))(uintptr_t)mod_symbol("acpi_ec_lock");
    void (*ul)(void) = (void (*)(void))(uintptr_t)mod_symbol("acpi_ec_unlock");
    if (!lk || !ul) return ac_ec1(s, wr, addr, v);
    if (lk()) return -1;
    int rc = ac_ec1(s, wr, addr, v);
    ul();
    return rc;
#endif
}
static int ac_ec1(struct ac_io *s, int wr, uint8_t addr, uint8_t *v)
{
    for (int i = 0; i < 8 && (inb(s->ec_cmd) & 1); i++) (void)inb(s->ec_data);    /* a byte nobody took */
    if (ac_ec_wait(s, 0)) return -1;
    outb(s->ec_cmd, wr ? 0x81 : 0x80);
    if (ac_ec_wait(s, 0)) return -1;
    outb(s->ec_data, addr);
    if (wr) {
        if (ac_ec_wait(s, 0)) return -1;
        outb(s->ec_data, *v);
        return ac_ec_wait(s, 0);
    }
    if (ac_ec_wait(s, 1)) return -1;
    *v = inb(s->ec_data);
    return 0;
}

static int ac_rd(void *h, int space, uint64_t addr, int bits, uint64_t *v)
{
    struct ac_io *s = h;
    int n = bits / 8;
    *v = 0;
    if (ac_late(s)) return -1;
    if (space == AML_SPACE_EC) {
        uint8_t b = 0;
        if (addr > 0xFF || !s->ec_cmd || ac_ec(s, 0, (uint8_t)addr, &b)) return -1;
        *v = b;
    } else if (space == AML_SPACE_IO) {
        if (addr + (uint64_t)n > 0x10000) return -1;
        int prot = 0;
        for (int i = 0; i < n; i++) prot |= ac_prot(addr + (uint64_t)i);
        if (!prot && n == 2) *v = inw((uint16_t)addr);
        else if (!prot && n == 4) *v = inl((uint16_t)addr);
        else for (int i = 0; i < n; i++) if (!ac_prot(addr + (uint64_t)i)) *v |= (uint64_t)inb((uint16_t)(addr + (uint64_t)i)) << (8 * i);
    } else if (space == AML_SPACE_MEM) {
        volatile void *p = ac_mem(s, addr, n);
        if (!p) return -1;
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
    if (s->dry && !s->raw)                                       /* what the dry run "wrote" */
        for (int i = 0; i < n; i++)
            for (int k = 0; k < s->nj; k++)
                if (s->j[k].sp == space && s->j[k].a == addr + (uint64_t)i)
                    *v = (*v & ~((uint64_t)0xFF << (8 * i))) | (uint64_t)s->j[k].v << (8 * i);
    return 0;
}

static int ac_wr(void *h, int space, uint64_t addr, int bits, uint64_t v)
{
    struct ac_io *s = h;
    int n = bits / 8;
    if (space == AML_SPACE_PCI) { s->bad = 1; return -1; }       /* a fan curve has no business there */
    if (ac_late(s)) return -1;
    if (space < 0 || space > AML_SPACE_EC) return -1;
    s->nw[space]++;
    if (s->dry) {
        for (int i = 0; i < n; i++) {
            int k = 0;
            while (k < s->nj && !(s->j[k].sp == space && s->j[k].a == addr + (uint64_t)i)) k++;
            if (k == s->nj) {
                if (s->nj == AC_JMAX) { s->bad = 2; return -1; }
                s->nj++;
            }
            s->j[k].sp = (uint8_t)space;
            s->j[k].a = addr + (uint64_t)i;
            s->j[k].v = (uint8_t)(v >> (8 * i));
        }
        return 0;
    }
    if (space == AML_SPACE_EC) {
        uint8_t b = (uint8_t)v;
        return addr > 0xFF || !s->ec_cmd ? -1 : ac_ec(s, 1, (uint8_t)addr, &b);
    }
    if (space == AML_SPACE_IO) {
        if (addr + (uint64_t)n > 0x10000) return -1;
        int prot = 0;
        for (int i = 0; i < n; i++) prot |= ac_prot(addr + (uint64_t)i);
        if (!prot && n == 1) outb((uint16_t)addr, (uint8_t)v);
        else if (!prot && n == 2) outw((uint16_t)addr, (uint16_t)v);
        else if (!prot && n == 4) outl((uint16_t)addr, (uint32_t)v);
        else for (int i = 0; i < n; i++) if (!ac_prot(addr + (uint64_t)i)) outb((uint16_t)(addr + (uint64_t)i), (uint8_t)(v >> (8 * i)));
        return 0;
    }
    volatile void *p = ac_mem(s, addr, n);
    if (!p) return -1;
    if (n == 1) *(volatile uint8_t *)p = (uint8_t)v;
    else if (n == 2) *(volatile uint16_t *)p = (uint16_t)v;
    else if (n == 4) *(volatile uint32_t *)p = (uint32_t)v;
    else *(volatile uint64_t *)p = v;
    return 0;
}

static void ac_stall(void *h, uint32_t us) { if (!((struct ac_io *)h)->dry && !ac_late(h)) delay_us(us); }   /* a dry run does not wait */
static void *ac_alloc(void *h, size_t n) { (void)h; return kmalloc(n); }
static void ac_release(void *h, void *p) { (void)h; kmfree(p); }

/* ------------------------------------------------------------ a session: the tables, WMNB, the controller */
struct ac_val { int t; uint64_t i; uint32_t len; uint8_t b[64]; };    /* t: AV_INT, AV_STR, AV_BUF (else 0) */

/* node n: a method run with argc integer arguments and, when buf, a buffer as the next one; or a named value.  1 done, -1 failed */
static int ac_run1(struct aml *a, struct aml_node *n, int argc, const uint64_t *iv, const uint8_t *buf, uint32_t blen, struct ac_val *out);
static int ac_run(struct aml *a, struct aml_node *n, int argc, const uint64_t *iv, const uint8_t *buf, uint32_t blen, struct ac_val *out)
{
    struct ac_io *s = a->io.h;
    s->deadline = clock_ms() + AC_RUN_MS;
    int r = ac_run1(a, n, argc, iv, buf, blen, out);
    if (ac_late(s)) klog(KLOG_WARN, "sensors: an ACPI evaluation passed %d ms and was stopped (%s)", AC_RUN_MS, aml_why(a));
    s->deadline = 0;
    return r;
}
static int ac_run1(struct aml *a, struct aml_node *n, int argc, const uint64_t *iv, const uint8_t *buf, uint32_t blen, struct ac_val *out)
{
    memset(out, 0, sizeof *out);
    const uint8_t *spc = a->pc, *slim = a->lim;
    reset_run(a);
    struct av res;
    v_int(&res, 0);
    if (n->type == NT_METHOD) {
        struct av args[7];
        int k = n->mflags & 7;
        for (int i = 0; i < 7; i++) {
            v_int(&args[i], 0);
            if (i >= k) continue;
            if (buf && i == argc) { if (!v_obj(a, &args[i], AV_BUF, blen)) am_copy(args[i].o->b, buf, blen); }
            else if (i < argc) v_int(&args[i], iv[i]);
        }
        call(a, n, args, k, &res);
    } else if (n->type == NT_NAME) res = n->val;
    else { struct av r; ref_node(&r, n); deref(a, &r, &res); }
    a->pc = spc;
    a->lim = slim;
    if (a->err) return -1;
    struct av v;
    deref(a, &res, &v);
    if (a->err) return -1;
    out->t = v.t;
    if (v.t == AV_INT) out->i = v.i;
    else if ((v.t == AV_BUF || v.t == AV_STR) && v.o) {
        out->len = v.o->len;
        memcpy(out->b, v.o->b, v.o->len < sizeof out->b ? v.o->len : sizeof out->b);
    } else out->t = 0;
    return 1;
}

static struct aml_node *ac_walk(struct aml_node *n, int depth, int (*want)(struct aml_node *))
{
    if (depth > 12) return 0;
    for (struct aml_node *c = n->child; c; c = c->next) {
        if (want(c)) return c;
        if (c->child) { struct aml_node *r = ac_walk(c, depth + 1, want); if (r) return r; }
    }
    return 0;
}
static int ac_is_wmnb(struct aml_node *c)
{
    return c->type == NT_METHOD && c->name == seg32((const uint8_t *)"WMNB") && (c->mflags & 7) == 3 && c->parent && c->parent->type == NT_DEVICE;
}
static int ac_is_ecr(struct aml_node *c) { return c->type == NT_REGION && c->space == AML_SPACE_EC && c->parent && c->parent->type == NT_DEVICE; }

/* the EC device's ports from its _CRS: the first I/O descriptor the data register, the second command/status (ACPI's order) */
static int ac_ec_ports(struct aml *a, struct aml_node *ec, uint16_t *data, uint16_t *cmd)
{
    struct aml_node *c = child_of(ec, seg32((const uint8_t *)"_CRS"));
    struct ac_val v;
    if (!c || ac_run(a, c, 0, 0, 0, 0, &v) <= 0 || v.t != AV_BUF) return -1;
    uint16_t p[2];
    int np = 0;
    for (uint32_t i = 0; i < v.len && i < sizeof v.b && np < 2; ) {
        uint8_t t = v.b[i];
        if (t & 0x80) {                                          /* a large descriptor */
            if (i + 3 > v.len) break;
            i += 3u + (uint32_t)(v.b[i + 1] | v.b[i + 2] << 8);
            continue;
        }
        uint32_t len = t & 7;
        int ty = (t >> 3) & 0x0F;
        if (ty == 0x0F) break;                                   /* the end tag */
        if (i + 1 + len > v.len || i + 1 + len > sizeof v.b) break;
        if (ty == 0x08 && len >= 7 && v.b[i + 7]) p[np++] = (uint16_t)(v.b[i + 2] | v.b[i + 3] << 8);   /* I/O port: its minimum */
        else if (ty == 0x09 && len >= 3 && v.b[i + 3]) p[np++] = (uint16_t)((v.b[i + 1] | v.b[i + 2] << 8) & 0x3FF);   /* fixed I/O */
        i += 1 + len;
    }
    if (np < 2 || !p[0] || !p[1] || p[0] == p[1]) return -1;
    *data = p[0];
    *cmd = p[1];
    return 0;
}

static void ac_close(struct ac_sess *S)
{
    if (S->a) aml_close(S->a);
    S->a = 0;
    for (int i = 0; i < S->ntab; i++) kmfree(S->tab[i]);
    S->ntab = 0;
}

/* the tables (the DSDT, then SSDT1, SSDT2 ... as hwfacts.ko names them), WMNB, the controller's ports and its _REG.  0, or -1 (ac_why) */
static int ac_open(struct ac_sess *S)
{
    memset(S, 0, sizeof *S);
    char p[48];
    for (int i = 0, miss = 0; i <= 64 && S->ntab < 48 && miss < 4; i++) {
        if (i) ksnprintf(p, sizeof p, "/sys/firmware/acpi/tables/SSDT%d", i);
        else ksnprintf(p, sizeof p, "/sys/firmware/acpi/tables/DSDT");
        void *t = 0;
        size_t n = 0;
        if (vfs_read_all(p, &t, &n, 4u << 20) < 0 || n < 36) {
            if (t) kmfree(t);
            if (!i) { ksnprintf(ac_why, sizeof ac_why, "the DSDT does not read"); return -1; }
            miss++;
            continue;
        }
        miss = 0;
        S->tab[S->ntab] = t;
        S->tlen[S->ntab++] = (uint32_t)n;
    }
    struct aml_io io = { &S->io, ac_rd, ac_wr, ac_stall, ac_alloc, ac_release };
    S->a = aml_open(&io);
    if (!S->a) { ac_close(S); ksnprintf(ac_why, sizeof ac_why, "no memory for the AML interpreter"); return -1; }
    for (int i = 0; i < S->ntab; i++) aml_load(S->a, S->tab[i], S->tlen[i]);
    S->wmnb = ac_walk(S->a->root, 0, ac_is_wmnb);
    if (!S->wmnb) { ac_close(S); ksnprintf(ac_why, sizeof ac_why, "no ASUS WMI method (WMNB) in the tables"); return -1; }
    struct aml_node *r = ac_walk(S->a->root, 0, ac_is_ecr), *ec = r ? r->parent : 0;
    if (ec && !ac_ec_ports(S->a, ec, &S->io.ec_data, &S->io.ec_cmd)) {
        aml_set_ec(S->a, 1);
        struct aml_node *reg = child_of(ec, seg32((const uint8_t *)"_REG"));
        struct ac_val v;
        uint64_t arg[2] = { AML_SPACE_EC, 1 };                   /* "the OS serves EmbeddedControl now", as Linux tells it: for this */
        S->io.dry = 1;                                           /* namespace only (its flag, ECFL ...), the controller is not written */
        if (reg && reg->type == NT_METHOD) ac_run(S->a, reg, 2, arg, 0, 0, &v);
        S->io.dry = 0;
        S->io.nj = 0;
        S->io.bad = 0;
        memset(S->io.nw, 0, sizeof S->io.nw);
    }
    struct aml_node *uid = child_of(S->wmnb->parent, seg32((const uint8_t *)"_UID"));
    struct ac_val u;
    ac_dsts = AW_DSTS;
    if (uid && ac_run(S->a, uid, 0, 0, 0, 0, &u) > 0 && u.t == AV_STR && u.len == 7 && !memcmp(u.b, "ASUSWMI", 7)) ac_dsts = AW_DCTS;
    return 0;
}

/* WMNB(0, method, {arg0 .. arg5}): 1 done (*out), -1 failed */
static int ac_wmi(struct ac_sess *S, uint32_t method, const uint32_t arg[6], struct ac_val *out)
{
    uint8_t b[24];
    for (int i = 0; i < 6; i++) for (int k = 0; k < 4; k++) b[4 * i + k] = (uint8_t)(arg[i] >> (8 * k));
    uint64_t iv[2] = { 0, method };
    return ac_run(S->a, S->wmnb, 2, iv, b, sizeof b, out);
}

static int ac_curve_ok(const uint8_t *c)                       /* 8 temperatures up to 120 C rising, 8 duties up to 100% not falling */
{
    for (int i = 0; i < 8; i++) {
        if (c[i] > 120 || c[8 + i] > 100) return 0;
        if (i && (c[i] < c[i - 1] || c[8 + i] < c[8 + i - 1])) return 0;
    }
    return c[7] > c[0];
}

/* the firmware's default curve of fan f in throttle mode m: 0, or -1 */
static int ac_curve_rd(struct ac_sess *S, int f, int m, uint8_t c[16])
{
    uint32_t arg[6] = { ac_dev[f], ac_mode_arg[m], 0, 0, 0, 0 };
    struct ac_val v;
    if (ac_wmi(S, ac_dsts, arg, &v) <= 0 || v.t != AV_BUF || v.len < 16 || v.len > 32) return -1;
    memcpy(c, v.b, 16);
    return ac_curve_ok(c) ? 0 : -1;
}

/* DEVS of fan f's custom curve c: 0, or -1 (ac_why) */
static int ac_curve_wr(struct ac_sess *S, int f, const uint8_t c[16])
{
    uint32_t arg[6] = { ac_dev[f], 0, 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        arg[1] |= (uint32_t)c[i] << (8 * i);
        arg[2] |= (uint32_t)c[4 + i] << (8 * i);
        arg[3] |= (uint32_t)c[8 + i] << (8 * i);
        arg[4] |= (uint32_t)c[12 + i] << (8 * i);
    }
    struct ac_val v;
    int rc = ac_wmi(S, AW_DEVS, arg, &v);
    if (S->io.bad) { ksnprintf(ac_why, sizeof ac_why, "DEVS %#x %s", (unsigned)ac_dev[f], S->io.bad == 1 ? "writes PCI configuration space" : "writes too much"); return -1; }
    if (rc <= 0) { ksnprintf(ac_why, sizeof ac_why, "DEVS %#x stopped: %s", (unsigned)ac_dev[f], aml_why(S->a)); return -1; }
    if (v.t == AV_INT && (uint32_t)v.i == AW_UNSUPPORTED) { ksnprintf(ac_why, sizeof ac_why, "DEVS %#x: not supported", (unsigned)ac_dev[f]); return -1; }
    return 0;
}

/* DEVS of fan f's full-speed switch: 1 full speed, 0 the controller's own curves.  0, or -1 (ac_why) */
static int ac_sw_wr(struct ac_sess *S, int f, int on)
{
    uint32_t arg[6] = { ac_ctl[f], on ? 1u : 0u, 0, 0, 0, 0 };
    struct ac_val v;
    int rc = ac_wmi(S, AW_DEVS, arg, &v);
    if (S->io.bad) { ksnprintf(ac_why, sizeof ac_why, "DEVS %#x %s", (unsigned)ac_ctl[f], S->io.bad == 1 ? "writes PCI configuration space" : "writes too much"); return -1; }
    if (rc <= 0) { ksnprintf(ac_why, sizeof ac_why, "DEVS %#x stopped: %s", (unsigned)ac_ctl[f], aml_why(S->a)); return -1; }
    if (v.t != AV_INT || v.i != 1) { ksnprintf(ac_why, sizeof ac_why, "DEVS %#x answered %#x, not 1", (unsigned)ac_ctl[f], (unsigned)v.i); return -1; }
    return 0;
}

/* ------------------------------------------------------------ the curves for a level */
static int ac_floor(const uint8_t *fw)                          /* the firmware's lowest running duty (100 when it never runs the fan) */
{
    int fl = 100;
    for (int i = 0; i < 8; i++) if (fw[8 + i] && fw[8 + i] < fl) fl = fw[8 + i];
    return fl;
}
/* fan f's curve: lvl -1 the firmware's, 1 low, 2 high, 3 flat at duty (learning; never under the firmware's lowest running duty) */
static void ac_build(int f, int lvl, int duty, uint8_t c[16])
{
    const uint8_t *fw = ac_fw[ac_mode][f];
    memcpy(c, fw, 16);
    if (lvl < 0) return;
    int fl = ac_floor(fw);
    for (int i = 0; i < 8; i++) {
        int d = lvl == 2 ? 100 : lvl == 3 ? (duty < fl ? fl : duty) : fw[8 + i] ? fw[8 + i] * 3 / 4 : 0;
        if (lvl == 1 && fw[8 + i] && d < fl) d = fl;
        if (fw[i] >= AC_HOT) d = 100;
        if (i && d < c[8 + i - 1]) d = c[8 + i - 1];
        c[8 + i] = (uint8_t)(d > 100 ? 100 : d);
    }
}
static int ac_duty_at(const uint8_t *c, int t)                  /* the curve's duty at t C (the point at or below it) */
{
    int d = 0;
    for (int i = 0; i < 8; i++) if (t >= c[i]) d = c[8 + i];
    return d;
}
static int ac_rpm(int f)                                         /* fan f's speed now, -1 none */
{
    for (int i = 0; i < nfan; i++) if (fan_idx[i] == f) return fan_rpm[i];
    return -1;
}

/* the note that DeviOS's curves are in the controller, with the firmware's as read before the first write ("asusfans 1 MODE", then
 * "fw MODE FAN t1 .. t8 d1 .. d8" for each): a start after a crash writes those back even if DSTS then gives what is in effect */
static void ac_mark(void)
{
    if (ac_written && !ac_mark_on && ac_sw) {                   /* the switch: "asusfans 2", the start after it sets them back to 0 */
        vfs_mkdir_p("/var/lib/devios", 0755);
        ac_mark_on = !vfs_write_all(AC_MARK, "asusfans 2\n", 11);
    } else if (ac_written && !ac_mark_on) {
        char b[1024];
        int n = cat(b, sizeof b, 0, "asusfans 1 %d\n", ac_mode);
        for (int m = 0; m < 3; m++)
            for (int f = 0; f < ASUS_NFAN; f++) {
                if (!(ac_fwok[m] >> f & 1)) continue;
                n = cat(b, sizeof b, n, "fw %d %d", m, f);
                for (int i = 0; i < 16; i++) n = cat(b, sizeof b, n, " %d", ac_fw[m][f][i]);
                n = cat(b, sizeof b, n, "\n");
            }
        vfs_mkdir_p("/var/lib/devios", 0755);
        ac_mark_on = !vfs_write_all(AC_MARK, b, (size_t)n);
    } else if (!ac_written && ac_mark_on) {
        vfs_unlink(AC_MARK);
        ac_mark_on = 0;
    }
}

/* every fan with a curve to level lvl (see ac_build); -1 the firmware's back to those DeviOS wrote.  0, or -1 (ac_why) */
static int ac_apply(int lvl, int duty)
{
    struct ac_sess *S = kmalloc(sizeof *S);
    if (!S) { ksnprintf(ac_why, sizeof ac_why, "no memory"); return -1; }
    int bad = ac_open(S);
    for (int f = 0; f < ASUS_NFAN && !bad; f++) {
        if (!(ac_has >> f & 1) || (lvl < 0 && !(ac_written >> f & 1))) continue;
        uint8_t c[16];
        if (!ac_sw) ac_build(f, lvl, duty, c);
        if (lvl >= 0) ac_written |= 1 << f;                      /* (a DEVS that fails may have written half) */
        if (ac_sw ? ac_sw_wr(S, f, lvl == 2) : ac_curve_wr(S, f, c)) bad = -1;
        else if (lvl < 0) ac_written &= ~(1 << f);
    }
    ac_close(S);
    kmfree(S);
    ac_mark();
    return bad;
}

/* the firmware's curves back; when even that fails, DeviOS lets the controller be (read only from here on) */
static void ac_restore(const char *why)
{
    if (!ac_written) return;
    if (!ac_apply(-1, 0)) {
        if (ac_sw) klog(KLOG_INFO, "sensors: fans back to the controller's own curves (%s; full speed off)", why);
        else klog(KLOG_INFO, "sensors: fans back to the controller's own curves (%s; mode %s)", why, ac_mode_nm[ac_mode]);
        return;
    }
    ac_state = -2;
    fan_ctl = 0;
    klog(KLOG_WARN, "sensors: the controller's own curves could not be written back (%s; %s): DeviOS leaves the fans alone", why, ac_why);
}

/* the firmware's curves from the note (ac_mark): the ones of the mode in effect for each fan it has, when sane.  1 when any */
static int ac_mark_load(const char *t, size_t n)
{
    char b[1024];
    size_t k = n < sizeof b - 1 ? n : sizeof b - 1;
    memcpy(b, t, k);
    b[k] = 0;
    if (strncmp(b, "asusfans 1 ", 11)) return 0;
    int got = 0;
    for (char *l = strchr(b, '\n'); l && l[1]; l = strchr(l + 1, '\n')) {
        char *p = l + 1;
        if (strncmp(p, "fw ", 3)) continue;
        p += 3;
        int v[18], i = 0;
        for (; i < 18; i++) {
            char *e;
            long x = kstrtol(p, &e, 10);
            if (e == p || x < 0 || x > 255) break;
            v[i] = (int)x;
            p = e;
        }
        if (i != 18 || v[0] != ac_mode || v[1] >= ASUS_NFAN || !(ac_has >> v[1] & 1)) continue;
        uint8_t c[16];
        for (int j = 0; j < 16; j++) c[j] = (uint8_t)v[2 + j];
        if (!ac_curve_ok(c)) continue;
        memcpy(ac_fw[ac_mode][v[1]], c, 16);
        got = 1;
    }
    return got;
}

/* The default (asusfans2). A custom curve (DEVS 0x110024/25/32, the firmware's DEFC) sets FANM 4, its Manual mode, and runs RCCT,
 * which raises the processor's limit (ALIB 0x0C, 200 -> 300) and the NVIDIA card's Dynamic Boost targets (NPCF ATPP 45 -> 90): a power
 * limit change, which the owner forbids; and the curves' read (DSFC) and write both wait in WCMR on the controller's mailbox at I/O
 * 0xA7C, which never answered here (each start ran 9 reads into the 300 ms limit).  So DeviOS uses only the fans' full-speed switch,
 * as asus-wmi's pwm1_enable for FAN_TYPE_SPEC83: DEVS 0x00110013 (CPU), 0x00110014 (GPU), 0x00110031 (Mid) with 1 full speed and 0
 * the controller's own curves; the firmware's SECC sends the controller a command (0x3F, 0x4D, 0x3E) through ports 0x6C/0x68 with
 * bounded waits; DSTS of the same ids has bit 19 while it is on (CFAN, GFAN).  It touches no power setting.  Levels: max (high) and
 * auto, nothing else is offered.  Each switch's DEVS is tried dry first, its reads the ports' own (S->io.raw): the status port read
 * back as the command written would hold WIBF in its loop.  A start that finds a switch on (a DeviOS before it crashed, or
 * asusfans.state says "asusfans 2") turns it off. */
static void ac_sw_probe(struct ac_sess *S, int present)
{
    ac_sw = 1;
    int on = 0;
    for (int f = 0; f < ASUS_NFAN; f++) {
        if (!(present >> f & 1)) continue;
        uint32_t arg[6] = { ac_ctl[f], 0, 0, 0, 0, 0 };
        struct ac_val v;
        if (ac_wmi(S, ac_dsts, arg, &v) > 0 && v.t == AV_INT && (uint32_t)v.i != AW_UNSUPPORTED && (v.i & AW_PRESENT)) {
            ac_has |= 1 << f;
            if (v.i & AW_FULL) on |= 1 << f;
        }
    }
    ac_close(S);
    if (!(ac_has & 1)) {
        kmfree(S);
        ksnprintf(ac_why, sizeof ac_why, "the firmware has no full-speed switch for the CPU fan (DSTS %#x)", (unsigned)ac_ctl[0]);
        klog(KLOG_INFO, "sensors: ASUS fans: %s; the controller keeps its own curves", ac_why);
        return;
    }
    char dl[160] = "";
    int dn = 0;
    for (int f = 0; f < ASUS_NFAN; f++) {                        /* each switch's DEVS dry: 0 (auto), nothing written */
        if (!(ac_has >> f & 1)) continue;
        int bad = ac_open(S);
        if (!bad) {
            S->io.dry = 1;
            S->io.raw = 1;
            bad = ac_sw_wr(S, f, 0);
            unsigned w = S->io.nw[0] + S->io.nw[1] + S->io.nw[3];
            if (!bad && !w) { bad = -1; ksnprintf(ac_why, sizeof ac_why, "DEVS %#x writes nothing", (unsigned)ac_ctl[f]); }
            if (!bad) dn = cat(dl, sizeof dl, dn, "%s%s %u", dn ? ", " : "", ac_short[f], w);
            ac_close(S);
        }
        if (bad) {
            ac_has &= ~(1 << f);
            klog(KLOG_INFO, "sensors: ASUS full-speed switch of the %s fan: the dry run of DEVS refused it (%s); that fan stays the controller's", ac_short[f], ac_why);
        }
    }
    kmfree(S);
    if (!(ac_has & 1)) { ksnprintf(ac_why, sizeof ac_why, "the CPU fan's switch did not pass its dry run"); klog(KLOG_INFO, "sensors: ASUS fans: %s; the controller keeps its own curves", ac_why); return; }
    ac_state = 1;
    ac_why[0] = 0;
    fan_ctl = 1;
    klog(KLOG_INFO, "sensors: ASUS fans: full speed through WMI (DEVS %#x/%#x/%#x; dry runs: %s writes, none done); levels max and auto (the "
         "controller's own curves); custom curves off: they move the power limits on this firmware (sensors.asuscurves=1)",
         (unsigned)ac_ctl[0], (unsigned)ac_ctl[1], (unsigned)ac_ctl[2], dl);
    void *mt = 0;
    size_t mn = 0;
    int left = !vfs_read_all(AC_MARK, &mt, &mn, 4096);
    if (mt) kmfree(mt);
    if (left || (on & ac_has)) {
        ac_mark_on = left;
        ac_written = ac_has;
        ac_restore(on & ac_has ? "full speed was on at the start" : "left by a DeviOS before");
    }
}

/* once, on CPU 0, after the readings work: what the firmware offers, each fan's DEVS tried dry; control only when all is sane */
static void ac_probe(void)
{
    ac_state = -1;
    if (kcmdline_has("sensors.asusfan=0")) { ksnprintf(ac_why, sizeof ac_why, "sensors.asusfan=0"); return; }
    struct ac_sess *S = kmalloc(sizeof *S);
    if (!S) { ksnprintf(ac_why, sizeof ac_why, "no memory"); return; }
    int present = 0;
    for (int f = 0; f < ASUS_NFAN; f++) if (asus_lo[f]) present |= 1 << f;
    if (ac_open(S)) {
        kmfree(S);
        klog(KLOG_INFO, "sensors: ASUS fan curves: %s; the controller keeps its own", ac_why);
        return;
    }
    if (!kcmdline_has("sensors.asuscurves=1")) { ac_sw_probe(S, present); return; }
    uint32_t arg[6] = { AW_THROTTLE, 0, 0, 0, 0, 0 };
    struct ac_val v;
    ac_mode = 0;
    if (ac_wmi(S, ac_dsts, arg, &v) > 0 && v.t == AV_INT && (uint32_t)v.i != AW_UNSUPPORTED && (v.i & AW_PRESENT)) {
        ac_mode_raw = (int)(v.i & 0xFFFF);
        if (ac_mode_raw <= 2) ac_mode = ac_mode_raw;
    }
    char w0[96] = "";
    for (int m = 0; m < 3; m++)
        for (int f = 0; f < ASUS_NFAN; f++) {
            if (!(present >> f & 1)) continue;
            if (!ac_curve_rd(S, f, m, ac_fw[m][f])) ac_fwok[m] |= 1 << f;
            else if (!w0[0] && aml_why(S->a)[0]) ksnprintf(w0, sizeof w0, "%s", aml_why(S->a));
        }
    ac_close(S);
    ac_has = ac_fwok[ac_mode] & present;
    if (!(ac_has & 1)) {
        kmfree(S);
        ksnprintf(ac_why, sizeof ac_why, "the firmware gives no CPU fan curve (DSTS %#x%s%s)", (unsigned)ac_dev[0], w0[0] ? ": " : "", w0);
        klog(KLOG_INFO, "sensors: ASUS fan curves: %s; the controller keeps its own", ac_why);
        return;
    }
    char dl[160] = "";
    int dn = 0;
    for (int f = 0; f < ASUS_NFAN; f++) {                        /* each DEVS dry: the firmware's own curve, nothing written */
        if (!(ac_has >> f & 1)) continue;
        int bad = ac_open(S);
        if (!bad) {
            S->io.dry = 1;
            bad = ac_curve_wr(S, f, ac_fw[ac_mode][f]);
            unsigned w = S->io.nw[0] + S->io.nw[1] + S->io.nw[3];
            if (!bad && !w) { bad = -1; ksnprintf(ac_why, sizeof ac_why, "DEVS %#x writes nothing", (unsigned)ac_dev[f]); }
            if (!bad) dn = cat(dl, sizeof dl, dn, "%s%s %u (EC %u, I/O %u, memory %u)", dn ? ", " : "", ac_short[f], w,
                               (unsigned)S->io.nw[3], (unsigned)S->io.nw[1], (unsigned)S->io.nw[0]);
            ac_close(S);
        }
        if (bad) {
            ac_has &= ~(1 << f);
            klog(KLOG_INFO, "sensors: ASUS fan curve of the %s fan: the dry run of DEVS refused it (%s); that fan stays the controller's", ac_short[f], ac_why);
        }
    }
    kmfree(S);
    if (!(ac_has & 1)) { ksnprintf(ac_why, sizeof ac_why, "the CPU fan's DEVS did not pass its dry run"); return; }
    ac_state = 1;
    ac_why[0] = 0;
    fan_ctl = 1;
    void *t = 0;
    size_t tn = 0;
    int left = !vfs_read_all(AC_MARK, &t, &tn, 4096), saved = 0;   /* a DeviOS before (a crash, a restart) left its curves in the controller */
    if (left) { saved = ac_mark_load((const char *)t, tn); kmfree(t); }
    char cl[200] = "";
    int n = 0;
    for (int f = 0; f < ASUS_NFAN; f++) {
        if (!(ac_has >> f & 1)) continue;
        const uint8_t *c = ac_fw[ac_mode][f];
        n = cat(cl, sizeof cl, n, "%s%s %d-%d" DEG "C %d-%d%%", n ? ", " : "", ac_short[f], c[0], c[7], c[8], c[15]);
    }
    char rw[24] = "";
    if (ac_mode_raw > 2) ksnprintf(rw, sizeof rw, " (it says %#x)", (unsigned)ac_mode_raw);
    klog(KLOG_INFO, "sensors: ASUS fan curves through WMI (%s; throttle mode %s%s%s, never set): %s; DEVS dry runs: %s writes, none done; "
         "DeviOS sets them for a fan level, auto writes the firmware's back", ac_dsts == AW_DCTS ? "DCTS" : "DSTS", ac_mode_nm[ac_mode],
         ac_mode_raw < 0 ? " assumed" : "", rw, cl, dl);
    if (left) {
        ac_mark_on = 1;
        ac_written = ac_has;
        ac_restore(saved ? "left by a DeviOS before; the firmware's curves as it saved them" : "left by a DeviOS before");
    }
}

/* ------------------------------------------------------------ the level (sensors.c's fan_control), the safety watch */
static int asus_taken(void) { return ac_written != 0; }

/* sensors.c's give_back for this chip */
static void asus_give_back(const char *why)
{
    ac_judge = 0;
    ac_restore(why);
}

/* want: 1 low, 2 high (0, off, is low: a laptop's fans are all kept turning, cpu_fan); t the CPU in m degC.
 * 0, or why the level is dropped (sensors.c then gives the fans back and holds) */
static const char *asus_level(int want, int change, int t)
{
    static char why[140];
    if (ac_state != 1) return "the controller's curves are not DeviOS's to set";
    if (want == 0) want = 1;
    if (ac_sw && want != 2) return "this model offers only max and the controller's own curves";
    uint64_t now = clock_ms();
    if (change) {
        int was = fan_lvl;
        if (ac_apply(want, 0)) {
            ksnprintf(why, sizeof why, "the controller refused %s: %s", ac_sw ? "full speed" : "the curve", ac_why);
            klog(KLOG_WARN, "sensors: fan level %s: %s", want == 2 ? "high" : "low", why);
            return why;
        }
        ac_t_set = now;
        for (int f = 0; f < ASUS_NFAN; f++) { ac_zero[f] = 0; ac_rpm_set[f] = ac_rpm(f); }
        ac_judge = want == 2 && was != 2;
        return 0;
    }
    if (now - ac_t_set < 15000) return 0;
    for (int f = 0; f < ASUS_NFAN; f++) {                        /* a fan that stands still while its curve runs it */
        if (!(ac_has >> f & 1)) continue;
        uint8_t c[16];
        ac_build(f, want, 0, c);
        int d = f == 1 ? c[8] : ac_duty_at(c, t / 1000);         /* the GPU's curve follows the card's heat, not read here: its lowest point */
        int r = ac_rpm(f);
        if (d >= 30 && r == 0) {
            if (++ac_zero[f] >= 3) {
                ksnprintf(why, sizeof why, "the %s fan reads 0 rpm at %d%%", ac_short[f], d);
                klog(KLOG_WARN, "sensors: %s: back to the controller's own curves", why);
                return why;
            }
        } else ac_zero[f] = 0;
    }
    if (ac_judge && now - ac_t_set >= 20000) {                    /* high: some fan that was slow must have sped up */
        ac_judge = 0;
        int judged = 0, moved = 0;
        for (int f = 0; f < ASUS_NFAN; f++) {
            if (!(ac_has >> f & 1) || ac_rpm_set[f] < 0 || ac_rpm_set[f] >= 3500) continue;
            judged++;
            int r = ac_rpm(f);
            moved += r >= ac_rpm_set[f] + ac_rpm_set[f] / 10 && r >= ac_rpm_set[f] + 200;
        }
        if (judged && !moved) {
            ksnprintf(why, sizeof why, "level high moved no fan within 20 s");
            klog(KLOG_WARN, "sensors: %s (the controller ignores %s?): back to its own", why, ac_sw ? "the full-speed switch" : "the custom curves");
            return why;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ learning: sensors curve learn */
static const int al_steps[] = { 100, 90, 80, 70, 60, 50, 40, 30, 20 };
#define AL_NSTEP ((int)(sizeof al_steps / sizeof al_steps[0]))
static int al_on, al_req, al_n, al_np[ASUS_NFAN], al_pt[ASUS_NFAN][AL_NSTEP][2], al_min[ASUS_NFAN], al_max[ASUS_NFAN], al_last[ASUS_NFAN], al_same[ASUS_NFAN];
static int al_stopped_f;                                         /* fans that stood still at a step: none lower */
static uint64_t al_t;
static char al_msg[200];

static void al_json(void);
static void al_end(const char *why)
{
    al_on = 0;
    int lvl = fan_lvl >= 0 ? (fan_lvl == 0 ? 1 : fan_lvl) : -1;   /* the level of before, else the firmware's curves */
    if (ac_apply(lvl, 0)) ac_restore("after learning");
    if (why) {
        ksnprintf(al_msg, sizeof al_msg, "stopped: %s; the curves back", why);
        klog(KLOG_WARN, "sensors: fan curve learning %s", al_msg);
        return;
    }
    al_json();
}

static void al_set(void)
{
    if (ac_apply(3, al_steps[al_n])) { al_end(ac_why); return; }
    al_t = clock_ms();
    for (int f = 0; f < ASUS_NFAN; f++) al_same[f] = 0;
}

static void al_start(void)
{
    al_req = 0;
    if (ac_state != 1 || ac_sw) { ksnprintf(al_msg, sizeof al_msg, "not started: %s", ac_sw ? "only full speed or the controller's own curves here" : ac_why[0] ? ac_why : "no fan curves here"); return; }
    int t = cpu_mc();
    if (t < 0 || t >= (AC_HOT - 10) * 1000) { ksnprintf(al_msg, sizeof al_msg, "not started: the CPU at %d" DEG "C (under %d needed)", t / 1000, AC_HOT - 10); return; }
    al_on = 1;
    al_n = 0;
    al_stopped_f = 0;
    for (int f = 0; f < ASUS_NFAN; f++) { al_np[f] = 0; al_min[f] = -1; al_max[f] = 0; al_last[f] = -1; }
    ksnprintf(al_msg, sizeof al_msg, "learning: step 1 of at most %d (100%%)", AL_NSTEP);
    klog(KLOG_INFO, "sensors: learning the fan curves (flat curves from 100%% down to each fan's lowest running duty; loud for about a minute)");
    al_set();
}

/* every second while learning */
static void al_poll(void)
{
    if (!al_on) return;
    int t = cpu_mc();
    char w[64];
    if (t < 0 || t >= AC_HOT * 1000 || th_on) { ksnprintf(w, sizeof w, "the CPU at %d" DEG "C", t / 1000); al_end(w); return; }
    uint64_t now = clock_ms();
    int settled = 1, d = al_steps[al_n];
    for (int f = 0; f < ASUS_NFAN; f++) {
        if (!(ac_has >> f & 1)) continue;
        int r = ac_rpm(f);
        if (r < 0) { ksnprintf(w, sizeof w, "the %s fan stopped reading", ac_short[f]); al_end(w); return; }
        int dl = r - al_last[f], tol = r / 33 > 40 ? r / 33 : 40;     /* 3%, at least 40 rpm */
        if (dl < 0) dl = -dl;
        al_same[f] = now - al_t >= 2000 && al_last[f] >= 0 && dl <= tol ? al_same[f] + 1 : 0;
        al_last[f] = r;
        if (al_same[f] < 2) settled = 0;
    }
    if (!settled && now - al_t < 6000) return;
    int more = 0;
    for (int f = 0; f < ASUS_NFAN; f++) {
        if (!(ac_has >> f & 1) || (al_stopped_f >> f & 1) || d < ac_floor(ac_fw[ac_mode][f])) continue;
        int r = ac_rpm(f);
        al_pt[f][al_np[f]][0] = d;
        al_pt[f][al_np[f]++][1] = r;
        if (r > al_max[f]) al_max[f] = r;
        if (r > 0) al_min[f] = d;
        else al_stopped_f |= 1 << f;
        if (r > 0 && al_n + 1 < AL_NSTEP && al_steps[al_n + 1] >= ac_floor(ac_fw[ac_mode][f])) more = 1;
    }
    if (!more || ++al_n >= AL_NSTEP) { al_end(0); return; }
    ksnprintf(al_msg, sizeof al_msg, "learning: step %d of at most %d (%d%%)", al_n + 1, AL_NSTEP, al_steps[al_n]);
    al_set();
}

static void al_pts(char *b, size_t cap, int *n, const uint8_t *c)
{
    for (int i = 0; i < 8; i++) *n = cat(b, cap, *n, "%s[%d, %d]", i ? ", " : "[", c[i], c[8 + i]);
    *n = cat(b, cap, *n, "]");
}

/* /var/lib/devios/fancurves.json, the fans contract's format (as sensors_ite.c's ite_json; firmware_curves_by_mode is this chip's own) */
static void al_json(void)
{
    size_t cap = 6144;
    char *b = kmalloc(cap);
    if (!b) return;
    char host[32] = "", when[24] = "";
    void *h = 0;
    size_t hn = 0;
    if (!vfs_read_all("/etc/hostname", &h, &hn, 64) && h) {
        const char *hs = (const char *)h;
        int k = 0;
        while ((size_t)k < hn && hs[k] && hs[k] != '\n' && hs[k] != ' ' && hs[k] != '"' && hs[k] != '\\' && k < (int)sizeof host - 1) { host[k] = hs[k]; k++; }
        host[k] = 0;
        if (host[0] >= 'a' && host[0] <= 'z') host[0] = (char)(host[0] - 32);
    }
    if (h) kmfree(h);
    struct clock_tm tm;
    clock_localtime(clock_time(), &tm);
    ksnprintf(when, sizeof when, "%04d-%02d-%02dT%02d:%02d", tm.year, tm.mon, tm.mday, tm.hour, tm.min);
    int n = cat(b, cap, 0, "{ \"machine\": \"%s\", \"chip\": \"asus-wmi\", \"learned\": \"%s\",\n  \"fans\": [", host[0] ? host : "unknown", when);
    int first = 1;
    for (int f = 0; f < ASUS_NFAN; f++) {
        if (!(ac_has >> f & 1)) continue;
        n = cat(b, cap, n, "%s\n    { \"name\": \"%s\", \"index\": %d,\n      \"firmware_curve\": ", first ? "" : ",", asus_lab[f], f + 1);
        first = 0;
        al_pts(b, cap, &n, ac_fw[ac_mode][f]);
        n = cat(b, cap, n, ", \"firmware_curve_source\": \"WMI DSTS %#010x (throttle mode %s)\",\n      \"firmware_curves_by_mode\": {",
                (unsigned)ac_dev[f], ac_mode_nm[ac_mode]);
        for (int m = 0, k = 0; m < 3; m++) {
            if (!(ac_fwok[m] >> f & 1)) continue;
            n = cat(b, cap, n, "%s \"%s\": ", k++ ? "," : "", ac_mode_nm[m]);
            al_pts(b, cap, &n, ac_fw[m][f]);
        }
        n = cat(b, cap, n, " },\n      \"duty_rpm\": ");
        if (!al_np[f]) n = cat(b, cap, n, "null");
        for (int i = 0; i < al_np[f]; i++) n = cat(b, cap, n, "%s[%d, %d]", i ? ", " : "[", al_pt[f][i][0], al_pt[f][i][1]);
        if (al_np[f]) n = cat(b, cap, n, "]");
        n = al_min[f] >= 0 ? cat(b, cap, n, ", \"min_duty_spinning\": %d, ", al_min[f]) : cat(b, cap, n, ", \"min_duty_spinning\": null, ");
        n = al_max[f] > 0 ? cat(b, cap, n, "\"max_rpm\": %d }", al_max[f]) : cat(b, cap, n, "\"max_rpm\": null }");
    }
    n = cat(b, cap, n, " ],\n  \"temps\": [ { \"name\": \"CPU\", \"source\": \"k10temp\" }");
    struct vfs_stat st;
    if (!vfs_stat("/proc/driver/nvidia", &st)) n = cat(b, cap, n, ", { \"name\": \"GPU\", \"source\": \"nvidia\" }");
    n = cat(b, cap, n, " ] }\n");
    vfs_mkdir_p("/var/lib/devios", 0755);
    int r = vfs_write_all(AC_LEARNED, b, (size_t)n);
    kmfree(b);
    char fl[140] = "";
    int k = 0;
    for (int f = 0; f < ASUS_NFAN; f++)
        if (ac_has >> f & 1) k = cat(fl, sizeof fl, k, "%s%s %d rpm at 100%%, turns from %d%%", k ? "; " : "", ac_short[f], al_max[f], al_min[f]);
    ksnprintf(al_msg, sizeof al_msg, "learned %s: %s%s", when, fl, r ? " (" AC_LEARNED " not written)" : "");
    klog(KLOG_INFO, "sensors: fan curves learned (%s)%s", fl, r ? "; " AC_LEARNED " could not be written" : ", in " AC_LEARNED);
}

/* fan_control's first word for this chip (every pass on CPU 0, before anything else): 1 it did the pass (a shutdown, the learning) */
static int asus_ctl_pre(void)
{
    if (ac_state != 1) return 0;
    int (*stopping)(void) = (int (*)(void))(uintptr_t)mod_symbol("power_stopping");
    if (ac_down || (stopping && stopping())) {                   /* the firmware's curves before the power goes */
        if (!ac_down) { al_on = al_req = 0; fan_lvl = -1; ac_restore("the machine shuts down"); }
        ac_down = 1;
        return 1;
    }
    if (al_req && !al_on) al_start();
    if (!al_on) return 0;
    al_poll();
    return 1;
}

/* sensors curve [learn] (any CPU: the learning itself runs in the poller, on CPU 0) */
static int asus_curve_cmd(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[2], "learn")) {
        if (ac_state != 1 || ac_sw) { p_printf("sensors: no fan curves to learn here (%s)\n", ac_sw ? "only full speed or the controller's own curves" : ac_why[0] ? ac_why : "not looked at yet"); return 1; }
        if (al_on || al_req) { p_printf("sensors: already learning (%s)\n", al_msg); return 0; }
        al_req = 1;
        p_printf("sensors: learning the fan curves: about a minute, the fans get loud; `sensors curve` shows how far, the result goes to %s\n", AC_LEARNED);
        return 0;
    }
    if (argc != 2) { p_printf("usage: sensors curve [learn]\n"); return 2; }
    if (ac_sw) {
        p_printf("ASUS fans (WMI DEVS %#x/%#x/%#x): %s\n", (unsigned)ac_ctl[0], (unsigned)ac_ctl[1], (unsigned)ac_ctl[2],
                 ac_state == 1 ? "full speed for max, the controller's own curves otherwise" : ac_why[0] ? ac_why : "not looked at yet");
        for (int f = 0; f < ASUS_NFAN; f++)
            if (ac_has >> f & 1) p_printf("  %s fan: %s\n", ac_short[f], ac_written >> f & 1 ? "full speed (DeviOS)" : "the controller's own curve");
        p_printf("custom curves: off (on this firmware they switch its Manual mode, which moves the power limits; sensors.asuscurves=1)\n");
        return 0;
    }
    p_printf("ASUS fan curves (WMI %s): %s\n", ac_dsts == AW_DCTS ? "DCTS" : "DSTS",
             ac_state == 1 ? "DeviOS sets them for a fan level" : ac_why[0] ? ac_why : "not looked at yet");
    if (ac_state == 1 || ac_fwok[0] | ac_fwok[1] | ac_fwok[2])
        p_printf("throttle policy: %s%s (read, never set)\n", ac_mode_nm[ac_mode], ac_mode_raw < 0 ? " (assumed: the firmware says none)" : "");
    for (int m = 0; m < 3; m++)
        for (int f = 0; f < ASUS_NFAN; f++) {
            if (!(ac_fwok[m] >> f & 1)) continue;
            const uint8_t *c = ac_fw[m][f];
            p_printf("  %s fan, %s%s:", ac_short[f], ac_mode_nm[m], m == ac_mode ? " (in effect)" : "");
            for (int i = 0; i < 8; i++) p_printf(" %d" DEG "C %d%%", c[i], c[8 + i]);
            p_printf("\n");
        }
    if (ac_written) p_printf("DeviOS's curves are in the controller now (%s)\n", al_on ? "learning" : fan_lvl == 2 ? "level high" : "level low");
    p_printf("learning: %s\n", al_msg[0] ? al_msg : "not in this start");
    return 0;
}
