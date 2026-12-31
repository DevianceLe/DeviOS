/* bld_look.c -- the model looks at its app and tries it (builder.h): look_at_app, and look_at_program in the project DeviOS.  The keeper starts
 * the newest build behind the fence, plays the steps inside it (never with the real mouse or keyboard), takes pictures of its window and ends
 * it (W_KIT, KK_LOOK); inside, time is not real, an hour of waiting is over at once.  Here: every step is checked before anything starts; the
 * owner reads in plain words what is tried and sees the picture with a click; the model gets the kit's list of what stands in the window, what
 * each step changed and what is wrong with it, a drawing in letters when it takes no pictures, and what it can do about it.  Three rounds of
 * mending by itself are the most: round_over(). */
#include "builder.h"

#define STEPS   24
#define WAITS   20000                                        /* ms, all of them together, for a Python program: its time is real */
#define PICS    3                                            /* the most that go to the model */
#define ROUNDS  3
#define LOOKS   5                                            /* at one version in one answer */

static struct answer *going;                                 /* the look that goes on */
static struct sb out;                                        /* what the kit has said, line by line */
static struct { char name[80]; struct sb png; } shot[STEPS + 2];         /* the pictures, as they came */
static int nshot;
static char step[STEPS + 1][240];
static int nstep, first_shot;
static char trying[140];                                     /* "the Start button": what the owner reads */
static struct sb before;                                     /* the list of the look before: is "Start" a button? */

/* ------------------------------------------------------------ how often it mends by itself */
static int rounds, tried, built, looks;                      /* in this answer */
void round_new(void) { rounds = tried = built = looks = 0; }
void round_built(void) { built = 1; looks = 0; }
void round_tried(void)                                       /* the app was looked at, or crashed while it ran */
{
    if (tried && built) rounds++;
    tried = 1;
    built = 0;
}
int round_over(void) { return rounds >= ROUNDS; }

void round_word(struct sb *o, int bad)
{
    sb_put(o, round_over() ? "This was the third round of mending, the last one you do by yourself. Do not write or build any more in this answer. If the app runs, call start_app. "
                             "Then tell the owner in plain words what works and what does not." :
              bad ? "Mend this, build, and look again." :
              "Is this what the owner asked for, and did each step do what it should? If not, mend it, build and look again. If yes, call start_app.", -1);
}

/* ------------------------------------------------------------ the steps */
static int name_ok(const char *s, int max)                   /* printable, no control characters */
{
    int n = 0;
    for (; s[n]; n++) if ((uint8_t)s[n] < 32 || s[n] == 127) return 0;
    return n > 0 && n <= max;
}

/* one step as the kit takes it, into o; 0: it is not one.  The kit says what is wrong with the rest of it. */
static int step_one(char *t, char *o, size_t cap, long *waits)
{
    static const char *const kw[] = { "wait", "click", "doubleclick", "drag", "type", "key", "size", "file", "shot", "restart", "clock", "hover", "rightclick", "icon" };      /* clock hover rightclick: the desktop (kit/app_shell.c); icon: the app's icon (appkit's ak_icon.c) */
    int k = 0, l;
    while (k_isspace((uint8_t)*t)) t++;
    for (l = (int)strlen(t); l && k_isspace((uint8_t)t[l - 1]); ) t[--l] = 0;
    while (k < 14 && (strncmp(t, kw[k], strlen(kw[k])) || (t[strlen(kw[k])] && t[strlen(kw[k])] != ' '))) k++;
    if (k == 14) return 0;
    char *v = t + strlen(kw[k]);
    while (*v == ' ') v++;
    l = (int)strlen(v);
    if (l > 1 && (*v == '"' || *v == '\'') && v[l - 1] == *v) { v[l - 1] = 0; v++; }
    if (k == 8 || k == 9 || k == 13) { strlcpy(o, kw[k], cap); return 1; }
    if (!name_ok(v, 200)) return 0;
    if (k) { ksnprintf(o, cap, "%s %s", kw[k], v); return 1; }
    char *u;                                                 /* "1500", "90 s", "10 minutes", "1 day"; under 10 it meant seconds */
    long ms = kstrtol(v, &u, 10);
    if (u == v || ms < 0) return 0;
    while (*u == ' ') u++;
    ms = KMIN(ms, 2000000000l) * (*u == 'w' ? 604800000l : *u == 'd' ? 86400000l : *u == 'h' ? 3600000l : *u == 'm' && u[1] != 's' && strncmp(u, "mil", 3) ? 60000l
                                  : *u == 's' || (!*u && ms < 10) ? 1000l : 1l);
    ms = KMIN(ms, 2000000000l);                              /* 23 days */
    *waits = KMIN(*waits + ms, 2000000000l);
    ksnprintf(o, cap, "wait %ld", ms);
    return 1;
}

