/* Calculator: a grid of buttons from an array; the keyboard works too. */
#include "app.h"

static const char *const keys[] = { "C", "<", "%", "/",  "7", "8", "9", "*",  "4", "5", "6", "-",  "1", "2", "3", "+",  "+/-", "0", ".", "=" };
static char entry[24] = "0";             /* what is typed or shown */
static double first;                     /* the number before the operator */
static char op;                          /* + - * / or 0 */
static int fresh = 1;                    /* the next digit begins a new number */
static int second;                       /* there is a number behind the operator */
static ui_widget *display;

static void show_number(double v)
{
    if (v != v || fabs(v) > 1e300) strlcpy(entry, "Error", sizeof entry);
    else snprintf(entry, sizeof entry, "%.10g", v);
    fresh = 1;
}

static void calculate(void)
{
    double v = atof(entry);
    if (op == '+') show_number(first + v);
    if (op == '-') show_number(first - v);
    if (op == '*') show_number(first * v);
    if (op == '/') { if (v == 0) strlcpy(entry, "Error", sizeof entry); else show_number(first / v); }
    op = 0;
    fresh = 1;
}

static int press(const char *k)          /* 0: not a key of ours */
{
    size_t n = strlen(entry);
    if (isdigit(k[0]) || k[0] == '.') {
        if (fresh) { strlcpy(entry, k[0] == '.' ? "0" : "", sizeof entry); fresh = 0; }
        if (k[0] == '.' && strchr(entry, '.')) return 1;
        if (!strcmp(entry, "0") && k[0] != '.') entry[0] = 0;
        if (strlen(entry) < 14) strlcat(entry, k, sizeof entry);
        second = 1;
    } else if (!strcmp(k, "+/-")) { show_number(-atof(entry)); second = 1; }
    else if (k[0] == 'C') { strlcpy(entry, "0", sizeof entry); op = 0; fresh = 1; }
    else if (k[0] == '<') { if (!fresh) entry[n - 1] = 0; if (!entry[0]) strlcpy(entry, "0", sizeof entry); }
    else if (k[0] == '%') { show_number(atof(entry) / 100 * (op == '+' || op == '-' ? first : 1)); second = 1; }     /* 200 + 10 % is 220 */
    else if (k[0] == '=') calculate();
    else if (strchr("+-*/", k[0])) {
        if (op && second) calculate();
        first = atof(entry);
        op = k[0];
        fresh = 1;
        second = 0;
    } else return 0;
    ui_widget_set_text(display, entry);
    return 1;
}

static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_COMMAND) return press(keys[ev->command.id - 1]);
    if (ev->type == UI_EV_KEY && ev->key.down) {
        char k[2] = { (char)ev->key.ch, 0 };
        if (ev->key.code == KEY_ENTER) k[0] = '=';
        if (ev->key.code == KEY_BACKSPACE) k[0] = '<';
        if (ev->key.code == KEY_ESC) k[0] = 'C';
        return k[0] && press(k);
    }
    return 0;
}

int main(void)
{
    ui_window *win = app_window(276, 344, 0, on_event);
    display = ui_label(win, 16, 14, 244, 50, entry, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE | UI_LABEL_HEADING);
    for (int i = 0; i < 20; i++) {       /* 4 in a row, 5 rows; the ids are 1 to 20 */
        ui_widget *b = ui_button(win, 16 + i % 4 * 62, 76 + i / 4 * 50, 58, 44, keys[i], i + 1);
        if (keys[i][0] == '=') ui_button_set_style(b, UI_BUTTON_DEFAULT);
    }
    return ui_run();
}
