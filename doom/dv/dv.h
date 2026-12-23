/* dv.h -- between Doom's I_ calls (dv_io.c) and what shows it: the window (dv-doom.c), or the headless
 * test on the PC (test/DeviOS/host.c). */
#ifndef DV_DOOM_H
#define DV_DOOM_H
#include <stdint.h>
#include <stddef.h>

#define DV_W 320
#define DV_H 200

/* what the platform gives */
void     dv_open_window(const char *title);
uint32_t dv_ms(void);                           /* game time in ms: stands still while the window is out of focus */
void     dv_wait(int ms);                       /* sleeps that long, taking events meanwhile */
void     dv_show(const uint8_t *px, const uint32_t *pal, int newpal);   /* 320x200, colours 0xRRGGBB */
void    *dv_map_file(const char *path, size_t *len);    /* the whole file in memory, private and writable; 0 = none */

/* what it calls: evdev key codes and buttons (0 left, 1 right, 2 middle) */
void dv_key(int code, int down);
void dv_button(int b, int down);
void dv_motion(int dx);
void dv_point(int x, int y);                     /* the pointer, in the 320x200 picture */
void dv_release_all(void);                      /* the focus went: nothing is held any more */

int  dv_in_play(void);                          /* a level is being played and no menu is open */
int  dv_standing_still(void);                   /* paused, or a menu over a single player's game: few frames do */
void doomgeneric_Tick(void);
void D_DoomMain(void);
void I_Quit(void);
#endif
