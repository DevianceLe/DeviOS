/* osmode.c -- acpi.ko's OS mode (laptop-osmode): the firmware is told that an ACPI OS runs, as Linux tells
 * it at its start.  Part of acpi.ko: acpi_mod.c includes it after aml.c (compiled there with AML_WITH_EC and
 * AML_WITH_NOTIFY) and power.c (find_table, rd32, and s5prep.c's table list and machine access).
 *
 * OFF unless switched on: `acpi.osmode=1` on the command line, or a line `osmode 1` (also `osmode=1`) in
 * /etc/devios/acpi.conf; the command line wins. Their embedded
 * controller keeps the NVIDIA card's power brake on while, as far as the firmware knows, no ACPI OS runs
 * (docs/nvidia.md, "The laptops' slow cards").  Without the switch nothing below runs: the Dell laptop and the desktops
 * are as before.
 *
 * With it, once at a fresh start (the task acpi-osmode, osm_start):
 *  1. ACPI mode: if PM1a control's SCI_EN is clear, the FADT's ACPI_ENABLE goes to SMI_CMD and SCI_EN is awaited (3 s
 *     at most, as ACPICA's acpi_enable).  The SCI itself stays masked (IRQ 9 has no handler here): events are polled.
 *  2. A namespace that stays (the DSDT and the SSDTs, as s5prep.c lists them), with the machine for real: memory, ports
 *     (ACPICA's protected ones dropped, as s5prep.c), PCI configuration, and the EmbeddedControl space through the
 *     controller's own ports (the ECDT's, else the PNP0C09 device's _CRS): RD_EC 0x80, WR_EC 0x81, IBF/OBF waited for,
 *     50 ms at most a step.
 *  3. _REG(3, 1) on the controller's device, and on every other device that has an EmbeddedControl region, as ACPICA
 *     runs it when Linux's ec driver installs its handler; also when the device has no such region (ACPICA's "orphan"
 *     _REG: the ASUS laptops' EC0 sets ECOK = 1 and nothing else).  The _REG methods of other spaces (PCI_Config: AMD's
 *     bridges, the network chip) are not run: they arm runtime power paths that DeviOS never takes.
 *  4. _PSR of each AC adapter (ACPI0003) once, as Linux's ac driver at its start.  On the ASUS laptops it now reads the
 *     controller (ACIN, PDIN) and, on the first call, sends the Radeon's ATIF notice (AFN4) and AMD's ALIB function 1
 *     (the SMU's AC/DC power limits for the processor).
 * Then, every 250 ms (a poller of the main loop: one read of the controller's status port): SCI_EVT (bit 5) means the
 * controller has events queued.  A task reads them with QR_EC (0x84) until SCI_EVT is clear or it answers 0, and runs
 * each one's _Qxx (5 s at most an evaluation; a Sleep in the AML sleeps the task, it does not spin).  Every query is
 * read, so the controller's queue never stalls; a query with no _Qxx, or whose _Qxx stopped, is logged once.
 * Notify from the AML: an AC adapter's (0x00, 0x01, 0x80) runs its _PSR again, as Linux's ac driver; the graphics card's
 * D-notifier D1 (what nvidia.ko gives the card at its start) is answered as NVIDIA's driver answers it (GPS 0x13: the ASUS
 * NOD2 stops repeating its Notify), D2..D5 are logged and end that evaluation (the card keeps D1: nothing here limits it,
 * and NOD2 would repeat its Notify for 12 s); any other Notify is logged once by object.
 *
 * Not done (Linux does it, nothing here needs it): _INI, \_PIC, the GPE methods (_Lxx, _Exx: GPIO, PCIe), the GPIO
 * events (the ASUS power button: SSDT's _AEI), ASUS's ATKD.INIT (its EC events stay plain Notifies), the battery's
 * _BST/_BIX after its Notify, _BTP, any charge, fan, thermal or CPU-limit method of DeviOS's own accord.  The power-off
 * (s5prep.c) keeps its own namespace, as before.
 *
 * The namespace's objects are never given back while it runs (aml.c's arena): past OSM_REBUILD_KB more than right after
 * it was built it is built again (_REG and _PSR again; AML variables back to the tables' values), logged.
 *
 * One try: the start marks /var/lib/devios/acpi-osmode.try "trying" and, 2 minutes later, "ok"; a start that finds "trying"
 * after a shutdown that was not clean leaves the OS mode off from then on ("failed") until that file is removed (osm_try_ok).
 *
 * The controller is shared: sensors.ko's own EC transactions take the same lock (acpi_ec_lock and acpi_ec_unlock,
 * exported by acpi_mod.c, found with mod_symbol), so two users never interleave a transaction.
 *
 * Log (one line each): "acpi: OS mode: ACPI mode ...", "acpi: OS mode: embedded controller ...", "acpi: OS mode: _PSR
 * ...", "acpi: OS mode: EC event 0xNN ..." the first time each number comes. */

#define OSM_POLL_MS      250
#define OSM_EVAL_MS      5000          /* one evaluation, at most */
#define OSM_EC_STEP      5000          /* polls of 10 us: 50 ms for one step of an EC transaction */
#define OSM_QROUND       32            /* queries read in one round of the task */
#define OSM_REBUILD_KB   4096
#define OSM_LAYOUT       (0x05D0u ^ (uint32_t)sizeof(struct aml) ^ (uint32_t)sizeof(struct aml_node) << 12)
#define OSM_NPEND        4

