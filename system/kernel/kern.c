/* kern.c -- the x86-64 long-mode kernel entry point.
 *
 * pm.asm's _start calls kern_main in 64-bit long mode, with the kernel GDT,
 * TSS and IDT loaded and stage 2's boot page tables still in CR3.  kern_main
 * sets up memory (E820, the final page tables, the arenas), brings up the
 * true-color framebuffer, shows the "DeviOS" loading screen,
 * initialises the ATA disk driver, runs the ring-3 self-test, starts the
 * other CPUs and then the GUI desktop.
 */
#include "net.h"
#include "clock.h"         /* clock_init, delay_us */
#include "ata.h"
#include "desktop.h"
#include "vga.h"
#include "io.h"
#include "smp.h"
#include "mem.h"
#include "klib.h"
#include "debug.h"         /* log, panic, the fault path */
#include "debug_int.h"     /* debug_nmi */
#include "task.h"          /* task_init, irq_unmask */
#include "proc.h"          /* proc_init */
#include "uproc.h"         /* uentry_init, ux_init */
#include "pci.h"           /* pci_scan */
#include "blk.h"
#include "livepatch.h"     /* livepatch_init */
#include "handover.h"      /* a core swap skips the intro (the screen is held) */
#include "vfs.h"
#include "input.h"
#include "sound.h"
void rng_dev_init(void);   /* rngdev.c (the TLS client left the kernel) */
#include "recovery.h"
#include "module.h"        /* module_init, mod_fault */
#include "bootmods.h"      /* mod_boot_init */
#include "trywd.h"         /* the watch over a new core's try */
extern const struct proc_prog pci_lspci_prog;   /* pci.c (USB is the module usbcore) */
void install_init(void);   /* install.c */
void apps_init(void);
void selfbuild_init(void);
void devupd_init(void);    /* the updater is the ring-3 dv-software; devupd.c starts it */

/* ---------------- boot splash ---------------- */

/* the boot screen is the intro (kernel/intro.c, ui.h) */
void intro_begin(void);
void intro_progress(int permille, const char *step);
void intro_caption(const char *text);

static void pic_init(void);  /* defined below: remap + unmask the 8259 PICs */

uint32_t boot_tsc_m;         /* TSC / 2^20 when the kernel started (About: uptime) */

