/* ptext.h -- text files and command files in /proc: the core's side of the system commands.  The commands
 * themselves are ring-3 programs: user/sys/ (/usr/bin/dvsys).
 *
 *   static void irqs_text(struct ptext *t) { ptext_printf(t, "%s %u\n", name, count); }
 *   static struct ptext_file irqs = { "/proc/irqs", irqs_text, 0, 0 };
 *   ptext_add(&irqs, 0);                          an add-on passes itself as the owner: its files go with it
 *
 * text() runs when an open file is first read: every open file is one consistent snapshot, of any length.
 * A file with cmd() is a command file too: a program opens it read-write and writes one line; cmd() runs, and
 * what it prints is what the same open file reads next.  cmd() returns 0 (done) or -errno; what it printed is
 * there either way.  sys_command() in user/sys/sys_lib.c is the program's side.
 *  own_task 0: cmd() runs inside the write, which returns its result.
 *  own_task 1: for what loads, unloads or patches code (it may be the Linux layer the write came through) and
 *              what must stay on CPU 0: cmd() runs in a kernel task of its own on CPU 0.  The write returns at
 *              once, reads say -EAGAIN until cmd() is done, and its error comes where the text ends.
 * Print facts, one thing a line, fields split by blanks (by tabs where a field may hold blanks); headings,
 * columns and units belong to the ring-3 program. */
#ifndef PTEXT_H
#define PTEXT_H
#include <stdint.h>
#include <stddef.h>
struct module;
struct ptext;
struct ptext_file {
    const char *path;                                /* "/proc/irqs" */
    void (*text)(struct ptext *t);                   /* 0: nothing to read but a command's answer */
    int (*cmd)(struct ptext *t, char *line);         /* 0: read only.  line: without the newline, may be changed */
    int own_task;
    struct module *owner;                            /* ptext_add's */
};
int  ptext_add(struct ptext_file *f, struct module *owner);     /* *f must stay valid.  0, -EEXIST, ... */
void ptext_printf(struct ptext *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* A command's words: split line at blanks into at most max, the last one keeps the rest; how many.  The words
 * after the last one are "". */
int  ptext_words(char *line, char **word, int max);
/* A command whose work is an add-on's (modcmd.h): its file, and what stands between its words */
#define MODCMD_DIR "/proc/cmd/"
#define MODCMD_SEP '\x1f'
#endif
