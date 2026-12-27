/* shells.h -- the Terminal's shell (shells.c, part of dv-term).
 * The Terminal asks shells_pick() which shell to start and falls back to /bin/dvsh; the Rescue Terminal and the
 * kernel's rescue screen always run dvsh. */
#ifndef SHELLS_H
#define SHELLS_H
#include <stddef.h>

#define SHELLS_DVSH "/bin/dvsh"      /* /bin is /usr/bin (proc.c) */

void shells_home_skel(void);         /* /etc/skel/dot.X -> /home/user/.X when missing */
int  shells_pick(char *out, size_t cap);   /* term.shell=, /etc/deviance/shell, /bin/bash */

#endif
