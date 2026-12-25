/* panic_mod.c -- THE MODULE panic (panic.ko): the panic screen
 * and the start's half of the crash reports, out of the core.
 *
 * One module built from these files, which it includes:
 *   panicscr.c       the screen: the drawing left, what happened right
 *   panic_art.c      the owner's drawing (generated from tools/art/panic.png)
 *   panic_font.c     the screen's fonts (tools/mkpanicfont.py)
 *   crashrec_boot.c  reports and clears the crash the last boot saved, and
 *                    finds where this boot may save one
 *
 * WHERE IT COMES FROM: the core's own image (bootmods.h), loaded by name right
 * after the log is up (kern.c), so a panic before the drive is there has its
 * screen too.  WITHOUT IT the core shows the same facts as plain text and
 * the report still goes to the log and to RAM (panicops.h, panic.c). */
#include "module.h"
#include "panicscr.c"
#include "panic_art.c"
#include "panic_font.c"
#include "crashrec_boot.c"

static const struct panic_ops p_ops = {
    .size = sizeof (struct panic_ops),
    .screen = draw_screen,
    .bottom = bottom_line,
    .boot = crashrec_boot,
};

static int p_init(struct module *self) { return panic_ops_register(self, &p_ops); }

MOD_INFO_BEGIN("panic", "1.0", "the panic screen, and the last boot's crash report")
    .init = p_init,
MOD_INFO_END
