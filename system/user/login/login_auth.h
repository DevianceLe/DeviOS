/* login_auth.h -- the accounts' passwords and the sign-in settings (docs/accounts.md).  Used by
 * dv-compositor (which decides), Settings > Accounts and Recovery.  Nothing here logs a password, its length or what is in the files. */
#ifndef LOGIN_AUTH_H
#define LOGIN_AUTH_H
#include <stdint.h>
#include <stddef.h>

#define LA_DIR      "/var/lib/dv-login"
#define LA_PWFMT    LA_DIR "/pw-%d"             /* an account's password (its uid) */
#define LA_TRYFMT   LA_DIR "/tries-%d"          /* its wrong tries */
#define LA_LOCKED   LA_DIR "/locked"            /* there while the screen is locked */
#define LA_CONF     "/etc/devios/login.conf"
#define LA_PROGRAM  "/usr/bin/dv-login"
#define LA_WAIT     "/tmp/.dv-login-wait"       /* nobody has signed in since the start: autostart waits */
#define LA_SOCK     "/run/dv-lock"              /* the compositor listens: "lock", "reload", "switch", "signout" */

#define LA_PW_MAX   128                         /* bytes */
#define LA_PW_MIN   4
#define LA_FREE     5                           /* wrong tries before the first wait */

/* an account's password: none, a good file, or one it should have whose file is not usable */
enum { LA_NONE, LA_SET, LA_DAMAGED };
struct la_rec { uint32_t logn, r, p; uint8_t salt[16], hash[32]; };

int  la_load(int uid, int should, struct la_rec *rec);   /* LA_*; should: the accounts file says it has one */
int  la_hash(const void *pw, size_t n, const struct la_rec *rec, uint8_t out[32]);   /* slow; any thread; -errno */
int  la_equal(const uint8_t *a, const uint8_t *b, size_t n);     /* constant time */
void la_wipe(void *p, size_t n);
int  la_set(int uid, const char *pw, size_t n);  /* a new password: 0 or -errno (nothing changed) */
int  la_remove(int uid);                        /* the password and the wrong tries */
int  la_tries(int uid);                         /* wrong tries so far; a damaged file counts as LA_FREE */
int  la_tries_put(int uid, int n);
int  la_wait_s(int tries);                      /* how long to wait after so many */
int  la_mark(const char *path, int on);         /* an empty file, there or not, on the disk when this returns */
int  la_scrypt(const void *pw, size_t n, const void *salt, size_t sn, uint32_t logn, uint32_t r, uint32_t p,
               uint8_t *out, size_t outn);
/* an account's password state after a new password: set (and the accounts file says so) */
int  la_set_account(int uid, const char *pw, size_t n);

/* /etc/devios/login.conf: name=value lines.  login.at_start=1 shows the sign-in screen at the start (off: account 1
 * signs in by itself, as every DeviOS did); login.scale= the sign-in screen's size (100..200); login.idle_url= a web
 * page it shows after 30 s without input; login.multi=1 lets several accounts be signed in at once (Switch account keeps
 * the session); lock_after_min= the lock after so long unused (only with a password) */
struct la_conf { char picture[128]; int at_start; int scale; int lock_min; int multi; char idle_url[256];
                 char deflt[32]; char autoname[32]; };
/* login.default=NAME: the account the sign-in screen has chosen when it shows (Enter goes to its password);
 * login.auto=NAME: the account that signs in by itself at the start, with no screen (empty: nobody; with
 * login.at_start=0 and no login.auto, account 1 signs in by itself, as before).  la_conf_pick: the index in a[0..n)
 * of the account the sign-in screen chooses first (default, else auto; -1: none); la_conf_auto: of the account that
 * signs in by itself (-1: the sign-in screen); both need accounts.h */
struct acct;
int la_conf_pick(const struct la_conf *c, const struct acct *a, int n);
int la_conf_auto(const struct la_conf *c, const struct acct *a, int n);
void la_conf_load(struct la_conf *c);           /* the defaults for what is not there */
int  la_conf_save(const struct la_conf *c);
int  la_hostname(char *out, size_t cap);        /* /etc/hostname's first line, as written ("DeviOS" without it) */

int  la_ask(const char *what);                  /* to the compositor's socket; 0 or -errno */
#endif
