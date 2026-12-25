/* dv-chat.c -- the chat bubble app.
 *
 * What it is
 *   /usr/bin/dv-chat: a ring-3 program that puts a chat-bubble button in the taskbar next to Start and
 *   slides up a panel in which the owner talks to the language model on their own PC (chat_talk.c).
 *
 * This file: the session, through /dev/dvsession (kernel/addons/desk/session_dev.c, records { u32 op; u32 len; payload }
 * both ways).  On start it IDENTIFYs as "chatbubble", sends RQ_WIDGET so the taskbar grows the bubble, and
 * opens one window that starts hidden; EV_WIDGET (the bubble was clicked) slides it up or down with RQ_VIS.
 * Pixels go up with RQ_COMMIT (only the rows that changed).  The rest of the program is listed in chat.h.
 *
 * Single instance: X-DeviOS-Instance=single in chatbubble.desktop.  The state (messages, the unsent text,
 * the size) is saved at every message and when the session asks before an update.
 *
 * Build: `make dv-chat` (mk/chat.mk), build.dv's step `chat` in the OS: a static ELF64 on Linux system
 * calls with the toolkit's files built for ring 3, in the OS compiler's dialect.
 * Tests: chat.marks=1 on the kernel's command line logs where the buttons are. */
#include "chat.h"
#include "devshell.h"                           /* FBIO_GETSIZE: the screen's size */

#define RQ_IDENTIFY 1
#define RQ_TOPLEVEL 2
#define RQ_COMMIT   3
#define RQ_DESTROY  5
#define RQ_READY    6
#define RQ_WIDGET   10
#define RQ_VIS      11
#define EV_CONFIGURE 102
#define EV_MOUSE     103
#define EV_KEY       104
#define EV_CLOSE     105
#define EV_PREPARE   106
#define EV_OPEN      107
#define EV_FOCUS     109
#define EV_WHEEL     110
#define EV_WIDGET    111

#define APP_ID    "chatbubble"
#define WIN_KEY   "chatbubble/1"
#define WIN_ID    1u
#define PANEL_X   64                            /* the panel's left: the bubble's left in the taskbar */
#define MIN_W     360
#define MIN_H     320
#define MAX_DIM   4096

static int dv = -1, shown;
static uint32_t *fb, *was;                      /* the picture, and the one the session has */
static int was_ok;

static void request(uint32_t op, const void *p, uint32_t len)
{
    uint8_t hdr[8];
    put_le32(hdr, op);
    put_le32(hdr + 4, len);
    dv_write(dv, hdr, 8);
    if (len) dv_write(dv, p, len);
}

static void show(int on, int x)
{
    uint8_t b[12];
    put_le32(b, WIN_ID);
    put_le32(b + 4, (uint32_t)on);
    put_le32(b + 8, (uint32_t)x);
    request(RQ_VIS, b, sizeof b);
    if (on) clip_connect();
}

/* ------------------------------------------------------------ the picture */
static void resize(int w, int h)
{
    w = KCLAMP(w, MIN_W, MAX_DIM);
    h = KCLAMP(h, MIN_H, MAX_DIM);
    view_dirty = 1;
    if (fb && w == win_w && h == win_h) return;
    size_t n = (size_t)w * (size_t)h * 4;
    uint32_t *a = kmalloc(n), *b = kmalloc(n);
    if (!a || !b) {
        kmfree(a);
        kmfree(b);
        klog(KLOG_ERR, "dv-chat: out of memory for the window");
        if (!fb) dv_exit_group(1);
        return;
    }
    kmfree(fb);
    kmfree(was);
    fb = a;
    was = b;
    was_ok = 0;
    win_w = w;
    win_h = h;
}

