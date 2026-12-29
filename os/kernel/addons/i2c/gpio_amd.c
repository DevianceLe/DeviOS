/* gpio_amd.c -- THE MODULE gpio-amd (gpio-amd.ko, package mod-gpio-amd): AMD's FCH GPIO pins (ACPI AMDI0030;
 * 0xFED81500), read only (i2c.h).  Written from AMD's public register layout (one 32-bit register per pin at the
 * block's base + 4 * pin; bit 16 the pin's level, bits 8-12 its interrupt's trigger, active level, enable and mask):
 * no code borrowed. pin 8 is low
 * while the touchpad has a report).  Nothing is written: the pin's mux, pulls and interrupt stay as the firmware set
 * them, and its interrupt reaches no handler in DeviOS (the GPIO block's IRQ 7 is not one irq.c uses). */
#include "klib.h"
#include "debug.h"
#include "pci.h"            /* mem_map_mmio */
#include "addons/i2c/i2c.h"

struct gpio_amd {
    volatile uint32_t *regs;
    int npins;
};

/* the test on the PC gives a model of the registers instead */
#ifndef GPIO_RD
#define GPIO_RD(g, pin) ((g)->regs[pin])
#endif

struct gpio_amd *gpio_amd_open(uint64_t mmio, uint32_t len, const char **why)
{
    *why = "";
    if (!mmio || len < 4) { *why = "no register window"; return 0; }
    if (mmio + len > ((uint64_t)1 << 32) && mem_map_mmio(mmio, len)) { *why = "its registers cannot be mapped"; return 0; }
    struct gpio_amd *g = kzalloc(sizeof *g);
    if (!g) { *why = "no memory"; return 0; }
    g->regs = (volatile uint32_t *)(uintptr_t)mmio;
    g->npins = (int)(len / 4);
    int ones = 1;
    for (int p = 0; p < g->npins && p < 16 && ones; p++) ones = GPIO_RD(g, p) == 0xFFFFFFFFu;
    if (ones) { *why = "its registers read all ones"; kmfree(g); return 0; }
    return g;
}

void gpio_amd_close(struct gpio_amd *g) { kmfree(g); }

int gpio_amd_level(const struct gpio_amd *g, int pin)
{
    if (!g || pin < 0 || pin >= g->npins) return -1;
    return (int)(GPIO_RD(g, pin) >> 16 & 1);
}

uint32_t gpio_amd_reg(const struct gpio_amd *g, int pin)
{
    if (!g || pin < 0 || pin >= g->npins) return 0;
    return GPIO_RD(g, pin);
}

#ifdef MODULE
#include "module.h"
MOD_EXPORT(gpio_amd_open)
MOD_EXPORT(gpio_amd_close)
MOD_EXPORT(gpio_amd_level)
MOD_EXPORT(gpio_amd_reg)
MOD_INFO_BEGIN("gpio-amd", "1.0", "AMD FCH GPIO pins, read only (AMDI0030)")
MOD_INFO_END
#endif
