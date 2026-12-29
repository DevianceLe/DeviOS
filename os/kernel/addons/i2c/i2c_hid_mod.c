/* i2c_hid_mod.c -- THE MODULE i2c-hid (i2c-hid.ko, package mod-i2c-hid):  docs/i2c-touchpad.md.
 * Written from Microsoft's "HID over I2C Protocol Specification" 1.0 and the HID specifications: no code borrowed.
 * One translation unit:
 *   ../power/aml.c  acpi.ko's AML interpreter, compiled in (its own namespace, read once at the start, then freed)
 *   acpi_res.c      what is asked of the tables: devices, _CRS, _DSM, _STA, _INI, _PS0
 *   hid_tp.c        the touchpad's report descriptor and gestures
 *   this file       finding the devices, HID over I2C, the poller, /proc/i2c-hid
 * It uses i2c-dw (the controller) and gpio-amd (the interrupt pin's level): its mod_info.depends.
 *
 * WHEN IT LOADS: its PCI table names AMD's SMBus controller (class 0C/05, vendor 1022: in every AMD FCH, which also
 * holds the I2C controllers and the GPIO block), so the autoload loads it on every AMD computer.  probe reads the
 * ACPI tables; with no HID-over-I2C device on an AMD I2C controller it binds nothing and the loader unloads it.
 *
 * FINDING A DEVICE (probe): every device whose _HID or _CID is PNP0C50 or ACPI0C50; the
 * controller's path, the address, the speed; GpioInt: the pin, level or edge, active low or high), _DSM(3CDFF6F7-
 * 4267-4555-AD05-B30A3D8938DE, 1, 1): the HID descriptor's register.  Its controller's _HID must be AMD's
 * (AMDI0010, AMDI0019, AMDI0510, AMD0010); its Memory32Fixed is the register window, clocked at 150 MHz; SSCN/FMCN
 * give the SCL counts when the firmware has them.  The GPIO controller (AMDI0030, AMDI0031, AMD0030) likewise.  A
 * controller that does not answer (powered off: its type register reads wrong) gets its _PS0, after aml_check found
 * nothing in it DeviOS cannot run, and is asked once more.  Every evaluation but _PS0 runs in probe mode: nothing
 * written, no port read, no device memory read.
 *
 * HID OVER I2C (the poller, ih_poll; one step at a time, nothing waits on the main loop longer than one transfer):
 * the HID descriptor (30 bytes at its register), SET_POWER(ON), RESET, the reset's answer (an input report of length
 * 0, when the interrupt comes; at most 1 s), the report descriptor, then for a touchpad Input Mode 3 (fingers) and
 * Surface/Button Switch on (SET_REPORT, feature).  Then: while the interrupt pin is asserted, an input report is read
 * (a plain read of wMaxInputLength bytes; its first two bytes are its length) and goes to hid_tp.c.  A device that
 * does not answer is tried again after 2 s, three times.  The pin is polled at every round of the main loop (at least
 * 1000 times a second): DeviOS has no interrupt for it.
 *
 * Nothing a report carries is logged.  /proc/i2c-hid: each device, its state, its counters.
 * `modreload i2c-hid` is cold: the devices are found and set up again (a reset each). */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "pci.h"
#include "input.h"
#include "vga.h"
#include "ptext.h"
#include "addons/i2c/i2c.h"
#include "../power/aml.c"
#include "acpi_res.c"
#include "hid_tp.c"

#define IH_MAX        4
#define IH_CLK_KHZ    150000          /* AMD's FCH I2C controllers */
#define IH_IN_MAX     256

static const char *const ih_ids[] = { "PNP0C50", "ACPI0C50", 0 };
static const char *const ih_amd_i2c[] = { "AMDI0010", "AMDI0019", "AMDI0510", "AMD0010", 0 };
static const char *const ih_amd_gpio[] = { "AMDI0030", "AMDI0031", "AMD0030", 0 };
static const uint8_t ih_dsm_uuid[16] = { 0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45,
                                         0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE };

