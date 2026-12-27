/* lock_proto.h -- between dv-compositor (user/comp/lock.c, which holds the sign-in screen and the lock) and
 * `dv-login --screen W H`, its child, which draws them.  fd 0 is one stream socket both ways, fd 3 the picture: W * H
 * pixels (0x00RRGGBB), shared.  The painter never learns what was typed, only how many dots to draw.  Nothing it can
 * send opens the desktop.  The accounts' names it reads from /etc/devios/accounts itself (they are on the screen
 * anyway), in the same order as the compositor: `sel` and the LP_ACCT places are indexes into that file. */
#ifndef LOCK_PROTO_H
#define LOCK_PROTO_H
#include <stdint.h>

#define LOCK_ACCTS 12                             /* = ACCT_MAX */
/* the places on the screen: what the pointer is on, what Tab goes through */
enum { LP_NONE, LP_FIELD, LP_GO, LP_RESTART, LP_OFF, LP_LARGER, LP_BACK, LP_ACCT, LP_N = LP_ACCT + LOCK_ACCTS };
/* what the middle shows: the accounts to choose from; no password (Sign in); a password; its file is damaged; a new
 * password (set on first sign-in, or asked for); the new one again */
enum { LV_PICK, LV_NONE, LV_PASS, LV_DAMAGED, LV_NEW1, LV_NEW2 };
enum { LS_IDLE, LS_CHECKING, LS_WRONG, LS_WAIT, LS_OPENING, LS_SHORT, LS_DIFFER, LS_SAVING, LS_FAILED, LS_RENEW };

struct lock_view {                                /* compositor -> painter, whenever something changes */
    uint32_t seq;
    int32_t mode, state;                          /* LV_*, LS_* */
    int32_t dots, caps, wait_s;
    int32_t focus, hover, armed;                  /* LP_*; armed: pressed once, the next press does it */
    int32_t first;                                /* the sign-in screen (accounts to choose), not the lock of one */
    int32_t busy;                                 /* programs that are open behind it */
    int32_t sel;                                  /* the account at hand (index), -1 none */
    int32_t scale;                                /* the sign-in screen's size, per cent (Larger text) */
    int32_t idle;                                 /* 1: the web page of login.idle_url, full screen */
    int32_t others, other;                        /* accounts signed in besides this one; the first's index */
    uint32_t signed_in;                           /* bit i: account i is signed in */
    uint32_t gen;                                 /* the accounts file was read again */
    int32_t back;                                 /* there is a way back to the accounts (Back) */
};

enum { LM_READY = 1, LM_DAMAGE, LM_PLACES };
struct lock_rect { int32_t x, y, w, h; };
struct lock_msg {                                 /* painter -> compositor */
    uint32_t type, seq;                           /* LM_*; the newest view that is drawn */
    struct lock_rect r[LP_N];                     /* DAMAGE: r[0] all of it, r[1..] its parts (w 0: none); PLACES: each place's */
};
#endif
