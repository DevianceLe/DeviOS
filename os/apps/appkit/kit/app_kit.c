/* app_kit.c -- what the kit gives an app besides the toolkit (app.h): its window, the steady loop of a
 * game, held keys, sounds, pictures, the small things it keeps.  Compiled like app_rt.c (floating point). */
#include "app.h"
#include "ui_priv.h"
#include "input.h"
#include "sound.h"
#include "snd.h"
#include "dvsys.h"
#include "vfs.h"
#include "app_int.h"

extern const char app_kit_id[], app_kit_name[];

enum { T_GAME = 0x7E000001, T_SOUND, T_KEEP };           /* timers of the kit's own on the app's window */
static ui_window *first;

static void complain(const char *what, const char *name)      /* once for each name */
{
    static char seen[16][64];
    static int n;
    for (int i = 0; i < n; i++) if (!strncmp(seen[i], name, 63)) return;
    if (n < 16) strlcpy(seen[n++], name, 64);
    fprintf(stderr, "%s \"%s\"\n", what, name);
}

/* ------------------------------------------------------------------ files */
static int there(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st) && !S_ISDIR(st.mode); }

/* a file to read: the one the app saved, else the one that came with the project */
const char *app_kit_find(const char *name)
{
    static char p[4][400];
    static int k;
    const char *own = app_file(name), *d = dv_getenv("APPKIT_DIR");
    if (there(own) || !d || !name || name[0] == '/' || strstr(name, "..")) return own;
    char *o = p[k++ & 3];
    ksnprintf(o, sizeof p[0], "%s/%s", d, name);
    return there(o) ? o : own;
}

/* ------------------------------------------------------------------ what the app keeps: "settings.conf", KEY=VALUE */
struct kept { struct kept *next; char *key, *value; };
static struct kept *kept;
static int kept_read, kept_dirty;
static uint64_t kept_at;
#define KEPT "settings.conf"

static struct kept *keep(const char *key, const char *value)
{
    struct kept **p = &kept;
    while (*p && strcmp((*p)->key, key)) p = &(*p)->next;
    if (!value) return *p;
    if (!*p) {
        if (!(*p = calloc(1, sizeof **p))) return 0;
        (*p)->key = strdup(key);
        for (char *s = (*p)->key; s && *s; s++) if (*s == '=' || *s == '\n') *s = '_';
    }
    if (!(*p)->value || strcmp((*p)->value, value)) {
        (*p)->value = strdup(value);                     /* the text before stays: somebody may still show it */
        kept_dirty = 1;
    }
    return *p;
}

static void kept_load(void)
{
    char *t, *o;
    size_t n;
    if (kept_read) return;
    kept_read = 1;
    if (vfs_read_all(app_kit_find(KEPT), (void **)&t, &n, 4 * 1024 * 1024)) return;
    for (char *s = t; *s; ) {
        char *e = strchr(s, '\n'), *v;
        if (e) *e = 0;
        if ((v = strchr(s, '='))) {
            *v++ = 0;
            for (char *q = o = v; ; q++) {               /* \n and \\ */
                if (*q == '\\' && q[1]) { q++; *o++ = *q == 'n' ? '\n' : *q; }
                else if (!(*o++ = *q)) break;
            }
            keep(s, v);
        }
        s = e ? e + 1 : s + strlen(s);
    }
    kept_dirty = 0;
    kmfree(t);
}

static void lists_keep(void);
void app_kit_flush(void)
{
    size_t n = 1;
    char *t, *o;
    lists_keep();
    if (!kept_dirty) return;
    kept_dirty = 0;
    kept_at = dv_mono_ns();
    for (struct kept *k = kept; k; k = k->next) n += strlen(k->key) + 2 * strlen(k->value) + 2;
    if (!(o = t = malloc(n))) return;
    for (struct kept *k = kept; k; k = k->next) {
        o += ksnprintf(o, n, "%s=", k->key);
        for (const char *s = k->value; *s; s++) {
            if (*s == '\n' || *s == '\\') *o++ = '\\';
            *o++ = *s == '\n' ? 'n' : *s;
        }
        *o++ = '\n';
    }
    *o = 0;
    if (app_save(KEPT, t)) complain("app_set_...: the app's folder cannot be written", KEPT);
    free(t);
}

