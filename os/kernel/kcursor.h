/* kcursor.h -- the kernel's mouse pointer (kcursor.c) */
#ifndef KCURSOR_H
#define KCURSOR_H
void kcursor_init(void);
void kcursor_move(int x, int y);           /* where the pointer is (from the input events) */
void kcursor_pos(int *x, int *y);
void kcursor_set(int shape);               /* 0 arrow 1 I-beam 2 cross 3 resize-h 4 resize-v 5 busy, -1 hidden */
int  kcursor_shape_of(int ui_cursor);      /* UI_CURSOR_* -> shape */
void kcursor_enable(int on);               /* off while the intro or a full-screen status owns the screen */
void kcursor_update(void);                 /* show it where it is now */
void kcursor_after_present(int x, int y, int w, int h);   /* a present covered it: draw it again */
/* devfb's present with the pointer kept on the screen (desk add-on only): begin, each rectangle, end(any returned 1) */
void kcursor_present_begin(void);
int  kcursor_present_rect(int x, int y, int w, int h, int in_frame);
void kcursor_present_end(int hit);
#endif
