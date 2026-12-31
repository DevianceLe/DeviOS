/* dvprint.h -- "print this file" for any DeviOS program (package print, docs/printing.md).
 *
 *   #include "dvprint.h"
 *   if (ui_print_available()) ... show a Print button ...
 *   ui_print_file("/home/user/Documents/letter.pdf");   0, or -ENOENT when printing is not installed
 *
 * It starts `dv-print --dialog FILE` on its own (a new session, not the caller's child: the window outlives the program that
 * asked, and nothing waits for it).  The print window picks the printer, copies, pages, sides, colour and paper and follows the
 * job.  dv-print takes PDF, text, JPEG, PNG, GIF and BMP files.  Header only, so that no other program or add-on changes with it. */
#ifndef DVPRINT_H
#define DVPRINT_H
#include "dvsys.h"

#define DVPRINT_BIN "/usr/bin/dv-print"

static inline int ui_print_available(void)
{
    int fd = dv_open(DVPRINT_BIN, DV_O_CLOEXEC, 0);
    if (fd < 0) return 0;
    dv_close(fd);
    return 1;
}
static inline int ui_print_file(const char *path)
{
    if (!path || !*path) return -22;                               /* EINVAL */
    if (!ui_print_available()) return -2;                          /* ENOENT */
    long pid = dv_syscall(57 /* fork */, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (!pid) {
        dv_syscall(112 /* setsid */, 0, 0, 0, 0, 0, 0);
        if (dv_syscall(57, 0, 0, 0, 0, 0, 0)) dv_exit_group(0);    /* the middle one goes at once: no zombie is left */
        int nul = dv_open("/dev/null", 2, 0);
        if (nul >= 0) dv_syscall(33 /* dup2 */, nul, 0, 0, 0, 0, 0);
        const char *av[] = { DVPRINT_BIN, "--dialog", path, 0 };
        dv_syscall(59 /* execve */, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    int st = 0;
    while (dv_syscall(61 /* wait4 */, pid, (long)&st, 0, 0, 0, 0) == -4 /* EINTR */) { }
    return 0;
}
#endif