static void commit(void)
{
    size_t row = (size_t)win_w * 4;
    int y0 = 0, y1 = win_h;
    if (was_ok) {
        while (y0 < y1 && !memcmp(fb + (size_t)y0 * (size_t)win_w, was + (size_t)y0 * (size_t)win_w, row)) y0++;
        while (y1 > y0 && !memcmp(fb + (size_t)(y1 - 1) * (size_t)win_w, was + (size_t)(y1 - 1) * (size_t)win_w, row)) y1--;
        if (y0 == y1) return;
    }
    size_t at = (size_t)y0 * (size_t)win_w, n = (size_t)(y1 - y0) * row;
    uint8_t h[28];
    put_le32(h, RQ_COMMIT);
    put_le32(h + 4, 20 + (uint32_t)n);
    put_le32(h + 8, WIN_ID);
    put_le32(h + 12, 0);
    put_le32(h + 16, (uint32_t)y0);
    put_le32(h + 20, (uint32_t)win_w);
    put_le32(h + 24, (uint32_t)(y1 - y0));
    dv_write(dv, h, sizeof h);
    dv_write(dv, fb + at, n);
    memcpy(was + at, fb + at, n);
    was_ok = 1;
}

/* ------------------------------------------------------------ what is Chat's own (chat.h) */
static void about(struct sb *o)
{
    sb_put(o, "You are the chat of DeviOS, a small desktop operating system that its owner builds. You run on the owner's PC; "
        "the owner talks to you from a DeviOS computer. Answer in the owner's language, in plain words, short unless asked "
        "for more. The chat shows bold, lists, headings, tables and code blocks; it cannot show emoji, HTML or LaTeX.\n"
        "This is a plain chat: you see nothing of the computer, not its screen, files, log or settings, only what is written "
        "here; you cannot open web pages and you cannot change anything. Never say that you did, saw or will do such a thing. "
        "When the owner wants something looked up on the computer, sent along (a file, a picture of the screen), or an app built, "
        "say that the app DeviBuilder in the Start menu does that.", -1);
}

static const char *words(int which)
{
    return which == WD_HEAD ? "The language model on your PC" : which == WD_HINT ? "Write a message" : which == WD_HELLO ? "What would you like to know?" :
           which == WD_HELLO2 ? "The answers come from the language model on your own PC. Nothing leaves your home network." : "Enter sends, Shift+Enter starts a new line.";
}

const struct chatprog P = {
    .tag = "dv-chat", .dir = "/var/lib/devios/session/chatbubble", .about = about,
    .words = words,
};

/* ------------------------------------------------------------ events */
#define OLD_SIZE(w, h) ((w) == 480 && (h) == 420)   /* the only size before 620x720: nobody chose it */
static int placed;                              /* the session told us the window's size once */
static uint64_t old_at;                         /* the window kept the old size over an update: when to open it anew, 0: no */

static void event(uint32_t op, const uint8_t *p, uint32_t len)
{
    uint32_t v[8] = { 0 };
    for (uint32_t i = 0; i < 8 && i * 4 + 4 <= len; i++) v[i] = get_le32(p + i * 4);
    if (op == EV_PREPARE) {                     /* an update: the state first */
        talk_save(shown);
        request(RQ_READY, v, 4);
        return;
    }
    if (op == EV_WIDGET || op == EV_OPEN) {     /* the bubble was clicked; Chat was opened from the Start menu */
        shown = op == EV_OPEN || !shown;
        if (shown) view_theme();
        show(shown, PANEL_X);
        view_dirty = 1;
        return;
    }
    if (v[0] != WIN_ID) return;
    switch (op) {
    case EV_CONFIGURE:
        resize((int)v[1], (int)v[2]);
        if (!OLD_SIZE(win_w, win_h)) { want_w = win_w; want_h = win_h; }
        else if (!placed) old_at = clock_ms() + 3000;   /* the session is done with the update by then */
        placed = 1;
        break;
    case EV_MOUSE: view_mouse((int)v[3], (int)v[1], (int)v[2], (int)v[4], (int)v[7], (int)v[6]); break;
    case EV_WHEEL: view_wheel((int)v[1], (int)v[2], (int)v[3]); break;
    case EV_KEY: if (v[2]) view_key(v[1], v[3], v[4]); break;
    case EV_FOCUS:
        win_focus_on = (int)v[1];
        if (win_focus_on) view_theme();
        view_dirty = 1;
        break;
    case EV_CLOSE:
        talk_save(0);
        request(RQ_DESTROY, v, 4);
        dv_exit_group(0);
    }
}

static void read_events(void)
{
    static uint8_t b[16384];
    long n = dv_read(dv, b, sizeof b);
    for (long k = 0; k + 8 <= n; ) {
        uint32_t op = get_le32(b + k), len = get_le32(b + k + 4);
        if (k + 8 + (long)len > n) break;
        event(op, b + k + 8, len);
        k += 8 + (long)len;
    }
}