#define EC_OBF     0x01
#define EC_IBF     0x02
#define EC_SCI_EVT 0x20
#define EC_RD      0x80
#define EC_WR      0x81
#define EC_QR      0x84

#ifndef OSM_HOSTTEST
#include "klib.h"
static uint8_t osm_in8(uint16_t p) { return inb(p); }
static void osm_out8(uint16_t p, uint8_t v) { outb(p, v); }
static uint16_t osm_in16(uint16_t p) { return inw(p); }
static void osm_udelay(uint32_t us) { delay_us(us); }
static void osm_sleep(uint32_t ms) { task_sleep_ms(ms); }
static uint64_t osm_now(void) { return clock_ms(); }
#define osm_log(...) klog(KLOG_INFO, __VA_ARGS__)
static struct s5io osm_mio;            /* s5prep.c's machine for the AML: probe 0, real accesses */
static int osm_mrd(int space, uint64_t addr, int bits, uint64_t *v) { return s5_rd(&osm_mio, space, addr, bits, v); }
static int osm_mwr(int space, uint64_t addr, int bits, uint64_t v) { return s5_wr(&osm_mio, space, addr, bits, v); }
#endif

/* the machine's tables and tasks (the end of this file; the PC's test gives its own) */
static int osm_tables(const uint8_t **list, uint32_t *lens, int cap);
static int osm_fadt(uint16_t *cnt, uint16_t *smi, uint8_t *en);
static int osm_ecdt(uint16_t *data, uint16_t *cmd, int *gpe, struct aml_node **dev);
static int osm_spawn(const char *name, void (*fn)(void *), void *arg);
static void osm_button(void);

/* ------------------------------------------------------------ state (file level: adopted by the next version of acpi.ko) */
static int osm_on;                     /* the switch, read at a fresh start */
static int osm_state;                  /* 0 off, 1 starting, 2 running, -1 given up */
static struct aml *osm_a;              /* the namespace that stays */
static uint32_t osm_layout;            /* OSM_LAYOUT of the version that built osm_a */
static uint32_t osm_base_kb;           /* its arena right after it was built */
static struct aml_node *osm_ecdev;     /* the controller's device */
static uint16_t osm_ec_data, osm_ec_cmd;
static int osm_ec_gpe = -1;
static kspinlock osm_ec_lk;            /* one EC transaction at a time (sensors.ko too: acpi_ec_lock) */
static volatile int osm_running;       /* a task evaluates in osm_a */
static uint64_t osm_deadline;          /* osm_now: past it the machine refuses (the evaluation stops) */
static uint64_t osm_next;              /* the poller's next look */
static uint8_t osm_seen[32], osm_bad[32], osm_dseen[8];
static uint32_t osm_nq, osm_nq_bad, osm_ec_err, osm_rebuilds;
static struct aml_node *osm_pend[OSM_NPEND];   /* AC adapters a Notify asked about */
static int osm_npend;
static struct aml_node *osm_nlog[16];  /* objects whose other Notify was logged */
static int osm_nnlog;
static int osm_psr_last[4];
static struct aml_node *osm_adp[4];
static int osm_nadp;
static int osm_stop_d;                 /* the evaluation ended at a D-notifier (not a failure of the firmware) */
static int osm_ec_row;                 /* rounds in a row whose query the controller did not answer: the poller slows down */
static uint64_t osm_ok_at;             /* osm_now: the one try's "ok" is written then (0: not, or done) */

/* ------------------------------------------------------------ the embedded controller */
static int osm_ec_wait(int full)
{
    for (int i = 0; i < OSM_EC_STEP; i++) {
        uint8_t st = osm_in8(osm_ec_cmd);
        if (full ? (st & EC_OBF) : !(st & EC_IBF)) return 0;
        osm_udelay(10);
    }
    return -1;
}

/* exported (acpi_mod.c): sensors.ko takes it around each of its own EC transactions.  0 taken, -1 busy for 200 ms */
int acpi_ec_lock(void)
{
    for (int i = 0; i < 20000; i++) {
        if (kspin_trylock(&osm_ec_lk)) return 0;
        osm_udelay(10);
    }
    return -1;
}
void acpi_ec_unlock(void) { kspin_unlock(&osm_ec_lk); }

/* one transaction: cmd EC_RD (addr -> *v), EC_WR (addr, *v), EC_QR (-> *v).  0, or -1 (the controller did not answer) */
static int osm_ec_txn(uint8_t cmd, uint8_t addr, uint8_t *v)
{
    if (!osm_ec_cmd || acpi_ec_lock()) return -1;
    int rc = -1;
    for (int i = 0; i < 8 && (osm_in8(osm_ec_cmd) & EC_OBF); i++) (void)osm_in8(osm_ec_data);    /* a byte nobody took */
    if (osm_ec_wait(0)) goto out;
    osm_out8(osm_ec_cmd, cmd);
    if (cmd == EC_QR) {
        if (osm_ec_wait(1)) goto out;
        *v = osm_in8(osm_ec_data);
        rc = 0;
        goto out;
    }
    if (osm_ec_wait(0)) goto out;
    osm_out8(osm_ec_data, addr);
    if (cmd == EC_WR) {
        if (osm_ec_wait(0)) goto out;
        osm_out8(osm_ec_data, *v);
        rc = osm_ec_wait(0);
        goto out;
    }
    if (osm_ec_wait(1)) goto out;
    *v = osm_in8(osm_ec_data);
    rc = 0;
out:
    acpi_ec_unlock();
    if (rc) osm_ec_err++;
    return rc;
}

