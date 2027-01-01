/* kgdb.h -- dv-kgdb, the kernel debugger's program: gdb's remote protocol over TCP on one
 * side, the add-on kgdb.ko's /proc/kgdb on the other.
 *
 *   kgdb_main.c  the command (on, off, status, serve, symfile), /etc/devios/kgdb.conf, the listener, the one client
 *   kgdb_rsp.c   gdb's packets: registers, memory, breakpoints, steps, threads, the add-ons as libraries, files
 *   kgdb_elf.c   a symbol file of the core made from /proc/ksyms (when gdb has no kernel.elf of this build)
 *   kgdb_kern.c  the kernel's side: /proc/kgdb, /proc/modules, /proc/ksyms.  Built with -DKGDB_FAKE it is
 *                kgdb_fake.c instead, a made-up kernel for the tests on a PC, which never opens them.
 *
 * The kernel log gets the connections (from which address) and the kinds of commands, never memory contents. */
#ifndef KGDB_H
#define KGDB_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"

#define KGDB_CONF     "/etc/devios/kgdb.conf"
#define KGDB_PIDFILE  "/run/dv-kgdb.pid"
#define KGDB_PORT     2159                   /* IANA's gdbremote */
#define KGDB_PKT      4000                   /* the longest packet either way (PacketSize) */
#define KGDB_ALLOWS   32

#define NR_accept      43
#define NR_shutdown    48
#define NR_bind        49
#define NR_listen      50
#define NR_setsockopt  54
#define NR_fork        57
#define NR_wait4       61
#define NR_kill        62
#define NR_dup2        33
#define NR_setsid      112

/* kgdb_kern.c: one command to the add-on (/proc/kgdb): 0 or -errno; *answer its text (kmalloc'd, "" if none; may
 * be 0 when short of memory).  kc_file: a whole /proc file ("/proc/modules", "/proc/ksyms"), kmalloc'd, 0 if not
 * there.  kc_init: before the first (the fake reads its files) */
int   kc_cmd(const char *line, char **answer);
char *kc_file(const char *path);
int   kc_init(int argc, char **argv);
int   kc_fake(void);                         /* 1 in the test build */

/* kgdb_elf.c: an ELF file with the core's symbols from /proc/ksyms' text: kmalloc'd, its length in *len; 0 */
uint8_t *kg_core_elf(const char *ksyms, size_t *len);

/* kgdb_rsp.c: one gdb connection on fd until it ends (detach, kill, closed); peer: for the log */
void  rsp_session(int fd, const char *peer);
/* the server's time between packets: keep the add-on's controller alive (ping); -1: the debugger was turned off */
int   rsp_idle(void);

void  say(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#endif
