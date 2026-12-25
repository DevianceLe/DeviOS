/* Counter: a window with buttons.  The number is there again at the next start. */
#include "app.h"

enum { ADD = 1, SUBTRACT, RESET };       /* the numbers of the buttons */

static int count;
static ui_widget *number;

static void show_count(void)
{
    char text[32];
    snprintf(text, sizeof text, "%d", count);
    ui_widget_set_text(number, text);
    app_set_int("count", count);
}

static int on_event(const struct ui_event *ev)
{
    if (ev->type != UI_EV_COMMAND) return 0;
    if (ev->command.id == ADD) count++;
    if (ev->command.id == SUBTRACT) count--;
    if (ev->command.id == RESET) count = 0;
    show_count();
    return 1;
}

int main(void)
{
    ui_window *win = app_window(320, 150, 0, on_event);
    number = ui_label(win, 16, 20, 288, 50, "", UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_LABEL_HEADING);
    ui_button(win, 16, 100, 90, 34, "-1", SUBTRACT);
    ui_button(win, 115, 100, 90, 34, "Reset", RESET);
    ui_widget *add = ui_button(win, 214, 100, 90, 34, "+1", ADD);
    ui_button_set_style(add, UI_BUTTON_DEFAULT);
    count = app_get_int("count", 0);
    show_count();
    return ui_run();
}
