/* ui_clip.h -- the clipboard of the toolkit's programs, shared with every other
 * program over Wayland (user/libdvui/ui_clip.c). */
#ifndef UI_CLIP_H
#define UI_CLIP_H
#include "dvwl.h"

/* where the two clipboard protocols differ: wl_data_device (0 below), and ext-data-control for a program without a
 * window of its own (dv-chat, apps/chat/chat_clip.c).  Opcodes; the rest is the same in both */
struct ui_clip_ops { uint32_t set_selection, ev_selection, ev_send, ev_cancelled, receive, offer_destroy; };

/* ui_clipboard_set/get (ui.h) stay the calls to use.  Before ui_clip_start, and with a compositor that has no
 * clipboard, they work as they always did: inside this program only.
 *   mgr     the bound wl_data_device_manager (0: nothing happens)
 *   ops     0: wl_data_device
 *   serial  where the serial of the last key or click stands
 *   watch / unwatch   the program's loop (ui_watch_fd's meaning): a long text goes out as the reader takes it */
void ui_clip_start(struct dvwl_conn *c, struct dvwl_obj *mgr, struct dvwl_obj *seat, const struct ui_clip_ops *ops,
                   const uint32_t *serial,
                   int (*watch)(int fd, int events, void (*cb)(int fd, int revents, void *arg), void *arg),
                   void (*unwatch)(int fd));
void ui_clip_stop(void);            /* the connection is gone: as before ui_clip_start, with the text copied here kept */
int  ui_clip_has_text(void);        /* is there something to paste?  Asks no other program */
#endif
