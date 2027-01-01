/* kp_ask.c -- what DeviBuilder's window asks for (kp_int.h; the messages: keeper.h).  The window may be one that the owner's model has changed, or
 * that a text it read has led astray, so nothing in a message is taken for granted: a project is one the kit knows, a file is a plain name in the
 * open project, a step has the form of one, an action goes to apps/actions like any other wish.  What may change something waits for a click on a
 * card (kp_card.c), and what runs then is made from the values here, not from anything the window sends later.  In Full mode (os_full) req_ask() goes
 * on at once: it is the one place where that is so for every request.
 * What goes back has been through redact() when it can hold something private. */
#include "kp_int.h"
#include "kp_match.h"
#include "dvwl.h"
#include "devwm.h"

#define FILE_MAX (256 * 1024)
static struct req R[KP_OPEN_MAX + 4];                        /* 4: programs that still end after their request */
static struct req *finder, *shot;                            /* the search, the screen */
static struct req *mq[KP_OPEN_MAX + 4];                      /* questions to the model that wait for their turn, the oldest first */
static int nmq;
static char who[60];                                         /* W_USE: the window's session that asks now, for the cards ("" one only) */
static char cur[40];                                         /* the project the window has open, "" none */
static struct pr { char id[40], name[64]; int python, build, start; } proj[100];
static int nproj;

/* ------------------------------------------------------------ names */
int name_plain(const char *t, int max)
{
    int n = (int)strlen(t);
    return n > 0 && n <= max && plain_text(t, n, 0);
}
int id_ok(const char *id)
{
    size_t n = strlen(id);
    if (!n || n > 24 || id[0] < 'a' || id[0] > 'z') return 0;
    for (size_t i = 0; i < n; i++) if (!(id[i] >= 'a' && id[i] <= 'z') && !k_isdigit((uint8_t)id[i]) && id[i] != '-') return 0;
    return 1;
}
static int make_id(const char *name, char id[40])            /* "Egg Timer": egg-timer; 0: nothing left of it */
{
    int n = 0;
    for (const char *s = name; *s && n < 24; s++) {
        char c = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        int ok = (c >= 'a' && c <= 'z') || (n && c >= '0' && c <= '9');
        if (ok) id[n++] = c;
        else if (n && id[n - 1] != '-') id[n++] = '-';
    }
    while (n && id[n - 1] == '-') n--;
    id[n] = 0;
    return n;
}

/* The one place that says which files of an app the window may read and write: a plain name with a known ending, directly in the open
 * project's folder, and that folder must really be there (no link that leads elsewhere). */
static int proj_file(const char *name, char *path, int cap, const char **why)
{
    static const char *const end[] = { ".c", ".h", ".py", ".conf", ".txt", ".md", ".csv", 0 };
    char dir[120], real[1024];
    size_t n = strlen(name);
    int k = 0;
    *why = "No project is open. Call new_project first.";
    if (!cur[0]) return 0;
    *why = "Only plain file names: letters, digits, _ - and one of the endings .c .h .py .conf .txt .md .csv, no folders.";
    if (!n || n > 60 || name[0] == '.' || name[0] == '-') return 0;
    for (size_t i = 0; i < n; i++) if (!k_isalnum((uint8_t)name[i]) && !strchr("._-", name[i])) return 0;
    while (end[k] && !(n > strlen(end[k]) && !strcmp(name + n - strlen(end[k]), end[k]))) k++;
    if (!end[k]) return 0;
    ksnprintf(dir, sizeof dir, PROJECTS "/%s", cur);
    *why = "The project's folder is not where it should be.";
    if (path_real(dir, real, sizeof real) || strcmp(dir, real)) return 0;
    ksnprintf(path, (size_t)cap, "%s/%s", dir, name);
    struct vfs_stat st;
    *why = "That name is a folder or a link, not a file.";
    if (!vfs_lstat(path, &st) && (st.mode & S_IFMT) != S_IFREG) return 0;
    *why = 0;
    return 1;
}

static int put_file(const char *path, const char *d, uint32_t n)
{
    char tmp[280];
    uint32_t o = 0;
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    dv_unlink(tmp);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | 0200 /* O_EXCL */ | DV_O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) return fd;
    while (o < n) { long w = dv_write(fd, d + o, n - o); if (w == -EINTR) continue; if (w <= 0) break; o += (uint32_t)w; }
    dv_close(fd);
    int r = o < n ? -ENOSPC : dv_rename(tmp, path);
    if (r) dv_unlink(tmp);
    return r;
}

/* ------------------------------------------------------------ requests */
struct req *req_new(uint32_t id, int type)
{
    int on = 0;
    struct req *r = 0;
    for (int i = 0; i < (int)KARRAY_SIZE(R); i++) { on += R[i].id != 0; if (!R[i].busy) r = &R[i]; }
    if (!r || on >= KP_OPEN_MAX) { kp_end(&K, id, -EBUSY, 0, "Too much at once: wait until something of it is done."); return 0; }
    memset(r, 0, sizeof *r);
    r->busy = 1;
    r->id = id;
    r->type = type;
    r->t = clock_ms();
    r->j.arg = r;
    strlcpy(r->proj, cur, sizeof r->proj);
    strlcpy(r->who, who, sizeof r->who);
    return r;
}
static void model_off(struct req *r);
static void req_free(struct req *r)
{
    model_off(r);
    if (r == finder) finder = 0;
    if (r == shot) shot = 0;
    os_gone(r);
    sb_free(&r->out);
    memset(r, 0, sizeof *r);
}
void req_end(struct req *r, int rc, uint32_t more, const char *why)
{
    if (r->id) kp_end(&K, r->id, rc, more, why ? why : "");
    r->id = 0;
    if (r->j.pid) { r->dropped = 1; job_stop(&r->j); }       /* req_over() frees it */
    else req_free(r);
}
void req_text(struct req *r, const char *t, int n)
{
    struct kp_w w = { 0 };
    if (!r->id) return;
    if (n > (int)(2 * KP_MB) - 64) n = (int)(2 * KP_MB) - 64;
    kp_t(&w, t ? t : "", t ? n : 0);
    kp_send(&K, K_TEXT, r->id, &w);
}
void req_line(struct req *r, const char *l)
{
    struct kp_w w = { 0 };
    if (!r->id || K.bout > 16 * KP_MB) return;               /* it does not read them: they are lost, not kept */
    kp_t(&w, l, -1);
    kp_send(&K, K_LINE, r->id, &w);
}
void req_card(struct req *r, int state, const char *title, int flags)
{
    struct kp_w w = { 0 };
    if (!r->id) return;
    kp_u(&w, (uint32_t)state);
    kp_t(&w, title, -1);
    kp_u(&w, (uint32_t)flags);                               /* new at the end: an older window skips it */
    kp_send(&K, K_CARD, r->id, &w);
}

static void keep_line(struct job *j, char *l) { struct req *r = j->arg; if (r->out.n < (1 << 20) + (1 << 19)) sb_fmt(&r->out, "%s\n", l); }
static void req_over(struct job *j, int rc)
{
    struct req *r = j->arg;
    if (r->dropped || !r->fin) { if (r->id) req_end(r, -ECANCELED, 0, ""); else req_free(r); return; }
    r->fin(r, rc);
}
int req_job(struct req *r, char *const *av, int ms, void (*fin)(struct req *r, int rc))
{
    r->fin = fin;
    r->j.arg = r;
    if (!r->j.line) r->j.line = keep_line;
    r->j.end = req_over;
    r->j.limit_ms = ms;
    int e = job_start(&r->j, av);
    if (e) req_end(r, e, 0, e == -EBUSY ? "Too much runs at once: try again in a moment." : "It could not be started.");
    return e;
}

int req_fork(struct req *r, int (*fn)(void *arg), int ms, void (*fin)(struct req *r, int rc))
{
    r->fin = fin;
    r->j.arg = r;
    r->j.line = keep_line;
    r->j.end = req_over;
    r->j.limit_ms = ms;
    int e = job_fork(&r->j, fn, r);
    if (e) req_end(r, e, 0, e == -EBUSY ? "Too much runs at once: try again in a moment." : "It could not be started.");
    return e;
}

static const char *result(const struct sb *o)                /* after the last "result " at the start of a line */
{
    const char *r = 0;
    for (const char *p = o->p; p; p = strstr(p + 1, "result ")) if (!strncmp(p, "result ", 7) && (p == o->p || p[-1] == '\n')) r = p + 7;
    return r;
}
int kit_ok(const struct sb *o) { const char *r = result(o); return r && !strncmp(r, "ok", 2) && (!r[2] || r[2] == ' ' || r[2] == '\n'); }
int kit_num(const struct sb *o, const char *key)
{
    const char *r = result(o), *e = r ? strchr(r, '\n') : 0, *p = r ? strstr(r, key) : 0;
    return !p || (e && p > e) || !k_isdigit((uint8_t)p[strlen(key)]) ? -1 : (int)KMIN(kstrtol(p + strlen(key), 0, 10), 100000000l);
}

/* ------------------------------------------------------------ cards for a request */
static void (*card_yes)(struct req *r, int how);
static char card_title[120];
static void out_no_req(struct req *r);
static void carded(int how, void *arg)
{
    struct req *r = arg;
    if (how == CARD_YES) { req_card(r, 2, card_title, 0); if (card_yes) card_yes(r, how); return; }
    if (r->act) return;                                      /* ask_tick() has the action's own words */
    if (how == CARD_NO || how == CARD_LATE) { os_refused(r); out_no_req(r); }
    req_end(r, how == CARD_NO ? -EACCES : how == CARD_LATE ? -ETIMEDOUT : -ECANCELED, 0, how == CARD_NO ? "You said no." : how == CARD_LATE ? "Nobody answered, so it was not done." : "Not done.");
}
void req_ask(struct req *r, struct kcard *k, void (*done)(struct req *r, int how))
{
    struct act_card a;
    int fenced = k->act && !act_card(k->act, &a) && a.fenced && !a.ask;     /* try_program: behind the fence, changes nothing: no card in any mode */
    if (fenced || (os_full() && !k->owner_only && !(k->act && !act_card(k->act, &a) && a.ask))) {         /* a card that asks in Full mode too goes on below */
        int e = k->act ? card_none(k->act) : 0;
        if (e == -EBUSY || e == -EPERM) { r->act = 0; req_end(r, e, 0, "Another action is still at work. Wait until it is done, then ask again."); return; }
        klog(KLOG_INFO, TAG ": %s: done without a card", fenced ? "behind the fence" : "Full mode");
        strlcpy(card_title, k->act && !act_card(k->act, &a) ? a.title : k->title, sizeof card_title);
        req_card(r, 2, card_title, 0);
        if (done) done(r, CARD_YES);                         /* an action: ask_tick() says how it ended, also when it did not start */
        return;
    }
    /* "Always": offered on a card that warns of nothing, needs one click and is no "Keep it?".  Clicked on one before that does exactly the same
     * (card_known), this one goes as after that click, until the keeper ends */
    int strong = k->act ? !act_card(k->act, &a) && a.strong : k->strong;
    k->always = !strong && !k->twice && !k->band && !k->keep && !kp_chat && !k->owner_only;       /* the Help chat asks each time */
    if (k->always && card_known(k)) {
        int e = k->act ? card_again(k->act) : 0;
        if (e == -EBUSY || e == -EPERM || e == -ENOENT) {
            if (e != -EBUSY) goto ask_it;                    /* it is a card after all */
            r->act = 0;
            req_end(r, e, 0, "Another action is still at work. Wait until it is done, then ask again.");
            return;
        }
        strlcpy(card_title, k->act && !act_card(k->act, &a) ? a.title : k->title, sizeof card_title);
        klog(KLOG_INFO, TAG ": \"Always\": done without a card");
        if (!k->act) hist_own("done", card_title, "(Always: the owner clicked it on the same card before)");
        req_card(r, 2, card_title, KCF_AGAIN);
        if (done) done(r, CARD_YES);
        return;
    }
ask_it:
    k->done = carded;
    k->arg = r;
    k->who = r->who;
    int e = card_open(k);                                    /* the one before it is ended in here: its `done` is still in card_yes */
    if (e) {
        r->act = 0;
        req_end(r, -EPERM, 0, e == -EAGAIN ? "Too many questions at once. The owner has to be able to read them: wait a moment, then ask one thing." : "The question could not be shown.");
        return;
    }
    card_yes = done;
    strlcpy(card_title, k->act && !act_card(k->act, &a) ? a.title : k->title, sizeof card_title);
    req_card(r, 1, card_title, k->always ? KCF_ALWAYS : 0);
}

