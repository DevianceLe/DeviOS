/* comp_out.h -- multimon: the screens dv-compositor shows the desktop on (docs/multi-monitor.md).
 *
 * The desktop is one canvas, the bounding box of every output's rectangle; each output shows its
 * rectangle of it.  Without a layout there is one output, the kernel's /dev/fb screen at 0,0, and
 * dv-compositor works exactly as before (it composes straight into the kernel's back buffer).
 *
 * A layout comes from comp.outputs= on the command line or /etc/devios/outputs.conf:
 * (on the command line the words are joined with ':', the outputs with ',')
 *     NAME WxH+X+Y [primary] [fb|fake] [mm=WxH] [hz=N]
 * one output a line (or ',' between them on the command line).  "fb" is the kernel's screen (the
 * firmware's picture, or a display add-on's first head through /dev/fb); its size has to be /dev/fb's.
 * "fake" is memory only: a second screen nobody sees, for tests on machines with one monitor.  The
 * shell (taskbar, Start menu, desktop icons) lives on the primary output, which is the fb one.
 * "dev" is a head of a display add-on (nvidia-heads.ko, /dev/nvheads): with comp_out_devs set (its heads are
 * up) the fb output is not needed (the firmware's picture is then on no monitor) and the primary may be any
 * output; the shell still draws at the canvas's 0,0 at the kernel's size (docs/multi-monitor.md).
 *
 * This file is plain geometry, with no system calls. */
#ifndef COMP_OUT_H
#define COMP_OUT_H
#include <stdint.h>

#define COMP_OUT_MAX 8

enum { OUT_FB = 0, OUT_FAKE = 1, OUT_DEV = 2 };   /* OUT_DEV: a display add-on's head (nvidia-heads.ko) */

struct comp_out {
    char name[16];          /* "DP-1", "HDMI-1"; wl_output's name */
    int x, y, w, h;         /* its rectangle of the canvas */
    int mm_w, mm_h;         /* physical size (0: from 96 dpi) */
    int mhz;                /* refresh in mHz (60000) */
    int primary;            /* the shell's output */
    int kind;               /* OUT_FB, OUT_FAKE, OUT_DEV */
    uint32_t *px;           /* OUT_FAKE: its pixels (w x h); OUT_FB: the kernel's back buffer; OUT_DEV: the head's picture */
    int stride;             /* pixels a row of px (0: w) */
    int dev;                /* OUT_DEV: the head's index in /dev/nvheads (-1: none, it stays dark) */
    int held;               /* OUT_DEV: the kernel has the head (NVH_HELD: a shutdown fades it): nothing is drawn there any more */
    int tb;                 /* multimon-taskbar: the shell has a taskbar at its foot too (comp_shell.c finds it from its layers) */
    uint64_t frames, rects; /* what was presented on it */
    uint64_t frames_rects;  /* rects when the add-on was last told */
};

extern struct comp_out comp_outs[COMP_OUT_MAX];
extern int comp_nout;
extern int comp_canvas_w, comp_canvas_h;
extern int comp_out_devs;   /* a display add-on's heads are up: dev outputs, no fb output needed */

/* the layout from text (lines or ','-separated); fb_w x fb_h is /dev/fb's size.  0: a layout of
 * more than one output is set; 1: none (one fb output at 0,0, the old way); < 0: refused (the
 * old way too; *why says what was wrong). */
int  comp_out_parse(const char *text, int fb_w, int fb_h, const char **why);
void comp_out_single(int fb_w, int fb_h);         /* the old way: one fb output */
/* without a layout but with n heads up: side by side in their order, the first the primary; 0, or < 0 */
struct comp_out_head { const char *name; int w, h, mhz, mm_w, mm_h; };
int  comp_out_auto(const struct comp_out_head *hd, int n, const char **why);
int  comp_out_multi(void);                        /* 1: the canvas is not /dev/fb's back buffer */

int  comp_out_at(int x, int y);                   /* the output under a point, or -1 (a gap) */
int  comp_out_primary(void);                      /* the index of the shell's output */
int  comp_out_fb(void);                           /* the index of the /dev/fb output */
/* the output a rectangle lies on most (none: the nearest, else the primary) */
int  comp_out_of_rect(int x, int y, int w, int h);
/* a point into the nearest output (a pointer must never sit in a gap of the canvas) */
void comp_out_clamp(int *x, int *y);
/* the output's rectangle; work = 1: without the shell's taskbar (tb_h at the foot of the primary, and of each output with tb) */
void comp_out_rect(int i, int work, int tb_h, int *x, int *y, int *w, int *h);

/* presenting: the part of (x, y, w, h) on output i, in canvas coordinates; 0 when they miss */
int  comp_out_clip(int i, int *x, int *y, int *w, int *h);
#endif
