/* Not a contract: other packages use klib.h, debug.h and task.h only. */
#ifndef DEBUG_INT_H
#define DEBUG_INT_H
#include <stdint.h>
#include <stddef.h>
#include "debug.h"

/* heap.c */
void heap_init(void);                     /* debug_init: first chunk + DMA pool */

/* task.c */
const char *task_current_name(void);      /* "main" on task 0 */
int  task_stack_range(uint64_t addr, uint64_t *lo, uint64_t *hi);   /* addr in a task stack? */
uint64_t task_next_due_us(void);          /* earliest timer/sleeper deadline (clock_us), ~0 if none; 0 = now */
int  task_main_ready(void);               /* task_init ran */

/* debug.c */
extern volatile int debug_panic_cpu;      /* -1, or the CPU running the panic path */
int  debug_console_seen(void);
int  debug_console_expected(void);
void debug_cpu_init(int cpu);             /* per-CPU TSS + IST stacks (ap_main) */
int  debug_ist_cpu(uint64_t sp);          /* the CPU whose IST stack holds sp, or -1 */
int  debug_ist_range(uint64_t sp, uint64_t *lo, uint64_t *hi);
void debug_log_raw(const char *s, size_t n);   /* COM1 + ring, no prefix logic (panic screen countdown) */
void klog_panic_mode(void);               /* break log locks held by halted CPUs */
uint32_t klog_console_lines(void);        /* lines sent to COM1 by klog() (self-test) */
int  klog_tail(char lines[][160], int max);   /* the last `max` log lines, oldest first */
extern volatile uint32_t debug_wd_fired;  /* the watchdog sent CPU 0 an NMI */
extern volatile uint64_t debug_wd_stall_ms;
void debug_nmi(struct dbg_regs *r);       /* pm.asm NMI entry */
void debug_selftests_builtin(void);
uint64_t debug_guard_page(void);
int  debug_watchdog_early(void);          /* the watchdog's CPU up before the desktop, for trywd_ap_check only: the CPU, or -1 */
int  debug_watchdog_cpu(void);            /* the watchdog's CPU, -1 if it is off */          /* the unmapped page under the boot stack */

/* panic.c */
__attribute__((noreturn))
void panic_core(const char *what, struct dbg_regs *r, int vec, uint64_t bt_rbp);
__attribute__((noreturn)) void panic_from_watchdog_cpu(uint64_t stall_ms);
void panic_capture_regs(struct dbg_regs *r);
const char *panic_vector_short(int vec);  /* "#PF" */

/* ksyms.c */
uint32_t ksym_count(void);
uint32_t ksym_table_bytes(void);
int  ksym_entry(uint32_t i, uint64_t *addr, uint64_t *size, char *name, size_t cap);   /* function i by address */
uint32_t ksym_nsyms(void);                /* entries (keys), functions and objects */
/* entry k in key order: address, size, kind (KSYM_*), its key ("file:name" for a local) */
int  ksym_sym(uint32_t k, uint64_t *addr, uint32_t *size, int *kind, char *key, size_t cap);
int  ksym_key_index(const char *key);     /* the first entry with this key (ambiguous too), or -1 */
/* the entry (key index) of the function or data object holding addr, or -1; *off = addr - its start */
int  ksym_lookup_any(uint64_t addr, uint64_t *off);

/* smp.c additions */
int  smp_cpu_apic_id(int cpu);
void smp_send_nmi(int cpu);
volatile uint32_t *smp_lapic_base(void);   /* 0 before smp_init found it */
/* the APs' boot stacks (16 KiB each, AP index i in slot i-1) are
 * reserved at smp_init for the CPUs that exist (debug_ap_reserve), not in
 * pm.asm's .bss; these keep the old names for the range checks.  Empty (0, 0)
 * until then. */
extern uint64_t ap_stack_lo, ap_stack_hi;
#define ap_stacks     ((char *)(uintptr_t)ap_stack_lo)
#define ap_stacks_end ((char *)(uintptr_t)ap_stack_hi)
/* debug.c: reserve nap APs' boot stacks and IST stacks (before the STARTUP
 * IPIs); nap, or -errno */
int  debug_ap_reserve(int nap);

/* pm.asm */
extern char __stack_bottom[], __stack_top[], __kernel_start[], __image_end[];
extern char syscall_stack[], syscall_stack_top[];
void nmi_unblock(void);                   /* pm.asm: iretq to self (NMIs on again) */

#endif /* DEBUG_INT_H */
