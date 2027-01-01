/* chat_view.c -- DeviBuilder's talk (chat.h), in two looks, both drawn with the toolkit's own drawing (lib/ui/ui_gfx.c) and
 * their colours made from the owner's accent (kernel/ui_palette.h).  The controls are drawn and hit-tested in one place: view_draw() draws and
 * notes what is where (hits[]), the mouse looks it up.
 *
 * WINDOW, the default: the toolkit's proportional font, monospace only for code, diffs and output; light or dark as Settings says; the talk in a
 * reading width (view_col_x, view_col_w) between the program's sidebars (view_left, view_right: it draws them in P.side, at x < 0 and x >= win_w).
 *   the owner's question   a rounded bubble at the right
 *   the answer             Markdown as models write it, laid out into runs of text (one font, one line), which carry the place in the source,
 *                          so text can be selected and copied
 *   a call                 a card: an icon, its title, how it went (running, done, failed); a click opens it, a diff stands in a panel with + and -
 *   at the bottom          the composer: a rounded input, the attach buttons, the agent and the model, Send or Stop; under it what goes on
 * TERMINAL: one monospace font on a grid of cells, dark; the question a block with a bar, a call one line ("-> Read main.c"), the input with the
 *   agent's badge.  chat_gui.c has the Window look's icons and panels.
 * Keys: Enter sends, Shift+Enter a new line, Tab switches Build and Plan, Esc twice stops the answer, Esc in an empty input puts the window away. */
#include "chat.h"
#include "ui_palette.h"

#define PAD     VIEW_PAD
#define HEAD_H  0
#define BTN_H   (view_ch + 4)
#define GAP     (view_ch / 2 + 4)
#define IN_MAXL 7                       /* the input grows to this many lines */
#define SBW     10
#define CW      view_cw
#define CH      view_ch

enum { K_TEXT, K_DIM, K_HEAD, K_CODE, K_BOX, K_RULE, K_DOT, K_BAR };

int win_w = 620, win_h = 720, view_top = HEAD_H;
int view_dirty = 1;
struct sb in;
int in_car, in_sel, win_focus_on;

ui_gc view_gc;
#define G view_gc
static struct { struct ui_rect r; int id, arg; } hits[512];             /* the Window look has many: the sidebars, the cards, the composer */
int hot_id, hot_arg;
static int nhits, down_id, down_arg;
static int doc_h, scroll, stick = 1, area_y, area_h;        /* the messages: scroll is the top's distance */
static int sel_msg = -1, sel_a, sel_b, drag;                /* text selected in a message; drag: B_* held */
static int bar_grab;
static const struct sb *over_text;                          /* view_over() */
static const struct image *over_pic;
static char over_title[120];
static struct msg over_m;
#define OVER (over_text || over_pic)
static char note[200];                                      /* view_say() */
static int copied = -1;
static uint64_t copied_t;

/* ------------------------------------------------------------ the look: which one, fonts, colours, the spinner */
int view_look = LOOK_WINDOW, view_panel = 1, view_left, view_right, view_col_x = VIEW_PAD, view_col_w = 600, view_mx = -1, view_my = -1;
#define WIN (view_look == LOOK_WINDOW)

static void look_path(char *o, int cap) { ksnprintf(o, (size_t)cap, "%s/look.conf", P.dir); }
int view_look_read(void)                       /* look=window|terminal, panel=0|1: Settings > DeviBuilder writes it too */
{
    char p[160], *d = 0;
    size_t n = 0;
    int look = LOOK_WINDOW, panel = 1;
    look_path(p, sizeof p);
    if (!vfs_read_all(p, (void **)&d, &n, 4096) && d) {
        for (char *l = d; l && l < d + n; ) {
            char *e = memchr(l, '\n', (size_t)(d + n - l));
            int len = (int)((e ? e : d + n) - l);
            if (len >= 13 && !strncmp(l, "look=terminal", 13)) look = LOOK_TERMINAL;
            if (len >= 7 && !strncmp(l, "panel=0", 7)) panel = 0;
            l = e ? e + 1 : 0;
        }
        kmfree(d);
    }
    if (look == view_look && panel == view_panel) return 0;
    view_look = look;
    view_panel = panel;
    view_dirty = 1;
    return 1;
}
static void look_save(void)
{
    char p[160], t[64];
    int n = ksnprintf(t, sizeof t, "look=%s\npanel=%d\n", WIN ? "window" : "terminal", view_panel);
    look_path(p, sizeof p);
    if (vfs_write_all(p, t, (size_t)n)) klog(KLOG_WARN, "%s: the look could not be saved", P.tag);
}
void view_look_set(int look)
{
    if (look != LOOK_WINDOW && look != LOOK_TERMINAL) look = !view_look;
    view_look = look;
    look_save();
    klog(KLOG_INFO, "%s: the look is %s", P.tag, WIN ? "Window" : "Terminal");
    view_dirty = 1;
}
static void panel_toggle(void) { view_panel = !view_panel; look_save(); view_dirty = 1; }

int view_cw = 9, view_ch = 22, view_bh = 22;
const struct font *view_font(int role)
{
    if (WIN) return ui_font(role);
    return ui_font(role == UI_FONT_BOLD || role == UI_FONT_HEADING || role == UI_FONT_TITLE || role == UI_FONT_MONO_BOLD ? UI_FONT_MONO_BOLD : UI_FONT_MONO);
}
static const struct font *fo(int role) { return view_font(role); }

/* The toolkit's roles made again from the accent whenever the theme changed under us: the Terminal look always on the dark side, the Window
 * look on the side Settings chose */
extern ui_color ui_pal[UI_C_COUNT], ui_tints[UI_T_COUNT];
static ui_color vc[VC_COUNT], pal_text;
static uint32_t pal_accent;
static int pal_look = -1, pal_dark = -1;
static uint32_t mix(uint32_t a, uint32_t b, int k) { return ui_pal_mix(a, b, k); }
static void palette(void)
{
    struct ui_theme t;
    uint32_t p[UI_C_COUNT], k[UI_T_COUNT];
    ui_theme_get(&t);
    int dark = WIN ? t.dark : 1;
    if (pal_text && ui_pal[UI_C_TEXT] == pal_text && pal_accent == (t.accent & 0xFFFFFF) && pal_look == view_look && pal_dark == dark) return;
    pal_accent = t.accent & 0xFFFFFF;
    pal_look = view_look;
    pal_dark = dark;
    ui_palette_make(dark, pal_accent, p, k);
    for (int i = 0; i < UI_C_COUNT; i++) ui_pal[i] = UI_HEX(p[i]);
    for (int i = 0; i < UI_T_COUNT; i++) ui_tints[i] = UI_HEX(k[i]);
    ui_pal[UI_C_SELECTION] = p[UI_C_SELECTION];
    pal_text = ui_pal[UI_C_TEXT];
    if (WIN) {                                                       /* the talk the brightest (light) or the deepest-but-one (dark), the sidebars beside it */
        vc[VC_BG] = UI_HEX(dark ? p[UI_C_WINDOW] : p[UI_C_SURFACE]);
        vc[VC_PANEL] = UI_HEX(dark ? mix(k[UI_T_DEEP], p[UI_C_WINDOW], 110) : p[UI_C_WINDOW]);
        vc[VC_ELEM] = UI_HEX(dark ? p[UI_C_SURFACE] : mix(p[UI_C_WINDOW], p[UI_C_SURFACE], 128));
        vc[VC_BORDER] = UI_HEX(dark ? p[UI_C_BORDER] : mix(p[UI_C_BORDER], p[UI_C_SURFACE], 150));
        vc[VC_HOVER] = UI_HEX(dark ? p[UI_C_RAISED] : p[UI_C_RAISED]);
        vc[VC_YOU] = UI_HEX(mix(p[UI_C_SURFACE], p[UI_C_ACCENT], dark ? 64 : 40));
    } else {
        vc[VC_BG] = UI_HEX(ui_pal_mix(k[UI_T_DEEP], p[UI_C_WINDOW], 64));
        vc[VC_PANEL] = UI_HEX(p[UI_C_WINDOW]);
        vc[VC_ELEM] = UI_HEX(p[UI_C_SURFACE]);
        vc[VC_BORDER] = UI_HEX(p[UI_C_BORDER]);
        vc[VC_HOVER] = UI_HEX(p[UI_C_BORDER]);
        vc[VC_YOU] = UI_HEX(p[UI_C_SURFACE]);
    }
    vc[VC_TEXT] = UI_HEX(p[UI_C_TEXT]);
    vc[VC_MUTED] = UI_HEX(p[UI_C_TEXT_DIM]);
    vc[VC_DIM] = UI_HEX(WIN ? mix(p[UI_C_TEXT_DIM], p[UI_C_TEXT_DISABLED], 140) : p[UI_C_TEXT_DISABLED]);
    vc[VC_ACCENT] = UI_HEX(p[UI_C_LINK]);
    vc[VC_PLAN] = UI_HEX(ui_pal_turn(p[UI_C_LINK], 384, 256));      /* a quarter turn from the accent: violet beside teal */
    vc[VC_OK] = UI_HEX(p[UI_C_SUCCESS]);
    vc[VC_BAD] = UI_HEX(p[UI_C_ERROR]);
    vc[VC_WARN] = UI_HEX(ui_pal_turn(p[UI_C_ERROR], 200, 256));     /* amber */
    vc[VC_FILL] = UI_HEX(WIN ? p[UI_C_ACCENT] : p[UI_C_LINK]);
    vc[VC_ONFILL] = UI_HEX(WIN ? p[UI_C_ACCENT_TEXT] : (uint32_t)vc[VC_BG]);
}
ui_color view_col(int c) { return c >= 0 && c < VC_COUNT ? vc[c] : vc[VC_TEXT]; }
ui_color view_agent_col(void) { return vc[talk_agent ? VC_PLAN : VC_ACCENT]; }
static ui_color dim(void) { return vc[VC_MUTED]; }

static const char *const spin[] = { "\xE2\x96\x98", "\xE2\x96\x9D", "\xE2\x96\x97", "\xE2\x96\x96" };        /* a quarter block going round */
int view_spin(void) { return (int)(clock_ms() / 120 % 4); }
const char *view_spinner(void) { return spin[view_spin()]; }
void view_spinner_at(int x, int y, int size, ui_color c)
{
    if (WIN) gui_spinner(&view_gc, x, y + (view_ch - size) / 2, size, c, (int)(clock_ms() / 100 % 8));
    else ui_text(&view_gc, fo(UI_FONT_BODY), x, y, view_spinner(), -1, c);
}

static void cells(void)
{
    const struct font *f = fo(UI_FONT_BODY);
    if (WIN) {                                                       /* a spacing unit, and lines with air between them */
        view_cw = KMAX(ui_text_width(f, "0", 1), 6);
        view_ch = KMAX(ui_font_height(f), 12) + 6;
        view_bh = view_ch + 8;
        return;
    }
    view_cw = KMAX(ui_text_width(f, "M", 1), 6);
    view_ch = KMAX(ui_font_height(f), 12);
    view_bh = view_ch;
}

void view_hit(int x, int y, int w, int h, int id, int arg)
{
    if (nhits == (int)KARRAY_SIZE(hits)) return;
    hits[nhits].r = (struct ui_rect){ x, y, w, h };
    hits[nhits].id = id;
    hits[nhits++].arg = arg;
}

/* ------------------------------------------------------------ the layout of a message */
struct lay { struct msg *m; int w, x, x0, y, lh, line, brk, brk_x; };

static struct run *run_add(struct msg *m)
{
    if (m->nruns == m->cruns) {
        int c = m->cruns ? m->cruns * 2 : 16;
        struct run *r = krealloc(m->runs, sizeof *r * (size_t)c);
        if (!r) return 0;
        m->runs = r;
        m->cruns = c;
    }
    struct run *r = &m->runs[m->nruns++];
    memset(r, 0, sizeof *r);
    return r;
}

static void newline(struct lay *L)
{
    L->y += L->lh;
    L->x = L->x0;
    L->line = L->brk = L->m->nruns;
    L->brk_x = L->x0;
}

/* one word and the spaces behind it */
static void piece(struct lay *L, int off, int word, int all, int font, int kind)
{
    const char *t = L->m->t.p;
    const struct font *f = fo(font), *b = fo(L->lh >= ui_font_height(fo(UI_FONT_HEADING)) ? UI_FONT_HEADING : UI_FONT_BODY);
    int w = ui_text_width(f, t + off, word);
    if (L->x + w > L->w && L->x > L->x0) {
        if (L->brk > L->line && L->brk_x > L->x0) {          /* what hangs on this word goes along */
            int dx = L->brk_x - L->x0, k = L->brk;
            for (int i = k; i < L->m->nruns; i++) { L->m->runs[i].x -= dx; L->m->runs[i].y += L->lh; }
            L->y += L->lh;
            L->x -= dx;
            L->line = k;
            L->brk_x = L->x0;
        } else if (L->brk == L->m->nruns) newline(L);
    }
    while (word > 0) {
        int n = word;
        if (L->x + w > L->w) {                               /* longer than a line */
            n = ui_text_fit(f, t + off, word, L->w - L->x);
            if (n <= 0 && L->x > L->x0) { newline(L); continue; }
            if (n <= 0) { uint32_t cp; n = utf8_decode(t + off, (size_t)word, &cp); if (n < 1) n = 1; }
        }
        int more = n == word ? all - word : 0;
        struct run *r = run_add(L->m);
        if (!r) return;
        r->x = L->x;
        r->y = L->y + KMAX((L->lh - ui_font_height(b)) / 2, 0) + ui_font_ascent(b) - ui_font_ascent(f);  /* on one line, also the taller mono font; the Window look's air above and below */
        r->off = off;
        r->n = n + more;
        r->font = (uint8_t)font;
        r->kind = (uint8_t)kind;
        r->w = ui_text_width(f, t + off, n + more);
        r->h = ui_font_height(f);
        L->x += r->w;
        off += n;
        word -= n;
        if (more) { L->brk = L->m->nruns; L->brk_x = L->x; break; }
        if (word) { newline(L); w = ui_text_width(f, t + off, word); all -= n; }
    }
}

static int find(const char *t, int i, int e, const char *mark)
{
    int n = (int)strlen(mark);
    for (; i + n <= e; i++) if (!memcmp(t + i, mark, (size_t)n)) return i;
    return -1;
}

/* the words of t[i, e) with **bold**, *italic* and `code` */
static void words(struct lay *L, int i, int e, int font, int kind, int marks)
{
    const char *t = L->m->t.p;
    int bold = 0, code = 0, ital = 0;
    while (i < e) {
        if (marks && !code && i + 1 < e && ((t[i] == '*' && t[i + 1] == '*') || (t[i] == '_' && t[i + 1] == '_' && (bold || !i || !k_isalnum((uint8_t)t[i - 1]))))) {
            char mk[3] = { t[i], t[i], 0 };
            if (bold || (i + 2 < e && t[i + 2] != ' ' && find(t, i + 2, e, mk) > 0)) { bold = !bold; i += 2; continue; }
        } else if (marks && !code && t[i] == '*') {
            if (ital || (i + 1 < e && t[i + 1] != ' ' && find(t, i + 1, e, "*") > 0)) { ital = !ital; i++; continue; }
        } else if (marks && t[i] == '`') {
            if (code || find(t, i + 1, e, "`") > 0) { code = !code; i++; continue; }
        } else if (marks && !code && t[i] == '\\' && i + 1 < e && strchr("*_`#[]\\", t[i + 1])) i++;
        int w = i + 1, a;
        while (w < e && t[w] != ' ' && t[w] != '\t' && !(marks && (t[w] == '`' || (!code && (t[w] == '*' || t[w] == '\\' ||
               (t[w] == '_' && w + 1 < e && t[w + 1] == '_')))))) w++;
        if (t[i] == ' ' || t[i] == '\t') { w = i; }
        for (a = w; a < e && (t[a] == ' ' || t[a] == '\t'); a++) { }
        if (w == i && L->x == L->x0) { i = a; continue; }
        if (w == i) {                                        /* spaces after a mark: they belong to nobody's word */
            L->x += ui_text_width(fo(font), " ", 1);
            L->brk = L->m->nruns;
            L->brk_x = L->x;
            i = a;
            continue;
        }
        piece(L, i, w - i, a - i, code ? UI_FONT_MONO : bold && font == UI_FONT_BODY ? UI_FONT_BOLD : font, code ? K_CODE : kind);
        i = a;
    }
}

/* a line of code: as it stands, cut at the edge into more lines, which begin below its first letter */
static void code_line(struct lay *L, int i, int e, int pad)
{
    const struct font *f = fo(UI_FONT_MONO);
    int h = ui_font_height(f), in = 0, k = 0;
    while (i + k < e && L->m->t.p[i + k] == ' ') k++;
    if (i + k < e) in = KMIN(ui_text_width(f, L->m->t.p + i, k), (L->w - L->x0) / 3);
    for (int at = 0; ; at = in) {
        int n = ui_text_fit(f, L->m->t.p + i, e - i, L->w - L->x0 - 2 * pad - at);
        if (n <= 0 && i < e) n = 1;
        struct run *r = run_add(L->m);
        if (!r) return;
        *r = (struct run){ L->x0 + pad + at, L->y, ui_text_width(f, L->m->t.p + i, n), h, i, n, UI_FONT_MONO, K_TEXT };
        L->y += h;
        i += n;
        if (i >= e) return;
    }
}

