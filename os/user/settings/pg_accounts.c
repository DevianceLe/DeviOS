/* pg_accounts.c -- Settings > Accounts: the accounts of this computer (user/login/accounts.h, docs/accounts.md), your own
 * password and display size, and the sign-in screen's settings (/etc/devios/login.conf, login_auth.h).
 *
 * Who is an administrator may change every account and the sign-in screen; anybody else sees their own password and
 * their own display size only.  Settings > Accounts never asks for another account's password: a new account, or one
 * that is asked for a new one, chooses it itself at its next sign-in (typed twice, on the sign-in screen).
 *
 * The log never has an account's name or a password: "settings: account 2 ..." (its place in /etc/devios/accounts). */
#include "set.h"
#include "../login/accounts.h"
#include "../login/login_auth.h"
#include "../login/login_pic.h"
#include "../login/simple.h"
#include "image.h"
uint8_t *app_kit_png(const uint32_t *px, int stride, int w, int h, int alpha, size_t *len);   /* apps/appkit/kit/app_png.c */

enum { ID_ME = 1, ID_MYPW, ID_MYSCALE, ID_ACC, ID_ADMIN, ID_SCALE, ID_ADD, ID_ATSTART, ID_LSCALE, ID_IDLE, ID_LOCKMIN, ID_MULTI, ID_DEFAULT,
       ID_PWKIND, ID_MYNOPW, ID_PIC, ID_PHOTO, ID_DRAWN, ID_SIMPLE, ID_ALOCK, ID_POINTER, ID_TILE, ID_TILEADD, ID_TILERESET };

static const char *const scales[] = { "100%", "125%", "150%", "175%", "200%" };
static const char *const lock_opts[] = { "Never", "After 5 minutes", "After 10 minutes", "After 15 minutes", "After 30 minutes", "After 1 hour" };
static const int lock_min[] = { 0, 5, 10, 15, 30, 60 };

static struct acct A[ACCT_MAX];
static int nA, me_i, me_admin, open_i = -1;

