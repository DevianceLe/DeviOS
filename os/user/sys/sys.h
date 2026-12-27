/* sys.h -- for the commands in user/sys.
 *
 * The commands of /usr/bin/dvsys were built into the kernel.  Here they are a ring-3 program: static, on Linux
 * system calls only (libdvsys), so also usable from the Recovery console.  The kernel's names a command used
 * (p_printf, p_dprintf, cmd_err, vfs_*, ksnprintf, kmalloc ...) are the same here, so most code moves unchanged.
 * What only the core knows comes from a text file in /proc, what only the core can do goes to a command file
 * there: kernel/ptext.h is the other side.  user/sys/irqstat.c is the smallest example. */
#ifndef SYS_H
#define SYS_H
#include "klib.h"
#include "r3apps.h"
#include "vfs.h"
#include "dvsys.h"

/* The whole text file, with a NUL behind it: kmfree() it.  0 and *err when it cannot be read. */
char *sys_text(const char *path, int *err);
/* The next line of a text, without its newline; 0 at the end:  for (char *p = text, *l; (l = sys_line(&p)); ) */
char *sys_line(char **p);
/* Split a line at every sep (' ' or '\t') into at most max fields, the last one keeps the rest; how many.
 * The fields after the last one are "" so a short line needs no checks. */
int   sys_split(char *line, int sep, char **field, int max);
/* One command for a command file of the core; it waits until the command is done.  0 or -errno; what the core
 * printed is in *answer either way (kmfree() it; 0 only when the file could not be opened: sys_missing).
 * answer may be 0 when the caller does not want it. */
int   sys_command(const char *path, const char *line, char **answer);
/* path could not be opened (err): says so and returns the exit status 1.  (An older core, which has the command built
 * in, never gets here: main.c hands the command back to it.) */
int   sys_missing(int argc, char **argv, const char *path, int err);
/* storage.c: what a volume's first sectors say: its type (ext4 xfs ntfs vfat), UUID (NTFS's serial number, FAT's) and label
 * (label may be 0).  0, or -1 when it is none of these */
int   vol_probe(const char *dev, char *type, char *uuid, char *label);
void  sys_flush(void);                  /* p_printf is buffered: out with it (at exit and before p_dprintf it goes by itself) */
#endif
