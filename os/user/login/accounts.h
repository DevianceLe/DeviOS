/* accounts.h -- the accounts of this computer (docs/accounts.md).  Shared by dv-compositor (the sign-in screen and the
 * lock), dv-login (which draws them), dv-session (the session of the account that signed in), dv-shell (Sign out,
 * Switch account) and Settings > Accounts.
 *
 * /etc/devios/accounts, one line per account, '#' starts a comment:
 *     NAME:UID:ADMIN:HOME:SCALE:PASSWORD[:PICTURE]
 *     user:1000:yes:/home/user:100:none
 *     sam:1001:no:/home/sam:175:first:photo
 * ADMIN yes or no; SCALE 100..200 in steps of 25 (the account's display size, per cent); PASSWORD one of
 *     none   no password: Enter signs in (the computers that sign in by themselves)
 *     first  set on first sign-in: the account's user chooses one, typed twice, the first time
 *     set    a password is set (its scrypt line is /var/lib/dv-login/pw-UID, login_auth.h)
 *     renew  a password is set, and after it is typed its user chooses a new one
 * PICTURE (may be left out) the account's round picture: one of DeviOS's drawn ones (login_pic_ids: horizon, peaks,
 * waves, orbit, leaf, letter), or "photo": ACCT_PICDIR/NAME.png (or .jpg), shown as a circle cut from its middle square.
 * Left out: the sign-in screen's own picture (login.conf). A photo is never named in the log, nor shipped in a release.
 * With no file there is one account, "user" (uid 1000, admin, no password, 100%) whose home is /home/user, the home of
 * every DeviOS before accounts: nothing moves on a computer that never had the file.
 *
 * The account that signed in: /run/devios/account ("UID NAME HOME SCALE ADMIN\n", written by dv-compositor at the
 * sign-in, removed at the sign-out) and its scale in /run/devios/scale ("175\n", mode 644, the scaling contract).
 * Account names are never logged: the log says "account 2" (its place in the file, from 1). */
#ifndef DV_ACCOUNTS_H
#define DV_ACCOUNTS_H
#include <stdint.h>
#include <stddef.h>

#define ACCT_FILE   "/etc/devios/accounts"
#define ACCT_RUNDIR "/run/devios"
#define ACCT_RUN    ACCT_RUNDIR "/account"
#define ACCT_SCALE  ACCT_RUNDIR "/scale"
#define ACCT_MAX    12
#define ACCT_NAME   32
#define ACCT_HOME   96
#define ACCT_OLD_HOME "/home/user"          /* the implicit account's home */
#define ACCT_PICDIR "/etc/devios/accounts.d"  /* the accounts' photos: NAME.png (Settings writes its middle square, 512 x 512) */
#define ACCT_PIC    16

enum { AP_NONE, AP_FIRST, AP_SET, AP_RENEW };

struct acct {
    char name[ACCT_NAME];
    int uid, admin, scale, pw;               /* pw: AP_* */
    char home[ACCT_HOME];
    char pic[ACCT_PIC];                      /* "" (login.conf's), a login_pic_ids id, or "photo" */
};

int  acct_load(struct acct *a, int max);     /* how many (at least 1: the implicit one when there is no file) */
int  acct_has_file(void);                    /* 1: /etc/devios/accounts exists */
int  acct_save(const struct acct *a, int n); /* the whole file, on the disk when it returns; 0 or -errno */
int  acct_find(const struct acct *a, int n, const char *name);    /* its index or -1 */
int  acct_find_uid(const struct acct *a, int n, int uid);
int  acct_name_ok(const char *s);            /* a-z, 0-9, '-', '_', starts with a letter, at most 31 */
int  acct_scale_fix(int s);                  /* to 100..200 in steps of 25 */
int  acct_next_uid(const struct acct *a, int n);
const char *acct_pw_word(int pw);            /* "none", "first", "set", "renew" */

int  acct_current(struct acct *out);         /* the account that signed in: 0, or -ENOENT */
int  acct_signed_in(const struct acct *a);   /* writes /run/devios/account and /run/devios/scale */
int  acct_signed_out(void);
int  acct_scale_put(int pct);                /* /run/devios/scale, "175\n", mode 644 */
int  acct_scale_set_current(int pct);        /* the account on the screen: its line, /run/devios/account and scale; -ENOENT no file */
int  acct_home_make(const struct acct *a);   /* the home and its folders, owned by the account (chown) */
/* a file of the account: HOME/.config/devios/NAME (dir made when make_dir) */
void acct_conf_path(const struct acct *a, const char *name, char *out, size_t cap);
int  acct_signin_pending(void);              /* 1: an accounts file and nobody signed in yet */
/* With an accounts file: /etc/passwd and /etc/group name its accounts (their uid, home; wheel = the administrators,
 * users = all) in place of data/etc's "user"; a release's copy is put right at the next start or sign-in.  No file:
 * nothing changes.  0 or -errno */
int  acct_etc_sync(void);
/* the account's photo, ACCT_PICDIR/NAME.png or .jpg: 0 and its path, else -ENOENT */
int  acct_photo_path(const struct acct *a, char *out, size_t cap);
/* what login_pic_render draws for it: the photo's path, its drawn picture's id, else dflt (login.conf's picture) */
const char *acct_picture(const struct acct *a, const char *dflt, char *buf, size_t cap);
int  acct_photo_put(const struct acct *a, const void *png, size_t n);  /* ACCT_PICDIR/NAME.png (any .jpg goes): 0 or -errno */
int  acct_photo_drop(const struct acct *a);                            /* its photo off the disk: how many files went */
#endif