static void changed(void)                                /* at once; once a second when it changes all the time */
{
    if (kept_dirty && first && dv_mono_ns() - kept_at < 1000000000ull) ui_timer_start(first, T_KEEP, 1000, 0);
    else app_kit_flush();
}

const char *app_get_text(const char *key, const char *otherwise)
{
    kept_load();
    struct kept *k = key ? keep(key, 0) : 0;
    return k ? k->value : otherwise ? otherwise : "";
}
void app_set_text(const char *key, const char *value) { kept_load(); if (key) { keep(key, value ? value : ""); changed(); } }
int app_get_int(const char *key, int otherwise)
{
    const char *v = app_get_text(key, "");
    char *e;
    long n = kstrtol(v, &e, 10);
    return e == v ? otherwise : (int)n;
}
void app_set_int(const char *key, int value)
{
    char b[16];
    ksnprintf(b, sizeof b, "%d", value);
    app_set_text(key, b);
}

/* ------------------------------------------------------------------ sounds */
#define RATE SOUND_RATE
static struct snd_out so;
static int so_fd = -1, so_n, so_cap, so_told;
static int16_t *so_pcm;                                  /* tones that are still to go out, one after the other */
static uint64_t so_tail;                                 /* where the last tone ends in the stream */

static void so_close(void)
{
    if (so_fd < 0) return;
    snd_ioctl(so_fd, SNDIO_FLAGS, 0);                    /* what is written does not play on */
    for (int i = 0; i < SND_NV; i++) if (so.v[i].pcm) kmfree(so.v[i].owned);
    dv_munmap(so.ring, (size_t)SND_RING * 4);
    dv_close(so_fd);
    so_fd = -1;
}
static int so_open(void)
{
    struct snd_info in;
    if (so_fd >= 0 && snd_info(so_fd, &in) < 0) so_close();     /* the sound program was started anew */
    if (so_fd >= 0) return 1;
    so_tail = 0;
    if ((so_fd = snd_open()) < 0) return 0;
    if (snd_out_init(&so, so_fd, 1)) { dv_close(so_fd); so_fd = -1; return 0; }
    return 1;
}
static void so_pump(void)
{
    int t = snd_out_pump(&so);
    if (t >= 0 && first) ui_timer_start(first, T_SOUND, (uint32_t)KCLAMP(t, 20, 200), 0);
}

static void tones_out(void)
{
    if (!so_n) return;
    int n = so_n, k = -1;
    so_n = so_cap = 0;
    if (so_open()) k = snd_out_add(&so, so_pcm, so_pcm, (uint32_t)n, RATE, 1, 256, 0);
    else kmfree(so_pcm);
    so_pcm = 0;
    if (k >= 0) {
        struct snd_voice *v = &so.v[k];
        if (v->start < so_tail) { v->end += so_tail - v->start; v->start = so_tail; }
        so_tail = v->end;
        so_pump();
    }
}

void app_tone(int hz, int ms)
{
    static int16_t wave[256];
    ms = KCLAMP(ms, 1, 10000);
    if (app_kit_looking) {
        if (so_told++ >= 40) return;
        if (hz > 0) app_kit_say("sound tone %d Hz %d ms", hz, ms);
        else app_kit_say("sound pause %d ms", ms);
        return;
    }
    int n = RATE / 1000 * ms, soft = KMIN(n / 4, RATE / 100);
    if (so_n + n > RATE * 60) return;                    /* a minute ahead is enough */
    if (so_n + n > so_cap) {
        int16_t *p = realloc(so_pcm, (size_t)(so_n + n + RATE) * 2);
        if (!p) return;
        so_pcm = p;
        so_cap = so_n + n + RATE;
    }
    if (!wave[64]) for (int i = 0; i < 256; i++) wave[i] = (int16_t)(7600 * sin(i * M_PI / 128) + 1500 * sin(i * M_PI / 64) + 700 * sin(i * M_PI / 42.6666667));
    uint32_t at = 0, step = hz > 0 ? (uint32_t)((uint64_t)KCLAMP(hz, 20, 16000) * 0x1000000 / RATE) : 0;
    for (int i = 0; i < n; i++, at += step) {
        int up = KMIN(i, n - 1 - i);                     /* soft edges, or it clicks */
        so_pcm[so_n + i] = hz > 0 ? (int16_t)(up < soft ? wave[at >> 16 & 255] * up / soft : wave[at >> 16 & 255]) : 0;
    }
    so_n += n;
    if (first) ui_timer_start(first, T_SOUND, 10, 0);    /* the tones of one event go out together */
    else tones_out();
}

