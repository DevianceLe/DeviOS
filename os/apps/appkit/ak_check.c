/* ak_check.c -- what the kit offers, read from its headers: declarations for hints and `appkit lookup`,
 * the nearest name for one that does not exist, and a look over the source for mistakes the OS's compiler lets
 * through (it counts arguments but does not compare their types: a widget in place of a window would only show as
 * a crash). */
#include "appkit.h"

#define IDX_MAX 900
#define ARG_MAX 12
struct ent { const char *name, *decl; char kind[ARG_MAX + 2]; char fn; };
/* kind, a letter for each argument: s text, w ui_window *, g ui_widget *, c ui_gc *, h function, p other pointer,
 * i number, . more of any */
static struct ent *ix;
static int nix;

static int idc(int c) { return k_isalnum(c) || c == '_'; }
static size_t wordlen(const char *s) { size_t n = 0; while (s[n] && s[n] != 0x5F) n++; return n; }

static char *dupw(const char *s, size_t n)               /* a copy with single spaces, no comments */
{
    char *o = kmalloc(n + 1), *d = o;
    if (!o) return 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') { for (i += 2; i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'); i++); i++; if (d > o && d[-1] != ' ') *d++ = ' '; continue; }
        char c = k_isspace(s[i]) ? ' ' : s[i];
        if (c == ' ' && (d == o || d[-1] == ' ')) continue;
        *d++ = c;
    }
    while (d > o && d[-1] == ' ') d--;
    *d = 0;
    return o;
}

static char kind_of(const char *a, size_t n)             /* one parameter's text */
{
    char b[128];
    if (n >= sizeof b) n = sizeof b - 1;
    memcpy(b, a, n);
    b[n] = 0;
    if (strstr(b, "...")) return '.';
    if (strstr(b, "(*") || strstr(b, "ui_handler")) return 'h';
    int stars = 0;
    for (char *q = b; *q; q++) stars += *q == '*' || *q == '[';
    if (!stars) return strstr(b, "struct ") ? 'p' : 'i';
    if (stars > 1) return 'p';
    return strstr(b, "ui_window") ? 'w' : strstr(b, "ui_widget") ? 'g' : strstr(b, "ui_gc") ? 'c' : strstr(b, "char") ? 's' : 'p';
}

static void add_decl(const char *s, size_t n)
{
    char *d = dupw(s, n);
    if (!d || nix >= IDX_MAX) return;
    char *par = strchr(d, '(');
    if (!par || !strncmp(d, "typedef", 7) || strchr(d, '{') || strchr(d, '=')) return;
    char *e = par;
    while (e > d && e[-1] == ' ') e--;
    char *b = e;
    while (b > d && idc(b[-1])) b--;
    if (b == e || b == d || e[-1] == '_' || !strncmp(b, "input_", 6)) return;    /* name_: the kit's own; input_: the desktop's */
    struct ent *x = &ix[nix++];
    x->name = kstrndup(b, (size_t)(e - b));
    char *at = strstr(d, " __attribute__");
    if (at) *at = 0;
    x->decl = d;
    x->fn = 1;
    int k = 0, depth = 0;
    const char *a = par + 1;
    for (const char *q = a; *q; q++) {
        if (*q == '(') depth++;
        if ((*q == ',' && !depth) || (*q == ')' && !depth)) {
            if (k < ARG_MAX && !(q - a == 4 && !strncmp(a, "void", 4)) && q > a) x->kind[k++] = kind_of(a, (size_t)(q - a));
            a = q + 1;
            if (*q == ')') break;
        }
        if (*q == ')') depth--;
    }
    x->kind[k] = 0;
}

