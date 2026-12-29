/* i2c_dw.c -- THE MODULE i2c-dw (i2c-dw.ko, package mod-i2c-dw): Synopsys DesignWare I2C controllers as a bus master
 * (i2c.h). I2CA at 0xFEDC2000, the touchpad's bus; I2CD,
 * the speaker amplifiers).  Written from the controller's public register map (as in its databook and every driver
 * of it): no code borrowed.
 *
 * The registers used: IC_CON (master, speed, restart, slave off), IC_TAR (the target), IC_DATA_CMD (a byte to send;
 * bit 8 read, bit 9 STOP after it, bit 10 RESTART before it), the SCL counts of standard and fast mode, IC_SDA_HOLD,
 * IC_RAW_INTR_STAT (TX_ABRT, STOP_DET), IC_TX_ABRT_SOURCE, IC_STATUS (TX FIFO not full, RX FIFO not empty, master
 * busy), IC_ENABLE / IC_ENABLE_STATUS, IC_COMP_PARAM_1 (FIFO depths), IC_COMP_VERSION, IC_COMP_TYPE (0x44570140).
 *
 * POLLED: IC_INTR_MASK is 0, so the controller never raises its interrupt (I2CA's is IRQ 10 here, an 8259 line irq.c
 * may lend to a PCI card).  A transfer feeds commands while the TX FIFO has room and never has more reads in flight
 * than the RX FIFO holds; with its TX FIFO empty in the middle of a message the controller holds SCL low and waits, so
 * the bus is never driven faster than this code reads it.  The target address is set with the controller disabled.
 *
 * Timing: the I2C specification's minimum SCL high and low times plus a 300 ns fall time, in controller clocks (the
 * formula every DesignWare driver uses); ACPI's SSCN/FMCN counts win when i2c-hid finds them.  AMD's controllers run
 * at 150 MHz (what i2c-hid passes for AMDI0010).
 *
 * MOD_F_STAYS is not set: `modreload i2c-dw` works once i2c-hid is unloaded (it depends on this). */
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "pci.h"            /* mem_map_mmio */
#include "addons/i2c/i2c.h"

#define IC_CON            0x00
#define IC_TAR            0x04
#define IC_DATA_CMD       0x10
#define IC_SS_SCL_HCNT    0x14
#define IC_SS_SCL_LCNT    0x18
#define IC_FS_SCL_HCNT    0x1C
#define IC_FS_SCL_LCNT    0x20
#define IC_INTR_MASK      0x30
#define IC_RAW_INTR_STAT  0x34
#define IC_RX_TL          0x38
#define IC_TX_TL          0x3C
#define IC_CLR_INTR       0x40
#define IC_CLR_TX_ABRT    0x54
#define IC_CLR_STOP_DET   0x60
#define IC_ENABLE         0x6C
#define IC_STATUS         0x70
#define IC_SDA_HOLD       0x7C
#define IC_TX_ABRT_SOURCE 0x80
#define IC_ENABLE_STATUS  0x9C
#define IC_COMP_PARAM_1   0xF4
#define IC_COMP_VERSION   0xF8
#define IC_COMP_TYPE      0xFC

#define DW_TYPE           0x44570140u

#define CON_MASTER        0x01
#define CON_SPEED_STD     0x02
#define CON_SPEED_FAST    0x04
#define CON_RESTART_EN    0x20
#define CON_SLAVE_DISABLE 0x40
#define CON_RX_FULL_HOLD  0x200           /* hold the bus while the RX FIFO is full, where the controller has it */

#define CMD_READ          0x100
#define CMD_STOP          0x200
#define CMD_RESTART       0x400

#define INT_TX_ABRT       0x040
#define INT_STOP_DET      0x200

#define ST_TFNF           0x02
#define ST_RFNE           0x08
#define ST_MST_ACTIVITY   0x20

#define ABRT_7B_ADDR_NOACK 0x0001
#define ABRT_TXDATA_NOACK  0x0008
#define ABRT_ARB_LOST      0x1000

struct i2c_bus {
    volatile uint8_t *regs;
    uint32_t clk_khz, speed_hz;
    struct i2c_timing t;
    uint16_t tx_depth, rx_depth;
    uint32_t con;
    char name[16];
    struct i2c_dw_stats st;
};

/* the test on the PC gives a model of the registers instead */
#ifndef DW_RD
#define DW_RD(b, off)    (*(volatile uint32_t *)((b)->regs + (off)))
#define DW_WR(b, off, v) (*(volatile uint32_t *)((b)->regs + (off)) = (uint32_t)(v))
#endif

/* ------------------------------------------------------------------ timing */
/* cycles of a clk_khz clock in ns nanoseconds, rounded */
static uint32_t dw_cycles(uint32_t clk_khz, uint32_t ns)
{
    return (uint32_t)(((uint64_t)clk_khz * ns + 500000) / 1000000);
}

