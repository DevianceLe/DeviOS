/* comp_sess.h -- the sessions of the accounts signed in at once, in dv-compositor (comp_sess.c; docs/accounts.md).
 * Each window belongs to the session that was on the screen when its program connected (Wayland) or when it was
 * opened (the kernel's and dv-session's windows).  The windows of a session that is not on the screen are hidden: not
 * composed, never under the pointer, never focused, hidden in the taskbar's list. */
#ifndef COMP_SESS_H
#define COMP_SESS_H
struct ui_window;
extern int csess_cur;                           /* the uid of the session on the screen; 0 before any sign-in */
extern int csess_creating;                      /* wl_server.c: the session of the client that makes a window now */
void csess_tag(struct ui_window *w);            /* ui_window_open */
int  csess_of(const struct ui_window *w);
int  csess_hides(const struct ui_window *w);    /* 1: it is another session's */
void csess_show(int uid);                       /* that session goes on the screen */
void csess_end(int uid);                        /* its windows are asked to close (Sign out) */
void csess_tick(void);
#endif