enum { S_START, S_POWER, S_RESET, S_RUN, S_WAIT, S_DEAD };
static const char *const ih_state_name[] = { "starting", "powering on", "resetting", "running", "waiting to try again",
                                             "given up" };

struct ih_dev {
    char path[48], hid[16];
    uint16_t addr;
    uint32_t speed;
    uint16_t desc_reg;
    char bus_path[AR_SRC_MAX], gpio_path[AR_SRC_MAX];
    struct i2c_bus *bus;
    struct gpio_amd *gpio;
    int pin, active_low, edge;
    /* the HID descriptor */
    uint16_t rd_len, rd_reg, in_reg, in_max, cmd_reg, data_reg, vid, pid, ver;
    /* the state */
    int state, tries;
    uint64_t t;
    uint8_t in[IH_IN_MAX + 2];
    struct tp_desc td;
    struct tp_state ts;
    int ptp;                        /* Input Mode 3 was set: reports are fingers */
    uint32_t reports, empty, bad, errors;
    int stuck;                      /* reads in a row with nothing in them while the pin says there is */
    int last_err;
};

static struct ih_dev ih[IH_MAX];
static int ih_n;
static struct module *ih_self;
static int ih_speed_pct = 100;
static const struct pci_dev *ih_bound;

/* ------------------------------------------------------------------ finding the devices */
struct ih_bus { char path[AR_SRC_MAX]; struct i2c_bus *b; };
static struct ih_bus ih_buses[IH_MAX];
static struct gpio_amd *ih_gpio_blk;
static char ih_gpio_path[AR_SRC_MAX];

struct ih_find { struct aml *a; int seen; };

/* SSCN / FMCN under the controller: Package { HCNT, LCNT, SDA hold } */
static void ih_timing(struct aml *a, struct aml_node *ctl, uint32_t speed, struct i2c_timing *t)
{
    memset(t, 0, sizeof *t);
    const char *name = speed <= 100000 ? "SSCN" : speed <= 400000 ? "FMCN" : "FPCN";
    struct aml_node *n = child_of(ctl, seg32((const uint8_t *)name));
    if (!n) return;
    const uint8_t *spc = a->pc, *slim = a->lim;
    reset_run(a);
    struct av res, v;
    if (n->type == NT_METHOD) call(a, n, 0, 0, &res);
    else if (n->type == NT_NAME) res = n->val;
    else return;
    a->pc = spc;
    a->lim = slim;
    if (a->err) { a->err = 0; return; }
    deref(a, &res, &v);
    if (v.t != AV_PKG || !v.o || v.o->len < 2) return;
    uint64_t h = to_int(a, &v.o->e[0]), l = to_int(a, &v.o->e[1]), s = v.o->len > 2 ? to_int(a, &v.o->e[2]) : 0;
    a->err = 0;
    if (h >= 6 && h < 0x10000 && l >= 8 && l < 0x10000) { t->hcnt = (uint16_t)h; t->lcnt = (uint16_t)l; }
    if (s < 0x10000) t->sda_hold = (uint16_t)s;
}