static void dw_timing_for(const struct i2c_bus *b, uint16_t *hcnt, uint16_t *lcnt)
{
    uint32_t thigh, tlow, tf = 300;
    if (b->speed_hz <= 100000) { thigh = 4000; tlow = 4700; }           /* standard mode (tHD;STA, tLOW) */
    else if (b->speed_hz <= 400000) { thigh = 600; tlow = 1300; }       /* fast mode */
    else { thigh = 260; tlow = 500; tf = 120; }                          /* fast mode plus */
    uint32_t h = dw_cycles(b->clk_khz, thigh + tf), l = dw_cycles(b->clk_khz, tlow + tf);
    *hcnt = (uint16_t)(h > 3 + 6 ? h - 3 : 6);
    *lcnt = (uint16_t)(l > 1 + 8 ? l - 1 : 8);
}

static int dw_disable(struct i2c_bus *b)
{
    DW_WR(b, IC_ENABLE, 0);
    for (int i = 0; i < 2500; i++) {                 /* the databook: a few SCL periods; give it 25 ms */
        if (!(DW_RD(b, IC_ENABLE_STATUS) & 1)) return 0;
        delay_us(10);
    }
    return -ETIMEDOUT;
}

static void dw_configure(struct i2c_bus *b)
{
    uint16_t hcnt = b->t.hcnt, lcnt = b->t.lcnt;
    if (!hcnt || !lcnt) dw_timing_for(b, &hcnt, &lcnt);
    dw_disable(b);
    int std = b->speed_hz <= 100000;
    b->con = CON_MASTER | (std ? CON_SPEED_STD : CON_SPEED_FAST) | CON_RESTART_EN | CON_SLAVE_DISABLE | CON_RX_FULL_HOLD;
    DW_WR(b, IC_CON, b->con);
    if (std) { DW_WR(b, IC_SS_SCL_HCNT, hcnt); DW_WR(b, IC_SS_SCL_LCNT, lcnt); }
    else { DW_WR(b, IC_FS_SCL_HCNT, hcnt); DW_WR(b, IC_FS_SCL_LCNT, lcnt); }
    uint32_t hold = DW_RD(b, IC_SDA_HOLD);
    if (b->t.sda_hold) hold = (hold & 0xFFFF0000u) | b->t.sda_hold;
    else if (!(hold & 0xFFFF)) hold |= dw_cycles(b->clk_khz, 300);          /* none set by the firmware: 300 ns */
    if (!(hold & 0x00FF0000u)) hold |= 1u << 16;                          /* receive hold at least one clock */
    DW_WR(b, IC_SDA_HOLD, hold);
    DW_WR(b, IC_TX_TL, 0);
    DW_WR(b, IC_RX_TL, 0);
    DW_WR(b, IC_INTR_MASK, 0);                       /* polled: never an interrupt */
    (void)DW_RD(b, IC_CLR_INTR);
    b->t.hcnt = hcnt;
    b->t.lcnt = lcnt;
}

static char dw_why[96];

struct i2c_bus *i2c_dw_open(uint64_t mmio, uint32_t len, uint32_t clk_khz, uint32_t speed_hz,
                            const struct i2c_timing *t, const char *name, const char **why)
{
    *why = "";
    if (!mmio || len < 0x100) { *why = "no register window"; return 0; }
    if (mmio + len > ((uint64_t)1 << 32) && mem_map_mmio(mmio, len)) { *why = "its registers cannot be mapped"; return 0; }
    struct i2c_bus *b = kzalloc(sizeof *b);
    if (!b) { *why = "no memory"; return 0; }
    b->regs = (volatile uint8_t *)(uintptr_t)mmio;
    uint32_t type = DW_RD(b, IC_COMP_TYPE);
    if (type != DW_TYPE) {
        ksnprintf(dw_why, sizeof dw_why, "its type register reads %08x, not DesignWare's I2C (powered off?)", type);
        *why = dw_why;
        kmfree(b);
        return 0;
    }
    b->clk_khz = clk_khz ? clk_khz : 150000;
    b->speed_hz = speed_hz >= 1000000 ? 1000000 : speed_hz > 100000 ? 400000 : 100000;
    if (t) b->t = *t;
    strlcpy(b->name, name ? name : "i2c", sizeof b->name);
    uint32_t p = DW_RD(b, IC_COMP_PARAM_1);
    b->tx_depth = (uint16_t)(p ? ((p >> 16) & 0xFF) + 1 : 16);
    b->rx_depth = (uint16_t)(p ? ((p >> 8) & 0xFF) + 1 : 16);
    if (b->tx_depth > 256) b->tx_depth = 256;
    if (b->rx_depth > 256) b->rx_depth = 256;
    dw_configure(b);
    uint32_t v = DW_RD(b, IC_COMP_VERSION);
    char ver[6] = { (char)(v >> 24), '.', (char)(v >> 16), (char)(v >> 8), (char)v, 0 };
    for (int i = 0; i < 5; i++) if (ver[i] < 0x20 || ver[i] > 0x7E) ver[i] = '?';
    klog(KLOG_INFO, "i2c-dw: %s at %llx: DesignWare I2C %s, FIFOs %u/%u, %u kHz (SCL counts %u/%u, clock %u MHz)",
         b->name, (unsigned long long)mmio, ver, b->tx_depth, b->rx_depth, b->speed_hz / 1000, b->t.hcnt, b->t.lcnt,
         b->clk_khz / 1000);
    return b;
}