DV_NOPATCH(kern_main);
void kern_main(void)
{
    {
        uint32_t lo, hi;
        __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
        boot_tsc_m = hi << 12 | lo >> 20;
    }
    trywd_start();               /* on a new core's try only: a hang from here on restarts */
    dbg_print("kernel: in long mode\n");

    /* E820 map, the final identity-mapped page tables (framebuffer write-
     * combining, APICs uncached), the low and high RAM arenas */
    mem_init();
    trywd_mem_ready();

    clock_init();
    debug_init();
    trywd_log_ready();
    uentry_init();               /* the entry area, syscall MSRs, the FPU (after the IDT and TSS) */

    /* true-color framebuffer + loading screen first, so "DeviOS" is
     * the first thing on screen */
    vga_init();
    if (!handover_active())
        intro_begin();           /* the boot intro (replaces boot_splash) */

    pci_scan();                  /* every PCI function, "pci:" lines */

    /* initialise the ATA disk driver (probes the data disk first) */
    if (!ata_init()) {
        dbg_print("kernel: no ATA disk found\n");
    } else {
        dbg_print("kernel: ATA disk at ");
        dbg_hex(ata_base());
        dbg_print("\n");
    }
    intro_progress(150, "disk");

    /* channel sanity check: read the boot medium's real first sector through
     * the path that serves it.  The old check read LBA 0 through the legacy
     * hook, which on this machine can never succeed -- the RAM disk starts at
     * MANIFEST_LBA and a disk boot leaves the legacy ports unprobed because
     * the drive is on the bus controller -- so it printed rc=0xffffffff on
     * every boot and was misread as "the installed drive's read fails". */
    {
        uint8_t t[512];
        int rc = disk_read_boot_first(t);
        dbg_print("kernel: boot first-sector read rc=");
        dbg_hex((uint32_t)rc);
        if (rc == 0) {
            dbg_print(" (medium readable, b0=");
            dbg_hex(t[0]);
            dbg_print(")");
        } else if (rc == -19) {
            dbg_print(" (no legacy medium: the boot disk is on the bus controller, probed at blk_init)");
        } else {
            dbg_print(" (READ FAILED after retries)");
        }
        dbg_print("\n");
    }

    dbg_print("kernel: starting desktop\n");

    intro_progress(220, "ring3");   /* the step name stays; ring 3's boot check is bootcheck (desktop.c) */

    /* A20 sanity check: with A20 on, 0x300600 and 0x200600 are distinct;
     * with A20 off (bit 20 forced to 0) the high write aliases onto the low
     * one.  Both lie in the unused RAM between the kernel image and the
     * 0x01000000 program window, and both bytes are put back. */
    {
        volatile uint8_t *lo = (volatile uint8_t *)(uintptr_t)0x200600;
        volatile uint8_t *hi = (volatile uint8_t *)(uintptr_t)0x300600;
        uint8_t save_lo = *lo, save_hi = *hi;
        *lo = 0x11;
        *hi = 0x22;
        uint8_t got_lo = *lo, got_hi = *hi;
        *hi = save_hi;
        *lo = save_lo;           /* last: if they alias, this is the one that counts */
        dbg_print("kernel: a20 lo=");
        dbg_hex(got_lo);
        dbg_print(" hi=");
        dbg_hex(got_hi);
        dbg_print(got_lo == 0x11 ? " (on)\n" : " (OFF: high memory aliases low)\n");
        dbg_print("kernel: fb=");
        dbg_hex((uint32_t)(uintptr_t)vga_fb());
        dbg_print(" ");
        dbg_dec((uint32_t)vga_w);
        dbg_print("x");
        dbg_dec((uint32_t)vga_h);
        dbg_print("x32\n");
    }

    /* hardware interrupts, so the desktop can sleep while idle */
    pic_init();
    dbg_print("kernel: PIC remapped to 0x20, idle via hlt\n");

    /* start the other CPUs (they sleep until the desktop shares work out) */
    smp_init();
    task_init();                 /* this context becomes task 0 */
    trywd_smp_ready();
    intro_progress(320, "smp");

    /* keyboard and mouse: PS/2 bring-up and the event queue */
    input_init();

    intro_progress(420, "net");

    /* the firmware's and the PCI bus's facts as read-only /sys files (hwfacts.c);
     * the "hw:" report is the ring-3 /usr/bin/hwinfo --log, a boot job  */
    { void hwfacts_init(void); hwfacts_init(); }
    intro_progress(500, "hw");

    blk_init();                  /* AHCI, IDE and the RAM disk -> sdX/hdX/ram0 */
    proc_register(&pci_lspci_prog); /* lspci; USB (xHCI, devices) is the module usbcore: autoload, after the root */
    mod_boot_init();             /* the boot image's modules (XFS: the installed root) */
    vfs_init();                  /* the root, /dev, /tmp; reads /etc/devios-release */
    { void crashrec_init(void); crashrec_init(); }   /* a crash report kept from the last boot; arm the next */
    recovery_init();             /* a normal start, a safe one or Recovery */
    intro_caption(recovery_caption(debug_build_label()));
    sound_init();                /* the mixer, the UI sounds (the HDA driver is a module) */
    module_init();               /* driver modules for the PCI devices (NIC, HDA, GPU) from /lib/modules */
    rng_dev_init();              /* the RNG, /dev/random, /dev/urandom (rngdev.c) */
    proc_init();                 /* /bin, ttys */
    ux_init();                   /* Linux programs' /proc files, swapon/swapoff, swap at boot */
    livepatch_init();            /* the base release, `livepatch`, "core: running" */
    coreswap_init();             /* `coreswap`, "boot: core swap build" */
    /* the Radeon driver  is the module amdgpu since round 5: module_init loads it */
    power_init();                /* the power button and `poweroff` (power.c) */
    apps_init();                 /* Terminal, Editor, Settings */
    install_init();              /* the auto-installer (only with /etc/devios/autoinstall) */
    selfbuild_init();            /* the OS building itself (selfbuild=1, devios-rebuild) */
    devupd_init();               /* /dev/dvupdate and the update daemon (dv-software, app-software) */
    { void bootslot_init(void); bootslot_init(); }  /* the kernel slots (bootslot.h), `bootslot` */

    /* start the GUI desktop (never returns) */
    desktop_run();

    /* if desktop_run ever returns, halt */
    for (;;) {
        __asm__ volatile ("hlt");
    }
}

/* ---------------- IDT and fault reporting ----------------
 * 256 16-byte interrupt gates in pm.asm's idt_table: vectors 0-31 go to the
 * fault stubs, which land in fault_report() below; 0x20-0x2F are the PIC
 * IRQs, 0x40 the SMP wake-up IPI, 0x80 the int 0x80 gate (DPL 3: a 64-bit
 * program's int 0x80 gets -ENOSYS) and 0xFF the APIC spurious
 * vector.  Every CPU shares the one table (idt_load in pm.asm). */
extern uint64_t idt_table[];                       /* pm.asm: 256 x 16 bytes */
extern uint64_t fault_stub_addrs[];                /* pm.asm: 32 stub addresses */
void idt_load(void);                               /* pm.asm: lidt */
void syscall_stub(void);                           /* pm.asm: int 0x80 */
void irq_master_stub(void);   /* pm.asm: acknowledge the PIC and return */
void irq_slave_stub(void);
void ipi_stub(void);          /* pm.asm: SMP wake-up IPI, local-APIC EOI */
void spurious_stub(void);     /* pm.asm: local-APIC spurious interrupt */

