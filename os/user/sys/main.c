/* main.c -- /usr/bin/dvsys, the system commands that were built into the kernel, as one
 * ring-3 program (busybox style): cmds.h has them all, sys.h what they are written with.  /usr/bin/<command> is a
 * stub (cmd-stub, "#!/usr/bin/dvsys"); `dvsys COMMAND [ARGS]` and a link of that name work too.  Package pkg-sys,
 * mk/sys.mk (`make dvsys`), build.dv's step `sys`. */
#include "sys.h"

#define SYS_CMD(name, fn, summary, usage) int fn(int argc, char **argv);
#include "cmds.h"
#undef SYS_CMD
static const struct proc_prog cmds[] = {
#define SYS_CMD(name, fn, summary, usage) { name, fn, summary, usage },
#include "cmds.h"
#undef SYS_CMD
};
#define NCMDS ((int)(sizeof cmds / sizeof cmds[0]))

static char *base(char *p)
{
    char *b = strrchr(p, '/');
    return b ? b + 1 : p;
}
/* A core of before the move has the command built in and not what the program here asks the core for: it runs the
 * core's own (new programs on the previous core: an update that is half done, a new core whose first start failed). */
static void built_in(char **argv)
{
    char p[80], b[16] = "";
    ksnprintf(p, sizeof p, "/bin/%s", argv[0]);
    int fd = dv_open(p, DV_O_CLOEXEC, 0);
    if (fd < 0) return;
    dv_read(fd, b, sizeof b - 1);
    dv_close(fd);
    if (!strncmp(b, "#!native ", 9)) dv_syscall(59, (long)p, (long)argv, (long)dv_environ, 0, 0, 0);     /* execve */
}
int main(int argc, char **argv)
{
    /* the stub: argv = /usr/bin/dvsys /usr/bin/lsblk ARGS; by hand: dvsys lsblk ARGS; a link: lsblk ARGS */
    if (argc > 0 && !strcmp(base(argv[0]), "dvsys")) { argc--; argv++; }
    if (argc < 1 || !strcmp(argv[0], "--help") || !strcmp(argv[0], "--list")) {
        if (argc < 1 || argv[0][2] == 'h') p_printf("usage: dvsys COMMAND [ARGS]\nThe commands:\n");
        for (int i = 0; i < NCMDS; i++) p_printf("%-12s %s\n", cmds[i].name, cmds[i].summary);
        sys_flush();
        return argc < 1 ? 2 : 0;
    }
    argv[0] = base(argv[0]);
    for (int i = 0; i < NCMDS; i++) {
        if (strcmp(argv[0], cmds[i].name)) continue;
        int rc = 0;
        built_in(argv);
        if (argc > 1 && !strcmp(argv[1], "--help") && cmds[i].usage) p_printf("%s", cmds[i].usage);
        else rc = cmds[i].main(argc, argv);
        sys_flush();
        return rc;
    }
    p_dprintf(2, "dvsys: %s: not one of its commands (dvsys --list)\n", argv[0]);
    return 127;
}
