/* simple.h -- an account's own desktop settings, among them the Simple desktop.
 * Shared by dv-shell (Home, the taskbar, the Start menu, the title bars), dv-compositor (the corner text, the lock, the
 * pointer), dv-session (the browser for web links), Settings (Accounts, and the short list of settings in Simple mode).
 *
 * HOME/.config/devios/desktop.conf of the account, "key=value" lines, '#' starts a comment; nothing in it, or no file:
 *     simple=0|1          the Simple desktop (default 0: the desktop as it always was)
 *     lock_after_min=N    the lock after N minutes unused, 0 never; not there: the computer's (login.conf)
 *     pointer=PCT         the pointer's size, 100..300 per cent; 0 or not there: 200 in the Simple desktop, else the
 *                         kernel's pointer as always
 *     browser=ID,ID       the program for web links and web tiles: the first of these apps that is installed ("chrome"
 *                         is any app whose id has chrome in it); not there: links as always, tiles chrome,firefox,browser
 *     assistant=chat      DeviBuilder is hidden for this account (its button beside Start, its Start-menu entries); the
 *                         Help chat (dv-builder --chat) stands there instead.  Not there: DeviBuilder as always
 *     tile=LABEL|KIND|TARGET[|ARG]
 *                         a Home tile, in order; KIND web (TARGET a web address), app (TARGET an app id, ARG what it
 *                         opens; ~ is the home), help (the Help pages).  No tile line: the default tiles (sd_defaults)
 *     icon=LABEL|app|ID[|WHAT]   or   icon=LABEL|web|ADDRESS[|PICTURE]
 *                         a desktop icon of the usual desktop, in order; any icon line replaces the default icons.  web
 *                         opens in the browser above; PICTURE is play, search or globe (not there: from the address)
 * Nothing in it is ever logged: the log says "account N" and how many tiles. */
#ifndef DV_SIMPLE_H
#define DV_SIMPLE_H
#include <stdint.h>
#include <stddef.h>

#define SD_NAME   "desktop.conf"
#define SD_TILES  12
#define SD_LABEL  32
#define SD_TARGET 200
#define SD_ICONS  10
enum { SDT_APP, SDT_WEB, SDT_HELP };
enum { SDA_BUILDER, SDA_CHAT };              /* assistant=: DeviBuilder (not there), or the Help chat */

struct sd_tile {
    char label[SD_LABEL];
    int kind;                                /* SDT_* */
    char target[SD_TARGET];                  /* web address or app id */
    char arg[96];                            /* app: what it opens ("~/Pictures"), may be empty */
};
struct sd_conf {
    int simple;
    int lock_min;                            /* -1: not set here */
    int pointer;                             /* 0: automatic */
    char browser[64];                        /* "" not set */
    int assistant;                           /* SDA_*: who helps this account */
    int ntiles, tiles_set;                   /* tiles_set: the file lists its own tiles */
    struct sd_tile t[SD_TILES];
    int nicons;                              /* 0: the usual desktop's own icons */
    struct sd_tile ic[SD_ICONS];             /* SDT_APP or SDT_WEB (arg: the picture) */
};

void sd_defaults(struct sd_conf *c);                          /* simple 0, the default tiles */
int  sd_load_home(const char *home, struct sd_conf *c);       /* 0, or -errno with the defaults */
int  sd_load_current(struct sd_conf *c, char *home, size_t cap);   /* the account on the screen (/run/devios/account,
                                                                      else the home of a computer without accounts) */
int  sd_save_home(const char *home, const struct sd_conf *c); /* the whole file; 0 or -errno */
int  sd_pointer_pct(const struct sd_conf *c);                 /* 100 (the kernel's), or the size the compositor draws */
int  sd_tile_parse(const char *v, struct sd_tile *t);         /* "LABEL|KIND|TARGET[|ARG]": 0, or -EINVAL */
void sd_tile_text(const struct sd_tile *t, char *out, size_t cap);   /* the other way round */
const char *sd_kind_word(int kind);                           /* "app", "web", "help" */
#endif