static void deco(struct lay *L, int at, int kind, int x, int y, int w, int h)
{
    struct run *r = run_add(L->m);                           /* drawn first: the text goes over it */
    if (!r) return;
    memmove(L->m->runs + at + 1, L->m->runs + at, sizeof *r * (size_t)(L->m->nruns - 1 - at));
    L->m->runs[at] = (struct run){ x, y, w, h, 0, 0, 0, (uint8_t)kind };
    L->line++;
    L->brk++;
}

/* A table: the lines from i on that begin with |, each cell a small text of its own in its column, the first row bold.  Returns where
 * it ends.  What is still coming in counts as it stands. */
static int table(struct lay *L, int i)
{
    enum { COLS = 8, SPACE = 18 };
    const char *t = L->m->t.p;
    int n = L->m->t.n, cw[COLS] = { 0 }, cols = 0, all = -SPACE, w = L->w, y = L->y, at = i;
    for (int draw = 0; draw < 2; draw++) {
        int row = 0;
        for (int c = 0; draw && c < cols; c++) all += cw[c] = KMAX(cw[c], 20) + SPACE;
        while (all > w) {                                    /* the widest gives way: its cells get more lines */
            int k = 0;
            for (int c = 1; c < cols; c++) if (cw[c] > cw[k]) k = c;
            if (cw[k] < 40 + SPACE) break;
            cw[k]--;
            all--;
        }
        for (at = i; at < n; row++) {
            const char *nl = memchr(t + at, '\n', (size_t)(n - at));
            int e = nl ? (int)(nl - t) : n, next = nl ? e + 1 : n, s = at, rule = 1, h = 0;
            while (s < e && t[s] == ' ') s++;
            if (s == e || t[s] != '|') break;
            for (int k = s; k < e; k++) rule &= strchr("|-: \r", t[k]) != 0;
            at = next;
            if (rule) {
                if (draw && row == 1) { deco(L, L->m->nruns, K_RULE, 0, y + 2, KMIN(all, w), 1); y += 7; }
                continue;
            }
            for (int c = 0, x = 0, k = s + 1; k < e && c < COLS; c++) {
                while (k < e && t[k] == ' ') k++;
                int a = k, b;
                while (k < e && (t[k] != '|' || t[k - 1] == '\\')) k++;
                for (b = k++; b > a && (t[b - 1] == ' ' || t[b - 1] == '\r'); ) b--;
                if (!draw) {
                    if (b > a || k < e) cols = KMAX(cols, c + 1);
                    cw[c] = KMAX(cw[c], ui_text_width(fo(row ? UI_FONT_BODY : UI_FONT_BOLD), t + a, b - a) + 2);
                    continue;
                }
                if (c == cols) break;
                L->x = L->x0 = L->brk_x = x;
                L->y = y;
                L->w = x + cw[c] - SPACE;
                L->line = L->brk = L->m->nruns;
                words(L, a, b, row ? UI_FONT_BODY : UI_FONT_BOLD, K_TEXT, 1);
                h = KMAX(h, L->y + L->lh - y);
                x += cw[c];
            }
            y += h;
        }
    }
    L->w = w;
    L->x = L->x0 = 0;
    L->y = y + 6;
    return at;
}

static void layout(struct msg *m, int w)
{
    if (m->lay_w == w && m->lay_n == m->t.n) return;
    struct lay S = { .m = m, .w = w }, *L = &S;
    const char *t = m->t.p;
    int n = m->t.n, body = CH, code_at = -1, code_y = 0, md = m->who == W_CHAT, raw = m == &over_m;
    m->nruns = 0;
    for (int i = 0; i < n; ) {
        const char *nl = memchr(t + i, '\n', (size_t)(n - i));
        int e = nl ? (int)(nl - t) : n, next = nl ? e + 1 : n, s = i;
        if (e > i && t[e - 1] == '\r') e--;
        while (s < e && (t[s] == ' ' || t[s] == '\t')) s++;
        L->x = L->x0 = 0;
        L->lh = body;
        L->line = L->brk = m->nruns;
        L->brk_x = 0;
        if (md && e - s >= 3 && !memcmp(t + s, "```", 3)) {
            if (code_at < 0) { code_at = m->nruns; code_y = L->y; L->y += WIN ? 12 : 8; }
            else { L->y += WIN ? 12 : 8; deco(L, code_at, K_BOX, 0, code_y, w, L->y - code_y); L->y += WIN ? 10 : 6; code_at = -1; }
        } else if (raw) code_line(L, i, e, 0);
        else if (code_at >= 0) code_line(L, i, e, WIN ? 14 : 2 * CW);
        else if (s == e) L->y += md ? body / 2 : body;
        else if (!md) { words(L, i, e, UI_FONT_BODY, K_TEXT, 0); L->y += body; }
        else if (t[s] == '#') {
            int k = s;
            while (k < e && t[k] == '#') k++;
            int big = k - s <= 2;
            while (k < e && t[k] == ' ') k++;
            if (L->y) L->y += 4;
            if (big) L->lh = ui_font_height(fo(UI_FONT_HEADING)) + 2;
            words(L, k, e, big ? UI_FONT_HEADING : UI_FONT_BOLD, K_HEAD, 1);
            L->y += L->lh + 2;
        } else if (e - s >= 3 && (t[s] == '-' || t[s] == '*' || t[s] == '_') && t[s + 1] == t[s] && t[s + 2] == t[s] && t[e - 1] == t[s]) {
            deco(L, m->nruns, K_RULE, 0, L->y + 5, w, 1);
            L->y += 12;
        } else if (t[s] == '|') next = table(L, i);
        else {
            int in_ = KMIN((s - i) / 2, 4) * 2 * CW, k = s;
            if (t[s] == '>') {
                for (k = s + 1; k < e && t[k] == ' '; k++) { }
                L->x = L->x0 = L->brk_x = 2 * CW;
                int y0 = L->y;
                words(L, k, e, UI_FONT_BODY, K_DIM, 1);
                L->y += body;
                deco(L, m->nruns, K_BAR, 0, y0, WIN ? 3 : 3, L->y - y0);
                i = next;
                continue;
            }
            if ((t[s] == '-' || t[s] == '*' || t[s] == '+') && s + 1 < e && t[s + 1] == ' ') {
                deco(L, m->nruns, K_DOT, in_ + CW / 2, L->y + body / 2 - 3, WIN ? 5 : 6, WIN ? 5 : 6);
                L->x = L->x0 = L->brk_x = in_ + 2 * CW;
                L->line = L->brk = m->nruns;
                for (k = s + 1; k < e && t[k] == ' '; k++) { }
            } else {
                while (k < e && k_isdigit((uint8_t)t[k])) k++;
                if (k > s && k - s < 4 && k + 1 < e && (t[k] == '.' || t[k] == ')') && t[k + 1] == ' ') {
                    int nw = WIN ? ui_text_width(fo(UI_FONT_BODY), t + s, k + 1 - s) : (k + 1 - s) * CW;
                    L->x0 = in_ + nw + CW;
                    struct run *r = run_add(m);
                    if (r) *r = (struct run){ in_, L->y + (WIN ? (body - ui_font_height(fo(UI_FONT_BODY))) / 2 : 0), nw, ui_font_height(fo(UI_FONT_BODY)), s, k + 1 - s, UI_FONT_BODY, K_DIM };
                    for (k++; k < e && t[k] == ' '; k++) { }
                    L->x = L->brk_x = L->x0;
                    L->line = L->brk = m->nruns;
                } else k = s;
            }
            words(L, k, e, UI_FONT_BODY, K_TEXT, 1);
            L->y += body;
        }
        i = next;
    }
    if (code_at >= 0) { L->y += 8; deco(L, code_at, K_BOX, 0, code_y, w, L->y - code_y); }     /* still coming in */
    m->h = L->y;
    m->lay_w = w;
    m->lay_n = n;
}

static int runs_right(const struct msg *m)
{
    int w = 0;
    for (int i = 0; i < m->nruns; i++) if (m->runs[i].x + m->runs[i].w > w) w = m->runs[i].x + m->runs[i].w;
    return w;
}

static void draw_runs(struct msg *m, int idx, int x, int y, ui_color text)
{
    int a = KMIN(sel_a, sel_b), b = KMAX(sel_a, sel_b);
    for (int i = 0; i < m->nruns; i++) {
        struct run *r = &m->runs[i];
        int ry = y + r->y;
        if (ry + r->h < area_y || ry > area_y + area_h) continue;
        const struct font *f = fo(r->font);
        ui_color c = r->kind == K_DIM ? dim() : r->kind == K_HEAD && text == vc[VC_TEXT] ? (WIN ? vc[VC_TEXT] : vc[VC_ACCENT]) : r->kind == K_CODE && text == vc[VC_TEXT] ? (WIN ? vc[VC_ACCENT] : vc[VC_OK]) : text;
        if (r->kind == K_BOX) {                              /* a code block: a darker panel with a line at its left; the Window look: a rounded card */
            if (WIN) { view_round(x + r->x, ry, r->w, r->h, 8, vc[VC_PANEL], vc[VC_BORDER]); continue; }
            ui_fill(&G, x + r->x, ry, r->w, r->h, vc[VC_PANEL]);
            ui_fill(&G, x + r->x, ry, 2, r->h, vc[VC_BORDER]);
            continue;
        }
        if (r->kind == K_BAR && WIN) { ui_fill_round(&G, x + r->x, ry, r->w, r->h, 1, view_agent_col()); continue; }
        if (r->kind == K_RULE || r->kind == K_BAR) { ui_fill(&G, x + r->x, ry, r->w, r->h, vc[VC_BORDER]); continue; }
        if (r->kind == K_DOT && WIN) { gfx_circle(&G, 2 * (x + r->x) + r->w, 2 * (ry + 1) + r->h, r->w - 1, vc[VC_MUTED]); continue; }
        if (r->kind == K_DOT) { ui_fill(&G, x + r->x, ry + 1, r->w - 1, r->h - 1, vc[VC_DIM]); continue; }
        if (r->kind == K_CODE && WIN && r->n) {              /* `code` in a sentence: on a chip, without the space after it */
            int tn = r->n;
            while (tn && m->t.p[r->off + tn - 1] == ' ') tn--;
            ui_fill_round(&G, x + r->x - 2, ry, ui_text_width(f, m->t.p + r->off, tn) + 4, r->h, 4, vc[VC_HOVER]);
        }
        if (sel_msg == idx && a < r->off + r->n && b > r->off) {
            int s = KMAX(a - r->off, 0), e = KMIN(b - r->off, r->n);
            int x0 = ui_text_width(f, m->t.p + r->off, s), x1 = ui_text_width(f, m->t.p + r->off, e);
            ui_fill(&G, x + r->x + x0, ry, x1 - x0, r->h, ui_color_of(UI_C_SELECTION));
        }
        ui_text(&G, f, x + r->x, ry, m->t.p + r->off, r->n, c);
    }
}

/* the place in the message's text under (x, y), its top-left at (0, 0) */
static int off_at(const struct msg *m, int x, int y)
{
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < m->nruns; i++) {
        const struct run *r = &m->runs[i];
        if (!r->n) continue;
        int dy = y < r->y ? r->y - y : y >= r->y + r->h ? y - r->y - r->h + 1 : 0;
        int dx = x < r->x ? r->x - x : x >= r->x + r->w ? x - r->x - r->w + 1 : 0;
        if (dy * 4096 + dx >= bd) continue;
        bd = dy * 4096 + dx;
        best = r->off + (x <= r->x ? 0 : ui_text_fit(fo(r->font), m->t.p + r->off, r->n, x - r->x + 3));
    }
    return best;
}

/* ------------------------------------------------------------ the input */
static int il[4096], nil;                       /* where its lines start */
static int in_top;                              /* the first line shown */
static struct ui_rect in_r;

static int in_w(void) { return in_r.w - view_cw; }

static void in_layout(void)
{
    const struct font *f = fo(UI_FONT_BODY);
    nil = 0;
    for (int i = 0; nil < (int)KARRAY_SIZE(il); ) {
        const char *nl = in.n ? memchr(in.p + i, '\n', (size_t)(in.n - i)) : 0;
        int e = nl ? (int)(nl - in.p) : in.n;
        il[nil++] = i;
        while (i < e && nil < (int)KARRAY_SIZE(il)) {
            int n = ui_text_fit(f, in.p + i, KMIN(e - i, 2048), in_w());
            if (i + n >= e) break;
            int k = n;
            while (k > 0 && in.p[i + k] != ' ') k--;
            if (k > 0) n = k + 1;
            if (n <= 0) n = 1;
            i += n;
            il[nil++] = i;
        }
        if (!nl) break;
        i = e + 1;
    }
}

static int in_end(int l)                        /* where line l's text ends */
{
    int e = l + 1 < nil ? il[l + 1] : in.n;
    return e > il[l] && l + 1 < nil && in.p[e - 1] == '\n' ? e - 1 : e;
}
static int in_line(int off) { int l = 0; while (l + 1 < nil && il[l + 1] <= off) l++; return l; }
static int in_x(int off) { int l = in_line(off); return ui_text_width(fo(UI_FONT_BODY), in.p + il[l], off - il[l]); }
static int in_at(int l, int x)
{
    l = KCLAMP(l, 0, nil - 1);
    int e = in_end(l), n = in.n && x > 0 ? ui_text_fit(fo(UI_FONT_BODY), in.p + il[l], e - il[l], x + 4) : 0;
    if (l + 1 < nil && il[l] + n == il[l + 1] && n) n--;     /* a wrapped line's end is the next line's start */
    return il[l] + n;
}

static void in_replace(const char *t, int n)    /* the selection, or at the caret */
{
    int a = KMIN(in_car, in_sel), b = KMAX(in_car, in_sel);
    struct sb s = { 0 };
    sb_put(&s, in.p ? in.p : "", a);
    for (int i = 0; i < n; i++) if ((uint8_t)t[i] >= 32 || t[i] == '\n' || t[i] == '\t') sb_put(&s, t + i, 1);
    int c = s.n;
    sb_put(&s, in.p ? in.p + b : "", in.n - b);
    if (s.bad || s.n > (1 << 20)) { sb_free(&s); return; }
    sb_free(&in);
    in = s;
    in_car = in_sel = c;
    view_dirty = 1;
}

static int step(int i, int d)
{
    if (d < 0) { if (i) do i--; while (i && ((uint8_t)in.p[i] & 0xC0) == 0x80); }
    else if (i < in.n) do i++; while (i < in.n && ((uint8_t)in.p[i] & 0xC0) == 0x80);
    return i;
}
static int step_word(int i, int d)
{
    while (i != (d < 0 ? 0 : in.n) && k_isspace((uint8_t)in.p[d < 0 ? i - 1 : i])) i += d;
    while (i != (d < 0 ? 0 : in.n) && !k_isspace((uint8_t)in.p[d < 0 ? i - 1 : i])) i += d;
    return i;
}

