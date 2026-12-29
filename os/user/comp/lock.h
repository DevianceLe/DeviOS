/* lock.h -- the sign-in screen and the lock in dv-compositor (lock.c; docs/accounts.md) */
#ifndef COMP_LOCK_H
#define COMP_LOCK_H
struct input_event;
struct dv_pollfd;
struct ui_layer;

#define LK_LOCK 10                                /* its layer: over everything (ui_priv.h's LK_* end at 9) */
extern int lock_is_on;                            /* 1: only the lock's picture is composed, nobody gets input */
static inline int lock_on(void) { return lock_is_on; }
void lock_relayout(void);                         /* multimon: the canvas changed size: the lock's picture again */
void lock_start(void);                            /* before HELLO: login screen, still locked, or open */
void lock_restarted(void);                        /* not the first compositor of this start: no waiting for the picture */
int  lock_ready(void);                            /* 0: the first picture is not there yet (a bounded wait) */
int  lock_drawn(void);                            /* the lock has its picture, or the desktop is open */
void lock_now(const char *why);
int  lock_wanted(void);                           /* there is something to lock with (dv-login or a password) */
void lock_input(const struct input_event *ev);    /* wm_route's events while it is on */
void lock_keys(void);                             /* keys wait in /dev/dvlock */
void lock_activity(void);                         /* a key, the pointer, a film: the idle time starts again */
void lock_tick(void);
int  lock_poll_fds(struct dv_pollfd *p, int max);
int  lock_wait_ms(void);
void lock_suspend(int on);                        /* the kernel's rescue screen has the display */
struct ui_layer *lock_layer(void);
struct ui_rect;

/* wm.c */
extern int wm_blank_on;                           /* black, no pointer, until input or "unblank" */
void wm_blank(int on, const char *why);
void wm_lock(int on);                             /* ends drags, menus, grabs; the focus goes, and comes back */
void wm_lock_damage(int x, int y, int w, int h);
int  wm_lock_busy(void);                          /* windows that are open */
/* wl_input.h */
void wl_lock(void);
void wl_unlock(void);
#endif