/* Does a changed window have to ask for this one?  In Full mode not, but it is written down */
static int asks(const char *title, const char *exact)
{
    if (!V.changed) return 0;
    if (!os_full()) return 1;
    hist_own("done", title, exact);
    return 0;
}

/* ------------------------------------------------------------ the projects */
static void projects_read(char *l)                           /* project ID "NAME" c build=N start=0 changed=T */
{
    nproj = 0;
    for (char *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *q = strncmp(l, "project ", 8) ? 0 : strchr(l, '"'), *z = q ? strrchr(q + 1, '"') : 0;
        if (!z || nproj == (int)KARRAY_SIZE(proj)) continue;
        struct pr *p = &proj[nproj];
        memset(p, 0, sizeof *p);
        *z = 0;
        strlcpy(p->name, q + 1, sizeof p->name);
        q[-1] = 0;
        strlcpy(p->id, l + 8, sizeof p->id);
        if (!id_ok(p->id) || !strcmp(p->id, KP_DEVIOS)) continue;
        p->python = !strncmp(z + 1, " python", 7);
        char *b = strstr(z + 1, "build="), *s = strstr(z + 1, "start=");
        p->build = b ? (int)kstrtol(b + 6, 0, 10) : 0;
        p->start = s && s[6] == '1';
        nproj++;
    }
}
static struct pr *proj_of(const char *id)
{
    struct sb o = { 0 };
    if (!id_ok(id)) return 0;
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < nproj; i++) if (!strcmp(proj[i].id, id)) return &proj[i];
        if (!k) { kit(&o, "projects", 0, 0, 0); projects_read(o.p); sb_free(&o); }                 /* it may be new */
    }
    return 0;
}
const char *proj_name(const char *id) { const struct pr *p = proj_of(id); return p ? p->name : 0; }

static void projects_send(struct req *r)
{
    struct kp_w w = { 0 };
    int os = os_there();
    kp_u(&w, (uint32_t)(nproj + os));
    if (os) { kp_t(&w, KP_DEVIOS, -1); kp_t(&w, "DeviOS", -1); for (int i = 0; i < 4; i++) kp_u(&w, 0); }
    for (int i = 0; i < nproj; i++) {
        const struct pr *p = &proj[i];
        kp_t(&w, p->id, -1); kp_t(&w, p->name, -1);
        kp_u(&w, (uint32_t)p->python); kp_u(&w, (uint32_t)p->build); kp_u(&w, (uint32_t)p->start); kp_u(&w, (uint32_t)act_net_may(p->id));
    }
    static char out[100][40];                                /* at the end: an older window reads no further */
    int m = own_app_out_list(out, (int)KARRAY_SIZE(out));
    kp_u(&w, (uint32_t)m);
    for (int i = 0; i < m; i++) kp_t(&w, out[i], -1);
    int k = kp_chat ? 0 : folder_count();                    /* then the folders the owner opened (kp_folders.c), the newest first */
    kp_u(&w, (uint32_t)k);
    for (int i = 0; i < k; i++) {
        char sh[420];
        folder_shown_at(i, sh, sizeof sh);
        kp_t(&w, folder_id_at(i), -1);
        kp_t(&w, plain_text(folder_name_at(i), (int)strlen(folder_name_at(i)), 0) ? folder_name_at(i) : "folder", -1);
        kp_t(&w, plain_text(sh, (int)strlen(sh), 0) ? sh : "", -1);
    }
    if (r->id) kp_send(&K, K_PROJECTS, r->id, &w); else kmfree(w.p);
}
static void projects_got(struct req *r, int rc)
{
    int ok = kit_ok(&r->out);
    (void)rc;
    projects_read(r->out.p);
    projects_send(r);
    req_end(r, ok || nproj ? 0 : -EIO, 0, ok || nproj ? "" : "The projects could not be read. Is the package \"appkit\" on this computer?");
}

static int by_name(const void *a, const void *b) { return strcmp(a, b); }
static void files_say(const char *id, struct sb *o)
{
    static char v[48][64];
    char dir[120], f[200];
    int err = 0, n = 0;
    struct vfs_dirent de;
    struct vfs_stat st;
    ksnprintf(dir, sizeof dir, PROJECTS "/%s", id);
    vfs_file *d = vfs_open(dir, O_RDONLY, 0, &err);
    while (d && n < (int)KARRAY_SIZE(v) && vfs_readdir(d, &de) > 0) if (de.name[0] != '.' && strlen(de.name) < 64) strlcpy(v[n++], de.name, 64);
    if (d) vfs_close(d);
    kqsort(v, (size_t)n, 64, by_name);
    for (int i = 0; i < n; i++) {
        ksnprintf(f, sizeof f, "%s/%s", dir, v[i]);
        if (!strchr(v[i], ' ') && plain_text(v[i], (int)strlen(v[i]), 0) && !vfs_lstat(f, &st) && S_ISREG(st.mode)) sb_fmt(o, "file %s %llu\n", v[i], (unsigned long long)st.size);
    }
}
static void opened(struct req *r, int rc)                    /* its builds came */
{
    struct sb o = { 0 };
    (void)rc;
    files_say(r->proj, &o);
    for (const char *l = r->out.p, *e; l && *l; l = e ? e + 1 : 0) {
        e = strchr(l, '\n');
        if (!strncmp(l, "build ", 6)) sb_fmt(&o, "%.*s\n", e ? (int)(e - l) : (int)strlen(l), l);
    }
    req_text(r, o.p, o.n);
    sb_free(&o);
    req_end(r, 0, 0, "");
}

/* ------------------------------------------------------------ building, looking, running */
/* An app has read anything it could, a private key too: the same is taken out of its lines as from the log */
static int key_on;
static void safe_line(struct req *r, char *l)
{
    struct sb o = { 0 };
    if (key_on) { if (strstr(l, "-----END")) key_on = 0; return; }
    if (secret_text_any(l, (int)strlen(l))) { req_line(r, "(not shown: a private key is in it)");   /* shown in a window: hidden whatever private_shut says */ key_on = strstr(l, "-----BEGIN") != 0; return; }
    redact(&o, l, (int)strlen(l), 1);
    while (o.n && o.p[o.n - 1] == '\n') o.p[--o.n] = 0;
    req_line(r, o.p ? o.p : "");
    sb_free(&o);
}

/* A picture the kit has written: a plain file in the project's own folder for them, a small PNG.  The app was in that folder too, so nothing is
 * taken for granted; what goes on is written anew from the pixels. */
static int picture(struct req *r, const char *path)
{
    static const char *const at[] = { ".builds/look/", ".kit/look/.builds/look/" };
    char dir[160], real[1024], h[33];
    struct sb b = { 0 }, png = { 0 };
    struct att a;
    struct vfs_stat st;
    size_t n = (size_t)ksnprintf(dir, sizeof dir, PROJECTS "/%s/%s", r->proj, at[!strcmp(r->proj, KP_DEVIOS)]);
    memset(&a, 0, sizeof a);
    if (strncmp(path, dir, n) || strchr(path + n, '/') || path[n] == '.' || path_real(path, real, sizeof real) || strcmp(real, path)) return -EINVAL;
    int fd = dv_open(path, DV_O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0), e = 0;
    if (fd < 0) return fd;
    if (vfs_lstat(path, &st) || !S_ISREG(st.mode) || st.size < 57 || st.size > (4 << 20)) e = -EINVAL;
    while (!e && b.n <= (4 << 20)) {
        char c[8192];
        long k = dv_read(fd, c, sizeof c);
        if (k == -EINTR) continue;
        if (k <= 0) break;
        sb_put(&b, c, (int)k);
    }
    dv_close(fd);
    if (b.n > 33) memcpy(h, b.p, 33);
    if (e || b.bad || b.n < 57 || memcmp(h, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) || get_be32(h + 16) > 2000 || get_be32(h + 20) > 4000) e = -EINVAL;
    if (!e) e = pic_file(&a, (const uint8_t *)b.p, b.n);
    if (!e && pic_bytes(&a, &png) != 2) e = -EINVAL;
    if (!e && r->id) {
        struct kp_w w = { 0 };
        const char *base = strrchr(path, '/');
        kp_t(&w, base ? base + 1 : path, -1);
        kp_t(&w, png.p, png.n);
        kp_send(&K, K_PIC, r->id, &w);
    }
    sb_free(&b);
    sb_free(&png);
    sb_free(&a.data);
    image_free(&a.pic);
    return e;
}

static void build_line(struct job *j, char *l) { struct req *r = j->arg; req_line(r, l); keep_line(j, l); }
static void build_over(struct req *r, int rc)
{
    int ok = kit_ok(&r->out), n = kit_num(&r->out, "build=");
    if (!r->out.n || !strstr(r->out.p, "result ")) req_line(r, rc == 127 ? "result failed the package \"appkit\" is not on this computer: install it in Software" : "result failed it did not say why");
    struct pr *p = 0;
    for (int i = 0; i < nproj; i++) if (!strcmp(proj[i].id, r->proj)) p = &proj[i];
    if (ok && p && n > 0) p->build = n;
    req_end(r, ok ? 0 : -EIO, n > 0 ? (uint32_t)n : 0, ok ? "" : "The build did not work.");
}

void look_line(struct job *j, char *l)
{
    struct req *r = j->arg;
    if (!strncmp(l, "shot ", 5)) {
        char path[300];
        char *z = strrchr(l, ' ');
        req_line(r, l);
        strlcpy(path, l + 5, z > l + 5 ? KMIN((size_t)(z - l - 5) + 1, sizeof path) : 1);
        if (r->n++ < 27 && picture(r, path)) klog(KLOG_WARN, TAG ": a picture of the look could not be used");
    } else safe_line(r, l);
    if (!strncmp(l, "result ", 7)) keep_line(j, l);
}
static void look_over(struct req *r, int rc)
{
    if (!r->out.n) { char t[120]; ksnprintf(t, sizeof t, "result failed %s", rc == 127 ? "the package \"appkit\" is not on this computer" : r->j.killed ? "it took too long" : "it did not say why"); req_line(r, t); }
    int ok = kit_ok(&r->out);
    req_end(r, ok ? 0 : -EIO, (uint32_t)rc, "");
}

static struct req *running(void) { for (int i = 0; i < (int)KARRAY_SIZE(R); i++) if (R[i].busy && R[i].type == W_KIT && R[i].op == KK_RUN && R[i].j.pid) return &R[i]; return 0; }
static void run_line(struct job *j, char *l)
{
    struct req *r = j->arg;
    if (!strncmp(l, "started pid=", 12)) { r->n = (int)kstrtol(l + 12, 0, 10); r->t = clock_ms(); }
    if (!strncmp(l, "fence refused ", 14)) app_out_offer(r->proj);      /* the owner tries it, and it needs more than the fence gives */
    safe_line(r, l);
}
static void run_over(struct req *r, int rc)
{
    if (rc == 127) req_line(r, "result failed the package \"appkit\" is not on this computer");
    req_end(r, r->by_hand ? -ECANCELED : 0, (uint32_t)rc, "");
}
static void run_go(struct req *r)
{
    char *av[] = { (char *)KIT, (char *)"run", r->proj, act_net_may(r->proj) ? (char *)"--net" : 0, 0 };
    r->act = 0;
    r->n = 0;
    r->j.line = run_line;
    key_on = 0;
    req_job(r, av, 0, run_over);
}
/* The kit starts nothing outside the fence (docs/fence.md).  Should one do it all the same, the app is ended here. */
static void run_look(struct req *r)
{
    if (r->n <= 1 || r->by_hand || clock_ms() - r->t < 700 || own_app_out(r->proj)) return;     /* the owner let it out (own.h): the kit says so */
    if (dv_fence(DVF_ASK, r->n) == 1) { if (clock_ms() - r->t > 5000) r->n = 0; return; }
    klog(KLOG_WARN, TAG ": the kit started an app without its fence: ended");
    req_line(r, "result failed the app was started without its fence, so it was ended: update DeviOS");
    dv_kill(r->n, 9);
    r->n = 0;
    r->by_hand = 1;
    job_stop(&r->j);
}