/* ------------------------------------------------------------ drawing */
static void win_button(int x, int y, int w, int h, const char *label, int id, int arg, int style)
{
    int hot = hot_id == id && hot_arg == arg, press_ = hot && down_id == id;
    const struct font *f = fo(style == 1 ? UI_FONT_BOLD : UI_FONT_BODY);
    ui_color own = P.colour ? P.colour(id) : 0, fg;
    if (style == 2) {                                        /* a link: the accent's words, underlined under the pointer */
        fg = own ? own : hot ? vc[VC_ACCENT] : vc[VC_MUTED];
        ui_text_box(&G, f, (struct ui_rect){ x, y, w, h }, label, fg, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        if (hot) ui_fill(&G, x, y + h / 2 + ui_font_height(f) / 2 - 1, KMIN(ui_text_width(f, label, -1), w), 1, fg);
        view_hit(x, y, w, h, id, arg);
        return;
    }
    if (own || style == 1) {
        ui_color bg = own ? own : vc[VC_FILL];
        int light = ((bg >> 16 & 255) * 3 + (bg >> 8 & 255) * 6 + (bg & 255)) > 1500;
        view_round(x, y, w, h, 8, bg, 0);
        if (press_) view_round(x, y, w, h, 8, UI_ARGB(40, 0, 0, 0), 0);
        else if (hot) view_round(x, y, w, h, 8, UI_ARGB(36, 255, 255, 255), 0);
        fg = own ? (light ? UI_HEX(0x0B2221) : UI_HEX(0xFFFFFF)) : vc[VC_ONFILL];
    } else if (style == 4) {                                 /* it waits: only a frame and dim words, no hover */
        view_round(x, y, w, h, 8, 0, vc[VC_BORDER]);
        fg = vc[VC_DIM];
    } else {
        view_round(x, y, w, h, 8, hot ? vc[VC_HOVER] : vc[VC_ELEM], vc[VC_BORDER]);
        if (press_) view_round(x, y, w, h, 8, UI_ARGB(30, 0, 0, 0), 0);
        fg = style == 3 ? vc[VC_BAD] : vc[VC_TEXT];
    }
    ui_text_box(&G, f, (struct ui_rect){ x + 4, y, w - 8, h }, label, fg, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y, w, h, id, arg);
}

void view_button(int x, int y, int w, int h, const char *label, int id, int arg, int style)   /* style: 0 plain, 1 accent, 2 a link, 3 plain with red words, 4 it waits (dim) */
{
    if (WIN) { win_button(x, y, w, h, label, id, arg, style); return; }
    if (style == 3 || style == 4) style = 0;
    int hot = hot_id == id && hot_arg == arg, press_ = hot && down_id == id;
    const struct font *f = fo(style == 1 ? UI_FONT_BOLD : UI_FONT_BODY);
    ui_color own = P.colour ? P.colour(id) : 0, bg = own ? own : style == 1 ? vc[VC_ACCENT] : hot ? vc[VC_BORDER] : vc[VC_ELEM], fg;
    int light = ((bg >> 16 & 255) * 3 + (bg >> 8 & 255) * 6 + (bg & 255)) > 1500;      /* dark words on it, else light ones */
    if (style != 2) {
        ui_fill(&G, x, y, w, h, bg);
        if (press_) ui_fill(&G, x, y, w, h, UI_ARGB(40, 0, 0, 0));
        else if (hot && (own || style == 1)) ui_fill(&G, x, y, w, h, UI_ARGB(36, 255, 255, 255));
        fg = own || style == 1 ? (light ? vc[VC_BG] : UI_HEX(0xFFFFFF)) : vc[VC_TEXT];
    } else fg = own ? own : hot ? vc[VC_ACCENT] : dim();
    ui_text_box(&G, f, (struct ui_rect){ x, y, w, h }, label, fg, (style == 2 ? 0 : UI_ALIGN_CENTER) | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y, w, h, id, arg);
}

int view_button_w(const char *label, int style) { return ui_text_width(fo(style == 1 ? UI_FONT_BOLD : UI_FONT_BODY), label, -1) + (style == 2 ? 0 : WIN ? 28 : 2 * CW); }

#define IND (WIN ? 0 : 2 * CW)                              /* Terminal: the answer and the calls stand this far in, under the question's words */
static int org_x[MAXMSG], org_dy[MAXMSG];                   /* where message i's text was laid out: x on the screen, y below the message's top */

/* Calls that are lookups, FOLD_MIN or more of them in a row, are one line until the owner opens it.  Returns the first of
 * them and how many there are; -1: i is not one of so many */
#define FOLD_MIN 3
static uint8_t over_with[MAXMSG];                           /* the answer this step belongs to is complete: then all its steps are one line, not only the lookups */
static void mark_steps(void)
{
    int whole = 0;
    for (int i = nmsg - 1; i >= 0; i--) {
        if (msgs[i].who == W_YOU) whole = 0;
        else if (msgs[i].who == W_CHAT) whole = !msgs[i].busy && !(i + 1 < nmsg && msgs[i + 1].who == W_LOOK && !whole);
        over_with[i] = (uint8_t)whole;
    }
}
/* a step that ran a command is never folded away: its command stays in sight */
static int is_fold(int i) { return i >= 0 && i < nmsg && msgs[i].who == W_LOOK && P.tools_fold && msgs[i].t.p && !msgs[i].exp && !msgs[i].cmd.n && !(msgs[i].lk && msgs[i].lk->npic) && (over_with[i] || P.tools_fold(msgs[i].t.p)); }
static int fold(int i, int *n)
{
    int a = i, e = i;
    if (!is_fold(i)) return -1;
    while (is_fold(a - 1)) a--;
    while (is_fold(e + 1)) e++;
    *n = e + 1 - a;
    return *n < FOLD_MIN ? -1 : a;
}

/* What it thought before message m: one dim line with its beginning, all of it when the owner has clicked on it */
static int old_thought(struct msg *m, int i, int x, int y, int w, int draw)
{
    if (!m->th) return 0;
    const struct font *f = fo(UI_FONT_BODY);
    int h = CH, hot = hot_id == B_THOUGHT && hot_arg == i;
    if (draw) {
        char t[300], b[220];
        int n = 0;
        for (const char *p = m->th->t.p; *p && n < (int)sizeof b - 1; p++) b[n++] = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
        while (n && ((uint8_t)b[n - 1] & 0xC0) == 0x80 && n == (int)sizeof b - 1) n--;       /* no half letter at the cut */
        if (n == (int)sizeof b - 1 && ((uint8_t)b[n - 1] & 0x80)) n--;
        b[n] = 0;
        if (m->th_s) ksnprintf(t, sizeof t, m->th_open ? "Thought for %d s" : "Thought for %d s: %s", m->th_s, b);
        else ksnprintf(t, sizeof t, m->th_open ? "Thought" : "Thought: %s", b);
        ui_text(&G, f, x, y, "~", 1, vc[VC_DIM]);
        ui_text_box(&G, f, (struct ui_rect){ x + 2 * CW, y, w - 2 * CW, CH }, t, hot ? vc[VC_ACCENT] : vc[VC_DIM], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x, y, KMIN(w, 2 * CW + ui_text_width(f, t, -1)), CH, B_THOUGHT, i);
    }
    if (!m->th_open) return h;
    layout(m->th, w - 3 * CW);
    if (draw) {
        ui_fill(&G, x + CW / 2, y + h, 2, m->th->h, vc[VC_BORDER]);
        draw_runs(m->th, -2, x + 2 * CW, y + h, vc[VC_DIM]);
    }
    return h + m->th->h + CH / 2;
}

/* What it thinks now: the last of it as it comes in, dim, with a bar in the agent's colour.  Returns the height */
#define LIVE_LINES 8
static int live_thought(int y, int w, int draw)
{
    static struct msg L;
    static const char *from;
    static int was;
    if (!think_shown || !thought.n) { was = 0; return 0; }
    int tail = KMIN(thought.n, 1400);
    const char *p = thought.p + thought.n - tail;
    if (tail < thought.n) { while (*p && *p != ' ' && *p != '\n') p++; while (*p == ' ' || *p == '\n') p++; }
    if (from != p || was != thought.n) {
        L.who = W_NOTE;
        L.lay_n = -1;                                        /* the text moved: laid out anew */
        from = p;
        was = thought.n;
    }
    L.t.p = (char *)p;                                       /* borrowed */
    L.t.n = (int)(thought.p + thought.n - p);
    layout(&L, w - IND - 2 * CW);
    int h = KMIN(L.h, LIVE_LINES * CH);
    if (draw) {
        ui_gc keep = G;
        ui_fill(&G, view_col_x + IND + CW / 2, y, 2, h, view_agent_col());
        int t = KMAX(y, area_y), e = KMIN(y + h, area_y + area_h);
        if (e > t) { gfx_gc_clip(&G, G.ox, G.oy + t, win_w, e - t); draw_runs(&L, -2, view_col_x + IND + 2 * CW, y + h - L.h, vc[VC_DIM]); }
        G = keep;
    }
    L.t.p = 0;
    L.t.n = 0;
    return h + CH / 2;
}

static int fold_line(int f, int n, int y, int w, int draw)       /* the one line for them */
{
    if (!draw) return CH;
    char t[400];
    int none = 0, other = 0, s = 0, x = view_col_x + IND, hot = hot_id == B_FOLD && hot_arg == f;
    for (int i = f; i < f + n; i++) { none += msgs[i].lk && msgs[i].lk->vain; other |= P.tools_fold(msgs[i].t.p) != 1; s += msgs[i].th ? msgs[i].th_s : 0; }
    int l = ksnprintf(t, sizeof t, other ? "%d steps" : "Looked %d things up", n);
    if (s) l += ksnprintf(t + l, sizeof t - (size_t)l, ", thought for %d s", s);
    if (none) l += ksnprintf(t + l, sizeof t - (size_t)l, none == n ? ", all for nothing" : ", %d of them for nothing", none);
    strlcat(t, msgs[f].open ? " \xC2\xB7 show less" : " \xC2\xB7 show them", sizeof t);
    ui_text(&G, fo(UI_FONT_BODY), x, y, msgs[f].open ? "\xE2\x86\x93" : "\xE2\x86\x92", -1, vc[VC_DIM]);
    ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ x + 2 * CW, y, w - IND - 2 * CW, CH }, t, hot ? vc[VC_ACCENT] : dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y, KMIN(w - IND, 2 * CW + ui_text_width(fo(UI_FONT_BODY), t, -1)), CH, B_FOLD, f);
    return CH;
}

/* A call's detail under its line, at most DETAIL_MAX lines of it; the rest in place of the messages */
#define DETAIL_MAX 12
static int detail(struct msg *m, int i, int x, int y, int w, int draw)
{
    const char *p = m->lk->show.p, *e = p + m->lk->show.n;
    const struct font *f = fo(UI_FONT_BODY);
    int total = 0;
    for (const char *q = p; q < e; q++) total += *q == '\n';
    if (e > p && e[-1] != '\n') total++;
    int rows = KMIN(total, DETAIL_MAX), more = total - rows, h = (rows + (more > 0)) * CH + CH / 2;
    if (!draw) return h + CH / 4;
    ui_fill(&G, x, y + CH / 4, w, h, vc[VC_PANEL]);
    ui_fill(&G, x, y + CH / 4, 2, h, vc[VC_BORDER]);
    const char *q = p;
    int ly = y + CH / 2;
    for (int r = 0; r < rows && q < e; r++, ly += CH) {
        const char *nl = memchr(q, '\n', (size_t)(e - q));
        int len = (int)((nl ? nl : e) - q);
        if (len && q[len - 1] == '\r') len--;
        int fit = ui_text_fit(f, q, len, w - 3 * CW);
        ui_color c = len && q[0] == '+' ? vc[VC_OK] : len && q[0] == '-' && (len < 2 || q[1] != '-') ? vc[VC_BAD] : vc[VC_MUTED];
        if (ly + CH > area_y && ly < area_y + area_h) ui_text(&G, f, x + 2 * CW, ly, q, fit, c);
        q = nl ? nl + 1 : e;
    }
    if (more) {
        char t[80];
        ksnprintf(t, sizeof t, "\xE2\x80\xA6 %d more line%s \xC2\xB7 view all", more, more == 1 ? "" : "s");
        view_button(x + 2 * CW, ly, view_button_w(t, 2), CH, t, B_STEPALL, i, 2);
    }
    return h + CH / 4;
}

/* ------------------------------------------------------------ a step that runs something (m->cmd, the owner "show the commands it's executing")
 * Both looks show under the step's line its command in monospace and whole (wrapped, never cut), while it runs "Running" with the time and the
 * last lines of its output, when it is done how it went in plain words and the time, "Show output" (open by itself when it failed) and
 * "Copy command".  The command is shown as DeviBuilder has it; the log never gets it (bld_steps.c logs what kind of step, its exit and time). */
