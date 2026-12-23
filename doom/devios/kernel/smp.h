/* smp.h -- multi-core: find every CPU, start the others, share work. */
#ifndef SMP_H
#define SMP_H
#include <stdint.h>

#define SMP_MAX_CPUS 32          /* keep in step with MAX_CPUS in pm.asm */

/* Find the CPUs (ACPI MADT), start every application processor and wait for
 * them to come online.  Call once on the boot CPU after idt_init/pic_init.
 * Returns the number of CPUs online (1 if there is no APIC/MADT). */
int smp_init(void);

/* CPUs online (boot CPU included) and how many the firmware listed. */
int smp_cpus(void);
int smp_listed(void);

/* Run fn(part, parts, arg) on every online CPU at once, part = 0..parts-1
 * (the boot CPU does part 0), and return when all parts are done.  fn must
 * only touch its own share of the data: the rest of the kernel is not
 * thread-safe.  Only the boot CPU may call this. */
void smp_run(void (*fn)(int part, int parts, void *arg), void *arg);

/* The rows [*y0, *y1) of h rows that part `part` of `parts` should do. */
static inline void smp_band(int part, int parts, int h, int *y0, int *y1)
{
    *y0 = h * part / parts;
    *y1 = h * (part + 1) / parts;
}
#endif