/* the controller at path: its register window, after its _PS0 if it does not answer */
static struct i2c_bus *ih_bus_for(struct aml *a, struct ar_io *io, const char *path, uint32_t speed, const char **why)
{
    for (int i = 0; i < IH_MAX; i++)
        if (ih_buses[i].b && !strcmp(ih_buses[i].path, path)) {
            if (speed < 400000) i2c_dw_speed(ih_buses[i].b, speed);
            return ih_buses[i].b;
        }
    struct aml_node *ctl = find_text(a, 0, path);
    char hid[16];
    if (!ctl) { *why = "its I2C controller is not in the tables"; return 0; }
    if (!ar_has_id(a, ctl, ih_amd_i2c, hid, sizeof hid)) { *why = "its I2C controller is not AMD's (not supported yet)"; return 0; }
    struct ar_val v;
    struct ar_res r;
    if (ar_child(a, ctl, "_CRS", &v) <= 0 || v.t != AR_BUF || !ar_crs(v.b, v.len, &r) || !r.mem) {
        *why = "its I2C controller's _CRS has no register window";
        return 0;
    }
    struct i2c_timing t;
    ih_timing(a, ctl, speed, &t);
    char name[16];
    seg_text(ctl->name, name);
    name[4] = 0;
    struct i2c_bus *b = i2c_dw_open(r.mem, r.mem_len ? r.mem_len : 0x1000, IH_CLK_KHZ, speed, &t, name, why);
    if (!b && child_of(ctl, seg32((const uint8_t *)"_PS0"))) {
        int ck = aml_check(a, ctl, "_PS0");
        if (ck <= 0) {
            klog(KLOG_WARN, "i2c-hid: %s does not answer (%s); its _PS0 cannot be run here: %s", name, *why, aml_why(a));
            return 0;
        }
        io->probe = 0;
        aml_set_probe(a, 0);
        struct ar_val ret;
        int rc = ar_eval(a, ctl, "_PS0", 0, 0, &ret);
        aml_set_probe(a, 1);
        io->probe = 1;
        klog(KLOG_INFO, "i2c-hid: %s did not answer (%s): its _PS0 %s", name, *why, rc > 0 ? "ran" : aml_why(a));
        delay_us(1000);
        b = i2c_dw_open(r.mem, r.mem_len ? r.mem_len : 0x1000, IH_CLK_KHZ, speed, &t, name, why);
    }
    if (!b) return 0;
    for (int i = 0; i < IH_MAX; i++)
        if (!ih_buses[i].b) { strlcpy(ih_buses[i].path, path, sizeof ih_buses[i].path); ih_buses[i].b = b; break; }
    return b;
}

static struct gpio_amd *ih_gpio_for(struct aml *a, const char *path, const char **why)
{
    if (ih_gpio_blk) {
        if (!strcmp(ih_gpio_path, path)) return ih_gpio_blk;
        *why = "a second GPIO controller (not supported yet)";
        return 0;
    }
    struct aml_node *g = find_text(a, 0, path);
    char hid[16];
    if (!g) { *why = "its GPIO controller is not in the tables"; return 0; }
    if (!ar_has_id(a, g, ih_amd_gpio, hid, sizeof hid)) { *why = "its GPIO controller is not AMD's (not supported yet)"; return 0; }
    struct ar_val v;
    struct ar_res r;
    if (ar_child(a, g, "_CRS", &v) <= 0 || v.t != AR_BUF || !ar_crs(v.b, v.len, &r) || !r.mem) {
        *why = "its GPIO controller's _CRS has no register window";
        return 0;
    }
    ih_gpio_blk = gpio_amd_open(r.mem, r.mem_len ? r.mem_len : 0x400, why);
    if (ih_gpio_blk) strlcpy(ih_gpio_path, path, sizeof ih_gpio_path);
    return ih_gpio_blk;
}

static struct ar_io *ih_io;