#define TAIL_ROWS 4                                         /* of the output while it runs */
#define OUT_ROWS 20                                         /* of the output under "Show output"; all of it: "view all" */
static int cmd_copied = -1;
static int step_running(const struct msg *m) { return talk_tool() == m && talk_busy; }
static int out_has(const struct msg *m) { return m->lk && m->lk->show.n && !m->lk->npic; }
static int out_open(const struct msg *m, const struct steplook *s)          /* a failed command's output stands open until the owner closes it */
{
    return out_has(m) && (m->cmd.n && s->state == ST_FAILED && !step_running(m) ? !m->exp : m->exp);
}
static int cmd_prompt(const struct msg *m, const struct steplook *s) { return !m->did && (s->icon == VI_TERMINAL || s->icon == VI_PLAY || s->icon == VI_SHIELD || s->icon == VI_CHECK); }
static void secs(char *o, int cap, int ms)
{
    if (ms < 1000) ksnprintf(o, (size_t)cap, "%d ms", ms);
    else if (ms < 10000) ksnprintf(o, (size_t)cap, "%d.%d s", ms / 1000, ms / 100 % 10);
    else if (ms < 120000) ksnprintf(o, (size_t)cap, "%d s", ms / 1000);
    else ksnprintf(o, (size_t)cap, "%d min %d s", ms / 60000, ms / 1000 % 60);
}
/* how it went, in plain words, with the time: "Running · 12 s", "Finished in 1.2 s", "Failed with code 2 after 3.4 s"; returns VC_* for them */
static int step_words(const struct msg *m, const struct steplook *s, char *o, int cap)
{
    char t[40] = "";
    const char *x = m->t.p ? m->t.p : "";
    int run = step_running(m), ms = run ? (m->t0 ? (int)(clock_ms() - m->t0) : -1) : m->ms, l;
    if (ms >= 0) secs(t, sizeof t, ms);
    if (s->state == ST_ASKS) { strlcpy(o, "Waiting for your click", (size_t)cap); return VC_WARN; }
    if (run) { ksnprintf(o, (size_t)cap, t[0] ? "Running \xC2\xB7 %s" : "Running", t); return VC_ACCENT; }
    if (!strncmp(x, "Stopped", 7) || (m->ms < 0 && m->code == CODE_NONE && strstr(x, "topped"))) l = ksnprintf(o, (size_t)cap, "Stopped");
    else if (m->ms < 0 && m->code == CODE_NONE && s->state != ST_FAILED) { strlcpy(o, "Its end was not seen here", (size_t)cap); return VC_WARN; }
    else if (s->state != ST_FAILED && (m->code == CODE_NONE || !m->code)) l = ksnprintf(o, (size_t)cap, "Finished");
    else if (m->code == CODE_NONE) l = ksnprintf(o, (size_t)cap, "Failed");
    else if (m->code > 128 && m->code < 160) l = ksnprintf(o, (size_t)cap, "Ended by signal %d", m->code - 128);
    else l = ksnprintf(o, (size_t)cap, "Failed with code %d", m->code);
    if (t[0] && l < cap) ksnprintf(o + l, (size_t)(cap - l), o[0] == 'F' && o[1] == 'i' ? " in %s" : " after %s", t);
    return s->state == ST_FAILED || (m->code != CODE_NONE && m->code) ? VC_BAD : o[0] == 'S' ? VC_WARN : VC_OK;
}
static int mono_cw(void) { return KMAX(ui_text_width(ui_font(UI_FONT_MONO), "0", 1), 6); }
/* the command, "$ " before it when it is one, wrapped in w; returns the height */
static int cmd_block(const struct msg *m, const struct steplook *s, int x, int y, int w, int lh, int draw)
{
    int pw = cmd_prompt(m, s) ? 2 * mono_cw() : 0;
    int h = gui_mono(&G, 0, 0, w - pw, lh, m->cmd.p, m->cmd.n, 0, 0, 0, 0, 0, 0);
    if (!draw) return h;
    if (pw) ui_text(&G, ui_font(UI_FONT_MONO), x, y + (lh > 0 ? (lh - ui_font_height(ui_font(UI_FONT_MONO))) / 2 : 0), "$", 1, vc[VC_ACCENT]);
    gui_mono(&G, x + pw, y, w - pw, lh, m->cmd.p, m->cmd.n, 0, 0, vc[VC_TEXT], area_y, area_y + area_h, 1);
    return h;
}
/* the last rows of what it writes while it runs */
static int tail_block(const struct msg *m, int x, int y, int w, int lh, int draw)
{
    if (!m->tail.n) return 0;
    int rows = gui_mono_rows(w, m->tail.p, m->tail.n), skip = KMAX(rows - TAIL_ROWS, 0);
    return gui_mono(&G, x, y, w, lh, m->tail.p, m->tail.n, skip, TAIL_ROWS, vc[VC_DIM], area_y, area_y + area_h, draw);
}
/* the output under "Show output": its last OUT_ROWS rows, and above them how many came before ("view all" shows them) */
static int out_block(const struct msg *m, int i, int x, int y, int w, int lh, int draw)
{
    const struct sb *o = &m->lk->show;
    int rows = gui_mono_rows(w, o->p, o->n), skip = KMAX(rows - OUT_ROWS, 0), h = 0;
    if (skip) {
        char t[80];
        ksnprintf(t, sizeof t, "\xE2\x80\xA6 %d earlier line%s \xC2\xB7 view all", skip, skip == 1 ? "" : "s");
        if (draw) view_button(x, y, view_button_w(t, 2), CH, t, B_STEPALL, i, 2);
        h = CH + 4;
    }
    return h + gui_mono(&G, x, y + h, w, lh, o->p, o->n, skip, OUT_ROWS, vc[VC_MUTED], area_y, area_y + area_h, draw);
}
/* "Finished in 1.2 s   Show output   Copy command": one row; returns its height */
static int foot_row(const struct msg *m, const struct steplook *s, int i, int x, int y, int w, int draw)
{
    if (!draw) return CH;
    char t[100];
    const struct font *f = fo(WIN ? UI_FONT_SMALL : UI_FONT_BODY);
    int c = step_words(m, s, t, sizeof t), tw = ui_text_width(f, t, -1), r = x + w;
    const char *cp = cmd_copied == i ? "Copied" : "Copy command";
    int cw = view_button_w(cp, 2);
    r -= cw;
    view_button(r, y, cw, CH, cp, B_CMDCOPY, i, 2);
    if (WIN) { r -= 18; view_icon(cmd_copied == i ? VI_CHECK : VI_COPY, r, y + (CH - 14) / 2, 14, hot_id == B_CMDCOPY && hot_arg == i ? vc[VC_ACCENT] : vc[VC_DIM]); view_hit(r, y, 18, CH, B_CMDCOPY, i); }
    r -= WIN ? 20 : 2 * CW;
    if (out_has(m) && !step_running(m)) {
        const char *l = out_open(m, s) ? "Hide output" : "Show output";
        int lw = view_button_w(l, 2);
        r -= lw;
        if (WIN) { view_icon(out_open(m, s) ? VI_CHEV_D : VI_CHEV_R, r - 16, y + (CH - 12) / 2, 12, hot_id == B_OUTPUT && hot_arg == i ? vc[VC_ACCENT] : vc[VC_DIM]); view_hit(r - 18, y, 18, CH, B_OUTPUT, i); }
        view_button(r, y, lw, CH, l, B_OUTPUT, i, 2);
        r -= WIN ? 38 : 2 * CW;
    }
    int sx = x;
    if (step_running(m) && s->state != ST_ASKS) {
        if (WIN) { gui_spinner(&G, x, y + (CH - 12) / 2, 12, vc[c], (int)(clock_ms() / 100 % 8)); sx += 20; }
        else { ui_text(&G, f, x, y, view_spinner(), -1, vc[c]); sx += 2 * CW; }
    }
    ui_text_box(&G, f, (struct ui_rect){ sx, y, KMAX(KMIN(tw, r - sx), 0), CH }, t, vc[c], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    return CH;
}

/* Terminal: under the line, "$ command" whole, the running tail or how it went, and the output panel */
static int step_cmd(struct msg *m, const struct steplook *s, int i, int x, int y, int w, int draw)
{
    int h = 0, run = step_running(m), cw = mono_cw();
    int bx = x + cw, bw = w - cw;
    int ch = cmd_block(m, s, bx, y, bw, CH, 0);
    if (draw) { ui_fill(&G, x, y, 2, ch, vc[VC_ACCENT]); cmd_block(m, s, bx, y, bw, CH, 1); }
    h += ch;
    if (run && s->state != ST_ASKS && m->tail.n) h += tail_block(m, bx, y + h, bw, CH, draw);
    h += foot_row(m, s, i, bx, y + h, bw, draw);
    if (out_open(m, s) && !run) {
        int oy = y + h + CH / 4, oh = out_block(m, i, bx + CW, oy + CH / 4, bw - 2 * CW, CH, 0) + CH / 2;
        if (draw) {
            ui_fill(&G, bx, oy, bw, oh, vc[VC_PANEL]);
            ui_fill(&G, bx, oy, 2, oh, s->state == ST_FAILED ? vc[VC_BAD] : vc[VC_BORDER]);
            out_block(m, i, bx + CW, oy + CH / 4, bw - 2 * CW, CH, 1);
        }
        h += oh + CH / 4;
    }
    return h + CH / 3;                                       /* a little room before the next step */
}

/* A call: one line, "-> Read main.c", the verb bold, the rest dim, "+3 -1" at its end; a click shows its detail under it */
static int step_line(struct msg *m, int i, int x, int y, int w, int draw)
{
    struct steplook s = { "\xC2\xB7", VC_DIM, 0, 0, 0, VI_NONE, ST_DONE };
    const char *t = m->t.p ? m->t.p : "";
    int more = m->lk && (m->lk->show.n || m->lk->npic), h = CH;
    if (P.step) P.step(m, &s);
    if (talk_tool() == m && talk_busy) { strlcpy(s.glyph, view_spinner(), sizeof s.glyph); s.colour = VC_ACCENT; }
    if (draw) {
        const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD);
        int hot = more && hot_id == B_STEP && hot_arg == i, n = (int)strlen(t), vb = KCLAMP(s.verb, 0, n), tx = x + 2 * CW, end = x + w;
        char tail[40] = "", ta[20] = "", td[20] = "";
        if (s.add) ksnprintf(ta, sizeof ta, " +%d", s.add);
        if (s.del) ksnprintf(td, sizeof td, " -%d", s.del);
        ksnprintf(tail, sizeof tail, "%s%s", ta, td);
        int tw = ui_text_width(f, tail, -1);
        ui_text(&G, f, x, y, s.glyph, -1, vc[s.colour]);
        if (vb) {
            ui_text(&G, b, tx, y, t, vb, hot ? vc[VC_ACCENT] : vc[VC_TEXT]);
            tx += ui_text_width(b, t, vb);
        }
        int rw = KMIN(ui_text_width(f, t + vb, -1), end - tx - tw);
        ui_text_box(&G, f, (struct ui_rect){ tx, y, KMAX(rw, 0), CH }, t + vb, hot ? vc[VC_ACCENT] : dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        tx += KMAX(rw, 0);
        if (ta[0]) { ui_text(&G, f, tx, y, ta, -1, vc[VC_OK]); tx += ui_text_width(f, ta, -1); }
        if (td[0]) ui_text(&G, f, tx, y, td, -1, vc[VC_BAD]);
        if (more) view_hit(x, y, w, CH, B_STEP, i);
    }
    if (m->cmd.n) h += step_cmd(m, &s, i, x + 2 * CW, y + CH, w - 2 * CW, draw);
    else if (m->exp && m->lk && m->lk->show.n && !m->lk->npic) h += detail(m, i, x + 2 * CW, y + CH, w - 2 * CW, draw);
    return h;
}

/* ------------------------------------------------------------ the Window look's messages */
#define CARD_R 10
#define HDR_H (CH + 12)                                     /* a card's head */
static ui_color tinted(int c, int a) { return (vc[c] & 0xFFFFFF) | (uint32_t)a << 24; }

static int win_thought(struct msg *m, int i, int x, int y, int w, int draw)     /* "Thought for 4 s" and a chevron; a click opens it */
{
    if (!m->th) return 0;
    const struct font *f = fo(UI_FONT_BODY);
    int h = CH + 4, hot = hot_id == B_THOUGHT && hot_arg == i;
    if (draw) {
        char t[60];
        if (m->th_s) ksnprintf(t, sizeof t, "Thought for %d s", m->th_s);
        else strlcpy(t, "Thought", sizeof t);
        ui_color c = hot ? vc[VC_ACCENT] : vc[VC_MUTED];
        int tw = KMIN(ui_text_width(f, t, -1), w - 60);
        view_icon(VI_SPARK, x, y + 2 + (CH - 14) / 2, 14, c);
        ui_text_box(&G, f, (struct ui_rect){ x + 22, y + 2, tw, CH }, t, c, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_icon(m->th_open ? VI_CHEV_D : VI_CHEV_R, x + 28 + tw, y + 2 + (CH - 12) / 2, 12, c);
        view_hit(x, y, tw + 44, h, B_THOUGHT, i);
    }
    if (!m->th_open) return h;
    layout(m->th, w - 22);
    if (draw) {
        ui_fill_round(&G, x + 6, y + h, 2, m->th->h, 1, vc[VC_BORDER]);
        draw_runs(m->th, -2, x + 22, y + h, vc[VC_MUTED]);
    }
    return h + m->th->h + CH / 2;
}

static int win_fold(int f, int n, int x, int y, int w, int draw)                /* many lookups in a row: one card */
{
    if (!draw) return HDR_H;
    char t[300];
    int none = 0, other = 0, s = 0, hot = hot_id == B_FOLD && hot_arg == f;
    for (int i = f; i < f + n; i++) { none += msgs[i].lk && msgs[i].lk->vain; other |= P.tools_fold(msgs[i].t.p) != 1; s += msgs[i].th ? msgs[i].th_s : 0; }
    int l = ksnprintf(t, sizeof t, other ? "%d steps" : "Looked %d things up", n);
    if (s) l += ksnprintf(t + l, sizeof t - (size_t)l, ", thought for %d s", s);
    if (none) ksnprintf(t + l, sizeof t - (size_t)l, none == n ? ", all for nothing" : ", %d of them for nothing", none);
    view_round(x, y, w, HDR_H, CARD_R, hot ? vc[VC_HOVER] : vc[VC_ELEM], vc[VC_BORDER]);
    view_icon(VI_SEARCH, x + 12, y + (HDR_H - 16) / 2, 16, vc[VC_MUTED]);
    ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ x + 38, y, w - 76, HDR_H }, t, vc[VC_TEXT], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_icon(msgs[f].open ? VI_CHEV_D : VI_CHEV_R, x + w - 26, y + (HDR_H - 14) / 2, 14, vc[VC_MUTED]);
    view_hit(x, y, w, HDR_H, B_FOLD, f);
    return HDR_H;
}

/* Window: under the card's head the command in a rounded monospace box, the running tail or how it went, and the output in a second box */
static int win_cmd(struct msg *m, const struct steplook *s, int i, int x, int y, int w, int draw)
{
    int pad = 12, iw = w - 2 * pad, run = step_running(m), h = 0;
    int ch = cmd_block(m, s, 0, 0, iw - 20, 0, 0) + 14;
    if (draw) { view_round(x + pad, y, iw, ch, 6, vc[VC_PANEL], vc[VC_BORDER]); cmd_block(m, s, x + pad + 10, y + 7, iw - 20, 0, 1); }
    h += ch + 6;
    if (run && s->state != ST_ASKS && m->tail.n) h += tail_block(m, x + pad + 10, y + h, iw - 20, 0, draw) + 4;
    h += foot_row(m, s, i, x + pad, y + h, iw, draw) + 8;
    if (out_open(m, s) && !run) {
        int oh = out_block(m, i, x + pad + 10, 0, iw - 20, 0, 0) + 16;
        if (draw) {
            view_round(x + pad, y + h, iw, oh, 6, vc[VC_PANEL], s->state == ST_FAILED ? tinted(VC_BAD, 0x90) : vc[VC_BORDER]);
            out_block(m, i, x + pad + 10, y + h + 8, iw - 20, 0, 1);
        }
        h += oh + 10;
    }
    return h;
}

/* A call: a card with its icon, the verb bold and the rest dim, the lines in and out, how it went, and a chevron; open, its detail under the
 * head in monospace, a diff with + and - in the gutter.  A step that runs something has its command under the head (win_cmd) */
static int win_card(struct msg *m, int i, int x, int y, int w, int draw)
{
    struct steplook s = { "\xC2\xB7", VC_DIM, 0, 0, 0, VI_NONE, ST_DONE };
    const char *t = m->t.p ? m->t.p : "";
    int more = m->lk && (m->lk->show.n || m->lk->npic), run = talk_tool() == m && talk_busy, open = m->exp && m->lk && m->lk->show.n && !m->lk->npic;
    int body = 0, total = 0, rows = 0, cmd = m->cmd.n > 0;
    if (P.step) P.step(m, &s);
    if (cmd) { open = out_open(m, &s) && !run; more = out_has(m); body = win_cmd(m, &s, i, x, 0, w, 0); }
    else if (open) {
        total = gui_lines_count(m->lk->show.p, m->lk->show.n);
        rows = KMIN(total, DETAIL_MAX);
        body = gui_lines(&G, 0, 0, w - 2, m->lk->show.p, m->lk->show.n, DETAIL_MAX, 0, 0, 0) + (total > rows ? CH + 4 : 0);
    }
    int h = HDR_H + body;
    if (!draw) return h;
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD), *sm = fo(UI_FONT_SMALL);
    int hot = more && hot_id == B_STEP && hot_arg == i, r = x + w - 12, n = (int)strlen(t), vb = KCLAMP(s.verb, 0, n);
    if (cmd) {
        view_round(x, y, w, h, CARD_R, vc[VC_ELEM], 0);
        if (hot) ui_fill_round(&G, x + 1, y + 1, w - 2, HDR_H - 1, CARD_R - 1, vc[VC_HOVER]);
    } else view_round(x, y, w, h, CARD_R, open ? vc[VC_PANEL] : vc[VC_ELEM], 0);
    if (cmd) { }
    else if (open) {
        ui_fill_round(&G, x + 1, y + 1, w - 2, HDR_H - 1 + CARD_R, CARD_R - 1, hot ? vc[VC_HOVER] : vc[VC_ELEM]);
        ui_fill(&G, x + 1, y + HDR_H, w - 2, CARD_R, vc[VC_PANEL]);
        ui_fill(&G, x + 1, y + HDR_H, w - 2, 1, vc[VC_BORDER]);
    } else if (hot) view_round(x, y, w, h, CARD_R, vc[VC_HOVER], 0);
    ui_frame_round(&G, x, y, w, h, CARD_R, 1, vc[VC_BORDER]);
    if (s.state == ST_ASKS) run = 0;                         /* it waits for the owner's click, it does not run yet */
    ui_color sc = run ? vc[VC_ACCENT] : s.state == ST_FAILED ? vc[VC_BAD] : s.state == ST_ASKS ? vc[VC_WARN] : vc[VC_OK];
    int ic = s.icon ? s.icon : VI_TERMINAL;
    if (run && (ic == VI_CHECK || ic == VI_CROSS)) ic = VI_PLAY;                  /* while it runs nothing says it is over */
    view_icon(ic, x + 12, y + (HDR_H - 16) / 2, 16, run || s.state != ST_DONE ? sc : vc[VC_MUTED]);
    if (more) { view_icon(open ? VI_CHEV_D : VI_CHEV_R, r - 14, y + (HDR_H - 14) / 2, 14, vc[VC_MUTED]); r -= 24; }
    const char *st = run ? "Running" : s.state == ST_FAILED ? "Failed" : s.state == ST_ASKS ? "Waiting" : "Done";
    int sw = ui_text_width(sm, st, -1);
    ui_text_box(&G, sm, (struct ui_rect){ r - sw, y, sw, HDR_H }, st, sc, UI_VALIGN_MIDDLE);
    r -= sw + 18;
    if (run) gui_spinner(&G, r, y + (HDR_H - 14) / 2, 14, sc, (int)(clock_ms() / 100 % 8));
    else view_icon(s.state == ST_FAILED ? VI_CROSS : s.state == ST_ASKS ? VI_SHIELD : VI_CHECK, r, y + (HDR_H - 14) / 2, 14, sc);
    r -= 12;
    char ta[16] = "", td[16] = "";
    if (s.del) { ksnprintf(td, sizeof td, "-%d", s.del); r -= ui_text_width(sm, td, -1); ui_text_box(&G, sm, (struct ui_rect){ r, y, 60, HDR_H }, td, vc[VC_BAD], UI_VALIGN_MIDDLE); r -= 8; }
    if (s.add) { ksnprintf(ta, sizeof ta, "+%d", s.add); r -= ui_text_width(sm, ta, -1); ui_text_box(&G, sm, (struct ui_rect){ r, y, 60, HDR_H }, ta, vc[VC_OK], UI_VALIGN_MIDDLE); r -= 8; }
    int tx = x + 38, room = r - 10 - tx;
    if (vb && room > 0) {                                    /* the verb, bold */
        char one[200];
        strlcpy(one, t, KMIN((size_t)vb + 1, sizeof one));
        int vw = KMIN(ui_text_width(b, one, -1), room);
        ui_text_box(&G, b, (struct ui_rect){ tx, y, vw, HDR_H }, one, vc[VC_TEXT], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        tx += vw;
    }
    if (r - 10 - tx > 0) ui_text_box(&G, f, (struct ui_rect){ tx, y, r - 10 - tx, HDR_H }, t + vb, vc[VC_MUTED], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    if (more) view_hit(x, y, w, HDR_H, B_STEP, i);
    if (cmd) win_cmd(m, &s, i, x, y + HDR_H, w, 1);
    else if (open) {
        int by = y + HDR_H;
        gui_lines(&G, x + 1, by, w - 2, m->lk->show.p, m->lk->show.n, DETAIL_MAX, area_y, area_y + area_h, 1);
        if (total > rows) {
            char l[80];
            ksnprintf(l, sizeof l, "\xE2\x80\xA6 %d more line%s \xC2\xB7 view all", total - rows, total - rows == 1 ? "" : "s");
            view_button(x + 14, y + h - CH - 6, view_button_w(l, 2), CH, l, B_STEPALL, i, 2);
        }
    }
    return h;
}

static int win_message(int i, int y, int w, int draw)
{
    struct msg *m = &msgs[i];
    int x = view_col_x, h;
    if (m->who == W_YOU) {                                   /* a rounded bubble at the right */
        const struct font *sm = fo(UI_FONT_SMALL);
        int maxw = KMAX(w * 4 / 5, 200), pad = 14, vp = 10, ah = m->natt ? m->natt * (CH + 2) + 2 : 0;
        layout(m, maxw - 2 * pad);
        int tw = runs_right(m);
        for (int k = 0; k < m->natt; k++) tw = KMAX(tw, 22 + ui_text_width(sm, m->att[k].name, -1));
        int bw = KMIN(maxw, tw + 2 * pad), bx = x + w - bw;
        h = m->h + 2 * vp + ah;
        org_x[i] = bx + pad;
        org_dy[i] = vp + ah;
        if (draw) {
            ui_fill_round(&G, bx, y, bw, h, 14, vc[VC_YOU]);
            for (int k = 0; k < m->natt; k++) {
                int ay = y + vp + k * (CH + 2);
                view_icon(VI_FILE, bx + pad, ay + (CH - 14) / 2, 14, vc[VC_MUTED]);
                ui_text_box(&G, sm, (struct ui_rect){ bx + pad + 20, ay, bw - 2 * pad - 20, CH }, m->att[k].name, vc[VC_MUTED], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            }
            draw_runs(m, i, bx + pad, y + vp + ah, vc[VC_TEXT]);
            view_hit(bx, y, bw, h, B_MSGS, i);
            if (talk_busy && i >= talk_sent) {               /* written while a call goes on: it waits for the next request */
                int qw = ui_text_width(sm, "Queued", -1) + 32, qh = 22, qx = bx - qw - 8, qy = y + (KMIN(h, CH + 2 * vp) - qh) / 2;
                view_round(qx, qy, qw, qh, qh / 2, tinted(VC_ACCENT, 0x26), 0);
                view_icon(VI_CLOCK, qx + 9, qy + (qh - 12) / 2, 12, vc[VC_ACCENT]);
                ui_text_box(&G, sm, (struct ui_rect){ qx + 25, qy, qw - 30, qh }, "Queued", vc[VC_ACCENT], UI_VALIGN_MIDDLE);
            }
        }
        return h + GAP + 4;
    }
    if (m->who == W_CHAT) {                                  /* the answer: Markdown in the reading width, Copy under it */
        int th = win_thought(m, i, x, y, w, draw);
        y += th;
        layout(m, w);
        h = m->h;
        org_x[i] = x;
        org_dy[i] = th;
        if (draw) { draw_runs(m, i, x, y, vc[VC_TEXT]); view_hit(x, y, w, h, B_MSGS, i); }
        if (!m->busy) {
            const char *l = copied == i ? "Copied" : "Copy";
            if (draw) {
                int hot = hot_id == B_COPY && hot_arg == i;
                view_hit(x, y + h + 4, 18, CH, B_COPY, i);
                view_icon(copied == i ? VI_CHECK : VI_COPY, x, y + h + 4 + (CH - 14) / 2, 14, hot ? vc[VC_ACCENT] : vc[VC_DIM]);
                view_button(x + 20, y + h + 4, view_button_w(l, 2), CH, l, B_COPY, i, 2);
            }
            h += CH + 8;
        }
        return th + h + GAP;
    }
    if (m->who == W_LOOK) {                                  /* a call: a card */
        int n, f = fold(i, &n), up = 0, ind = 0, gap = i + 1 < nmsg && msgs[i + 1].who == W_LOOK ? 6 : GAP;
        if (f >= 0) {
            if (i == f) up = win_fold(f, n, x, y, w, draw) + 6;
            if (!msgs[f].open) return i == f ? up - 6 + (f + n < nmsg && msgs[f + n].who == W_LOOK ? 6 : GAP) : 0;
            y += up;
            ind = 20;
        }
        int th = win_thought(m, i, x + ind, y, w - ind, draw);
        y += th;
        up += th;
        up += win_card(m, i, x + ind, y, w - ind, draw);
        return up + gap;
    }
    int pad = 14, tx = x + pad + 26, goon = i == nmsg - 1 && talk_can_go_on(), again = goon || (i == nmsg - 1 && talk_can_again());     /* a note of the program's own */
    layout(m, w - (tx - x) - pad);
    h = m->h + 20;
    int bh = again ? view_bh + 10 : 0;
    org_x[i] = tx;
    org_dy[i] = 10;
    if (draw) {
        view_round(x, y, w, h + bh, CARD_R, tinted(VC_WARN, 0x1C), tinted(VC_WARN, 0x70));
        view_icon(VI_WARN, x + pad, y + 10 + (CH - 16) / 2, 16, vc[VC_WARN]);
        draw_runs(m, i, tx, y + 10, vc[VC_TEXT]);
        view_hit(x, y, w, h, B_MSGS, i);
        const char *l = goon ? "Go on" : "Try again";
        if (again) view_button(tx, y + h - 4, view_button_w(l, goon), view_bh, l, goon ? B_GOON : B_AGAIN, 0, goon);
    }
    return h + bh + GAP;
}

/* message i at y (screen), drawn when draw is set; returns the height it takes */
static int message(int i, int y, int w, int draw)
{
    struct msg *m = &msgs[i];
    int x = view_col_x, h;
    if (WIN) return win_message(i, y, w, draw);
    if (m->who == W_YOU) {                                   /* a block with a bar at its left */
        layout(m, w - 2 * IND);
        h = m->h + CH + m->natt * CH;
        org_x[i] = x + IND;
        org_dy[i] = CH / 2 + m->natt * CH;
        if (draw) {
            ui_fill(&G, x, y, w, h, vc[VC_ELEM]);
            ui_fill(&G, x, y, 3, h, vc[VC_ACCENT]);
            for (int k = 0; k < m->natt; k++) {
                char t[120];
                ksnprintf(t, sizeof t, "+ %s", m->att[k].name);
                ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ x + IND, y + CH / 2 + k * CH, w - 2 * IND, CH }, t, dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            }
            draw_runs(m, i, x + IND, y + CH / 2 + m->natt * CH, vc[VC_TEXT]);
            view_hit(x, y, w, h, B_MSGS, i);
            if (talk_busy && i >= talk_sent) ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ x, y, w - CW, CH }, "queued", vc[VC_ACCENT], UI_VALIGN_MIDDLE | UI_ALIGN_RIGHT);
        }
        return h + GAP;
    }
    if (m->who == W_CHAT) {
        int th = old_thought(m, i, x + IND, y, w - IND, draw);
        y += th;
        layout(m, w - IND);
        h = m->h;
        org_x[i] = x + IND;
        org_dy[i] = th;
        if (draw) { draw_runs(m, i, x + IND, y, vc[VC_TEXT]); view_hit(x + IND, y, w - IND, h, B_MSGS, i); }
        if (!m->busy) {
            const char *l = copied == i ? "copied" : "copy";
            if (draw) view_button(x + IND, y + h + 2, view_button_w(l, 2), CH, l, B_COPY, i, 2);
            h += CH + 2;
        }
        return th + h + GAP;
    }
    if (m->who == W_LOOK) {                                  /* a call: one line */
        int n, f = fold(i, &n), up = 0, ind = IND;
        if (f >= 0) {
            if (i == f) up = fold_line(f, n, y, w, draw);
            if (!msgs[f].open) return i == f ? up + (f + n < nmsg && msgs[f + n].who == W_LOOK ? 0 : GAP) : 0;
            y += up;
            ind += 2 * CW;
        }
        int th = old_thought(m, i, x + ind, y, w - ind, draw);
        y += th;
        up += th;
        up += step_line(m, i, x + ind, y, w - ind, draw);
        return up + (i + 1 < nmsg && msgs[i + 1].who == W_LOOK ? 0 : GAP);
    }
    layout(m, w - IND - 2 * CW);                             /* a note of the program's own */
    h = m->h;
    org_x[i] = x + IND + 2 * CW;
    org_dy[i] = 0;
    int goon = i == nmsg - 1 && talk_can_go_on(), again = goon || (i == nmsg - 1 && talk_can_again());
    if (draw) {
        ui_text(&G, fo(UI_FONT_BOLD), x + IND, y, "!", 1, vc[VC_WARN]);
        draw_runs(m, i, x + IND + 2 * CW, y, dim());
        view_hit(x, y, w, h, B_MSGS, i);
        const char *l = goon ? "Go on" : "Try again";
        if (again) view_button(x + IND + 2 * CW, y + h + 4, view_button_w(l, 0), BTN_H, l, goon ? B_GOON : B_AGAIN, 0, goon);
    }
    return h + (again ? BTN_H + 8 : 0) + GAP;
}

