/* Timer: counts down with a bar and rings until somebody stops it. */
#include "app.h"

enum { CHOICE = 1, START, TICK };

static const char *const names[] = { "10 seconds", "1 minute", "5 minutes", "25 minutes" };
static const int seconds[] = { 10, 60, 300, 1500 };

static ui_window *win;
static ui_widget *left_label, *button, *bar, *choice;
static enum { READY, RUNNING, RINGING } state;
static int total;  /* seconds */
static uint64_t end;  /* app_ms() when the time is up */

static void show(double left)  /* seconds */
{
    char text[32];
    int s = (int)ceil(left);
    snprintf(text, sizeof text, "%d:%02d", s / 60, s % 60);
    ui_widget_set_text(left_label, state == RINGING ? "The time is up" : text);
    app_progress(bar, total - left, total);
}

static void set_state(int s)
{
    state = s;
    ui_widget_set_text(button, s == READY ? "Start" : "Stop");
    ui_widget_enable(choice, s == READY);
    if (s == READY) { ui_timer_stop(win, TICK); app_quiet(); }
    if (s == RUNNING) { end = app_ms() + total * 1000; ui_timer_start(win, TICK, 100, 1); }
    if (s == RINGING) ui_timer_start(win, TICK, 1000, 1);
    show(s == RINGING ? 0 : total);
}

static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_TIMER && state == RUNNING) {
        double left = ((double)end - app_ms()) / 1000;
        if (left > 0) { show(left); return 1; }
        set_state(RINGING);
        ui_notify("Timer", "The time is up.", UI_ICON_INFO);
    }
    if (ev->type == UI_EV_TIMER) {  /* rings: two tones, each second */
        app_tone(880, 200);
        app_tone(0, 100);
        app_tone(1175, 300);
        return 1;
    }
    if (ev->type == UI_EV_CHANGED && ev->command.id == CHOICE) {
        total = seconds[ev->command.value];
        show(total);
        return 1;
    }
    if (ev->type == UI_EV_COMMAND && ev->command.id == START) { set_state(state == READY ? RUNNING : READY); return 1; }
    return 0;
}

int main(void)
{
    win = app_window(320, 180, 0, on_event);
    left_label = ui_label(win, 16, 16, 288, 50, "", UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_LABEL_HEADING);
    bar = ui_progress(win, 16, 82, 288, 12);
    choice = ui_dropdown(win, 16, 130, 160, 34, names, 4, 1, CHOICE);
    button = ui_button(win, 194, 130, 110, 34, "Start", START);
    ui_button_set_style(button, UI_BUTTON_DEFAULT);
    total = seconds[1];
    show(total);
    return ui_run();
}