static void words(void)                                      /* trying[], from the steps */
{
    int n = 0, keys = 0, other = 0;
    char l[3][28];
    for (int i = 0; i < nstep; i++) {
        const char *s = step[i];
        const char *v = !strncmp(s, "click ", 6) ? s + 6 : !strncmp(s, "doubleclick ", 12) ? s + 12 : 0;
        if (v && !k_isdigit((uint8_t)*v)) {
            int k = 0;
            while (k < n && strncmp(l[k], v, 24)) k++;
            if (k == n && n < 3) strlcpy(l[n++], v, 25);
        } else if (!strncmp(s, "key ", 4)) keys = 1;
        else if (strcmp(s, "shot")) other = 1;
    }
    trying[0] = 0;
    if (n == 1) {
        char w[60];
        ksnprintf(w, sizeof w, "widget button \"%s", l[0]);
        ksnprintf(trying, sizeof trying, !before.n || strstr(before.p, w) ? "the %s button" : "\"%s\"", l[0]);
    } else if (n) {
        for (int i = 0; i < n; i++) { strlcat(trying, !i ? "" : i == n - 1 ? " and " : ", ", sizeof trying); strlcat(trying, l[i], sizeof trying); }
    } else if (keys) strlcpy(trying, "the keys", sizeof trying);
    else if (other) strlcpy(trying, "it", sizeof trying);
}

int look_doing(char *o, int cap)                             /* what the owner reads while it goes on */
{
    if (!going) return 0;
    ksnprintf(o, (size_t)cap, trying[0] ? "Trying %s" : "Looking at it", trying);
    return 1;
}

/* ------------------------------------------------------------ what comes back */
static void line(struct answer *a, const char *l) { (void)a; if (out.n < 48 * 1024) sb_fmt(&out, "%s\n", l); steps_tail(l); }

static void picture(struct answer *a, struct kp_msg *m)      /* K_PIC: the name in its "shot" line, a PNG */
{
    struct kp_r r = kp_fields(m);
    uint32_t n;
    (void)a;
    if (m->type != K_PIC || nshot == (int)KARRAY_SIZE(shot)) return;
    const char *name = kp_gt(&r, 1000, 0), *d = kp_gt(&r, 6 * KP_MB, &n), *b = strrchr(name, '/');
    if (r.bad) return;
    strlcpy(shot[nshot].name, b ? b + 1 : name, sizeof shot[0].name);
    sb_put(&shot[nshot++].png, d, (int)n);
}

static void shots_free(void) { while (nshot) sb_free(&shot[--nshot].png); }

struct report {                                              /* made from the lines, once the look has ended */
    struct look *k;
    struct sb model, own;                                    /* for the model; for the owner */
    struct att a;                                            /* the newest picture */
    struct seen sn;                                          /* what stands in it */
    int shots, all, bad, faults;                             /* pictures so far, all of them; it failed; warnings */
    char what[40];                                           /* "it crashed" */
};

static int starts(const char *p, const char *const *k) { for (; *k; k++) if (!strncmp(p, *k, strlen(*k))) return 1; return 0; }

static int shot_pic(struct att *a, const char *p, int n)     /* the picture of the line "shot PATH WxH" */
{
    char name[256];
    int e = n;
    while (e > 5 && p[e] != ' ') e--;
    int b = e;
    while (b > 5 && p[b - 1] != '/') b--;
    strlcpy(name, p + b, KMIN((size_t)(e - b) + 1, sizeof name));
    for (int i = 0; i < nshot; i++) if (!strcmp(shot[i].name, name)) return attach_pic(a, shot[i].png.p, (uint32_t)shot[i].png.n);
    return -ENOENT;
}

static void one_shot(struct report *r, const char *p, int n)
{
    r->shots++;
    att_free(&r->a);
    seen_scan(p[n] ? p + n + 1 : p + n, &r->sn);
    const char *when = r->all == 1 ? "" : r->shots == 1 && first_shot ? " at the start" : r->shots == r->all ? " after the steps" : " in between";
    sb_fmt(&r->model, "The window%s:\n", when);
    if (!r->k->pic || shot_pic(&r->a, p, n)) { att_free(&r->a); sb_put(&r->model, "(no picture could be read)\n", -1); return; }
    ksnprintf(r->a.name, sizeof r->a.name, "the window%s", when);
    if (!talk_eyes || r->shots <= r->all - PICS) return;
    struct att *d = &r->k->pic[r->k->npic++];                /* the packed one goes along; the pixels stay, for the owner */
    *d = r->a;
    memset(&d->pic, 0, sizeof d->pic);
    memset(&r->a.data, 0, sizeof r->a.data);
}