int app_sound(const char *name)
{
    static const struct { const char *n; int ev; } own[] = { { "notify", SOUND_EV_NOTIFY }, { "bell", SOUND_EV_BELL }, { "error", SOUND_EV_ERROR }, { "click", SOUND_EV_CLICK } };
    struct snd_wav w;
    void *d;
    size_t n;
    if (!name) return -1;
    for (int i = 0; i < 4; i++)
        if (!strcmp(own[i].n, name)) {
            if (app_kit_looking) { if (so_told++ < 40) app_kit_say("sound %s", name); }
            else sound_play_event(own[i].ev);
            return 0;
        }
    if (vfs_read_all(app_kit_find(name), &d, &n, 32 * 1024 * 1024)) { complain("app_sound: there is no file", name); return -1; }
    int e = snd_wav_parse(d, n, &w);
    int16_t *pcm = e || app_kit_looking ? 0 : snd_wav_pcm16(&w);
    if (e) complain("app_sound: this is not a WAV file with 8 or 16 bits", name);
    else if (app_kit_looking) { if (so_told++ < 40) app_kit_say("sound file %s %d ms", name, (int)((uint64_t)w.frames * 1000 / w.rate)); }
    kmfree(d);
    if (e) return -1;
    if (pcm) {
        if (!so_open()) kmfree(pcm);
        else if (snd_out_add(&so, pcm, pcm, w.frames, w.rate, w.channels, 256, 0) >= 0) so_pump();
    }
    return 0;
}

void app_quiet(void)
{
    if (app_kit_looking) { if (so_told++ < 40) app_kit_say("sound off"); return; }
    kmfree(so_pcm);
    so_pcm = 0;
    so_n = so_cap = 0;
    so_close();
}

/* ------------------------------------------------------------------ a game */
static struct { ui_widget *canvas; ui_window *win; void (*step)(void); int fps; uint64_t t0, done; } game;

int app_key_(int key, const char *as)
{
    if (as && as[0] == '\'') {                           /* app_key('a') */
        int c = k_tolower(key);
        key = c >= 'a' && c <= 'z' ? KEY_A + c - 'a' : c >= '1' && c <= '9' ? KEY_1 + c - '1' : c == '0' ? KEY_0 : c == ' ' ? KEY_SPACE : c == '\n' ? KEY_ENTER : 0;
    }
    return key > 0 && key < KEY_MAX && (app_kit_down[key] || app_kit_hit[key]);
}

void app_game(ui_widget *canvas, int fps, void (*step)(void))
{
    if (game.win) ui_timer_stop(game.win, T_GAME);
    if (game.canvas) ui_canvas_invalidate(game.canvas, 0, 0, -1, -1);
    memset(&game, 0, sizeof game);
    if (!canvas || fps <= 0 || !step) return;
    game.canvas = canvas;
    game.win = wm_handle(canvas->win);
    game.step = step;
    game.fps = KMIN(fps, 60);
    game.t0 = app_ms();
    canvas->flags |= UI_CANVAS_FOCUSABLE;
    ui_widget_focus(canvas);
    memset(app_kit_hit, 0, KEY_MAX);
    ui_canvas_invalidate(canvas, 0, 0, -1, -1);
    ui_timer_start(game.win, T_GAME, 1000u / (unsigned)game.fps, 1);
}

static void game_tick(void)
{
    uint64_t due = (app_ms() - game.t0) * (uint64_t)game.fps / 1000;
    if (due > game.done + 4) game.done = due - 4;        /* after a pause it does not race to catch up */
    while (game.step && game.done < due) {
        void (*step)(void) = game.step;
        game.done++;
        step();
        memset(app_kit_hit, 0, KEY_MAX);
    }
    if (game.canvas) ui_canvas_invalidate(game.canvas, 0, 0, -1, -1);
}