static void add_header(const char *file)
{
    char *t = rd(kit(file), 0);
    if (!t) return;
    int depth = 0;
    const char *st = t;
    for (const char *p = t; *p; p++) {
        if (*p == '/' && p[1] == '*') { const char *e = strstr(p + 2, "*/"); if (!e) break; if (p == st || st == p) st = e + 2; p = e + 1; continue; }
        if (*p == '"' ) { for (p++; *p && *p != '"'; p++) if (*p == '\\') p++; if (!*p) break; continue; }
        if (*p == '#') {
            const char *e = p;
            while (*e && !(*e == '\n' && e[-1] != '\\')) {
                if (*e == '/' && e[1] == '*') { const char *q = strstr(e + 2, "*/"); if (!q) break; e = q + 1; }
                e++;
            }
            if (!strncmp(p, "#define ", 8) && nix < IDX_MAX) {
                const char *n = p + 8, *m = n;
                while (*n == ' ') n++;
                for (m = n; idc(*m); m++);
                if (e - m > 1 && *m) {                   /* not a guard */
                    ix[nix].name = kstrndup(n, (size_t)(m - n));
                    ix[nix].decl = dupw(p, (size_t)(e - p));
                    nix++;
                }
            }
            p = e;
            st = p + 1;
            if (!*p) break;
            continue;
        }
        if (*p == '{') depth++;
        if (*p == '}') { depth--; if (!depth && p[1] != ';' && p[1] != ' ') st = p + 1; }
        if (*p == ';' && !depth) { add_decl(st, (size_t)(p - st)); st = p + 1; }
    }
    kmfree(t);
}

void idx_load(void)
{
    if (ix) return;
    ix = kcalloc(IDX_MAX, sizeof *ix);
    if (!ix) return;
    add_header("include/app.h");
    add_header("include/ui.h");
    add_header("include/input.h");
    add_header("include/klib.h");
}

static struct ent *find(const char *name)
{
    idx_load();
    for (int i = 0; i < nix; i++) if (ix[i].name && !strcmp(ix[i].name, name)) return &ix[i];
    return 0;
}
const char *idx_decl(const char *name) { struct ent *x = find(name); return x ? x->decl : 0; }

static int dist(const char *a, const char *b)            /* edit distance, 40 characters at most */
{
    int la = (int)strlen(a), lb = (int)strlen(b), d[2][42];
    if (la > 40 || lb > 40) return 99;
    for (int j = 0; j <= lb; j++) d[0][j] = j;
    for (int i = 1; i <= la; i++) {
        int *o = d[(i - 1) & 1], *n = d[i & 1];
        n[0] = i;
        for (int j = 1; j <= lb; j++) {
            int c = o[j - 1] + (k_tolower(a[i - 1]) != k_tolower(b[j - 1]));
            if (o[j] + 1 < c) c = o[j] + 1;
            if (n[j - 1] + 1 < c) c = n[j - 1] + 1;
            n[j] = c;
        }
    }
    return d[la & 1][lb];
}

/* words of a_b_c that b has too: ui_label_set_text is ui_widget_set_text, not ui_label */
static int common(const char *a, const char *b)
{
    int n = 0;
    for (const char *p = a; *p; ) {
        size_t l = wordlen(p);
        for (const char *q = b; *q; ) {
            size_t m = wordlen(q);
            if (l == m && l > 1 && !strncasecmp(p, q, l)) { n += (int)l; break; }
            q += m + (q[m] == '_');
        }
        p += l + (p[l] == '_');
    }
    return n;
}

