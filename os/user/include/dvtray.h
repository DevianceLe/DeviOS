/* dvtray.h -- a program's own icon in the taskbar's tray (bottom right, beside the clock): the numbers the three parts share.
 *
 * THE WAY.  A program (Discord's stayer, user/discord/dc_tray.c: the StatusNotifierWatcher on Discord's session bus) gives dv-compositor its
 * icon, tooltip and menu through the Wayland global dv_tray_v1 (user/comp/wl_tray.h).  dv-compositor sends each item to dv-shell as the
 * event SHE_APPTRAY (through the kernel's relay, WMQ_SHEV, which passes any event as it is); dv-shell draws it in the tray
 * (user/shell/sh_taskbar.c) and shows its menu as its own popup.  A click goes back as SHQ_WOP with the op SH_WOP_TRAY (the kernel relays
 * SHQ_WOP as it is), and dv-compositor tells the program with an event of dv_tray_v1.  No new number in the kernel: an older kernel relays
 * both, an older shell leaves SHE_APPTRAY out, an older compositor leaves SH_WOP_TRAY out (wm_shell_op does not know it).
 *
 * dv_tray_v1, version 1 (a fenced client gets it only when it is a package's own, fence_known: Discord; DeviBuilder's apps do not):
 *   requests
 *     0 destroy ()                                 all its items go
 *     1 set (uint key, uint state, string tip)     an item (key: the program's own number), made or changed; state DVT_ST_*; tip: its tooltip
 *     2 icon (uint key, uint w, uint h, uint offset, array px)   the icon's pixels, 0xAARRGGBB as uint32 little-endian, row by row, in pieces
 *                                                  (a Wayland message is 4096 bytes at most): offset in bytes; shown when the last byte came.
 *                                                  w, h: 1..DVT_ICON_MAX; w 0: no icon of its own (the package's picture is drawn)
 *     3 menu (uint key, array entries)             its menu: entries of { uint cmd, uint flags (DVT_MI_*), uint len, label[len] padded to 4 }
 *                                                  (len counts the label's NUL; a separator has len 0); at most DVT_MENU_MAX bytes
 *     4 remove (uint key)
 *   events
 *     0 activate (uint key, int x, int y)          a left click (x, y: where on the screen, screen pixels)
 *     1 secondary (uint key, int x, int y)         a middle click
 *     2 context (uint key, int x, int y)           a right click: the menu is shown by then, when it has one
 *     3 pick (uint key, uint cmd)                  an entry of its menu was chosen
 *
 * SHE_APPTRAY (dv-compositor -> dv-shell), one item:  u32 id (the compositor's number), u32 state (0: gone), u32 w, h, char tip[64], char app[48]
 *   (the package's id: its picture when there are no pixels), u32 menu_len, the menu's entries (menu_len bytes, as in `menu`), then w * h u32 pixels.
 * SHQ_WOP with op SH_WOP_TRAY (dv-shell -> dv-compositor):  u32 win = the item's id, op, x = DVT_CL_*, y = the entry's cmd (DVT_CL_PICK),
 *   w, h = where the click was, screen pixels.
 *
 * NOTHING OF THE PROGRAM'S IS LOGGED: no tooltip, no label (dv-shell's menu marker leaves the words out for a tray menu). */
#ifndef DVTRAY_H
#define DVTRAY_H

#define DVT_NAME      "dv_tray_v1"
#define DVT_ICON_MAX  32                    /* pixels a side: the tray draws 24 logical pixels, 32 at the larger scales */
#define DVT_TIP_MAX   64
#define DVT_MENU_MAX  2048
#define DVT_ITEMS     8                     /* of all programs together; a fenced client 2 */
#define DVT_MENU_ITEMS 40                   /* entries dv-shell shows */

enum { DVT_RQ_DESTROY = 0, DVT_RQ_SET = 1, DVT_RQ_ICON = 2, DVT_RQ_MENU = 3, DVT_RQ_REMOVE = 4 };
enum { DVT_EV_ACTIVATE = 0, DVT_EV_SECONDARY = 1, DVT_EV_CONTEXT = 2, DVT_EV_PICK = 3 };

#define DVT_ST_GONE      0
#define DVT_ST_SHOWN     1                  /* bits */
#define DVT_ST_ATTENTION 2                  /* it wants to be looked at (StatusNotifierItem's NeedsAttention): a dot */
#define DVT_ST_MENU      4                  /* a left click shows the menu too (ItemIsMenu) */

#define DVT_MI_DISABLED  1
#define DVT_MI_CHECKED   2
#define DVT_MI_SEP       4

/* the shell's side, numbers after kernel/devshell.h's own (SHE_OUTPUTS 120, SH_WOP_TABHIDE 10) */
#define SHE_APPTRAY      121
#define SH_WOP_TRAY      11
#define SHE_APPTRAY_HEAD (16 + 64 + 48 + 4)
#define DVT_CL_ACTIVATE  1
#define DVT_CL_SECONDARY 2
#define DVT_CL_CONTEXT   3
#define DVT_CL_PICK      4
/* multimon-taskbar: SHE_OUTPUTS' word after its list (an older dv-compositor sends none): SH_OUTS_TASKBARS, the work area of every
 * output leaves room for a taskbar of the shell at its foot once the shell has one there (dv-shell then makes one on every monitor) */
#define SH_OUTS_TASKBARS 1
#endif