/* ------------------------------------------------------------ the machine for the interpreter */
static int osm_late(void) { return osm_deadline && osm_now() > osm_deadline; }
static int osm_rd(void *h, int space, uint64_t addr, int bits, uint64_t *v)
{
    (void)h;
    *v = 0;
    if (osm_late()) return -1;
    if (space == AML_SPACE_EC) {
        uint8_t b = 0;
        if (addr > 0xFF || osm_ec_txn(EC_RD, (uint8_t)addr, &b)) return -1;
        *v = b;
        return 0;
    }
    return osm_mrd(space, addr, bits, v);
}
static int osm_wr(void *h, int space, uint64_t addr, int bits, uint64_t v)
{
    (void)h;
    if (osm_late()) return -1;
    if (space == AML_SPACE_EC) {
        uint8_t b = (uint8_t)v;
        return addr > 0xFF ? -1 : osm_ec_txn(EC_WR, (uint8_t)addr, &b);
    }
    return osm_mwr(space, addr, bits, v);
}
static void osm_stall(void *h, uint32_t us)
{
    (void)h;
    if (osm_late()) return;
    if (us >= 1000) osm_sleep((us + 999) / 1000);      /* Sleep: the task sleeps, the main loop goes on */
    else osm_udelay(us);
}
static void *osm_alloc(void *h, size_t n) { (void)h; return kmalloc(n); }
static void osm_release(void *h, void *p) { (void)h; kmfree(p); }

/* ------------------------------------------------------------ the namespace */
static int osm_bit(uint8_t *set, int k) { int r = set[k >> 3] >> (k & 7) & 1; set[k >> 3] |= (uint8_t)(1u << (k & 7)); return r; }

/* the device's _HID ("PNP0C09", "ACPI0003"): a name holding an EISA id or a string */
static int osm_hid_is(struct aml_node *dev, const char *id)
{
    struct aml_node *h = alias_of(child_of(dev, seg32((const uint8_t *)"_HID")));
    if (!h || h->type != NT_NAME) return 0;
    char t[9];
    if (h->val.t == AV_INT) {
        uint32_t v = (uint32_t)h->val.i;
        uint8_t b0 = (uint8_t)v, b1 = (uint8_t)(v >> 8), b2 = (uint8_t)(v >> 16), b3 = (uint8_t)(v >> 24);
        const char *hx = "0123456789ABCDEF";
        t[0] = (char)(((b0 >> 2) & 0x1F) + 0x40);
        t[1] = (char)((((b0 & 3) << 3) | (b1 >> 5)) + 0x40);
        t[2] = (char)((b1 & 0x1F) + 0x40);
        t[3] = hx[b2 >> 4]; t[4] = hx[b2 & 15]; t[5] = hx[b3 >> 4]; t[6] = hx[b3 & 15];
        t[7] = 0;
    } else if (h->val.t == AV_STR && h->val.o) {
        uint32_t n = h->val.o->len < 8 ? h->val.o->len : 8;
        am_copy(t, h->val.o->b, n);
        t[n] = 0;
        while (n && !t[n - 1]) n--;
    } else return 0;
    return !strcmp(t, id);
}

/* every device with _HID id under n, depth first, into out[0..cap) */
static int osm_find_hid(struct aml_node *n, const char *id, struct aml_node **out, int k, int cap, int depth)
{
    if (depth > 16) return k;
    for (struct aml_node *c = n->child; c && k < cap; c = c->next) {
        if (c->type == NT_DEVICE && osm_hid_is(c, id)) out[k++] = c;
        if (c->child) k = osm_find_hid(c, id, out, k, cap, depth + 1);
    }
    return k;
}

/* an evaluation of node n with integer arguments; *out its value.  1 done, -1 stopped (aml_why) */
static int osm_eval(struct aml_node *n, int argc, const uint64_t *argv, struct av *out)
{
    struct av r;
    osm_stop_d = 0;
    osm_deadline = osm_now() + OSM_EVAL_MS;
    int rc = run_node(osm_a, n, argc, argv, &r);
    if (rc > 0) deref(osm_a, &r, out);
    else v_int(out, 0);
    if (osm_a->err) rc = -1;
    osm_deadline = 0;
    return rc;
}

