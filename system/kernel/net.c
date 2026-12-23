/* Everything else is in net_if.c and the other net_*.c files. */
#include <stdint.h>
#include "klib.h"
#include "vga.h"
#include "net_priv.h"
#include "clock.h"           /* clock_ms for the stream's rate */

void net_screen_dirty(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
