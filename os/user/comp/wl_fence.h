/* wl_fence.h -- clients inside the fence (fence.h): the apps DeviBuilder makes, which nobody has read.
 *
 * Part of wl_server.c, which includes it once, after its tables (see wl_input.h).  The fence in linux.ko keeps such an
 * app from files, programs and the network; this keeps it from reaching them, or the owner's eyes and hands, through us.
 *
 * WHO is fenced says linux.ko (DVF_ASK): the process that made the socket, asked when we take the connection, and every
 * other process that writes to it (SO_PASSCRED: the kernel names the writer of each piece).  A connection is fenced from
 * its first byte or never:
 *   - made by a fenced program and handed to somebody else: fenced, whoever writes;
 *   - made by an ordinary program, and a fenced one writes to it: closed.
 * A process that is gone counts as fenced.  Pids are never used twice (the kernel only counts up), so an answer stays
 * true.  DVF_ENTER closes the caller's connections at its execve: who is let in here before that has nothing left of it.
 * A linux.ko without a fence (-ENOSYS): all clients are ordinary ones, as before.  linux.ko can be exchanged while we
 * run, so DVF_WATCH (without it a fenced program may not connect at all) is said again every second.
 *
 * WHAT IT GETS is what a window needs: the globals in fence_globals[].  The others are not announced to it, and to bind
 * one by its number is the error of a number that does not exist.
 *   - its app id begins with my-, or it is my-app; one id for the whole connection once it said who it is;
 *     a package's own (fence_known: Discord) has the name and the picture of its package, whatever it says;
 *   - dv_session_v1: no programs, files or addresses to open, no open file to keep; a notice comes under its own name;
 *     a package's own may have a web address opened, one for each click or key that went to its windows (fence_link);
 *     and its window in use may fill the screen, one time for each click or key; we say so on the screen, and Esc held ends it (fence_full);
 *   - the clipboard: what another program copied only within a second after Ctrl+V or Shift+Insert went to its window;
 *     what another program drags only within a second after the drop on its window (wl_dnd.h);
 *   - the whole screen: it gets the largest window with a frame instead, the taskbar stays;
 *   - menus: only while it is in use, touching what they hang from, never over the taskbar or the Start menu; one that
 *     takes every click (a grab) only within a second after a click or key that went to it;
 *   - a new window comes to the front when the app is in use, or a few times by itself; else it opens behind (fence_ahead);
 *   - its titles are not in the system log (they are text of a stranger).
 *
 * WHAT IT MAY TAKE: a share of our time (we have one thread, and it draws the desktop), of the log, of picture memory,
 * and so many connections, windows, menus, objects and files: FC_* below, for one client and for all fenced ones. */
#include "fence.h"

#ifdef FENCE_STANDIN
#include FENCE_STANDIN                                    /* a test's own build answers for a linux.ko that has no fence yet;
                                                           * the shipped program is built without it and has no such thing */
#endif
#ifndef FENCE_CALL
#define FENCE_CALL(op, arg) dv_fence(op, arg)
#endif

#define FC_PROC     8                                     /* connections: of one process (Discord's stayer: notices, the tray,
                                                           * the portal and a screen share's PipeWire sockets, which it opens), */
#define FC_CLIENTS 12                                     /* of all */
#define FC_IDS   2048u                                    /* objects of a client */
#define FC_WINS     8                                     /* windows of a client, of all (wm.c has 32) */
#define FC_WINS_ALL 16
#define FC_POPS     8                                     /* menus */
#define FC_POPS_ALL 16
#define FC_POOLS   32                                     /* picture memory: each piece is an open file of ours, and we have 256 */
#define FC_POOLS_ALL 80
#define FC_FILES   48                                     /* files that came and are not taken yet, or wait to be sent, of all */
#define FC_SCREENS 16                                     /* pictures of all together, in screens */
#define FC_TIME_MAX 10000                                 /* microseconds in one go, */
#define FC_TIME_PCT 40                                    /* and of 100 in the long run */

static const struct wli *const fence_globals[] = { &I_compositor, &I_shm, &I_output, &I_seat, &I_wmbase, &I_decomgr, &I_ddm, &I_session };