static void ih_found(struct aml *a, struct aml_node *dev, void *ctx)
{
    struct ih_find *f = ctx;
    char hid[16], path[48];
    if (!ar_has_id(a, dev, ih_ids, hid, sizeof hid)) return;
    f->seen++;
    aml_path(dev, path, sizeof path);
    if (child_of(dev, seg32((const uint8_t *)"_INI"))) {            /* picks the model's _HID and address */
        struct ar_val r;
        if (aml_check(a, dev, "_INI") > 0) {
            if (ar_eval(a, dev, "_INI", 0, 0, &r) < 0) klog(KLOG_WARN, "i2c-hid: %s: its _INI stopped: %s", path, aml_why(a));
        } else klog(KLOG_WARN, "i2c-hid: %s: its _INI is not run: %s", path, aml_why(a));
        ar_has_id(a, dev, ih_ids, hid, sizeof hid);
    }
    struct ar_val v;
    int rc = ar_child(a, dev, "_STA", &v);
    if (rc > 0 && v.t == AR_INT && !(v.i & 1)) { klog(KLOG_INFO, "i2c-hid: %s (%s) is not present (_STA %llx)", path, hid, (unsigned long long)v.i); return; }
    if (rc < 0) klog(KLOG_WARN, "i2c-hid: %s: _STA stopped (%s): taken as present", path, aml_why(a));
    struct ar_res r;
    if (ar_child(a, dev, "_CRS", &v) <= 0 || v.t != AR_BUF || !ar_crs(v.b, v.len, &r) || !r.i2c) {
        klog(KLOG_WARN, "i2c-hid: %s (%s): its _CRS has no I2C bus (%s)", path, hid, aml_why(a));
        return;
    }
    struct ar_arg args[4] = { { AR_BUF, 0, ih_dsm_uuid, 16 }, { AR_INT, 1, 0, 0 }, { AR_INT, 1, 0, 0 }, { AR_PKG, 0, 0, 0 } };
    rc = ar_eval(a, dev, "_DSM", 4, args, &v);
    uint64_t reg = v.t == AR_INT ? v.i : v.t == AR_BUF && v.len ? v.b[0] | (v.len > 1 ? v.b[1] << 8 : 0) : 0;
    if (rc <= 0 || v.t == AR_PKG || reg > 0xFFFF) {
        klog(KLOG_WARN, "i2c-hid: %s (%s): its _DSM gives no HID descriptor register (%s)", path, hid, rc < 0 ? aml_why(a) : "none");
        return;
    }
    if (r.i2c_10bit) { klog(KLOG_WARN, "i2c-hid: %s (%s): a 10-bit I2C address (not supported)", path, hid); return; }
    if (ih_n >= IH_MAX) return;
    struct ih_dev *h = &ih[ih_n];
    memset(h, 0, sizeof *h);
    strlcpy(h->path, path, sizeof h->path);
    strlcpy(h->hid, hid[0] ? hid : "PNP0C50", sizeof h->hid);
    h->addr = r.i2c_addr;
    h->speed = r.i2c_speed ? r.i2c_speed : 100000;
    h->desc_reg = (uint16_t)reg;
    strlcpy(h->bus_path, r.i2c_src, sizeof h->bus_path);
    const char *why = "";
    h->bus = ih_bus_for(a, ih_io, r.i2c_src, h->speed, &why);
    if (!h->bus) { klog(KLOG_WARN, "i2c-hid: %s (%s) on %s: %s", path, hid, r.i2c_src, why); return; }
    if (!r.gpio) { klog(KLOG_WARN, "i2c-hid: %s (%s): no GpioInt in its _CRS (an interrupt line only: not supported yet)", path, hid); return; }
    strlcpy(h->gpio_path, r.gpio_src, sizeof h->gpio_path);
    h->gpio = ih_gpio_for(a, r.gpio_src, &why);
    if (!h->gpio) { klog(KLOG_WARN, "i2c-hid: %s (%s): GPIO %s: %s", path, hid, r.gpio_src, why); return; }
    h->pin = r.gpio_pin;
    h->edge = r.gpio_flags & 1;
    h->active_low = ((r.gpio_flags >> 1) & 3) != 0;          /* low, or both: a level poll sees "low" as the report */
    if (gpio_amd_level(h->gpio, h->pin) < 0) { klog(KLOG_WARN, "i2c-hid: %s: GPIO pin %d is outside %s", path, h->pin, r.gpio_src); return; }
    klog(KLOG_INFO, "i2c-hid: %s (%s) at %02x on %s, %u kHz, HID descriptor at register %04x; interrupt: GPIO pin %d, "
         "%s, active %s (its register %08x)", path, h->hid, h->addr, r.i2c_src, h->speed / 1000, h->desc_reg, h->pin,
         h->edge ? "edge" : "level", h->active_low ? "low" : "high", gpio_amd_reg(h->gpio, h->pin));
    h->state = S_START;
    h->t = clock_ms();
    ih_n++;
}

