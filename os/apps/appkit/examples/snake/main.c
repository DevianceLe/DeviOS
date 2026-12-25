/* Snake: a game on a canvas.  It waits for the first arrow key; arrow keys steer, Space starts again. */
#include "app.h"

#define COLS 24
#define ROWS 18
#define CELL 20

static int sx[COLS * ROWS], sy[COLS * ROWS], length;     /* the snake, its head first */
static int dx, dy, new_dx, new_dy, food_x, food_y, score, best, over, going, frame;
static ui_widget *canvas, *label;

static void show_score(void)
{
    char text[60];
    snprintf(text, sizeof text, "Score %d     Best %d", score, best);
    ui_widget_set_text(label, text);
}

static int on_snake(int x, int y)
{
    for (int i = 0; i < length; i++) if (sx[i] == x && sy[i] == y) return 1;
    return 0;
}

static void place_food(void)
{
    do { food_x = app_random(COLS); food_y = app_random(ROWS); } while (on_snake(food_x, food_y));
}

static void new_game(void)
{
    length = 3;
    for (int i = 0; i < length; i++) { sx[i] = 6 - i; sy[i] = ROWS / 2; }
    dx = new_dx = 1;
    dy = new_dy = 0;
    score = over = going = frame = 0;
    place_food();
    show_score();
}

static void step(void)                   /* 60 times a second; the canvas is painted after it */
{
    if (over) { if (app_key(KEY_SPACE)) new_game(); return; }
    if (app_key(KEY_LEFT) || app_key(KEY_RIGHT) || app_key(KEY_UP) || app_key(KEY_DOWN)) going = 1;
    if (!going) return;                                  /* nobody loses before he has begun */
    if (app_key(KEY_LEFT) && dx == 0) { new_dx = -1; new_dy = 0; }
    if (app_key(KEY_RIGHT) && dx == 0) { new_dx = 1; new_dy = 0; }
    if (app_key(KEY_UP) && dy == 0) { new_dx = 0; new_dy = -1; }
    if (app_key(KEY_DOWN) && dy == 0) { new_dx = 0; new_dy = 1; }
    if (++frame % 7) return;                             /* the snake moves each 7th time */
    dx = new_dx;
    dy = new_dy;
    int x = sx[0] + dx, y = sy[0] + dy;
    if (x < 0 || y < 0 || x >= COLS || y >= ROWS || on_snake(x, y)) {
        over = 1;
        app_sound("error");
        if (score > best) { best = score; app_set_int("best", best); show_score(); }
        return;
    }
    int ate = x == food_x && y == food_y;
    if (ate) length++;
    for (int i = length - 1; i > 0; i--) { sx[i] = sx[i - 1]; sy[i] = sy[i - 1]; }
    sx[0] = x;
    sy[0] = y;
    if (ate) { score++; app_tone(660, 60); place_food(); show_score(); }
}

static int canvas_event(const struct ui_event *ev)
{
    if (ev->type != UI_EV_PAINT) return 0;
    ui_gc *g = ev->paint.gc;
    ui_fill(g, 0, 0, COLS * CELL, ROWS * CELL, UI_HEX(0x0E2A2A));
    app_circle(g, food_x * CELL + CELL / 2, food_y * CELL + CELL / 2, 8, UI_HEX(0xE0705A));
    for (int i = 0; i < length; i++)
        ui_fill_round(g, sx[i] * CELL + 1, sy[i] * CELL + 1, CELL - 2, CELL - 2, 5, i ? UI_HEX(0x2FA59C) : UI_HEX(0x8FE3D0));
    if (over || !going) {
        const struct font *f = ui_font(UI_FONT_HEADING);
        const char *text = over ? "Game over. Space: again" : "Press an arrow key";
        ui_text(g, f, (COLS * CELL - ui_text_width(f, text, -1)) / 2, 160, text, -1, UI_HEX(0xFFFFFF));
    }
    return 1;
}

int main(void)
{
    ui_window *win = app_window(COLS * CELL, ROWS * CELL + 40, 0, 0);
    label = ui_label(win, 12, 3, 400, 34, "", UI_VALIGN_MIDDLE);
    canvas = ui_canvas(win, 0, 40, COLS * CELL, ROWS * CELL, 0, canvas_event, 0);
    best = app_get_int("best", 0);
    new_game();
    app_game(canvas, 60, step);
    return ui_run();
}
