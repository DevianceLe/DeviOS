/* dvsh.h -- the ring-3 dvsh (the shell and the commands in one
 * program).  A command's /usr/bin file is a stub that starts with DVSH_STUB;
 * dvsh runs the command its name says. */
#pragma once
#include "proc.h"
#define DVSH_STUB "#!/usr/bin/dvsh -A"
int dvsh_run(const struct proc_prog *p, int argc, char **argv);
int devctl(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