/* reads the tables: the devices into ih[] */
static int ih_discover(void)
{
    const uint8_t *list[40];
    uint32_t lens[40];
    int nt = ar_tables(list, lens, 40);
    if (!nt) { klog(KLOG_INFO, "i2c-hid: no ACPI tables"); return 0; }
    static struct ar_io io;
    memset(&io, 0, sizeof io);
    io.probe = 1;
    io.mmio_lo = ar_mmio_lo();
    ih_io = &io;
    struct aml_io aio = { &io, ar_rd, ar_wr, ar_stall, ar_alloc, ar_release };
    struct aml *a = aml_open(&aio);
    if (!a) return 0;
    aml_set_probe(a, 1);
    for (int i = 0; i < nt; i++) aml_load(a, list[i], lens[i]);
    struct ih_find f = { a, 0 };
    uint64_t t0 = clock_ms();
    ar_walk(a, a->root, 0, ih_found, &f);
    struct aml_stats st;
    aml_stats(a, &st);
    if (f.seen || ih_n)
        klog(KLOG_INFO, "i2c-hid: %d tables, %u objects, %u KB, %u ms: %d HID-over-I2C device%s in them, %d to drive",
             nt, st.nodes, st.arena_kb, (unsigned)(clock_ms() - t0), f.seen, f.seen == 1 ? "" : "s", ih_n);
    aml_close(a);
    ih_io = 0;
    return ih_n;
}

/* ------------------------------------------------------------------ HID over I2C */
static int ih_rd_reg(struct ih_dev *h, uint16_t reg, uint8_t *buf, int len)
{
    uint8_t w[2] = { (uint8_t)reg, (uint8_t)(reg >> 8) };
    return i2c_dw_xfer(h->bus, h->addr, w, 2, buf, len, 100);
}

/* a command: SET_POWER (opcode 8, arg the power state), RESET (opcode 1) */
static int ih_cmd(struct ih_dev *h, int opcode, int arg)
{
    uint8_t w[4] = { (uint8_t)h->cmd_reg, (uint8_t)(h->cmd_reg >> 8), (uint8_t)arg, (uint8_t)opcode };
    return i2c_dw_xfer(h->bus, h->addr, w, 4, 0, 0, 50);
}

/* SET_REPORT of a feature report: data are its bytes after the ID */
static int ih_set_feature(struct ih_dev *h, int rid, const uint8_t *data, int len)
{
    uint8_t b[80];
    int k = 0;
    if (len < 0 || len > 64) return -EINVAL;
    b[k++] = (uint8_t)h->cmd_reg; b[k++] = (uint8_t)(h->cmd_reg >> 8);
    if (rid < 15) { b[k++] = (uint8_t)(0x30 | rid); b[k++] = 0x03; }
    else { b[k++] = 0x3F; b[k++] = 0x03; b[k++] = (uint8_t)rid; }
    b[k++] = (uint8_t)h->data_reg; b[k++] = (uint8_t)(h->data_reg >> 8);
    int total = 2 + len + (rid ? 1 : 0);
    b[k++] = (uint8_t)total; b[k++] = (uint8_t)(total >> 8);
    if (rid) b[k++] = (uint8_t)rid;
    memcpy(b + k, data, (size_t)len);
    k += len;
    return i2c_dw_xfer(h->bus, h->addr, b, k, 0, 0, 50);
}

static void put_field(uint8_t *b, int len, const struct tp_field *f, uint32_t v)
{
    for (int i = 0; i < f->size && i < 32; i++) {
        int bit = f->bit + i;
        if (bit / 8 >= len) return;
        if (v >> i & 1) b[bit / 8] |= (uint8_t)(1 << (bit & 7));
        else b[bit / 8] &= (uint8_t)~(1 << (bit & 7));
    }
}

static int ih_asserted(struct ih_dev *h)
{
    int l = gpio_amd_level(h->gpio, h->pin);
    return l >= 0 && (h->active_low ? l == 0 : l == 1);
}

