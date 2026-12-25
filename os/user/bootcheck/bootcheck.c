/* bootcheck.c -- the boot's proof that ring 3 works.
 *
 * The kernel runs /usr/bin/devios-bootcheck once at every boot
 * (kernel/desktop.c) as an ordinary process: a static ELF64 program on the
 * Linux system calls, built by the OS's own compiler with compiler/runtime.c.
 * It writes a file, reads it back and prints one line (stdout is the log,
 * through /dev/applog).  Exit status 0 makes the kernel log the release tool's
 * test-boot marker "loader: returned code=0"; anything else is a failure.
 * It replaces the old i386 loader stub. */
#include "rt.h"

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    static const char msg[] = "ring 3 ok";
    const char *tmp = "/tmp/.bootcheck";
    char *back = 0;
    unsigned long n = 0;
    int pid = rt_getpid();
    if (pid <= 1) { rt_puts(1, "bootcheck: bad pid\n"); return 2; }
    if (rt_write_all(tmp, msg, sizeof msg - 1) || rt_read_all(tmp, &back, &n) ||
        n != sizeof msg - 1 || rt_memcmp(back, msg, n)) {
        rt_puts(1, "bootcheck: file round trip failed\n");
        return 3;
    }
    rt_unlink(tmp);
    rt_puts(1, "bootcheck: ring 3 up, pid ");
    rt_putnum(1, pid);
    rt_puts(1, ", file round trip ok\n");
    return 0;
}