static int msg_top(int idx)                     /* where message idx starts on the screen */
{
    int y = area_y + CH / 2 - scroll;
    for (int i = 0; i < idx; i++) y += message(i, y, view_col_w, 0);
    return y;
}

static void win_hello(int w)                    /* the Window look's: DeviBuilder's mark and name, what it says, the ideas, the keys, centred */
{
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD), *hd = fo(UI_FONT_HEADING), *sm = fo(UI_FONT_SMALL);
    static const char keys[] = "Enter send  \xC2\xB7  Shift+Enter a new line  \xC2\xB7  Tab Build or Plan  \xC2\xB7  Ctrl+P or / commands";
    int tw = KMIN(w, 620), x = view_col_x + (w - tw) / 2, more = P.hello ? P.hello(0, w, 0) : 0, hh = ui_font_height(hd);
    int h = 48 + 16 + hh + 10 + CH + 8 + 2 * CH;
    for (int i = WD_HELLO2; i <= WD_HELLO3 && P.words(i); i++) h += ui_text_box(0, f, (struct ui_rect){ 0, 0, tw, 400 }, P.words(i), 0, UI_TEXT_WRAP) + 8;
    if (area_h < h) return;
    int y = area_y + KMAX((area_h - h - more) * 2 / 5, CH / 2);
    view_icon(VI_LOGO, view_col_x + (w - 48) / 2, y, 48, vc[VC_FILL]);
    y += 64;
    ui_text_box(&G, hd, (struct ui_rect){ x, y, tw, hh }, "DeviBuilder", vc[VC_TEXT], UI_ALIGN_CENTER);
    y += hh + 10;
    ui_text_box(&G, b, (struct ui_rect){ x, y, tw, CH }, P.words(WD_HELLO), vc[VC_TEXT], UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    y += CH + 8;
    for (int i = WD_HELLO2; i <= WD_HELLO3 && P.words(i); i++)
        y += ui_text_box(&G, f, (struct ui_rect){ x, y, tw, 400 }, P.words(i), vc[VC_MUTED], UI_TEXT_WRAP | UI_ALIGN_CENTER) + 8;
    if (more) { P.hello(y, w, 1); y += more; }
    y += CH / 2;
    if (ui_text_width(sm, keys, -1) <= w) ui_text_box(&G, sm, (struct ui_rect){ view_col_x, y, w, CH }, keys, vc[VC_DIM], UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
}

static void hello(int w)                        /* the empty window: DeviBuilder's name, what it says, the ideas, the keys */
{
    if (WIN) { win_hello(w); return; }
    static const char *const keys[][2] = { { "enter", "send" }, { "shift+enter", "a new line" }, { "tab", "Build or Plan" }, { "ctrl+p", "commands, or type /" }, { "esc esc", "interrupt the answer" } };
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD);
    int tw = KMIN(w - 4 * CW, 64 * CW), x = view_col_x + (w - tw) / 2, more = P.hello ? P.hello(0, w, 0) : 0, h = 3 * CH + 4 * CH + CH;
    for (int i = WD_HELLO2; i <= WD_HELLO3 && P.words(i); i++) h += ui_text_box(0, f, (struct ui_rect){ 0, 0, tw, 400 }, P.words(i), 0, UI_TEXT_WRAP) + CH / 2;
    if (area_h < h) return;                                  /* a card has the room */
    int y = area_y + KMAX((area_h - h - more) * 2 / 5, CH / 2);
    ui_text(&G, b, x, y, "DeviBuilder", -1, vc[VC_ACCENT]);
    ui_fill(&G, x, y + CH + 2, ui_text_width(b, "DeviBuilder", -1), 2, vc[VC_ACCENT]);
    y += 2 * CH;
    ui_text_box(&G, b, (struct ui_rect){ x, y, tw, CH }, P.words(WD_HELLO), vc[VC_TEXT], UI_TEXT_ELLIPSIS);
    y += CH + CH / 2;
    for (int i = WD_HELLO2; i <= WD_HELLO3 && P.words(i); i++)
        y += ui_text_box(&G, f, (struct ui_rect){ x, y, tw, 400 }, P.words(i), dim(), UI_TEXT_WRAP) + CH / 2;
    if (more) { P.hello(y, w, 1); y += more; }
    y += CH / 2;
    for (int i = 0; i < (int)KARRAY_SIZE(keys); i++, y += CH) {
        ui_text(&G, b, x, y, keys[i][0], -1, vc[VC_TEXT]);
        ui_text(&G, f, x + 14 * CW, y, keys[i][1], -1, vc[VC_DIM]);
    }
}

/* something else in place of the messages: a picture, a text, or both */
static int over_diff;                           /* view_diff(): the text is a diff; 2 view_output(): a command's output */
static int draw_over(int w, int y, int draw)
{
    int h = CH / 2;
    if (over_diff == 2 && over_text && !over_pic) {          /* monospace, wrapped, all of it */
        int n = KMIN(over_text->n, 1 << 20), lh = WIN ? 0 : CH, dh = gui_mono(&G, 0, 0, w - 24, lh, over_text->p ? over_text->p : "", n, 0, 0, 0, 0, 0, 0) + 20;
        if (draw) {
            if (WIN) view_round(view_col_x, y + h, w, dh, 10, vc[VC_PANEL], vc[VC_BORDER]);
            else ui_fill(&G, view_col_x, y + h, w, dh, vc[VC_PANEL]);
            gui_mono(&G, view_col_x + 12, y + h + 10, w - 24, lh, over_text->p ? over_text->p : "", n, 0, 0, vc[VC_TEXT], area_y, area_y + area_h, 1);
        }
        return h + dh + CH / 2;
    }
    if (over_diff && over_text && !over_pic) {
        int n = KMIN(over_text->n, 1 << 20), dh = gui_lines(&G, 0, 0, w, over_text->p ? over_text->p : "", n, 0, 0, 0, 0);
        if (draw) {
            view_round(view_col_x, y + h, w, dh, 10, vc[VC_PANEL], vc[VC_BORDER]);
            gui_lines(&G, view_col_x, y + h, w, over_text->p ? over_text->p : "", n, 0, area_y, area_y + area_h, 1);
        }
        return h + dh + CH / 2;
    }
    if (over_pic) {
        int dw = w, dh = (int)((int64_t)over_pic->h * w / over_pic->w);
        if (dw > over_pic->w) { dw = over_pic->w; dh = over_pic->h; }
        if (draw) {
            ui_image_scaled(&G, view_col_x, y + h, dw, dh, over_pic);
            ui_frame(&G, view_col_x, y + h, dw, dh, 1, vc[VC_BORDER]);
        }
        if (!over_text || !over_text->n) return h + dh;
        y += dh + CH / 2;
        h += dh + CH / 2;
    }
    over_m.t = *over_text;                                  /* borrowed for the layout */
    if (over_m.t.n > 65536) over_m.t.n = 65536;
    layout(&over_m, w);
    if (draw) draw_runs(&over_m, -2, view_col_x, y + h, vc[VC_TEXT]);
    memset(&over_m.t, 0, sizeof over_m.t);
    return h + over_m.h;
}

static void draw_messages(void)
{
    int w = view_col_w, h = CH / 2, wait = 0;
    mark_steps();
    if (talk_busy && !OVER) wait = live_thought(0, w, 0);
    if (OVER) h = draw_over(w, 0, 0);
    else for (int i = 0; i < nmsg; i++) h += message(i, 0, w, 0);
    doc_h = h + wait;
    int max = KMAX(doc_h - area_h, 0);
    if ((stick && !OVER) || scroll > max) scroll = max;
    if (scroll < 0) scroll = 0;
    ui_gc keep = G;
    gfx_gc_clip(&G, G.ox, G.oy + area_y, win_w, area_h);
    int y = area_y + CH / 2 - scroll;
    if (OVER) draw_over(w, y - CH / 2, 1);
    else for (int i = 0; i < nmsg; i++) {
        int mh = message(i, y, w, 0);
        if (y + mh > area_y && y < area_y + area_h) message(i, y, w, 1);
        y += mh;
    }
    if (wait) live_thought(y, w, 1);
    if (!nmsg && !talk_busy && !OVER) hello(w);
    G = keep;
    if (max) {
        int th = KMAX(area_h * area_h / doc_h, 28), ty = area_y + (int)((int64_t)(area_h - th) * scroll / max);
        int bx = WIN ? KMIN(view_col_x + view_col_w + 12, win_w - SBW) : win_w - SBW;     /* the Window look: at the reading column's edge */
        if (WIN) ui_fill_round(&G, bx + 2, ty, 5, th, 2, hot_id == B_BAR || drag == B_BAR ? vc[VC_MUTED] : vc[VC_BORDER]);
        else ui_fill(&G, bx + 3, ty, 3, th, hot_id == B_BAR || drag == B_BAR ? vc[VC_ACCENT] : vc[VC_BORDER]);
        view_hit(bx - 2, area_y, SBW + 2, area_h, B_BAR, 0);
    }
}

/* above the input: the program's own buttons, and over them a note.  Returns their top */
static int draw_tools(int bottom)
{
    int y = P.draw ? P.draw(bottom) : bottom;
    if (note[0] && WIN) {                                    /* a rounded notice with its icon */
        int x = view_col_x, w = view_col_w, tx = x + 40, h = ui_text_box(0, fo(UI_FONT_BODY), (struct ui_rect){ 0, 0, w - 54, 400 }, note, 0, UI_TEXT_WRAP) + 16;
        y -= h + 8;
        view_round(x, y, w, h, 10, tinted(VC_WARN, 0x1C), tinted(VC_WARN, 0x70));
        view_icon(VI_WARN, x + 14, y + 8 + (ui_font_height(fo(UI_FONT_BODY)) - 16) / 2, 16, vc[VC_WARN]);
        ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ tx, y + 8, w - 54, h - 16 }, note, vc[VC_TEXT], UI_TEXT_WRAP);
    } else if (note[0]) {
        int h = ui_text_box(0, fo(UI_FONT_BODY), (struct ui_rect){ 0, 0, win_w - 2 * PAD - IND, 400 }, note, 0, UI_TEXT_WRAP);
        y -= h + CH / 2;
        ui_text(&G, fo(UI_FONT_BOLD), PAD, y, "!", 1, vc[VC_WARN]);
        ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ PAD + IND, y, win_w - 2 * PAD - IND, h }, note, vc[VC_TEXT], UI_TEXT_WRAP);
    }
    return y;
}

static struct ui_rect box;                       /* the input's frame; in_r is where its text stands */
static uint64_t esc_t;                           /* Esc once while it answers: "esc again to interrupt" for 2 s */

