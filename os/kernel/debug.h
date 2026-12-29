/* debug.h -- contract: the kernel log, dmesg, panic, assert,
 * symbols and backtraces, the hang watchdog, the kernel command line and
 * boot self-tests.
 *
 * Provider: kernel/debug.c, kernel/panic.c, kernel/ksyms*.c, the
 *           fault path in pm.asm/kern.c.
 * Users:    every package (klog, panic, assert, kcmdline, selftests);
 *           klog_read/klog_end;
 *           dmesg_read for `dmesg`, debug_* for `ps`/`free`;
 *           debug_desktop_up from desktop_run.
 *
 * THE LOG LINE FORMAT (COM1 and the ring)
 *   Every line starts with "[SSSSS.mmm] ": seconds since boot right-aligned
 *   in 5 columns, a dot, 3 digits of milliseconds, a space ("[    3.141] ").
 *   Lines logged before clock_init show "[    0.000] ".  The level is not
 *   printed; it is kept per line for dmesg.  dbg_print/dbg_putc (io.h) keep
 *   working unchanged: their lines are KLOG_INFO.  klog_putc inserts the
 *   prefix (to COM1 too) at the first character of each line, so io.h does
 *   not change.  Tools
 *   that anchor at the start of a line must strip /^\[ *\d+\.\d{3}\] /.
 *
 * RESERVED STRINGS.  A test of a build has failed when the log
 * holds "kernel: PANIC" or "panic:", or more "*** CPU FAULT" lines than
 * "*** ring 3: the program is ended" lines.  So:
 *   - only a real panic may log "kernel: PANIC" or "panic:";
 *   - a contained ring-3 fault must keep logging "*** CPU FAULT vec=N" and
 *     then a line containing "*** ring 3: the program is ended";
 *   - nobody else logs "*** CPU FAULT".
 *
 * WHAT A PANIC DOES (panic(), an unhandled ring-0 CPU fault, an NMI from the
 * watchdog, a failed assert): interrupts off; the other CPUs are stopped
 * (NMI); "kernel: PANIC: <what happened>" and the full report go to the log;
 * the panic screen is drawn straight into the framebuffer (no WM, no heap,
 * its own font, the picture from tools/art/panic.png beside the
 * report); after
 * `panic.reboot_s` seconds (default 30; "panic=hold" never) power_reboot().
 * A ring-3 fault that the kernel contains is NOT a panic. */
#ifndef DEBUG_H
#define DEBUG_H
#include <stdint.h>
#include <stddef.h>

/* Called from kern_main right after clock_init: installs the fault
 * handlers (IST stacks for #DF, NMI, #MC), reads the fw_cfg command line,
 * finds the symbol table, sets the console log level.  Logs "debug: build
 * <id>, <n> symbols, cmdline \"...\"". */
void debug_init(void);

/* ------------------------------------------------------------ log levels */
#define KLOG_EMERG   0
#define KLOG_ALERT   1
#define KLOG_CRIT    2
#define KLOG_ERR     3
#define KLOG_WARN    4
#define KLOG_NOTICE  5
#define KLOG_INFO    6
#define KLOG_DEBUG   7

/* One formatted message at a level (klib.h's printf subset).  A message
 * may hold several lines; each gets the prefix.  A trailing newline is
 * added when missing.  KLOG_DEBUG lines go to the ring and dmesg but NOT to
 * COM1 unless the command line has "loglevel=7" (the default console
 * level is 6).  Any CPU; lines from different CPUs may interleave. */
void klog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void kvlog(int level, const char *fmt, __builtin_va_list ap);
#define pr_err(...)    klog(KLOG_ERR, __VA_ARGS__)
#define pr_warn(...)   klog(KLOG_WARN, __VA_ARGS__)
#define pr_notice(...) klog(KLOG_NOTICE, __VA_ARGS__)
#define pr_info(...)   klog(KLOG_INFO, __VA_ARGS__)
#define pr_debug(...)  klog(KLOG_DEBUG, __VA_ARGS__)

/* Called by io.h's dbg_putc for every character (it moves here from net.c).
 * Adds the line prefix, stores into the ring, and writes the prefix to COM1
 * (dbg_putc writes the character itself). */
void klog_putc(char c);

/* ---------------------------------------------- the raw ring
 * The ring holds the last KLOG_RING_BYTES bytes of the log exactly as on
 * COM1 (prefixes included).  Offsets count bytes since boot, 32 bits. */
#define KLOG_RING_BYTES (256 * 1024)
uint32_t klog_end(void);                      /* bytes ever written */
/* Copy up to n bytes starting at offset off; returns the count copied, 0 if
 * off >= klog_end(), and skips forward (returns bytes from the oldest kept
 * offset, with *off updated) when off has already been overwritten. */
uint32_t klog_read(uint32_t *off, char *buf, uint32_t n);