static void pop_done(struct wpop *p);
static void top_map(struct wtop *t);
static struct wtop *top_of_win(ui_window *w);

/* so many at once, and then one more every so many ms: 0 when there is none left */
struct ration { int left; uint64_t then; };
static int ration(struct ration *r, int most, uint32_t every_ms)
{
    uint64_t now = clock_ms(), add = r->then ? (now - r->then) / every_ms : (uint64_t)most;     /* the first time all are there, also right after the start */
    if (add) {
        r->left = add >= (uint64_t)most || r->left + (int)add > most ? most : r->left + (int)add;
        r->then = now;
    }
    return r->left > 0 ? r->left-- : 0;
}

/* ------------------------------------------------------------ who */
static int fence_there;                                   /* linux.ko has a fence */
static void fence_watch(void)
{
    static uint64_t next;
    uint64_t now = clock_ms();
    if (now < next) return;
    next = now + 1000;
    int there = FENCE_CALL(DVF_WATCH, 0) != -ENOSYS;
    if (there != fence_there) klog(KLOG_INFO, "wl: linux.ko %s", there ? "has the fence: a fenced program gets what a window needs" : "has no fence");
    fence_there = there;
}
static int pid_fenced(int pid)                            /* also a process that is gone, or that nobody can name */
{
    if (pid <= 0) return fence_there;
    long r = FENCE_CALL(DVF_ASK, pid);
    return r != 0 && r != -ENOSYS;
}
static int fence_admit(int pid)                           /* room for one more connection */
{
    static struct ration joins;
    int mine = 0, all = 0;
    for (int i = 0; i < WLC_MAX; i++)
        if (clients[i].used && clients[i].fenced) { all++; mine += clients[i].pid == pid; }
    return mine < FC_PROC && all < FC_CLIENTS && ration(&joins, FC_CLIENTS, 250);
}
static int fence_session_room(int pid)                    /* the session has places for 48 programs: fenced ones get 8 */
{
    static int who[8];
    int at = -1;
    for (int i = 0; i < 8; i++) {
        if (who[i] == pid) return 1;
        if (!who[i] || dv_kill(who[i], 0) < 0) at = i;
    }
    if (at >= 0) who[at] = pid;
    return at >= 0;
}
static int fence_global(const struct wli *ifc)
{
    if (ifc == &I_dmabuf) return dmabuf_there();          /* gpu-unified: what linux.ko's DVFP_GPU lets it make (wl_dmabuf.c) */
    for (int i = 0; i < N(fence_globals); i++) if (fence_globals[i] == ifc) return 1;
    return 0;
}

/* ------------------------------------------------------------ its share of the log */
static int fence_serving;                                 /* what runs now, a fenced client asked for */
int wl_log_ok(void)                                       /* wm.c's markers ask too */
{
    static struct ration lines;
    static int lost;
    if (!fence_serving) return 1;
    if (!ration(&lines, 100, 500)) { lost++; return 0; }
    if (lost) { klog(KLOG_INFO, "wl: fenced programs: %d lines left out here", lost); lost = 0; }
    return 1;
}
#define klog(level, ...) do { if (wl_log_ok()) (klog)(level, __VA_ARGS__); } while (0)

/* ------------------------------------------------------------ its share of the time */
static int64_t fence_us = FC_TIME_MAX;                    /* what all of them together may still take; less than 0: they wait */
static int64_t fence_time(void)
{
    static uint64_t then;
    uint64_t now = clock_us();
    if (then) fence_us += (int64_t)(now - then) * FC_TIME_PCT / 100;
    if (fence_us > FC_TIME_MAX) fence_us = FC_TIME_MAX;
    then = now;
    return fence_us;
}
static uint32_t fence_wait(void)                          /* ms until a client that is late may go on */
{
    int64_t us = fence_time();
    return us > 0 ? 1 : (uint32_t)(-us * 100 / FC_TIME_PCT / 1000) + 1;
}

