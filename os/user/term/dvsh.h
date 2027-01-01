/* dvsh.h -- the ring-3 dvsh (the shell and the commands in one
 * program).  A command's /usr/bin file is a stub that starts with DVSH_STUB;
 * dvsh runs the command its name says. */
#pragma once
#include "proc.h"
#define DVSH_STUB "#!/usr/bin/dvsh -A"
int dvsh_run(const struct proc_prog *p, int argc, char **argv);
int devctl(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* pshim.c: how much of the stack is left; main calls p_stack_init first.
 * The recursive parts stop (with a message) when less than this is left. */
void p_stack_init(int argc, char **argv);
long p_stack_left(void);
#define SH_STACK_RESERVE (1l << 20)       /* sh_exec, the parser, the expansions */
#define RX_STACK_RESERVE (256l << 10)     /* the regex matcher (grep, sed, expr) */
/* regex.c: 1 (once) when an rx_exec since the last call gave up because the
 * match went too deep for the stack (it answered "no match") */
int rx_too_deep(void);
