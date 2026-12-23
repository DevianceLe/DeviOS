/* vga.h -- 32-bit true-color framebuffer : mode set-up, the back
 * buffer, presenting, and a little plain drawing for early boot.  Stage 2
 * (anim.asm) puts the machine in VBE mode 0x143 (800x600x32); vga_init then
 * switches the Bochs/QEMU display adapter to VGA_WANT_W x VGA_WANT_H through
 * its DISPI registers, falling back to 800x600.  Every pixel is a 0x00RRGGBB
 * dword. */
#ifndef VGA_H
#define VGA_H
#include <stdint.h>
#include "font.h"

#define VGA_WANT_W 1920      /* the resolution vga_init asks for */
#define VGA_WANT_H 1080
#define VGA_MAX_W  1920      /* buffers are sized for this */
#define VGA_MAX_H  1080

extern int vga_w;        /* current framebuffer width  */
extern int vga_h;        /* current framebuffer height */
extern int vga_scale;    /* font pixel scale: 2 at 800x600, 3 at 1080p (more on the splash) */

void vga_init(void);
uint32_t *vga_fb(void);
void vga_px(int x, int y, uint32_t c);
void vga_rect(int x, int y, int w, int h, uint32_t c);
void vga_frame(int x, int y, int w, int h, uint32_t c);
/* Text.  y is the top of the line box (font->line_h tall); the return value
 * is the x just past the text.  vga_text/vga_textw use the interface font. */
int  vga_textf(const struct font *f, int x, int y, const char *s, uint32_t fg);
int  vga_textwf(const struct font *f, const char *s);
int  vga_text(int x, int y, const char *s, uint32_t fg);
int  vga_textw(const char *s);
void vga_blit(const uint32_t *src, int w, int h, int dx, int dy);
void vga_flip(void);                          /* whole back buffer -> screen */
void vga_present_rect(int x, int y, int w, int h);   /* one rectangle of it */
void vga_draw_on_screen(int on);              /* 1: draw on screen, 0: back buffer */
const uint32_t *vga_backbuf(void);            /* the composed scene (vga_w per row), for net.c */
uint32_t vga_mix(uint32_t under, uint32_t over, int a);   /* blend, a = 0..256 */

uint32_t *vga_backbuf_rw(void);
int vga_fb_pitch(void);
int vga_dispi_mode(void);     /* 1 when the mode is QEMU's DISPI one (vga.c set it) */

/* Without one, everything above works exactly as before (copies into the VBE framebuffer). With one,
 * presenting is double-buffered: a frame's rectangles are copied into the off-screen buffer the driver hands
 * out (begin), which vga.c first brings up to date with the previous frame's rectangles, and the driver
 * flips the display to it on the next vblank (end). vga_fb() is always the buffer on screen (the panic
 * screen draws there). The driver may also own a hardware cursor plane: then the window manager stops
 * drawing the pointer. A driver whose begin fails is dropped (back to the VBE framebuffer). */
struct vga_driver {
    const char *name;
    /* the buffer to draw the next frame into (off screen; waits for the
     * previous flip to land), or 0 on failure (the driver has put the
     * display back on its first buffer, which is the VBE framebuffer).
     * begin/end 0: no page flips (a cursor-plane-only driver). */
    uint32_t *(*begin)(void);
    void (*end)(uint32_t *buf);          /* show buf from the next vblank */
    /* the hardware pointer: image (w x h ARGB, not premultiplied), hot spot
     * and position on screen; 0 when shown, < 0 when there is none */
    int (*cursor)(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y);
    /* optional: copy a rectangle of the composed back buffer into buf (from
     * begin) with a copy engine; 0 = queued (done before end shows buf),
     * non-zero = the caller copies it with the CPU */
    int (*copy)(uint32_t *buf, int x, int y, int w, int h);
};
void vga_set_driver(const struct vga_driver *d);   /* 0: back to plain VBE */
const struct vga_driver *vga_driver(void);
int vga_driver_in_module(void);   /* 1 when the driver is a module's (call its ops on CPU 0 only) */
/* a display driver in a module (amdgpu).  Its ops are
 * called through the module's guard (mod_call): when it crashes in one, or
 * goes away for any reason, the driver is dropped and the VBE framebuffer
 * presents again (modular-contract 1.2 item 5).  To leave on purpose, the
 * driver puts the VBE framebuffer back on screen and calls vga_set_driver(0). */
struct module;
void vga_attach(const struct vga_driver *d, struct module *owner);
/* A module that crashes cannot put the VBE framebuffer back itself, so after
 * vga_attach it hands the core the register writes that do (scanout address,
 * cursor plane off): vga.c writes them, in order, if the driver is dropped
 * because its module crashed or went without stopping it.  At most
 * VGA_RESTORE_MAX; n = 0 clears; vga_attach and vga_set_driver clear them. */
#define VGA_RESTORE_MAX 6
void vga_set_restore(volatile uint32_t *const *reg, const uint32_t *val, int n);
/* a copy engine for the compositor (amdgpu's SDMA with gpu.compose_sdma=1; off by default).
 * copy queues one rectangle of an identity-mapped RAM block (src, sbytes long, spitch pixels a row) from
 * (sx, sy) into the back buffer at (dx, dy): 0 queued, < 0 not (the compositor copies it itself).  sync
 * starts what was queued and waits for it: 0 done, < 0 failed (the compositor redraws those rectangles
 * and stops using the engine).  Called on the compositor's CPU (its worker AP, or CPU 0); 0 = none;
 * dropped with its module (after wm_worker_wait). */
struct vga_blit_op { const uint32_t *src; uint32_t sbytes; int spitch, sx, sy, dx, dy, w, h; };
struct vga_blitter {
    const char *name;
    int (*copy)(const struct vga_blit_op *op);
    int (*sync)(void);
};
void vga_set_blitter(const struct vga_blitter *b, struct module *owner);
const struct vga_blitter *vga_blitter(void);
int  vga_blit_copy(const struct vga_blit_op *op);     /* the compositor's calls: guarded on CPU 0 */
int  vga_blit_sync(void);
/* The backlight (Settings' Brightness slider, the brightness keys): get
 * returns percent or < 0 (none), set 0 or -errno.  ops 0 = none.  Dropped
 * with its module. */
struct backlight_ops { int (*get)(void); int (*set)(int percent); };
void backlight_register(const struct backlight_ops *ops, struct module *owner);
int  backlight_get(void);                         /* percent, or -1 without a backlight driver */
int  backlight_set(int percent);                  /* 0, or -ENODEV / the driver's error */
/* The window manager brackets one frame's vga_present_rect calls with these
 * (a present outside a bracket is a frame of its own).  begin returns 1 when
 * a frame was opened (call end), 0 without a driver. */
int  vga_present_begin(void);
void vga_present_end(void);
/* The pointer through the driver's cursor plane: 1 when it is shown there
 * (the caller draws nothing), 0 when the caller must draw it itself. */
int  vga_hw_cursor(const uint32_t *argb, int w, int h, int hx, int hy, int x, int y);
#endif
