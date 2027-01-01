/* sh_parse.c -- the shell's lexer and recursive-descent parser (POSIX
 * shell grammar).  Words are kept RAW (quotes and $-expressions as typed);
 * sh_expand.c expands them when the command runs.  Here-document bodies are
 * read when the newline after their command is lexed.  An input that ends
 * inside a construct sets err = 2 ("incomplete"): the interactive reader
 * then asks for another line (PS2) and parses again. */
#include "sh.h"

enum { T_EOF, T_NL, T_WORD, T_IONUM, T_ANDIF, T_ORIF, T_DSEMI, T_SEMI, T_AMP, T_PIPE, T_LPAREN, T_RPAREN,
       T_LESS, T_GREAT, T_DGREAT, T_LESSAND, T_GREATAND, T_LESSGREAT, T_DLESS, T_DLESSDASH, T_CLOBBER };
static const char *const tok_names[] = { "end of file", "newline", "word", "number", "&&", "||", ";;", ";", "&",
    "|", "(", ")", "<", ">", ">>", "<&", ">&", "<>", "<<", "<<-", ">|" };

#define tok sh_tok                    /* the token type lives in sh.h (the parser's lookahead) */

void sb_add(struct sbuf *b, const char *s, int n)
{
    if (n < 0) n = (int)strlen(s);
    if (b->n + n + 1 > b->cap) {
        int nc = b->cap ? b->cap : 64;
        while (nc < b->n + n + 1) nc *= 2;
        char *ns = krealloc(b->s, (size_t)nc);
        if (!ns) return;
        b->s = ns;
        b->cap = nc;
    }
    memcpy(b->s + b->n, s, (size_t)n);
    b->n += n;
    b->s[b->n] = 0;
}
void sb_ch(struct sbuf *b, char c) { sb_add(b, &c, 1); }
void sb_str(struct sbuf *b, const char *s) { sb_add(b, s, (int)strlen(s)); }
char *sb_take(struct sbuf *b)
{
    char *s = b->s;
    if (!s) s = kzalloc(1);
    b->s = 0;
    b->n = b->cap = 0;
    return s;
}

void sh_parser_init(struct sh_parser *p, struct sh *sh, const char *src, int len, int lineno)
{
    memset(p, 0, sizeof *p);
    p->src = kmalloc((size_t)len + 1);
    if (p->src) { memcpy(p->src, src, (size_t)len); p->src[len] = 0; }
    p->len = p->src ? len : 0;
    p->lineno = lineno;
    p->sh = sh;
}
void sh_parser_free(struct sh_parser *p)
{
    kmfree(p->src);
    p->src = 0;
    if (p->la_valid) kmfree(p->la.text);
    p->la.text = 0;
    p->la_valid = 0;
}