static int step_ok(const char *s, int *waits)                /* the form of a step, whatever the window has checked */
{
    static const char *const kw[] = { "wait ", "click ", "doubleclick ", "drag ", "type ", "key ", "size ", "file ", "shot", "restart", "clock ", "hover ", "rightclick ", "icon" };
    int k = 0, n = (int)strlen(s);
    while (k < 14 && strncmp(s, kw[k], strlen(kw[k]))) k++;      /* icon: the app's icon (appkit's ak_icon.c) */
    if (k == 14 || n > 239 || ((k == 8 || k == 9 || k == 13) && s[strlen(kw[k])])) return 0;
    for (int i = 0; i < n; i++) if ((uint8_t)s[i] < 32 || s[i] == 127) return 0;
    if (!k) *waits += (int)KCLAMP(kstrtol(s + 5, 0, 10), 0L, 20000L);
    return 1;
}

#define STEPS 26
static void kit_ask(struct req *r, struct kp_r *f)
{
    char *av[2 * STEPS + 8], num[16], *step[STEPS];
    int k = 0, waits = 0;
    r->op = (int)kp_gu(f);
    strlcpy(r->s, kp_gt(f, 1000, 0), sizeof r->s);
    uint32_t n = kp_gu(f);
    if (n > STEPS) f->bad = 1;
    for (uint32_t i = 0; i < n && !f->bad; i++) { step[i] = (char *)kp_gt(f, 239, 0); if (!step_ok(step[i], &waits)) f->bad = 1; }
    if (f->bad) { req_end(r, -EINVAL, 0, "That is not a way to ask for it."); return; }
    int python = 0, os = !strcmp(cur, KP_DEVIOS);
    if (r->op == KK_GUIDE) {
        char *d = 0;
        size_t l = 0;
        if (vfs_read_all(!strcmp(r->s, KP_DEVIOS) ? "/usr/lib/appkit/devios.md" : "/usr/lib/appkit/guide.md", (void **)&d, &l, 1 << 20) || !d) { req_end(r, -ENOENT, 0, "The guide is not on this computer."); return; }
        req_text(r, d, (int)l);
        kmfree(d);
        req_end(r, 0, 0, "");
        return;
    }
    if (r->op == KK_LOOKUP) {
        if (!name_plain(r->s, 60) || r->s[0] == '-') { req_end(r, -EINVAL, 0, "One word, please."); return; }
        char *v[] = { (char *)KIT, (char *)"lookup", r->s, 0 };
        r->j.line = build_line;
        req_job(r, v, 10000, look_over);
        return;
    }
    if (os) { if (!os_kit(r, r->op, r->s, step, (int)n)) req_end(r, -ENOSYS, 0, "That cannot be done with DeviOS itself."); return; }
    const struct pr *p = proj_of(cur);
    if (!p) { req_end(r, -ENOENT, 0, "No project is open."); return; }
    python = p->python;
    av[k++] = (char *)KIT;
    switch (r->op) {
    case KK_BUILD:
        av[k++] = (char *)"build"; av[k++] = r->proj; av[k] = 0;
        r->j.line = build_line;
        req_job(r, av, 120000, build_over);
        return;
    case KK_BACK: {
        long b = kstrtol(r->s, 0, 10);
        av[k++] = (char *)"back"; av[k++] = r->proj;
        if (b > 0 && b < 1000000) { ksnprintf(num, sizeof num, "%ld", b); av[k++] = num; }
        av[k] = 0;
        r->j.line = build_line;
        req_job(r, av, 20000, build_over);
        return; }
    case KK_LOOK:
        av[k++] = (char *)"look"; av[k++] = r->proj;
        if (act_net_may(r->proj)) av[k++] = (char *)"--net";
        for (uint32_t i = 0; i < n; i++) { av[k++] = (char *)"--step"; av[k++] = step[i]; }
        av[k] = 0;
        r->n = 0;
        r->j.line = look_line;
        key_on = 0;
        req_job(r, av, 25000 + (python ? KMIN(waits, 20000) : 0), look_over);
        return;
    case KK_RUN: {
        struct req *o = running();
        if (o) { o->by_hand = 1; job_stop(&o->j); r->act = -1; return; }      /* one at a time: this one when that one is gone, ask_tick() */
        run_go(r);
        return; }
    }
    req_end(r, -ENOSYS, 0, "");
}

/* ------------------------------------------------------------ what waits for a click: the owner's projects */
static void kit_yes(struct req *r, const char *title, const char *a, const char *b, const char *c, const char *d, int text)
{
    struct sb o = { 0 }, x = { 0 };
    char id[40];
    strlcpy(id, b, sizeof id);
    sb_fmt(&x, "appkit %s %s%s%s%s", a, b, c ? " " : "", c ? c : "", d ? " .." : "");
    int ok = kit(&o, a, b, c, d);
    hist_own(ok ? "done" : "failed", title, x.p);
    nproj = 0;                                               /* read again when it is needed */
    if (ok && text) req_text(r, id, (int)strlen(id));
    char t[400];
    ksnprintf(t, sizeof t, "It did not work: %s", kit_why(&o));
    req_end(r, ok ? 0 : -EIO, 0, ok ? "" : t);
    sb_free(&o);
    sb_free(&x);
}
static void new_yes(struct req *r, int how)
{
    char id[40];
    (void)how;
    strlcpy(id, r->proj, sizeof id);
    act_net_never(id);                                       /* left over from an app of that name */
    own_app_out_set(id, 0);
    kit_yes(r, "Make a new app", "new", id, r->n ? "--python" : "--name", r->n ? 0 : r->s, 1);
}
/* The name stays with its request (r->s, the project's id in r->proj, r->n python): the next wish must not change what a card that stands there does.
 * One that is taken gets a number: the owner sees it on the card */
static int new_set(struct req *r, const char *name, int python)
{
    char t[80], base[40], *new_id = r->proj, *new_name = r->s;
    strlcpy(t, name, sizeof t);
    for (int i = 0, l; t[i]; i += l) {                       /* the model wrote it: only what can be seen */
        uint32_t cp;
        l = KMAX(utf8_decode(t + i, strlen(t + i), &cp), 1);
        if (t[i] == '"' || !plain_text(t + i, l, 0)) memset(t + i, ' ', (size_t)l);
    }
    if (!make_id(t, new_id)) return -EINVAL;
    strlcpy(new_name, t, 64);
    r->n = python;
    strlcpy(base, new_id, sizeof base);
    base[21] = 0;
    for (int l = (int)strlen(base); l && base[l - 1] == '-'; l--) base[l - 1] = 0;
    for (int j = 2; (proj_of(new_id) || !strcmp(new_id, KP_DEVIOS) || folder_path(new_id)) && j < 100; j++) {
        ksnprintf(new_id, sizeof r->proj, "%s-%d", base, j);
        ksnprintf(new_name, 64, "%.56s %d", t, j);
    }
    return 0;
}
static void new_ask(struct req *r)
{
    char w[400], x[300];
    const char *new_name = r->s, *new_id = r->proj;
    int new_python = r->n;
    ksnprintf(w, sizeof w, "A new project \"%s\" is made and opened. In its folder DeviBuilder then writes, builds and starts without asking again.", new_name);
    ksnprintf(x, sizeof x, "appkit new %s %s%s%s%s\n" PROJECTS "/%s", new_id, new_python ? "--python" : "--name", new_python ? "" : " \"", new_python ? "" : new_name, new_python ? "" : "\"", new_id);
    struct kcard k = { .title = "Make a new app", .what = w, .exact = x, .yes = "Make it" };
    req_ask(r, &k, new_yes);
}