/* ------------------------------------------------------------ the Window look's composer */
#define BAR_H 32                                         /* its row of buttons */
static char tip[64];                                     /* a tooltip over a button, drawn last */
static int tip_x, tip_y;
static void tip_at(int x, int y, const char *t) { strlcpy(tip, t, sizeof tip); tip_x = x; tip_y = y; }

static int icon_button(int x, int y, int s, int icon, int id, int arg, const char *t)      /* a square button with an icon; t its tooltip */
{
    int hot = hot_id == id && hot_arg == arg;
    if (hot) { view_round(x, y, s, s, 8, vc[VC_HOVER], 0); if (t) tip_at(x + s / 2, y, t); }
    view_icon(icon, x + (s - 16) / 2, y + (s - 16) / 2, 16, hot ? vc[VC_TEXT] : vc[VC_MUTED]);
    view_hit(x, y, s, s, id, arg);
    return s;
}

static void win_input(void)
{
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD), *sm = fo(UI_FONT_SMALL);
    int lh = CH, rows = KMAX(in_r.h / lh, 1), cl = in_line(in_car);
    int a = KMIN(in_car, in_sel), e_ = KMAX(in_car, in_sel);
    if (drag != B_INPUT || cl < in_top || cl >= in_top + rows) {
        if (cl < in_top) in_top = cl;
        if (cl >= in_top + rows) in_top = cl - rows + 1;
    }
    in_top = KCLAMP(in_top, 0, KMAX(nil - rows, 0));
    ui_fill_round(&G, box.x, box.y + 3, box.w, box.h, 16, UI_ARGB(pal_dark ? 60 : 20, 0, 0, 0));       /* a soft shadow */
    view_round(box.x, box.y, box.w, box.h, 16, pal_dark ? vc[VC_ELEM] : vc[VC_BG], win_focus_on ? tinted(VC_ACCENT, 0xB0) : vc[VC_BORDER]);
    view_hit(box.x, box.y, box.w, box.h, B_INPUT, 0);
    if (!in.n) ui_text_box(&G, f, (struct ui_rect){ in_r.x + 5, in_r.y, in_r.w - 5, CH }, talk_can_join() ? "Write to it while it works" : P.words(WD_HINT), vc[VC_DIM], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);    /* beside the caret, not under it */
    int fy = (CH - ui_font_height(f)) / 2;
    for (int k = 0; k < rows && in_top + k < nil; k++) {
        int l = in_top + k, s = il[l], e = in_end(l), y = in_r.y + k * lh;
        if (a < e_ && a <= e && e_ > s) {
            int x0 = ui_text_width(f, in.p + s, KMAX(a - s, 0)), x1 = ui_text_width(f, in.p + s, KMIN(e_, e) - s) + (e_ > e ? CW / 2 : 0);
            ui_fill(&G, in_r.x + x0, y, x1 - x0, lh, ui_color_of(UI_C_SELECTION));
        }
        if (e > s) ui_text(&G, f, in_r.x, y + fy, in.p + s, e - s, vc[VC_TEXT]);
        if (l == cl && win_focus_on) ui_fill(&G, in_r.x + (in.n ? in_x(in_car) : 0), y + 2, 2, lh - 4, vc[VC_ACCENT]);     /* a thin caret */
    }
    int ty = box.y + box.h - 8 - BAR_H, x = box.x + 8, id;
    static const char *const tips[] = { "Attach the screen", "Attach a file", "Tell it about this computer", "Attach the clipboard" };
    for (int k = 0; P.attach && (id = P.attach(k)) && k < 8; k++) {
        int ic = id == B_SCREEN ? VI_SCREEN : id == B_FILE ? VI_FILE : id == B_COMPUTER ? VI_CHIP : VI_CLIP;
        x += icon_button(x, ty, BAR_H, ic, id, 0, id >= B_SCREEN && id <= B_CLIP ? tips[id - B_SCREEN] : 0) + 2;
    }
    if (x > box.x + 8) { ui_fill(&G, x + 4, ty + 7, 1, BAR_H - 14, vc[VC_BORDER]); x += 12; }
    const char *ag = talk_agent ? "Plan" : "Build", *mo = P.model ? P.model() : "";     /* the agent, and the model */
    int pw = ui_text_width(b, ag, -1) + 30, hot = hot_id == B_AGENT;
    view_round(x, ty + 3, pw, BAR_H - 6, (BAR_H - 6) / 2, (view_agent_col() & 0xFFFFFF) | (hot ? 0x40000000u : 0x26000000u), 0);
    gfx_circle(&G, 2 * (x + 12), 2 * (ty + BAR_H / 2), 7, view_agent_col());
    ui_text_box(&G, b, (struct ui_rect){ x + 20, ty, pw - 24, BAR_H }, ag, view_agent_col(), UI_VALIGN_MIDDLE);
    view_hit(x, ty + 3, pw, BAR_H - 6, B_AGENT, 0);
    if (hot) tip_at(x + pw / 2, ty, "Tab: Build or Plan");
    x += pw + 8;
    int sx = box.x + box.w - 8 - BAR_H, mw = KMIN(ui_text_width(sm, mo && *mo ? mo : "no model named", -1), sx - 12 - x - 18);
    if (mw > 20) {
        int mh = hot_id == B_MODELS;
        if (mh) view_round(x - 4, ty + 3, mw + 26, BAR_H - 6, 8, vc[VC_HOVER], 0);
        ui_text_box(&G, sm, (struct ui_rect){ x + 2, ty, mw, BAR_H }, mo && *mo ? mo : "no model named", mh ? vc[VC_TEXT] : vc[VC_MUTED], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_icon(VI_CHEV_D, x + mw + 6, ty + (BAR_H - 12) / 2, 12, vc[VC_MUTED]);
        view_hit(x - 4, ty + 3, mw + 26, BAR_H - 6, B_MODELS, 0);
    }
    int stop = talk_busy && !(in.n && talk_can_join()), can = in.n && (!talk_busy || talk_can_join());
    int sh = hot_id == (stop ? B_STOP : B_SEND);
    gfx_circle(&G, 2 * sx + BAR_H, 2 * ty + BAR_H, BAR_H, stop ? vc[VC_TEXT] : can ? vc[VC_FILL] : vc[VC_HOVER]);
    if (sh && (stop || can)) gfx_circle(&G, 2 * sx + BAR_H, 2 * ty + BAR_H, BAR_H, UI_ARGB(40, 255, 255, 255));
    view_icon(stop ? VI_STOP : VI_SEND, sx + (BAR_H - 16) / 2, ty + (BAR_H - 16) / 2, 16, stop ? vc[VC_BG] : can ? vc[VC_ONFILL] : vc[VC_DIM]);
    if (stop || can) { view_hit(sx, ty, BAR_H, BAR_H, stop ? B_STOP : B_SEND, 0); if (sh) tip_at(sx + BAR_H / 2, ty, stop ? "Stop the answer" : "Send"); }
}

static void draw_input(void)
{
    if (WIN) { win_input(); return; }
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD);
    int lh = CH, rows = KMAX(in_r.h / lh, 1), cl = in_line(in_car);
    int a = KMIN(in_car, in_sel), e_ = KMAX(in_car, in_sel);
    if (drag != B_INPUT || cl < in_top || cl >= in_top + rows) {
        if (cl < in_top) in_top = cl;
        if (cl >= in_top + rows) in_top = cl - rows + 1;
    }
    in_top = KCLAMP(in_top, 0, KMAX(nil - rows, 0));
    view_hit(box.x, box.y, box.w, box.h, B_INPUT, 0);
    ui_fill(&G, box.x, box.y, box.w, box.h, vc[VC_ELEM]);
    ui_fill(&G, box.x, box.y, 3, box.h, view_agent_col());
    if (!in.n) ui_text_box(&G, f, (struct ui_rect){ in_r.x + CW, in_r.y, in_r.w - CW, CH }, talk_can_join() ? "Write to it while it works" : P.words(WD_HINT), vc[VC_DIM], UI_TEXT_ELLIPSIS);
    for (int k = 0; k < rows && in_top + k < nil; k++) {
        int l = in_top + k, s = il[l], e = in_end(l), y = in_r.y + k * lh;
        if (a < e_ && a <= e && e_ > s) {
            int x0 = ui_text_width(f, in.p + s, KMAX(a - s, 0)), x1 = ui_text_width(f, in.p + s, KMIN(e_, e) - s) + (e_ > e ? CW / 2 : 0);
            ui_fill(&G, in_r.x + x0, y, x1 - x0, lh, ui_color_of(UI_C_SELECTION));
        }
        if (e > s) ui_text(&G, f, in_r.x, y, in.p + s, e - s, vc[VC_TEXT]);
        if (l == cl) {                                       /* a block caret, terminal-style; hollow without the focus */
            int cx = in_r.x + (in.n ? in_x(in_car) : 0), n = 0;
            uint32_t cp;
            if (in_car < in.n && in.p[in_car] != '\n') n = KMAX(utf8_decode(in.p + in_car, (size_t)(in.n - in_car), &cp), 1);
            if (win_focus_on) {
                ui_fill(&G, cx, y, CW, lh, vc[VC_TEXT]);
                if (n) ui_text(&G, f, cx, y, in.p + in_car, n, vc[VC_ELEM]);
            } else ui_frame(&G, cx, y, CW, lh, 1, vc[VC_DIM]);
        }
    }
    int by = in_r.y + rows * lh + CH / 2, x = in_r.x;        /* the agent's badge and the model */
    const char *ag = talk_agent ? "PLAN" : "BUILD", *mo = P.model ? P.model() : "";
    int bw = ui_text_width(b, ag, -1) + 2 * CW;
    ui_fill(&G, x, by, bw, lh, view_agent_col());
    if (hot_id == B_AGENT) ui_fill(&G, x, by, bw, lh, UI_ARGB(40, 255, 255, 255));
    ui_text(&G, b, x + CW, by, ag, -1, vc[VC_BG]);
    view_hit(x, by, bw, lh, B_AGENT, 0);
    x += bw + 2 * CW;
    ui_text_box(&G, f, (struct ui_rect){ x, by, box.x + box.w - x - 12 * CW, lh }, mo && *mo ? mo : "no model named", vc[VC_MUTED], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    if (in.n && (!talk_busy || talk_can_join())) {
        static const char s[] = "enter send";
        int sw = view_button_w(s, 2);
        view_button(box.x + box.w - sw - 2 * CW, by, sw, lh, s, B_SEND, 0, 2);
    }
}

/* the line under the input: on the left what goes on, on the right the keys */
/* ------------------------------------------------------------ a list to pick from, over the talk (Ctrl+P, /sessions, /models), and what "/" offers */
#define PICK_MAX 160
#define PICK_ROWS 12
static struct pick pk[PICK_MAX];
static int npk, pk_sel, pk_top, pk_on;
static char pk_title[60];
static struct sb pk_find;                        /* what the owner typed to narrow it */
static void (*pk_done)(int id, int arg);
static int pk_vis[PICK_MAX], npv;                /* the lines that fit what was typed */
static int pk_ax = -(1 << 20), pk_ay, pk_aw;        /* view_pick_anchor(): a drop-down there */
void view_pick_anchor(int x, int y, int w) { pk_ax = x; pk_ay = y; pk_aw = w; }

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int has(const char *s, const char *w)    /* w in s, no matter how it is written */
{
    for (; *s; s++) {
        int i = 0;
        while (w[i] && lower((uint8_t)s[i]) == lower((uint8_t)w[i])) i++;
        if (!w[i]) return 1;
    }
    return !*w;
}
static void pk_filter(void)
{
    const char *w = pk_find.p ? pk_find.p : "";
    npv = 0;
    for (int i = 0; i < npk; i++) if (has(pk[i].label, w) || has(pk[i].key, w) || has(pk[i].hint, w)) pk_vis[npv++] = i;
    pk_sel = KCLAMP(pk_sel, 0, KMAX(npv - 1, 0));
}

void view_pick(const char *title, const struct pick *items, int n, void (*chosen)(int id, int arg))
{
    npk = KMIN(n, PICK_MAX);
    memcpy(pk, items, sizeof pk[0] * (size_t)npk);
    strlcpy(pk_title, title, sizeof pk_title);
    sb_free(&pk_find);
    pk_sel = pk_top = 0;
    pk_done = chosen;
    pk_on = 1;
    pk_filter();
    view_dirty = 1;
}
int view_picking(void) { return pk_on; }
static void pk_close(void) { pk_on = 0; pk_ax = -(1 << 20); sb_free(&pk_find); view_dirty = 1; }
static void pk_choose(int v)
{
    if (v < 0 || v >= npv) return;
    struct pick p = pk[pk_vis[v]];
    void (*f)(int, int) = pk_done;
    pk_close();
    if (f) f(p.id, p.arg);
}

void view_commands(void)
{
    static struct pick c[64];
    int n = P.cmds ? P.cmds(c, 64) : 0;
    if (pk_on) { pk_close(); return; }
    pk_ax = -(1 << 20);
    if (n) view_pick("Commands", c, n, P.cmd);
}

/* The Window look's list: a rounded panel with a shadow, a search field, rows with an icon and the key or hint at the right; over a dimmed window,
 * or as a drop-down where view_pick_anchor() said */
