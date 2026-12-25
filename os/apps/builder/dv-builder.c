/* dv-builder.c -- DeviBuilder's window (builder.h says which file does what): the owner talks to the language model on their own PC about apps,
 * about this computer and about DeviOS itself.  The talk it shares with Chat (apps/chat/chat.h).
 *
 * This program is started by the keeper (/usr/bin/dv-builder, apps/keeper), behind the fence, with a pipe each way.  Started by hand it only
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
    else if (m->type == K_BYE) { klog(KLOG_INFO, "dv-builder: ends (%.100s)", kp_gt(&r, 1000, 0)); talk_save(0); ending = 1; link_say(W_SAVED, 0); ui_quit(); }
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
        talk_save(0);
        ending = 1;
        ui_quit();
    }
    run_tick();
    if (FULL && os_wish_ready()) os_wish();                  /* nobody has to click "Change DeviOS" */
    link_watch();
    if (!W) return;
    int want = view_animating() || card_on() || proj_loading() ? 200 : app_runs() ? 500 : 0;
    if (want != tick) {
        ui_timer_stop(W, T_TICK);
        if (want) ui_timer_start(W, T_TICK, (uint32_t)want, 1);
        tick = want;
    }
    if (view_dirty || view_animating()) ui_window_invalidate(W, 0, 0, -1, -1);
    view_dirty = 0;
}

/* ------------------------------------------------------------ what is DeviBuilder's own in the talk (chat.h) */
const struct chatprog P = {
    .tag = "dv-builder", .dir = KP_TALKS, .about = about, .words = looks_words, .colour = looks_colour, .model = model_name, .net_why = model_why,
    .tools = tools_spec, .most = tools_most, .tools_run = tools_run, .tools_end = calls_end, .tools_fold = tools_fold, .tools_stop = tools_stop, .doing = tools_doing, .now = tools_now,
    .question = tools_question, .forget = attach_forget, .head = side_bar, .hello = ideas, .draw = tools_draw, .side = side_draw, .press = tools_press, .wheel = side_wheel,
};

/* ------------------------------------------------------------ the window */
static void mouse(int kind, const struct ui_event *ev) { view_mouse(kind, ev->mouse.x - SIDE_W, ev->mouse.y, ev->mouse.button, ev->mouse.clicks, ev->mouse.mods); }

static void begin(void)                                      /* the first picture of the window: the keeper answers no question before W_UP */
{
    up = 1;
    link_say(W_UP, 0);
    spec_load();
    about_load();
    proj_refresh(0);
}

static int on_event(const struct ui_event *ev)
{
    int r = 1;
    switch (ev->type) {
    case UI_EV_PAINT:
        ui_window_size(W, &win_w, &win_h);
        win_w -= SIDE_W;                                     /* the talk; side_draw() draws left of it */
        ui_gc g = *ev->paint.gc;
        g.ox += SIDE_W;
        view_draw(&g);
        if (!up) begin();
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        view_key(ev->key.code, ev->key.mods, ev->key.ch);
        break;
    case UI_EV_MOUSE_DOWN:  mouse(1, ev); break;
    case UI_EV_MOUSE_UP:    mouse(2, ev); break;
    case UI_EV_MOUSE_MOVE:  view_mouse(3, ev->mouse.x - SIDE_W, ev->mouse.y, 0, 0, ev->mouse.mods); break;
    case UI_EV_MOUSE_LEAVE: view_mouse(4, -9999, -1, 0, 0, 0); break;
    case UI_EV_WHEEL:       view_wheel(ev->wheel.x - SIDE_W, ev->wheel.y, ev->wheel.dy); break;
    case UI_EV_RESIZE:
        ui_window_size(W, &want_w, &want_h);
        view_dirty = 1;
        break;
    case UI_EV_FOCUS: case UI_EV_BLUR:
        win_focus_on = ev->type == UI_EV_FOCUS;
        view_dirty = 1;
        break;
    case UI_EV_THEME: view_dirty = 1; break;
    case UI_EV_TIMER: break;
    case UI_EV_SAVE_STATE: talk_save(0); return 1;           /* it is saved at every message too */
    case UI_EV_RESTORE_STATE: return 1;
    case UI_EV_CLOSE:                                        /* the owner: what waits is not done; an action that runs goes on to its end, in the keeper */
        if (card_on()) card_drop();
        talk_save(0);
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
    if (want_w < 720 || want_h < 480) { want_w = LOOKS_W; want_h = LOOKS_H; }
    want_w = KMIN(want_w, sw - 20);
    want_h = KMIN(want_h, sh - UI_TB_H - UI_TITLE_H - 10);
    win_w = want_w - SIDE_W;
    win_h = want_h;
    struct ui_window_desc d = { .title = "DeviBuilder", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = want_w, .h = want_h, .min_w = 720, .min_h = 480,
                                .flags = UI_WIN_RESIZABLE | UI_WIN_SELF_FILL, .icon = UI_ICON_PROGRAM, .on_event = on_event };
    tick = 0;
    if (!(W = ui_window_open(&d))) return 0;
    klog(KLOG_INFO, "dv-builder: up (window %dx%d)", want_w, want_h);
    return 1;
}

int main(int argc, char **argv)
{
    struct kp_w w = { 0 };
    if (link_start()) {
        static const char t[] = "This is DeviBuilder's window. It is started by DeviBuilder: open that in Start.\n";
        dv_write(2, t, sizeof t - 1);
        return 1;
    }
    kp_u(&w, KP_CONTRACT);
    kp_t(&w, "DeviBuilder", -1);
    link_hello(&w);
    int r = ui_init(argc, argv, "my-devibuilder");
    if (r) { klog(KLOG_ERR, "dv-builder: no desktop (%s)", kstrerror(-r)); return 1; }
    for (uint64_t t0 = clock_ms(); !greeted && link_run() && clock_ms() - t0 < 5000; ) link_wait(100);
    proj_start();
    for (;;) {
        if (!open_window()) return 1;
        win_after();
        r = ui_run();
        if (!hidden || ending || r) break;                   /* 1: the desktop went away */
        if (hidden == 1) link_say(W_HIDDEN, 0);
        else hidden = 0;
        while (hidden && !ending && link_run()) { run_tick(); link_wait(200); }
        if (hidden) break;
    }
    talk_save(0);
    for (uint64_t t0 = clock_ms(); link_run() && link_full() && clock_ms() - t0 < 1000; ) link_wait(50);        /* the last words go out */
    return ending ? 0 : 1;
}
