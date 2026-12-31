/* discord.h -- dv-discord, the starter of Discord's own Linux app in DeviOS (docs/discord.md, package app-discord): dc_main.c starts it behind the
 * fence, dc_get.c fetches Discord's own installer, dc_link.c is about web links, dc_pulse.c is the sound of its calls, dc_wl.c the two or three words it says to the desktop */
#ifndef DISCORD_H
#define DISCORD_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"
#include "fence.h"

#define DC_HOME   "/home/user/.config/discord"          /* Discord's own folder: the app, its updates, what it remembers.  It may write there */
#define DC_START  DC_HOME "/starter"                    /* Discord's installer, from its package for Debian */
#define DC_LOADS  "/home/user/Downloads"                /* the one other folder it sees */
#define DC_TMP    "/home/user/.cache/discord"
#define DC_SOUND  DC_TMP "/sound"                       /* the socket of the sound server for its calls (dc_pulse.c) */
#define DC_OURS   "/var/lib/devios/discord"             /* its picture for the taskbar lies here: Discord cannot write there, so it cannot take another one */
#define DC_LIB    "/usr/lib/discord"                    /* this program once more, as xdg-open, and the sound card's description */
#define DC_VER    "1.0.176"
#define DC_URL    "https://stable.dl2.discordapp.net/apps/linux/" DC_VER "/discord-" DC_VER ".deb"
#define DC_SIZE   4646178
#define DC_MEM_MB 65536                                 /* what is mapped counts, used or not (docs/fence.md) */
#define DC_SHA    "732a5141ef8f2f05aeff5e9809c4ddfd6b4ca9b137bcb92369ac86247e6fce42"

int  dc_have(void);                                     /* the installer is there */
int  dc_get(const char *deb);                           /* fetches it (deb: takes this file), looks at its hash, unpacks it: 0, or it has said why not */
void dc_say(int bad, const char *fmt, ...) __attribute__((format(printf, 2, 3)));      /* a notice, and a line for whoever started this */
int  dc_run(char *const *av);                           /* a program of DeviOS's, waited for: its status */

int  snd_open(const char *path);                        /* inside the fence: PulseAudio's protocol for Discord's calls, at this socket: 0 or -errno */
void snd_step(int ms);                                  /* serves it once, after waiting ms at most */

int  link_ask(const char *url);                         /* inside the fence, as xdg-open: asks the desktop for it */
const char *link_bad(const char *url, char *host, size_t cap);     /* 0: an address on the internet by the look of it, and its host; else what is wrong */
void link_open(const char *url);                        /* outside the fence: looks where it leads and hands it to the web browser */

/* screen-share (docs/screen-sharing.md): dc_bus.c, the session bus of Discord's processes, served by the stayer; dc_portal.c, the desktop portal's
 * ScreenCast on it, with dv-compositor's dv_cast_v1 behind it */
#define DC_BUS    DC_TMP "/bus"                         /* the bus's socket: DBUS_SESSION_BUS_ADDRESS for Discord */
#define BUS_POLL  16                                    /* the fds bus_fds gives at most */
struct dbr { const uint8_t *b; uint32_t n, at; int bad; };     /* reading a message's body: bad, and every read after it gives 0 or "" */
struct dbw { uint8_t b[8192]; uint32_t n; int bad; };   /* writing one */
struct dbm { int type, flags; uint32_t serial, reply, nfds, from; const char *path, *iface, *member, *err, *dest, *sender, *sig; };   /* from: the client */
int  bus_open(const char *path);                        /* 0 or -errno: then Discord gets no bus, as before */
int  bus_fds(struct dv_pollfd *q, int cap);             /* the stayer's wait: its fds (and the portal's) */
void bus_ready(const struct dv_pollfd *q, int n);       /* ... after it: serves them */
void bus_return(const struct dbm *m, const char *sig, const struct dbw *body, int fd);  /* an answer to a call; fd: one that goes with it (then it is the bus's), or -1 */
void bus_error(const struct dbm *m, const char *name, const char *text);
void bus_signal(uint32_t to, const char *path, const char *iface, const char *member, const char *sig, const struct dbw *body);   /* from the portal, to that client */
const char *bus_name(uint32_t client, char *b, size_t cap);  /* its unique name, :1.N */
void dbr_pad(struct dbr *r, uint32_t a);
uint32_t dbr_u8(struct dbr *r);
uint32_t dbr_u32(struct dbr *r);
const char *dbr_str(struct dbr *r);                     /* s and o */
const char *dbr_sig(struct dbr *r);
const char *dbr_skip(struct dbr *r, const char *sig, int depth);
void dbr_dict(struct dbr *r, void (*f)(void *d, const char *key, const char *vsig, struct dbr *v), void *d);    /* an a{sv} */
void dbw_pad(struct dbw *w, uint32_t a);
void dbw_u8(struct dbw *w, uint32_t v);
void dbw_u32(struct dbw *w, uint32_t v);                /* u, i, b, h */
void dbw_str(struct dbw *w, const char *s);             /* s and o */
void dbw_sig(struct dbw *w, const char *s);
uint32_t dbw_arr(struct dbw *w, char elem);             /* an array of elem: then its items, then dbw_arr_end with what this gave */
void dbw_arr_end(struct dbw *w, uint32_t at, char elem);
void dbw_entry(struct dbw *w, const char *key, const char *vsig);  /* an {sv} of an a{sv}: its value follows */
void portal_call(const struct dbm *m, struct dbr *body);     /* a call for org.freedesktop.portal.Desktop */
void portal_gone(uint32_t client);                      /* that client has gone: its sessions end */
int  portal_fds(struct dv_pollfd *q, int cap);
void portal_ready(const struct dv_pollfd *q, int n);
void notif_call(const struct dbm *m, struct dbr *body);     /* dc_notify.c: a call for org.freedesktop.Notifications */
void notif_tick(void);
void notif_gone(uint32_t client);
uint32_t bus_call(uint32_t to, const char *path, const char *iface, const char *member, const char *sig, const struct dbw *body);   /* its serial; 0 */
/* dc_tray.c: Discord's icon in the taskbar's tray -- the StatusNotifierWatcher on the bus, and dv-compositor's dv_tray_v1 behind it (dvtray.h) */
int  tray_there(void);                                  /* dv-compositor has a tray for it: the watcher is on the bus */
void tray_call(const struct dbm *m, struct dbr *body);  /* a call for org.kde.StatusNotifierWatcher */
void tray_reply(const struct dbm *m, struct dbr *body); /* an answer from a client (only the tray asks them) */
void tray_signal(const struct dbm *m, struct dbr *body);     /* a signal of a client's */
void tray_released(uint32_t client, const char *name);  /* it gave a name up: an item's, its icon goes */
void tray_gone(uint32_t client);
int  tray_fds(struct dv_pollfd *q, int cap);
void tray_ready(const struct dv_pollfd *q, int n);
int  tray_activate(void);                               /* discord-one: Discord shows its window, as after a left click on its icon; 0: it has none */

int  wl_join(void);                                     /* a connection to the desktop with dv_session_v1: its fd, or -1 */
void wl_leave(void);
int  wl_ask(int op, const char *sig, ...);              /* a request of dv_session_v1; 0: it is through */
int  wl_open_event(char *url, size_t cap);              /* what has come: 1 an address, 0 nothing, -1 the desktop is gone */
int  wl_session_ver(void);                              /* DC_SESSION_V2/V3 builds: the version of dv_session_v1 joined (3: show_fence, 7), 0 none */
#endif