static void one_line(struct report *r, const char *p, int n)
{
    static const char *const list[] = { "started ", "shot ", "step ", "window ", "widget ", "row ", "menu ", "entry ", "note ", 0 };
    char l[300];
    if (!strncmp(p, "shot ", 5)) { one_shot(r, p, n); return; }
    if (!starts(p, list)) { sb_put(&r->own, p, n); sb_put(&r->own, "\n", 1); }
    r->faults += !strncmp(p, "warning ", 8);
    strlcpy(l, p, KMIN((size_t)n + 1, sizeof l));
    if (!strncmp(l, "result failed", 13)) {
        r->bad = 1;
        strlcpy(r->what, strstr(l, "crash") ? "it crashed" : strstr(l, "with an error") ? "it ended with an error" : strstr(l, "hangs") ? "it hangs" :
                strstr(l, "ended") ? "it closed by itself" : "it did not work", sizeof r->what);
    }
    if (n > 14 && !strncmp(p, "fence refused ", 14)) sb_put(&r->model, "the ", 4);
    sb_put(&r->model, p, n);
    sb_put(&r->model, "\n", 1);
}

/* the pictures of older looks: the model gets them no more, and of all but the last five the owner neither */
static void older_pictures(const struct look *k)
{
    for (int i = nmsg - 1, old = 0; i >= 0; i--) {
        struct look *q = msgs[i].lk;
        if (!q || q == k || !q->npic) continue;
        for (int j = 0; j < q->npic; j++) sb_free(&q->pic[j].data);
        if (++old < 6) continue;
        for (int j = 0; j < q->npic; j++) { if (view_over_is() == &q->pic[j].pic) view_over(0, 0, 0); att_free(&q->pic[j]); }
        q->npic = 0;
    }
}

static void for_owner(struct report *r, struct msg *m, const char *none)     /* the line, and what a click on it shows: the last picture, what the app said */
{
    struct look *k = r->k;
    char t[240];
    if (k->pic && r->a.pic.px) {
        if (!k->npic) { k->npic = 1; strlcpy(k->pic[0].name, r->a.name, sizeof k->pic[0].name); }
        k->pic[k->npic - 1].pic = r->a.pic;
        memset(&r->a.pic, 0, sizeof r->a.pic);
    }
    show(k, "How it looked, and what it said", "", 0);
    for (int i = first_shot; i < nstep; i++) sb_fmt(&k->show, "%s %s", i > first_shot ? "," : "Steps:", step[i]);
    if (nstep > first_shot) sb_put(&k->show, "\n", 1);
    sb_put(&k->show, r->own.p ? r->own.p : "", r->own.n);
    ksnprintf(t, sizeof t, trying[0] ? "Tried %s" : "Looked at it", trying);
    if (none) set_text(m, "%s", none);
    else if (r->bad) set_text(m, "%s: %s", t, r->what);
    else if (r->faults) set_text(m, "%s: %d thing%s to mend", t, r->faults, r->faults == 1 ? "" : "s");
    else set_text(m, "%s", t);
}

static void ended(struct answer *a)
{
    struct msg *m = talk_tool();
    struct report r;
    const char *t = out.p ? out.p : "", *none = fence_none(t);
    if (!m || !m->lk) return;                                /* Stop came first */
    memset(&r, 0, sizeof r);
    r.k = m->lk;
    if (!none) { round_tried(); looks++; }
    for (const char *p = strstr(t, "shot "); p; p = strstr(p + 5, "shot ")) r.all += p == t || p[-1] == '\n';
    if (r.all) r.k->pic = kzalloc(sizeof *r.k->pic * PICS);
    for (const char *p = t, *e; *p; p = *e ? e + 1 : e) {
        e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        one_line(&r, p, (int)(e - p));
    }
    if (!r.bad && !strstr(t, "result ")) {
        r.bad = 1;
        sb_fmt(&r.model, "result failed %s\n", a->why[0] ? a->why : "it did not say why");
        strlcpy(r.what, "it did not work", sizeof r.what);
    }
    if (talk_eyes != 1) letters_add(&r.model, &r.a.pic, &r.sn);
    fence_words(&r.model, t, 0);
    sb_put(&r.k->res, r.model.p ? r.model.p : "", r.model.n);
    if (none) fence_none_words(&r.k->res);
    else {
        if (r.bad && strstr(t, "\nresult failed step ")) sb_put(&r.k->res, "Either the step is wrong or the app lacks what it needs. ", -1);
        if (proj_os()) sb_put(&r.k->res, r.bad || r.faults ? "Mend this and build again." : "Is this what the owner asked for? If not, mend it and build again. If yes, call offer_change.", -1);
        else round_word(&r.k->res, r.bad || r.faults);
    }
    for_owner(&r, m, none);
    older_pictures(r.k);
    klog(KLOG_INFO, "dv-builder: looked: %d pictures, %d things to mend, %s", r.shots, r.faults, r.bad ? "failed" : "ok");
    sb_free(&before);
    before = out;
    memset(&out, 0, sizeof out);
    shots_free();
    att_free(&r.a);
    sb_free(&r.model);
    sb_free(&r.own);
    talk_tool_done();
}

