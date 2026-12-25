/* chat_view.c -- the chat's panel (chat.h), drawn with the desktop toolkit's own drawing, fonts and colours
 * (lib/ui/ui_gfx.c, ui_app.c).  The window itself is /dev/dvsession's (the bubble's slide needs that), which
 * the toolkit's widgets have no backend for; so the few controls here are drawn and hit-tested in one place:
 * view_render() draws and notes what is where (hits[]), the mouse looks it up.
 *
 * An answer is Markdown as models write it: bold, code, headings, lists, quotes, tables and code blocks are
 * laid out into runs of text (one font, one line), which also carry the place in the source, so text can be
 * selected and copied. */
#include "chat.h"

#define PAD     VIEW_PAD
#define HEAD_H  46
#define BTN_H   32
#define GAP     14
#define IN_MAXL 7                       /* the input grows to this many lines */
#define SBW     10

enum { K_TEXT, K_DIM, K_HEAD, K_CODE, K_BOX, K_RULE, K_DOT, K_BAR };

int win_w = 620, win_h = 720, view_top = HEAD_H;
int view_dirty = 1;
struct sb in;
int in_car, in_sel, win_focus_on;

ui_gc view_gc;
#define G view_gc
static struct { struct ui_rect r; int id, arg; } hits[128];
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

