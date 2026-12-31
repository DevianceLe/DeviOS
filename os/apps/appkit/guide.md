# Apps for DeviOS in C

An app is a folder with `main.c` (and more `.c` and `.h` files) and `app.conf`. The only header is `app.h`: the toolkit (`ui_...`), helpers (`app_...`), the usual C functions. No GTK, SDL, X11, threads or sockets; for the internet there is `app_fetch`.
```
name=Egg Timer
comment=Counts down
icon=E
color=#149C98
```
That is `app.conf`: `name` is the window's title too, `icon` one to three letters.

Whole apps: when the wish is like one of them, read it first with `kit_lookup`: `calculator`, `notes`, `paint`, `snake` (games), `weather` (the internet).

## Rules
- `main` opens the window with `app_window`, puts the widgets on it and ends with `return ui_run();`. Everything else happens in event functions. No waiting, no loop that runs for ever: what repeats is a timer, what moves is `app_game`.
- An event function returns 1 for an event it handled and 0 for all others.
- Places are pixels: x, y, width, height from the top left. Rows are 34 high, margins 16, gaps 10. Add the sizes up before you write: all lies inside the window (what a canvas draws: inside the canvas) and nothing over another. A text needs 9 pixels a letter, a heading 14, a button its text and 30 more.
- A `ui_window *` is not a `ui_widget *`: `ui_window_...` functions take the first, `ui_widget_...` the second.
- Each button, field, list ... gets a number of yours (an enum from 1 on). It comes back as `ev->command.id`.
- A number with a name is an enum: `enum { COLS = 4, CARD_W = 80 };`, never `static const int`: C takes that for no size and no first value.
- All about one thing stands in one struct: `static struct { int value, open; } cell[ROWS][COLS];`
- Everything is `static`; a function stands before the place that uses it. No nested functions. Big arrays outside functions.
- Colours and fonts are the theme's (light on dark): paint a background only in a canvas.

## Widgets
```c
win = app_window(400, 300, 0, on_event);  /* or UI_WIN_RESIZABLE */
label = ui_label(win, 16, 16, 200, 34, "Name:", UI_VALIGN_MIDDLE);
button = ui_button(win, 16, 60, 100, 34, "Save", SAVE);
field = ui_textfield(win, 230, 16, 150, 34, "", FIELD);
box = ui_checkbox(win, 16, 104, 160, 28, "Remember", 1, BOX);  /* 1: checked */
slider = ui_slider(win, 16, 140, 200, 30, 0, 100, 50, SLIDER);  /* 0 to 100, now 50 */
static const char *const sizes[] = { "Small", "Large" };
choice = ui_dropdown(win, 230, 60, 150, 34, sizes, 2, 0, CHOICE);  /* 2 entries, the first chosen */
tabs = ui_tabs(win, 230, 104, 150, 34, sizes, 2, TABS);
bar = ui_progress(win, 230, 150, 150, 12);
list = ui_list(win, 16, 180, 364, 100, LIST);  /* rows are 28 high */
app_keep_list(list, "list.txt");  /* when it must be there tomorrow: fills it with what it had and keeps every change, ticks too */
```
A label's flags, joined with `|`: `UI_ALIGN_CENTER`, `UI_ALIGN_RIGHT`, `UI_VALIGN_MIDDLE`, `UI_TEXT_WRAP`, `UI_LABEL_HEADING` (large), `UI_LABEL_SMALL`, `UI_LABEL_DIM`. Larger still: `app_text_size(label, 48);` makes its text 48 pixels high (up to 120); a letter is then 29 wide, the label 58 high. On a canvas: `app_font(48)`.
```c
char text[100];
ui_widget_text(field, text, sizeof text);  /* reads it */
ui_widget_set_text(label, text);  /* label, button, field */
int v = ui_widget_value(slider);  /* also: checkbox 0 or 1, dropdown and tabs which entry */
ui_widget_set_value(slider, v + 1);
app_progress(bar, done, total);  /* a part and the whole, both in the same unit */
ui_widget_enable(button, 0);  /* grey; 1: usable again */
ui_widget_show(box, 0);  /* hidden; 1: shown */
ui_widget_focus(field);  /* it has the keyboard */
ui_button_set_style(button, UI_BUTTON_DEFAULT);  /* the main one: Enter presses it, in a field too */
int row = ui_list_add(list, "First", 0);  /* returns the row's number */
int rows = ui_list_count(list);
const char *t = ui_list_text(list, row);  /* a row's text */
ui_list_remove(list, row);
row = ui_list_selected(list);  /* -1: none */
ui_list_select(list, row);
ui_list_clear(list);  /* takes all out; to change a row's text, clear and fill again */
app_tick_add(list, "Milk", 0);  /* a row with a box to tick, for a to-do list; 1: ticked */
int done = app_ticked(list, 0);  /* a click on the box turns it and sends UI_EV_COMMAND */
```
With `UI_WIN_RESIZABLE` say which edges a widget keeps to: `ui_widget_set_anchor(list, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);`