static void perr(struct sh_parser *p, int kind, const char *fmt, const char *a, const char *b)
{
    if (p->err) return;
    p->err = kind;
    char m[120];
    ksnprintf(m, sizeof m, fmt, a ? a : "", b ? b : "");
    strlcpy(p->errmsg, m, sizeof p->errmsg);
}
static int peekc(struct sh_parser *p, int o) { return p->pos + o < p->len ? (uint8_t)p->src[p->pos + o] : -1; }
static int is_meta(int c) { return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' || c == '(' || c == ')' || c == '<' || c == '>' || c < 0; }

static int scan_dollar(struct sh_parser *p, struct sbuf *w);
static int scan_bq(struct sh_parser *p, struct sbuf *w);
/* inside "...": up to the closing quote (included) */
static int scan_dq(struct sh_parser *p, struct sbuf *w)
{
    sb_ch(w, '"');
    p->pos++;
    for (;;) {
        int c = peekc(p, 0);
        if (c < 0) { perr(p, 2, "Unterminated quoted string", 0, 0); return -1; }
        if (c == '"') { sb_ch(w, '"'); p->pos++; return 0; }
        if (c == '\\') {
            int d = peekc(p, 1);
            if (d == '\n') { p->pos += 2; p->lineno++; continue; }
            if (d < 0) { perr(p, 2, "Unterminated quoted string", 0, 0); return -1; }
            sb_ch(w, '\\'); sb_ch(w, (char)d); p->pos += 2;
            continue;
        }
        if (c == '$') { if (scan_dollar(p, w)) return -1; continue; }
        if (c == '`') { if (scan_bq(p, w)) return -1; continue; }
        if (c == '\n') p->lineno++;
        sb_ch(w, (char)c);
        p->pos++;
    }
}
static int scan_sq(struct sh_parser *p, struct sbuf *w)
{
    int s = p->pos;
    p->pos++;
    while (p->pos < p->len && p->src[p->pos] != '\'') { if (p->src[p->pos] == '\n') p->lineno++; p->pos++; }
    if (p->pos >= p->len) { perr(p, 2, "Unterminated quoted string", 0, 0); return -1; }
    p->pos++;
    sb_add(w, p->src + s, p->pos - s);
    return 0;
}
static int scan_bq(struct sh_parser *p, struct sbuf *w)
{
    int s = p->pos;
    p->pos++;
    while (p->pos < p->len && p->src[p->pos] != '`') {
        if (p->src[p->pos] == '\\' && p->pos + 1 < p->len) p->pos++;
        if (p->src[p->pos] == '\n') p->lineno++;
        p->pos++;
    }
    if (p->pos >= p->len) { perr(p, 2, "Unterminated quoted string", 0, 0); return -1; }
    p->pos++;
    sb_add(w, p->src + s, p->pos - s);
    return 0;
}
/* $( ... ), $(( ... )), ${ ... } or a plain $ */
static int scan_dollar(struct sh_parser *p, struct sbuf *w)
{
    if (p_stack_left() < SH_STACK_RESERVE) { perr(p, 1, "$( or ${ nested too deeply", 0, 0); return -1; }
    int c = peekc(p, 1);
    if (c != '(' && c != '{') { sb_ch(w, '$'); p->pos++; return 0; }
    int s = p->pos;
    char open = (char)c, close = c == '(' ? ')' : '}';
    int depth = 0;
    p->pos++;
    while (p->pos < p->len) {
        char ch = p->src[p->pos];
        if (ch == '\\' && p->pos + 1 < p->len) { p->pos += 2; continue; }
        if (ch == '\'' && open == '(') {
            p->pos++;
            while (p->pos < p->len && p->src[p->pos] != '\'') p->pos++;
            p->pos++;
            continue;
        }
        if (ch == '"') {
            struct sbuf tmp = {0};
            int r = scan_dq(p, &tmp);
            kmfree(tmp.s);
            if (r) return -1;
            continue;
        }
        if (ch == '`') {
            struct sbuf tmp = {0};
            int r = scan_bq(p, &tmp);
            kmfree(tmp.s);
            if (r) return -1;
            continue;
        }
        if (ch == '#' && open == '(' && p->pos > s && (p->src[p->pos - 1] == ' ' || p->src[p->pos - 1] == '\n' || p->src[p->pos - 1] == '\t')) {
            while (p->pos < p->len && p->src[p->pos] != '\n') p->pos++;
            continue;
        }
        if (ch == '\n') p->lineno++;
        if (ch == open) depth++;
        else if (ch == close && --depth == 0) { p->pos++; sb_add(w, p->src + s, p->pos - s); return 0; }
        p->pos++;
    }
    perr(p, 2, open == '(' ? "end of file unexpected (expecting \")\")" : "Missing '}'", 0, 0);
    return -1;
}
static int scan_word(struct sh_parser *p, struct sbuf *w)
{
    for (;;) {
        int c = peekc(p, 0);
        if (is_meta(c)) return 0;
        if (c == '\\') {
            int d = peekc(p, 1);
            if (d == '\n') { p->pos += 2; p->lineno++; continue; }
            sb_ch(w, '\\');
            if (d >= 0) sb_ch(w, (char)d);
            p->pos += d >= 0 ? 2 : 1;
            continue;
        }
        if (c == '\'') { if (scan_sq(p, w)) return -1; continue; }
        if (c == '"') { if (scan_dq(p, w)) return -1; continue; }
        if (c == '`') { if (scan_bq(p, w)) return -1; continue; }
        if (c == '$') { if (scan_dollar(p, w)) return -1; continue; }
        sb_ch(w, (char)c);
        p->pos++;
    }
}

/* here-documents: the lines after the current newline */
static char *hd_delim(const char *raw, int *quoted)
{
    struct sbuf b = {0};
    *quoted = 0;
    for (const char *s = raw; *s; s++) {
        if (*s == '\'' || *s == '"') { *quoted = 1; continue; }
        if (*s == '\\') { *quoted = 1; if (s[1]) s++; }
        sb_ch(&b, *s);
    }
    return sb_take(&b);
}
static void read_heredocs(struct sh_parser *p)
{
    for (int i = 0; i < p->nhd; i++) {
        struct sh_redir *r = p->hd_pending[i];
        int strip = r->fd < 0;
        if (strip) r->fd = 0;
        struct sbuf body = {0};
        int found = 0;
        while (p->pos < p->len) {
            int ls = p->pos;
            while (p->pos < p->len && p->src[p->pos] != '\n') p->pos++;
            int le = p->pos;
            int had_nl = p->pos < p->len;
            if (had_nl) p->pos++;
            p->lineno++;
            int s = ls;
            if (strip) while (s < le && p->src[s] == '\t') s++;
            if (le - s == (int)strlen(r->word) && !memcmp(p->src + s, r->word, (size_t)(le - s))) { found = 1; break; }
            if (!had_nl) {                /* a last line without newline */
                if (p->sh && !p->sh->interactive) { sb_add(&body, p->src + s, le - s); sb_ch(&body, '\n'); }
                else { p->pos = ls; break; }
                continue;
            }
            sb_add(&body, p->src + s, le - s);
            sb_ch(&body, '\n');
        }
        if (!found && p->sh && p->sh->interactive) { kmfree(body.s); perr(p, 2, "here-document unterminated", 0, 0); return; }
        r->body = sb_take(&body);
    }
    p->nhd = 0;
}

static void lex(struct sh_parser *p, struct tok *t)
{
    t->text = 0;
    t->ionum = -1;
    for (;;) {
        int c = peekc(p, 0);
        if (c == ' ' || c == '\t') { p->pos++; continue; }
        if (c == '\\' && peekc(p, 1) == '\n') { p->pos += 2; p->lineno++; continue; }
        if (c == '#') { while (p->pos < p->len && p->src[p->pos] != '\n') p->pos++; continue; }
        break;
    }
    t->start = p->pos;
    int c = peekc(p, 0), d = peekc(p, 1);
    if (c < 0) { t->type = T_EOF; return; }
    if (c == '\n') {
        p->pos++;
        p->lineno++;
        t->type = T_NL;
        if (p->nhd) read_heredocs(p);
        return;
    }
#define OP2(a, b, ty) if (c == a && d == b) { p->pos += 2; t->type = ty; return; }
    if (c == '<' && d == '<' && peekc(p, 2) == '-') { p->pos += 3; t->type = T_DLESSDASH; return; }
    OP2('&', '&', T_ANDIF) OP2('|', '|', T_ORIF) OP2(';', ';', T_DSEMI) OP2('<', '<', T_DLESS)
    OP2('>', '>', T_DGREAT) OP2('<', '&', T_LESSAND) OP2('>', '&', T_GREATAND) OP2('<', '>', T_LESSGREAT)
    OP2('>', '|', T_CLOBBER)
    switch (c) {
    case ';': p->pos++; t->type = T_SEMI; return;
    case '&': p->pos++; t->type = T_AMP; return;
    case '|': p->pos++; t->type = T_PIPE; return;
    case '(': p->pos++; t->type = T_LPAREN; return;
    case ')': p->pos++; t->type = T_RPAREN; return;
    case '<': p->pos++; t->type = T_LESS; return;
    case '>': p->pos++; t->type = T_GREAT; return;
    }
    struct sbuf w = {0};
    if (scan_word(p, &w)) { kmfree(w.s); t->type = T_EOF; return; }
    t->type = T_WORD;
    t->text = sb_take(&w);
    int all_digits = t->text[0] != 0;
    for (char *s = t->text; *s; s++) if (!k_isdigit((uint8_t)*s)) all_digits = 0;
    if (all_digits && (peekc(p, 0) == '<' || peekc(p, 0) == '>') && strlen(t->text) < 4) {
        t->type = T_IONUM;
        t->ionum = (int)kstrtol(t->text, 0, 10);
    }
}
static struct tok *peek(struct sh_parser *p)
{
    if (!p->la_valid) { lex(p, &p->la); p->la_valid = 1; }
    return &p->la;
}
static void consume(struct sh_parser *p, char **text)
{
    peek(p);
    if (text) *text = p->la.text;
    else kmfree(p->la.text);
    p->la.text = 0;
    p->la_valid = 0;
}
static int is_word(struct sh_parser *p, const char *w)
{
    struct tok *t = peek(p);
    return t->type == T_WORD && !strcmp(t->text, w);
}
static void unexpected(struct sh_parser *p)
{
    struct tok *t = peek(p);
    if (t->type == T_EOF) { if (!p->err) perr(p, 2, "end of file unexpected", 0, 0); return; }
    if (t->type == T_WORD) perr(p, 1, "\"%s\" unexpected", t->text, 0);
    else perr(p, 1, "\"%s\" unexpected", tok_names[t->type], 0);
}
static int expect_word(struct sh_parser *p, const char *w)
{
    if (is_word(p, w)) { consume(p, 0); return 0; }
    struct tok *t = peek(p);
    if (t->type == T_EOF) perr(p, 2, "end of file unexpected (expecting \"%s\")", w, 0);
    else if (t->type == T_WORD) perr(p, 1, "\"%s\" unexpected (expecting \"%s\")", t->text, w);
    else perr(p, 1, "\"%s\" unexpected (expecting \"%s\")", tok_names[t->type], w);
    return -1;
}
static void linebreak(struct sh_parser *p) { while (!p->err && peek(p)->type == T_NL) consume(p, 0); }

static struct sh_node *node(int type, int line)
{
    struct sh_node *n = kzalloc(sizeof *n);
    if (n) { n->type = type; n->lineno = line; }
    return n;
}
static void strv_push(char ***v, int *n, char *s)
{
    char **nv = krealloc(*v, sizeof(char *) * (size_t)(*n + 2));
    if (!nv) { kmfree(s); return; }
    nv[(*n)++] = s;
    nv[*n] = 0;
    *v = nv;
}
static void kids_push(struct sh_node *n, struct sh_node *k)
{
    struct sh_node **nk = krealloc(n->kids, sizeof(*nk) * (size_t)(n->nkids + 1));
    if (!nk) { sh_node_free(k); return; }
    nk[n->nkids++] = k;
    n->kids = nk;
}

static const char *const reserved[] = { "if", "then", "else", "elif", "fi", "do", "done", "case", "esac",
                                        "while", "until", "for", "in", "{", "}", "!", 0 };
static int is_reserved(const char *w)
{
    for (int i = 0; reserved[i]; i++) if (!strcmp(w, reserved[i])) return 1;
    return 0;
}
static int is_terminator(struct sh_parser *p)
{
    struct tok *t = peek(p);
    if (t->type == T_EOF || t->type == T_RPAREN || t->type == T_DSEMI) return 1;
    if (t->type != T_WORD) return 0;
    static const char *const term[] = { "then", "else", "elif", "fi", "do", "done", "esac", "}", 0 };
    for (int i = 0; term[i]; i++) if (!strcmp(t->text, term[i])) return 1;
    return 0;
}

static struct sh_node *parse_and_or(struct sh_parser *p);
static struct sh_node *parse_command(struct sh_parser *p);

/* list of and_or's separated by ; & and (in compound lists) newlines */
static struct sh_node *parse_list(struct sh_parser *p, int compound)
{
    struct sh_node *head = 0;
    for (;;) {
        if (compound) { linebreak(p); if (is_terminator(p)) break; }
        struct sh_node *a = parse_and_or(p);
        if (!a) { sh_node_free(head); return 0; }
        struct tok *t = peek(p);
        if (t->type == T_AMP) {
            struct sh_node *as = node(N_ASYNC, a->lineno);
            as->a = a;
            a = as;
        }
        if (!head) head = a;
        else {
            struct sh_node *s = node(N_SEQ, head->lineno);
            s->a = head;
            s->b = a;
            head = s;
        }
        if (t->type == T_SEMI || t->type == T_AMP) {
            consume(p, 0);
            if (!compound) {
                struct tok *u = peek(p);
                if (u->type == T_NL || u->type == T_EOF) break;
            }
            continue;
        }
        if (compound && t->type == T_NL) continue;
        break;
    }
    if (compound && !head && !p->err) {
        struct tok *t = peek(p);
        if (t->type == T_EOF) perr(p, 2, "end of file unexpected", 0, 0);
        else unexpected(p);
    }
    return head;
}
static struct sh_node *parse_pipeline(struct sh_parser *p)
{
    int bang = 0, timed = 0, line = p->lineno;
    while (is_word(p, "!") || is_word(p, "time")) {
        if (is_word(p, "!")) bang = !bang;
        else timed = 1;
        consume(p, 0);
    }
    struct sh_node *c = parse_command(p);
    if (!c) return 0;
    struct sh_node *pl = 0;
    while (peek(p)->type == T_PIPE) {
        consume(p, 0);
        if (!pl) { pl = node(N_PIPE, line); kids_push(pl, c); }
        linebreak(p);
        struct sh_node *d = parse_command(p);
        if (!d) { sh_node_free(pl); return 0; }
        kids_push(pl, d);
    }
    if (!pl && (bang || timed)) { pl = node(N_PIPE, line); kids_push(pl, c); }
    if (!pl) return c;
    pl->bang = bang;
    if (timed) { struct sh_node *t = node(N_TIME, line); t->a = pl; return t; }
    return pl;
}
static struct sh_node *parse_and_or(struct sh_parser *p)
{
    struct sh_node *a = parse_pipeline(p);
    while (a) {
        int t = peek(p)->type;
        if (t != T_ANDIF && t != T_ORIF) break;
        consume(p, 0);
        linebreak(p);
        struct sh_node *b = parse_pipeline(p);
        if (!b) { sh_node_free(a); return 0; }
        struct sh_node *n = node(t == T_ANDIF ? N_AND : N_OR, a->lineno);
        n->a = a;
        n->b = b;
        a = n;
    }
    return a;
}

static int is_redir_tok(int t) { return t == T_IONUM || (t >= T_LESS && t <= T_CLOBBER); }
static int parse_redir(struct sh_parser *p, struct sh_redir **list)
{
    int fd = -1;
    if (peek(p)->type == T_IONUM) { fd = p->la.ionum; consume(p, 0); }
    int t = peek(p)->type;
    if (!(t >= T_LESS && t <= T_CLOBBER)) { unexpected(p); return -1; }
    consume(p, 0);
    struct tok *w = peek(p);
    if (w->type != T_WORD) {
        if (w->type == T_EOF) perr(p, 2, "end of file unexpected (expecting word)", 0, 0);
        else perr(p, 1, "\"%s\" unexpected (expecting word)", w->type == T_WORD ? w->text : tok_names[w->type], 0);
        return -1;
    }
    struct sh_redir *r = kzalloc(sizeof *r);
    if (!r) return -1;
    char *word;
    consume(p, &word);
    static const int map[] = { [T_LESS] = R_IN, [T_GREAT] = R_OUT, [T_DGREAT] = R_APPEND, [T_LESSAND] = R_DUPIN,
                               [T_GREATAND] = R_DUPOUT, [T_LESSGREAT] = R_RDWR, [T_DLESS] = R_HEREDOC,
                               [T_DLESSDASH] = R_HEREDOC, [T_CLOBBER] = R_CLOBBER };
    r->type = map[t];
    r->fd = fd >= 0 ? fd : (r->type == R_IN || r->type == R_DUPIN || r->type == R_RDWR || r->type == R_HEREDOC) ? 0 : 1;
    if (r->type == R_HEREDOC) {
        r->word = hd_delim(word, &r->quoted);
        kmfree(word);
        if (t == T_DLESSDASH) r->fd = fd >= 0 ? fd : 0, r->fd = r->fd ? r->fd : -1;
        if (t == T_DLESSDASH && fd > 0) r->fd = fd;      /* (strip flag only applies to fd 0 form; rare) */
        if (p->nhd < 16) p->hd_pending[p->nhd++] = r;
    } else {
        r->word = word;
    }
    struct sh_redir **pp = list;
    while (*pp) pp = &(*pp)->next;
    *pp = r;
    return 0;
}
static int parse_redirs(struct sh_parser *p, struct sh_node *n)
{
    while (!p->err && is_redir_tok(peek(p)->type))
        if (parse_redir(p, &n->redir)) return -1;
    return p->err ? -1 : 0;
}
static int is_assignment(const char *w)
{
    const char *e = strchr(w, '=');
    return e && e != w && sh_valid_name(w, (int)(e - w));
}

static struct sh_node *parse_compound_body(struct sh_parser *p, const char *end)
{
    struct sh_node *b = parse_list(p, 1);
    if (!b) return 0;
    if (expect_word(p, end)) { sh_node_free(b); return 0; }
    return b;
}
static struct sh_node *parse_if(struct sh_parser *p, int line)
{
    struct sh_node *n = node(N_IF, line);
    n->a = parse_list(p, 1);
    if (!n->a || expect_word(p, "then")) { sh_node_free(n); return 0; }
    n->b = parse_list(p, 1);
    if (!n->b) { sh_node_free(n); return 0; }
    if (is_word(p, "elif")) {
        int l = p->lineno;
        consume(p, 0);
        n->c = parse_if(p, l);
        if (!n->c) { sh_node_free(n); return 0; }
        return n;
    }
    if (is_word(p, "else")) {
        consume(p, 0);
        n->c = parse_list(p, 1);
        if (!n->c) { sh_node_free(n); return 0; }
    }
    if (expect_word(p, "fi")) { sh_node_free(n); return 0; }
    return n;
}
static struct sh_node *parse_for(struct sh_parser *p, int line)
{
    struct tok *t = peek(p);
    if (t->type != T_WORD || !sh_valid_name(t->text, (int)strlen(t->text))) {
        if (t->type == T_EOF) perr(p, 2, "end of file unexpected (expecting word)", 0, 0);
        else perr(p, 1, "Bad for loop variable", 0, 0);
        return 0;
    }
    struct sh_node *n = node(N_FOR, line);
    consume(p, &n->name);
    linebreak(p);
    n->nwords = -1;
    if (is_word(p, "in")) {
        consume(p, 0);
        n->nwords = 0;
        while (peek(p)->type == T_WORD) {
            char *w;
            consume(p, &w);
            strv_push(&n->words, &n->nwords, w);
        }
        if (peek(p)->type == T_SEMI) consume(p, 0);
        else if (peek(p)->type != T_NL) { unexpected(p); sh_node_free(n); return 0; }
    } else if (peek(p)->type == T_SEMI) consume(p, 0);
    linebreak(p);
    if (expect_word(p, "do")) { sh_node_free(n); return 0; }
    n->a = parse_compound_body(p, "done");
    if (!n->a) { sh_node_free(n); return 0; }
    return n;
}
static struct sh_node *parse_case(struct sh_parser *p, int line)
{
    struct tok *t = peek(p);
    if (t->type != T_WORD) { if (t->type == T_EOF) perr(p, 2, "end of file unexpected (expecting word)", 0, 0); else unexpected(p); return 0; }
    struct sh_node *n = node(N_CASE, line);
    char *w;
    consume(p, &w);
    strv_push(&n->words, &n->nwords, w);
    linebreak(p);
    if (expect_word(p, "in")) { sh_node_free(n); return 0; }
    linebreak(p);
    while (!is_word(p, "esac")) {
        if (p->err) { sh_node_free(n); return 0; }
        struct sh_node *it = node(N_CASEITEM, p->lineno);
        if (peek(p)->type == T_LPAREN) consume(p, 0);
        for (;;) {
            t = peek(p);
            if (t->type != T_WORD) {
                if (t->type == T_EOF) perr(p, 2, "end of file unexpected (expecting \")\")", 0, 0);
                else unexpected(p);
                sh_node_free(it); sh_node_free(n); return 0;
            }
            consume(p, &w);
            strv_push(&it->words, &it->nwords, w);
            if (peek(p)->type == T_PIPE) { consume(p, 0); continue; }
            break;
        }
        if (peek(p)->type != T_RPAREN) {
            if (peek(p)->type == T_EOF) perr(p, 2, "end of file unexpected (expecting \")\")", 0, 0);
            else unexpected(p);
            sh_node_free(it); sh_node_free(n); return 0;
        }
        consume(p, 0);
        linebreak(p);
        if (!is_word(p, "esac") && peek(p)->type != T_DSEMI) {
            it->a = parse_list(p, 1);
            if (!it->a) { sh_node_free(it); sh_node_free(n); return 0; }
        }
        kids_push(n, it);
        if (peek(p)->type == T_DSEMI) { consume(p, 0); linebreak(p); continue; }
        if (!is_word(p, "esac")) {
            if (peek(p)->type == T_EOF) perr(p, 2, "end of file unexpected (expecting \"esac\")", 0, 0);
            else unexpected(p);
            sh_node_free(n); return 0;
        }
    }
    consume(p, 0);
    return n;
}
static struct sh_node *parse_command(struct sh_parser *p)
{
    struct tok *t = peek(p);
    int line = p->lineno;
    if (p->err) return 0;
    if (p_stack_left() < SH_STACK_RESERVE) { perr(p, 1, "commands nested too deeply", 0, 0); return 0; }
    struct sh_node *n = 0;
    if (t->type == T_LPAREN) {
        consume(p, 0);
        n = node(N_SUBSHELL, line);
        n->a = parse_list(p, 1);
        if (!n->a) { sh_node_free(n); return 0; }
        if (peek(p)->type != T_RPAREN) {
            if (peek(p)->type == T_EOF) perr(p, 2, "end of file unexpected (expecting \")\")", 0, 0);
            else unexpected(p);
            sh_node_free(n); return 0;
        }
        consume(p, 0);
    } else if (t->type == T_WORD && is_reserved(t->text)) {
        char *w;
        consume(p, &w);
        if (!strcmp(w, "{")) { n = node(N_GROUP, line); n->a = parse_compound_body(p, "}"); if (!n->a) { sh_node_free(n); n = 0; } }
        else if (!strcmp(w, "if")) n = parse_if(p, line);
        else if (!strcmp(w, "while") || !strcmp(w, "until")) {
            n = node(w[0] == 'w' ? N_WHILE : N_UNTIL, line);
            n->a = parse_list(p, 1);
            if (!n->a || expect_word(p, "do") || !(n->b = parse_compound_body(p, "done"))) { sh_node_free(n); n = 0; }
        }
        else if (!strcmp(w, "for")) n = parse_for(p, line);
        else if (!strcmp(w, "case")) n = parse_case(p, line);
        else { perr(p, 1, "\"%s\" unexpected", w, 0); }
        kmfree(w);
        if (!n) return 0;
    } else {
        /* a function definition, or a simple command */
        if (t->type == T_WORD && sh_valid_name(t->text, (int)strlen(t->text)) && p->pos < p->len) {
            int save = p->pos, sline = p->lineno;
            while (save < p->len && (p->src[save] == ' ' || p->src[save] == '\t')) save++;
            if (save < p->len && p->src[save] == '(') {
                int q = save + 1;
                while (q < p->len && (p->src[q] == ' ' || p->src[q] == '\t')) q++;
                if (q < p->len && p->src[q] == ')') {
                    char *name;
                    consume(p, &name);
                    p->pos = q + 1;
                    (void)sline;
                    linebreak(p);
                    struct sh_node *body = parse_command(p);
                    if (!body) { kmfree(name); return 0; }
                    n = node(N_FUNC, line);
                    n->name = name;
                    n->a = body;
                    return n;
                }
            }
        }
        n = node(N_CMD, line);
        int cmdpos = 1;
        for (;;) {
            t = peek(p);
            if (p->err) { sh_node_free(n); return 0; }
            if (is_redir_tok(t->type)) { if (parse_redir(p, &n->redir)) { sh_node_free(n); return 0; } continue; }
            if (t->type != T_WORD) break;
            if (cmdpos && !n->nwords && is_assignment(t->text)) {
                char *w;
                consume(p, &w);
                strv_push(&n->assigns, &n->nassigns, w);
                continue;
            }
            if (!n->nwords && p->sh && p->alias_depth < 16) {
                struct sh_alias *al = sh_findalias(p->sh, t->text);
                if (al) {          /* splice the alias text into the input */
                    int start = t->start, endp = p->pos;
                    int vl = (int)strlen(al->val);
                    char *ns = kmalloc((size_t)(p->len - (endp - start) + vl + 1));
                    if (ns) {
                        memcpy(ns, p->src, (size_t)start);
                        memcpy(ns + start, al->val, (size_t)vl);
                        memcpy(ns + start + vl, p->src + endp, (size_t)(p->len - endp));
                        p->len = p->len - (endp - start) + vl;
                        ns[p->len] = 0;
                        kmfree(p->src);
                        p->src = ns;
                        p->pos = start;
                        consume(p, 0);
                        p->la_valid = 0;
                        p->pos = start;
                        p->alias_depth++;
                        continue;
                    }
                }
            }
            char *w;
            consume(p, &w);
            strv_push(&n->words, &n->nwords, w);
            cmdpos = 0;
        }
        p->alias_depth = 0;
        if (!n->nwords && !n->nassigns && !n->redir) {
            sh_node_free(n);
            unexpected(p);
            return 0;
        }
        return n;
    }
    if (parse_redirs(p, n)) { sh_node_free(n); return 0; }
    return n;
}

int sh_parse_next(struct sh_parser *p, struct sh_node **out)
{
    *out = 0;
    linebreak(p);
    if (p->err) return -1;
    if (peek(p)->type == T_EOF) return 0;
    struct sh_node *n = parse_list(p, 0);
    if (!n || p->err) { sh_node_free(n); if (!p->err) perr(p, 1, "syntax error", 0, 0); return -1; }
    struct tok *t = peek(p);
    if (t->type == T_NL) consume(p, 0);
    else if (t->type != T_EOF) { unexpected(p); sh_node_free(n); return -1; }
    if (p->nhd) {                         /* here-docs announced on the last line with no newline */
        perr(p, 2, "end of file unexpected (expecting here-document)", 0, 0);
        if (p->sh && !p->sh->interactive) { p->err = 0; read_heredocs(p); }
        else { sh_node_free(n); return -1; }
    }
    if (p->err) { sh_node_free(n); return -1; }
    *out = n;
    return 1;
}

/* ------------------------------------------------------------- copying */
static char **strv_dup(char **v, int n)
{
    if (!v || n <= 0) return 0;
    char **o = kmalloc(sizeof(char *) * (size_t)(n + 1));
    if (!o) return 0;
    for (int i = 0; i < n; i++) o[i] = kstrdup(v[i]);
    o[n] = 0;
    return o;
}
struct sh_node *sh_node_dup(const struct sh_node *n)
{
    if (!n) return 0;
    struct sh_node *c = kmalloc(sizeof *c);
    if (!c) return 0;
    *c = *n;
    c->a = sh_node_dup(n->a);
    c->b = sh_node_dup(n->b);
    c->c = sh_node_dup(n->c);
    c->words = strv_dup(n->words, n->nwords);
    c->assigns = strv_dup(n->assigns, n->nassigns);
    c->name = n->name ? kstrdup(n->name) : 0;
    c->redir = 0;
    struct sh_redir **pp = &c->redir;
    for (struct sh_redir *r = n->redir; r; r = r->next) {
        struct sh_redir *d = kmalloc(sizeof *d);
        *d = *r;
        d->next = 0;
        d->word = r->word ? kstrdup(r->word) : 0;
        d->body = r->body ? kstrdup(r->body) : 0;
        *pp = d;
        pp = &d->next;
    }
    c->kids = 0;
    if (n->nkids) {
        c->kids = kmalloc(sizeof(*c->kids) * (size_t)n->nkids);
        for (int i = 0; i < n->nkids; i++) c->kids[i] = sh_node_dup(n->kids[i]);
    }
    return c;
}
void sh_node_free(struct sh_node *n)
{
    if (!n) return;
    sh_node_free(n->a);
    sh_node_free(n->b);
    sh_node_free(n->c);
    for (int i = 0; i < n->nwords; i++) kmfree(n->words[i]);
    kmfree(n->words);
    for (int i = 0; i < n->nassigns; i++) kmfree(n->assigns[i]);
    kmfree(n->assigns);
    kmfree(n->name);
    for (struct sh_redir *r = n->redir, *x; r; r = x) { x = r->next; kmfree(r->word); kmfree(r->body); kmfree(r); }
    for (int i = 0; i < n->nkids; i++) sh_node_free(n->kids[i]);
    kmfree(n->kids);
    kmfree(n);
}
