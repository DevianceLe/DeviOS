/* irq.h -- device interrupts for drivers and driver modules.
 *
 * Provider: kernel/irq.c, the stubs in pm.asm's entry area.
 * Users:    e1000.ko, rtl81xx.ko; any module later (ath10k).  The functions
 *           are additive exports (kexports_add.c): a module should look them
 *           up with mod_symbol("irq_request") so it still loads, polling, in
 *           a core that does not have them.
 *
 * THE MODEL.  Interrupts do not run driver code.  DeviOS works in the main
 * loop on CPU 0 (task.c's kloop: pollers, tasks, timers) with interrupts off;
 * CPU 0 opens them only in kloop_idle's `sti; hlt` (and while it runs a
 * program).  So a device interrupt's job is to WAKE that loop at once instead
 * of at the next 1 kHz PIT tick.  The stub (pm.asm) marks the source pending
 * and EOIs; for an 8259 line it also masks the line first, so a level-
 * triggered line can never storm.  On the next main-loop pass the "irq"
 * poller calls each pending source's ack function (guarded by mod_call when
 * the owner is a module): the driver clears its card's interrupt cause
 * (e1000 ICR, Realtek ISR) and returns 1 if the card had one; then an 8259
 * line is unmasked again.  The driver's normal poller (net_if.c's net_poll)
 * drains the rings in the same pass; kloop_busy keeps the loop awake while a
 * ring has frames, so nothing waits for the next interrupt.
 *
 * Moderation: a card raises its next MSI only after the ack cleared its
 * cause, and an 8259 line stays masked until then: at most one interrupt per
 * main-loop pass, whatever the burst.  Cards with a throttle register use it
 * too (e1000 ITR).
 *
 * Safety net: the drivers' rings are still polled every main-loop pass (the
 * PIT wakes it at 1 kHz), so a lost or broken interrupt only costs latency.
 * An 8259 line whose acks keep saying "not mine" (a stuck or foreign shared
 * line) is masked for good and logged; the device stays polled.
 *
 * Kinds, in the order irq_request tries them (IRQ_F_* limit the choice):
 *   MSI      one vector (0x50-0x5F) to CPU 0's local APIC, edge;
 *   MSI-X    entry 0 of the table only (the others stay masked);
 *   INTx     the 8259 line the BIOS wrote in the config space (irq_line),
 *            5, 9, 10 or 11 only; shared between handlers.
 * The IOAPIC is not used (the kernel runs the 8259s; PCI INTx routing to
 * IOAPIC pins would need the ACPI _PRT).
 *
 * Log lines: "irq: <name> <bb:dd.f> MSI vector 0x50", "irq: <name> legacy
 * line 11", "irq: <name> FAILED: ... (polling)", "irq: line 11 is stuck
 * (N unclaimed): masked, back to polling".  /proc/irqs lists the
 * sources and their counts (the `irqstat` command, user/sys/irqstat.c). */
#ifndef IRQ_H
#define IRQ_H
#include <stdint.h>
#include "pci.h"

#define IRQ_F_NO_MSI   0x01     /* skip MSI */
#define IRQ_F_NO_MSIX  0x02     /* skip MSI-X */
#define IRQ_F_NO_INTX  0x04     /* skip the 8259 line */

#define IRQ_KIND_MSI   1
#define IRQ_KIND_MSIX  2
#define IRQ_KIND_INTX  3

struct module;
/* ack(arg): clear the device's interrupt cause; 1 if it had one, 0 if not.
 * Runs in the main loop (never in interrupt context), inside owner's guard. */
typedef int (*irq_ack_fn)(void *arg);

/* Route d's interrupt to a wake-up of the main loop.  Returns a handle >= 0
 * (pass it to irq_free) or -errno: then nothing was changed and the driver
 * keeps polling.  The driver enables its card's interrupt causes only after
 * this succeeded.  owner: the module (0 = core code); its handles are freed
 * when it goes away (mod_on_gone). */
int  irq_request(const struct pci_dev *d, irq_ack_fn ack, void *arg, const char *name,
                 struct module *owner, unsigned flags);
/* Stop: MSI/MSI-X disabled in the device, the 8259 line masked when its last
 * handler goes.  The driver masks its card's causes first. */
void irq_free(int h);
/* a number that changes whenever a device interrupt came (telefix: module.c's pollers) */
uint32_t irq_activity(void);

#endif /* IRQ_H */