/* the controller's ports from its _CRS: the first I/O descriptor the data register, the second command/status */
static int osm_ec_crs(struct aml_node *ec, uint16_t *data, uint16_t *cmd)
{
    struct aml_node *c = alias_of(child_of(ec, seg32((const uint8_t *)"_CRS")));
    struct av v;
    if (!c || osm_eval(c, 0, 0, &v) <= 0 || v.t != AV_BUF || !v.o) return -1;
    const uint8_t *b = v.o->b;
    uint32_t len = v.o->len;
    uint16_t p[2];
    int np = 0;
    for (uint32_t i = 0; i < len && np < 2; ) {
        uint8_t t = b[i];
        if (t & 0x80) {                                          /* a large descriptor */
            if (i + 3 > len) break;
            i += 3u + (uint32_t)(b[i + 1] | b[i + 2] << 8);
            continue;
        }
        uint32_t n = t & 7;
        int ty = (t >> 3) & 0x0F;
        if (ty == 0x0F || i + 1 + n > len) break;                /* the end tag */
        if (ty == 0x08 && n >= 7) p[np++] = (uint16_t)(b[i + 2] | b[i + 3] << 8);              /* I/O port: its minimum */
        else if (ty == 0x09 && n >= 3) p[np++] = (uint16_t)((b[i + 1] | b[i + 2] << 8) & 0x3FF);   /* fixed I/O */
        i += 1 + n;
    }
    if (np < 2 || !p[0] || !p[1] || p[0] == p[1]) return -1;
    *data = p[0];
    *cmd = p[1];
    return 0;
}

static void osm_notify(struct aml *a, struct aml_node *n, uint64_t v);

static int osm_has_ec_region(struct aml_node *dev)
{
    for (struct aml_node *c = dev->child; c; c = c->next) if (c->type == NT_REGION && c->space == AML_SPACE_EC) return 1;
    return 0;
}
/* _REG(3, 1) of every device under n that has an EmbeddedControl region (the controller's own is run by the caller) */
static int osm_reg_regions(struct aml_node *n, int depth, char *names, int cap)
{
    int k = 0;
    if (depth > 16) return 0;
    for (struct aml_node *c = n->child; c; c = c->next) {
        if (c->type == NT_DEVICE && c != osm_ecdev && osm_has_ec_region(c)) {
            struct aml_node *r = alias_of(child_of(c, seg32((const uint8_t *)"_REG")));
            if (r && r->type == NT_METHOD) {
                uint64_t arg[2] = { AML_SPACE_EC, 1 };
                struct av o;
                int rc = osm_eval(r, 2, arg, &o);
                char p[48];
                aml_path(c, p, sizeof p);
                int m = (int)strlen(names);
                ksnprintf(names + m, (size_t)(cap - m), ", %s._REG %s", p, rc > 0 ? "run" : "STOPPED");
                k++;
            }
        }
        if (c->child) k += osm_reg_regions(c, depth + 1, names, cap);
    }
    return k;
}

/* the namespace, the controller, its _REG.  0, or -1 (logged) */
static int osm_build(void)
{
    const uint8_t *list[48];
    uint32_t lens[48];
    int nt = osm_tables(list, lens, 48);
    if (nt <= 0) { osm_log("acpi: OS mode: no DSDT to read: nothing done"); return -1; }
    struct aml_io io = { 0, osm_rd, osm_wr, osm_stall, osm_alloc, osm_release };
    struct aml *a = aml_open(&io);
    if (!a) { osm_log("acpi: OS mode: no memory for the AML interpreter"); return -1; }
    for (int i = 0; i < nt; i++) aml_load(a, list[i], lens[i]);
    aml_set_notify(a, osm_notify);
    osm_a = a;
    osm_layout = OSM_LAYOUT;
    osm_npend = 0;
    osm_nadp = 0;
    osm_nnlog = 0;

    /* the controller: the ECDT's ports and device, else the first PNP0C09 with I/O ports in its _CRS */
    struct aml_node *ecs[4];
    int nec = 0;
    uint16_t d = 0, c = 0;
    const char *from = "_CRS";
    osm_ecdev = 0;
    if (osm_ecdt(&d, &c, &osm_ec_gpe, &osm_ecdev) == 0 && osm_ecdev) from = "ECDT";
    else {
        d = c = 0;
        osm_ecdev = 0;
        nec = osm_find_hid(a->root, "PNP0C09", ecs, 0, 4, 0);
        for (int i = 0; i < nec && !osm_ecdev; i++)
            if (!osm_ec_crs(ecs[i], &d, &c)) osm_ecdev = ecs[i];
        if (osm_ecdev) {
            struct aml_node *g = alias_of(child_of(osm_ecdev, seg32((const uint8_t *)"_GPE")));
            osm_ec_gpe = g && g->type == NT_NAME && g->val.t == AV_INT ? (int)g->val.i : -1;
        }
    }
    struct aml_stats st;
    aml_stats(a, &st);
    if (!osm_ecdev) {
        osm_log("acpi: OS mode: %u tables, %u objects; no embedded controller (%d PNP0C09 without ports): no _REG, no EC events",
                st.tables, st.nodes, nec);
        osm_ec_data = osm_ec_cmd = 0;
    } else {
        osm_ec_data = d;
        osm_ec_cmd = c;
        aml_set_ec(a, 1);
        char p[64], more[200] = "";
        aml_path(osm_ecdev, p, sizeof p);
        struct aml_node *r = alias_of(child_of(osm_ecdev, seg32((const uint8_t *)"_REG")));
        int rc = 0;
        const char *why = "";
        if (r && r->type == NT_METHOD) {
            uint64_t arg[2] = { AML_SPACE_EC, 1 };          /* "the OS serves EmbeddedControl now" */
            struct av o;
            rc = osm_eval(r, 2, arg, &o);
            if (rc < 0) why = aml_why(a);
        }
        osm_reg_regions(a->root, 0, more, (int)sizeof more);
        osm_log("acpi: OS mode: %u tables, %u objects, %u KB; embedded controller %s (%s): data %#x, command %#x, GPE %d, status %02x; "
                "_REG(3, 1) %s%s%s", st.tables, st.nodes, st.arena_kb, p, from, d, c, osm_ec_gpe, osm_in8(c),
                !r ? "none" : rc > 0 ? "run" : "STOPPED: ", why, more);
    }
    aml_stats(a, &st);
    osm_base_kb = st.arena_kb;
    return 0;
}