/* ------------------------------------------------------------ the call */
static const char form[] = "Steps are short texts: \"click LABEL\", \"click X Y\", \"type TEXT\", \"key NAME\", \"wait MILLISECONDS\" or \"wait 1 day\", \"shot\", \"restart\", \"file NAME TEXT\". At most 24.",
                  form_py[] = "The steps of a Python program are \"type TEXT\", a line of its input, \"wait MILLISECONDS\", \"restart\", and \"file NAME TEXT\", which puts a file into its folder. At most 24, and 20 seconds of waiting in all.";

static int steps_read(const struct look *k, int python)      /* the call's list into step[]; 0: one of them is none */
{
    const char *a = k->args.p, *e = a + k->args.n, *l = js_get(a, e, "steps"), *v;
    long waits = 0;
    int good = 1;
    struct sb s = { 0 };
    nstep = first_shot = 0;
    for (int i = 0; good && l && *l != 'n' && (v = *l == '[' ? js_at(l, e, i) : i ? 0 : l); i++) {
        s.n = 0;
        if (js_str(v, e, &s) || !s.n) { good = 0; break; }
        for (char *p = s.p, *z; p && good; p = z) {          /* more than one in a text: a line each */
            if ((z = strchr(p, '\n'))) *z++ = 0;
            if (!*p) continue;
            if (nstep == 0 && !python && strncmp(p, "shot", 4)) { strlcpy(step[nstep++], "shot", sizeof step[0]); first_shot = 1; }     /* how it was before */
            if (nstep == STEPS + first_shot || !step_one(p, step[nstep], sizeof step[0], &waits)) good = 0;
            else nstep++;
        }
    }
    sb_free(&s);
    return good && !(python && waits > WAITS);
}

int tool_look(struct msg *m)
{
    const struct proj *p = proj_cur();
    struct sb prog = { 0 };
    struct kp_w w = { 0 };
    int os = proj_os();
    if (os && os_look(m)) return 0;                          /* no part of DeviOS that can be looked at: it says so */
    if (!os && !p->build) return tool_no(m, "Did not look at it", "There is no build that works yet: call build first.");
    if (looks >= LOOKS) return tool_no(m, "Did not look at it", "You have looked at this version five times, that is enough. If you know what is wrong, change the source and build. If not, "
        "tell the owner in plain words what works and what does not.");
    if (!steps_read(m->lk, p->python)) return tool_no(m, "Did not look at it", p->python ? form_py : form);
    words();
    sb_free(&out);
    shots_free();
    if (os) arg_text(m->lk, "program", &prog);
    kp_u(&w, KK_LOOK);
    kp_t(&w, prog.p ? prog.p : "", prog.n);
    kp_u(&w, (uint32_t)nstep);
    for (int i = 0; i < nstep; i++) kp_t(&w, step[i], -1);
    struct sb c = { 0 };                                     /* what the keeper runs: apps/keeper/kp_ask.c kit_ask, kp_os.c os_kit */
    if (os) { sb_put(&c, "appkit devios look", -1); steps_arg(&c, prog.p ? prog.p : ""); }
    else sb_fmt(&c, "appkit look %s%s", p->id, p->net ? " --net" : "");
    for (int i = 0; i < nstep; i++) { sb_put(&c, " --step", -1); steps_arg(&c, step[i]); }
    steps_cmd_text(m, c.p, c.n);
    sb_free(&c);
    sb_free(&prog);
    set_text(m, "Looking at it");
    if (!(going = ask_tool(W_KIT, &w, ended))) return tool_no(m, "Did not look at it", "The keeper takes no more questions now: try again in a moment.");
    going->line = line;
    going->part = picture;
    going->mine = &going;
    return 1;
}

void look_vars(varfn v) { SV(going); SV(out); SV(shot); SV(nshot); SV(step); SV(nstep); SV(first_shot); SV(trying); SV(before); SV(rounds); SV(tried); SV(built); SV(looks); }                 /* what is each session's own (bld_sess.c) */