/* --------------------------------------------------------------- dmesg */
struct klog_rec {
    uint32_t seq;          /* line number since boot */
    uint32_t ts_ms;        /* milliseconds since boot */
    uint8_t  level;        /* KLOG_* */
    uint8_t  cpu;          /* CPU index that logged it */
    uint16_t len;          /* bytes of text, without prefix and newline */
};
/* The next line at or after *cursor (start with 0): fills *rec and up to
 * cap-1 bytes of text (NUL-terminated), advances *cursor, returns 1; 0 when
 * there are no more lines.  Lines that fell out of the ring are skipped. */
int  dmesg_read(uint32_t *cursor, struct klog_rec *rec, char *text, size_t cap);
void dmesg_clear(void);                       /* dmesg -C: hide lines logged so far */
int  klog_console_level(void);                /* dmesg -n */
void klog_set_console_level(int level);
void klog_com1_drain(void);     /* sweep3: task.c's main loop, each pass: COM1 sends what waits, without waiting */

/* -------------------------------------------------------- panic, assert */
__attribute__((noreturn, format(printf, 1, 2)))
void panic(const char *fmt, ...);
__attribute__((noreturn))
void panic_assert(const char *expr, const char *file, int line, const char *func);
/* WARN: log a KLOG_WARN line with the caller's backtrace, keep running. */
void debug_warn(const char *file, int line, const char *msg);

/* assert() is active only in DEBUG builds (make DEBUG=1 defines DEBUG);
 * BUG_ON() is always active. */
#ifdef DEBUG
#define assert(c) ((c) ? (void)0 : panic_assert(#c, __FILE__, __LINE__, __func__))
#else
#define assert(c) ((void)0)
#endif
#define BUG_ON(c) ((c) ? panic_assert(#c, __FILE__, __LINE__, __func__) : (void)0)
#define WARN_ON(c) ((c) ? debug_warn(__FILE__, __LINE__, #c) : (void)0)

/* ------------------------------------------------- symbols and backtraces
 * The kernel carries its own symbol table (generated at build time). */
/* The function containing addr, or 0; *off = addr - start of it. */
const char *ksym_lookup(uint64_t addr, uint64_t *off);
/* "wm_paint+0x1c/0x2a0" (name+offset/size), or "0x0000000000123456". */
int  ksym_format(uint64_t addr, char *buf, size_t cap);
/* The symbol's address, or 0 (used by the gdb stub and tests): its key (see
 * ksym_find), else a function by its bare name, a static's too. */
uint64_t ksym_addr(const char *name);
/* ksyms v2: every function
 * and data object of the running kernel by key, for live patches.  The key
 * of a global is its name ("net_poll", "debug_panic_cpu"); a static's is
 * "<file>:<name>" ("net_ip.c:arp_age", "wm.c:counter.0" for a function-local
 * static).  Returns 0 and fills *addr, *size (bytes) and *kind (any may be
 * 0); -ENOENT when no symbol has that key; -EEXIST when several do (an
 * ambiguous key: resolve it by address instead).  O(log n), no heap, no
 * lock.  The table's format and rules: the top of kernel/ksyms.c. */
#define KSYM_FUNC   1          /* kind: a function (anything in .text) */
#define KSYM_OBJECT 2          /* kind: a data object (.rodata, .data, .bss) */
#define KSYM_LOCAL  4          /* kind: a local (static) symbol */
#define KSYM_AMBIG  8          /* in the table only: the key is ambiguous */
int ksym_find(const char *key, uint64_t *addr, uint32_t *size, int *kind);
/* Frame-pointer walk from rbp (0 = the caller's frame): up to max return
 * addresses into pcs, bounds-checked against the known stacks; returns the
 * count. */
int  debug_backtrace(uint64_t rbp, uint64_t *pcs, int max);
/* Log a backtrace of the caller at `level`. */
void debug_dump_stack(int level);

/* -------------------------------------------------------- hang watchdog
 * A dedicated application processor watches a counter that CPU 0's main loop
 * bumps (kloop_step calls debug_heartbeat).  No bump for `watchdog_ms`
 * (default 10000; cmdline "watchdog=<ms>", "watchdog=0" off) while CPU 0 is
 * in the kernel => NMI to CPU 0 => panic "watchdog: CPU 0 stopped
 * responding for N ms in <symbol>".  While CPU 0 runs a ring-3 program the
 * limit is 120 s, then the NMI ends the program ("*** ring 3: the program
 * is ended (watchdog)", exit status 137) instead of panicking.  If CPU 0
 * does not answer the NMI within 2 s, the watchdog CPU draws the panic
 * screen itself, flushes the log and reboots. */
void debug_heartbeat(void);
void debug_watchdog_start(void);       /* desktop_run, via debug_desktop_up */

/* ------------------------------------------------------ the command line
 * Source, first found: QEMU fw_cfg file "opt/devios/cmdline" (QEMU:
 *   -fw_cfg name=opt/devios/cmdline,string="selftest=net loglevel=7"),
 * else the file /etc/devios/cmdline on the boot medium (read when the
 * root is mounted; flags read earlier only see fw_cfg).  Words separated by
 * spaces; "key=value" or a bare "key".
 * fw_cfg (for stubs): write selector 0x0019 to port 0x510 (16-bit), read the
 * big-endian file count (4 bytes) and 64-byte entries {be32 size, be16
 * select, be16 reserved, char name[56]} from port 0x511, then select the
 * entry's selector and read `size` bytes from 0x511. */