## Events
```c
static int on_event(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_COMMAND:  /* a button; Enter in a field; a menu entry; a dialog's answer;
                         a double click or tick in a list: ev->command.value is the row */
        if (ev->command.id == SAVE) save();
        return 1;
    case UI_EV_CHANGED:  /* typing, slider, checkbox, dropdown, tab, a list's selection */
        if (ev->command.id == SLIDER) show_value(ev->command.value);
        return 1;
    case UI_EV_TIMER:
        if (ev->timer.id == TICK) tick();
        return 1;
    case UI_EV_KEY:  /* no widget took it */
        if (!ev->key.down) return 0;
        if (ev->key.code == KEY_LEFT) move_by(-1);  /* code: KEY_LEFT, KEY_SPACE, KEY_ENTER, KEY_A ... */
        else if (ev->key.ch == '+') move_by(1);  /* ch: the character typed, also digits and signs */
        else return 0;
        return 1;
    }
    return 0;
}
```
`ui_timer_start(win, TICK, 1000, 1);` gives a `UI_EV_TIMER` every 1000 ms (0 at the end: once), `ui_timer_stop(win, TICK);` ends it. They are not exact: measure with `app_ms()`, as the example does.

## Drawing and games
The app paints a canvas itself: only in `UI_EV_PAINT`, always the whole picture, from your own variables. After a change call `ui_canvas_invalidate(canvas, 0, 0, -1, -1)`; a PAINT follows.
```c
static int canvas_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) {
        ui_gc *g = ev->paint.gc;
        ui_fill(g, 0, 0, 300, 200, UI_HEX(0x0E2A2A));
        ui_fill_round(g, 20, 20, 60, 40, 8, UI_HEX(0x149C98));  /* corners of 8 */
        ui_frame(g, 20, 80, 60, 40, 2, UI_HEX(0xE0A030));
        app_circle(g, ball_x, ball_y, 10, UI_HEX(0xE0705A));  /* middle, radius */
        app_line(g, 100, 100, 200, 50, 3, UI_HEX(0xFFFFFF));
        app_text_in(g, 20, 20, 60, 40, "7", 28, UI_HEX(0xFFFFFF));  /* 28 high, in the middle of that box */
        ui_text(g, ui_font(UI_FONT_HEADING), 100, 150, "Hello", -1, UI_HEX(0xFFFFFF));  /* its top left */
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_DOWN) { ball_x = ev->mouse.x; ball_y = ev->mouse.y; ui_canvas_invalidate(canvas, 0, 0, -1, -1); return 1; }
    return 0;  /* also UI_EV_MOUSE_UP, UI_EV_MOUSE_MOVE; mouse.buttons & INPUT_BTN_LEFT: held */
}
```
```c
canvas = ui_canvas(win, 0, 0, 300, 200, 0, canvas_event, 0);
app_game(canvas, 60, step);  /* a game: step() runs 60 times a second, then the canvas is painted; 0 ends it */
```
In `static void step(void)`: `if (app_key(KEY_LEFT)) x -= 4;` (true while it is down). Fonts: `UI_FONT_BODY`, `UI_FONT_BOLD`, `UI_FONT_SMALL`, `UI_FONT_MONO`, `UI_FONT_HEADING`, `UI_FONT_TITLE`; `ui_text_width(ui_font(UI_FONT_BODY), "Hello", -1)` gives the pixels. The theme's colours: `ui_color_of(UI_C_TEXT)`, `UI_C_SURFACE`, `UI_C_ACCENT`, `UI_C_BORDER`. A picture: `ui_image(g, x, y, app_picture("ball.png"))`; to draw on: `app_new_picture(w, h, colour)` and `ui_fill(app_draw_on(pic), ...)`.

