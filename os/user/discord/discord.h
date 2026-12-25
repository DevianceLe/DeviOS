/* discord.h -- dv-discord, the starter of Discord's own Linux app in DeviOS: dc_main.c starts it behind the
 * fence, dc_get.c fetches Discord's own installer, dc_link.c is about web links, dc_pulse.c is the sound of its calls, dc_wl.c the two or three words it says
 * to the desktop */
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
void link_open(const char *url);                        /* outside the fence: looks where it leads and hands it to Firefox */

int  wl_join(void);                                     /* a connection to the desktop with dv_session_v1: its fd, or -1 */
void wl_leave(void);
int  wl_ask(int op, const char *sig, ...);              /* a request of dv_session_v1; 0: it is through */
int  wl_open_event(char *url, size_t cap);              /* what has come: 1 an address, 0 nothing, -1 the desktop is gone */
#endif