const char *kcmdline(void);                        /* the whole line, "" if none */
const char *kcmdline_get(const char *key);         /* value; "" for a bare key; 0 if absent */
int         kcmdline_has(const char *key);         /* key present (bare or with a value) */
long        kcmdline_int(const char *key, long dflt);
/* Read a QEMU fw_cfg file by name ("opt/devios/autoinstall"): its size
 * (bytes copied: min(size, cap)), or -ENOENT (also on real hardware, which
 * has no fw_cfg).  QEMU-only test inputs come in this way. */
long        kfwcfg_read(const char *name, void *buf, size_t cap);

/* ----------------------------------------------------------- build info */
const char *debug_build_id(void);
void        debug_set_build_id(const char *id);
/* The build number from the release file's "number=<n>" (0: none), and the
 * build as people see it: "DeviOS Build 101" ("DeviOS build <id>" without a
 * number).  the vfs_init sets both from the release file. */
int         debug_build_number(void);
void        debug_set_build_number(int n);
const char *debug_build_label(void);
/* Programs only (libdvsys; the core keeps the kernel's number): the release
 * file's "point=<n>", 0 without one.  Build 289.1 = number 289, point 1, the
 * same kernel as Build 289 (buildnum.h) */
int         debug_build_point(void);
/* The release file again, after an update applied with no restart: its
 * build= and number= become the running build (1: changed, 0: same, <0: no
 * file); logs "update: now DeviOS Build N (id)".  An additive export
 * (kexports_add.c): updater.ko looks it up with mod_symbol. */
int         debug_build_reload(void);

/* ------------------------------------------------------------ self-tests
 * A package registers its boot self-tests at init; after the desktop is up
 * (debug_desktop_up) every test named in cmdline "selftest=a,b,c" (or
 * "selftest=all") runs, in registration order, in its own task.  Markers:
 *   "selftest: <name> start", "selftest: <name> PASS" or
 *   "selftest: <name> FAIL <reason>", and finally
 *   "selftest: done pass=<n> fail=<m>".
 * A test returns 0 for pass; it may block (it runs in a task). */
typedef int (*selftest_fn)(void);
void debug_selftest_register(const char *name, selftest_fn fn);
/* a module's test, before the module goes away */
void debug_selftest_unregister(selftest_fn fn);
/* a module's self-test: run through the module's guard,
 * dropped when the module goes (unload, reload, crash). */
struct module;
void debug_selftest_register_mod(const char *name, selftest_fn fn, struct module *owner);
/* the i-th registered test, or -ENOENT: for the add-on that runs them (selftest_run.c, package mod-selftest) */
int  debug_selftest_get(int i, const char **name, selftest_fn *fn, struct module **owner);

/* the desktop_run calls this once, right after logging
 * "wm: desktop up": starts the watchdog, then the requested self-tests. */
void debug_desktop_up(void);

/* ---------------------------------------------------------- debug-only
 * The deliberate crash triggers exist only in DEBUG builds (make DEBUG=1):
 * the `debug` terminal command (debug panic|pagefault|gpf|divzero|overflow|
 * hang|assert), the hotkey Ctrl+Alt+Shift+F12 (panic), and the command line
 * "debug.trigger=<what>", which fires 2 s after debug_desktop_up.  In a release build debug_trigger returns -ENOSYS and none
 * of the three exists. */
#define DEBUG_TRIG_PANIC     1
#define DEBUG_TRIG_PAGEFAULT 2
#define DEBUG_TRIG_GPF       3
#define DEBUG_TRIG_DIVZERO   4
#define DEBUG_TRIG_OVERFLOW  5   /* kernel stack overflow -> #DF on its IST stack */
#define DEBUG_TRIG_HANG      6   /* cli; spin forever on CPU 0 -> the watchdog */
#define DEBUG_TRIG_ASSERT    7
int debug_trigger(int what);

/* nothing above changed. */

/* A release build has no debug_trigger at all (`nm kernel.elf | grep
 * debug_trigger` is empty); nothing outside debug.c's DEBUG part calls it. */

/* The CPU state pm.asm saves for every exception (vectors 0-31) and the
 * NMI, lowest address first: what fault_report (kern.c) and the panic
 * report get. */
struct dbg_regs {
    uint64_t cr2;                       /* read at entry (page faults) */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vec, err;                  /* vector; error code (0 if none) */
    uint64_t rip, cs, rflags, rsp, ss;  /* the CPU's frame */
};
/* A ring-0 CPU exception: the panic report and screen.  Never returns. */
__attribute__((noreturn)) void debug_fault_panic(struct dbg_regs *r);
/* "page fault", "general protection fault" ... for vectors 0-31. */
const char *debug_vector_name(int vec);

/* The kernel log's own line count since boot (dmesg sequence numbers). */
uint32_t klog_lines(void);

#endif /* DEBUG_H */