const char *idx_near(const char *name, const char *not)
{
    /* what other toolkits call it */
    static const char *const also[][2] = {
        { "create_window", "app_window" }, { "open_window", "app_window" }, { "new_window", "app_window" }, { "main_loop", "ui_run" }, { "mainloop", "ui_run" },
        { "event_loop", "ui_run" }, { "get_text", "ui_widget_text" }, { "draw_text", "ui_text" }, { "drawtext", "ui_text" }, { "circle", "app_circle" }, { "ellipse", "app_circle" },
        { "rect", "ui_fill" }, { "draw_line", "app_line" }, { "drawline", "app_line" }, { "beep", "app_tone" }, { "play_tone", "app_tone" }, { "sound", "app_sound" },
        { "load_image", "app_picture" }, { "key_down", "app_key" }, { "keydown", "app_key" }, { "key_pressed", "app_key" }, { "random", "app_random" },
        { "text_center", "app_text_in" }, { "center_text", "app_text_in" }, { "text_mid", "app_text_in" }, { "centered", "app_text_in" }, { "text_box", "app_text_in" },
        { "save_list", "app_keep_list" }, { "load_list", "app_keep_list" }, { "list_save", "app_keep_list" }, { "list_load", "app_keep_list" }, { "progress_value", "app_progress" }, { "progress_set_", "app_progress" }, { "list_delete", "ui_list_remove" }, { "list_del_", "ui_list_remove" },
        { "list_size", "ui_list_count" }, { "list_rows", "ui_list_count" }, { "list_len", "ui_list_count" }, { "row_count", "ui_list_count" }, { "list_get", "ui_list_text" }, { "list_item", "ui_list_text" }, { "row_text", "ui_list_text" }, { "redraw", "ui_window_invalidate" }, { "repaint", "ui_window_invalidate" },
        { "get_value", "ui_widget_value" }, { "sleep", "ui_timer_start" }, { "msgbox", "ui_message_box" }, { "messagebox", "ui_message_box" },
        { "alert", "ui_message_box" }, { "http", "app_fetch" }, { "fetch", "app_fetch" }, { "curl", "app_fetch" }, { "download", "app_fetch" }, { "json_get_d", "app_json_num" },
        { "json_num", "app_json_num" }, { "json_int", "app_json_num" }, { "json_array", "app_json_count" }, { "json_len", "app_json_count" }, { "json", "app_json" }, { "url_enc", "app_url" }, { "urlenc", "app_url" }, { "url_esc", "app_url" }, { "COLOR", "UI_HEX" }, { "CLICK", "UI_EV_COMMAND" }, { "BUTTON_PRESS", "UI_EV_MOUSE_DOWN" } };
    int best = -1000, at = -1, low = 0;
    idx_load();
    for (const char *s = name; *s; s++) low |= k_islower(*s);
    for (size_t i = 0; !not && i < KARRAY_SIZE(also); i++) if (strstr(name, also[i][0])) return also[i][1];
    for (int i = 0; i < nix; i++) {
        if (!ix[i].name || !strncmp(ix[i].name, "intro_", 6) || (not && !strcmp(ix[i].name, not)) || ix[i].fn != low) continue;
        int s = 2 * common(name, ix[i].name) - dist(name, ix[i].name);
        if (s > best) { best = s; at = i; }
    }
    return at >= 0 && best >= -(int)strlen(name) / 3 ? ix[at].name : 0;
}

/* plain numbers with a name (KEY_A, UI_ICON_INFO) are told by their names, many in a line */
static int is_number(const struct ent *x)
{
    const char *v = x->fn ? 0 : strstr(x->decl, x->name);
    if (!v) return 0;
    for (v += strlen(x->name); *v == ' ' || *v == '(' || *v == '-'; v++);
    if (!k_isdigit(*v)) return 0;
    while (k_isalnum(*v)) v++;
    return !*v || (*v == ')' && !v[1]);
}

int idx_find(const char *word, int max)
{
    int n = 0, m = 0;
    char l[900] = "";
    idx_load();
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < nix && n < max; i++) {
            const char *w = ix[i].name;
            if (!w || !ix[i].decl) continue;
            int whole = !strcmp(w, word), part = 0;
            for (const char *q = w; !part && *q; q++) part = !strncasecmp(q, word, strlen(word));
            if (!(pass ? part && !whole : whole)) continue;
            if (is_number(&ix[i])) { if (strlen(l) + strlen(w) + 3 < sizeof l) { strlcat(l, " ", sizeof l); strlcat(l, w, sizeof l); m++; } }
            else { say("found %s", ix[i].decl); n++; }
        }
    if (m) say("found the constants%s", l);
    return n + m;
}

/* words for the internet, of which no name in the headers has one: all that belongs to it.  How many functions it told */
int idx_internet(const char *word)
{
    static const char words[] = " internet http https url uri fetch download json weather forecast temperature api web website webpage network net request curl wget socket sockets online rest server html rss www ";
    static const char *const names[] = { "app_fetch", "app_fetched", "app_fetch_why", "app_url", "app_json", "app_json_num", "app_json_count" };
    char w[40];
    int hit = 0, n = 0;
    for (const char *s = word; *s && !hit; ) {
        size_t l = 0;
        while (idc(s[l])) l++;
        if (l && l < sizeof w - 3) {
            w[0] = w[l + 1] = ' ';
            w[l + 2] = 0;
            for (size_t i = 0; i < l; i++) w[i + 1] = (char)k_tolower(s[i]);
            hit = strstr(words, w) != 0;
        }
        s += l + (s[l] != 0);
    }
    for (size_t i = 0; hit && i < KARRAY_SIZE(names); i++) if (idx_decl(names[i])) { say("found %s", idx_decl(names[i])); n++; }
    if (n) say("note app_fetch(win, \"https://...\", GOT) returns at once; later on_event gets UI_EV_COMMAND with the id GOT: value 0, and app_fetched() is the text, or negative, and app_fetch_why() says why. The owner allows it with ask_internet. A whole app that does it: look up weather");
    return n;
}