static const struct font *fo(int role) { return ui_font(role); }
static ui_color dim(void) { return ui_color_of(UI_C_TEXT_DIM); }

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
        r->y = L->y + ui_font_ascent(b) - ui_font_ascent(f);  /* on one line, also the taller mono font */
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
    int n = m->t.n, body = ui_font_height(fo(UI_FONT_BODY)) + 3, code_at = -1, code_y = 0, md = m->who == W_CHAT, raw = m == &over_m;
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
            if (code_at < 0) { code_at = m->nruns; code_y = L->y; L->y += 8; }
            else { L->y += 8; deco(L, code_at, K_BOX, 0, code_y, w, L->y - code_y); L->y += 6; code_at = -1; }
        } else if (raw) code_line(L, i, e, 0);
        else if (code_at >= 0) code_line(L, i, e, 10);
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
            int in_ = KMIN((s - i) / 2, 4) * 14, k = s;
            if (t[s] == '>') {
                for (k = s + 1; k < e && t[k] == ' '; k++) { }
                L->x = L->x0 = L->brk_x = 14;
                int y0 = L->y;
                words(L, k, e, UI_FONT_BODY, K_DIM, 1);
                L->y += body;
                deco(L, m->nruns, K_BAR, 0, y0, 3, L->y - y0);
                i = next;
                continue;
            }
            if ((t[s] == '-' || t[s] == '*' || t[s] == '+') && s + 1 < e && t[s + 1] == ' ') {
                deco(L, m->nruns, K_DOT, in_ + 6, L->y + body / 2 - 3, 5, 5);
                L->x = L->x0 = L->brk_x = in_ + 20;
                L->line = L->brk = m->nruns;
                for (k = s + 1; k < e && t[k] == ' '; k++) { }
            } else {
                while (k < e && k_isdigit((uint8_t)t[k])) k++;
                if (k > s && k - s < 4 && k + 1 < e && (t[k] == '.' || t[k] == ')') && t[k + 1] == ' ') {
                    L->x0 = in_ + 26;
                    struct run *r = run_add(m);
                    if (r) *r = (struct run){ in_ + 2, L->y, 20, body - 3, s, k + 1 - s, UI_FONT_BODY, K_DIM };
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
        ui_color c = r->kind == K_DIM ? dim() : text;
        if (r->kind == K_BOX) {
            ui_fill_round(&G, x + r->x, ry, r->w, r->h, UI_CTRL_R, ui_color_of(UI_C_SURFACE));
            ui_frame_round(&G, x + r->x, ry, r->w, r->h, UI_CTRL_R, 1, ui_color_of(UI_C_BORDER));
            continue;
        }
        if (r->kind == K_RULE || r->kind == K_BAR) { ui_fill(&G, x + r->x, ry, r->w, r->h, ui_color_of(r->kind == K_BAR ? UI_C_ACCENT : UI_C_BORDER)); continue; }
        if (r->kind == K_DOT) { ui_fill_round(&G, x + r->x, ry, r->w, r->h, 2, ui_color_of(UI_C_ACCENT)); continue; }
        if (r->kind == K_CODE) ui_fill(&G, x + r->x, ry, r->w, r->h, ui_color_of(UI_C_RAISED));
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

static int in_w(void) { return in_r.w - 22; }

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
void view_button(int x, int y, int w, int h, const char *label, int id, int arg, int style)   /* style: 0 plain, 1 accent, 2 a link */
{
    int hot = hot_id == id && hot_arg == arg, press = hot && down_id == id;
    const struct font *f = fo(style == 2 ? UI_FONT_SMALL : UI_FONT_BODY);
    ui_color own = P.colour ? P.colour(id) : 0, bg = own ? own : ui_color_of(style == 1 ? UI_C_ACCENT : UI_C_RAISED);
    int light = own && ((own >> 16 & 255) * 3 + (own >> 8 & 255) * 6 + (own & 255)) > 1500;      /* black words on it, else white ones */
    if (style != 2) {
        ui_fill_round(&G, x, y, w, h, UI_CTRL_R, bg);
        if (!style) ui_frame_round(&G, x, y, w, h, UI_CTRL_R, 1, ui_color_of(UI_C_BORDER));
    }
    if (hot && (style != 2 || press)) ui_fill_round(&G, x, y, w, h, UI_CTRL_R, press ? UI_ARGB(40, 0, 0, 0) : UI_ARGB(28, 255, 255, 255));
    ui_text_box(&G, f, (struct ui_rect){ x, y, w, h }, label,
                own && style != 2 ? (light ? UI_HEX(0x101010) : UI_HEX(0xFFFFFF)) : own ? own : style == 1 ? ui_color_of(UI_C_ACCENT_TEXT) : style == 2 && !hot ? dim() : style == 2 ? ui_color_of(UI_C_LINK) : ui_color_of(UI_C_TEXT),
                UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y, w, h, id, arg);
}

int view_button_w(const char *label, int style) { return ui_text_width(fo(style == 2 ? UI_FONT_SMALL : UI_FONT_BODY), label, -1) + (style == 2 ? 12 : 28); }

/* what went along with a question, a line each, over its words */
#define ATT_H 22
static int att_w(const struct msg *m)
{
    int w = 0;
    for (int i = 0; i < m->natt; i++) w = KMAX(w, 22 + ui_text_width(fo(UI_FONT_SMALL), m->att[i].name, -1));
    return KMIN(w, win_w * 3 / 5);
}

static int you_w(struct msg *m) { return KMAX(runs_right(m), att_w(m)) + 24; }

/* Small lines that are lookups, FOLD_MIN or more of them in a row, are one line until the owner opens it.  Returns the first of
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
static int is_fold(int i) { return i >= 0 && i < nmsg && msgs[i].who == W_LOOK && P.tools_fold && msgs[i].t.p && !(msgs[i].lk && msgs[i].lk->npic) && (over_with[i] || P.tools_fold(msgs[i].t.p)); }
static int fold(int i, int *n)
{
    int a = i, e = i;
    if (!is_fold(i)) return -1;
    while (is_fold(a - 1)) a--;
    while (is_fold(e + 1)) e++;
    *n = e + 1 - a;
    return *n < FOLD_MIN ? -1 : a;
}

/* What it thought before message m: one line with its beginning, all of it when the owner has clicked on it */
static int old_thought(struct msg *m, int i, int x, int y, int w, int draw)
{
    if (!m->th) return 0;
    const struct font *f = fo(UI_FONT_SMALL);
    int h = 20, hot = hot_id == B_THOUGHT && hot_arg == i;
    if (draw) {
        char t[300], b[220];
        int n = 0;
        for (const char *p = m->th->t.p; *p && n < (int)sizeof b - 1; p++) b[n++] = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
        while (n && ((uint8_t)b[n - 1] & 0xC0) == 0x80 && n == (int)sizeof b - 1) n--;       /* no half letter at the cut */
        if (n == (int)sizeof b - 1 && ((uint8_t)b[n - 1] & 0x80)) n--;
        b[n] = 0;
        if (m->th_s) ksnprintf(t, sizeof t, m->th_open ? "Thought for %d s. Show less" : "Thought for %d s: %s", m->th_s, b);
        else ksnprintf(t, sizeof t, m->th_open ? "Thought. Show less" : "Thought: %s", b);
        ui_fill_round(&G, x + 5, y + 4, 6, 6, 3, ui_color_of(UI_C_BORDER));
        ui_text_box(&G, f, (struct ui_rect){ x + 22, y - 2, w - 22, 18 }, t, hot ? ui_color_of(UI_C_LINK) : dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x, y - 2, KMIN(w, 24 + ui_text_width(f, t, -1)), 18, B_THOUGHT, i);
    }
    if (!m->th_open) return h;
    layout(m->th, w - 34);
    if (draw) {
        ui_fill(&G, x + 7, y + h, 2, m->th->h, ui_color_of(UI_C_BORDER));
        draw_runs(m->th, -2, x + 22, y + h, dim());
    }
    return h + m->th->h + 8;
}

/* What it thinks now: a line, and below it the last of it as it comes in.  Returns the height */
#define LIVE_LINES 8
static int live_thought(int y, int w, int draw)
{
    static struct msg L;
    static const char *from;
    static int was;
    if (!think_shown || !thought.n) { was = 0; return 0; }
    int body = ui_font_height(fo(UI_FONT_BODY)) + 3, tail = KMIN(thought.n, 1400);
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
    layout(&L, w - 34);
    int h = KMIN(L.h, LIVE_LINES * body);
    if (draw) {
        ui_gc keep = G;
        ui_fill(&G, PAD + 7, y, 2, h, ui_color_of(UI_C_ACCENT));
        int t = KMAX(y, area_y), e = KMIN(y + h, area_y + area_h);
        if (e > t) { gfx_gc_clip(&G, G.ox, G.oy + t, win_w, e - t); draw_runs(&L, -2, PAD + 22, y + h - L.h, dim()); }
        G = keep;
    }
    L.t.p = 0;
    L.t.n = 0;
    return h + 8;
}

static int fold_line(int f, int n, int y, int w, int draw)       /* the one line for them */
{
    if (!draw) return 20;
    char t[400];
    int none = 0, other = 0, s = 0, x = PAD, hot = hot_id == B_FOLD && hot_arg == f;
    for (int i = f; i < f + n; i++) { none += msgs[i].lk && msgs[i].lk->vain; other |= P.tools_fold(msgs[i].t.p) != 1; s += msgs[i].th ? msgs[i].th_s : 0; }
    int l = ksnprintf(t, sizeof t, other ? "%d steps" : "Looked %d things up", n);
    if (s) l += ksnprintf(t + l, sizeof t - (size_t)l, ", thought for %d s", s);
    if (none) l += ksnprintf(t + l, sizeof t - (size_t)l, none == n ? ", all for nothing" : ", %d of them for nothing", none);
    strlcat(t, msgs[f].open ? ". Show less" : ". Show them", sizeof t);
    ui_icon(&G, UI_ICON_FILES, 16, x, y - 1);
    ui_text_box(&G, fo(UI_FONT_SMALL), (struct ui_rect){ x + 22, y - 2, w - 22, 18 }, t, hot ? ui_color_of(UI_C_LINK) : dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    view_hit(x, y - 2, KMIN(w, 24 + ui_text_width(fo(UI_FONT_SMALL), t, -1)), 18, B_FOLD, f);
    return 20;
}

/* message i at y (screen), drawn when draw is set; returns the height it takes */
static int message(int i, int y, int w, int draw)
{
    struct msg *m = &msgs[i];
    int x = PAD, h;
    if (m->who == W_YOU) {
        layout(m, w * 4 / 5 - 24);
        h = m->h + 16 + m->natt * ATT_H;
        if (draw) {
            int bw = you_w(m);
            ui_fill_round(&G, x + w - bw, y, bw, h, 10, ui_color_of(UI_C_RAISED));
            ui_frame_round(&G, x + w - bw, y, bw, h, 10, 1, ui_color_of(UI_C_BORDER));
            for (int k = 0; k < m->natt; k++) {
                ui_icon(&G, UI_ICON_FILE, 16, x + w - bw + 12, y + 8 + k * ATT_H);
                ui_text_box(&G, fo(UI_FONT_SMALL), (struct ui_rect){ x + w - bw + 34, y + 8 + k * ATT_H, bw - 44, 16 }, m->att[k].name, dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            }
            draw_runs(m, i, x + w - bw + 12, y + 9 + m->natt * ATT_H, ui_color_of(UI_C_TEXT));
            view_hit(x + w - bw, y, bw, h, B_MSGS, i);
        }
        return h + GAP;
    }
    if (m->who == W_CHAT) {
        int th = old_thought(m, i, x, y, w, draw);
        y += th;
        layout(m, w);
        h = m->h;
        if (draw) { draw_runs(m, i, x, y, ui_color_of(UI_C_TEXT)); view_hit(x, y, w, h, B_MSGS, i); }
        if (!m->busy) {
            const char *l = copied == i ? "Copied" : "Copy answer";
            if (draw) view_button(x - 6, y + h + 2, view_button_w("Copy answer", 2), 22, l, B_COPY, i, 2);
            h += 24;
        }
        return th + h + GAP;
    }
    if (m->who == W_LOOK) {                                  /* a small line */
        int n, f = fold(i, &n), up = 0;
        if (f >= 0) {
            if (i == f) up = fold_line(f, n, y, w, draw);
            if (!msgs[f].open) return i == f ? up + (f + n < nmsg && msgs[f + n].who == W_LOOK ? 0 : 6) : 0;
            y += up;
            x += 16;
            w -= 16;
        }
        int th = old_thought(m, i, x, y, w, draw);
        y += th;
        up += th;
        if (draw) {
            int more = m->lk && (m->lk->show.n || m->lk->npic), hot = more && hot_id == B_STEP && hot_arg == i;
            ui_icon(&G, more && m->lk->npic ? UI_ICON_IMAGE : more ? UI_ICON_FILE : UI_ICON_INFO, 16, x, y - 1);
            ui_text_box(&G, fo(UI_FONT_SMALL), (struct ui_rect){ x + 22, y - 2, w - 22, 18 }, m->t.p ? m->t.p : "", hot ? ui_color_of(UI_C_LINK) : dim(), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            if (more) view_hit(x, y - 2, KMIN(w, 24 + ui_text_width(fo(UI_FONT_SMALL), m->t.p ? m->t.p : "", -1)), 18, B_STEP, i);
        }
        return up + 16 + (i + 1 < nmsg && msgs[i + 1].who == W_LOOK ? 4 : 10);
    }
    layout(m, w - 34);
    h = m->h + 14;
    int goon = i == nmsg - 1 && talk_can_go_on(), again = goon || (i == nmsg - 1 && talk_can_again());
    if (draw) {
        ui_fill_round(&G, x, y, w, h + (again ? BTN_H + 8 : 0), UI_CTRL_R, ui_color_of(UI_C_SURFACE));
        ui_icon(&G, UI_ICON_INFO, 16, x + 8, y + 9);
        draw_runs(m, i, x + 32, y + 8, dim());
        view_hit(x, y, w, h, B_MSGS, i);
        const char *l = goon ? "Go on" : "Try again";
        if (again) view_button(x + 32, y + h, view_button_w(l, 0), BTN_H, l, goon ? B_GOON : B_AGAIN, 0, goon);
    }
    return h + (again ? BTN_H + 8 : 0) + GAP;
}

static int msg_top(int idx)                     /* where message idx starts on the screen */
{
    int y = area_y + 8 - scroll;
    for (int i = 0; i < idx; i++) y += message(i, y, win_w - 2 * PAD - SBW, 0);
    return y;
}

static void hello(int w)
{
    int h = 44, tw = KMIN(w - 40, 560), x = PAD + (w - tw) / 2, more = P.hello ? P.hello(0, w, 0) : 0;
    for (int i = WD_HELLO2; i <= WD_HELLO3 && P.words(i); i++) h += ui_text_box(0, fo(UI_FONT_BODY), (struct ui_rect){ 0, 0, tw, 200 }, P.words(i), 0, UI_TEXT_WRAP) + 8;
    if (area_h < h) return;                                  /* a card has the room */
    int y = area_y + (more ? KMAX((area_h - h - more) * 2 / 5, 10) : KMIN(area_h / 3, area_h - h));
    ui_text_box(&G, fo(UI_FONT_HEADING), (struct ui_rect){ PAD, y, w, 34 }, P.words(WD_HELLO), ui_color_of(UI_C_TEXT), UI_ALIGN_CENTER);
    y += 44;
    for (int i = WD_HELLO2; i <= WD_HELLO3 && P.words(i); i++)
        y += ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ x, y, tw, 200 }, P.words(i), dim(), UI_ALIGN_CENTER | UI_TEXT_WRAP) + 8;
    if (more) P.hello(y, w, 1);
}

/* something else in place of the messages: a picture, a text, or both */
static int draw_over(int w, int y, int draw)
{
    int h = 26 + 8;
    if (draw) ui_text_box(&G, fo(UI_FONT_SMALL), (struct ui_rect){ PAD, y + 4, w, 18 }, over_title, dim(), UI_TEXT_ELLIPSIS);
    if (over_pic) {
        int dw = w, dh = (int)((int64_t)over_pic->h * w / over_pic->w);
        if (dw > over_pic->w) { dw = over_pic->w; dh = over_pic->h; }
        if (draw) {
            ui_image_scaled(&G, PAD, y + 26, dw, dh, over_pic);
            ui_frame(&G, PAD, y + 26, dw, dh, 1, ui_color_of(UI_C_BORDER));
        }
        if (!over_text || !over_text->n) return h + dh;
        y += dh + 12;
        h += dh + 12;
    }
    over_m.t = *over_text;                                  /* borrowed for the layout */
    if (over_m.t.n > 65536) over_m.t.n = 65536;
    layout(&over_m, w);
    if (draw) draw_runs(&over_m, -2, PAD, y + 26, ui_color_of(UI_C_TEXT));
    memset(&over_m.t, 0, sizeof over_m.t);
    return h + over_m.h;
}

static void draw_messages(void)
{
    int w = win_w - 2 * PAD - SBW, h = 8, wait;
    char doing[120] = "";
    if (talk_busy) talk_doing(doing, sizeof doing);
    mark_steps();
    wait = talk_busy && (talk_quiet || doing[0]) ? 30 : 0;
    if (wait && !OVER) wait += live_thought(0, w, 0);
    if (OVER) { h = draw_over(w, 0, 0); wait = 0; }
    else for (int i = 0; i < nmsg; i++) h += message(i, 0, w, 0);
    doc_h = h + wait;
    int max = KMAX(doc_h - area_h, 0);
    if ((stick && !OVER) || scroll > max) scroll = max;
    if (scroll < 0) scroll = 0;
    ui_gc keep = G;
    gfx_gc_clip(&G, G.ox, G.oy + area_y, win_w, area_h);
    int y = area_y + 8 - scroll;
    if (OVER) draw_over(w, y - 8, 1);
    else for (int i = 0; i < nmsg; i++) {
        int mh = message(i, y, w, 0);
        if (y + mh > area_y && y < area_y + area_h) message(i, y, w, 1);
        y += mh;
    }
    if (wait) {
        char t[160];
        unsigned s = (unsigned)((clock_ms() - talk_since) / 1000);
        int st = talk_steps(), l = ksnprintf(t, sizeof t, "%s...", doing[0] ? doing : "Thinking"), tw;
        if (s >= 60) l += ksnprintf(t + l, sizeof t - (size_t)l, " %u:%02u", s / 60, s % 60);
        else if (s >= 3) l += ksnprintf(t + l, sizeof t - (size_t)l, " %u s", s);
        if (st) ksnprintf(t + l, sizeof t - (size_t)l, s >= 3 ? ", step %d" : " step %d", st + 1);
        ui_text(&G, fo(UI_FONT_BODY), PAD, y, t, -1, dim());
        tw = ui_text_width(fo(UI_FONT_BODY), t, -1);
        if (thought.n) {
            const char *b = think_shown ? "Hide its thinking" : "Show its thinking";
            view_button(PAD + tw + 6, y - 2, view_button_w(b, 2), 22, b, B_THINK, 0, 2);
        }
        live_thought(y + 26, w, 1);
    }
    if (!nmsg && !talk_busy && !OVER) hello(w);
    G = keep;
    if (max) {
        int th = KMAX(area_h * area_h / doc_h, 28), ty = area_y + (int)((int64_t)(area_h - th) * scroll / max);
        ui_fill_round(&G, win_w - SBW, ty, SBW - 4, th, 3, ui_color_of(hot_id == B_BAR || drag == B_BAR ? UI_C_ACCENT : UI_C_BORDER));
        view_hit(win_w - SBW - 2, area_y, SBW + 2, area_h, B_BAR, 0);
    }
}

/* above the input: the program's own buttons, and over them a note.  Returns their top */
static int draw_tools(int bottom)
{
    int y = P.draw ? P.draw(bottom) : bottom;
    if (note[0]) {
        int h = ui_text_box(0, fo(UI_FONT_BODY), (struct ui_rect){ 0, 0, win_w - 2 * PAD, 200 }, note, 0, UI_TEXT_WRAP);
        y -= h + 6;
        ui_text_box(&G, fo(UI_FONT_BODY), (struct ui_rect){ PAD, y, win_w - 2 * PAD, h }, note, ui_color_of(UI_C_TEXT), UI_TEXT_WRAP);
    }
    return y;
}

static void draw_input(void)
{
    const struct font *f = fo(UI_FONT_BODY);
    int lh = ui_font_height(f) + 2, rows = in_r.h > 20 ? (in_r.h - 14) / lh : 1, cl = in_line(in_car);
    int a = KMIN(in_car, in_sel), b = KMAX(in_car, in_sel);
    if (drag != B_INPUT || cl < in_top || cl >= in_top + rows) {
        if (cl < in_top) in_top = cl;
        if (cl >= in_top + rows) in_top = cl - rows + 1;
    }
    in_top = KCLAMP(in_top, 0, KMAX(nil - rows, 0));
    ui_fill_round(&G, in_r.x, in_r.y, in_r.w, in_r.h, UI_CTRL_R, ui_color_of(UI_C_SURFACE));
    ui_frame_round(&G, in_r.x, in_r.y, in_r.w, in_r.h, UI_CTRL_R, 1, ui_color_of(win_focus_on ? UI_C_ACCENT : UI_C_BORDER));
    if (!in.n) ui_text(&G, f, in_r.x + 14, in_r.y + 8, talk_can_join() ? "Write to it while it works" : P.words(WD_HINT), -1, ui_color_of(UI_C_TEXT_DISABLED));       /* behind the caret */
    for (int k = 0; k < rows && in_top + k < nil; k++) {
        int l = in_top + k, s = il[l], e = in_end(l), y = in_r.y + 8 + k * lh;
        if (a < b && a <= e && b > s) {
            int x0 = ui_text_width(f, in.p + s, KMAX(a - s, 0)), x1 = ui_text_width(f, in.p + s, KMIN(b, e) - s) + (b > e ? 5 : 0);
            ui_fill(&G, in_r.x + 10 + x0, y, x1 - x0, lh, ui_color_of(UI_C_SELECTION));
        }
        if (e > s) ui_text(&G, f, in_r.x + 10, y, in.p + s, e - s, ui_color_of(UI_C_TEXT));
        if (l == cl && win_focus_on) ui_fill(&G, in_r.x + 10 + (in.n ? in_x(in_car) : 0), y, 2, lh - 2, ui_color_of(UI_C_ACCENT));
    }
    view_hit(in_r.x, in_r.y, in_r.w, in_r.h, B_INPUT, 0);
}

void view_draw(ui_gc *g)
{
    int lh = ui_font_height(fo(UI_FONT_BODY)) + 2, sw = 76;
    G = *g;
    if (copied >= 0 && clock_ms() - copied_t > 1500) copied = -1;
    nhits = 0;
    ui_fill(&G, 0, 0, win_w, win_h, ui_color_of(UI_C_WINDOW));

    in_r = (struct ui_rect){ PAD, 0, win_w - 2 * PAD - sw - 8, 0 };
    in_layout();
    in_r.h = KCLAMP(nil, 1, IN_MAXL) * lh + 14;
    in_r.y = win_h - PAD - in_r.h;

    int nw = view_button_w("New chat", 0);
    view_top = HEAD_H;
    ui_text_box(&G, fo(UI_FONT_SMALL), (struct ui_rect){ PAD, 0, win_w - nw - 3 * PAD, HEAD_H }, P.words(WD_HEAD), dim(),
                UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    if (OVER) view_button(win_w - PAD - nw, 7, nw, BTN_H, "Back", B_BACK, 0, 0);
    else if (nmsg) view_button(win_w - PAD - nw, 7, nw, BTN_H, "New chat", B_NEW, 0, 0);
    ui_fill(&G, 0, HEAD_H - 1, win_w, 1, ui_color_of(UI_C_BORDER));
    if (P.head) view_top = P.head(HEAD_H);

    int top = draw_tools(in_r.y - 6) - 8;
    area_y = view_top;
    area_h = KMAX(top - area_y, 20);
    draw_messages();
    ui_fill(&G, 0, top, win_w, 1, ui_color_of(UI_C_BORDER));
    draw_input();
    if (talk_busy && in.n && talk_can_join()) {              /* both: what is written goes along while it works */
        view_button(win_w - PAD - sw, win_h - PAD - 34, sw, 34, "Send", B_SEND, 0, 1);
        if (in_r.h >= 34 + 38) view_button(win_w - PAD - sw, win_h - PAD - 34 - 38, sw, 34, "Stop", B_STOP, 0, 0);
        else { int bw = view_button_w("Stop", 2); view_button(in_r.x + in_r.w - bw - 4, in_r.y + (in_r.h - 24) / 2, bw, 24, "Stop", B_STOP, 0, 2); }
    }
    else if (talk_busy) view_button(win_w - PAD - sw, win_h - PAD - 34, sw, 34, "Stop", B_STOP, 0, 0);
    else view_button(win_w - PAD - sw, win_h - PAD - 34, sw, 34, "Send", B_SEND, 0, 1);

    if (P.side) P.side();
    static int marks = -1, last[128][6], nlast;              /* chat.marks=1: the tests find the buttons in the log */
    if (marks < 0) marks = kcmdline_has("chat.marks");
    for (int i = 0; marks && i < nhits; i++) {
        int v[6] = { hits[i].id, hits[i].arg, hits[i].r.x, hits[i].r.y, hits[i].r.w, hits[i].r.h };
        if (i < nlast && !memcmp(last[i], v, sizeof v)) continue;
        memcpy(last[i], v, sizeof v);
        if (v[0] != B_MSGS && v[0] != B_BAR) klog(KLOG_INFO, "%s: at %d/%d %d,%d,%d,%d", P.tag, v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    nlast = nhits;
}

int view_animating(void) { return (talk_busy && (talk_quiet || talk_tool())) || copied >= 0; }
void view_bottom(void) { view_over(0, 0, 0); stick = 1; }
void view_over(const char *title, const struct sb *text, const struct image *pic)
{
    strlcpy(over_title, title ? title : "", sizeof over_title);
    over_m.lay_w = 0;                                       /* another text of the same length must not keep the layout */
    over_text = text;
    over_pic = pic;
    scroll = 0;
    stick = !OVER;
    view_dirty = 1;
}
const void *view_over_is(void) { return over_pic ? (const void *)over_pic : over_text; }
void view_say(const char *t) { strlcpy(note, t, sizeof note); view_dirty = 1; }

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
    if (talk_busy && !talk_can_join()) return;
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
    else if (id == B_STEP && arg < nmsg && msgs[arg].lk && (msgs[arg].lk->show.n || msgs[arg].lk->npic)) {
        static struct sb step_text;                          /* a copy: the message may go while it is shown */
        struct look *k = msgs[arg].lk;
        sb_free(&step_text);
        sb_put(&step_text, k->show.p, k->show.n);
        view_over(k->title, &step_text, k->npic && k->pic[k->npic - 1].pic.px ? &k->pic[k->npic - 1].pic : 0);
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
    struct msg *m = &msgs[i];
    int w = win_w - 2 * PAD - SBW, mx = PAD, my = msg_top(i);
    if (m->who == W_YOU) { mx = PAD + w - you_w(m) + 12; my += 9 + m->natt * ATT_H; }
    else if (m->who != W_CHAT) { mx += 32; my += 8; }
    return off_at(m, x - mx, y - my);
}

void view_mouse(int kind, int x, int y, int button_, int clicks, int mods)
{
    int id = B_NONE, arg = 0, lh = ui_font_height(fo(UI_FONT_BODY)) + 2;
    for (int i = 0; i < nhits && kind != 4; i++) {
        struct ui_rect *r = &hits[i].r;
        if (x < r->x || y < r->y || x >= r->x + r->w || y >= r->y + r->h) continue;
        int in_area = hits[i].id == B_MSGS || hits[i].id == B_COPY || hits[i].id == B_AGAIN || hits[i].id == B_STEP || hits[i].id == B_GOON || hits[i].id == B_FOLD;
        if (in_area && (y < area_y || y >= area_y + area_h)) continue;
        id = hits[i].id;
        arg = hits[i].arg;
    }
    if (id != hot_id || arg != hot_arg) { hot_id = id; hot_arg = arg; view_dirty = 1; }
    if (kind == 3 && drag) {
        if (drag == B_INPUT) in_car = in_at(in_top + (y - in_r.y - 8) / lh, x - in_r.x - 10);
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
        in_car = in_at(in_top + (y - in_r.y - 8) / lh, x - in_r.x - 10);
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

void view_wheel(int x, int y, int dy)
{
    if (hot_id == B_INPUT && nil > IN_MAXL) { in_top -= dy; in_top = KCLAMP(in_top, 0, KMAX(nil - IN_MAXL, 0)); }
    (void)x; (void)y;
    if (P.wheel && P.wheel(dy)) return;
    scroll_by(-dy * 60);
}

void view_key(uint32_t code, uint32_t mods, uint32_t ch)
{
    int ctrl = (mods & MOD_CTRL) != 0, shift = (mods & MOD_SHIFT) != 0, c = in_car, l = in_line(c);
    view_dirty = 1;
    switch (code) {
    case KEY_ENTER: case KEY_KPENTER:
        if (shift || ctrl) in_replace("\n", 1);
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
    case KEY_ESC:
        in_sel = in_car;
        sel_msg = -1;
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
    ui_theme_init();
    view_theme();
    ui_fonts_load();
    for (int r = 1; r <= 18; r++) gfx_corner(r);
    gfx_icons_init();
}
