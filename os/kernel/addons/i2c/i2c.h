/* docs/i2c-touchpad.md):
 *
 *   i2c-dw    (i2c_dw.c)   Synopsys DesignWare I2C controllers as a bus master: AMD's FCH has four or more
 *                          (ACPI AMDI0010; I2CA at 0xFEDC2000 carries the touchpad). Polled: its
 *                          interrupt stays masked (DeviOS has no line for it).
 *   gpio-amd  (gpio_amd.c) AMD's FCH GPIO pins (ACPI AMDI0030): a pin's level, read only.  A HID-over-I2C device holds
 *                          its interrupt pin asserted while it has a report: i2c-hid polls that level.
 *   i2c-hid   (i2c_hid_mod.c) HID over I2C (Microsoft's spec 1.0): finds the devices in the ACPI tables (PNP0C50),
 *                          drives them over i2c-dw, and turns a touchpad's reports into DeviOS's pointer.
 *
 * i2c-dw and gpio-amd know nothing of ACPI: i2c-hid reads the tables and hands them the addresses.  They are libraries
 * the module loader loads first because i2c-hid's mod_info.depends names them.
 *
 * Everything runs on CPU 0 (pollers, module calls), one transfer at a time per bus: no locks. */
#ifndef I2C_H
#define I2C_H
#include <stdint.h>

/* ------------------------------------------------------------------ i2c-dw */
struct i2c_bus;

/* the bus's timing; 0 in a field: worked out from the clock and the speed (the I2C specification's minimums) */
struct i2c_timing {
    uint16_t hcnt, lcnt;        /* SCL high and low counts for the speed's mode (SSCN/FMCN in the ACPI tables) */
    uint16_t sda_hold;          /* IC_SDA_HOLD's transmit hold, in controller clocks */
};

/* A controller at the physical address mmio (len bytes of registers), clocked at clk_khz, run at speed_hz (100000,
 * 400000 or 1000000).  name is for the log ("I2CA").  0 when the registers are not a DesignWare I2C (powered off:
 * IC_COMP_TYPE reads wrong; *why says so) or there is no memory. */
struct i2c_bus *i2c_dw_open(uint64_t mmio, uint32_t len, uint32_t clk_khz, uint32_t speed_hz,
                            const struct i2c_timing *t, const char *name, const char **why);
void i2c_dw_close(struct i2c_bus *b);
/* Another speed for the bus (a second device on it that is slower: the slowest wins). */
void i2c_dw_speed(struct i2c_bus *b, uint32_t speed_hz);
/* One transaction with the 7-bit target addr: wlen bytes written, then (a repeated start) rlen bytes read, then a
 * stop.  Either length may be 0, not both.  Busy-waits (a byte at 400 kHz takes 23 us), at most timeout_ms.
 * 0, -ENXIO (the target did not answer: NACK on its address), -EIO (NACK on a data byte), -EAGAIN (another
 * master won the bus), -ETIMEDOUT, -EINVAL */
int i2c_dw_xfer(struct i2c_bus *b, uint16_t addr, const uint8_t *w, int wlen, uint8_t *r, int rlen, uint32_t timeout_ms);
/* counters for /proc/i2c-hid: transfers, NACKs, timeouts, aborts of another kind */
struct i2c_dw_stats { uint32_t xfers, nacks, timeouts, aborts, last_abort; };
void i2c_dw_stats(const struct i2c_bus *b, struct i2c_dw_stats *st);

/* ---------------------------------------------------------------- gpio-amd */
struct gpio_amd;

/* the GPIO block at the physical address mmio (len bytes: 4 per pin); 0 when it reads as nothing (all ones) */
struct gpio_amd *gpio_amd_open(uint64_t mmio, uint32_t len, const char **why);
void gpio_amd_close(struct gpio_amd *g);
/* the pin's level (its register's bit 16, PIN_STS): 0 or 1; -1 for a pin outside the block */
int gpio_amd_level(const struct gpio_amd *g, int pin);
/* the pin's whole control register (for the log: trigger, active level, interrupt enable and mask, pulls) */
uint32_t gpio_amd_reg(const struct gpio_amd *g, int pin);

#endif