/* the owner types the name: into our window, so their OK is the yes */
static ui_window *nw;
static ui_widget *nf;
static struct req *nr;
static int name_event(const struct ui_event *ev)
{
    if (ev->win != nw) return 0;
    struct req *r = nr;
    if (ev->type == UI_EV_DESTROY) { nw = 0; nr = 0; if (r) req_end(r, -ECANCELED, 0, ""); return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    char b[80] = "";
    ui_widget_text(nf, b, sizeof b);
    nr = 0;
    ui_window_close(nw);
    if (!r) return 1;
    if (ev->command.id == 2 || !*b) req_end(r, -ECANCELED, 0, "");
    else if (new_set(r, b, 0)) req_end(r, -EINVAL, 0, "The name needs at least one letter from a to z.");
    else new_yes(r, CARD_YES);
    return 1;
}
static void name_ask(struct req *r)
{
    if (nw) { ui_window_focus(nw); req_end(r, -ECANCELED, 0, ""); return; }
    struct ui_window_desc d = { .title = "New app", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 420, .h = 150, .flags = UI_WIN_DIALOG, .icon = UI_ICON_PROGRAM, .on_event = name_event };
    if (!(nw = ui_window_open(&d))) { req_end(r, -ENOMEM, 0, "No window could be opened."); return; }
    nr = r;
    ui_label(nw, 24, 18, 372, 20, "What is the app called?", 0);
    nf = ui_textfield(nw, 24, 46, 372, 32, "", 1);
    ui_widget_focus(nf);
    ui_widget *ok = ui_button(nw, 300, 98, 96, 32, "OK", 1);
    ui_button_set_style(ok, UI_BUTTON_DEFAULT);
    ui_button(nw, 196, 98, 96, 32, "Cancel", 2);
}

static void add_yes(struct req *r, int how) { (void)how; kit_yes(r, "Add to Start", "add", r->s, 0, 0, 0); }
static void remove_yes(struct req *r, int how) { (void)how; kit_yes(r, "Take out of Start", "remove", r->s, 0, 0, 0); }
static void net_yes(struct req *r, int how)
{
    (void)how;
    int e = act_net_allow(r->s);
    hist_own(e ? "failed" : "done", "Let this app use the internet", r->s);
    req_end(r, e ? -EIO : 0, 0, e ? "It could not be written down. The app stays without the internet." : "");
}
/* "Run NAME outside the fence?" (own.h, OWN_APPS_OUT; docs/keeper.md).  A switch of the owner's like the window's own: only the click on this card writes it,
 * in Full mode too, never "Always".  The model may ask for it (ask_outside_fence, its reason stands under "DeviBuilder says"), the owner's link too, and the
 * first fence refusal of a trial run (app_out_offer).  "Not now" holds until the keeper ends: then nothing asks again for that app */
static char out_no[16][40];
static int nout_no;
static int out_declined(const char *id) { for (int i = 0; i < nout_no; i++) if (!strcmp(out_no[i], id)) return 1; return 0; }
static void out_decline(const char *id) { if (!out_declined(id)) strlcpy(out_no[nout_no++ % 16], id, 40); if (nout_no > 16) nout_no = 16; }
static const char OUT_EXACT[] = "For this app only, until you put the fence back: its own program and what it starts, from its next start, in DeviBuilder and from Start, its later versions too.\n"
                                "Its build and the looks DeviBuilder takes of it stay behind the fence, and so do all other apps.\n"
                                "On this computer only: a copy of the app that is shared or exported runs behind the fence elsewhere.\n"
                                "This is only about the app. Changes of DeviOS and the kernel that you ask DeviBuilder for go its own way as before: a card for each, or Full mode.";
static const char OUT_UNDO[] = "\"Put the fence back\" undoes it: in DeviBuilder at the app, or Settings, DeviBuilder, Apps outside the fence.";
static void out_card(struct kcard *k, const char *name, int refused, char *w, int cap)
{
    static char title[120];
    ksnprintf(title, sizeof title, "Run \"%.60s\" outside the fence?", name);
    k->title = title;
    ksnprintf(w, (size_t)cap, "\"%s\" %s Behind the fence an app has its window, sound and its own files, and nothing else of this computer.\n"
              "Outside the fence it is an ordinary program of yours: it can do whatever your account can. It can read, change and delete your files and the "
              "system's, use devices and the kernel's calls, reach the network, and start other programs. Nothing stands between it and the system, and a "
              "mistake in it can do harm.", name, refused ? "asked for something the fence held back while you tried it." : "may need more than the fence lets an app do.");
    k->what = w;
    k->exact = OUT_EXACT;
    k->undo = OUT_UNDO;
    k->yes = "Allow";
    k->no = "Not now";
    k->strong = 1;
    k->owner_only = 1;
}
static void out_set(const char *id)                          /* after the click on the card: nothing else calls it with 1 */
{
    int e = own_app_out_set(id, 1);
    hist_own(e ? "failed" : "done", "Run this app outside the fence", proj_name(id) ? proj_name(id) : id);
    klog(KLOG_WARN, TAG ": an app runs outside the fence from its next start (the owner's click)%s", e ? " (it could not be written)" : "");
    nproj = 0;
}
static void out_yes(struct req *r, int how)
{
    if (how != CARD_YES) return;
    out_set(r->proj);
    req_end(r, own_app_out(r->proj) ? 0 : -EIO, 0, own_app_out(r->proj) ? "" : "It could not be written down. The app stays behind the fence.");
}
static void out_back_yes(struct req *r, int how)
{
    if (how != CARD_YES) return;
    int e = own_app_out_set(r->proj, 0);
    hist_own(e ? "failed" : "done", "Put the fence back", proj_name(r->proj) ? proj_name(r->proj) : r->proj);
    klog(KLOG_WARN, TAG ": an app runs behind the fence again from its next start%s", e ? " (it could not be written)" : "");
    req_end(r, e, 0, e ? "It could not be written." : "");
}
static void out_ask(struct req *r, struct kp_r *f, const char *name)
{
    static char w[900], says[700];
    uint32_t n = 0;
    const char *why = kp_gt(f, 600, &n);
    struct kcard k = { 0 };
    strlcpy(r->proj, r->s, sizeof r->proj);
    if (f->bad) { req_end(r, -EINVAL, 0, "That is not a way to ask for it."); return; }
    if (own_app_out(r->proj)) {
        ksnprintf(w, sizeof w, "\"%s\" can do whatever your account can. Put the fence back, and from its next start it has its window, sound and its own files again, "
                  "and nothing else of this computer.", name);
        static char title[120];
        ksnprintf(title, sizeof title, "\"%.60s\" runs outside the fence", name);
        k = (struct kcard){ .title = title, .what = w, .exact = "", .yes = "Put the fence back", .no = "Leave it outside", .owner_only = 1 };
        req_ask(r, &k, out_back_yes);
        return;
    }
    if (out_declined(r->proj)) { req_end(r, -EACCES, 0, "The owner said not now. It stays behind the fence: the owner can let it out at the app in DeviBuilder."); return; }
    out_card(&k, name, 0, w, sizeof w);
    if (n && plain_text(why, (int)n, 1)) { strlcpy(says, why, sizeof says); k.says = says; }
    req_ask(r, &k, out_yes);
}
static void out_no_req(struct req *r) { if (r->type == W_CARD && r->n == KC_OUT && !own_app_out(r->proj)) out_decline(r->proj); }

/* the keeper itself, after the first fence refusal while a trial run of this app runs: no request waits, the card is ours */
static char offer_id[40];
static void offered(int how, void *arg)
{
    (void)arg;
    if (how == CARD_YES && id_ok(offer_id)) out_set(offer_id);
    else if (how == CARD_NO || how == CARD_LATE) out_decline(offer_id);
    offer_id[0] = 0;
}
void app_out_offer(const char *id)
{
    static char w[900];
    struct kcard k = { 0 };
    const char *name = proj_name(id);
    if (kp_chat || !name || !id_ok(id) || own_app_out(id) || out_declined(id) || offer_id[0] || card_up(0) || card_up(1) || often()) return;
    out_decline(id);                                         /* once in this keeper's life, whatever the answer */
    strlcpy(offer_id, id, sizeof offer_id);
    out_card(&k, plain_text(name, (int)strlen(name), 0) ? name : id, 1, w, sizeof w);
    k.done = offered;
    if (card_open(&k)) { offer_id[0] = 0; klog(KLOG_WARN, TAG ": the question could not be shown"); }
}

/* `dv-builder --app-fences` (Settings, DeviBuilder, Apps outside the fence): our own window with each app the owner let out and "Put the fence back"
 * for each.  Back behind the fence is the safe way: the click needs no card.  Out only by the card above */
static ui_window *fw;
static char fids[12][40];
static int nfid;
static int fences_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_DESTROY) { fw = 0; return 0; }
    if (ev->type != UI_EV_COMMAND) return 0;
    int i = ev->command.id - 1;
    if (i >= 0 && i < nfid && own_app_out(fids[i])) {
        int e = own_app_out_set(fids[i], 0);
        hist_own(e ? "failed" : "done", "Put the fence back", proj_name(fids[i]) ? proj_name(fids[i]) : fids[i]);
        klog(KLOG_WARN, TAG ": an app runs behind the fence again from its next start%s", e ? " (it could not be written)" : "");
        nproj = 0;
    }
    ui_window_close(fw);
    fw = 0;
    if (i >= 0) app_fences();                                /* the list as it is now; OK (0) only closes it */
    return 1;
}
void app_fences(void)
{
    char ids[12][40], t[200];
    int n = own_app_out_list(ids, 12), h = n ? 96 + n * 44 : 150;
    if (fw) ui_window_close(fw);
    struct ui_window_desc d = { .title = "Apps outside the fence", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 560, .h = h, .flags = UI_WIN_DIALOG,
                                .icon = UI_ICON_WARNING, .on_event = fences_event };
    if (!(fw = ui_window_open(&d))) { klog(KLOG_WARN, TAG ": the list could not be shown"); return; }
    nfid = n;
    ui_label(fw, 20, 14, 520, 40, n ? "These apps you made run outside the fence: each can do whatever your account can. Put the fence back, and from its next start it "
                                      "has its window, sound and its own files again." : "None. Every app you made with DeviBuilder runs behind the fence.", UI_TEXT_WRAP);
    for (int i = 0; i < n; i++) {
        const char *nm = proj_name(ids[i]);
        strlcpy(fids[i], ids[i], sizeof fids[i]);
        ksnprintf(t, sizeof t, "%s", nm && plain_text(nm, (int)strlen(nm), 0) ? nm : ids[i]);
        ui_label(fw, 20, 66 + i * 44, 330, 30, t, 0);
        ui_button(fw, 370, 62 + i * 44, 170, 34, "Put the fence back", i + 1);
    }
    ui_button_set_style(ui_button(fw, 440, h - 48, 100, 34, "OK", 0), UI_BUTTON_DEFAULT);
}

/* "Delete NAME?" ("also want to delete old projects I no longer want to use"): the owner's command or link in the window, never
 * the model's, and always a card (Full mode too, never "Always").  Yes: the folder with every kept version goes to PROJECTS/.trash/ID-TIME, the app out
 * of Start as KC_REMOVE takes it (what the app saved for itself stays), its internet and its fence are forgotten.  K_TEXT names the trash folder: the
 * window moves the project's talks to its own trash under that name (bld_proj.c).  There is no other way back for a folder on DeviOS (Files' ~/.trash
 * is a folder to look in), so it stays TRASH_DAYS and trash_sweep() erases it then.  DeviOS itself is no project of the list: never deleted */
#define TRASH PROJECTS "/.trash"
#define TRASH_DAYS 7
static int made_here(const char *id);
void trash_sweep(void)                                       /* at the start and after a delete: what was deleted more than TRASH_DAYS ago goes for good */
{
    struct vfs_dirent de;
    int err, n = 0;
    char names[16][104], p[300];
    long long now = (long long)clock_time();
    vfs_file *d = vfs_open(TRASH, O_RDONLY, 0, &err);
    while (d && n < 16 && vfs_readdir(d, &de) == 1) {
        const char *z = strrchr(de.name, '-');
        long long when = z ? (long long)kstrtol(z + 1, 0, 10) : 0;
        if (when > 0 && now - when > (long long)TRASH_DAYS * 86400 && strlen(de.name) < sizeof names[0]) strlcpy(names[n++], de.name, sizeof names[0]);
    }
    if (d) vfs_close(d);
    for (int i = 0; i < n; i++) { ksnprintf(p, sizeof p, TRASH "/%s", names[i]); own_rm_tree(p); }
    if (n) klog(KLOG_INFO, TAG ": %d deleted project%s erased after %d days in the trash", n, n == 1 ? "" : "s", TRASH_DAYS);
}
static void delete_yes(struct req *r, int how)
{
    char id[40], name[64], from[200], to[200], folder[80];
    struct sb o = { 0 };
    const struct pr *p = proj_of(r->s);
    (void)how;
    if (!p || !strcmp(r->s, KP_DEVIOS) || !made_here(r->s)) { req_end(r, -EPERM, 0, "There is no such project."); return; }
    strlcpy(id, p->id, sizeof id);
    strlcpy(name, p->name, sizeof name);
    int start = p->start;
    ksnprintf(folder, sizeof folder, "%s-%lld", id, (long long)clock_time());
    ksnprintf(from, sizeof from, PROJECTS "/%s", id);
    ksnprintf(to, sizeof to, TRASH "/%s", folder);
    vfs_mkdir_p(TRASH, 0755);
    int e = dv_rename(from, to);
    if (e) {
        hist_own("failed", "Delete a project", name);
        req_end(r, e, 0, "Its folder could not be moved to the trash, so nothing was deleted.");
        return;
    }
    if (start && !kit(&o, "remove", id, 0, 0)) klog(KLOG_WARN, TAG ": a deleted project's app could not be taken out of Start");
    sb_free(&o);
    act_net_never(id);
    own_app_out_set(id, 0);
    hist_own("done", "Delete a project", name);
    klog(KLOG_INFO, TAG ": a project went to the trash (%d days)", TRASH_DAYS);
    nproj = 0;                                               /* read again when it is needed */
    trash_sweep();
    req_text(r, folder, (int)strlen(folder));
    req_end(r, 0, 0, "");
}
static int made_here(const char *id)                         /* only a folder DeviBuilder made (its app.conf) and no git tree */
{
    char f[200];
    struct vfs_stat st;
    ksnprintf(f, sizeof f, PROJECTS "/%s/.git", id);
    if (!vfs_lstat(f, &st)) return 0;
    ksnprintf(f, sizeof f, PROJECTS "/%s/app.conf", id);
    return !vfs_lstat(f, &st) && S_ISREG(st.mode);
}
static void delete_ask(struct req *r, const char *name)
{
    char w[800], x[700], title[120];
    const struct pr *p = proj_of(r->s);
    int start = p && p->start;
    if (!made_here(r->s)) { req_end(r, -EPERM, 0, "Only a project DeviBuilder made can be deleted here: this folder has no app.conf or is a git tree."); return; }
    ksnprintf(title, sizeof title, "Delete \"%.60s\"?", name);
    ksnprintf(w, sizeof w, "The project \"%s\" goes: its folder with the source and every kept version, and your talks with DeviBuilder about it.%s "
              "What the app saved for itself stays. All of it is kept %d days in DeviBuilder's trash, then erased.",
              name, start ? " Its entry in the Start menu and its copy there go too." : "", TRASH_DAYS);
    ksnprintf(x, sizeof x, PROJECTS "/%s -> " TRASH "/%s-TIME\n" KP_TALKS "/project-%s.state, project-%s~N.state, old-project-%s-*.state -> " KP_TALKS "/.trash/%s-TIME%s%s",
              r->s, r->s, r->s, r->s, r->s, r->s, start ? "\nappkit remove " : "", start ? r->s : "");
    struct kcard k = { .title = title, .what = w, .exact = x, .yes = "Delete it", .no = "Keep it", .strong = 1, .owner_only = 1,
                       .undo = "For 7 days it can be brought back by hand: its folder from " TRASH ", its talks from " KP_TALKS "/.trash, moved back where they were." };
    req_ask(r, &k, delete_yes);
}