/* nothing has that word in its name: what comes nearest, and all there is, so that nobody goes on guessing */
void idx_none(const char *word)
{
    const char *n = idx_near(word, 0), *m = n ? idx_near(word, n) : 0;
    if (n) say("hint the kit has: %s", idx_decl(n));
    if (m && strcmp(m, n)) say("hint the kit has: %s", idx_decl(m));
    say("note the kit has nothing with \"%s\" in its name. All it has: windows, labels, buttons, fields, checkboxes, sliders, dropdowns, tabs, progress bars, lists, menus, dialogs (ui_...); "
        "a canvas to draw on, pictures, games (app_game); timers; sounds (app_tone, app_sound); what is kept for the next start (app_set_text, app_save, app_keep_list); "
        "texts from the internet (app_fetch, app_json); the usual C functions. Do not look for more: write the rest yourself with these, or tell the owner what cannot be done", word);
}

/* ------------------------------------------------------------------ errors as lines */
static int consts(const char *t)                         /* "static const int N = 16;" stands in the file */
{
    for (const char *p = t; (p = strstr(p, "const int ")); p += 10) {
        const char *q = p + 10;
        while (idc(*q)) q++;
        while (*q == ' ') q++;
        if (*q == '=' && (p == t || p[-1] == ' ' || p[-1] == '\n')) return 1;
    }
    return 0;
}
void show_error(const char *file, const char *text, int line, const char *msg)
{
    say("error %s:%d: %s", file, line, msg);
    const char *s = text, *at = 0;
    int ln = 1;
    for (; s && *s; ln++) {
        const char *e = strchr(s, '\n');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (ln == line) at = s;
        if (ln >= line - 1 && ln <= line + 1) say("source %s%d: %.*s", ln == line ? ">" : " ", ln, (int)(l > 200 ? 200 : l), s);
        if (ln > line || !e) break;
        s = e + 1;
    }
    if (!strncmp(msg, "key.", 4) || strstr(msg, " must be: ") || strstr(msg, "its first line must be")) return;      /* they say it all */
    if (!strncmp(msg, "cannot open include", 19)) { say("hint app.h is the only header there is: no other libraries, no other files than the project's own"); return; }
    if ((strstr(msg, "constant expression required") || strstr(msg, "is not constant")) && consts(text)) {
        say("hint a \"const int\" is a variable in C, it cannot give a size or another first value: write enum { COLS = 4, CARD_W = 80 }; in place of every \"static const int\" of this file, now");
        return;
    }
    if (!strncmp(msg, "invalid operands", 16) && at) {
        int in = 0;
        for (const char *p = at; *p && *p != '\n'; p++) {
            if (*p == '"') in = !in;
            if (*p == '%' && !in) { say("hint %% takes whole numbers only; for numbers with a point there is fmod(a, b)"); return; }
        }
    }
    if (!strncmp(msg, "expected ';'", 12)) { say("hint the ; may be missing at the end of the line before"); return; }
    /* the name the message quotes, when nothing like it exists; else the functions this line calls */
    char id[64];
    const char *q = strchr(msg, '\''), *t = q ? strchr(q + 1, '\'') : 0;
    if (q && t && t - q > 1 && t - q < 64) {
        memcpy(id, q + 1, (size_t)(t - q - 1));
        id[t - q - 1] = 0;
        if (!strncmp(msg, "undeclared", 10) || strstr(msg, "does not exist")) {
            const char *n = find(id) ? id : idx_near(id, 0), *m = n && n != id ? idx_near(id, n) : 0;
            if (n) say("hint the kit has: %s", idx_decl(n));
            if (m && find(n)->fn && find(m)->fn) say("hint the kit has: %s", idx_decl(m));
            return;
        }
    }
    int told = 0;
    for (const char *p = at; p && *p && *p != '\n' && told < 2; ) {
        if (!idc(*p)) { p++; continue; }
        const char *b = p;
        while (idc(*p)) p++;
        if (*p != '(' || p - b >= 64) continue;
        memcpy(id, b, (size_t)(p - b));
        id[p - b] = 0;
        const struct ent *x = find(id);
        if (x && x->fn) { say("hint %s", x->decl); told++; }
    }
}

/* ------------------------------------------------------------------ the look over the source */
struct var { char name[48]; char kind; };
static struct var *vars;
static int nvars;