/* ------------------------------------------------------------ its share of everything else */
static int fence_windows(struct wlc *c)                   /* 1: it has as many as it may */
{
    int mine = 0, all = 0;
    for (int i = 0; i < WL_TOPS; i++)
        if (tops[i].used && tops[i].o && tops[i].o->c->fenced) { all++; mine += tops[i].o->c == c; }
    return mine >= FC_WINS || all >= FC_WINS_ALL;
}
static int fence_popups(struct wlc *c)
{
    int mine = 0, all = 0;
    for (int i = 0; i < WL_POPS; i++)
        if (pops[i].used && pops[i].o && pops[i].o->c->fenced) { all++; mine += pops[i].o->c == c; }
    return mine >= FC_POPS || all >= FC_POPS_ALL;
}
static int fence_pools(struct wlc *c)
{
    int all = 0;
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used) all += clients[i].npools;
    return c->npools >= FC_POOLS || all >= FC_POOLS_ALL;
}
static int fence_files(void)
{
    int all = 0;
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].fenced) all += clients[i].nfdq + clients[i].nofd;
    return all > FC_FILES;
}
static int fence_size(int w, int h)                       /* 1: a picture too large for any window here */
{
    int sw = wm_screen_w();
    return w > 2 * sw || h > 2 * vga_h || (int64_t)w * h > 2 * (int64_t)sw * vga_h;
}
static int fence_memory(struct wsurf *s, int w, int h)    /* 1: no memory for s's new picture */
{
    int64_t sum = (int64_t)w * h;
    for (int i = 0; i < WLC_MAX; i++) {
        if (!clients[i].used || !clients[i].fenced) continue;
        for (uint32_t id = 1; id < clients[i].nobjs; id++) {
            struct wlo *o = clients[i].objs[id];
            struct wsurf *t = o && o->ifc == &I_surface ? o->data : 0;
            if (t && t != s && t->px) sum += (int64_t)t->bw * t->bh;
        }
    }
    return sum > (int64_t)FC_SCREENS * wm_screen_w() * vga_h;
}
/* Windows that open and close at once would use up wm.c's layers (each fades out for a moment).  One that has to wait opens
 * later (fence_tick). */
static int fence_opens(void)
{
    static struct ration opens;
    return ration(&opens, FC_WINS_ALL, 250);
}

/* ------------------------------------------------------------ a package's own program behind the fence (Discord) */
static long fence_file(const char *path, char *b, size_t cap)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    long n = 0, k;
    while (fd >= 0 && n < (long)cap - 1 && (k = dv_read(fd, b + n, cap - 1 - (size_t)n)) > 0) n += k;
    if (fd >= 0) dv_close(fd);
    b[n] = 0;
    return n;
}
/* Who is it?  The client is not asked.  linux.ko names the process that walked into the fence, the kernel names the one that started that one, and its
 * file has to be /usr/bin/dv-ID with an entry ID.desktop that names this very file and says X-DeviOS-Fence=1.  The starter of DeviBuilder's apps
 * is appkit or the keeper: no entry of theirs says so, and nothing behind the fence can write one, or start /usr/bin/dv-ID */
static void fence_known(struct wlc *c)
{
    static const char dir[] = "/usr/bin/dv-", key[] = "\nExec=";
    static char b[4096];
    char p[96], exe[64], *q, *e;
    ksnprintf(p, sizeof p, "/proc/%d/stat", c->pid);
    if (!fence_file(p, b, 600) || !(q = strrchr(b, ')')) || strlen(q) < 5) return;
    int up = (int)kstrtol(q + 4, 0, 10);                      /* "PID (NAME) S PARENT ..." */
    if (up <= 1) return;
    ksnprintf(p, sizeof p, "/proc/%d/exe", up);
    long n = dv_syscall(89, (long)p, (long)exe, sizeof exe - 1, 0, 0, 0);
    if (n <= (long)sizeof dir - 1 || n >= (long)sizeof exe - 1) return;
    exe[n] = 0;
    const char *id = exe + sizeof dir - 1;
    if (strncmp(exe, dir, sizeof dir - 1) || strchr(id, '/') || !strncmp(id, "my-", 3)) return;
    ksnprintf(p, sizeof p, "/usr/share/applications/%s.desktop", id);
    if (!fence_file(p, b, sizeof b) || !strstr(b, "\nX-DeviOS-Fence=1\n")) return;
    if (!(q = strstr(b, key)) || strncmp(q + sizeof key - 1, exe, (size_t)n) || !strchr(" \n", q[sizeof key - 1 + n])) return;
    if ((q = strstr(b, "\nIcon=")) && (e = strchr(q + 6, '\n')) && e - q - 6 < (long)sizeof c->kpic) { memcpy(c->kpic, q + 6, (size_t)(e - q - 6)); c->kpic[e - q - 6] = 0; }
    if (!(q = strstr(b, "\nName=")) || !(e = strchr(q + 6, '\n')) || e == q + 6) return;
    *e = 0;
    strlcpy(c->known, id, sizeof c->known);
    strlcpy(c->kname, q + 6, sizeof c->kname);
    c->starter = up;
}
static void post(struct wlc *c, uint32_t id, int op, const char *sig, ...);
static void flush(struct wlc *c);
/* It asks for a web address.  Only right after a click or key of the owner's in one of its windows, one address for each, a few in ten seconds.  Its
 * starter gets it (event `open`), stands outside the fence and looks where it leads (user/discord): what comes from in here opens nothing itself */
