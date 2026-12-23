/* icons.h -- the desktop's icons: the file /usr/share/icons/devios-ui.dvi
 * (package data-fonts), written by tools/mkicons.py; all of it original
 * DeviOS artwork.  a file the toolkit loads
 * (ui_gfx.c gfx_icons_init), no longer compiled into the kernel.
 *
 * Icon numbers are ui.h's UI_ICON_* (0..25) followed by the desktop's own
 * extras (ICON_X_*).  Each icon is stored at 48 and 16 pixels as indexes into
 * the shared palette (0xAARRGGBB, index 0 = transparent), run-length coded as
 * (count, index) byte pairs, rows top to bottom.  The toolkit decodes them at
 * start-up and derives 24 and 32 from 48; without the file every icon is a
 * plain rounded tile.
 *
 * The file (little-endian): "DVIC", u32 version (1), u32 icons (ICON_TOTAL),
 * u32 stream bytes; u32 palette[256]; struct icon_src[icons]; the streams.
 * "Symbolic" icons (arrows, power, search, volume) are drawn in white and
 * tinted with the theme's text colour when drawn. */
#ifndef ICONS_H
#define ICONS_H
#include <stdint.h>

#define ICON_X_GALLERY   26
#define ICON_X_TRASH     27
#define ICON_X_UP        28
#define ICON_X_NEWFOLDER 29
#define ICON_X_POWER     30
#define ICON_X_RESTART   31
#define ICON_X_SEARCH    32
#define ICON_X_LOGO      33
#define ICON_TOTAL       34

#define ICON_PACK_PATH "/usr/share/icons/devios-ui.dvi"

struct icon_src {
    uint32_t off48, off16;  /* run-length streams, from the first stream byte */
};

#endif