/* _PSR of AC adapter k: logged the first time and when it changes */
static void osm_psr(int k)
{
    struct aml_node *ps = alias_of(child_of(osm_adp[k], seg32((const uint8_t *)"_PSR")));
    if (!ps) return;
    uint32_t r0, w0;
    struct aml_stats st;
    aml_stats(osm_a, &st);
    r0 = st.reads;
    w0 = st.writes;
    uint64_t t0 = osm_now();
    struct av v;
    int rc = osm_eval(ps, 0, 0, &v);
    aml_stats(osm_a, &st);
    int on = rc > 0 && v.t == AV_INT ? (int)(v.i & 1) : -1;
    if (on == osm_psr_last[k] && rc > 0) return;
    osm_psr_last[k] = on;
    char p[64];
    aml_path(osm_adp[k], p, sizeof p);
    if (rc > 0) osm_log("acpi: OS mode: %s._PSR: %s (%u reads, %u writes, %u ms)", p, on ? "mains" : "battery",
                        st.reads - r0, st.writes - w0, (unsigned)(osm_now() - t0));
    else osm_log("acpi: OS mode: %s._PSR STOPPED: %s", p, aml_why(osm_a));
}

/* the AC adapters that a Notify asked about, after the evaluation that sent it */
static void osm_pending(void)
{
    for (int guard = 0; osm_npend && guard < 8; guard++) {
        struct aml_node *n = osm_pend[--osm_npend];
        for (int k = 0; k < osm_nadp; k++) if (osm_adp[k] == n) osm_psr(k);
    }
    osm_npend = 0;
}

/* NVIDIA's answer to a D-notifier, as its driver gives it after the card took D1: GPS (the _DSM of revision 0x200) function
 * 0x13 with the post-power-state notice for D1 (the same argument nvidia.ko's start leads to; it
 * writes no region and sets the firmware's RDNT to 0xD1, which ends the ASUS NOD2's loop).  Run inside the Notify, as a
 * method the AML called.  1 answered, 0 not (no _DSM, or it stopped) */
static const uint8_t osm_gps_uuid[16] = { 0x01, 0x2d, 0x13, 0xa3, 0xda, 0x8c, 0xba, 0x49, 0xa5, 0x2e, 0xbc, 0x9d, 0x46, 0xdf, 0x6b, 0x81 };
static int osm_gps_d1(struct aml *a, struct aml_node *card)
{
    struct aml_node *dsm = alias_of(child_of(card, seg32((const uint8_t *)"_DSM")));
    if (!dsm || dsm->type != NT_METHOD || (dsm->mflags & 7) != 4) return 0;
    struct av args[7], out;
    for (int i = 0; i < 7; i++) v_int(&args[i], 0);
    if (v_obj(a, &args[0], AV_BUF, 16) || v_obj(a, &args[3], AV_BUF, 4)) return 0;
    am_copy(args[0].o->b, osm_gps_uuid, 16);
    v_int(&args[1], 0x200);
    v_int(&args[2], 0x13);
    args[3].o->b[0] = 0x04;                             /* D1 taken (aux power state P0) */
    call(a, dsm, args, 4, &out);
    return !a->err;
}

static void osm_notify(struct aml *a, struct aml_node *n, uint64_t v)
{
    char p[64];
    if (v >= 0xD1 && v <= 0xD5) {                       /* the graphics card's D-notifier */
        int first = !osm_bit(osm_dseen, (int)(v - 0xD0));
        if (v == 0xD1 && osm_gps_d1(a, n)) {            /* D1, what the card has (nvidia.ko gives it at its start): answered */
            if (first) {
                aml_path(n, p, sizeof p);
                osm_log("acpi: OS mode: the firmware asks the graphics card for D1 (Notify %s, 0xd1): answered as NVIDIA's driver does (GPS 0x13)", p);
            }
            return;
        }
        if (first) {
            aml_path(n, p, sizeof p);
            osm_log("acpi: OS mode: the firmware asks the graphics card for D%d (Notify %s, %#x): not passed on, that event ends here (the card keeps D1)",
                    (int)(v - 0xD0), p, (unsigned)v);
        }
        osm_stop_d = 1;
        fail(a, "a D-notifier for the graphics card");
        return;
    }
    for (int k = 0; k < osm_nadp; k++)
        if (osm_adp[k] == n && (v == 0 || v == 1 || v == 0x80)) {
            int have = 0;
            for (int i = 0; i < osm_npend; i++) have |= osm_pend[i] == n;
            if (!have && osm_npend < OSM_NPEND) osm_pend[osm_npend++] = n;
            return;
        }
    for (int i = 0; i < osm_nnlog; i++) if (osm_nlog[i] == n) return;
    if (osm_nnlog < 16) osm_nlog[osm_nnlog++] = n;
    aml_path(n, p, sizeof p);
    osm_log("acpi: OS mode: Notify(%s, %#x): nobody listens (logged once for this object)", p, (unsigned)v);
}

