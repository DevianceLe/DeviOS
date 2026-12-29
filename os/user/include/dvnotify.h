/* dvnotify.h -- the desktop's notifications socket: dv-shell serves it (user/shell/sh_note.c), dv-notify and devios-restart use it (user/notify).
 * dv-shell is the desktop of whoever is
 * signed in, so a notice sent here is on the screen that is in use.  Each record, both ways, is a u32 length (little endian)
 * and that many bytes: NUL-ended words.
 *
 *  To dv-shell                                         From dv-shell
 *   show KEY LEVEL SECONDS TITLE BODY [BUTTON [BUTTON]]  ok KEY            (it is on the screen, or in the list only)
 *        KEY: the sender's own name for it: a second        click KEY N        (button N, 0 or 1, was pressed)
 *        show with the same KEY changes it where it is.     closed KEY WHY     (1 its time was up, 2 the owner closed it,
 *        LEVEL: info, warning or error.  SECONDS: how long                      3 the sender asked)
 *        it stays; 0: until it is closed.  With buttons it
 *        is the connection's: it goes when the connection ends.
 *   close KEY
 *
 * A record longer than NV_MAX ends the connection.  Texts are cut to the toast's sizes (title 63, body 255, a button 31 bytes). */
#ifndef DVNOTIFY_H
#define DVNOTIFY_H

#define NV_SOCK      "/run/dv-notify.sock"
#define NV_MAX       1024
#define NV_HISTORY   50                     /* the tray's list of past notifications */

enum { NV_INFO = 0, NV_WARNING = 1, NV_ERROR = 2 };
enum { NV_EXPIRED = 1, NV_DISMISSED = 2, NV_CLOSED = 3 };

#endif
