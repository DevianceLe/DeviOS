/* introops.h -- the boot intro's look is an add-on of the core's own image,
 * intro.ko (kernel/addons/boot/intro_mod.c, the drawing in universe.c).
 *
 * THE CORE KEEPS (intro.c) the player: the animation clock, the frame on CPU 0
 * until an AP is free and on that AP after it, the hand-over to the desktop's
 * first frame, the test holds, the caption's letters, the progress it is told,
 * and the shutdown and status screens' words.  Without intro.ko (or with
 * modules.blacklist=intro) it shows a plain teal sky with the progress line.
 *
 * THE ADD-ON draws: every frame of the intro, the transition into the desktop,
 * and the scene behind the shutdown and status screens.  A new look is a new
 * intro.ko: the core does not change (the boot bundle changes, which is no new
 * core; dv-software never restarts for it: the next start shows it).
 *
 * Calls: setup on CPU 0; prepare once a frame on one CPU; band for rows of
 * that frame, on several CPUs at once (it only reads what prepare made);
 * fade the same; rooted once on CPU 0 while the animation may run on an AP
 * (it hands its result over with one store).  None of them sleeps or locks. */
#ifndef INTROOPS_H
#define INTROOPS_H
#include <stdint.h>
#include <stddef.h>

struct intro_frame {
    int t;                      /* the animation's time, ms (the core's clock: holds and hurrying included) */
    int prog;                   /* the start's progress 0..1000 */
    int bar;                    /* 1: the progress line and the caption may show (0: the shutdown screen) */
    int still;                  /* 1: a still picture (the shutdown and status screens, a test hold): no motion, the final look */
    const uint32_t *cap;        /* the caption's letters: coverage in bits 16..23, cap_w x cap_h, or 0 */
    int cap_w, cap_h;
};

struct intro_ops {
    uint32_t size;                                          /* sizeof (struct intro_ops) */
    int  (*setup)(int w, int h);                            /* once for a screen size; 0: ready */
    void (*prepare)(const struct intro_frame *f);           /* once a frame, before its bands */
    void (*band)(uint32_t *buf, int y0, int y1);            /* rows [y0, y1) of that frame into buf (w x h) */
    void (*fade)(uint32_t *dst, int pitch, const uint32_t *from, const uint32_t *to, int y0, int y1, int k);
                                                            /* the hand-over: k 0..1024 is linear in time;
                                                             * at 1024 every pixel must be `to`'s */
    void (*rooted)(void);                                   /* the root is mounted: the look of what comes next */
    int reveal_ms;              /* the moment the startup sound may play from */
    int ready_ms;               /* the hand-over waits for this moment (played faster when the start is quicker) */
    int rest_ms;                /* the still scene: the shutdown and status screens draw this moment */
    int fade_ms;                /* how long the hand-over takes */
    int text_y;                 /* the shutdown and status screens' heading: its top, in 1/1000 of the height */
};

struct module;
int intro_ops_register(struct module *self, const struct intro_ops *o);    /* dropped when the module goes */

#endif