/* ------------------------------------------------------------ events */
static void osm_query(int q)
{
    char nm[8] = "_Q";
    const char *hx = "0123456789ABCDEF";
    nm[2] = hx[q >> 4];
    nm[3] = hx[q & 15];
    nm[4] = 0;
    osm_nq++;
    struct aml_node *m = alias_of(child_of(osm_ecdev, seg32((const uint8_t *)nm)));
    if (!m || m->type != NT_METHOD) {
        if (!osm_bit(osm_seen, q)) osm_log("acpi: OS mode: EC event %#04x: no %s (read, nothing to run)", q, nm);
        return;
    }
    struct aml_stats st;
    aml_stats(osm_a, &st);
    uint32_t r0 = st.reads, w0 = st.writes;
    uint64_t t0 = osm_now();
    struct av v;
    int rc = osm_eval(m, 0, 0, &v);
    int dn = osm_stop_d;
    aml_stats(osm_a, &st);
    if (rc < 0 && !dn) {
        osm_nq_bad++;
        if (!osm_bit(osm_bad, q))
            osm_log("acpi: OS mode: EC event %#04x: %s STOPPED after %u ms: %s (logged once)", q, nm, (unsigned)(osm_now() - t0), aml_why(osm_a));
    } else if (!osm_bit(osm_seen, q))
        osm_log("acpi: OS mode: EC event %#04x: %s run%s (%u reads, %u writes, %u ms; logged the first time)", q, nm,
                dn ? " to the card's D-notifier" : "", st.reads - r0, st.writes - w0, (unsigned)(osm_now() - t0));
    osm_pending();
}

/* the arena only grows while the namespace stays: past OSM_REBUILD_KB more, build it again */
static void osm_trim(void)
{
    struct aml_stats st;
    aml_stats(osm_a, &st);
    if (st.arena_kb < osm_base_kb + OSM_REBUILD_KB) return;
    osm_log("acpi: OS mode: the namespace has %u KB (built with %u): built again", st.arena_kb, osm_base_kb);
    aml_close(osm_a);
    osm_a = 0;
    osm_rebuilds++;
    if (osm_build()) { osm_state = -1; return; }
    osm_nadp = osm_find_hid(osm_a->root, "ACPI0003", osm_adp, 0, 4, 0);
    for (int k = 0; k < osm_nadp; k++) { osm_psr_last[k] = -2; osm_psr(k); }
}

/* the task of a round: the queued events, one by one */
static void osm_qtask(void *arg)
{
    (void)arg;
    for (int i = 0; i < OSM_QROUND && osm_state == 2; i++) {
        if (!(osm_in8(osm_ec_cmd) & EC_SCI_EVT)) break;
        uint8_t q = 0;
        if (osm_ec_txn(EC_QR, 0, &q)) {
            osm_ec_row++;
            if (osm_ec_err == 1 || !(osm_ec_err % 1000)) osm_log("acpi: OS mode: the controller did not answer a query (%u times)", osm_ec_err);
            break;
        }
        osm_ec_row = 0;
        if (!q) break;
        osm_query(q);
    }
    if (osm_state == 2) osm_trim();
    osm_running = 0;
}

/* ------------------------------------------------------------ the start */
static void osm_acpi_mode(void)
{
    uint16_t cnt = 0, smi = 0;
    uint8_t en = 0;
    if (osm_fadt(&cnt, &smi, &en)) { osm_log("acpi: OS mode: no FADT: ACPI mode not changed"); return; }
    uint16_t before = osm_in16(cnt);
    if (before & 1) { osm_log("acpi: OS mode: ACPI mode already on (PM1a control %04x at %x)", before, cnt); return; }
    if (!smi || !en) { osm_log("acpi: OS mode: ACPI mode off and no SMI_CMD/ACPI_ENABLE in the FADT (PM1a control %04x)", before); return; }
    uint64_t t0 = osm_now();
    osm_out8(smi, en);
    int t = 0;
    while (t < 3000 && !(osm_in16(cnt) & 1)) { osm_sleep(1); t++; }
    uint16_t after = osm_in16(cnt);
    osm_log("acpi: OS mode: ACPI mode %s: ACPI_ENABLE %02x to SMI_CMD %x; PM1a control %04x -> %04x at %x (%u ms)",
            after & 1 ? "ON" : "NOT on (SCI_EN stayed 0 for 3 s)", en, smi, before, after, cnt, (unsigned)(osm_now() - t0));
}

