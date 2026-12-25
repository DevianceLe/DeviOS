/* irqstat.c -- irqstat: the devices' interrupts and their counts (/proc/irqs: kernel/irq.c). */
#include "sys.h"

int irqstat_main(int argc, char **argv)
{
    static const char *const kind[] = { "?", "MSI", "MSI-X", "INTx" };        /* irq.h: IRQ_KIND_* */
    int e;
    char *t = sys_text("/proc/irqs", &e), *f[6], *l;
    if (!t) return sys_missing(argc, argv, "/proc/irqs", e);
    p_printf("%-10s %-8s %-6s %-6s %10s %10s\n", "NAME", "DEVICE", "KIND", "VECTOR", "IRQS", "CLAIMED");
    for (char *p = t; (l = sys_line(&p)); ) {
        int n = sys_split(l, ' ', f, 6);
        if (n == 2 && !strcmp(f[0], "stuck")) p_printf("lines masked as stuck: %#x\n", (unsigned)kstrtoul(f[1], 0, 10));
        if (n < 6) continue;
        p_printf("%-10s %-8s %-6s 0x%02x   %10s %10s\n", f[0], f[1], kind[kstrtoul(f[2], 0, 10) & 3],
                 (unsigned)kstrtoul(f[3], 0, 10), f[4], f[5]);
    }
    return 0;
}
