/* modcmd.h -- a command that an add-on brings along.
 *
 *   MODCMD(sensors, sensors_main)                 in the add-on's source
 *   ptext_add(&sensors_file, self);               when it starts; the file /proc/cmd/sensors goes with the add-on
 *
 * The program is ring 3 (user/sys/addon.c, /usr/bin/sensors, which also has the text of --help): it writes its words
 * to /proc/cmd/NAME, and main() runs inside that write, in the calling program's own process.  So what it prints
 * with p_printf goes to that program's output as it comes, p_signal_pending() sees its signals, and the exit status
 * is the answer the program reads back.  Meant for what only the add-on can do; plain facts are better off in a text
 * file (ptext.h) that a program words. */
#ifndef MODCMD_H
#define MODCMD_H
#include "klib.h"
#include "ptext.h"
static __attribute__((unused)) int modcmd_run(struct ptext *t, char *line, int (*fn)(int, char **))
{
    char *w[17], *end = line + strlen(line);
    int n = 0;
    for (char *p = line; p && n < 16; p = p ? p + 1 : 0) {
        w[n++] = p;
        if ((p = strchr(p, MODCMD_SEP))) *p = 0;
    }
    w[n] = 0;
    int rc = fn(n, w);
    memset(line, 0, (size_t)(end - line));      /* it may have held a password */
    ptext_printf(t, "%d\n", rc);
    return 0;
}
#define MODCMD(name, fn) \
    static int name##_cmd(struct ptext *t, char *line) { return modcmd_run(t, line, fn); } \
    static struct ptext_file name##_file = { MODCMD_DIR #name, 0, name##_cmd, 0, 0 };
#endif