void i2c_dw_close(struct i2c_bus *b)
{
    if (!b) return;
    dw_disable(b);
    kmfree(b);
}

void i2c_dw_speed(struct i2c_bus *b, uint32_t speed_hz)
{
    uint32_t s = speed_hz >= 1000000 ? 1000000 : speed_hz > 100000 ? 400000 : 100000;
    if (!b || s == b->speed_hz) return;
    b->speed_hz = s;
    b->t.hcnt = b->t.lcnt = 0;
    dw_configure(b);
    klog(KLOG_INFO, "i2c-dw: %s now at %u kHz (SCL counts %u/%u)", b->name, s / 1000, b->t.hcnt, b->t.lcnt);
}

void i2c_dw_stats(const struct i2c_bus *b, struct i2c_dw_stats *st) { *st = b->st; }

/* a transfer that went wrong: the controller back to idle, the target's NACK told apart */
static int dw_fail(struct i2c_bus *b, int abort_src, int timed_out)
{
    if (timed_out) {
        b->st.timeouts++;
        DW_WR(b, IC_ENABLE, 3);                      /* ENABLE | ABORT: a STOP at the next byte boundary */
        for (int i = 0; i < 1000 && (DW_RD(b, IC_ENABLE) & 2); i++) delay_us(10);
    }
    (void)DW_RD(b, IC_CLR_INTR);
    dw_disable(b);
    if (timed_out) return -ETIMEDOUT;
    b->st.last_abort = (uint32_t)abort_src;
    if (abort_src & ABRT_7B_ADDR_NOACK) { b->st.nacks++; return -ENXIO; }
    if (abort_src & ABRT_TXDATA_NOACK) { b->st.nacks++; return -EIO; }
    b->st.aborts++;
    return abort_src & ABRT_ARB_LOST ? -EAGAIN : -EIO;
}

int i2c_dw_xfer(struct i2c_bus *b, uint16_t addr, const uint8_t *w, int wlen, uint8_t *r, int rlen, uint32_t timeout_ms)
{
    if (!b || wlen < 0 || rlen < 0 || (!wlen && !rlen) || addr > 0x7F) return -EINVAL;
    b->st.xfers++;
    uint64_t t0 = clock_ms();
    if (!timeout_ms) timeout_ms = 50;
    while (DW_RD(b, IC_STATUS) & ST_MST_ACTIVITY) {
        if (clock_ms() - t0 > timeout_ms) return dw_fail(b, 0, 1);
        delay_us(5);
    }
    if (dw_disable(b)) return dw_fail(b, 0, 1);
    DW_WR(b, IC_TAR, addr);
    (void)DW_RD(b, IC_CLR_INTR);
    DW_WR(b, IC_ENABLE, 1);
    int total = wlen + rlen, sent = 0, got = 0;
    for (;;) {
        uint32_t raw = DW_RD(b, IC_RAW_INTR_STAT);
        if (raw & INT_TX_ABRT) {
            int src = (int)DW_RD(b, IC_TX_ABRT_SOURCE);
            (void)DW_RD(b, IC_CLR_TX_ABRT);
            return dw_fail(b, src, 0);
        }
        while (got < rlen && (DW_RD(b, IC_STATUS) & ST_RFNE)) r[got++] = (uint8_t)DW_RD(b, IC_DATA_CMD);
        while (sent < total && (DW_RD(b, IC_STATUS) & ST_TFNF)) {
            if (sent >= wlen && (sent - wlen) - got >= b->rx_depth) break;     /* no more reads in flight than it holds */
            uint32_t cmd = sent < wlen ? w[sent] : CMD_READ;
            if (sent == wlen && wlen) cmd |= CMD_RESTART;
            if (sent == total - 1) cmd |= CMD_STOP;
            DW_WR(b, IC_DATA_CMD, cmd);
            sent++;
        }
        if (sent == total && got == rlen && (raw & INT_STOP_DET)) break;
        if (clock_ms() - t0 > timeout_ms) return dw_fail(b, 0, 1);
        if (sent == total && got == rlen) delay_us(2);
    }
    (void)DW_RD(b, IC_CLR_STOP_DET);
    return 0;
}

#ifdef MODULE
#include "module.h"
MOD_EXPORT(i2c_dw_open)
MOD_EXPORT(i2c_dw_close)
MOD_EXPORT(i2c_dw_speed)
MOD_EXPORT(i2c_dw_xfer)
MOD_EXPORT(i2c_dw_stats)
MOD_INFO_BEGIN("i2c-dw", "1.0", "DesignWare I2C controllers, bus master (AMD FCH AMDI0010)")
MOD_INFO_END
#endif