#define GATE_KERNEL 0x8Eu     /* present, DPL 0, 64-bit interrupt gate */
#define GATE_USER   0xEEu     /* present, DPL 3, 64-bit interrupt gate */

/* One 64-bit interrupt gate, as two qwords:
 *   [0] offset 15:0 | selector 0x08 << 16 | IST 0 << 32 | flags << 40 |
 *       offset 31:16 << 48
 *   [1] offset 63:32 (the upper dword is reserved, 0) */
static void set_gate(int v, uint64_t addr, uint32_t flags)
{
    idt_table[v * 2] = (addr & 0xFFFF) | ((uint64_t)0x08 << 16) |
                       ((uint64_t)flags << 40) | ((addr >> 16) & 0xFFFF) << 48;
    idt_table[v * 2 + 1] = addr >> 32;
}

/* Remap the 8259 PICs to vectors 0x20-0x2F (the BIOS leaves IRQ0-7 on
 * vectors 8-15, on top of the CPU exceptions, so IRQ0 would have looked like
 * a double fault) and unmask only what the desktop sleeps on: IRQ0 timer,
 * IRQ1 keyboard, IRQ2 (the slave's cascade) and IRQ12 mouse.  Interrupts stay
 * disabled (IF=0) everywhere except inside the desktop's idle `sti; hlt`. */
static void pic_init(void)
{
    outb(0x20, 0x11); io_wait();    /* ICW1: initialise, ICW4 follows */
    outb(0xA0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait();    /* ICW2: master IRQ0-7  -> 0x20-0x27 */
    outb(0xA1, 0x28); io_wait();    /*       slave  IRQ8-15 -> 0x28-0x2F */
    outb(0x21, 0x04); io_wait();    /* ICW3: slave on the master's IRQ2 */
    outb(0xA1, 0x02); io_wait();    /*       slave's cascade identity 2 */
    outb(0x21, 0x01); io_wait();    /* ICW4: 8086 mode */
    outb(0xA1, 0x01); io_wait();
    outb(0x21, 0xF8);               /* master: unmask IRQ0, IRQ1, IRQ2 */
    outb(0xA1, 0xEF);               /* slave: unmask IRQ12 (bit 4) */
}

void idt_init(void)
{
    for (int i = 0; i < 32; i++)
        set_gate(i, fault_stub_addrs[i], GATE_KERNEL);
    set_gate(0x80, (uint64_t)(uintptr_t)syscall_stub, GATE_USER);
    for (int v = 0x20; v < 0x30; v++)
        set_gate(v, (uint64_t)(uintptr_t)(v < 0x28 ? irq_master_stub : irq_slave_stub),
                 GATE_KERNEL);
    set_gate(0x40, (uint64_t)(uintptr_t)ipi_stub, GATE_KERNEL);       /* smp.c IPI_WAKE */
    set_gate(0xFF, (uint64_t)(uintptr_t)spurious_stub, GATE_KERNEL);
    idt_load();
}

/* Called by pm.asm's fault_common for vectors 0-31 with every register
 * (struct dbg_regs, debug.h).
 *   - NMI: debug_nmi (the watchdog, the panic's CPU stop); returns if the
 *     NMI was not for us, and fault_common irets;
 *   - a fault inside a call into a driver module (module.c's guards) ends
 *     that call with -EFAULT and the module is unloaded ;
 *   - anything else is a kernel bug: debug_fault_panic (never returns).
 * A 64-bit program's faults never come here (utrap_user: the program gets a */
int uxc_fault(struct dbg_regs *r);                 /* uxcore.c (uxmod.h) */
void fault_report(struct dbg_regs *r)
{
    if (r->vec == 2) {
        debug_nmi(r);
        return;
    }
    if (mod_fault(r))                              /* a fault inside a guarded module call */
        return;                                    /* fault_common irets to the guard's return point */
    if (uxc_fault(r))                              /* a crash in linux.ko (uxcore.c): the call */
        return;                                    /* is unwound to its gate and runs again on the next version */
    debug_fault_panic(r);
}

/* task.h: let a device's 8259 line wake the idle hlt (the stubs EOI) */
void irq_unmask(int irq)
{
    if (irq < 0 || irq > 15 || irq == 2) return;
    uint64_t f = kirq_save();
    if (irq < 8) {
        outb(0x21, (uint8_t)(inb(0x21) & ~(1u << irq)));
    } else {
        outb(0xA1, (uint8_t)(inb(0xA1) & ~(1u << (irq - 8))));
        outb(0x21, (uint8_t)(inb(0x21) & ~(1u << 2)));
    }
    kirq_restore(f);
}

