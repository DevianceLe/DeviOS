/* shells.h -- GNU bash as the default shell (shells.c).
 * The built-in shell is the native program "dvsh" (/bin/dvsh); /bin/sh and
 * /bin/bash are synthetic links; the Terminal asks shells_pick() which shell
 * to start and falls back to /bin/dvsh; the Rescue Terminal always runs dvsh. */
#ifndef SHELLS_H
#define SHELLS_H
#include <stddef.h>

#define SHELLS_DVSH "/bin/dvsh"

void shells_ready(void);             /* once, on first use: /bin/dvsh, the /bin/sh and /bin/bash links, /dev/fd/N */
void shells_home_skel(void);         /* /etc/skel/dot.X -> /home/user/.X when missing */
int  shells_pick(char *out, size_t cap);   /* term.shell=, /etc/deviance/shell, /bin/bash */

#endif