/* ------------------------------------------------------------ start */
static void first_size(void)                    /* the kept size or ours, on this screen */
{
    struct fbio_size s = { 1280, 800, 0, 0 };
    int fd = dv_open("/dev/fb", 0 | DV_O_CLOEXEC, 0);
    if (fd >= 0) { dv_syscall(16, fd, FBIO_GETSIZE, (long)&s, 0, 0, 0); dv_close(fd); }
    if (want_w < MIN_W || want_h < MIN_H || OLD_SIZE(want_w, want_h)) { want_w = 620; want_h = 720; }
    want_w = KMIN(want_w, (int)s.w - 20);
    want_h = KMIN(want_h, (int)s.h - UI_TB_H - UI_TITLE_H - 10);
    resize(want_w, want_h);
}

static void window_open(int visible)
{
    uint8_t tp[144];
    memset(tp, 0, sizeof tp);
    put_le32(tp, WIN_ID);
    put_le32(tp + 4, (uint32_t)win_w);
    put_le32(tp + 8, (uint32_t)win_h);
    put_le32(tp + 12, visible ? 1 : 3);         /* resizable | starts hidden: the bubble slides it up */
    strlcpy((char *)tp + 16, WIN_KEY, 64);
    strlcpy((char *)tp + 80, "Chat", 64);
    request(RQ_TOPLEVEL, tp, sizeof tp);
    show(shown, shown ? PANEL_X : -1);          /* a core before it does not know "starts hidden" */
}

/* a program cannot resize its own window: a new one with our size takes its place */
static void old_size_out(void)
{
    static int gone;
    uint8_t id[4];
    old_at = 0;
    if (!gone) {
        if (!OLD_SIZE(win_w, win_h)) return;    /* resized meanwhile */
        put_le32(id, WIN_ID);
        request(RQ_DESTROY, id, sizeof id);
        gone = 1;
        old_at = clock_ms() + 400;              /* its closing gives the focus to another window: ours comes after that */
        return;
    }
    first_size();
    window_open(0);
    was_ok = 0;
    view_dirty = 1;
    klog(KLOG_INFO, "dv-chat: the window had the old size, now %dx%d", win_w, win_h);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    dv = dv_open("/dev/dvsession", 2 | DV_O_CLOEXEC, 0);
    if (dv < 0) { klog(KLOG_ERR, "dv-chat: no /dev/dvsession (%s)", kstrerror(-dv)); return 1; }
    request(RQ_IDENTIFY, APP_ID, sizeof APP_ID);
    char wg[64];
    memset(wg, 0, sizeof wg);
    strlcpy(wg, "chat", 16);
    strlcpy(wg + 16, "Chat", 48);
    request(RQ_WIDGET, wg, sizeof wg);

    view_init();
    shown = talk_load();
    first_size();
    window_open(shown);
    if (shown) talk_save(0);
    klog(KLOG_INFO, "dv-chat: up (window %dx%d)", win_w, win_h);
    clip_connect();
    uint64_t painted = 0;
    for (;;) {
        struct dv_pollfd pf[2 + CLIP_FDS] = { { dv, DV_POLLIN, 0 }, { -1, 0, 0 } };
        uint64_t now = clock_ms();
        int wait = view_animating() ? 200 : 1000;
        pf[1].fd = net_fd(&pf[1].events);
        if (view_dirty) wait = now - painted >= 30 ? 0 : (int)(30 - (now - painted));
        if (old_at) wait = KMIN(wait, now >= old_at ? 0 : (int)(old_at - now));
        clip_flush();
        int nclip = clip_fds(pf + 2);
        dv_poll(pf, 2 + nclip, wait);
        clip_run(pf + 2, nclip);
        if (pf[0].revents) read_events();
        if (old_at && clock_ms() >= old_at) old_size_out();
        net_run();
        now = clock_ms();
        if ((view_dirty && now - painted >= 30) || (view_animating() && now - painted >= 200)) {
            view_dirty = 0;
            ui_gc g;
            gfx_gc_init(&g, fb, win_w, win_w, win_h, 0);
            view_draw(&g);
            commit();
            painted = clock_ms();
        }
    }
}
