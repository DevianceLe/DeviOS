/* Paint: draws with the mouse into a picture of its own, which is kept as a PNG and is there again at the next start. */
#include "app.h"

enum { CLEAR = 1, SIZE, COLOR };         /* COLOR + 0..4: the colour buttons */

#define W 560
#define H 360
#define TOP 54                           /* the height of the row of tools */
static const char *const names[] = { "Ink", "Red", "Teal", "Blue", "Sun" };
static const ui_color colors[] = { 0xFF45566B, 0xFFC0392B, 0xFF149C98, 0xFF2E6FB7, 0xFFE0A030 };
static int color, size = 6, last_x, last_y;
static struct image *pic;
static ui_widget *canvas;
static ui_window *win;

static int canvas_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) { ui_image(ev->paint.gc, 0, 0, pic); return 1; }
    if (ev->type == UI_EV_MOUSE_UP) { app_save_picture("drawing.png", pic); return 1; }
    if (ev->type == UI_EV_MOUSE_DOWN) { last_x = ev->mouse.x; last_y = ev->mouse.y; }
    else if (ev->type != UI_EV_MOUSE_MOVE || !(ev->mouse.buttons & INPUT_BTN_LEFT)) return 0;
    app_line(app_draw_on(pic), last_x, last_y, ev->mouse.x, ev->mouse.y, size, colors[color]);
    last_x = ev->mouse.x;
    last_y = ev->mouse.y;
    ui_canvas_invalidate(canvas, 0, 0, -1, -1);          /* asks for a PAINT */
    return 1;
}

static void clear(void)
{
    ui_fill(app_draw_on(pic), 0, 0, W, H, UI_HEX(0xFFFFFF));
    ui_canvas_invalidate(canvas, 0, 0, -1, -1);
}

static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) {                       /* the window itself: the colours under the buttons */
        for (int i = 0; i < 5; i++)                      /* the chosen one is wide */
            ui_fill_round(ev->paint.gc, i == color ? 14 + i * 64 : 32 + i * 64, 44, i == color ? 52 : 16, 5, 2, colors[i]);
        return 1;
    }
    if (ev->type == UI_EV_CHANGED && ev->command.id == SIZE) { size = ev->command.value; return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    if (ev->command.id == CLEAR) { clear(); app_save_picture("drawing.png", pic); }
    if (ev->command.id >= COLOR) { color = ev->command.id - COLOR; ui_window_invalidate(win, 0, 0, -1, -1); }
    return 1;
}

int main(void)
{
    win = app_window(W, H + TOP, 0, on_event);
    for (int i = 0; i < 5; i++) ui_button(win, 10 + i * 64, 8, 60, 32, names[i], COLOR + i);
    ui_label(win, 340, 8, 36, 32, "Size", UI_VALIGN_MIDDLE);
    ui_slider(win, 380, 8, 84, 32, 1, 40, size, SIZE);
    ui_button(win, 474, 8, 76, 32, "Clear", CLEAR);
    pic = app_new_picture(W, H, UI_HEX(0xFFFFFF));
    canvas = ui_canvas(win, 0, TOP, W, H, 0, canvas_event, 0);
    FILE *f = fopen("drawing.png", "r");                 /* the picture of the last time, when there is one */
    if (f) { fclose(f); ui_image(app_draw_on(pic), 0, 0, app_picture("drawing.png")); }
    return ui_run();
}
