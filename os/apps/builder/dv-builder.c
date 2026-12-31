/* dv-builder.c -- DeviBuilder's window (builder.h says which file does what): the owner talks to the language model on their own PC about apps,
 * about this computer and about DeviOS itself.  The talk it shares with Chat (apps/chat/chat.h).
 *
 * This program is started by the keeper (/usr/bin/dv-builder, apps/keeper), behind the fence unless the owner switched that off, with a pipe each way.  Started by hand it only
 * says so.  This file: an ordinary window of the toolkit's (ui.h) whose whole content is drawn by chat_view.c, the timer, and what the keeper
 * says without being asked: hide for a picture of the screen, come back, save and end.
 *
 * Tests: chat.marks=1 on the kernel's command line logs where the buttons are, in window coordinates. */
#include "builder.h"

#define T_TICK 1

static ui_window *W;
static int tick;                                             /* the timer's pace now, 0: off */
static int hidden, ending, greeted, up;                      /* no window for a moment; we end; K_HELLO came; W_UP went out */
static char release[40];                                     /* DeviOS's, "Build 260" */
static int version;                                          /* of DeviBuilder, 0 the original */
char win_model[96];
int win_flags, win_clip;

/* ------------------------------------------------------------ what the keeper says by itself */
static void hello(struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    kp_gu(&r);
    kp_gu(&r);
    win_flags = (int)kp_gu(&r);
    version = (int)kp_gu(&r);
    strlcpy(release, kp_gt(&r, 1000, 0), sizeof release);
    strlcpy(win_model, kp_gt(&r, 1000, 0), sizeof win_model);
    const char *say = kp_gt(&r, 4000, 0);
    greeted = 1;
    klog(KLOG_INFO, "dv-builder: the keeper of %s, version %d of DeviBuilder", release, version);
    if (*say) view_say(say);
    else if (win_flags & (KH_BEHIND | KH_NEWER)) view_say("DeviOS got an update. Your changes of it wait to be brought over: open DeviOS at the left.");
}

static void hide(void)                                       /* the toolkit cannot hide a window: it is closed, and main() opens it again */
{
    hidden = 1;
    if (W) ui_window_close(W);
}

void win_keeper(struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    if (m->type == K_ALIVE) link_say(W_ALIVE, 0);
    else if (m->type == K_HELLO) hello(m);
    else if (m->type == K_BYE) { klog(KLOG_INFO, "dv-builder: ends (%.100s)", kp_gt(&r, 1000, 0)); sess_save_all(); ending = 1; link_say(W_SAVED, 0); ui_quit(); }
    else if (m->type == K_HIDE) hide();
    else if (m->type == K_SHOW) { if (hidden) hidden = 0; else { hide(); hidden = 2; } }      /* started once more: a new window is on top */
    else if (m->type == K_SAY) view_say(kp_gt(&r, 4 * KP_KB, 0));
    else if (m->type == K_STATE) os_said(m);
    else if (m->type == K_MODEL) strlcpy(win_model, kp_gt(&r, 1000, 0), sizeof win_model);
    else if (m->type == K_NEWS) {
        int n = (int)kp_gu(&r);
        if (n == 1) win_clip = 1;
        if (n == 2) win_flags |= KH_PROTECT;
        if (n == 3) win_flags &= ~KH_PROTECT;
        if (n == 6) win_flags |= KH_UNFENCED;                /* "Run DeviBuilder outside the fence": from its next start */
        if (n == 7) win_flags &= ~KH_UNFENCED;
        if (n == 4 || n == 5) {
            win_flags = n == 4 ? win_flags | KH_FULL : win_flags & ~KH_FULL;
            klog(KLOG_INFO, "dv-builder: Full mode is %s", n == 4 ? "on" : "off");
            line_add(0, n == 4 ? "Full mode is on: DeviBuilder does everything without asking" : "Full mode is off: DeviBuilder asks again");
            spec_again();
        }
    }
    view_dirty = 1;
}