#define FC_LINK_MS 2000
static const char *fence_link(struct wlc *c, const char *url)
{
    static struct ration links;
    struct wlc *in = 0, *to = 0;
    size_t n = strlen(url);
    for (size_t i = 0; i < n; i++) if ((uint8_t)url[i] <= ' ' || (uint8_t)url[i] >= 127) return "a character that no address has";
    if (n > 900 || (strncmp(url, "https://", 8) && strncmp(url, "http://", 7))) return "not a web address";
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *o = &clients[i];
        if (!o->used || o->closing) continue;
        if (o->fenced && o->pid == c->pid && (!in || o->input_ms > in->input_ms)) in = o;
        if (!o->fenced && o->pid == c->starter && o->sessions) to = o;
    }
    if (!in || !in->input_ms || clock_ms() - in->input_ms > FC_LINK_MS) return "nobody clicked";
    if (in->link_ms == in->input_ms) return "that click has opened one";
    if (!to) return "its starter is not there";
    if (!ration(&links, 4, 2500)) return "too many";
    in->link_ms = in->input_ms;
    post(to, to->sessions->id, 3, "s", url);
    flush(to);
    return 0;
}

/* ------------------------------------------------------------ its name */
static void fence_id(struct wlc *c, char *b, size_t cap, const char *s)
{
    if (c->known[0]) { strlcpy(b, c->known, cap); return; }
    int n = 0, ok = !strncmp(s, "my-", 3) && s[3];
    for (; ok && s[n]; n++)
        ok = n < 47 && ((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') || (s[n] >= '0' && s[n] <= '9') || s[n] == '-' || s[n] == '_');
    strlcpy(b, ok ? s : "my-app", cap);
}
/* a trial of DeviBuilder's has no entry: "my-kitchen-timer-trial" is "Kitchen Timer (trial)", which no program of the system is */
static void fence_trial(const char *id, char *b, size_t cap)
{
    size_t n = strlen(id), k = 0;
    if (n < 10 || strncmp(id, "my-", 3) || strcmp(id + n - 6, "-trial")) return;
    for (size_t i = 3; i < n - 6 && k + 10 < cap; i++)
        b[k++] = id[i] == '-' ? ' ' : id[i - 1] == '-' && id[i] >= 'a' && id[i] <= 'z' ? (char)(id[i] - 32) : id[i];
    strlcpy(b + k, " (trial)", cap - k);
}
/* the app's name from its entry in the Start menu, or its id; returns 0 when it has no entry (only those are looked up
 * for a picture: both we and the kernel remember 64 names, and an app could make up any number) */
static int fence_name(const char *id, char *b, size_t cap)
{
    char p[96];
    void *d = 0;
    size_t n = 0;
    strlcpy(b, id, cap);
    fence_trial(id, b, cap);
    ksnprintf(p, sizeof p, "/usr/share/applications/%s.desktop", id);
    if (vfs_read_all(p, &d, &n, 4096)) return 0;
    char *q = strstr(d, "\nName="), *e;
    if (q) {
        q += 6;
        for (e = q; *e && *e != '\n' && *e != '\r'; e++) { }
        *e = 0;
        if (*q) strlcpy(b, q, cap);
    }
    kmfree(d);
    return 1;
}
static const char *pic_id(struct wlc *c, const char *id)  /* the id to look a window's program and picture up with, "": none */
{
    char b[8];
    if (c->known[0]) return c->known;
    if (!id[0]) id = c->app_id;
    return c->fenced && !fence_name(id, b, sizeof b) ? "" : id;
}
static int pic_icon(struct wlc *c, const char *pic)
{
    int ic = c->kpic[0] ? ui_app_theme_icon(c->kpic) : 0;    /* a package's own: the entry's picture */
    return ic > 0 || !pic[0] ? ic : ui_app_icon_id(pic);
}
/* The whole screen, for a package's own program alone (Discord): a picture of the login screen could ask for the password there.  So only the window in
 * use gets it, right after a click or key of the owner's (not Esc), one time for each; a notice of ours says whose picture it is and how to leave, over
 * the picture and with none of its own next to it; and Esc held for a second always ends it, whatever the program does (fence_tick) */
#define FC_FULL_MS 2000
#define FC_SAYS_MS 6000                                   /* a notice stays for five seconds */
#define FC_ESC_MS  1000
static int full_pid;                                      /* who filled it last, */
static uint64_t full_at;                                  /* and when */
static void top_fullscreen(struct wtop *t, int on);
static int fence_full(struct wlc *c, struct wtop *t)
{
    struct wlc *in = 0;
    struct ui_window *f = wm_focused();
    if (!c->known[0] || !t->win || !f || wm_win(t->win) != f || start_menu_open() || devshell_grab()) return 0;
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *o = &clients[i];
        if (o->used && !o->closing && o->fenced && o->pid == c->pid && (!in || o->act_ms > in->act_ms)) in = o;
    }
    if (!in || !in->act_ms || in->full_ms == in->act_ms || clock_ms() - in->act_ms > FC_FULL_MS) return 0;
    in->full_ms = in->act_ms;
    return 1;
}
static void fence_full_says(struct wlc *c, struct wtop *t)
{
    char b[96];
    ksnprintf(b, sizeof b, "%s fills the whole screen. Hold Esc for a second to leave.", c->kname);
    ui_notify(c->kname, b, pic_icon(c, pic_id(c, t->app_id)));
    full_pid = c->pid;
    full_at = clock_ms();
}
static void fence_esc(struct wlc *c)                      /* on every pass: Esc is held in one of its windows */
{
    if (!kbd_focus || kbd_focus->o->c != c) { c->esc_ms = 0; return; }
    if (clock_ms() - c->esc_ms < FC_ESC_MS) return;
    c->esc_ms = 0;
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        if (t->used && t->o && t->fs && t->o->c->pid == c->pid) top_fullscreen(t, 0);
    }
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].pid == c->pid) clients[i].act_ms = 0;     /* not again without a new click */
}
static void fence_notice(struct wlc *c, const char *title, const char *body, int icon)   /* in its own name */
{
    static struct ration notices;
    if (full_at && c->pid == full_pid && clock_ms() - full_at < FC_SAYS_MS) return;
    if (!ration(&notices, 3, 5000)) return;
    char name[64], b[160];
    if (c->known[0]) strlcpy(name, c->kname, sizeof name);
    else fence_name(c->app_id[0] ? c->app_id : "my-app", name, sizeof name);
    ksnprintf(b, sizeof b, "%s%s%s", strcmp(title, name) ? title : "", strcmp(title, name) && title[0] && body[0] ? ": " : "", body);
    ui_notify(name, b, icon);
}
static int fence_session(struct wlc *c, int op, struct wla *a, int icon)      /* dv_session_v1; 1: dealt with */
{
    if (!c->fenced || op < 3) return 0;                   /* who it is, a window's key, ready */
    if (op == 4) fence_notice(c, a[0].s, a[1].s, icon);
    else if (op == 5 && c->known[0] && !a[0].s[0]) {
        const char *no = fence_link(c, a[1].s);
        klog(KLOG_INFO, "wl: client %d is fenced: a web address %s%s", c->idx, no ? "refused: " : "goes to its starter", no ? no : "");     /* never which one */
    }
    else klog(KLOG_WARN, "wl: client %d is fenced: %s refused", c->idx, op == 3 ? "to keep an open file" : op == 6 ? "to have windows activated again" :
              "to open a program, a file or an address");
    return 1;
}