/* ------------------------------------------------------------------ a list with boxes to tick */
static int box_icon(int on)
{
    static const int size[4] = { 16, 24, 32, 48 };
    struct image *p[4];
    if (app_kit_boxes[on]) return app_kit_boxes[on];
    for (int i = 0; i < 4; i++) {
        int n = size[i], w = n / 8;
        ui_gc *g = app_draw_on(p[i] = app_new_picture(n, n, 0));
        if (on) {                                        /* light with a dark tick: it shows on the row's own colours too */
            ui_fill_round(g, 0, 0, n, n, n / 4, ui_color_of(UI_C_TEXT));
            app_line(g, n * 4 / 16, n * 8 / 16, n * 7 / 16, n * 11 / 16, w, ui_color_of(UI_C_SURFACE));
            app_line(g, n * 7 / 16, n * 11 / 16, n * 12 / 16, n * 5 / 16, w, ui_color_of(UI_C_SURFACE));
        } else ui_frame_round(g, 0, 0, n, n, n / 4, KMAX(n / 16, 1), ui_color_of(UI_C_TEXT_DIM));
    }
    app_kit_boxes[on] = ui_icon_add((const struct image *const *)p, 4);
    for (int i = 0; i < 4; i++) { free(p[i]->px); free(p[i]); }
    return app_kit_boxes[on];
}
int ui_list_count(ui_widget *l) { return l && l->type == WT_LIST ? l->nrows : 0; }
const char *ui_list_text(ui_widget *l, int row) { return row >= 0 && row < ui_list_count(l) ? l->rows[row].text : ""; }
void ui_list_remove(ui_widget *l, int row)
{
    if (row < 0 || row >= ui_list_count(l)) return;
    kmfree(l->rows[row].text);
    l->nrows--;
    for (int i = row; i < l->nrows; i++) l->rows[i] = l->rows[i + 1];
    if (l->value >= row) l->value = l->value == row ? -1 : l->value - 1;
    int most = l->nrows - (l->h - 4) / 28;
    if (l->top > most) l->top = most > 0 ? most : 0;
    l->hot = -1;
    l->logged = 0;
    ui_widget_invalidate(l);
}
int app_tick_add(ui_widget *list, const char *text, int ticked) { return ui_list_add(list, text, box_icon(ticked != 0)); }
int app_ticked(ui_widget *list, int row) { return app_kit_box(list, row) == 2; }

/* A list that is kept: a line for each row, "[x] " or "[ ] " before it when it has a box.  After every event it is looked
 * at whether the rows are other ones than in the file. */
static struct { ui_window *win; ui_widget *list; char name[80]; uint64_t sum; } lists[16];
static int nlists;