static void osm_try_done(void *arg);
static void osm_start(void *arg)
{
    int again = arg != 0;                    /* a new version of acpi.ko builds its namespace again: no ACPI_ENABLE */
    if (!again) { osm_acpi_mode(); osm_button(); }
    if (osm_build()) { osm_state = -1; osm_running = 0; return; }
    osm_nadp = osm_find_hid(osm_a->root, "ACPI0003", osm_adp, 0, 4, 0);
    if (!osm_nadp) osm_log("acpi: OS mode: no AC adapter (ACPI0003) in the tables: no _PSR");
    for (int k = 0; k < osm_nadp; k++) { osm_psr_last[k] = -2; osm_psr(k); }
    osm_pending();
    osm_state = osm_ecdev ? 2 : -1;
    osm_running = 0;
    if (osm_ecdev) osm_log("acpi: OS mode: on; the controller's events are read every %d ms", OSM_POLL_MS);
    if (!again && osm_state == 2) osm_ok_at = osm_now() + 120000;     /* osm_poll: the try's "ok" then */
}

/* the switch: acpi.osmode on the command line, else `osmode N` in /etc/devios/acpi.conf */
static int osm_wanted(void)
{
    const char *c = kcmdline_get("acpi.osmode");
    if (c && *c) return *c == '1';
    char *d = 0;
    size_t n = 0;
    int on = 0;
    if (vfs_read_all("/etc/devios/acpi.conf", (void **)&d, &n, 4096) || !d) return 0;
    for (size_t i = 0; i < n; ) {
        size_t e = i;
        while (e < n && d[e] != '\n') e++;
        size_t k = i;
        while (k < e && (d[k] == ' ' || d[k] == '\t')) k++;
        if (e - k >= 6 && !memcmp(d + k, "osmode", 6)) {
            k += 6;
            while (k < e && (d[k] == ' ' || d[k] == '\t' || d[k] == '=')) k++;
            if (k < e) on = d[k] == '1';
        }
        i = e + 1;
    }
    kmfree(d);
    return on;
}

/* the main loop's look at the controller's status: a task when it has events */
static int osm_poll(void *arg)
{
    (void)arg;
    if (osm_state != 2 || osm_running) return 0;
    uint64_t now = osm_now();
    if (osm_ok_at && now >= osm_ok_at) {                 /* 2 minutes up: the try is good (a task: the file may wait for the disk) */
        osm_ok_at = 0;
        osm_spawn("acpi-osmode-ok", osm_try_done, 0);
    }
    if (now < osm_next) return 0;
    osm_next = now + (osm_ec_row > 10 ? 5000 : OSM_POLL_MS);   /* a controller that stopped answering: every 5 s */
    if (!(osm_in8(osm_ec_cmd) & EC_SCI_EVT)) return 0;
    osm_running = 1;
    if (osm_spawn("acpi-ec", osm_qtask, 0) < 0) osm_running = 0;
    return 0;
}

/* ------------------------------------------------------------ the machine's side in acpi.ko */
#ifndef OSM_HOSTTEST
static int osm_tables(const uint8_t **list, uint32_t *lens, int cap)
{
    const volatile uint8_t *facp = find_table("FACP");
    return facp ? s5_tables(facp, list, lens, cap) : 0;
}

/* PM1a control, SMI_CMD and ACPI_ENABLE (0 for SMI_CMD on a hardware-reduced machine): 0, or -1 (no FADT) */
static int osm_fadt(uint16_t *cnt, uint16_t *smi, uint8_t *en)
{
    const volatile uint8_t *f = find_table("FACP");
    if (!f || rd32(f + 4) < 116) return -1;
    uint32_t c = rd32(f + 64), s = rd32(f + 48);
    if (!c || c > 0xFFFF) return -1;
    *cnt = (uint16_t)c;
    *smi = s <= 0xFFFF && !(rd32(f + 112) & (1u << 20)) ? (uint16_t)s : 0;     /* flags bit 20: HW_REDUCED_ACPI */
    *en = f[52];
    return 0;
}

/* the ECDT (the controller before the namespace, both registers in SystemIO): 0, or -1 (none, or its device is not named) */
static int osm_ecdt(uint16_t *data, uint16_t *cmd, int *gpe, struct aml_node **dev)
{
    const volatile uint8_t *t = find_table("ECDT");
    if (!t) return -1;
    uint32_t len = rd32(t + 4);
    if (len < 66 || len > 4096 || t[36] != 1 || t[48] != 1) return -1;
    uint64_t c = rd64(t + 40), d = rd64(t + 52);
    if (!c || !d || c > 0xFFFF || d > 0xFFFF) return -1;
    char id[64];
    uint32_t k = 0;
    while (65 + k < len && k < sizeof id - 1 && t[65 + k]) { id[k] = (char)t[65 + k]; k++; }
    id[k] = 0;
    *dev = k ? aml_find(osm_a, 0, id) : 0;
    if (!*dev) return -1;
    *data = (uint16_t)d;
    *cmd = (uint16_t)c;
    *gpe = t[64];
    return 0;
}

static int osm_spawn(const char *name, void (*fn)(void *), void *arg) { return mod_task_spawn(ac_self, name, fn, arg, 0); }