/* ------------------------------------------------------------ in use */
static int fence_used(struct wlc *c) { return c->input_ms && clock_ms() - c->input_ms < 1000; }
static int fence_paste(struct wlc *c) { return c->paste_ms && clock_ms() - c->paste_ms <= 1000; }
/* its menus may be there.  A press on a window goes to its program before the focus does, so a click just now is as good as
 * the focus */
static int fence_menus(struct wlc *c)
{
    return ((kbd_focus && kbd_focus->o->c == c) || fence_used(c)) && !start_menu_open() && !devshell_grab();
}
/* May its new window come to the front and take the keyboard?  When nothing has it, when the app is in use, and three times
 * (then once in five seconds) by itself, as every app does when it starts.  Else it opens behind the window in use: an app
 * that opens windows all day must not keep the owner from the Task Manager, or read what is typed elsewhere. */
#define FC_SHOW_MS 10000                                  /* discord-one: show_fence (wl_server.c), until the program has shown its window */
static int fence_ahead(struct wlc *c)
{
    static struct ration fronts;
    struct ui_window *f = wm_focused();
    struct wtop *t = f ? top_of_win(wm_handle(f)) : 0;
    if (c->show_ms && clock_ms() - c->show_ms < FC_SHOW_MS) { c->show_ms = 0; return 1; }      /* once for each show_fence */
    return !f || fence_used(c) || (t && t->o && t->o->c->pid == c->pid) || ration(&fronts, 3, 5000);
}
static void fence_key(struct wlc *c, const struct input_key *k)      /* a key goes to its window */
{
    if (k->code == KEY_ESC) c->esc_ms = k->down ? clock_ms() : 0;
    if (!k->down) return;
    c->input_ms = clock_ms();
    if (k->code != KEY_ESC) c->act_ms = c->input_ms;
    if (k->mods & (MOD_ALT | MOD_GUI)) return;
    if ((k->code == KEY_V && (k->mods & MOD_CTRL)) || (k->code == KEY_INSERT && (k->mods & MOD_SHIFT) && !(k->mods & MOD_CTRL)))
        c->paste_ms = c->input_ms;
}
/* may this menu show, w x h at *x, *y (moved onto the screen)? */
static int fence_popup(struct wpop *p, int *x, int *y, int w, int h)
{
    struct wlc *c = p->o->c;
    struct wxs *par = p->parent;
    struct ui_window *pw = par && par->top && par->top->win ? wm_win(par->top->win) : 0;
    struct ui_layer *pl = par && par->pop ? par->pop->L : 0;
    struct ui_rect r;
    int sw = wm_screen_w(), sh = wm_work_h();
    if (!fence_menus(c)) return 0;
    if (pw && !pw->minimized) wm_frame_rect(pw, &r);
    else if (pl) { r.x = pl->x; r.y = pl->y; r.w = pl->w; r.h = pl->h; }
    else return 0;
    if (w > sw / 2 || h > sh) return 0;
    if (*x > sw - w) *x = sw - w;
    if (*y > sh - h) *y = sh - h;
    if (*x < 0) *x = 0;
    if (*y < 0) *y = 0;
    return *x <= r.x + r.w + 8 && *x + w >= r.x - 8 && *y <= r.y + r.h + 8 && *y + h >= r.y - 8;
}

static void fence_tick(void)                              /* on every pass */
{
    fence_watch();
    fence_serving = 1;
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].fenced && clients[i].esc_ms) fence_esc(&clients[i]);
    for (int i = 0; i < WL_POPS; i++) {
        struct wpop *p = &pops[i];
        if (p->used && p->o && p->L && p->o->c->fenced && !fence_menus(p->o->c)) pop_done(p);
    }
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        if (t->used && t->o && t->waits && !t->win && t->xs && t->xs->s && t->xs->s->has) top_map(t);
    }
    fence_serving = 0;
}