/* ------------------------------------------------------------ after every event */
void win_after(void)
{
    if (!link_run() && !ending) {                            /* without the keeper nothing here can do anything */
        klog(KLOG_WARN, "dv-builder: the keeper is gone");
        sess_save_all();
        ending = 1;
        ui_quit();
    }
    sess_tick();                                             /* each session's app; then the shown one is loaded again */
    if (FULL && os_wish_ready()) os_wish();                  /* nobody has to click "Change DeviOS" */
    link_watch();
    if (!W) return;
    int want = view_animating() || card_on() || proj_loading() || sess_working() ? 200 : app_runs() ? 500 : 0;
    if (want != tick) {
        ui_timer_stop(W, T_TICK);
        if (want) ui_timer_start(W, T_TICK, (uint32_t)want, 1);
        tick = want;
    }
    if (view_dirty || view_animating()) ui_window_invalidate(W, 0, 0, -1, -1);
    view_dirty = 0;
}

static void away(void) { if (W) wm_minimize(W); }           /* Esc in an empty input: into its button in the taskbar */

/* ------------------------------------------------------------ what is DeviBuilder's own in the talk (chat.h) */
static char talk_dir[240] = KP_TALKS;                        /* the Help chat's: in the account's home (the keeper's HOME for it) */
const struct chatprog P = {
    .tag = "dv-builder", .dir = talk_dir, .about = about, .words = looks_words, .colour = looks_colour, .model = model_name, .net_why = model_why,
    .tools = tools_spec, .most = tools_most, .tools_run = tools_run, .tools_end = calls_end, .tools_fold = tools_fold, .tools_stop = tools_stop, .doing = tools_doing, .now = tools_now,
    .question = tools_question, .forget = attach_forget, .head = side_bar, .hello = ideas, .draw = tools_draw, .side = side_draw, .press = tools_press, .wheel = side_wheel,
    .step = steps_look, .away = away, .cmds = cmds_list, .cmd = cmds_run, .enter = cmds_enter, .save = sess_state_save, .load = sess_state_load, .attach = attach_list,
    .plain = chat_draw, .plain_mouse = chat_mouse, .plain_wheel = chat_wheel, .sent = chat_sent,
};

/* ------------------------------------------------------------ the window */
static void mouse(int kind, const struct ui_event *ev) { view_mouse(kind, ev->mouse.x, ev->mouse.y, ev->mouse.button, ev->mouse.clicks, ev->mouse.mods); }

static void begin(void)                                      /* the first picture of the window: the keeper answers no question before W_UP */
{
    up = 1;
    link_say(W_UP, 0);
    spec_load();
    if (!win_model[0]) talk_find_model();                    /* a new install names none: the server's own */
    if (win_chat) return;                                    /* the Help chat: no projects, nothing about DeviOS */
    about_load();
    proj_refresh(0);
    sess_restore();                                          /* the other sessions that were open */
}

static int on_event(const struct ui_event *ev)
{
    int r = 1;
    sess_use(sess_shown);                                    /* the window's events and its picture are the shown session's */
    view_bg = 0;
    switch (ev->type) {
    case UI_EV_PAINT:
        ui_window_size(W, &win_w, &win_h);
        if (win_chat) view_left = view_right = 0;            /* the Help chat: the whole window is its plain look */
        else side_layout(win_w);                             /* the talk, and the sidebars side_draw() draws beside it */
        view_draw(ev->paint.gc);
        if (!up) begin();
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        view_key(ev->key.code, ev->key.mods, ev->key.ch);
        break;
    case UI_EV_MOUSE_DOWN:  mouse(1, ev); break;
    case UI_EV_MOUSE_UP:    mouse(2, ev); break;
    case UI_EV_MOUSE_MOVE:  view_mouse(3, ev->mouse.x, ev->mouse.y, 0, 0, ev->mouse.mods); break;
    case UI_EV_MOUSE_LEAVE: view_mouse(4, -9999, -1, 0, 0, 0); break;
    case UI_EV_WHEEL:       view_wheel(ev->wheel.x, ev->wheel.y, ev->wheel.dy); break;
    case UI_EV_RESIZE:
        ui_window_size(W, &want_w, &want_h);
        view_dirty = 1;
        break;
    case UI_EV_FOCUS: case UI_EV_BLUR:
        win_focus_on = ev->type == UI_EV_FOCUS;
        if (win_focus_on) view_look_read();                  /* Settings > DeviBuilder may have chosen another look */
        view_dirty = 1;
        break;
    case UI_EV_THEME: view_dirty = 1; break;
    case UI_EV_TIMER: break;
    case UI_EV_SAVE_STATE: sess_save_all(); return 1;        /* it is saved at every message too */
    case UI_EV_RESTORE_STATE: return 1;
    case UI_EV_CLOSE:                                        /* the owner: what waits is not done; an action that runs goes on to its end, in the keeper */
        if (card_on()) card_drop();
        sess_save_all();
        ending = 1;
        link_say(W_BYE, 0);
        return 0;
    case UI_EV_DESTROY: W = 0; return 1;
    default: r = 0;
    }
    win_after();
    return r;
}