static char var_kind(const char *s, size_t n)
{
    for (int i = 0; i < nvars; i++) if (strlen(vars[i].name) == n && !strncmp(vars[i].name, s, n)) return vars[i].kind;
    return 0;
}
static void var_add(const char *s, size_t n, char kind)
{
    for (int i = 0; i < nvars; i++)
        if (strlen(vars[i].name) == n && !strncmp(vars[i].name, s, n)) { if (vars[i].kind != kind) vars[i].kind = '?'; return; }
    if (nvars < 400 && n < sizeof vars[0].name) { memcpy(vars[nvars].name, s, n); vars[nvars].name[n] = 0; vars[nvars++].kind = kind; }
}

/* comments and the insides of texts become spaces, lines stay */
static char *blank(const char *text)
{
    char *t = kstrdup(text);
    for (char *p = t; p && *p; p++) {
        if (*p == '/' && p[1] == '/') { while (*p && *p != '\n') *p++ = ' '; if (!*p) break; }
        else if (*p == '/' && p[1] == '*') {
            for (; *p && !(*p == '*' && p[1] == '/' ); p++) if (*p != '\n') *p = ' ';
            if (!*p) break;
            p[0] = p[1] = ' ';
        } else if (*p == '"' || *p == '\'') {
            char q = *p;
            for (p++; *p && *p != q && *p != '\n'; p++) { if (*p == '\\' && p[1] && p[1] != '\n') *p++ = '_'; *p = '_'; }
            if (!*p) break;
        }
    }
    return t;
}

static void find_vars(const char *t)
{
    static const char *const types[] = { "int", "char", "long", "short", "unsigned", "float", "double", "size_t", "bool", "uint8_t",
        "uint16_t", "uint32_t", "uint64_t", "int64_t", "ui_color", "ui_window", "ui_widget", "ui_gc", "FILE", "time_t", 0 };
    static const char *const two[] = { "struct", "enum", "union", 0 };
    nvars = 0;
    for (const char *p = t; *p; ) {
        if (!idc(*p)) { p++; continue; }
        const char *b = p;
        while (idc(*p)) p++;
        size_t n = (size_t)(p - b);
        char k = 0;
        for (int i = 0; types[i]; i++)
            if (strlen(types[i]) == n && !strncmp(b, types[i], n)) k = i == 15 ? 'w' : i == 16 ? 'g' : i == 17 ? 'c' : 'x';
        for (int i = 0; two[i]; i++)
            if (strlen(two[i]) == n && !strncmp(b, two[i], n)) { while (k_isspace(*p)) p++; while (idc(*p)) p++; k = 'x'; }
        if (!k) continue;
        for (;;) {                                       /* "ui_widget *a, *b[3], c;" */
            int stars = 0;
            while (k_isspace(*p) || *p == '*') stars += *p++ == '*';
            b = p;
            while (idc(*p)) p++;
            if (p == b) break;
            const char *a = p;
            while (k_isspace(*a)) a++;
            var_add(b, (size_t)(p - b), stars == 1 && k != 'x' && *a != '[' && *a != '(' ? k : 'x');
            if (*a == '=') { int d = 0; for (; *a && *a != ';' && !(d == 0 && (*a == ',' || *a == ')')); a++) d += *a == '(' || *a == '{' ? 1 : *a == ')' || *a == '}' ? -1 : 0; }
            if (*a == '[') { while (*a && *a != ']') a++; if (*a) a++; }
            if (*a != ',') break;
            for (a++; k_isspace(*a); a++);
            const char *z = a;
            while (*z == '*' || k_isspace(*z)) z++;
            while (idc(*z)) z++;
            while (k_isspace(*z)) z++;
            if (!strchr(",;=[)", *z)) break;
            p = a;
        }
    }
}

static const char *const what[] = { "s", "a text (char *)", "w", "a ui_window *", "g", "a ui_widget *", "c", "the ui_gc * of a PAINT event",
                                    "h", "a function", "p", "a pointer", "i", "a number", 0 };
static const char *kname(char k) { for (int i = 0; what[i]; i += 2) if (what[i][0] == k) return what[i + 1]; return "?"; }

static int check_format(const char *raw, const char *a, const char *e)      /* the places of a literal format, -1: not a literal */
{
    int n = 0;
    (void)raw;
    if (*a != '"') return -1;
    for (const char *p = a; p < e; p++) {
        if (*p == '"') { for (p++; p < e && *p != '"'; p++) {
            if (*p == '\\') { p++; continue; }
            if (*p != '%') continue;
            for (p++; p < e && (strchr("-+ #.lhzjt", *p) || k_isdigit(*p) || *p == '*'); p++) n += *p == '*';
            if (*p != '%') n++;
        } } else if (!k_isspace(*p)) return -1;
    }
    return n;
}