/* The power button in ACPI mode.  The ASUS laptops' FADT names a control-method button (flags bit 4), which their firmware
 * signals through a GPIO event (_AEI, _EVT 0: Notify(PWRB, 0x80)) that DeviOS does not take; in ACPI mode the button no
 * longer goes to the firmware's SMI handler either.  The chipset still sets PWRBTN_STS in PM1's status, so power.c's
 * poller watches that bit here as on a machine with a fixed button: a press is the safe shutdown (power_request), holding it
 * 4 s still switches off in the hardware.  The enable bit is not touched (the SCI stays masked). */
static void osm_button(void)
{
    const volatile uint8_t *f = find_table("FACP");
    if (pm1_sts || !f || rd32(f + 4) < 116) return;
    uint32_t evt = rd32(f + 56), flags = rd32(f + 112);
    if (!evt || evt > 0xFFFF || f[88] < 4 || !(flags & (1u << 4))) return;
    uint16_t sts = (uint16_t)evt;
    if (!(inw((uint16_t)rd32(f + 64)) & 1)) return;      /* only in ACPI mode */
    outw(sts, 0x100);
    if (inw(sts) & 0x100) { osm_log("acpi: OS mode: the power button's status bit will not clear: no button"); return; }
    pm1_sts = sts;
    osm_log("acpi: OS mode: power button through PM1's status at port %x (the FADT names a control-method button: its GPIO event is not taken)", (unsigned)sts);
}

/* One try (a machine that is reached only over the network must come back by itself): before the OS mode starts,
 * OSM_TRY says "trying"; 2 minutes after it runs, "ok".  A start that finds "trying" while the last shutdown was not a clean
 * one (power.c's record: a hang, a panic, a forced restart within those 2 minutes) leaves the OS mode off and writes
 * "failed", and it stays off at every start until the file is removed.  Called before power_last_shutdown reads the record. */
#define OSM_TRY "/var/lib/devios/acpi-osmode.try"
static int osm_try_ok(void)
{
    char *t = 0, *r = 0;
    size_t n = 0, m = 0;
    int trying = 0, failed = 0, clean = 0;
    if (!vfs_read_all(OSM_TRY, (void **)&t, &n, 256) && t) {
        trying = n >= 6 && !memcmp(t, "trying", 6);
        failed = n >= 6 && !memcmp(t, "failed", 6);
    }
    if (t) kmfree(t);
    if (!vfs_read_all(SD_RECORD, (void **)&r, &m, 256) && r) clean = m >= 6 && !memcmp(r, "clean ", 6);
    if (r) kmfree(r);
    if (failed || (trying && !clean)) {
        if (trying) sd_write_file(OSM_TRY, "failed\n", 7);
        klog(KLOG_WARN, "acpi: OS mode switched on, but %s: it stays off (rm %s tries it again at the next start)",
             failed ? "a start with it did not get through before" : "the last start with it did not get through 2 minutes", OSM_TRY);
        return 0;
    }
    sd_write_file(OSM_TRY, "trying\n", 7);
    vfs_sync();
    return 1;
}
static void osm_try_done(void *arg)
{
    (void)arg;
    if (osm_state == 2 && !sd_write_file(OSM_TRY, "ok\n", 3)) osm_log("acpi: OS mode: 2 minutes up with it: kept for the next starts");
}

/* from ac_init: how is mod_live_reason (0 a fresh start, 1 a new version with the running one's data, 2 after a crash) */
static void osm_init(int how)
{
    if (!how) {
        osm_on = osm_wanted();
        if (!osm_on) return;
        if (!osm_try_ok()) { osm_on = 0; return; }
        const char *c = kcmdline_get("acpi.osmode");
        osm_log("acpi: OS mode switched on (%s): ACPI mode, the controller's _REG and events, _PSR", c && *c ? "acpi.osmode on the command line" : "/etc/devios/acpi.conf");
        osm_state = 1;
        osm_running = 1;
        if (osm_spawn("acpi-osmode", osm_start, 0) < 0) { osm_state = -1; osm_running = 0; }
        return;
    }
    if (how == 2) kspin_unlock(&osm_ec_lk);              /* a crash inside a transaction left it held */
    if (!osm_on || osm_state < 0) return;
    if (how == 2) {                                       /* acpi.ko crashed, perhaps in the firmware's AML: the button and the */
        osm_state = -1;                                   /* power-off matter more; the controller's events wait for a start */
        osm_running = 0;
        klog(KLOG_WARN, "acpi: OS mode: acpi.ko crashed while it ran: the OS mode stops until the next start (ACPI mode stays on, the controller's events are not read)");
        return;
    }
    if (how == 1 && osm_state == 1) return;               /* the last version's start is still running: it ends by itself */
    if (how == 1 && osm_a && osm_layout == OSM_LAYOUT) {  /* the same form: this version's functions, the namespace kept */
        struct aml_io io = { 0, osm_rd, osm_wr, osm_stall, osm_alloc, osm_release };
        osm_a->io = io;
        aml_set_notify(osm_a, osm_notify);
        return;
    }
    if (osm_a) osm_log("acpi: OS mode: the namespace of the version before is left (another form): built again");
    osm_a = 0;
    osm_state = 1;
    osm_running = 1;
    if (osm_spawn("acpi-osmode", osm_start, (void *)1) < 0) { osm_state = -1; osm_running = 0; }
}
#endif
