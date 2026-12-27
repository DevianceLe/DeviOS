/* login_bg.h -- the sign-in screen's moving sky (login_bg.c), for dv-login's painter (dv_login.c). */
#ifndef LOGIN_BG_H
#define LOGIN_BG_H
#include <stdint.h>
#include "ui.h"

#define LBG_FRAME_MS 33                 /* 30 frames a second at most */
#define LBG_RECTS    18                 /* = LP_N - 1: what one LM_DAMAGE carries besides their union (lock_proto.h) */

struct lbg_list { int n; struct ui_rect r[LBG_RECTS]; };

int  lbg_init(int w, int h, int horizon);           /* the still scene and the moving parts; 0 when it is there */
void lbg_add(struct lbg_list *l, struct ui_rect r); /* r to the list; close or overlapping ones become one */
void lbg_step(uint64_t now_ms, struct lbg_list *l); /* one frame on: what changed goes to l */
/* r of the screen into out: the sky, and over it the widgets, drawn once on black (on_black) and once on white
 * (on_white): where the two agree the widget hides the sky, where they differ the sky shows through by that much */
void lbg_compose(uint32_t *out, const uint32_t *on_black, const uint32_t *on_white, const struct ui_rect *r);
/* machine-color: the rows [y0, y1) of the widgets dy lower, cut at y1, at alpha a (0..256); the other widgets at b */
void lbg_rise(int dy, int a, int y0, int y1, int b);
#endif
