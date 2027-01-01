/* dvsh.c -- /usr/bin/dvsh, the POSIX shell and the system's
 * commands (ls, cat, grep, ps ...) as one ring-3 program.
 *
 *   dvsh [sh options]          the shell (also as "sh", "-dvsh", "-sh")
 *   NAME args                  through a link or copy named NAME
 *   dvsh -A /usr/bin/NAME args a "#!/usr/bin/dvsh -A" stub (what the kernel
 *                              runs for /usr/bin/NAME): the command NAME
 *   dvsh --list                the commands, one a line
 *
 * The commands register with proc_register as they did in the kernel; the
 * table here is dvsh's own (pshim.c has the process calls). */
#include "r3apps.h"
#include "dvsh.h"
#include "dvsys.h"

#define MAXPROGS 128
static const struct proc_prog *progs[MAXPROGS];
static int nprogs;

int proc_register(const struct proc_prog *p)
{
    if (proc_find_prog(p->name)) return -EEXIST;
    if (nprogs >= MAXPROGS) return -ENOSPC;
    progs[nprogs++] = p;
    return 0;
}
int proc_unregister(const struct proc_prog *p)
{
    for (int i = 0; i < nprogs; i++)
        if (progs[i] == p) { progs[i] = progs[--nprogs]; return 0; }
    return -ENOENT;
}
const struct proc_prog *proc_find_prog(const char *name)
{
    for (int i = 0; i < nprogs; i++) if (!strcmp(progs[i]->name, name)) return progs[i];
    return 0;
}
int proc_prog_count(void) { return nprogs; }
const struct proc_prog *proc_prog_at(int i) { return i >= 0 && i < nprogs ? progs[i] : 0; }

int dvsh_run(const struct proc_prog *p, int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--help") && p->usage && p->main != sh_main) {
        p_write(1, p->usage, strlen(p->usage));
        return 0;
    }
    return p->main(argc, argv);
}

static const char *base_of(const char *s)
{
    const char *b = strrchr(s, '/');
    b = b ? b + 1 : s;
    while (*b == '-') b++;                   /* a login shell's "-dvsh" */
    return b;
}

int main(int argc, char **argv)
{
    p_stack_init(argc, argv);
    sh_register();
    cmd_file_register();
    cmd_text_register();
    cmd_sys_register();
    const char *me = argc > 0 && argv[0] ? base_of(argv[0]) : "dvsh";
    if (argc >= 3 && !strcmp(argv[1], "-A")) {           /* the stub: dvsh -A /usr/bin/NAME args */
        const struct proc_prog *p = proc_find_prog(base_of(argv[2]));
        if (!p) { p_dprintf(2, "dvsh: %s: not one of dvsh's commands\n", argv[2]); return 127; }
        argv[2] = (char *)base_of(argv[2]);
        return dvsh_run(p, argc - 2, argv + 2);
    }
    if (argc == 2 && !strcmp(argv[1], "--list")) {
        for (int i = 0; i < nprogs; i++) p_printf("%s\n", progs[i]->name);
        return 0;
    }
    if (strcmp(me, "dvsh") && strcmp(me, "sh")) {
        const struct proc_prog *p = proc_find_prog(me);
        if (p) return dvsh_run(p, argc, argv);
    }
    return sh_main(argc, argv);
}