static void card_ask(struct req *r, struct kp_r *f)
{
    int what = (int)kp_gu(f);
    char w[500], x[400];
    strlcpy(r->s, kp_gt(f, 39, 0), sizeof r->s);
    const char *n = f->bad ? 0 : proj_name(r->s), *id = r->s;
    if (!n) { req_end(r, -EPERM, 0, "There is no such project."); return; }
    char name[64];
    strlcpy(name, plain_text(n, (int)strlen(n), 0) ? n : id, sizeof name);
    if (what == KC_OUT) { r->n = KC_OUT; out_ask(r, f, name); return; }
    if (what == KC_DELETE) { r->n = KC_DELETE; delete_ask(r, name); return; }
    ksnprintf(x, sizeof x, "appkit %s %s\n/usr/share/applications/my-%s.desktop\n/usr/share/icons/hicolor/48x48/apps/my-%s.png, 128x128 too\n/var/lib/appkit/apps/my-%s and made/%s.conf", what == KC_ADD ? "add" : "remove", id, id, id, id, id);
    struct kcard k = { .exact = x, .what = w };
    if (what == KC_ADD) {
        k.title = "Add to Start";
        k.yes = "Add it";
        ksnprintf(w, sizeof w, "\"%s\" as it is now is copied and gets an entry and an icon in the Start menu. It starts from there behind the same fence as here. \"Take out of Start\" undoes this.", name);
        req_ask(r, &k, add_yes);
    } else if (what == KC_REMOVE) {
        k.title = "Take out of Start";
        k.yes = "Take it out";
        ksnprintf(w, sizeof w, "The copy of \"%s\", its entry and its icon in the Start menu are deleted. The project and what the app has saved stay; it can be added again.", name);
        req_ask(r, &k, remove_yes);
    } else if (what == KC_NET) {
        k.title = "Let this app use the internet";
        k.yes = "Let it";
        ksnprintf(w, sizeof w, "\"%s\" may then talk to any computer on the internet and send there what you type into it. This computer and your home network stay closed to it. "
                  "It holds from its next start on, for later versions too, until you take it back at the left.", name);
        ksnprintf(x, sizeof x, "a new file %s/internet/%s", KP_DIR, id);
        req_ask(r, &k, net_yes);
    } else req_end(r, -EPERM, 0, "");
}

/* ------------------------------------------------------------ the administrative actions */
/* a line to the window's step (bld_steps.c steps_said): "cmd ", "tail ", "ran ".  K_LINE holds 8 KB: a longer text keeps its start (cmd) or its end */
static void act_say(struct req *r, const char *word, const char *t, int n, int end)
{
    char b[7900];
    int w = (int)strlen(word), most = (int)sizeof b - w - 1, from = 0;
    if (n > most) {
        if (end) { from = n - most; while (from < n && ((uint8_t)t[from] & 0xC0) == 0x80) from++; }
        else { n = most; while (n > 0 && ((uint8_t)t[n] & 0xC0) == 0x80) n--; }
    }
    memcpy(b, word, (size_t)w);
    int k = w;
    for (int i = from; i < n && k < (int)sizeof b - 1; i++) if (t[i]) b[k++] = t[i];
    b[k] = 0;
    req_line(r, b);
}
static void act_tail(struct req *r)                          /* while it runs: the end of its output, when it has changed (r->n: its length then) */
{
    const struct sb *o = act_output(r->act);
    int h = o ? o->n : 0;
    for (int i = KMAX(h - 256, 0); o && i < o->n; i++) h = h * 31 + (uint8_t)o->p[i];
    if (!o || !o->n || h == r->n || clock_ms() - r->t < 400) return;
    r->n = h;
    r->t = clock_ms();
    act_say(r, "tail ", o->p, o->n, 1);
}
static void act_ask(struct req *r, struct kp_r *f)
{
    char name[80];
    uint32_t n;
    struct sb why = { 0 };
    strlcpy(name, kp_gt(f, 79, 0), sizeof name);
    const char *args = kp_gt(f, 300 * KP_KB, &n);
    if (f->bad || !act_known(name)) { req_end(r, -EPERM, 0, "There is no such action."); return; }
    if (r->proj[0] && id_ok(r->proj) && !kp_chat && folder_path(r->proj))                  /* a folder the owner opened; one too long for it: none */
        strlcpy(act_here, strlen(folder_path(r->proj)) < sizeof act_here ? folder_path(r->proj) : "", sizeof act_here);
    else if (r->proj[0] && id_ok(r->proj) && !kp_chat) ksnprintf(act_here, sizeof act_here, PROJECTS "/%s", r->proj);       /* the asking session's project (W_USE) */
    else act_here[0] = 0;
    int id = act_propose(name, args, (int)n, &why);
    if (id <= 0) {
        req_text(r, why.p ? why.p : "Refused.", why.p ? why.n : 8);
        req_end(r, -EPERM, 0, why.p ? why.p : "Refused.");
    } else {
        struct kcard k = { .act = id };
        struct sb c = { 0 };
        int line = act_command(id, &c);
        if (c.n) act_say(r, line ? "cmd " : "did ", c.p, c.n, 0);
        sb_free(&c);
        r->act = id;
        r->n = 0;
        r->t = 0;
        req_ask(r, &k, 0);
    }
    sb_free(&why);
}
static void act_over(struct req *r, int st)                  /* it has ended, one way or another */
{
    struct sb t = { 0 }, s = { 0 };
    int id = r->act;
    const struct sb *o = act_output(id);
    int code, ms;
    if (act_ran(id, &code, &ms)) { char l[48]; ksnprintf(l, sizeof l, "ran %d %d", code, ms); req_line(r, l); }
    act_line(id, &t);
    act_result(id, &s);
    req_text(r, t.p, t.n);
    req_text(r, s.p, s.n);
    if (o && o->n) req_text(r, o->p, o->n);
    r->act = 0;
    req_end(r, st == ACT_DONE ? 0 : st == ACT_NO ? -EACCES : st == ACT_LATE ? -ETIMEDOUT : st == ACT_STOPPED ? -ECANCELED : -EIO, (uint32_t)st, t.p ? t.p : "");
    sb_free(&t);
    sb_free(&s);
}

/* ------------------------------------------------------------ the line to the model: to the address of the settings only
 * Several of the window's sessions ask at once:  So that the bots are not starved, at most `parallel` (chat.conf, 1 to NET_MAX,
 * default PAR_DEFAULT) run at once; the others wait in the order they came, so every session gets its turn.  A waiting one hears K_LINE "queued N"
 * (N ahead of it), then "asking" when it goes out. */
#define PAR_DEFAULT 4
static char host[64], mname[96];
static int port, parallel = PAR_DEFAULT;
static void conf_line(const char *k, const char *v)
{
    long p = kstrtol(v, 0, 10);
    if (!*v) return;
    if (!strcmp(k, "host")) strlcpy(host, v, sizeof host);
    else if (!strcmp(k, "model")) strlcpy(mname, v, sizeof mname);
    else if (!strcmp(k, "port") && p > 0 && p < 65536) port = (int)p;
    else if (!strcmp(k, "parallel") && p > 0) parallel = (int)KMIN(p, (long)NET_MAX);
}
static void conf_load(void)                                  /* as chat_talk.c does for Chat */
{
    static const char *const env[3][2] = { { "host", "DV_CHAT_HOST" }, { "port", "DV_CHAT_PORT" }, { "model", "DV_CHAT_MODEL" } };
    char *d = 0;
    size_t n = 0;
    host[0] = 0;
    port = 8000;
    parallel = PAR_DEFAULT;
    mname[0] = 0;
    for (int i = 0; i < 3; i++) { const char *v = dv_getenv(env[i][1]); if (v) conf_line(env[i][0], v); }
    if (vfs_read_all("/etc/devios/chat.conf", (void **)&d, &n, 8192) || !d) return;
    for (char *l = d, *e; l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *eq = strchr(l, '='), *z = l + strlen(l);
        if (*l == '#' || !eq) continue;
        while (z > eq + 1 && k_isspace((uint8_t)z[-1])) *--z = 0;
        *eq++ = 0;
        while (*eq == ' ' || *eq == '\t') eq++;
        conf_line(l, eq);
    }
    kmfree(d);
}
void model_name(char *o, int cap) { conf_load(); strlcpy(o, mname, (size_t)cap); }

static void model_next(void);
static void on_data(void *u, const char *p, int n)
{
    struct req *r = u;
    struct kp_w w = { 0 };
    if (!r->id || !r->net) return;
    kp_t(&w, p, n);
    if (kp_send(&K, K_DATA, r->id, &w)) { net_end(r->net - 1); r->net = 0; req_end(r, NE_LOST, 0, "The answer was too large."); model_next(); }
}
static void on_done(void *u, int err, int http)
{
    struct req *r = u;
    if (!r->net) return;
    r->net = 0;
    req_end(r, err, (uint32_t)http, "");
    model_next();
}
static int model_running(void) { int n = 0; for (int i = 0; i < (int)KARRAY_SIZE(R); i++) n += R[i].busy && R[i].net; return n; }
static void model_go(struct req *r)                          /* r->op: KM_*; r->out: the body */
{
    static const char *const path[] = { 0, "/props", "/v1/models", "/v1/chat/completions" };
    char was[96];
    int h = 0;
    strlcpy(was, mname, sizeof was);
    conf_load();
    if (strcmp(was, mname)) { struct kp_w w = { 0 }; kp_t(&w, mname, -1); kp_send(&K, K_MODEL, 0, &w); }
    struct sb b = r->out;
    memset(&r->out, 0, sizeof r->out);
    int e = net_go(host, port, path[r->op], r->op == KM_CHAT ? &b : 0, r, on_data, on_done, &h);
    sb_free(&b);
    if (e) { req_end(r, e, 0, ""); return; }
    r->net = h + 1;
}
static void model_next(void)                                 /* a place is free: the oldest that waits goes */
{
    while (nmq && model_running() < parallel) {
        struct req *r = mq[0];
        memmove(mq, mq + 1, sizeof mq[0] * (size_t)--nmq);
        req_line(r, "asking");
        model_go(r);
    }
    for (int i = 0; i < nmq; i++) { char l[24]; ksnprintf(l, sizeof l, "queued %d", i); req_line(mq[i], l); }
}
static void model_off(struct req *r)                         /* the request ends: its connection, its place in the line */
{
    if (r->net) { net_end(r->net - 1); r->net = 0; }
    for (int i = 0; i < nmq; i++) if (mq[i] == r) { memmove(mq + i, mq + i + 1, sizeof mq[0] * (size_t)(--nmq - i)); i--; }
}
static void model_ask(struct req *r, struct kp_r *f)
{
    uint32_t what = kp_gu(f), n;
    const char *t = kp_gt(f, 32 * KP_MB - 64, &n);
    if (f->bad || what < KM_PROPS || what > KM_CHAT) { req_end(r, -EINVAL, 0, ""); return; }
    if (what == KM_CHAT) sb_put(&r->out, t, (int)n);
    if (r->out.bad) { req_end(r, NE_MEM, 0, ""); return; }
    r->op = (int)what;
    conf_load();
    if (model_running() < parallel && !nmq) { model_go(r); return; }
    if (nmq >= (int)KARRAY_SIZE(mq)) { req_end(r, -EBUSY, 0, "Too many questions to the model at once."); return; }
    mq[nmq++] = r;
    model_next();
}

/* ------------------------------------------------------------ what goes along with a question */
static void attach(struct req *r, struct att *a, const char *name)            /* and ends it */
{
    struct kp_w w = { 0 };
    struct sb raw = { 0 };
    int kind = a->kind == A_TEXT ? 1 : pic_bytes(a, &raw), e = 0;
    const char *front = a->screen && pic_front() ? pic_front() : "";
    kp_u(&w, (uint32_t)kind);
    kp_u(&w, (uint32_t)a->screen);
    kp_t(&w, name, -1);
    kp_t(&w, a->about, -1);
    if (kind == 1) kp_t(&w, a->data.p ? a->data.p : "", a->data.n); else kp_t(&w, raw.p ? raw.p : "", raw.n);
    kp_t(&w, plain_text(front, (int)strlen(front), 0) ? front : "", -1);
    if (!kind || a->data.bad) { e = -EIO; kmfree(w.p); }
    else if (r->id) e = kp_send(&K, K_ATTACH, r->id, &w);
    sb_free(&raw);
    sb_free(&a->data);
    image_free(&a->pic);
    req_end(r, e, 0, !e ? "" : e == -EMSGSIZE ? "That is too large to be sent." : "It could not be sent.");
}