static void ih_fail(struct ih_dev *h, const char *what, int err)
{
    if (h->ts.buttons) { h->ts.buttons = 0; tp_push(&h->ts, 0, 0, 0, 0); }    /* nothing stays held */
    h->ts.tap_hold = h->ts.dragging = 0;
    h->last_err = err;
    h->errors++;
    if (++h->tries >= 3) {
        h->state = S_DEAD;
        klog(KLOG_WARN, "i2c-hid: %s: %s: %s; given up after 3 tries", h->path, what, kstrerror(err));
        return;
    }
    klog(KLOG_WARN, "i2c-hid: %s: %s: %s; again in 2 s", h->path, what, kstrerror(err));
    h->state = S_WAIT;
    h->t = clock_ms();
}

/* the report descriptor, parsed; Input Mode and the switches */
static void ih_setup(struct ih_dev *h)
{
    uint8_t *rd = kmalloc(h->rd_len);
    if (!rd) { ih_fail(h, "no memory for its report descriptor", -ENOMEM); return; }
    int r = ih_rd_reg(h, h->rd_reg, rd, h->rd_len);
    if (r) { kmfree(rd); ih_fail(h, "reading its report descriptor", r); return; }
    int ok = tp_parse(&h->td, rd, h->rd_len);
    kmfree(rd);
    if (!ok) {
        klog(KLOG_WARN, "i2c-hid: %s: %04x:%04x has neither a touchpad nor a mouse in its report descriptor (%u bytes): "
             "not driven", h->path, h->vid, h->pid, h->rd_len);
        h->state = S_DEAD;
        return;
    }
    h->ptp = 0;
    if (h->td.ptp_rid >= 0 && h->td.mode_rid >= 0 && h->td.mode_len > 0 && h->td.mode_len <= 64) {
        uint8_t b[64];
        memset(b, 0, sizeof b);
        put_field(b, h->td.mode_len, &h->td.mode, 3);
        if (h->td.sel_rid == h->td.mode_rid) {
            put_field(b, h->td.mode_len, &h->td.surface, 1);
            put_field(b, h->td.mode_len, &h->td.button, 1);
        }
        r = ih_set_feature(h, h->td.mode_rid, b, h->td.mode_len);
        if (!r && h->td.sel_rid >= 0 && h->td.sel_rid != h->td.mode_rid && h->td.sel_len > 0 && h->td.sel_len <= 64) {
            memset(b, 0, sizeof b);
            put_field(b, h->td.sel_len, &h->td.surface, 1);
            put_field(b, h->td.sel_len, &h->td.button, 1);
            if (ih_set_feature(h, h->td.sel_rid, b, h->td.sel_len))
                klog(KLOG_WARN, "i2c-hid: %s: the surface and button switches were not taken", h->path);
        }
        if (!r) h->ptp = 1;
        else klog(KLOG_WARN, "i2c-hid: %s: Input Mode 3 was not taken (%s): its mouse emulation instead", h->path, kstrerror(r));
    }
    if (!h->ptp && h->td.mouse_rid < 0) {
        klog(KLOG_WARN, "i2c-hid: %s: a touchpad that will not report fingers and has no mouse report: not driven", h->path);
        h->state = S_DEAD;
        return;
    }
    tp_init(&h->ts, &h->td, ih_speed_pct);
    if (h->ptp)
        klog(KLOG_INFO, "i2c-hid: %s: %04x:%04x version %04x, precision touchpad (%d fingers, %d.%d units/mm, %s); reports "
             "up to %u bytes", h->path, h->vid, h->pid, h->ver, h->td.nslots, h->td.x_upm / 256,
             (h->td.x_upm % 256) * 10 / 256, h->td.btn[0].size ? "a clickpad" : "buttons apart", h->in_max);
    else
        klog(KLOG_INFO, "i2c-hid: %s: %04x:%04x version %04x, touchpad as a mouse (its own emulation: no taps or scrolling "
             "of DeviOS's); reports up to %u bytes", h->path, h->vid, h->pid, h->ver, h->in_max);
    h->state = S_RUN;
    h->tries = 0;
}

