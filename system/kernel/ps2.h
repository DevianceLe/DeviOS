/* ps2.h -- the 8042 PS/2 keyboard and mouse (an input.h producer), plus the
 * round-2 calls the base desktop loop still uses. */
#ifndef PS2_H
#define PS2_H
#include <stdint.h>

struct input_event;

/* input_init calls this once: controller, keyboard, IntelliMouse; logs
 * "input: ps2 keyboard" and "input: ps2 mouse ...". */
void ps2_bringup(void);
/* Move every waiting 8042 byte into the input queue (a kloop poller). */
int  ps2_drain(void *arg);

/* ---- round 2 (base desktop.c) ---- */
int  ps2_init(void);                 /* = ps2_bringup(); returns 1 if a mouse answered */
uint32_t ps2_poll(void);             /* drain + one round-2 key code (0 = none) */
void ps2_idle(void);                 /* hlt unless input or tasks are waiting */
uint32_t ps2_legacy_code(const struct input_event *ev);   /* the round-2 code of an event, or 0 */

extern int  mouse_x, mouse_y;        /* mirrors of the input.h pointer */
extern int  mouse_left;              /* 1 while the left button is held */
#endif