/* what compiles and never works: a character where a key's number stands (key.code == 'a'), and the other way round */
static int key_traps(const char *file, const char *text, const char *t)
{
    static const char *const what_[] = { "key.code is a number like KEY_A, never a character: compare ev->key.ch with it", "key.ch is a character like 'a', never a KEY_ number: compare ev->key.code with it" };
    int bad = 0, line = 1;
    for (const char *p = t; *p && bad < 4; p++) {
        if (*p == '\n') line++;
        int ch = !strncmp(p, "key.ch", 6) && !idc(p[6]);
        if (!ch && (strncmp(p, "key.code", 8) || idc(p[8]))) continue;
        const char *q = p + (ch ? 6 : 8), *b = p;
        while (k_isspace(*q)) q++;
        if ((*q == '=' || *q == '!') && q[1] == '=') {
            for (q += 2; k_isspace(*q); q++);
            if (ch ? !strncmp(q, "KEY_", 4) : *q == '\'') { show_error(file, text, line, what_[ch]); bad++; }
            continue;
        }
        while (b > t && (idc(b[-1]) || strchr("->. (", b[-1]))) b--;
        b = strstr(b, "switch");
        if (*q != ')' || !b || b > p) continue;
        int depth = 0, ln = line;
        for (q++; *q; q++) {                             /* the cases of switch (ev->key.code) */
            if (*q == '\n') ln++;
            if (*q == '{') depth++;
            if (*q == '}' && !--depth) break;
            if (depth != 1 || strncmp(q, "case", 4) || idc(q[-1]) || idc(q[4])) continue;
            const char *c = q + 4;
            while (k_isspace(*c)) c++;
            if (ch ? !strncmp(c, "KEY_", 4) : *c == '\'') { show_error(file, text, ln, what_[ch]); bad++; break; }
        }
    }
    return bad;
}

/* The functions that are given away as event functions.  The compiler does not say when one gives nothing back (then a key or a
 * click counts as handled by chance), or takes every event for a PAINT (its ui_gc is then no pointer). */
static int handler_traps(const char *file, const char *text, const char *t)
{
    static const struct { const char *fn; int arg; } gives[] = { { "app_window", 3 }, { "ui_canvas", 6 } };
    static char seen[8][64];
    int bad = 0, ns = 0;
    for (int g = 0; g < 2; g++) for (const char *p = t; (p = strstr(p, gives[g].fn)); p++) {
        const char *q = p + strlen(gives[g].fn), *a = 0;
        char id[64], msg[300];
        int k = 0, depth = 0, line = 1;
        if ((p > t && idc(p[-1])) || *q != '(') continue;
        for (q++; *q && depth >= 0; q++) {
            if (!a && k == gives[g].arg && !k_isspace(*q)) a = q;
            if (*q == ',' && !depth) k++;
            depth += *q == '(' ? 1 : *q == ')' ? -1 : 0;
        }
        size_t n = 0;
        while (a && idc(a[n])) n++;
        if (!n || n >= sizeof id || k_isdigit(*a)) continue;
        memcpy(id, a, n);
        id[n] = 0;
        for (k = 0; k < ns && strcmp(seen[k], id); k++);
        if (k < ns || ns == 8) continue;
        strlcpy(seen[ns++], id, sizeof seen[0]);
        for (const char *s = t, *e; s && *s; s = e ? e + 1 : 0, line++) {      /* the line it is defined in */
            e = strchr(s, '\n');
            const char *f = k_isalpha(*s) ? strstr(s, id) : 0, *b, *z;
            if (!f || (e && f > e) || f == s || idc(f[-1]) || f[n] != '(' || !(b = strchr(f, ')'))) continue;
            for (b++; k_isspace(*b); b++);
            if (*b != '{') continue;
            for (z = b, depth = 0; *z; z++) { depth += *z == '{' ? 1 : *z == '}' ? -1 : 0; if (!depth) break; }
            const char *v = strstr(s, "void"), *pg = strstr(b, "paint"), *ty = strstr(b, "type");
            msg[0] = 0;
            if (v && v < f && !memchr(s, '*', (size_t)(f - s))) ksnprintf(msg, sizeof msg, "%s must be: static int %s(const struct ui_event *ev), and return 1 for an event it handled, 0 for all others", id, id);
            else if (g && pg && pg < z && !(ty && ty < z)) ksnprintf(msg, sizeof msg, "%s gets every event of the canvas, not only UI_EV_PAINT, and only that one has a paint.gc: its first line must be if (ev->type != UI_EV_PAINT) return 0;", id);
            if (msg[0]) { show_error(file, text, line, msg); bad++; }
            break;
        }
    }
    return bad;
}