/* The picture of the screen, without DeviBuilder: the window closes its own (K_HIDE, W_HIDDEN), dv-compositor leaves ours out for a moment and
 * says which window is in front then.  Without that our windows are in the picture. */
static struct dvwl_conn *sc;
static struct dvwl_obj *scr;
static int shot_at;                                          /* 1 waits for the window, 2 for the screen to be drawn without us */
static uint64_t shot_t;
static void shot_go(struct req *r, int how)
{
    (void)how;
    if (shot) { req_end(r, -EBUSY, 0, "The picture is being taken already."); return; }
    shot = r;
    shot_at = 1;
    shot_t = clock_ms();
    window_hide(1);
}
static void shot_tick(void)
{
    uint64_t t = clock_ms();
    int err = 0;
    if (!shot_at) return;
    if (shot_at == 1) {
        if (!window_hidden() && t - shot_t < 1500) return;
        if ((sc = dvwl_connect(0, &err)) && (scr = screen_bind(sc))) { dvwl_send(scr, 1); dvwl_flush(sc); }
        shot_at = 2;
        shot_t = t;
        return;
    }
    if (t - shot_t < 400) return;                            /* until the screen has been drawn without us */
    struct att a;
    memset(&a, 0, sizeof a);
    int e = shot ? pic_screen(&a) : -ECANCELED;
    if (scr) { if (!e) dvwl_send(scr, 0); dvwl_send(scr, 2); dvwl_roundtrip(sc); }
    if (sc) dvwl_disconnect(sc);
    sc = 0;
    scr = 0;
    shot_at = 0;
    window_hide(0);
    struct req *r = shot;
    shot = 0;
    if (!r) { image_free(&a.pic); sb_free(&a.data); return; }
    if (e) {
        klog(KLOG_WARN, "dv-builder: no picture of the screen (%s)", kstrerror(-e));
        req_end(r, e, 0, "The picture of the screen could not be taken.");
    } else attach(r, &a, "This screen");
}
static void shot_again(struct req *r, int front)
{
    struct att a;
    memset(&a, 0, sizeof a);
    if (pic_use(&a, front)) { req_end(r, -ENOENT, 0, "The picture is not there any more. Take it again."); return; }
    char name[80];
    strlcpy(name, a.name, sizeof name);
    attach(r, &a, name);
}