static uint64_t rows_sum(ui_widget *l)
{
    uint64_t h = 14695981039346656037ull;
    for (int i = 0; i < l->nrows; i++) {
        h = (h ^ (uint64_t)(app_kit_box(l, i) + 1)) * 1099511628211ull;
        for (const char *s = l->rows[i].text; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
    }
    return h;
}
static void lists_keep(void)
{
    for (int i = 0; i < nlists; i++) {
        struct ui_window *w = wm_win(lists[i].win);
        ui_widget *l = w ? w->widgets : 0;
        size_t n = 1;
        uint64_t h;
        char *t, *o;
        while (l && l != lists[i].list) l = l->next;     /* the app may have taken it away */
        if (!l || (h = rows_sum(l)) == lists[i].sum) continue;
        for (int r = 0; r < l->nrows; r++) n += strlen(l->rows[r].text) + 5;
        if (!(o = t = malloc(n))) continue;
        for (int r = 0; r < l->nrows; r++) {
            int box = app_kit_box(l, r);
            if (box) { memcpy(o, box == 2 ? "[x] " : "[ ] ", 4); o += 4; }
            for (const char *s = l->rows[r].text; *s; s++) *o++ = *s == '\n' ? ' ' : *s;
            *o++ = '\n';
        }
        *o = 0;
        if (app_save(lists[i].name, t)) complain("app_keep_list: the app's folder cannot be written", lists[i].name);
        lists[i].sum = h;
        free(t);
    }
}
int app_keep_list(ui_widget *list, const char *name)
{
    char *t;
    size_t n;
    int k = 0;
    if (!list || list->type != WT_LIST) { fprintf(stderr, "app_keep_list: this is not a list\n"); return 0; }
    while (k < nlists && lists[k].list != list) k++;
    if (k == (int)KARRAY_SIZE(lists)) return 0;
    if (k == nlists) nlists++;
    lists[k].list = list;
    lists[k].win = wm_handle(list->win);
    strlcpy(lists[k].name, name && *name ? name : "list.txt", sizeof lists[k].name);
    if (!vfs_read_all(app_kit_find(lists[k].name), (void **)&t, &n, 4 * 1024 * 1024)) {
        for (char *s = t, *e; *s; s = e) {
            if ((e = strchr(s, '\n'))) *e++ = 0;
            else e = s + strlen(s);
            int box = s[0] == '[' && (s[1] == 'x' || s[1] == ' ') && s[2] == ']' && s[3] == ' ';
            if (box) app_tick_add(list, s + 4, s[1] == 'x');
            else if (*s) ui_list_add(list, s, 0);
        }
        kmfree(t);
    }
    lists[k].sum = rows_sum(list);
    return list->nrows;
}

/* ------------------------------------------------------------------ the window */
static int on_kit(const struct ui_event *ev);

/* Enter in a field, and the app does not take it as the field's command: it gets the key; else its main button is pressed */
static int on_enter(const struct ui_event *ev, ui_handler fn)
{
    struct ui_window *w = wm_win(ev->win);
    ui_widget *b;
    struct ui_event k = { .type = UI_EV_KEY, .win = ev->win }, c = { .type = UI_EV_COMMAND, .win = ev->win };
    k.widget = ev->widget;
    k.key.down = 1;
    k.key.code = KEY_ENTER;
    k.key.ch = '\n';
    if (!w || fn(&k)) return 1;                          /* the app has closed the window: nothing is left to do */
    w = wm_win(ev->win);
    b = w ? w->def_button : 0;
    if (!b || !b->enabled || !b->visible) return 0;
    c.widget = b;
    c.command.id = b->command;
    c.command.text = b->text;
    return on_kit(&c);
}

/* A letter nobody takes, neither a widget nor the app: it goes into the window's field when there is just one, so somebody who
 * clicked a button or a tab goes on typing.  With several it goes into the first one, as long as none has had the keyboard yet:
 * somebody who has just started the app types at once. */
static int typed;
static int on_letter(const struct ui_event *ev)
{
    struct ui_window *w = wm_win(ev->win);
    ui_widget *f = 0;
    int n = 0;
    if (!w || (game.canvas && ev->win == game.win)) return 0;
    for (ui_widget *wd = w->widgets; wd; wd = wd->next) {
        if (wd->type != WT_TEXTFIELD || !wd->visible || !wd->enabled || wd->flags & UI_TF_READONLY) continue;
        if (!n++) f = wd;
    }
    if (!f || w->focus == f || (n > 1 && typed)) return 0;
    ui_widget_focus(f);
    app_kit_number(f);
    return ui_widget_key(f, ev);
}

static int on_kit(const struct ui_event *ev)
{
    ui_handler fn = (ui_handler)ui_window_user(ev->win);
    if (ev->type == UI_EV_COMMAND && ev->widget && ev->widget->type == WT_LIST) {     /* a double click, Enter, a click on a box */
        int box = app_kit_box(ev->widget, ev->command.value);
        app_kit_lists++;
        if (box) { ev->widget->rows[ev->command.value].icon = box_icon(box == 1); ui_widget_invalidate(ev->widget); }
    }
    if (ev->type == UI_EV_KEY && ev->key.down && ev->key.code == KEY_SPACE) {
        struct ui_window *w = wm_win(ev->win);
        ui_widget *l = w ? w->focus : 0;
        if (l && app_kit_box(l, l->value)) {
            struct ui_event c = { .type = UI_EV_COMMAND, .win = ev->win };
            c.widget = l;
            c.command.id = l->command;
            c.command.value = l->value;
            c.command.text = l->rows[l->value].text;
            return on_kit(&c);
        }
    }
    if (ev->type == UI_EV_TIMER) {
        if (ev->timer.id == T_GAME) { game_tick(); return 1; }
        if (ev->timer.id == T_KEEP) { app_kit_flush(); return 1; }
        if (ev->timer.id == T_SOUND) { tones_out(); if (so_fd >= 0) so_pump(); return 1; }
    }
    ui_widget *b = ev->type == UI_EV_COMMAND && ev->widget && ev->widget->type == WT_BUTTON ? ev->widget : 0;
    struct ui_window *w = b ? b->win : 0;
    int enter = ev->type == UI_EV_COMMAND && ev->widget && ev->widget->type == WT_TEXTFIELD;
    int r = fn ? fn(ev) : 0;                             /* it may have closed the window: ev->widget is not looked at after it */
    if (!r && fn && enter) r = on_enter(ev, fn);
    if (!r && ev->type == UI_EV_KEY && ev->key.down && ev->key.ch > ' ' && ev->key.ch != 127 && !(ev->key.mods & (MOD_CTRL | MOD_LALT))) r = on_letter(ev);
    struct ui_window *now = wm_win(ev->win);
    if (now && now->focus && now->focus->type == WT_TEXTFIELD) typed = 1;
    lists_keep();
    if (ev->type == UI_EV_DESTROY) {
        for (int i = nlists; i-- > 0; ) if (lists[i].win == ev->win) lists[i] = lists[--nlists];
        if (ev->win == game.win) memset(&game, 0, sizeof game);
        if (ev->win == first) { first = 0; tones_out(); app_kit_flush(); }
    }
    /* A button clicked with the mouse does not keep the keyboard: else Enter and Space would press it again, in a game
     * and in a calculator where somebody clicks 4 and then types Enter. */
    if (b && ui_window_alive(ev->win) && w->focus == b) {
        if (game.canvas && ev->win == game.win) ui_widget_focus(game.canvas);
        else if (!app_kit_down[KEY_ENTER] && !app_kit_down[KEY_KPENTER] && !app_kit_down[KEY_SPACE]) { w->focus = 0; ui_widget_blur(b); }
    }
    return r;
}

ui_window *app_window(int w, int h, uint32_t flags, ui_handler on_event)
{
    static int up;
    struct ui_window_desc d;
    if (!up && ui_init(dv_argc, dv_argv, app_kit_id)) {
        fprintf(stderr, "no desktop to open a window on\n");
        exit(1);
    }
    up = 1;
    memset(&d, 0, sizeof d);
    d.title = app_kit_name;
    d.x = d.y = UI_POS_CENTER;
    d.w = w;
    d.h = h;
    d.min_w = w < 240 ? w : 240;
    d.min_h = h < 160 ? h : 160;
    d.flags = flags;
    d.icon = UI_ICON_PROGRAM;
    d.on_event = on_kit;
    d.user = (void *)on_event;
    ui_window *r = ui_window_open(&d);
    if (!r) {
        fprintf(stderr, "the window did not open\n");
        exit(1);
    }
    if (!first) first = r;
    return r;
}

/* ------------------------------------------------------------------ the progress bar, pictures, shapes */
void app_progress(ui_widget *bar, double part, double whole)
{
    double v = whole > 0 ? part * 1000 / whole : 0;
    ui_progress_set(bar, v > 0 ? v < 1000 ? (int)(v + 0.5) : 1000 : 0);
}

struct image *app_new_picture(int w, int h, ui_color c)
{
    struct image *p = calloc(1, sizeof *p);
    w = KCLAMP(w, 1, 8192);
    h = KCLAMP(h, 1, 8192);
    if (p) p->px = malloc((size_t)w * (size_t)h * 4);
    if (!p || !p->px) { fprintf(stderr, "app_new_picture: there is no memory for %d x %d\n", w, h); exit(1); }
    p->w = p->stride = w;
    p->h = h;
    p->has_alpha = (c >> 24) != 255;
    for (int i = 0; i < w * h; i++) p->px[i] = c;
    return p;
}

struct image *app_picture(const char *name)
{
    static struct { char name[64]; struct image *p; } pics[128];
    static int n;
    if (!name) name = "";
    for (int i = 0; i < n; i++) if (!strncmp(pics[i].name, name, 63)) return pics[i].p;
    struct image *p = calloc(1, sizeof *p);
    if (!p || image_load(app_kit_find(name), p)) {       /* something to see in its place */
        complain("app_picture: there is no picture", name);
        free(p);
        p = app_new_picture(32, 32, UI_HEX(0xE0F2F1));
        for (int i = 0; i < 32 * 32; i++) if ((i / 32 / 8 + i % 32 / 8) & 1) p->px[i] = UI_HEX(0x149C98);
    }
    if (n < 128) { strlcpy(pics[n].name, name, 64); pics[n++].p = p; }
    return p;
}

ui_gc *app_draw_on(struct image *p)
{
    static ui_gc g[4];
    static int k;
    ui_gc *o = &g[k++ & 3];
    gfx_gc_init(o, p->px, p->stride, p->w, p->h, p->has_alpha);
    return o;
}

int app_save_picture(const char *name, const struct image *p)
{
    size_t n;
    char tmp[420];
    const char *to = app_file(name);
    uint8_t *d = p && p->px ? app_kit_png(p->px, p->stride, p->w, p->h, p->has_alpha, &n) : 0;
    if (!d) return -ENOMEM;
    ksnprintf(tmp, sizeof tmp, "%s.new", to);
    int e = vfs_write_all(tmp, d, n);
    if (!e) e = dv_rename(tmp, to);
    kmfree(d);
    return e;
}

void app_text_size(ui_widget *label, int px)
{
    if (!label) return;
    if (label->type != WT_LABEL) { fprintf(stderr, "app_text_size: only a label can have another size of text\n"); return; }
    label->flags = (label->flags & ~0xFC00u) | (uint32_t)app_kit_size(px) << 10;
    ui_widget_invalidate(label);
}

void app_text_in(ui_gc *g, int x, int y, int w, int h, const char *text, int px, ui_color c)
{
    const struct font *f = app_font(px);
    if (text) ui_text(g, f, x + (w - ui_text_width(f, text, -1)) / 2, y + (h - ui_font_height(f)) / 2, text, -1, c);
}

void app_circle(ui_gc *g, int cx, int cy, int radius, ui_color c) { if (radius > 0) gfx_circle(g, cx * 2, cy * 2, radius * 2, c); }

/* each point nearer than width/2 to the line; the edge by the part of the pixel it covers */
void app_line(ui_gc *g, int x0, int y0, int x1, int y1, int width, ui_color c)
{
    double r = (width < 1 ? 1 : width) / 2.0, dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
    int m = (int)r + 2, a = (int)(c >> 24);
    struct ui_rect b = { KMIN(x0, x1) - m, KMIN(y0, y1) - m, abs(x1 - x0) + 2 * m, abs(y1 - y0) + 2 * m }, k = { b.x + g->ox, b.y + g->oy, b.w, b.h };
    if (!ui_rect_isect(&k, &k, &g->clip)) return;
    for (int y = k.y - g->oy; y < k.y - g->oy + k.h; y++) {
        int run = 0, x = k.x - g->ox, end = x + k.w;
        for (; x <= end; x++) {
            int cov = 0;
            if (x < end) {
                double t = l2 > 0 ? ((x - x0) * dx + (y - y0) * dy) / l2 : 0;
                t = t < 0 ? 0 : t > 1 ? 1 : t;
                double ex = x - x0 - t * dx, ey = y - y0 - t * dy, d = r + 0.5 - sqrt(ex * ex + ey * ey);
                cov = d >= 1 ? 256 : d > 0 ? (int)(d * 256) : 0;
            }
            if (cov == 256) { run++; continue; }
            if (run) { ui_fill(g, x - run, y, run, 1, c); run = 0; }
            if (cov) ui_fill(g, x, y, 1, 1, (c & 0xFFFFFF) | (uint32_t)(a * cov >> 8) << 24);
        }
    }
}