/* one input report (the device's interrupt is asserted) */
static void ih_input(struct ih_dev *h, uint64_t now)
{
    int len = h->in_max;
    int r = i2c_dw_xfer(h->bus, h->addr, 0, 0, h->in, len, 50);
    if (r) {
        h->errors++;
        h->last_err = r;
        if (h->errors == 1 || h->errors % 1000 == 0) klog(KLOG_WARN, "i2c-hid: %s: reading a report: %s (%u so far)", h->path, kstrerror(r), h->errors);
        return;
    }
    int n = h->in[0] | h->in[1] << 8;
    if (n == 0 || n < 3 || n > len) {
        if (n) h->bad++;
        else h->empty++;                                      /* a reset's answer, or nothing */
        if (++h->stuck >= 200) {                              /* the pin stays asserted with nothing to read: reset it */
            h->stuck = 0;
            ih_fail(h, "its interrupt stays asserted with no report", -EIO);
        }
        return;
    }
    h->stuck = 0;
    const uint8_t *p = h->in + 2;
    n -= 2;
    h->reports++;
    int rid = 0;
    if (h->td.has_rid) { rid = p[0]; p++; n--; }
    if (h->ptp && rid == h->td.ptp_rid) tp_report(&h->ts, p, n, now);
    else if (rid == h->td.mouse_rid) tp_mouse(&h->ts, p, n);
}

static void ih_step(struct ih_dev *h, uint64_t now)
{
    int r;
    switch (h->state) {
    case S_START: {
        uint8_t d[30];
        r = ih_rd_reg(h, h->desc_reg, d, 30);
        if (r) { ih_fail(h, "reading its HID descriptor", r); return; }
        if ((d[0] | d[1] << 8) != 30 || (d[2] | d[3] << 8) != 0x0100) {
            klog(KLOG_WARN, "i2c-hid: %s: its HID descriptor says length %u, version %04x: not HID over I2C 1.0", h->path,
                 d[0] | d[1] << 8, d[2] | d[3] << 8);
            ih_fail(h, "its HID descriptor", -EPROTO);
            return;
        }
        h->rd_len = (uint16_t)(d[4] | d[5] << 8);
        h->rd_reg = (uint16_t)(d[6] | d[7] << 8);
        h->in_reg = (uint16_t)(d[8] | d[9] << 8);
        h->in_max = (uint16_t)(d[10] | d[11] << 8);
        h->cmd_reg = (uint16_t)(d[16] | d[17] << 8);
        h->data_reg = (uint16_t)(d[18] | d[19] << 8);
        h->vid = (uint16_t)(d[20] | d[21] << 8);
        h->pid = (uint16_t)(d[22] | d[23] << 8);
        h->ver = (uint16_t)(d[24] | d[25] << 8);
        if (!h->rd_len || h->rd_len > 4096 || h->in_max < 3 || !h->cmd_reg) {
            ih_fail(h, "its HID descriptor makes no sense", -EPROTO);
            return;
        }
        if (h->in_max > IH_IN_MAX) h->in_max = IH_IN_MAX;
        r = ih_cmd(h, 8, 0);                                     /* SET_POWER(ON) */
        if (r) { ih_fail(h, "SET_POWER(ON)", r); return; }
        h->state = S_POWER;
        h->t = now;
        return;
    }
    case S_POWER:
        if (now - h->t < 60) return;                            /* give it time to wake */
        r = ih_cmd(h, 1, 0);                                     /* RESET */
        if (r) { ih_fail(h, "RESET", r); return; }
        h->state = S_RESET;
        h->t = now;
        return;
    case S_RESET:
        if (ih_asserted(h)) {
            uint8_t b[2];
            i2c_dw_xfer(h->bus, h->addr, 0, 0, b, 2, 50);        /* the reset's answer: length 0 */
        } else if (now - h->t < 1000) return;
        else klog(KLOG_INFO, "i2c-hid: %s: no answer to RESET in 1 s (some devices give none): on", h->path);
        ih_setup(h);
        return;
    case S_RUN:
        for (int k = 0; k < 2 && h->state == S_RUN && ih_asserted(h); k++) ih_input(h, now);
        tp_tick(&h->ts, now);
        return;
    case S_WAIT:
        if (now - h->t >= 2000) { h->state = S_START; h->t = now; }
        return;
    default:
        return;
    }
}