/* a file: the owner chooses it in our window */
static ui_window *pw;
static struct req *pr_;
static char last[1024] = "/home/user";                      /* the folder the file window opens in */
static int pick_event(const struct ui_event *ev)
{
    if (ev->win != pw) return 0;
    struct req *r = pr_;
    if (ev->type == UI_EV_DESTROY) { pw = 0; pr_ = 0; if (r) req_end(r, -ECANCELED, 0, ""); return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    const char *path = ev->command.value >= 0 && ev->command.text ? ev->command.text : "", *base = strrchr(path, '/');
    char why[200], p[1024];
    struct att a;
    strlcpy(p, path, sizeof p);
    pr_ = 0;
    if (r && base) {
        memset(&a, 0, sizeof a);
        if (base > path && base - path < (long)sizeof last) { memcpy(last, path, (size_t)(base - path)); last[base - path] = 0; }
        if (file_attach(&a, p, why, sizeof why)) { sb_free(&a.data); image_free(&a.pic); req_end(r, -EIO, 0, why); }
        else { const char *n = strrchr(p, '/') + 1; attach(r, &a, plain_text(n, (int)strlen(n), 0) ? n : "a file"); }
    } else if (r) req_end(r, -ECANCELED, 0, "");
    ui_window_close(pw);
    return 1;
}
static void pick_ask(struct req *r)
{
    if (pw) { req_end(r, -EBUSY, 0, "The window to choose a file is open already."); return; }
    struct ui_window_desc d = { .title = "A file for DeviBuilder", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 400, .h = 80, .flags = UI_WIN_DIALOG, .icon = UI_ICON_FILE, .on_event = pick_event };
    if (!(pw = ui_window_open(&d))) { req_end(r, -ENOMEM, 0, "No window could be opened."); return; }
    pr_ = r;
    ui_label(pw, 20, 16, 360, 48, "The file you choose is sent to the language model on your own PC.", UI_TEXT_WRAP);
    ui_file_dialog(pw, UI_FD_OPEN, "Choose a file to send", last, 0, 1);
}

/* What was copied: a program gets it only while a window of its own has the keyboard, so a small one comes and goes.  A changed window: a card, and
 * that has it already. */
int ui_clip_has_text(void);
static ui_window *cw;
static struct req *clip;
static uint64_t clip_t;
static int clip_event(const struct ui_event *ev) { if (ev->type == UI_EV_DESTROY && ev->win == cw) cw = 0; return ev->type == UI_EV_DESTROY; }
static void clip_take(struct req *r, int how)
{
    static char b[FILE_MAX + 1];
    struct att a;
    (void)how;
    int n = ui_clipboard_get(b, sizeof b);
    if (n <= 0) { req_end(r, -ENOENT, 0, "Nothing with text is copied."); return; }
    if (n > FILE_MAX) { req_end(r, -EFBIG, 0, "What is copied is too long: 256 KB at most."); return; }
    if (secret_text(b, n)) { memset(b, 0, sizeof b); req_end(r, -EACCES, 0, "There is a key or a password in what is copied, so DeviBuilder does not take it."); return; }
    memset(&a, 0, sizeof a);
    redact(&a.data, b, n, 0);
    memset(b, 0, sizeof b);
    a.kind = A_TEXT;
    ksnprintf(a.about, sizeof a.about, "text, %d KB", (a.data.n + 1023) / 1024);
    attach(r, &a, "What was copied");
}
static void clip_tick(void)
{
    if (!clip || !(ui_clip_has_text() || clock_ms() - clip_t > 700) || clock_ms() - clip_t < 150) return;
    struct req *r = clip;
    clip = 0;
    clip_take(r, 0);
    if (cw) ui_window_close(cw);
}
static void clip_ask(struct req *r)
{
    if (asks("Send what you copied", "the text that was copied last")) {
        struct kcard k = { .title = "Send what you copied", .what = "The changed DeviBuilder asks for the text that you copied last, wherever that was. It is sent to the language model on your own PC.", .exact = "", .yes = "Send it" };
        req_ask(r, &k, clip_take);
        return;
    }
    if (clip) { req_end(r, -EBUSY, 0, ""); return; }
    struct ui_window_desc d = { .title = "DeviBuilder", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 260, .h = 60, .flags = UI_WIN_DIALOG | UI_WIN_NO_TASKBAR, .on_event = clip_event };
    if (!cw && (cw = ui_window_open(&d))) ui_label(cw, 20, 20, 220, 20, "Taking what you copied", 0);
    clip = r;
    clip_t = clock_ms();
}

/* ------------------------------------------------------------ what it may know about this computer */
/* diagnose and watch_log (kp_diag.c): each in a copy of the keeper, so that its loop never waits; what it printed is the answer */
static int diag_fn(void *arg)
{
    struct req *r = arg;
    char *sp = strchr(r->s, ' '), *q;
    if (r->op == KF_WATCH) return watch_run(r->s, r->n);
    struct sb o = { 0 };
    int pid = sp ? (int)kstrtol(sp + 1, &q, 10) : 0;
    if (sp) *sp = 0;
    int e = diag_text(&o, r->s, pid);
    for (int i = 0; i < o.n; ) { long w = dv_write(1, o.p + i, (size_t)(o.n - i)); if (w <= 0) break; i += (int)w; }
    return e ? 2 : 0;
}
static void diag_fin(struct req *r, int rc)
{
    req_text(r, r->out.p, r->out.n);
    if (r->op == KF_WATCH && rc == 1) req_end(r, 0, 1, "");                 /* nothing came: it worked, in vain */
    else req_end(r, rc ? -EIO : 0, 0, rc && r->out.n ? r->out.p : "");
}
static int diag_ask(struct req *r, struct sb *o)
{
    int watching = 0;
    if (r->op == KF_WATCH) {
        for (int i = 0; i < (int)KARRAY_SIZE(R); i++) watching += R[i].busy && R[i].op == KF_WATCH && R[i].type == W_FACT && R[i].j.pid;
        if (watching >= 2) { sb_put(o, "Two waits for the log run already: wait for one of them.", -1); return -EBUSY; }
        const char *bad = km_ok(r->s);
        if (bad) { sb_put(o, bad, -1); return -EINVAL; }
        r->n = KCLAMP(r->n, 1, 30);
        return req_fork(r, diag_fn, r->n * 60000 + 15000, diag_fin) ? 1 : 0;
    }
    char name[32], *sp = strchr(r->s, ' '), *q;
    int pid = sp ? (int)kstrtol(sp + 1, &q, 10) : 0;
    if (sp && (*q || pid <= 0)) pid = -1;
    strlcpy(name, r->s, (size_t)KMIN((long)sizeof name, sp ? (long)(sp - r->s) + 1 : (long)sizeof name));
    int e = diag_check(o, name, pid);
    if (e) return e;
    return req_fork(r, diag_fn, 20000, diag_fin) ? 1 : 0;
}

static void found(struct sb *res, int vain)
{
    struct req *r = finder;
    finder = 0;
    if (!r) return;
    req_text(r, res->p, res->n);
    req_end(r, 0, (uint32_t)vain, "");
}
static void fact(struct req *r, int how)
{
    struct sb o = { 0 };
    int e = 0;
    (void)how;
    switch (r->op) {
    case KF_COMPUTER: facts_computer(&o); break;
    case KF_LOG: facts_log(&o, KCLAMP(r->n, 1, 400), r->s, r->by_hand); break;
    case KF_NUMBERS: facts_numbers(&o); break;
    case KF_PROGRAMS: facts_programs(&o, KCLAMP(r->n ? r->n : 25, 1, 60)); break;
    case KF_DISKS: facts_disks(&o); break;
    case KF_PACKAGES: facts_packages(&o, r->s); break;
    case KF_FILE: e = facts_file(&o, r->s); break;
    case KF_FOLDER: e = facts_folder(&o, r->s); break;
    case KF_DIAG: case KF_WATCH:
        if (!(e = diag_ask(r, &o))) { sb_free(&o); return; }
        if (e == 1) { sb_free(&o); return; }                 /* req_fork ended it */
        break;
    case KF_FIND: case KF_LARGEST:
        if (finder) { sb_put(&o, "It is still looking for something else: try again in a moment.", -1); e = -EBUSY; break; }
        if (!(e = find_start(&o, r->op == KF_LARGEST, r->s, found))) { finder = r; sb_free(&o); return; }
        break;
    default: e = -ENOSYS;
    }
    req_text(r, o.p, o.n);
    req_end(r, e, 0, e && o.n ? o.p : "");
    sb_free(&o);
}
static int many(void)                                        /* some of them take half a second: 20 at once, and two more each second */
{
    static int64_t room = 20000;
    static uint64_t t;
    uint64_t now = clock_ms();
    room = KMIN(room + (t ? (int64_t)(now - t) * 2 : 0), (int64_t)20000);
    t = now;
    if (room < 1000) return 1;
    room -= 1000;
    return 0;
}
/* list_folder, read_text_file, largest_files: a path that does not begin with / is one in the open project of the session that asks ("user/clippy");
 * it is made whole here, before every check.  Just talk has no project: the model is told to give the whole path */
static int fact_path(struct req *r, struct sb *o)
{
    char p[sizeof r->s];
    const char *t = r->s;
    if (r->op != KF_FILE && r->op != KF_FOLDER && r->op != KF_LARGEST) return 0;
    if (!*t || *t == '/') return 0;
    if (r->proj[0] && folder_path(r->proj)) {               /* a folder the owner opened: from there */
        while (t[0] == '.' && t[1] == '/') t += 2;
        if (!strcmp(t, ".")) t = "";
        if (ksnprintf(p, sizeof p, "%s%s%s", folder_path(r->proj), *t ? "/" : "", t) >= (int)sizeof p) { sb_put(o, "That path is too long.", -1); return -EINVAL; }
        strlcpy(r->s, p, sizeof r->s);
        return 0;
    }
    if (!r->proj[0] || !id_ok(r->proj) || (strcmp(r->proj, KP_DEVIOS) && !proj_of(r->proj))) {
        sb_put(o, "That is no full path, and no project is open to start it from. Give it from the start, like /home/user/Documents.", -1);
        return -EINVAL;
    }
    while (t[0] == '.' && t[1] == '/') t += 2;
    if (!strcmp(t, ".")) t = "";
    if (ksnprintf(p, sizeof p, PROJECTS "/%s%s%s", r->proj, *t ? "/" : "", t) >= (int)sizeof p) { sb_put(o, "That path is too long.", -1); return -EINVAL; }
    strlcpy(r->s, p, sizeof r->s);
    return 0;
}
static void fact_ask(struct req *r, struct kp_r *f)
{
    if (many()) { req_end(r, -EBUSY, 0, "Too many lookups at once: wait a moment."); return; }
    r->op = (int)kp_gu(f);
    strlcpy(r->s, kp_gt(f, 1000, 0), sizeof r->s);
    r->n = number(f, 1000);
    r->by_hand = kp_gu(f) != 0;
    if (f->bad) { req_end(r, -EINVAL, 0, "\"path\" is the full path of a file or folder, \"word\" one word."); return; }
    struct sb o = { 0 };
    int e = fact_path(r, &o);
    if (e) { req_text(r, o.p, o.n); req_end(r, e, 0, o.p); sb_free(&o); return; }
    if ((r->op == KF_FILE || r->op == KF_FOLDER) && !secret_path(r->s) && asks(r->op == KF_FILE ? "Read a file" : "Look into a folder", name_plain(r->s, 1000) ? r->s : "?")) {       /* what is private is refused anyway, without a card */
        char x[1100];
        if (!name_plain(r->s, 1000)) { req_end(r, -EINVAL, 0, "That is no path."); return; }
        ksnprintf(x, sizeof x, "%s", r->s);
        struct kcard k = { .title = r->op == KF_FILE ? "Read a file" : "Look into a folder", .what = "The changed DeviBuilder asks for this. What stands there goes into the talk and to the language model on your own PC.",
                           .exact = x, .yes = r->op == KF_FILE ? "Let it read this" : "Let it look" };
        req_ask(r, &k, fact);
        return;
    }
    fact(r, 0);
}

/* ------------------------------------------------------------ the history, for the owner */
/* The newest first, a day over its entries, and one entry for what has a line at its start and one at its end.
 * A line: "2026-12-23 14:05:25  done     Delete a file: /home/user/a.txt" */
static void hist_show(struct sb *o, char *d, size_t n)
{
    static const char *const mon[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
    const char *ends[32] = { 0 };                            /* what has ended, until its start comes */
    int ne = 0, cut = 0, at_work = act_running();
    char day[11] = "";
    struct clock_tm t;
    clock_localtime(clock_time(), &t);
    for (char *e = d + n, *l; e > d; e = l) {
        if (e[-1] == '\n') *--e = 0;
        for (l = e; l > d && l[-1] != '\n'; ) l--;
        if (e - l < 32) continue;
        char *what = l + 30, *exact = strstr(what, ": ");
        const char *how = !strncmp(l + 21, "stopped", 7) ? " (stopped)" : !strncmp(l + 21, "failed", 6) ? " (did not work)" : !strncmp(l + 21, "refused", 7) ? " (refused)" : "";
        if (l[21] == '?') { cut = 1; continue; }             /* a restart in the middle of the one before */
        if (!strncmp(l + 21, "started", 7)) {
            int i = 0;
            while (i < (int)KARRAY_SIZE(ends) && !(ends[i] && !strcmp(ends[i], what))) i++;
            if (i < (int)KARRAY_SIZE(ends)) { ends[i] = 0; continue; }
            how = at_work ? " (at work)" : cut ? " (a restart came before its end was seen)" : " (its end was not seen)";
            at_work = cut = 0;
        } else ends[ne++ % KARRAY_SIZE(ends)] = what;
        if (strncmp(day, l, 10)) {
            strlcpy(day, l, sizeof day);
            int y = (int)kstrtol(l, 0, 10), m = (int)kstrtol(l + 5, 0, 10), dd = (int)kstrtol(l + 8, 0, 10);
            if (o->n) sb_put(o, "\n", 1);
            if (y == t.year && m == t.mon && dd == t.mday) sb_put(o, "Today\n", -1);
            else sb_fmt(o, "%d %s %d\n", dd, mon[KCLAMP(m, 1, 12) - 1], y);
        }
        sb_fmt(o, "%.5s  ", l + 11);
        sb_put(o, what, exact ? (int)(exact - what) : -1);
        sb_fmt(o, "%s\n", how);
        if (exact && exact[2]) { sb_put(o, "       ", 7); sb_put(o, exact + 2, -1); sb_put(o, "\n", 1); }
    }
}
static void show_history(void)
{
    struct sb t = { 0 };
    char *d = 0;
    size_t n = 0;
    if (!vfs_read_all(act_history(), (void **)&d, &n, 1 << 20) && d) {
        size_t from = n > 60000 ? n - 60000 : 0;
        while (from && from < n && d[from - 1] != '\n') from++;
        hist_show(&t, d + from, n - from);
    }
    kmfree(d);
    show_text("What DeviBuilder did", t.n ? t.p : "Nothing yet.");
    sb_free(&t);
}

/* ------------------------------------------------------------ every request goes through here */
static void drop(uint32_t id)
{
    struct req *r = 0;
    for (int i = 0; i < (int)KARRAY_SIZE(R); i++) if (R[i].busy && R[i].id == id && id) r = &R[i];
    if (!r) return;
    if (r->type == W_KIT && r->op == KK_RUN && r->j.pid) { r->by_hand = 1; job_stop(&r->j); return; }       /* run_over() says when it is gone */
    model_off(r);
    model_next();
    if (r == finder) find_stop();
    if (r == clip) clip = 0;
    if (r == nr) { nr = 0; ui_window_close(nw); }
    if (r == pr_) { pr_ = 0; ui_window_close(pw); }
    if (r->act > 0) { if (act_state(r->act) == ACT_RUN) act_stop(r->act); }
    uint32_t was = r->id;
    r->act = 0;                                              /* carded() ends it when a card stands there */
    card_drop(r);
    if (r->busy && r->id == was) req_end(r, -ECANCELED, 0, "Not done.");
}

void ask_drop_all(void)
{
    for (int i = 0; i < (int)KARRAY_SIZE(R); i++) if (R[i].busy && R[i].id) {
        struct req *r = &R[i];
        if (r->type == W_KIT && r->op == KK_RUN && r->j.pid) { r->id = 0; continue; }                       /* the owner's app goes on */
        if (r->act > 0 && act_state(r->act) == ACT_RUN) { r->act = 0; r->id = 0; req_free(r); continue; }     /* what was agreed to goes on to its end */
        drop(r->id);
    }
    cur[0] = 0;
    pic_forget();
}

static ui_window *dw;                                        /* the owner chooses a folder in our window (folder_ask) */
static struct req *dr;
int ask_busy(void)
{
    int n = shot_at || clip || nw || pw || cw || dw;
    for (int i = 0; i < (int)KARRAY_SIZE(R); i++) n += R[i].busy;
    return n != 0;
}

void ask_tick(void)
{
    find_tick();
    shot_tick();
    clip_tick();
    for (int i = 0; i < (int)KARRAY_SIZE(R); i++) {
        struct req *r = &R[i];
        if (!r->busy) continue;
        if (r->j.pid) { job_tick(&r->j); if (r->busy && r->j.pid && r->type == W_KIT && r->op == KK_RUN) run_look(r); continue; }
        if (r->type == W_KIT && r->op == KK_RUN && r->act == -1 && !running()) { run_go(r); continue; }
        if (r->act > 0) { int st = act_state(r->act); if (st == ACT_RUN) act_tail(r); else if (st != ACT_WAIT) act_over(r, st); }
    }
}

/* ------------------------------------------------------------ folders as projects (kp_folders.c */
static void searched(struct req *r, int rc)
{
    req_text(r, r->out.p ? r->out.p : "", r->out.n);
    req_end(r, rc ? -EIO : 0, 0, rc ? "The search did not end well." : "");
}
static void folder_search(struct req *r, struct kp_r *f)
{
    const char *why;
    char word[200], sub[300];
    int op = (int)kp_gu(f);
    strlcpy(word, kp_gt(f, 199, 0), sizeof word);
    strlcpy(sub, kp_gt(f, 299, 0), sizeof sub);
    int most = number(f, 200);
    if (f->bad || folder_search_set(r->proj, op, word, sub, most ? most : 40, &why)) { req_end(r, -EINVAL, 0, f->bad ? "That is no search." : why); return; }
    req_fork(r, folder_search_fn, 30000, searched);
}

static int folder_take(struct req *r, const char *path)      /* checked, in the list: K_TEXT its id.  1: it was ended here */
{
    char real[1024], app[40], id[40];
    const char *why;
    if (folder_check(path, real, sizeof real, app, &why)) { req_end(r, -EPERM, 0, why); return 1; }
    if (app[0]) {                                            /* an app's folder, or DeviOS's: a project already */
        if (strcmp(app, KP_DEVIOS) ? !proj_name(app) : !os_there()) { req_end(r, -ENOENT, 0, "That folder in Projects is no project yet."); return 1; }
        req_text(r, app, (int)strlen(app));
        req_end(r, 0, 0, "");
        return 1;
    }
    if (folder_add(real, id)) { req_end(r, -EIO, 0, "The list of folders could not be written."); return 1; }
    req_text(r, id, (int)strlen(id));
    req_end(r, 0, 0, "");
    return 1;
}
static int folder_event(const struct ui_event *ev)
{
    if (ev->win != dw) return 0;
    struct req *r = dr;
    if (ev->type == UI_EV_DESTROY) { dw = 0; dr = 0; if (r) req_end(r, -ECANCELED, 0, ""); return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    const char *path = ev->command.value >= 0 && ev->command.text ? ev->command.text : "";
    dr = 0;
    if (r && *path) folder_take(r, path);
    else if (r) req_end(r, -ECANCELED, 0, "");
    ui_window_close(dw);
    return 1;
}
static void folder_yes(struct req *r, int how) { (void)how; folder_take(r, r->s); }
static void folder_ask(struct req *r, struct kp_r *f)
{
    int op = (int)kp_gu(f);
    const char *t = kp_gt(f, 1000, 0), *why;
    char path[1024], real[1024], app[40];
    if (f->bad || kp_chat) { req_end(r, -EINVAL, 0, ""); return; }
    if (op == KD_FORGET) {                                   /* the safe way: out of the list, no click; the files stay */
        int e = id_ok(t) ? folder_forget(t) : -ENOENT;
        req_end(r, e, 0, e ? "That folder is not in the list." : "");
        return;
    }
    if (op == KD_PICK) {
        if (dw) { req_end(r, -EBUSY, 0, "The window to choose a folder is open already."); return; }
        struct ui_window_desc d = { .title = "A folder for DeviBuilder", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 420, .h = 96, .flags = UI_WIN_DIALOG, .icon = UI_ICON_FILE, .on_event = folder_event };
        if (!(dw = ui_window_open(&d))) { req_end(r, -ENOMEM, 0, "No window could be opened."); return; }
        dr = r;
        ui_label(dw, 20, 16, 380, 64, private_shut() ? "The folder you choose becomes a project: DeviBuilder may read, change and search its files and run commands in it. Private files stay shut."
                                                     : "The folder you choose becomes a project: DeviBuilder may read, change and search its files, private ones too, and run commands in it.", UI_TEXT_WRAP);
        const char *h = dv_getenv("HOME");
        ui_file_dialog(dw, UI_FD_DIR | UI_FD_PRIVATE, "Open a folder as a project", h && h[0] == '/' ? h : "/home/user", 0, 1);
        return;
    }
    if (op != KD_PATH || !*t) { req_end(r, -EINVAL, 0, ""); return; }
    const char *h = dv_getenv("HOME");                       /* the owner's words: "~/Documents/myproject" */
    if (t[0] == '~' && (t[1] == '/' || !t[1]) && h && h[0] == '/') ksnprintf(path, sizeof path, "%s%s", h, t + 1);
    else strlcpy(path, t, sizeof path);
    if (folder_check(path, real, sizeof real, app, &why)) { req_end(r, -EPERM, 0, why); return; }
    for (int i = 0, k = folder_count(); i < k; i++) if (!strcmp(folder_path(folder_id_at(i)), real)) { folder_take(r, real); return; }   /* opened before: the owner's already */
    if (app[0]) { folder_take(r, real); return; }
    static char w[800], x[1100];
    strlcpy(r->s, real, sizeof r->s);
    const char *b = strrchr(real, '/');
    ksnprintf(w, sizeof w, "DeviBuilder asks to work in the folder \"%.60s\" (below). It may then read, change and search the files in it and the folders in it, and run commands there.%s "
              "Each session of the project starts clean. \"Forget this folder\" at the project takes it out of "
              "the list again; its files stay.", b && b[1] && plain_text(b + 1, (int)strlen(b + 1), 0) ? b + 1 : "folder",
              private_shut() ? " Private files (keys, passwords, a browser's profile) stay shut." : " Private files too (keys, passwords, .env).");
    strlcpy(x, plain_text(real, (int)strlen(real), 0) ? real : "(a folder whose name cannot be shown)", sizeof x);
    struct kcard k = { .title = "Open a folder as a project?", .what = w, .exact = x, .yes = "Open it", .owner_only = 1 };      /* the title says no name: it goes to the log */
    req_ask(r, &k, folder_yes);
}

void ask(struct kp_msg *m)
{
    struct kp_r f = kp_fields(m);
    struct req *r;
    const char *why = 0, *t;
    char path[300], *d = 0;
    size_t n = 0;
    uint32_t l;
    if (m->type == W_DROP) { drop(kp_gu(&f)); return; }
    act_full = os_full();                                    /* what the actions refuse, and what they say of themselves to the model */
    if (!m->id || !(r = req_new(m->id, (int)m->type))) return;
    int os = !strcmp(cur, KP_DEVIOS), fold = !os && folder_path(cur) != 0;
    struct kp_r peek = f;
    int card_again_ = m->type == W_SHOW && kp_gu(&peek) == KS_CARD && !peek.bad;
    if (kp_chat && m->type != W_MODEL && m->type != W_ACTS && m->type != W_ACT && m->type != W_FORGET && !card_again_) {   /* the Help chat: the model, its few actions, its question once more on top */
        req_end(r, -EPERM, 0, "Not from the Help chat.");
        return;
    }
    if ((m->type == W_SHOW || m->type == W_PICK || m->type == W_CLIP || m->type == W_SCREEN || m->type == W_NEW || m->type == W_FOLDER) && often()) { req_end(r, -EBUSY, 0, "That was asked too often: wait a moment."); return; }
    switch (m->type) {
    case W_MODEL: model_ask(r, &f); return;
    case W_USE:                                              /* what follows is about this project and comes from this session: nothing is read or run */
        t = kp_gt(&f, 39, 0);
        if (f.bad || (*t && strcmp(t, KP_DEVIOS) && !folder_path(t) && !proj_of(t)) || (!strcmp(t, KP_DEVIOS) && !os_there())) { req_end(r, -ENOENT, 0, "There is no such project."); return; }
        strlcpy(cur, t, sizeof cur);
        t = kp_gt(&f, 200, &l);
        strlcpy(who, !f.bad && name_plain(t, 59) ? t : "", sizeof who);
        req_end(r, 0, 0, "");
        return;
    case W_PROJECTS: { char *av[] = { (char *)KIT, (char *)"projects", 0 }; req_job(r, av, 10000, projects_got); return; }
    case W_OPEN:
        t = kp_gt(&f, 39, 0);
        if (f.bad || (*t && strcmp(t, KP_DEVIOS) && !folder_path(t) && !proj_of(t)) || (!strcmp(t, KP_DEVIOS) && !os_there())) { req_end(r, -ENOENT, 0, "There is no such project."); return; }
        strlcpy(cur, t, sizeof cur);
        strlcpy(r->proj, cur, sizeof r->proj);
        if (!*cur) { req_end(r, 0, 0, ""); return; }
        if (folder_path(cur)) {                              /* a folder the owner opened: what is at its top */
            struct sb o = { 0 };
            folder_used(cur);
            folder_files(cur, &o);
            req_text(r, o.p ? o.p : "", o.n);
            sb_free(&o);
            req_end(r, 0, 0, "");
            return;
        }
        if (!strcmp(cur, KP_DEVIOS)) { os_open(r); return; }
        { char *av[] = { (char *)KIT, (char *)"builds", r->proj, 0 }; req_job(r, av, 10000, opened); return; }
    case W_READ:
        t = kp_gt(&f, 200, 0);
        if (f.bad) { req_end(r, -EINVAL, 0, "That is no file's name."); return; }
        if (os) { if (os_file(t, &why)) ksnprintf(path, sizeof path, PROJECTS "/" KP_DEVIOS "/%s", t); }
        else if (fold) folder_file(cur, t, path, sizeof path, &why, 0);
        else proj_file(t, path, sizeof path, &why);
        if (why) { req_end(r, -EINVAL, 0, why); return; }
        if (vfs_read_all(path, (void **)&d, &n, os || fold ? 2 * KP_MB - 4096 : FILE_MAX) || !d) { req_end(r, -ENOENT, 0, "There is no such file in the project, or it is too large."); kmfree(d); return; }
        if (fold && (memchr(d, 0, n) || secret_text(d, (int)n))) { kmfree(d); req_end(r, -EPERM, 0, "That file is no text, or a key or a password is in it: it is not read."); return; }
        req_text(r, d, (int)n);
        kmfree(d);
        req_end(r, 0, 0, "");
        return;
    case W_WRITE: {
        char name[200];
        strlcpy(name, kp_gt(&f, 199, 0), sizeof name);
        t = kp_gt(&f, 300 * KP_KB, &l);
        if (f.bad || !l || l > FILE_MAX) { req_end(r, -EINVAL, 0, l > FILE_MAX ? "That is too long: 256 KB at most." : "The name or the text is missing."); return; }
        if (memchr(t, 0, l)) { req_end(r, -EINVAL, 0, "That is not a text."); return; }
        if (os) { os_write(r, name, t, l); return; }
        if (fold ? folder_file(cur, name, path, sizeof path, &why, 1) != 0 : !proj_file(name, path, sizeof path, &why)) { req_end(r, -EINVAL, 0, why); return; }
        int e = put_file(path, t, l);
        char b[120];
        ksnprintf(b, sizeof b, "The file could not be written: %s", kstrerror(-e));
        req_end(r, e, 0, e ? b : "");
        return; }
    case W_KIT: kit_ask(r, &f); return;
    case W_NEW: {
        char name[80];
        strlcpy(name, kp_gt(&f, 1000, 0), sizeof name);
        int py = kp_gu(&f) != 0;
        if (f.bad) { req_end(r, -EINVAL, 0, "That is no name."); return; }
        if (!*name) { name_ask(r); return; }
        if (new_set(r, name, py)) { req_end(r, -EPERM, 0, "The name needs at least one letter from a to z."); return; }
        new_ask(r);
        return; }
    case W_CARD: card_ask(r, &f); return;
    case W_NONET:
        t = kp_gt(&f, 39, 0);
        if (f.bad || !id_ok(t)) { req_end(r, -EINVAL, 0, ""); return; }
        act_net_never(t);
        req_end(r, 0, 0, "");
        return;
    case W_INFENCE:                                          /* the fence back: the safe way needs no click.  Out again only by KC_OUT's card */
        t = kp_gt(&f, 39, 0);
        if (f.bad || !id_ok(t)) { req_end(r, -EINVAL, 0, ""); return; }
        if (own_app_out(t)) {
            int e = own_app_out_set(t, 0);
            hist_own(e ? "failed" : "done", "Put the fence back", proj_name(t) ? proj_name(t) : t);
            klog(KLOG_WARN, TAG ": an app runs behind the fence again from its next start%s", e ? " (it could not be written)" : "");
            req_end(r, e, 0, e ? "It could not be written. Try again in Settings, DeviBuilder." : "");
            return;
        }
        req_end(r, 0, 0, "");
        return;
    case W_ACTS: req_text(r, act_spec(), (int)strlen(act_spec())); req_end(r, 0, 0, ""); return;
    case W_ACT: act_ask(r, &f); return;
    case W_FACT: fact_ask(r, &f); return;
    case W_SCREEN:
        l = kp_gu(&f);
        if (l) { shot_again(r, l == 2); return; }
        if (asks("Take a picture of the screen", "the whole screen")) {
            struct kcard k = { .title = "Take a picture of the screen", .what = "The changed DeviBuilder asks for a picture of the whole screen, with every window that is open now. It is sent to the language model on your own PC.", .exact = "", .yes = "Take it" };
            req_ask(r, &k, shot_go);
        } else shot_go(r, 0);
        return;
    case W_FORGET: pic_forget(); req_end(r, 0, 0, ""); return;
    case W_FULL:                                             /* off: at once.  On: only the click in our window */
        l = kp_gu(&f);
        if (f.bad) { req_end(r, -EINVAL, 0, ""); return; }
        if (!l) os_full_off();
        else if (often()) { req_end(r, -EBUSY, 0, "That was asked too often: wait a moment."); return; }
        else os_full_switch();
        req_end(r, 0, 0, "");
        return;
    case W_PICK: pick_ask(r); return;
    case W_DELETE: {                                         /* /undo of a file the model made: only in the open app's folder, as W_WRITE */
        char name[200];
        strlcpy(name, kp_gt(&f, 199, 0), sizeof name);
        if (f.bad || !*name) { req_end(r, -EINVAL, 0, "The name is missing."); return; }
        if (os) { req_end(r, -EPERM, 0, "Files of DeviOS's source are taken back with their change, not one by one."); return; }
        if (fold ? folder_file(cur, name, path, sizeof path, &why, 1) != 0 : !proj_file(name, path, sizeof path, &why)) { req_end(r, -EINVAL, 0, why); return; }
        int e = dv_unlink(path);
        char b[120];
        ksnprintf(b, sizeof b, "The file could not be taken away: %s", kstrerror(-e));
        req_end(r, e == -ENOENT ? 0 : e, 0, e && e != -ENOENT ? b : "");
        return; }
    case W_CLIP: clip_ask(r); return;
    case W_SHOW:
        l = kp_gu(&f);
        if (l == KS_HISTORY) show_history();
        else if (l == KS_VERSIONS) ver_list();
        else if (l == KS_CHANGES) os_list();
        else if (l == KS_FENCE) { if (often()) { req_end(r, -EBUSY, 0, "That was asked too often: wait a moment."); return; } os_fence_switch(); }
        else if (l == KS_CARD) {                             /* the window's "Allow once", "Always": the yes stays a click on our card */
            if (often()) { req_end(r, -EBUSY, 0, "That was asked too often: wait a moment."); return; }
            if (card_front()) { req_end(r, -ENOENT, 0, "No question waits."); return; }
        }
        req_end(r, l >= KS_HISTORY && l <= KS_CARD ? 0 : -EINVAL, 0, "");
        return;
    case W_SEARCH:
        if (fold) { folder_search(r, &f); return; }
        if (!os_ask(r, &f)) req_end(r, -ENOSYS, 0, "");
        return;
    case W_FOLDER: folder_ask(r, &f); return;
    default: if (!os_ask(r, &f)) req_end(r, -ENOSYS, 0, "This DeviBuilder is newer than the part of it that does things. Update DeviOS.");
    }
}