static int open_window(void)
{
    int sw = 1280, sh = 800;
    ui_screen_size(&sw, &sh);
    int mw = win_chat ? 420 : 720, mh = win_chat ? 360 : 480;
    if (want_w < mw || want_h < mh) { want_w = win_chat ? 640 : LOOKS_W; want_h = win_chat ? 600 : LOOKS_H; }
    want_w = KMIN(want_w, sw - 20);
    want_h = KMIN(want_h, sh - UI_TB_H - UI_TITLE_H - 10);
    if (!win_chat) side_layout(want_w);
    win_h = want_h;
    struct ui_window_desc d = { .title = win_chat ? "Help chat" : "DeviBuilder", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = want_w, .h = want_h, .min_w = mw, .min_h = mh,
                                .flags = UI_WIN_RESIZABLE | UI_WIN_SELF_FILL, .icon = UI_ICON_PROGRAM, .on_event = on_event };
    tick = 0;
    if (!(W = ui_window_open(&d))) return 0;
    klog(KLOG_INFO, "dv-builder: up (window %dx%d)", want_w, want_h);
    return 1;
}

int main(int argc, char **argv)
{
    struct kp_w w = { 0 };
    sess_init();                                             /* before anything is loaded: how a new session begins */
    if (link_start()) {
        static const char t[] = "This is DeviBuilder's window. It is started by DeviBuilder: open that in Start.\n";
        dv_write(2, t, sizeof t - 1);
        return 1;
    }
    const char *ch = dv_getenv("DV_CHAT"), *home = dv_getenv("HOME");
    win_chat = ch ? (int)kstrtol(ch, 0, 10) : 0;
    if (win_chat > 0) {                                      /* the Help chat: its talk where the keeper put HOME, the plain look */
        view_plain = 1;
        if (home && home[0] == '/' && strlen(home) < sizeof talk_dir) strlcpy(talk_dir, home, sizeof talk_dir);
    } else win_chat = 0;
    kp_u(&w, KP_CONTRACT);
    kp_t(&w, win_chat ? "Help chat" : "DeviBuilder", -1);
    link_hello(&w);
    ui_scale_draws = 0;                       /* its views clip in gc pixels: drawn at 100 %, the compositor enlarges it */
    int r = ui_init(argc, argv, "my-devibuilder");
    if (r) { klog(KLOG_ERR, "dv-builder: no desktop (%s)", kstrerror(-r)); return 1; }
    for (uint64_t t0 = clock_ms(); !greeted && link_run() && clock_ms() - t0 < 5000; ) link_wait(100);
    if (!win_chat) proj_start();
    for (;;) {
        if (!hidden) {
            if (!open_window()) return 1;
            win_after();
            r = ui_run();
            if (!hidden || ending || r) break;               /* 1: the desktop went away */
            if (hidden == 1) link_say(W_HIDDEN, 0);
            else hidden = 0;
        }
        while (hidden && !ending && link_run()) { sess_tick(); link_wait(200); }
        if (hidden) break;
    }
    sess_save_all();
    for (uint64_t t0 = clock_ms(); link_run() && link_full() && clock_ms() - t0 < 1000; ) link_wait(50);        /* the last words go out */
    return ending ? 0 : 1;
}
