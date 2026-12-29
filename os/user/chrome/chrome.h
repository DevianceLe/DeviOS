/* chrome.h -- dv-chrome, the starter of Google Chrome in DeviOS (docs/chrome.md, package app-chrome): cr_main.c starts it behind the fence for the account
 * that asks, cr_repo.c brings Chrome from Google's own repository and keeps it new, cr_pgp.c checks Google's signature on that repository.
 * Shared with dv-discord: user/discord/dc_wl.c (notices) and dc_pulse.c (the PulseAudio server behind the fence). */
#ifndef CHROME_H
#define CHROME_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"
#include "fence.h"

#define CR_PROGS   "/usr/lib/google-chrome"             /* Chrome itself, one folder for each version (CR_PROGS/159.0.8154.112/chrome): only dv-chrome writes here */
#define CR_STATE   "/var/lib/devios/chrome"             /* which version is current, when Google was last asked, Chrome's picture for the taskbar */
#define CR_VERSION CR_STATE "/version"
#define CR_CHECKED CR_STATE "/checked"                  /* UNIX time of the last look at Google's repository, and the Date of its Release that was taken */
#define CR_BUSY    CR_STATE "/busy"                     /* a fetch is on: its pid */
#define CR_ICON    CR_STATE "/chrome.png"
#define CR_LIB     "/usr/lib/dv-chrome"                 /* fonts.conf, schemas/, alsa.conf: what the package brings for Chrome */
#define CR_REPO    "https://dl.google.com/linux/chrome/deb/"
#define CR_PKG     "google-chrome-stable"
#define CR_DAY     86400
#define CR_MEM_MB  65536                                /* what is mapped counts, used or not (docs/fence.md) */

/* the account's folders: HOME/.config/google-chrome (Chrome's profile), HOME/Downloads, HOME/.cache/google-chrome */
struct cr_home { char home[200], prof[256], loads[256], tmp[256], sound[256], user[64]; };

void cr_say(int bad, const char *fmt, ...) __attribute__((format(printf, 2, 3)));      /* a notice, and a line for whoever started this */
int  cr_run(char *const *av);                                   /* a program of DeviOS's, waited for: its status */
int  cr_current(char *ver, size_t cap);                         /* the version that is installed and whole: 0, else -ENOENT */
int  cr_due(void);                                              /* 1: Google's repository was not asked for a day */
int  cr_update(const char *deb, int quiet);                     /* asks Google's repository, and installs a newer Chrome: 0 done (or nothing new), else 1 (it has said why) */
void cr_tidy(void);                                             /* takes away versions that are not current and that no process runs */
const char *cr_pgp_check(const uint8_t *msg, size_t n, const uint8_t *sig, size_t slen);      /* 0: one of Google's keys signed msg; else why not */

int  wl_join(void);                                             /* user/discord/dc_wl.c */
void wl_leave(void);
int  wl_ask(int op, const char *sig, ...);
int  snd_open(const char *path);                                /* user/discord/dc_pulse.c */
void snd_step(int ms);
#endif