static int ih_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    for (int i = 0; i < ih_n; i++) ih_step(&ih[i], now);
    return 0;
}

/* ------------------------------------------------------------------ /proc/i2c-hid */
static void ih_text(struct ptext *t)
{
    for (int i = 0; i < ih_n; i++) {
        struct ih_dev *h = &ih[i];
        struct i2c_dw_stats st;
        memset(&st, 0, sizeof st);
        if (h->bus) i2c_dw_stats(h->bus, &st);
        ptext_printf(t, "%s %s %s addr %02x pin %d state %s id %04x:%04x mode %s\n", h->path, h->hid, h->bus_path,
                     h->addr, h->pin, ih_state_name[h->state], h->vid, h->pid, h->ptp ? "fingers" : "mouse");
        ptext_printf(t, "%s reports %u empty %u bad %u errors %u last_error %d frames %u taps %u scrolls %u\n", h->path,
                     h->reports, h->empty, h->bad, h->errors, h->last_err, h->ts.frames, h->ts.taps, h->ts.scrolls);
        ptext_printf(t, "%s i2c transfers %u nacks %u timeouts %u aborts %u last_abort %x pin_now %d\n", h->path,
                     st.xfers, st.nacks, st.timeouts, st.aborts, st.last_abort, h->gpio ? gpio_amd_level(h->gpio, h->pin) : -1);
    }
}
static struct ptext_file ih_file = { "/proc/i2c-hid", ih_text, 0, 0, 0 };

/* ------------------------------------------------------------------ the module */
static int ih_probe(struct module *self, const struct pci_dev *d)
{
    if (ih_bound) return -ENODEV;
    ih_self = self;
    ih_speed_pct = (int)kcmdline_int("i2chid.speed", 100);
    if (!kcmdline_int("i2chid", 1)) return -ENODEV;            /* i2chid=0 on the command line: not driven */
    if (!ih_discover()) {
        for (int i = 0; i < IH_MAX; i++) if (ih_buses[i].b) { i2c_dw_close(ih_buses[i].b); ih_buses[i].b = 0; }
        if (ih_gpio_blk) { gpio_amd_close(ih_gpio_blk); ih_gpio_blk = 0; }
        return -ENODEV;
    }
    ih_bound = d;
    ptext_add(&ih_file, self);
    mod_poller_add(self, ih_poll, 0);
    return 0;
}

/* going away: the buttons it holds let go, the device to sleep (SET_POWER 1), the controllers closed */
static void ih_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    for (int i = 0; i < ih_n; i++) {
        struct ih_dev *h = &ih[i];
        if (h->ts.buttons) { h->ts.buttons = 0; tp_push(&h->ts, 0, 0, 0, 0); }
        if (h->state == S_RUN && h->bus) ih_cmd(h, 8, 1);
    }
    ih_n = 0;
    for (int i = 0; i < IH_MAX; i++) if (ih_buses[i].b) { i2c_dw_close(ih_buses[i].b); ih_buses[i].b = 0; }
    if (ih_gpio_blk) { gpio_amd_close(ih_gpio_blk); ih_gpio_blk = 0; }
    ih_bound = 0;
}

MOD_INFO_BEGIN("i2c-hid", "1.0", "Touchpads on I2C (HID over I2C; AMD's I2C and GPIO)")
    .depends = "i2c-dw gpio-amd",
    .npci = 1, .pci = { { 0x1022, MOD_ANY_ID, 0x0C, 0x05 } },
    .probe = ih_probe, .remove = ih_remove,
MOD_INFO_END