/* the accounts signed in now: /run/devios/sessions, "UID\n" each (the compositor's; the first is on the screen) */
#define SESSIONS ACCT_RUNDIR "/sessions"
static int signed_in(int uid)
{
    char *t = rd(SESSIONS, 4096);
    int yes = 0;
    for (char *l = t; l && *l && !yes; ) {
        char *e;
        long u = kstrtol(l, &e, 10);
        if (e != l && u == uid) yes = 1;
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(t);
    return yes;
}

static int scale_idx(int s) { return (acct_scale_fix(s) - 100) / 25; }
static const char *pw_text(int pw)
{
    return pw == AP_FIRST ? "Set on first sign-in" : pw == AP_SET ? "Password set" : pw == AP_RENEW ? "New password at next sign-in" : "No password";
}
/* the password choice of an account: what it has now, and what an administrator may turn it into (never another
 * account's password itself: that one is chosen on the sign-in screen) */
static const char *const pw_has[] = { "No password", "Password set", "New password at next sign-in" };
static const char *const pw_hasnt[] = { "No password", "Chosen at next sign-in" };
static int pw_kind(int pw) { return pw == AP_NONE ? 0 : pw == AP_RENEW ? 2 : 1; }  /* AP_FIRST: 1 of pw_hasnt */
static int pw_has_one(int pw) { return pw == AP_SET || pw == AP_RENEW; }
static int admins(void)
{
    int n = 0;
    for (int i = 0; i < nA; i++) n += A[i].admin;
    return n;
}

/* the accounts as they are now, who is signed in, and whether that one may change them */
static void load(void)
{
    struct acct cur;
    nA = acct_load(A, ACCT_MAX);
    me_i = -1;
    if (!acct_current(&cur)) me_i = acct_find_uid(A, nA, cur.uid);
    if (me_i < 0) {                                             /* nobody signed in (yet): the first account, an administrator */
        me_i = acct_find_uid(A, nA, 1000);
        if (me_i < 0) me_i = 0;
        me_admin = 1;
    } else me_admin = A[me_i].admin || !acct_has_file();
}
int accounts_admin(void) { load(); return me_admin; }           /* settings.c: the system pages */

static int store(const char *what, int i)
{
    char b[96];
    int rc = acct_save(A, nA);
    if (!rc) acct_etc_sync();                                   /* /etc/passwd and /etc/group name the accounts */
    ksnprintf(b, sizeof b, "account %d %s", i + 1, what);
    cmd_say(b, rc);
    return rc;
}

static int pw_drop(int i)                                       /* no password: one click on its picture signs it in */
{
    A[i].pw = AP_NONE;
    int rc = store("no password", i);
    if (!rc) la_remove(A[i].uid);
    return rc;
}

/* ------------------------------------------------------------ the account's picture: a drawn one, or a photo
 * (ACCT_PICDIR/NAME.png: the middle square of the file chosen, at most 512 x 512).  Neither the photo's folder nor its
 * name goes to the log: "settings: account 2 photo picture". */
#define PIC_S 64
static struct { char key[128]; int64_t mt; uint64_t sz; uint32_t px[PIC_S * PIC_S]; struct image im; } pc[ACCT_MAX];
static const char *photo_opts[8];
static struct acct ph_acct;                                     /* the account a photo is being made for (the job's copy) */
static char ph_path[VFS_PATH_MAX];
static int ph_busy, ph_uid;

static const struct image *pic_of(int i)                        /* its round picture, 64 x 64, made again when it changed */
{
    char pb[128], key[128];
    const char *p = acct_picture(&A[i], "letter", pb, sizeof pb);
    struct vfs_stat st;
    int64_t mt = 0;
    uint64_t sz = 0;
    if (p[0] == '/' && !vfs_stat(p, &st)) { mt = st.mtime; sz = st.size; }
    ksnprintf(key, sizeof key, "%s %s", p, A[i].name);         /* the letter is the name's */
    if (pc[i].im.px && !strcmp(pc[i].key, key) && pc[i].mt == mt && pc[i].sz == sz) return &pc[i].im;
    login_pic_render(pc[i].px, PIC_S, p, A[i].name);
    strlcpy(pc[i].key, key, sizeof pc[i].key);
    pc[i].mt = mt;
    pc[i].sz = sz;
    pc[i].im = (struct image){ .w = PIC_S, .h = PIC_S, .stride = PIC_S, .px = pc[i].px, .has_alpha = 1 };
    return &pc[i].im;
}

static void pic_rows(int i)                                     /* Picture, Choose a photo..., Use a drawn picture */
{
    char pb[128];
    struct acct *a = &A[i];
    int has = !acct_photo_path(a, pb, sizeof pb), sel = 0, n = 0;
    if (!photo_opts[0]) { photo_opts[0] = "Photo"; for (int k = 0; login_pic_names[k] && k < 7; k++) photo_opts[k + 1] = login_pic_names[k]; }
    while (login_pic_ids[n]) n++;
    if (has && !strcmp(a->pic, "photo")) sel = 0;
    else {
        const char *id = a->pic[0] && strcmp(a->pic, "photo") ? a->pic : "letter";
        int k = 0;
        while (login_pic_ids[k] && strcmp(login_pic_ids[k], id)) k++;
        if (!login_pic_ids[k]) k = n - 1;
        sel = k + has;
    }
    f_choice(ID_PIC, i, "Picture", "Shown round on the sign-in screen, in Switch account and in the Start menu.",
             has ? photo_opts : login_pic_names, n + has, sel);
    f_pic(pic_of(i));
    f_button(ID_PHOTO, i, "Choose a photo...", "A PNG or JPEG picture: its middle square is shown as a circle.", "Choose...");
    f_busy(ph_busy && ph_uid == a->uid);
    if (has) f_button(ID_DRAWN, i, "Use a drawn picture", "The photo is taken off this computer.", "Use");
}

static void photo_work(struct job *j)                           /* a thread of its own: a large JPEG takes a moment */
{
    struct image im, sc;
    memset(&sc, 0, sizeof sc);
    j->rc = image_load(ph_path, &im);
    la_wipe(ph_path, sizeof ph_path);
    if (j->rc) return;
    int m = im.w < im.h ? im.w : im.h, o = m > 512 ? 512 : m;
    if (m < 16) { image_free(&im); j->rc = -EINVAL; return; }
    struct image q = im;                                        /* the middle square */
    q.px = im.px + (size_t)((im.h - m) / 2) * (size_t)im.stride + (size_t)((im.w - m) / 2);
    q.w = q.h = m;
    j->rc = image_scale(&q, o, o, &sc);
    image_free(&im);
    if (j->rc) return;
    size_t len = 0;
    uint8_t *png = app_kit_png(sc.px, sc.stride, o, o, sc.has_alpha, &len);
    image_free(&sc);
    j->rc = png ? acct_photo_put(&ph_acct, png, len) : -ENOMEM;
    kmfree(png);
}

static void photo_done(struct job *j)
{
    ph_busy = 0;
    load();
    int i = acct_find_uid(A, nA, j->arg);
    if (j->rc || i < 0) {
        klog(KLOG_WARN, "settings: account %d photo picture not made (%s)", i + 1, kstrerror(j->rc ? j->rc : -ENOENT));
        ui_message_box(set_win, "Choose a photo", "That picture could not be used. Choose a PNG or JPEG photo.", UI_ICON_WARNING, 0, 0, 0);
    } else {
        strlcpy(A[i].pic, "photo", sizeof A[i].pic);
        store("photo picture", i);
    }
    form_refresh();
}

static void photo_chosen(const char *path, int uid)
{
    load();
    int i = acct_find_uid(A, nA, uid);
    if (i < 0 || ph_busy) return;
    ph_acct = A[i];
    strlcpy(ph_path, path, sizeof ph_path);
    ph_busy = 1;
    ph_uid = uid;
    if (job_work(photo_work, photo_done, uid) < 0) { ph_busy = 0; la_wipe(ph_path, sizeof ph_path); }
}

static void pic_event(int id, int i, int v)
{
    struct acct *a = &A[i];
    char pb[128], start[VFS_PATH_MAX];
    int has = !acct_photo_path(a, pb, sizeof pb);
    struct vfs_stat st;
    switch (id) {
    case ID_PIC:
        if (has && v == 0) strlcpy(a->pic, "photo", sizeof a->pic);
        else {
            int n = 0;
            while (login_pic_ids[n]) n++;
            v -= has;
            if (v < 0 || v >= n) return;
            strlcpy(a->pic, login_pic_ids[v], sizeof a->pic);
        }
        store(!strcmp(a->pic, "photo") ? "photo picture" : "drawn picture", i);
        return;
    case ID_PHOTO:
        ksnprintf(start, sizeof start, "%s/Pictures", a->home);
        if (vfs_stat(start, &st) || !S_ISDIR(st.mode)) strlcpy(start, a->home, sizeof start);
        ask_file("Choose a photo", start, "*.png;*.jpg;*.jpeg", photo_chosen, a->uid);
        return;
    case ID_DRAWN:
        acct_photo_drop(a);
        a->pic[0] = 0;
        store("drawn picture", i);
        return;
    }
}

/* ------------------------------------------------------------ a password: the current one, the new one twice */
static struct { ui_window *w; ui_widget *t[3]; int n, uid, place, busy; } pd;
static char pw_old[LA_PW_MAX + 1], pw_new[LA_PW_MAX + 1];
static size_t pw_new_n;
static int pw_need_old;

static void pw_wipe(void)
{
    la_wipe(pw_old, sizeof pw_old);
    la_wipe(pw_new, sizeof pw_new);
    pw_new_n = 0;
}

static void pw_work(struct job *j)                              /* a thread of its own: scrypt takes about 0.3 s */
{
    j->rc = 0;
    if (pw_need_old) {
        struct la_rec rec;
        uint8_t h[32];
        if (la_load(pd.uid, 1, &rec) != LA_SET) j->rc = -EIO;
        else if (la_hash(pw_old, strlen(pw_old), &rec, h)) j->rc = -EIO;
        else if (!la_equal(h, rec.hash, sizeof h)) j->rc = -EACCES;
        la_wipe(h, sizeof h);
        la_wipe(&rec, sizeof rec);
    }
    if (!j->rc) j->rc = la_set_account(pd.uid, pw_new, pw_new_n);
    pw_wipe();
}

static void pw_done(struct job *j)
{
    pd.busy = 0;
    if (j->rc == -EACCES) {
        klog(KLOG_NOTICE, "settings: password of account %d: the current one was wrong", pd.place);
        ui_message_box(set_win, "Password", "That is not your current password. Nothing was changed.", UI_ICON_WARNING, 0, 0, 0);
    } else if (j->rc) {
        klog(KLOG_WARN, "settings: password of account %d not changed (%s)", pd.place, kstrerror(j->rc));
        say_error("The password could not be changed.", j->rc);
    } else {
        klog(KLOG_NOTICE, "settings: password of account %d changed", pd.place);
        ui_message_box(set_win, "Password", "Your password is changed. Use it from the next sign-in or lock on.", UI_ICON_INFO, 0, 0, 0);
    }
    form_refresh();
}

static void pd_close(void)
{
    ui_window *w = pd.w;
    if (!w) return;
    for (int i = 0; i < pd.n; i++) if (pd.t[i]) ui_widget_set_text(pd.t[i], "");     /* no copy stays in the field */
    pd.w = 0;
    ui_window_close(w);
}

static void pd_ok(void)
{
    char a[LA_PW_MAX + 2], b[LA_PW_MAX + 2];
    int k = 0;
    pw_wipe();
    if (pw_need_old) ui_widget_text(pd.t[k++], pw_old, sizeof pw_old);
    int na = ui_widget_text(pd.t[k], a, sizeof a), nb = ui_widget_text(pd.t[k + 1], b, sizeof b);
    const char *why = 0;
    if (na < LA_PW_MIN) why = "A password has at least 4 characters.";
    else if (na > LA_PW_MAX) why = "That password is too long (128 characters at most).";
    else if (na != nb || !la_equal((const uint8_t *)a, (const uint8_t *)b, (size_t)na)) why = "The two new passwords are not the same.";
    if (!why) { memcpy(pw_new, a, (size_t)na); pw_new[na] = 0; pw_new_n = (size_t)na; }
    la_wipe(a, sizeof a);
    la_wipe(b, sizeof b);
    if (why) {                                                  /* the dialog stays: the new ones again */
        ui_widget_set_text(pd.t[k], "");
        ui_widget_set_text(pd.t[k + 1], "");
        ui_widget_focus(pd.t[k]);
        pw_wipe();
        ui_message_box(pd.w, "Password", why, UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    pd_close();
    pd.busy = 1;
    int rc = job_work(pw_work, pw_done, 0);
    if (rc) { pd.busy = 0; pw_wipe(); say_error("The password could not be changed.", rc); }
}

static int pd_event(const struct ui_event *ev)
{
    static const char *const old_l[] = { "Current password", "New password", "New password again" };
    static const char *const new_l[] = { "New password", "New password again" };
    if (ev->type == UI_EV_PAINT) {
        const struct font *f = ui_font(UI_FONT_BODY);
        const char *const *l = pw_need_old ? old_l : new_l;
        ui_text_box(ev->paint.gc, f, (struct ui_rect){ 22, 16, 416, 2 * f->line_h + 4 },
                    pw_need_old ? "Type your current password, then the new one twice." : "Choose a password and type it twice. At least 4 characters.",
                    ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        for (int i = 0; i < pd.n; i++) ui_text(ev->paint.gc, f, 22, 70 + i * 66, l[i], -1, ui_color_of(UI_C_TEXT));
        return 1;
    }
    if (ev->type == UI_EV_COMMAND && ev->command.id >= 10 && ev->command.id < 10 + pd.n) {      /* Enter in a field */
        int i = ev->command.id - 10;
        if (i + 1 < pd.n) ui_widget_focus(pd.t[i + 1]);
        else pd_ok();
        return 1;
    }
    if (ev->type == UI_EV_COMMAND && ev->command.id == 2) { pd_ok(); return 1; }
    if (ev->type == UI_EV_COMMAND && ev->command.id == 3) { pd_close(); return 1; }
    if (ev->type == UI_EV_DESTROY && ev->win == pd.w) pd.w = 0;
    return 0;
}

static void pw_dialog(void)
{
    if (pd.busy) return;
    if (pd.w && ui_window_alive(pd.w)) ui_window_close(pd.w);
    pd.w = 0;
    pd.uid = A[me_i].uid;
    pd.place = me_i + 1;
    pw_need_old = A[me_i].pw == AP_SET || A[me_i].pw == AP_RENEW;
    pd.n = pw_need_old ? 3 : 2;
    int h = 70 + pd.n * 66 + 56;
    struct ui_window_desc d = { .title = "Change your password", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 460, .h = h,
                                .icon = UI_ICON_LOCK, .flags = UI_WIN_DIALOG | UI_WIN_MODAL, .owner = set_win, .on_event = pd_event };
    pd.w = ui_window_open(&d);
    if (!pd.w) return;
    for (int i = 0; i < pd.n; i++) {
        pd.t[i] = ui_textfield(pd.w, 22, 70 + i * 66 + 22, 416, 34, "", 10 + i);      /* empty first ... */
        ui_widget_set_private(pd.t[i], 1);
        ui_textfield_set_flags(pd.t[i], UI_TF_PASSWORD);                             /* ... a password box, then typed into */
    }
    ui_button_set_style(ui_button(pd.w, 216, h - 50, 106, 34, "Change", 2), UI_BUTTON_DEFAULT);
    ui_button(pd.w, 332, h - 50, 106, 34, "Cancel", 3);
    ui_widget_focus(pd.t[0]);
}

/* ------------------------------------------------------------ adding and removing */
static void add_done(const char *t, int arg)
{
    (void)arg;
    load();
    if (!me_admin) return;
    if (!acct_name_ok(t)) {
        ui_message_box(set_win, "Add an account", "A name has small letters, digits, - and _, starts with a letter and has at most 31 of them.",
                       UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    if (acct_find(A, nA, t) >= 0) { ui_message_box(set_win, "Add an account", "There is an account with that name already.", UI_ICON_WARNING, 0, 0, 0); return; }
    if (nA >= ACCT_MAX) { ui_message_box(set_win, "Add an account", "This computer has as many accounts as it can have.", UI_ICON_WARNING, 0, 0, 0); return; }
    struct acct *a = &A[nA];
    memset(a, 0, sizeof *a);
    strlcpy(a->name, t, sizeof a->name);
    a->uid = acct_next_uid(A, nA);
    a->admin = 0;
    a->scale = 100;
    a->pw = AP_FIRST;
    ksnprintf(a->home, sizeof a->home, "/home/%s", t);
    nA++;
    if (store("added", nA - 1)) return;
    open_i = nA - 1;                                            /* its rows: "No password" is a choice there */
    int rc = acct_home_make(a);
    if (rc) say_error("The account's home folder could not be made.", rc);
    open_i = nA - 1;                                            /* its switches show at once */
}

static void conf_store(const struct la_conf *c, const char *what);

static void rm_done(int uid)
{
    load();
    int i = acct_find_uid(A, nA, uid);
    if (!me_admin || i < 0 || i == me_i || (A[i].admin && admins() < 2)) return;
    if (signed_in(uid)) { ui_message_box(set_win, "Remove this account?", "It is signed in now. Sign it out first.", UI_ICON_WARNING, 0, 0, 0); return; }
    int place = i;
    char gone[32];
    strlcpy(gone, A[i].name, sizeof gone);
    struct acct was_a = A[i];
    for (int k = i; k + 1 < nA; k++) A[k] = A[k + 1];
    nA--;
    if (store("removed", place)) return;
    la_remove(uid);
    acct_photo_drop(&was_a);                                    /* its photo goes with it */
    open_i = -1;
    struct la_conf c;                                           /* not chosen at start any more */
    la_conf_load(&c);
    int was = !strcmp(c.deflt, gone) || !strcmp(c.autoname, gone);
    if (!strcmp(c.deflt, gone)) c.deflt[0] = 0;
    if (!strcmp(c.autoname, gone)) c.autoname[0] = 0;
    if (was) conf_store(&c, "the removed account is no longer chosen at start");
}

static void mynopw_done(int uid)
{
    load();
    if (A[me_i].uid == uid) pw_drop(me_i);
}

/* ------------------------------------------------------------ the sign-in screen */
static void conf_store(const struct la_conf *c, const char *what)
{
    cmd_say(what, la_conf_save(c));
    la_ask("reload");                                           /* the compositor reads it again; not running is fine */
}

static void idle_done(const char *t, int arg)
{
    struct la_conf c;
    (void)arg;
    int ok = !*t || ((!strncmp(t, "http://", 7) || !strncmp(t, "https://", 8)) && strlen(t) < sizeof c.idle_url);
    for (const char *s = t; *s; s++) if ((uint8_t)*s <= ' ') ok = 0;
    if (!ok) { ui_message_box(set_win, "Web page", "Write the whole address, like https://www.example.com/, or nothing for none.", UI_ICON_WARNING, 0, 0, 0); return; }
    la_conf_load(&c);
    strlcpy(c.idle_url, t, sizeof c.idle_url);
    conf_store(&c, *t ? "sign-in web page set" : "sign-in web page off");
}

/* ------------------------------------------------------------ an account's own desktop (desktop.conf, user/login/simple.h) */
static const char *const alock_opts[] = { "As the sign-in screen settings say", "Never: only when chosen", "After 5 minutes", "After 10 minutes",
                                          "After 30 minutes", "After 1 hour" };
static const int alock_min[] = { -1, 0, 5, 10, 30, 60 };
static const char *const ptr_opts[] = { "Automatic (large in the Simple desktop)", "Normal", "Large", "Extra large" };
static const int ptr_pct[] = { 0, 100, 200, 300 };
static int tile_acct, tile_k;                                   /* the tile a text box changes (-1: a new one) */

static void sd_store(int i, const struct sd_conf *c, const char *what)
{
    int rc = sd_save_home(A[i].home, c);
    char b[96];
    ksnprintf(b, sizeof b, "account %d %s", i + 1, what);
    cmd_say(b, rc);
}

static void tile_done(const char *text, int arg)
{
    (void)arg;
    load();
    if (!text || tile_acct < 0 || tile_acct >= nA) return;
    struct sd_conf c;
    sd_load_home(A[tile_acct].home, &c);
    struct sd_tile t;
    if (!*text) {                                              /* empty: the tile goes */
        if (tile_k < 0 || tile_k >= c.ntiles) return;
        memmove(&c.t[tile_k], &c.t[tile_k + 1], (size_t)(c.ntiles - tile_k - 1) * sizeof c.t[0]);
        c.ntiles--;
        c.tiles_set = 1;
        sd_store(tile_acct, &c, "home tile removed");
        return;
    }
    if (sd_tile_parse(text, &t)) {
        ui_message_box(set_win, "Home picture", "Write its name, its kind and what it opens, with | between them, for example\n"
                       "Email | web | https://mail.example.com/\nPhotos | app | files | ~/Pictures\nHelp | help", UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    if (tile_k >= 0 && tile_k < c.ntiles) c.t[tile_k] = t;
    else if (c.ntiles < SD_TILES) c.t[c.ntiles++] = t;
    else return;
    c.tiles_set = 1;
    sd_store(tile_acct, &c, "home tile set");
}

static void desk_rows(int i)
{
    struct sd_conf c;
    char b[400];
    sd_load_home(A[i].home, &c);
    f_switch(ID_SIMPLE, i, "Simple desktop", "Home with big pictures for a few things, plain words, big buttons and a larger pointer; no update "
             "questions. The other programs stay behind \"More programs\".", c.simple);
    int sel = 0;
    for (int k = 0; k < (int)KARRAY_SIZE(alock_min); k++) if (alock_min[k] == c.lock_min) sel = k;
    f_choice(ID_ALOCK, i, "Lock the screen when unused", "For this account; with a password only.", alock_opts, (int)KARRAY_SIZE(alock_opts), sel);
    sel = 0;
    for (int k = 0; k < (int)KARRAY_SIZE(ptr_pct); k++) if (ptr_pct[k] == c.pointer) sel = k;
    f_choice(ID_POINTER, i, "Pointer size", "The mouse pointer of this account.", ptr_opts, (int)KARRAY_SIZE(ptr_opts), sel);
    if (!c.simple) return;
    for (int k = 0; k < c.ntiles; k++) {
        const struct sd_tile *t = &c.t[k];
        ksnprintf(b, sizeof b, "%s%s%s", t->kind == SDT_WEB ? "Web page " : t->kind == SDT_HELP ? "The Help pages" : "Program ",
                  t->target, t->arg[0] ? " " : "");
        if (t->arg[0]) strlcat(b, t->arg, sizeof b);
        f_item(ID_TILE, i * SD_TILES + k, 0, t->label, b, k == 0 ? "Home" : 0, "Change", "Remove", 0);
    }
    f_button(ID_TILEADD, i, "Add a picture to Home", "A web page, a program or the Help pages.", "Add");
    if (c.ntiles >= SD_TILES) f_off(1);
    f_button(ID_TILERESET, i, "The usual pictures", c.tiles_set ? "Internet, Email, Photos, Card games and Help." : "These are the usual ones.", "Use them");
    if (!c.tiles_set) f_off(1);
}

static int desk_event(int id, int arg, int v)
{
    struct sd_conf c;
    int i = id == ID_TILE ? arg / SD_TILES : arg;
    if (id != ID_SIMPLE && id != ID_ALOCK && id != ID_POINTER && id != ID_TILE && id != ID_TILEADD && id != ID_TILERESET) return 0;
    if (i < 0 || i >= nA) return 1;
    sd_load_home(A[i].home, &c);
    switch (id) {
    case ID_SIMPLE: c.simple = !!v; sd_store(i, &c, v ? "simple desktop 1" : "simple desktop 0"); break;
    case ID_ALOCK: if (v >= 0 && v < (int)KARRAY_SIZE(alock_min)) { c.lock_min = alock_min[v]; sd_store(i, &c, "lock after"); } break;
    case ID_POINTER: if (v >= 0 && v < (int)KARRAY_SIZE(ptr_pct)) { c.pointer = ptr_pct[v]; sd_store(i, &c, "pointer size"); } break;
    case ID_TILERESET: { struct sd_conf d; sd_defaults(&d); memcpy(c.t, d.t, sizeof c.t); c.ntiles = d.ntiles; c.tiles_set = 0;
                         sd_store(i, &c, "home tiles as usual"); break; }
    case ID_TILEADD:
        tile_acct = i; tile_k = -1;
        ask_text("Add a picture to Home", "Its name, its kind and what it opens, with | between them, for example "
                 "Email | web | https://mail.example.com/  or  Photos | app | files | ~/Pictures", "", 0, tile_done, 0);
        break;
    case ID_TILE: {
        int k = arg % SD_TILES;
        if (k >= c.ntiles) break;
        tile_acct = i; tile_k = k;
        if (v == 1) { tile_done("", 0); break; }                 /* Remove */
        char t[360];
        sd_tile_text(&c.t[k], t, sizeof t);
        ask_text("Change this picture", "Its name, its kind (web, app or help) and what it opens, with | between them:", t, 0, tile_done, 0);
        break;
    }
    }
    return 1;
}

/* ------------------------------------------------------------ the rows */
static void build(void)
{
    char b[160], who[96];
    load();
    if (open_i >= nA) open_i = -1;
    struct acct *m = &A[me_i];

    f_head("Your account");
    ksnprintf(who, sizeof who, "%s%s", m->name, m->admin ? " (administrator)" : "");
    f_state(ID_ME, "Signed in as", who);
    pic_rows(me_i);
    f_button(ID_MYPW, 0, "Password", pw_text(m->pw), m->pw == AP_NONE || m->pw == AP_FIRST ? "Choose" : "Change");
    f_busy(pd.busy);
    if (m->pw != AP_NONE && acct_has_file())
        f_button(ID_MYNOPW, 0, "Sign in without a password", "One click on your picture signs you in, also after Lock and Switch account.", "Use");
    f_choice(ID_MYSCALE, 0, "Display size", "How large text, windows and the pointer are for you.", scales, 5, scale_idx(m->scale));

    if (!me_admin) {
        f_note("Only an administrator can change accounts.");
        return;
    }

    f_head("Accounts on this computer");
    int na = admins();
    for (int i = 0; i < nA; i++) {
        struct acct *a = &A[i];
        int last = a->admin && na < 2, busy = i == me_i || signed_in(a->uid);
        ksnprintf(b, sizeof b, "%s, %d%%, %s%s", a->admin ? "Administrator" : "Standard", acct_scale_fix(a->scale), pw_text(a->pw),
                  i == me_i ? " (you)" : "");
        if (busy && i != me_i) strlcat(b, " (signed in)", sizeof b);
        f_item(ID_ACC, i, 0, a->name, b, a->home, open_i == i ? "Close" : "Change", busy || last ? 0 : "Remove", 0);
        f_pic(pic_of(i));
        if (open_i != i) continue;
        if (i != me_i) pic_rows(i);
        f_switch(ID_ADMIN, i, "Administrator", last ? "The only administrator stays one." : "May change accounts and the system pages.", a->admin);
        if (last) f_off(1);
        f_choice(ID_SCALE, i, "Display size", "Used from its next sign-in; at once for the account that is signed in.", scales, 5, scale_idx(a->scale));
        if (pw_has_one(a->pw))
            f_choice(ID_PWKIND, i, "Password", "No password: one click on its picture signs it in.", pw_has, 3, pw_kind(a->pw));
        else
            f_choice(ID_PWKIND, i, "Password", "No password: one click on its picture signs it in. Else its user chooses one at the next sign-in.",
                     pw_hasnt, 2, pw_kind(a->pw));
        desk_rows(i);
    }
    f_button(ID_ADD, 0, "Add an account", "Its user chooses a password at the first sign-in, unless you choose No password for it.", "Add");
    if (nA >= ACCT_MAX) f_off(1);

    struct la_conf c;
    la_conf_load(&c);
    f_head("Sign-in screen");
    static const char *who_opts[ACCT_MAX + 1];
    who_opts[0] = "Nobody";
    for (int i = 0; i < nA; i++) who_opts[i + 1] = A[i].name;
    int au = la_conf_auto(&c, A, nA), pk = c.deflt[0] ? acct_find(A, nA, c.deflt) : -1;
    f_choice(ID_ATSTART, 0, "Sign in by itself at start", au < 0 ? "Nobody: the sign-in screen shows, every account uses its own password." :
             "With no password and no sign-in screen. Lock, Switch account and Sign out still show the sign-in screen.",
             who_opts, nA + 1, au + 1);
    f_choice(ID_DEFAULT, 0, "Account chosen at start", "Chosen already when the sign-in screen shows: Enter goes to its password. "
             "Nobody: the account that signs in by itself, else the list.", who_opts, nA + 1, pk + 1);
    f_switch(ID_MULTI, 0, "Let several accounts be signed in at once", "Switch account keeps your programs running behind the sign-in screen.",
             c.multi);
    f_choice(ID_LSCALE, 0, "Sign-in screen size", "\"Larger text\" on the sign-in screen switches between 100% and 150%.", scales, 5, scale_idx(c.scale));
    f_item(ID_IDLE, 0, 0, "Web page while nobody signs in", "Shown full screen after 30 seconds without a key or click.",
           c.idle_url[0] ? c.idle_url : "None", "Change", 0, 0);
    int sel = 0;
    for (int i = 0; i < (int)KARRAY_SIZE(lock_min); i++) if (lock_min[i] == c.lock_min) sel = i;
    f_choice(ID_LOCKMIN, 0, "Lock the screen when unused", "Only for an account with a password.", lock_opts, (int)KARRAY_SIZE(lock_opts), sel);
}

static void event(int id, int arg, int v)
{
    struct la_conf c;
    load();
    if (id == ID_PIC || id == ID_PHOTO || id == ID_DRAWN) {        /* your own, or any as an administrator */
        if (arg >= 0 && arg < nA && (me_admin || arg == me_i)) pic_event(id, arg, v);
        return;
    }
    if (id == ID_MYPW) { pw_dialog(); return; }
    if (id == ID_MYNOPW) {
        if (A[me_i].pw != AP_NONE) ask("Sign in without a password?", "Anybody at this computer can then open your account with one click.",
                                       "No password", mynopw_done, A[me_i].uid);
        return;
    }
    if (id == ID_MYSCALE) {
        A[me_i].scale = 100 + 25 * v;
        if (!store("display size", me_i) && acct_scale_set_current(A[me_i].scale)) acct_scale_put(A[me_i].scale);   /* the scaling contract: at once */
        return;
    }
    if (!me_admin) return;
    if (desk_event(id, arg, v)) return;
    if (arg < 0 || arg >= nA) arg = 0;
    struct acct *a = &A[arg];
    switch (id) {
    case ID_ACC:
        if (v == 0) { open_i = open_i == arg ? -1 : arg; return; }
        if (arg == me_i || signed_in(a->uid) || (a->admin && admins() < 2)) return;
        ask("Remove this account?", "Its files stay in its home folder. It can no longer sign in.", "Remove", rm_done, a->uid);  /* no name: dialogs are logged */
        return;
    case ID_ADMIN:
        if (!v && a->admin && admins() < 2) return;
        a->admin = !!v;
        store(v ? "administrator 1" : "administrator 0", arg);
        return;
    case ID_SCALE: {
        struct acct cur;
        a->scale = 100 + 25 * v;
        if (!store("display size", arg) && !acct_current(&cur) && cur.uid == a->uid) acct_scale_put(a->scale);
        return;
    }
    case ID_PWKIND: {                                           /* "No password" is a plain choice; nothing turns it back by itself */
        int want = v == 0 ? AP_NONE : pw_has_one(a->pw) ? (v == 1 ? AP_SET : AP_RENEW) : AP_FIRST;
        if (want == a->pw) return;
        if (want == AP_NONE) { pw_drop(arg); return; }
        a->pw = want;
        store(want == AP_RENEW ? "asks for a new password at the next sign-in" : want == AP_FIRST ? "chooses a password at the next sign-in" :
              "keeps its password", arg);
        return;
    }
    case ID_ADD:
        ask_text("Add an account", "The new account's name: small letters and digits, like sam. Its user chooses a password at the first sign-in.",
                 "", 0, add_done, 0);
        return;
    case ID_ATSTART: {                                          /* the log names no account: "account N" */
        char what[64];
        la_conf_load(&c);
        if (v <= 0 || v > nA) { c.at_start = 1; c.autoname[0] = 0; }
        else { c.at_start = 0; strlcpy(c.autoname, A[v - 1].name, sizeof c.autoname); }
        if (v > 0 && v <= nA) ksnprintf(what, sizeof what, "signs in by itself at start: account %d", v);
        else strlcpy(what, "signs in by itself at start: nobody", sizeof what);
        conf_store(&c, what);
        return;
    }
    case ID_DEFAULT: {
        char what[64];
        la_conf_load(&c);
        if (v <= 0 || v > nA) c.deflt[0] = 0;
        else strlcpy(c.deflt, A[v - 1].name, sizeof c.deflt);
        if (v > 0 && v <= nA) ksnprintf(what, sizeof what, "chosen at start: account %d", v);
        else strlcpy(what, "chosen at start: nobody", sizeof what);
        conf_store(&c, what);
        return;
    }
    case ID_MULTI:
        la_conf_load(&c);
        c.multi = !!v;
        conf_store(&c, v ? "several accounts at once 1" : "several accounts at once 0");
        return;
    case ID_LSCALE:
        la_conf_load(&c);
        c.scale = 100 + 25 * v;
        conf_store(&c, "sign-in screen size");
        return;
    case ID_IDLE:
        la_conf_load(&c);
        ask_text("Web page", "The page the sign-in screen shows after 30 seconds without a key or click (empty: none):", c.idle_url, 0, idle_done, 0);
        return;
    case ID_LOCKMIN:
        la_conf_load(&c);
        if (v >= 0 && v < (int)KARRAY_SIZE(lock_min)) c.lock_min = lock_min[v];
        conf_store(&c, "lock after");
        return;
    }
}

static void enter(int on) { if (!on) open_i = -1; }

const struct page pg_accounts = { "accounts", "Accounts", G_USERS,
    "accounts account user users login sign in password admin administrator scale size larger text lock screen simple desktop home tiles pointer",
    build, event, enter, 0 };