static void shadow(int x, int y, int w, int h, int r)
{
    for (int k = 3; k >= 1; k--) ui_fill_round(&G, x - k, y - k + 4, w + 2 * k, h + 2 * k, r + k, UI_ARGB(pal_dark ? 34 : 14, 0, 0, 0));
}
static void win_pick(void)
{
    const struct font *f = fo(UI_FONT_BODY), *sm = fo(UI_FONT_SMALL);
    int rh = CH + 10, rows = KMIN(KMAX(npv, 1), PICK_ROWS), drop = pk_ax > -(1 << 19), icons = 0, sh = 46, foot = 30;
    for (int i = 0; i < npk; i++) icons |= pk[i].icon != 0;
    int w = drop ? KMAX(pk_aw, 280) : KMIN(620, win_w - 48), h = sh + 1 + rows * rh + 12 + foot;
    int x = drop ? KCLAMP(pk_ax, -view_left + 8, win_w + view_right - w - 8) : (win_w - w) / 2, y = drop ? pk_ay : view_top + KMAX((area_h - h) / 5, 24);
    if (pk_sel < pk_top) pk_top = pk_sel;
    if (pk_sel >= pk_top + rows) pk_top = pk_sel - rows + 1;
    pk_top = KCLAMP(pk_top, 0, KMAX(npv - rows, 0));
    if (!drop) ui_fill(&G, -view_left, 0, view_left + win_w + view_right, win_h, UI_ARGB(pal_dark ? 140 : 80, 0, 0, 0));
    view_hit(-view_left, 0, view_left + win_w + view_right, win_h, B_PICKBG, 0);      /* a click beside it closes it */
    shadow(x, y, w, h, 12);
    view_round(x, y, w, h, 12, pal_dark ? vc[VC_ELEM] : vc[VC_BG], vc[VC_BORDER]);
    view_hit(x, y, w, h, B_PICKBG, 1);
    char ph[80];                                         /* the search field */
    ksnprintf(ph, sizeof ph, "Search %s", pk_title);
    if (ph[7] >= 'A' && ph[7] <= 'Z') ph[7] = (char)(ph[7] + 32);
    view_icon(VI_SEARCH, x + 16, y + (sh - 16) / 2, 16, vc[VC_MUTED]);
    int fx = x + 44, fy = y + (sh - ui_font_height(f)) / 2;
    if (pk_find.n) ui_text(&G, f, fx, fy, pk_find.p, pk_find.n, vc[VC_TEXT]);
    else ui_text(&G, f, fx, fy, ph, -1, vc[VC_DIM]);
    ui_fill(&G, fx + ui_text_width(f, pk_find.p ? pk_find.p : "", pk_find.n), fy, 2, ui_font_height(f), vc[VC_ACCENT]);
    int ew = ui_text_width(sm, "esc", -1) + 12;
    view_round(x + w - 16 - ew, y + (sh - 20) / 2, ew, 20, 5, 0, vc[VC_BORDER]);
    ui_text_box(&G, sm, (struct ui_rect){ x + w - 16 - ew, y + (sh - 20) / 2, ew, 20 }, "esc", vc[VC_MUTED], UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
    ui_fill(&G, x + 1, y + sh, w - 2, 1, vc[VC_BORDER]);
    int ly = y + sh + 7;
    if (!npv) ui_text_box(&G, f, (struct ui_rect){ x + 20, ly, w - 40, rh }, "Nothing fits", vc[VC_DIM], UI_VALIGN_MIDDLE);
    for (int r = 0; r < rows && pk_top + r < npv; r++) {
        const struct pick *p = &pk[pk_vis[pk_top + r]];
        int on = pk_top + r == pk_sel, yy = ly + r * rh, rx = x + w - 20, tx = x + 20;
        char k[30] = "";
        if (on) view_round(x + 8, yy, w - 16, rh, 8, tinted(VC_FILL, pal_dark ? 0x40 : 0x24), 0);
        if (icons) { view_icon(p->icon, tx, yy + (rh - 16) / 2, 16, on ? vc[VC_ACCENT] : vc[VC_MUTED]); tx += 28; }
        if (p->key[0]) ksnprintf(k, sizeof k, "/%s", p->key);
        if (p->hint[0]) {
            int hw_ = ui_text_width(sm, p->hint, -1);
            ui_text_box(&G, sm, (struct ui_rect){ rx - hw_, yy, hw_, rh }, p->hint, vc[VC_MUTED], UI_VALIGN_MIDDLE);
            rx -= hw_ + 10;
        }
        if (k[0]) {
            int kw = ui_text_width(sm, k, -1) + 12;
            view_round(rx - kw, yy + (rh - 20) / 2, kw, 20, 5, vc[VC_HOVER], 0);
            ui_text_box(&G, sm, (struct ui_rect){ rx - kw, yy + (rh - 20) / 2, kw, 20 }, k, vc[VC_MUTED], UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
            rx -= kw + 10;
        }
        ui_text_box(&G, f, (struct ui_rect){ tx, yy, rx - tx - 8, rh }, p->label, vc[VC_TEXT], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x + 8, yy, w - 16, rh, B_PICK, pk_top + r);
    }
    ui_fill(&G, x + 1, y + h - foot, w - 2, 1, vc[VC_BORDER]);
    ui_text_box(&G, sm, (struct ui_rect){ x + 20, y + h - foot, w - 40, foot }, "\xE2\x86\x91\xE2\x86\x93 move  \xC2\xB7  enter pick  \xC2\xB7  type to search", vc[VC_DIM], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}

static void draw_pick(void)
{
    if (WIN) { win_pick(); return; }
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD);
    int w = KMIN(72 * CW, win_w - 4 * CW), x = (win_w - w) / 2, rows = KMIN(KMAX(npv, 1), PICK_ROWS), h = (rows + 4) * CH, y = area_y + KMAX((area_h - h) / 4, CH);
    if (pk_sel < pk_top) pk_top = pk_sel;
    if (pk_sel >= pk_top + rows) pk_top = pk_sel - rows + 1;
    pk_top = KCLAMP(pk_top, 0, KMAX(npv - rows, 0));
    view_hit(0, 0, win_w, win_h, B_PICKBG, 0);              /* a click beside it closes it */
    ui_fill(&G, x - 2, y - 2, w + 4, h + 4, vc[VC_BG]);
    ui_fill(&G, x, y, w, h, vc[VC_PANEL]);
    ui_frame(&G, x, y, w, h, 1, vc[VC_BORDER]);
    view_hit(x, y, w, h, B_PICKBG, 1);
    ui_text(&G, b, x + 2 * CW, y + CH / 2, pk_title, -1, vc[VC_TEXT]);
    ui_text(&G, f, x + w - 5 * CW, y + CH / 2, "esc", -1, vc[VC_DIM]);
    int fy = y + CH * 3 / 2, fx = x + 2 * CW;                /* what was typed, with the caret */
    if (pk_find.n) ui_text(&G, f, fx, fy, pk_find.p, pk_find.n, vc[VC_TEXT]);
    else ui_text(&G, f, fx + CW, fy, "Search", -1, vc[VC_DIM]);
    ui_fill(&G, fx + ui_text_width(f, pk_find.p ? pk_find.p : "", pk_find.n), fy, CW, CH, vc[VC_TEXT]);
    int ly = y + 3 * CH;
    if (!npv) ui_text(&G, f, x + 2 * CW, ly, "Nothing fits", -1, vc[VC_DIM]);
    for (int r = 0; r < rows && pk_top + r < npv; r++) {
        const struct pick *p = &pk[pk_vis[pk_top + r]];
        int on = pk_top + r == pk_sel, yy = ly + r * CH, rx = x + w - 2 * CW;
        char k[30] = "";
        if (on) ui_fill(&G, x + CW, yy, w - 2 * CW, CH, vc[VC_ACCENT]);
        ui_color fg = on ? vc[VC_BG] : vc[VC_TEXT], dm = on ? vc[VC_BG] : vc[VC_DIM];
        if (p->key[0]) ksnprintf(k, sizeof k, "/%s", p->key);
        const char *right = p->hint[0] ? p->hint : k;
        int rw = ui_text_width(f, right, -1);
        ui_text(&G, f, rx - rw, yy, right, -1, dm);
        ui_text_box(&G, on ? b : f, (struct ui_rect){ x + 2 * CW, yy, rx - rw - 2 * CW - x - 2 * CW, CH }, p->label, fg, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x + CW, yy, w - 2 * CW, CH, B_PICK, pk_top + r);
    }
}

/* "/" at the start of the input: the commands whose key begins with what follows it, over the input */
static int sl_sel;
static struct pick sl[24];
static int sl_n(void)
{
    static struct pick all[64];
    int n = 0, k;
    if (pk_on || !P.cmds || in.n < 1 || in.p[0] != '/' || in.n > 24) return 0;
    for (int i = 1; i < in.n; i++) if (in.p[i] == ' ' || in.p[i] == '\n') return 0;
    k = P.cmds(all, 64);
    for (int i = 0; i < k && n < (int)KARRAY_SIZE(sl); i++)
        if (all[i].key[0] && !strncmp(all[i].key, in.p + 1, (size_t)(in.n - 1))) sl[n++] = all[i];
    sl_sel = KCLAMP(sl_sel, 0, KMAX(n - 1, 0));
    return n;
}
static void draw_slash(void)
{
    int n = sl_n();
    if (!n) return;
    if (WIN) {                                           /* a rounded list over the composer */
        const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD);
        int rh = CH + 8, rows = KMIN(n, 10), h = rows * rh + 12, y = box.y - h - 8, x = box.x, w = box.w, top = KCLAMP(sl_sel - rows + 1, 0, n - rows);
        shadow(x, y, w, h, 12);
        view_round(x, y, w, h, 12, pal_dark ? vc[VC_ELEM] : vc[VC_BG], vc[VC_BORDER]);
        for (int r = 0; r < rows; r++) {
            const struct pick *p = &sl[top + r];
            int yy = y + 6 + r * rh, on = top + r == sl_sel, tx = x + 18;
            char k[30];
            ksnprintf(k, sizeof k, "/%s", p->key);
            if (on) view_round(x + 6, yy, w - 12, rh, 8, tinted(VC_FILL, pal_dark ? 0x40 : 0x24), 0);
            if (p->icon) { view_icon(p->icon, tx, yy + (rh - 16) / 2, 16, on ? vc[VC_ACCENT] : vc[VC_MUTED]); tx += 28; }
            ui_text_box(&G, b, (struct ui_rect){ tx, yy, 120, rh }, k, vc[VC_TEXT], UI_VALIGN_MIDDLE);
            ui_text_box(&G, f, (struct ui_rect){ tx + 130, yy, x + w - tx - 150, rh }, p->label, vc[VC_MUTED], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            view_hit(x + 6, yy, w - 12, rh, B_SLASH, top + r);
        }
        return;
    }
    const struct font *f = fo(UI_FONT_BODY), *b = fo(UI_FONT_BOLD);
    int rows = KMIN(n, 10), h = rows * CH + CH, y = box.y - h, x = box.x, w = box.w, top = KCLAMP(sl_sel - rows + 1, 0, n - rows);
    ui_fill(&G, x, y, w, h, vc[VC_PANEL]);
    ui_frame(&G, x, y, w, h, 1, vc[VC_BORDER]);
    for (int r = 0; r < rows; r++) {
        const struct pick *p = &sl[top + r];
        int yy = y + CH / 2 + r * CH, on = top + r == sl_sel;
        char k[30];
        ksnprintf(k, sizeof k, "/%s", p->key);
        if (on) ui_fill(&G, x + CW, yy, w - 2 * CW, CH, vc[VC_ACCENT]);
        ui_text(&G, on ? b : f, x + 2 * CW, yy, k, -1, on ? vc[VC_BG] : vc[VC_TEXT]);
        ui_text_box(&G, f, (struct ui_rect){ x + 16 * CW, yy, w - 18 * CW, CH }, p->label, on ? vc[VC_BG] : vc[VC_DIM], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x + CW, yy, w - 2 * CW, CH, B_SLASH, top + r);
    }
}
static void slash_run(int i)
{
    if (i < 0 || i >= sl_n()) return;
    struct pick p = sl[i];
    sb_free(&in);
    in_car = in_sel = in_top = 0;
    sl_sel = 0;
    if (P.cmd) P.cmd(p.id, p.arg);
    view_dirty = 1;
}

static void draw_hint(int y)
{
    const struct font *f = fo(WIN ? UI_FONT_SMALL : UI_FONT_BODY), *b = fo(WIN ? UI_FONT_SMALL : UI_FONT_BOLD);
    int x = WIN ? view_col_x + 6 : PAD, r = WIN ? view_col_x + view_col_w - 6 : win_w - PAD;
    if (talk_busy) {
        char doing[120] = "", t[200];
        unsigned s = (unsigned)((clock_ms() - talk_since) / 1000);
        talk_doing(doing, sizeof doing);
        int st = talk_steps(), l = ksnprintf(t, sizeof t, "%s", doing[0] ? doing : talk_quiet ? "Thinking" : "Writing");
        if (s >= 60) l += ksnprintf(t + l, sizeof t - (size_t)l, " \xC2\xB7 %u:%02u", s / 60, s % 60);
        else if (s >= 1) l += ksnprintf(t + l, sizeof t - (size_t)l, " \xC2\xB7 %u s", s);
        if (st) ksnprintf(t + l, sizeof t - (size_t)l, " \xC2\xB7 step %d", st + 1);
        if (WIN) gui_spinner(&G, x, y + (CH - 14) / 2, 14, view_agent_col(), (int)(clock_ms() / 100 % 8));
        else ui_text(&G, f, x, y, view_spinner(), -1, view_agent_col());
        x += WIN ? 22 : 2 * CW;
        int tw = KMIN(ui_text_width(f, t, -1), (r - x) / 2);
        ui_text_box(&G, f, (struct ui_rect){ x, y, tw, CH }, t, vc[VC_MUTED], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        x += tw + 2 * CW;
        if (thought.n) {
            const char *k = think_shown ? "hide thinking" : "show thinking";
            int kw = view_button_w(k, 2);
            if (x + kw < r - 30 * CW) { view_button(x, y, kw, CH, k, B_THINK, 0, 2); x += kw + 2 * CW; }
        }
    }
    static const char *const keys[][2] = { { "tab", " agents" }, { "ctrl+p", " commands" }, { "esc", " interrupt" } };
    int n = talk_busy ? 3 : 2, kw = 0;
    int warn = talk_busy && esc_t && clock_ms() - esc_t < 2000;
    if (warn) {
        static const char w[] = "esc again to interrupt";
        int ww = ui_text_width(b, w, -1);
        ui_text(&G, b, r - ww, y, w, -1, vc[VC_WARN]);
        return;
    }
    for (int i = 0; i < n; i++) kw += ui_text_width(b, keys[i][0], -1) + ui_text_width(f, keys[i][1], -1) + (i ? 3 * CW : 0);
    if (r - kw < x) return;
    for (int i = 0, k = r - kw; i < n; i++) {
        if (i) { ui_text(&G, f, k + CW, y, "\xC2\xB7", -1, vc[VC_DIM]); k += 3 * CW; }
        ui_text(&G, b, k, y, keys[i][0], -1, vc[VC_TEXT]);
        k += ui_text_width(b, keys[i][0], -1);
        ui_text(&G, f, k, y, keys[i][1], -1, vc[VC_DIM]);
        k += ui_text_width(f, keys[i][1], -1);
    }
}

int view_plain;
void view_draw(ui_gc *g)
{
    static int laid = -1;
    if (view_plain) view_look = LOOK_WINDOW;                 /* the Help chat: the account's accent and light or dark, as the toolkit's */
    palette();
    cells();
    if (view_plain && P.plain) { P.plain(g); return; }
    if (laid != view_look) {                                 /* other fonts, other lines: everything is laid out again */
        for (int i = 0; i < nmsg; i++) { msgs[i].lay_w = 0; if (msgs[i].th) msgs[i].th->lay_w = 0; }
        over_m.lay_w = 0;
        laid = view_look;
    }
    G = *g;
    G.ox += view_left;                                       /* the talk's own coordinates: the program's sidebars stand at x < 0 and x >= win_w */
    if (copied != -1 && clock_ms() - copied_t > 1500) copied = -1;
    if (cmd_copied >= 0 && clock_ms() - copied_t > 1500) cmd_copied = -1;
    nhits = 0;
    tip[0] = 0;
    ui_fill(&G, 0, 0, win_w, win_h, vc[VC_BG]);

    int hint_y;
    if (WIN) {                                               /* the reading column, and the composer in it */
        view_col_w = KMAX(KMIN(win_w - 2 * PAD - SBW, 820), 200);
        view_col_x = KMAX((win_w - SBW - view_col_w) / 2, PAD);
        hint_y = win_h - CH - 6;
        in_r = (struct ui_rect){ view_col_x + 16, 0, view_col_w - 32, 0 };
        in_layout();
        in_r.h = KCLAMP(nil, 1, IN_MAXL) * CH;
        box = (struct ui_rect){ view_col_x, 0, view_col_w, in_r.h + 14 + 8 + BAR_H + 8 };
        box.y = hint_y - 4 - box.h;
        in_r.y = box.y + 14;
    } else {
        view_col_x = PAD;
        view_col_w = win_w - 2 * PAD - SBW;
        hint_y = win_h - CH - CH / 2;
        in_r = (struct ui_rect){ PAD + IND, 0, win_w - 2 * PAD - 2 * IND, 0 };
        in_layout();
        in_r.h = KCLAMP(nil, 1, IN_MAXL) * CH;
        box = (struct ui_rect){ PAD, 0, win_w - 2 * PAD, in_r.h + CH + CH * 3 / 2 };
        box.y = hint_y - CH / 2 - box.h;
        in_r.y = box.y + CH / 2;
    }

    view_top = 0;
    if (OVER && WIN) {                                       /* a text or a picture in place of the messages: the way back over it */
        static const char bk[] = "\xE2\x86\x90  Back";
        int bw = view_button_w(bk, 0), y = 12;
        int cw = over_text && !over_pic ? view_button_w(copied == -2 ? "Copied" : "Copy", 0) : 0;
        view_button(view_col_x, y, bw, view_bh, bk, B_BACK, 0, 0);
        if (cw) view_button(view_col_x + view_col_w - cw, y, cw, view_bh, copied == -2 ? "Copied" : "Copy", B_OVERCOPY, 0, 0);
        ui_text_box(&G, fo(UI_FONT_BOLD), (struct ui_rect){ view_col_x + bw + 14, y, view_col_w - bw - 28 - cw, view_bh }, over_title, vc[VC_TEXT], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_top = y + view_bh + 12;
        ui_fill(&G, 0, view_top - 1, win_w, 1, vc[VC_BORDER]);
    } else if (OVER) {
        const char *bk = "\xE2\x86\x90 back";
        int bw = view_button_w(bk, 2);
        const char *cl = copied == -2 ? "copied" : "copy";
        int cw = over_text && !over_pic ? view_button_w(cl, 2) : 0;
        view_button(PAD, CH / 2, bw, CH, bk, B_BACK, 0, 2);
        if (cw) view_button(win_w - PAD - cw, CH / 2, cw, CH, cl, B_OVERCOPY, 0, 2);
        ui_text_box(&G, fo(UI_FONT_BOLD), (struct ui_rect){ PAD + bw + 2 * CW, CH / 2, win_w - 2 * PAD - bw - 4 * CW - cw, CH }, over_title, vc[VC_TEXT], UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_top = 2 * CH;
        ui_fill(&G, 0, view_top - 1, win_w, 1, vc[VC_BORDER]);
    } else if (P.head) view_top = P.head(0);

    int top = draw_tools(box.y - (WIN ? 8 : CH / 2)) - CH / 4;
    area_y = view_top;
    area_h = KMAX(top - area_y, 20);
    draw_messages();
    draw_input();
    draw_hint(hint_y);
    if (P.side) P.side();
    draw_slash();
    if (pk_on) draw_pick();
    if (tip[0] && !pk_on) {                                  /* the tooltip, over everything */
        const struct font *sm = fo(UI_FONT_SMALL);
        int tw = ui_text_width(sm, tip, -1) + 16, th = ui_font_height(sm) + 10, tx = KCLAMP(tip_x - tw / 2, -view_left + 4, win_w + view_right - tw - 4), ty = tip_y - th - 6;
        view_round(tx, ty, tw, th, 6, ui_tint(UI_T_TIP), 0);
        ui_text_box(&G, sm, (struct ui_rect){ tx, ty, tw, th }, tip, ui_tint(UI_T_TIP_TEXT), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
    }

    static int marks = -1, last[512][6], nlast;              /* chat.marks=1: the tests find the buttons in the log, in the window's coordinates */
    if (marks < 0) marks = kcmdline_has("chat.marks");
    for (int i = 0; marks && i < nhits; i++) {
        int v[6] = { hits[i].id, hits[i].arg, hits[i].r.x + view_left, hits[i].r.y, hits[i].r.w, hits[i].r.h };
        if (i < nlast && !memcmp(last[i], v, sizeof v)) continue;
        memcpy(last[i], v, sizeof v);
        if (v[0] != B_MSGS && v[0] != B_BAR) klog(KLOG_INFO, "%s: at %d/%d %d,%d,%d,%d", P.tag, v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    nlast = nhits;
}

int view_animating(void) { return talk_busy || copied != -1 || cmd_copied >= 0; }      /* the spinner goes round while it answers */
void view_agent_toggle(void) { talk_agent = !talk_agent; talk_save(0); view_dirty = 1; }
int view_bg;                                                 /* the loaded talk is not the one shown (another session works): it moves nothing on the screen */
void view_bottom(void) { if (view_bg) return; view_over(0, 0, 0); stick = 1; }
void view_vars(void (*var)(void *p, size_t n)) { var(&in, sizeof in); var(&in_car, sizeof in_car); var(&in_sel, sizeof in_sel); }
void view_switched(void)
{
    view_over(0, 0, 0);
    stick = 1;
    sel_msg = -1;
    drag = 0;
    in_top = 0;
    pk_on = 0;
    note[0] = 0;
    view_dirty = 1;
}
void view_diff(const char *title, const struct sb *text) { view_over(title, text, 0); over_diff = 1; }
void view_output(const char *title, const struct sb *text) { view_over(title, text, 0); over_diff = 2; }
void view_over(const char *title, const struct sb *text, const struct image *pic)
{
    if (view_bg) return;
    over_diff = 0;
    strlcpy(over_title, title ? title : "", sizeof over_title);
    over_m.lay_w = 0;                                       /* another text of the same length must not keep the layout */
    over_text = text;
    over_pic = pic;
    scroll = 0;
    stick = !OVER;
    view_dirty = 1;
}
const void *view_over_is(void) { return over_pic ? (const void *)over_pic : over_text; }
void view_say(const char *t) { if (view_bg) return; strlcpy(note, t, sizeof note); view_dirty = 1; }

/* ------------------------------------------------------------ mouse and keys */
static void copy_sel(void)
{
    if (in_car != in_sel) ui_clipboard_set(in.p + KMIN(in_car, in_sel), (size_t)(KMAX(in_car, in_sel) - KMIN(in_car, in_sel)));
    else if (sel_msg >= 0 && sel_msg < nmsg && sel_a != sel_b && KMAX(sel_a, sel_b) <= msgs[sel_msg].t.n)
        ui_clipboard_set(msgs[sel_msg].t.p + KMIN(sel_a, sel_b), (size_t)(KMAX(sel_a, sel_b) - KMIN(sel_a, sel_b)));
}

static void paste(void)
{
    int n = ui_clipboard_get(0, 0);
    if (n > 256 * 1024) view_say("The text in the clipboard is too long: at most 256 KB can be sent.");
    char *b = n > 0 && n <= 256 * 1024 ? kmalloc((size_t)n + 1) : 0;
    if (!b) return;
    ui_clipboard_get(b, (size_t)n + 1);
    in_replace(b, n);
    kmfree(b);
}

static void send(void)
{
    if (P.take && in.n && P.take(in.p, in.n)) {             /* the words were for the program itself */
        struct sb s = in;
        memset(&in, 0, sizeof in);
        in_car = in_sel = in_top = 0;
        sb_free(&s);
        view_dirty = 1;
        return;
    }
    if (talk_busy && !talk_can_join()) return;
    if (view_plain && !in.n) return;
    if (view_plain && P.sent) P.sent();
    note[0] = 0;
    struct sb s = in;
    memset(&in, 0, sizeof in);
    in_car = in_sel = in_top = 0;
    talk_send(s.p ? s.p : "", s.n);
    sb_free(&s);
    sel_msg = -1;
    view_dirty = 1;
}

static void press(int id, int arg)
{
    view_say("");
    if (P.press && P.press(id, arg)) { }
    else if (id == B_SEND) send();
    else if (id == B_STOP) talk_stop();
    else if (id == B_BACK) view_over(0, 0, 0);
    else if (id == B_AGENT) view_agent_toggle();
    else if (id == B_SEG) { if (arg != talk_agent) view_agent_toggle(); }
    else if (id == B_PANEL) panel_toggle();
    else if (id == B_PICK) pk_choose(arg);
    else if (id == B_PICKBG && !arg) pk_close();
    else if (id == B_SLASH) slash_run(arg);
    else if ((id == B_STEP || id == B_OUTPUT) && arg < nmsg && msgs[arg].lk && msgs[arg].lk->show.n && !msgs[arg].lk->npic) msgs[arg].exp = !msgs[arg].exp;
    else if ((id == B_STEP || id == B_STEPALL) && arg < nmsg && msgs[arg].lk && (msgs[arg].lk->show.n || msgs[arg].lk->npic)) {
        static struct sb step_text;                          /* a copy: the message may go while it is shown */
        struct look *k = msgs[arg].lk;
        sb_free(&step_text);
        sb_put(&step_text, k->show.p, k->show.n);
        if (msgs[arg].cmd.n && !k->npic) view_output(k->title, &step_text);
        else view_over(k->title, &step_text, k->npic && k->pic[k->npic - 1].pic.px ? &k->pic[k->npic - 1].pic : 0);
    }
    else if (id == B_CMDCOPY && arg < nmsg && msgs[arg].cmd.n) {
        ui_clipboard_set(msgs[arg].cmd.p, (size_t)msgs[arg].cmd.n);
        cmd_copied = arg;
        copied_t = clock_ms();
    }
    else if (id == B_OVERCOPY && over_text && over_text->n) {
        ui_clipboard_set(over_text->p, (size_t)over_text->n);
        copied = -2;
        copied_t = clock_ms();
    }
    else if (id == B_NEW) { sel_msg = -1; talk_new(); }
    else if (id == B_AGAIN) talk_again();
    else if (id == B_GOON) talk_go_on();
    else if (id == B_FOLD && arg < nmsg) msgs[arg].open = !msgs[arg].open;
    else if (id == B_THOUGHT && arg < nmsg) msgs[arg].th_open = !msgs[arg].th_open;
    else if (id == B_THINK) { think_shown = !think_shown; talk_save(0); }
    else if (id == B_COPY && arg < nmsg) {
        ui_clipboard_set(msgs[arg].t.p ? msgs[arg].t.p : "", (size_t)msgs[arg].t.n);
        copied = arg;
        copied_t = clock_ms();
    }
    view_dirty = 1;
}

static int msg_off(int i, int x, int y)
{
    int my = msg_top(i);
    message(i, my, view_col_w, 0);                          /* where its text stands: org_x, org_dy */
    return off_at(&msgs[i], x - org_x[i], y - my - org_dy[i]);
}

void view_mouse(int kind, int x, int y, int button_, int clicks, int mods)
{
    int id = B_NONE, arg = 0, lh = CH;
    if (view_plain && P.plain_mouse) { P.plain_mouse(kind, x, y); return; }
    if (kind != 4) x -= view_left;                          /* the talk's coordinates */
    view_mx = kind == 4 ? -(1 << 20) : x;
    view_my = y;
    for (int i = 0; i < nhits && kind != 4; i++) {
        struct ui_rect *r = &hits[i].r;
        if (x < r->x || y < r->y || x >= r->x + r->w || y >= r->y + r->h) continue;
        int in_area = hits[i].id == B_MSGS || hits[i].id == B_COPY || hits[i].id == B_AGAIN || hits[i].id == B_STEP || hits[i].id == B_STEPALL || hits[i].id == B_GOON || hits[i].id == B_FOLD || hits[i].id == B_THOUGHT ||
                      hits[i].id == B_CMDCOPY || hits[i].id == B_OUTPUT;
        if (in_area && (y < area_y || y >= area_y + area_h)) continue;
        id = hits[i].id;
        arg = hits[i].arg;
    }
    if (pk_on && id != B_PICK && id != B_PICKBG) { id = B_PICKBG; arg = 0; }    /* the list is over everything */
    if (id != hot_id || arg != hot_arg) { hot_id = id; hot_arg = arg; view_dirty = 1; }
    if (kind == 3 && id == B_PICK) pk_sel = arg;
    if (kind == 3 && id == B_SLASH) sl_sel = arg;
    if (kind == 3 && drag) {
        if (drag == B_INPUT) in_car = in_at(in_top + (y - in_r.y) / lh, x - in_r.x);
        else if (drag == B_MSGS && sel_msg >= 0 && sel_msg < nmsg) {
            if (y < area_y) { scroll -= 20; stick = 0; }
            if (y > area_y + area_h) scroll += 20;
            sel_b = msg_off(sel_msg, x, y);
        } else if (drag == B_BAR) {
            int max = KMAX(doc_h - area_h, 1), th = KMAX(area_h * area_h / KMAX(doc_h, 1), 28);
            scroll = KCLAMP((int)((int64_t)(y - bar_grab - area_y) * max / KMAX(area_h - th, 1)), 0, max);
            stick = scroll >= max;
        }
        view_dirty = 1;
        return;
    }
    if (kind == 2 && button_ == 1) {
        int d = down_id, da = down_arg;
        drag = down_id = 0;
        view_dirty = 1;
        if (d && d == id && da == arg && d != B_INPUT && d != B_MSGS && d != B_BAR) press(d, da);
        return;
    }
    if (kind != 1 || button_ != 1) return;
    down_id = id;
    down_arg = arg;
    view_dirty = 1;
    if (id == B_INPUT) {
        in_car = in_at(in_top + (KMAX(y - in_r.y, 0)) / lh, x - in_r.x);
        if (!(mods & MOD_SHIFT)) in_sel = in_car;
        if (clicks == 2) { in_sel = step_word(in_car, -1); in_car = step_word(in_sel, 1); }
        if (clicks == 3) { in_sel = 0; in_car = in.n; }
        sel_msg = -1;
        drag = B_INPUT;
    } else if (id == B_MSGS) {
        sel_msg = arg;
        sel_a = sel_b = msg_off(arg, x, y);
        if (clicks == 3) { sel_a = 0; sel_b = msgs[arg].t.n; }
        in_sel = in_car;
        drag = B_MSGS;
    } else if (id == B_BAR) {
        int max = KMAX(doc_h - area_h, 1), th = KMAX(area_h * area_h / KMAX(doc_h, 1), 28), ty = area_y + (int)((int64_t)(area_h - th) * scroll / max);
        bar_grab = y >= ty && y < ty + th ? y - ty : th / 2;
        drag = B_BAR;
        view_mouse(3, x, y, 0, 0, 0);
    } else if (!id) sel_msg = -1;
}

static void scroll_by(int d)
{
    int max = KMAX(doc_h - area_h, 0);
    scroll = KCLAMP(scroll + d, 0, max);
    stick = scroll >= max;
    view_dirty = 1;
}

void view_send(void) { send(); }

void view_wheel(int x, int y, int dy)
{
    if (view_plain && P.plain_wheel) { P.plain_wheel(dy); return; }
    if (hot_id == B_INPUT && nil > IN_MAXL) { in_top -= dy; in_top = KCLAMP(in_top, 0, KMAX(nil - IN_MAXL, 0)); }
    (void)x; (void)y;
    if (pk_on) { pk_sel = KCLAMP(pk_sel - dy, 0, KMAX(npv - 1, 0)); view_dirty = 1; return; }
    if (P.wheel && P.wheel(dy)) return;
    scroll_by(-dy * 60);
}

static void pick_key(uint32_t code, uint32_t mods, uint32_t ch)      /* the list has the keyboard */
{
    int ctrl = (mods & MOD_CTRL) != 0;
    if (code == KEY_ESC || (ctrl && code == KEY_P)) { pk_close(); return; }
    if (code == KEY_ENTER || code == KEY_KPENTER) { pk_choose(pk_sel); return; }
    if (code == KEY_UP) { pk_sel = KMAX(pk_sel - 1, 0); return; }
    if (code == KEY_DOWN || code == KEY_TAB) { pk_sel = KMIN(pk_sel + 1, KMAX(npv - 1, 0)); return; }
    if (code == KEY_PAGEUP) { pk_sel = KMAX(pk_sel - PICK_ROWS, 0); return; }
    if (code == KEY_PAGEDOWN) { pk_sel = KMIN(pk_sel + PICK_ROWS, KMAX(npv - 1, 0)); return; }
    if (code == KEY_BACKSPACE) { if (pk_find.n) { do pk_find.n--; while (pk_find.n && ((uint8_t)pk_find.p[pk_find.n] & 0xC0) == 0x80); pk_find.p[pk_find.n] = 0; } pk_filter(); return; }
    if (ch >= 32 && ch != 0x7F && !ctrl && !(mods & (MOD_LALT | MOD_GUI)) && pk_find.n < 60) {
        char u[4];
        sb_put(&pk_find, u, utf8_encode(ch, u));
        pk_sel = 0;
        pk_filter();
    }
}

void view_key(uint32_t code, uint32_t mods, uint32_t ch)
{
    int ctrl = (mods & MOD_CTRL) != 0, shift = (mods & MOD_SHIFT) != 0, c = in_car, l = in_line(c), sn;
    view_dirty = 1;
    if (pk_on) { pick_key(code, mods, ch); return; }
    if (view_plain && (code == KEY_TAB || code == KEY_PAGEUP || code == KEY_PAGEDOWN || (ctrl && code == KEY_P))) {      /* the Help chat: no commands, no Plan */
        if (code == KEY_PAGEUP || code == KEY_PAGEDOWN) { if (P.plain_wheel) P.plain_wheel(code == KEY_PAGEUP ? 5 : -5); }
        return;
    }
    if (ctrl && code == KEY_P && !(mods & MOD_RALT)) { view_commands(); return; }
    if ((sn = sl_n())) {                                     /* "/" offers the commands */
        if (code == KEY_UP) { sl_sel = KMAX(sl_sel - 1, 0); return; }
        if (code == KEY_DOWN) { sl_sel = KMIN(sl_sel + 1, sn - 1); return; }
        if (code == KEY_TAB) {                               /* the whole name */
            sb_free(&in);
            sb_fmt(&in, "/%s", sl[sl_sel].key);
            in_car = in_sel = in.n;
            return;
        }
        if ((code == KEY_ENTER || code == KEY_KPENTER) && !shift && !ctrl) { slash_run(sl_sel); return; }
        if (code == KEY_ESC) { sb_free(&in); in_car = in_sel = 0; return; }
    }
    switch (code) {
    case KEY_ENTER: case KEY_KPENTER:
        if (shift || ctrl) in_replace("\n", 1);
        else if (!in.n && !npend && P.enter && P.enter()) { }
        else send();
        return;
    case KEY_BACKSPACE:
        if (in_car == in_sel) in_sel = ctrl ? step_word(c, -1) : step(c, -1);
        in_replace("", 0);
        return;
    case KEY_DELETE:
        if (in_car == in_sel) in_sel = ctrl ? step_word(c, 1) : step(c, 1);
        in_replace("", 0);
        return;
    case KEY_LEFT:  c = in_car != in_sel && !shift ? KMIN(in_car, in_sel) : ctrl ? step_word(c, -1) : step(c, -1); break;
    case KEY_RIGHT: c = in_car != in_sel && !shift ? KMAX(in_car, in_sel) : ctrl ? step_word(c, 1) : step(c, 1); break;
    case KEY_HOME:  c = ctrl ? 0 : il[l]; break;
    case KEY_END:   c = ctrl ? in.n : in_at(l, 1 << 20); break;
    case KEY_UP:    if (l) c = in_at(l - 1, in_x(c)); else c = 0; break;
    case KEY_DOWN:  if (l + 1 < nil) c = in_at(l + 1, in_x(c)); else c = in.n; break;
    case KEY_PAGEUP:   scroll_by(-(area_h - 40)); return;
    case KEY_PAGEDOWN: scroll_by(area_h - 40); return;
    case KEY_TAB: view_agent_toggle(); return;               /* Build or Plan */
    case KEY_ESC:
        if (OVER) { view_over(0, 0, 0); return; }
        if (talk_busy) {                                     /* twice, as in a terminal: once only says so */
            if (esc_t && clock_ms() - esc_t < 2000) { esc_t = 0; press(B_STOP, 0); }
            else esc_t = clock_ms();
            return;
        }
        if (in_car != in_sel || sel_msg >= 0) { in_sel = in_car; sel_msg = -1; return; }
        if (!in.n && P.away) P.away();
        return;
    default:
        if (ctrl && !(mods & MOD_RALT)) {
            if (code == KEY_A) { in_sel = 0; in_car = in.n; }
            else if (code == KEY_C) copy_sel();
            else if (code == KEY_X) { copy_sel(); if (in_car != in_sel) in_replace("", 0); }
            else if (code == KEY_V) paste();
            return;
        }
        if (ch >= 32 && ch != 0x7F && !(mods & (MOD_LALT | MOD_GUI))) {
            char u[4];
            in_replace(u, utf8_encode(ch, u));
            sel_msg = -1;
        }
        return;
    }
    in_car = c;
    if (!shift) in_sel = c;
}

/* ------------------------------------------------------------ fonts and colours */
void view_theme(void)                           /* Settings writes /etc/devios/ui.conf: read again when it differs */
{
    static char *was;
    static size_t wn;
    char *d = 0;
    size_t n = 0;
    if (vfs_read_all("/etc/devios/ui.conf", (void **)&d, &n, 4096)) return;
    if (was && n == wn && !memcmp(was, d, n)) { kmfree(d); return; }
    kmfree(was);
    was = d;
    wn = n;
    ui_theme_init();
    view_dirty = 1;
}

void view_init(void)
{
    view_look_read();
    ui_theme_init();
    view_theme();
    ui_fonts_load();
    palette();
    cells();
    for (int r = 1; r <= 18; r++) gfx_corner(r);
    gfx_icons_init();
}