## Keeping things, sounds, chance
```c
int best = app_get_int("best", 0);  /* 0 at the first start */
app_set_int("best", best);  /* there at the next start; app_get_text, app_set_text too */
char all[4000];
app_load("notes.txt", all, sizeof all);  /* a whole file, "" when there is none */
app_save("notes.txt", all);  /* the whole file: at every change, not at the end */
app_tone(880, 200);  /* 880 Hz, 200 ms; more calls play one after the other; app_tone(0, 100): a pause */
app_sound("ring.wav");  /* a file of the project; or "notify", "bell", "error", "click" */
app_quiet();  /* silence */
int dice = 1 + app_random(6);  /* 1 to 6 */
```
Plain file names (`fopen` too) lie in the app's own folder; it reaches no other files. The usual C functions are there: strings, malloc, qsort, isdigit ..., files, sscanf, snprintf, printf (only the developer sees it), time localtime mktime strftime, maths (sqrt sin pow round fmod ...).

## The internet
Every app may use the network: the internet, the home network (10.x, 192.168.x) and this computer. No need to ask.
```c
static void ask(const char *city)
{
    char name[200], url[400];
    snprintf(url, sizeof url, "https://geocoding-api.open-meteo.com/v1/search?name=%s", app_url(name, sizeof name, city));
    app_fetch(win, url, GOT);  /* returns at once; later a UI_EV_COMMAND with the id GOT: then call got(ev) */
}
static void got(const struct ui_event *ev)
{
    char name[80];
    const char *json = app_fetched();  /* the text that came */
    if (ev->command.value < 0) { ui_widget_set_text(label, app_fetch_why()); return; }  /* "No connection to the internet" */
    for (int i = 0; i < app_json_count(json, "results"); i++) {
        char path[60];
        snprintf(path, sizeof path, "results[%d].name", i);
        if (app_json(json, path, name, sizeof name)) ui_list_add(list, name, 0);
    }
    double north = app_json_num(json, "results[0].latitude", 0);  /* 0: when it is not there */
    printf("%s %.2f\n", name, north);
}
```
A look tells how each answer begins, and which names there are when a path is wrong. Free, without a key: weather `api.open-meteo.com` (example `weather`), money `https://api.frankfurter.dev/v1/latest?base=EUR`, knowledge `https://en.wikipedia.org/api/rest_v1/page/summary/London`. None that wants a key or an account.

## Dialogs and menus
```c
static const char *const answers[] = { "Delete", "Cancel" };
ui_message_box(win, "Delete", "Delete this note?", UI_ICON_QUESTION, answers, 2, ASK);
ui_input_dialog(win, "Rename", "New name:", "old name", RENAME);
ui_notify("Timer", "The time is up.", UI_ICON_INFO);
static const struct ui_menu_item file_items[] = { { .label = "Save", .command = SAVE, .key_mods = MOD_CTRL, .key_code = KEY_S } };
static const struct ui_menu menus[] = { { "File", file_items, 1 } };
ui_window_set_menubar(win, menus, 1);
```
They return at once. The answer is a `UI_EV_COMMAND` with that id: `ev->command.value` is the button (0 the first, -1 closed); for a name 0, and the name is `ev->command.text`.

## Python
`main.py` in place of `main.c` is a Python 3 program with the standard library, without a window (no tkinter). It runs in a Terminal, asks with `input()`, and reaches only its own folder, where it starts (`os.getcwd()`, plain file names; not the folder of `__file__`).

## Icon and tests
`icon.txt` in the project draws the app's icon from shapes: `kit_lookup icon` tells how; `look_at_app` with the step `icon` shows it. `tests.txt` keeps tests that every build plays again: `kit_lookup tests`.

## Trying and mending
Mend every `error` and `warning`, build again. `look_at_app` tells what each step changed: `step 4 click =: label "8" is now "56"`. "Nothing changed" at a button is mostly a mistake. `restart` tells what is not as it was: try it with two or three entries. `wait 1 day`, then `restart`, is tomorrow: what counts for a day or a week is saved with its date. Chance is the same in every look: cards or numbers one look has shown are there in the next too, so try the pair, the right answer, the win. `file a.txt Hello` puts a file into the app's folder.