int check_source(const char *file, const char *text)
{
    char *t = blank(text);
    int bad = 0, line = 1;
    if (!vars) vars = kcalloc(400, sizeof *vars);
    if (!t || !vars) return 0;
    idx_load();
    find_vars(t);
    bad = key_traps(file, text, t) + handler_traps(file, text, t);
    for (const char *p = t; *p && bad < 8; ) {
        if (*p == '\n') { line++; p++; continue; }
        if (*p == '"') { for (p++; *p && *p != '"' && *p != '\n'; p++); if (*p == '"') p++; continue; }
        if (!idc(*p)) { p++; continue; }
        const char *b = p;
        while (idc(*p)) p++;
        if (*p != '(' || p - b >= 64) continue;
        char id[64], msg[300];
        memcpy(id, b, (size_t)(p - b));
        id[p - b] = 0;
        const struct ent *x = find(id);
        if (!x || !x->fn) continue;
        const char *c = b;                               /* "static int name(" declares it, "name(" and "= name(" call it */
        while (c > t && (c[-1] == ' ' || c[-1] == '*')) c--;
        if (c > t && idc(c[-1]) && !(c - t >= 6 && !strncmp(c - 6, "return", 6)) && !(c - t >= 4 && !strncmp(c - 4, "else", 4))) continue;
        int depth = 0, k = 0, ln = line, nk = (int)strlen(x->kind), places = -1;
        const char *a = p + 1;
        for (const char *q = a; *q; q++) {
            if (*q == '\n') ln++;
            if (*q == '"') { for (q++; *q && *q != '"' && *q != '\n'; q++); if (!*q) break; continue; }
            if (*q == '(' || *q == '{' || *q == '[') depth++;
            if ((*q == ',' || *q == ')') && !depth) {
                const char *s = a, *e = q;
                while (s < e && k_isspace(*s)) s++;
                while (e > s && k_isspace(e[-1])) e--;
                char want = k < nk ? x->kind[k] : 0, got = 0;
                size_t n = (size_t)(e - s);
                int plain = 1;
                for (size_t i = 0; i < n; i++) plain &= idc(s[i]) != 0;
                if (n && *s == '"') { got = 's'; const char *z = s; for (; z < e; z++) { if (*z == '"') { for (z++; z < e && *z != '"'; z++); } else if (!k_isspace(*z)) got = 0; } }
                else if (n && plain && k_isdigit(*s)) got = n == 1 && *s == '0' ? 0 : 'i';
                else if (n && plain) got = var_kind(s, n);
                int wrong = 0;
                if (want && want != '.' && got && got != 'x' && got != '?') {
                    if (got == 's') wrong = strchr("iwgch", want) != 0;
                    else if (got == 'i') wrong = want != 'i';
                    else wrong = strchr("wgcsih", want) && want != got;
                }
                if (wrong) {
                    ksnprintf(msg, sizeof msg, "argument %d of %s is %s, but it must be %s", k + 1, id, kname(got), kname(want));
                    show_error(file, text, line, msg);
                    bad++;
                    break;
                }
                if (k + 1 < nk && x->kind[k + 1] == '.' && want == 's' && !strstr(id, "scanf")) places = check_format(t, text + (s - t), text + (e - t));
                if (*q == ')' && places >= 0 && k + 1 - (nk - 1) != places) {
                    ksnprintf(msg, sizeof msg, "the format of %s takes %d value%s, but %d %s given", id, places, places == 1 ? "" : "s",
                              k + 1 - (nk - 1), k + 1 - (nk - 1) == 1 ? "is" : "are");
                    show_error(file, text, line, msg);
                    bad++;
                    break;
                }
                k++;
                a = q + 1;
                if (*q == ')') break;
            }
            if (*q == ')' || *q == '}' || *q == ']') depth--;
        }
        (void)ln;
    }
    kmfree(t);
    return bad;
}
