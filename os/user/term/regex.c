/* regex.c -- POSIX regular expressions (BRE and ERE, with the GNU
 * extensions \+ \? \| \< \> \b \w \W \s \S) for grep, sed and expr.
 *
 * The pattern compiles to a tree; matching is backtracking with a step
 * budget.  rx_exec finds the leftmost match; with `longest` (the default
 * unless RX_NOSUB) it keeps exploring alternatives at that position and
 * returns the longest one, as POSIX wants.
 *
 * The stack: matching recurses for each node it passes, so a repetition of
 * one character (".*", "[^,]*", "a\{2,\}") is a loop, not a frame for each
 * character (a long line under ".*" overflowed dvsh's 8 MiB stack:  What still recurses (a
 * repeated group over a long line, a huge pattern) stops when less than RX_STACK_RESERVE of the
 * stack is left: rx_exec answers no match and rx_too_deep() says so, and
 * grep, sed and expr report it. */
#include "r3apps.h"
#include "dvsh.h"

enum { R_CHAR = 1, R_ANY, R_SET, R_BOL, R_EOL, R_GROUP, R_BREF, R_ALT, R_CAT, R_REP, R_WORDB, R_NWORDB, R_WBEG, R_WEND, R_EMPTY };
struct rnode {
    uint8_t type, neg, grp;
    uint8_t ch;
    int min, max;                 /* R_REP; max -1 = unbounded */
    struct rnode *a, *b;          /* ALT/CAT children; REP/GROUP body in a */
    uint8_t set[32];
};
struct regex {
    struct rnode *root;
    int flags, ngroups;
};
static const char *rx_err;
static int rx_deep;                 /* rx_exec gave up: too deep for the stack */
int rx_too_deep(void) { int d = rx_deep; rx_deep = 0; return d; }
const char *rx_error(void) { return rx_err ? rx_err : "Invalid regular expression"; }

struct rc { const char *p; int ere, icase, ngroups, err; };
static struct rnode *rnew(int t)
{
    struct rnode *n = kzalloc(sizeof *n);
    if (n) n->type = (uint8_t)t;
    return n;
}
static void rfree(struct rnode *n)
{
    while (n) {                     /* a chain of CATs or ALTs grows on the a side: a loop there */
        struct rnode *a = n->a;
        rfree(n->b);
        kmfree(n);
        n = a;
    }
}
static void set_add(uint8_t *s, int c) { s[(uint8_t)c >> 3] |= (uint8_t)(1 << (c & 7)); }
static int set_has(const uint8_t *s, int c) { return s[(uint8_t)c >> 3] >> (c & 7) & 1; }
static int cls(const char *name, int len, int c)
{
#define C(n, e) if (len == (int)sizeof(n) - 1 && !memcmp(name, n, (size_t)len)) return (e);
    C("alpha", k_isalpha(c)) C("digit", k_isdigit(c)) C("alnum", k_isalnum(c)) C("upper", k_isupper(c))
    C("lower", k_islower(c)) C("space", k_isspace(c)) C("blank", c == ' ' || c == '\t')
    C("punct", c > 32 && c < 127 && !k_isalnum(c)) C("print", c >= 32 && c < 127) C("graph", c > 32 && c < 127)
    C("cntrl", c < 32 || c == 127) C("xdigit", k_isxdigit(c))
    return -1;
#undef C
}
static struct rnode *parse_set(struct rc *r)
{
    struct rnode *n = rnew(R_SET);
    const char *p = r->p;
    if (*p == '^') { n->neg = 1; p++; }
    int first = 1;
    while (*p && (*p != ']' || first)) {
        first = 0;
        if (p[0] == '[' && (p[1] == ':' || p[1] == '=' || p[1] == '.')) {
            char k = p[1];
            const char *e = p + 2;
            while (*e && !(e[0] == k && e[1] == ']')) e++;
            if (!*e) { r->err = 1; rx_err = "Unmatched [, [^, [:, [., or [="; return n; }
            if (k == ':') {
                int any = 0;
                for (int c = 1; c < 256; c++) { int m = cls(p + 2, (int)(e - p - 2), c); if (m < 0) { r->err = 1; rx_err = "Invalid character class name"; return n; } if (m) { set_add(n->set, c); any = 1; } }
                (void)any;
            } else set_add(n->set, p[2]);
            p = e + 2;
            continue;
        }
        int lo = (uint8_t)*p++, hi = lo;
        if (p[0] == '-' && p[1] && p[1] != ']') { hi = (uint8_t)p[1]; p += 2; }
        if (hi < lo) { r->err = 1; rx_err = "Invalid range end"; return n; }
        for (int c = lo; c <= hi; c++) {
            set_add(n->set, c);
            if (r->icase) { set_add(n->set, k_tolower(c)); set_add(n->set, k_toupper(c)); }
        }
    }
    if (*p != ']') { r->err = 1; rx_err = "Unmatched [, [^, [:, [., or [="; return n; }
    r->p = p + 1;
    return n;
}
static struct rnode *parse_alt(struct rc *r, int depth);
static struct rnode *class_node(const char *chars, int neg, int word)
{
    struct rnode *n = rnew(R_SET);
    n->neg = (uint8_t)neg;
    for (int c = 1; c < 256; c++)
        if (word ? (k_isalnum(c) || c == '_') : (strchr(chars, c) != 0)) set_add(n->set, c);
    return n;
}
static struct rnode *parse_atom(struct rc *r, int depth, int at_start)
{
    const char *p = r->p;
    char c = *p;
    struct rnode *n;
    if (c == '\\') {
        char d = p[1];
        if (!d) { r->err = 1; rx_err = "Trailing backslash"; return 0; }
        r->p = p + 2;
        if (!r->ere && d == '(') goto group;
        if (k_isdigit((uint8_t)d) && d != '0') {
            n = rnew(R_BREF);
            n->grp = (uint8_t)(d - '0');
            if (n->grp > r->ngroups) { r->err = 1; rx_err = "Invalid back reference"; }
            return n;
        }
        switch (d) {
        case 'w': return class_node(0, 0, 1);
        case 'W': return class_node(0, 1, 1);
        case 's': return class_node(" \t\n\r\f\v", 0, 0);
        case 'S': return class_node(" \t\n\r\f\v", 1, 0);
        case '<': return rnew(R_WBEG);
        case '>': return rnew(R_WEND);
        case 'b': return rnew(R_WORDB);
        case 'B': return rnew(R_NWORDB);
        case 'n': n = rnew(R_CHAR); n->ch = '\n'; return n;
        case 't': n = rnew(R_CHAR); n->ch = '\t'; return n;
        }
        n = rnew(R_CHAR);
        n->ch = (uint8_t)d;
        return n;
    }
    r->p = p + 1;
    if (c == '.') return rnew(R_ANY);
    if (c == '[') { r->p = p + 1; return parse_set(r); }
    if (c == '^' && (r->ere || at_start)) return rnew(R_BOL);
    if (c == '$' && (r->ere || p[1] == 0 || (p[1] == '\\' && (p[2] == ')' || p[2] == '|')))) return rnew(R_EOL);
    if (r->ere && c == '(') {
    group:;
        int g = ++r->ngroups;
        struct rnode *body = parse_alt(r, depth + 1);
        if (r->err) { rfree(body); return 0; }
        if (r->ere ? *r->p != ')' : !(r->p[0] == '\\' && r->p[1] == ')')) { r->err = 1; rx_err = "Unmatched ( or \\("; rfree(body); return 0; }
        r->p += r->ere ? 1 : 2;
        n = rnew(R_GROUP);
        n->grp = (uint8_t)g;
        n->a = body;
        return n;
    }
    if (r->ere && (c == '*' || c == '+' || c == '?') && at_start) { n = rnew(R_CHAR); n->ch = (uint8_t)c; return n; }
    n = rnew(R_CHAR);
    n->ch = (uint8_t)c;
    if (r->icase && k_isalpha((uint8_t)c)) {
        n->type = R_SET;
        set_add(n->set, k_tolower((uint8_t)c));
        set_add(n->set, k_toupper((uint8_t)c));
    }
    return n;
}
static int parse_bound(struct rc *r, int *mn, int *mx)
{
    const char *p = r->p;
    if (!k_isdigit((uint8_t)*p)) { if (r->ere) return 0; r->err = 1; rx_err = "Invalid content of \\{\\}"; return -1; }
    *mn = (int)kstrtol(p, (char **)&p, 10);
    *mx = *mn;
    if (*p == ',') { p++; *mx = k_isdigit((uint8_t)*p) ? (int)kstrtol(p, (char **)&p, 10) : -1; }
    if (r->ere ? *p != '}' : !(p[0] == '\\' && p[1] == '}')) { if (r->ere) return 0; r->err = 1; rx_err = "Unmatched \\{"; return -1; }
    r->p = p + (r->ere ? 1 : 2);
    if (*mx >= 0 && *mx < *mn) { r->err = 1; rx_err = "Invalid content of \\{\\}"; return -1; }
    return 1;
}
static int at_branch_end(struct rc *r)
{
    const char *p = r->p;
    if (!*p) return 1;
    if (r->ere) return *p == '|' || *p == ')';
    return p[0] == '\\' && (p[1] == '|' || p[1] == ')');
}
static struct rnode *parse_cat(struct rc *r, int depth)
{
    struct rnode *head = 0;
    int start = 1;
    while (!r->err && !at_branch_end(r)) {
        struct rnode *a = parse_atom(r, depth, start);
        if (!a) break;
        start = a->type == R_BOL && !r->ere;
        for (;;) {
            const char *p = r->p;
            int mn, mx;
            if (*p == '*' && !(a->type == R_BOL)) { r->p++; mn = 0; mx = -1; }
            else if (r->ere && *p == '+') { r->p++; mn = 1; mx = -1; }
            else if (r->ere && *p == '?') { r->p++; mn = 0; mx = 1; }
            else if (!r->ere && p[0] == '\\' && p[1] == '+') { r->p += 2; mn = 1; mx = -1; }
            else if (!r->ere && p[0] == '\\' && p[1] == '?') { r->p += 2; mn = 0; mx = 1; }
            else if (r->ere && *p == '{') { r->p++; int k = parse_bound(r, &mn, &mx); if (k <= 0) { if (!k) r->p--; if (!k) goto lit; break; } }
            else if (!r->ere && p[0] == '\\' && p[1] == '{') { r->p += 2; if (parse_bound(r, &mn, &mx) < 0) break; }
            else break;
            struct rnode *rep = rnew(R_REP);
            rep->min = mn;
            rep->max = mx;
            rep->a = a;
            a = rep;
            continue;
        lit:
            break;
        }
        if (!head) head = a;
        else { struct rnode *c = rnew(R_CAT); c->a = head; c->b = a; head = c; }
    }
    return head ? head : rnew(R_EMPTY);
}
static struct rnode *parse_alt(struct rc *r, int depth)
{
    if (p_stack_left() < RX_STACK_RESERVE) { r->err = 1; rx_err = "Regular expression too big"; return 0; }
    struct rnode *a = parse_cat(r, depth);
    while (!r->err && (r->ere ? *r->p == '|' : (r->p[0] == '\\' && r->p[1] == '|'))) {
        r->p += r->ere ? 1 : 2;
        struct rnode *b = parse_cat(r, depth);
        struct rnode *n = rnew(R_ALT);
        n->a = a;
        n->b = b;
        a = n;
    }
    if (!depth && !r->err && *r->p) {
        if (r->ere && *r->p == ')') { /* an unmatched ) is a literal in ERE */
            r->p++;
            struct rnode *lit = rnew(R_CHAR); lit->ch = ')';
            struct rnode *c = rnew(R_CAT); c->a = a; c->b = lit;
            struct rnode *rest = parse_alt(r, depth);
            struct rnode *c2 = rnew(R_CAT); c2->a = c; c2->b = rest;
            return c2;
        }
        r->err = 1;
        rx_err = "Unmatched ) or \\)";
    }
    return a;
}
int rx_compile(struct regex **out, const char *pat, int flags)
{
    struct rc r = { .p = pat, .ere = !!(flags & RX_EXTENDED), .icase = !!(flags & RX_ICASE) };
    rx_err = 0;
    struct rnode *root = parse_alt(&r, 0);
    if (r.err) { rfree(root); *out = 0; return -EINVAL; }
    struct regex *x = kzalloc(sizeof *x);
    x->root = root;
    x->flags = flags;
    x->ngroups = r.ngroups;
    *out = x;
    return 0;
}
void rx_free(struct regex *r) { if (r) { rfree(r->root); kmfree(r); } }

/* ------------------------------------------------------------ matching */
struct mx {
    const char *s;
    int n, notbol, icase, longest, deep;
    long steps;
    int best;                      /* longest end so far, -1 none */
    struct rx_match cap[10], bestcap[10];
};
struct cont { struct rnode *node; const struct cont *next; int repcount; struct rnode *rep; int repstart; int grp; int grpstart; };
static int isword(int c) { return k_isalnum(c) || c == '_'; }
static int m(struct mx *x, struct rnode *n, int pos, const struct cont *k);
static int next(struct mx *x, int pos, const struct cont *k)
{
    if (!k) {
        if (pos > x->best) { x->best = pos; memcpy(x->bestcap, x->cap, sizeof x->cap); }
        return !x->longest || pos == x->n;
    }
    if (k->grp) {                       /* closing a group */
        struct rx_match save = x->cap[k->grp];
        x->cap[k->grp].so = k->grpstart;
        x->cap[k->grp].eo = pos;
        if (next(x, pos, k->next)) return 1;
        x->cap[k->grp] = save;
        return 0;
    }
    if (k->rep) {                       /* one more iteration of a repetition, or leave it */
        struct rnode *r = k->rep;
        int cnt = k->repcount;
        if (cnt >= r->min && pos == k->repstart && cnt > 0) return 0;   /* an empty iteration: stop */
        if (r->max < 0 || cnt < r->max) {
            struct cont again = { .rep = r, .repcount = cnt + 1, .repstart = pos, .next = k->next };
            if (m(x, r->a, pos, &again)) return 1;
        }
        if (cnt >= r->min) return next(x, pos, k->next);
        return 0;
    }
    return m(x, k->node, pos, k->next);
}
/* does the one-character node n (R_CHAR, R_ANY, R_SET) take s[pos]? */
static int one(const struct mx *x, const struct rnode *n, int pos)
{
    const char *s = x->s;
    if (pos >= x->n) return 0;
    if (n->type == R_CHAR) return (uint8_t)s[pos] == n->ch || (x->icase && k_tolower((uint8_t)s[pos]) == k_tolower(n->ch));
    if (n->type == R_ANY) return s[pos] != '\n';
    return (set_has(n->set, (uint8_t)s[pos]) ^ n->neg) && !(n->neg && s[pos] == '\n');
}
static int m(struct mx *x, struct rnode *n, int pos, const struct cont *k)
{
    if (x->deep) return 0;
    if (++x->steps > 2000000) return x->best >= 0;
    if (x->steps % 4096 == 0) task_yield();
    if (p_stack_left() < RX_STACK_RESERVE) { x->deep = 1; return 0; }
    const char *s = x->s;
    switch (n->type) {
    case R_EMPTY: return next(x, pos, k);
    case R_CHAR: case R_ANY: case R_SET:
        return one(x, n, pos) ? next(x, pos + 1, k) : 0;
    case R_BOL: return (pos == 0 && !x->notbol) || (pos > 0 && s[pos - 1] == '\n' && 0) ? next(x, pos, k) : 0;
    case R_EOL: return pos == x->n ? next(x, pos, k) : 0;
    case R_WORDB: case R_NWORDB: case R_WBEG: case R_WEND: {
        int a = pos > 0 && isword((uint8_t)s[pos - 1]), b = pos < x->n && isword((uint8_t)s[pos]);
        int ok = n->type == R_WORDB ? a != b : n->type == R_NWORDB ? a == b : n->type == R_WBEG ? !a && b : a && !b;
        return ok ? next(x, pos, k) : 0; }
    case R_BREF: {
        struct rx_match c = x->cap[n->grp];
        if (c.so < 0) return 0;
        int l = c.eo - c.so;
        if (pos + l > x->n) return 0;
        for (int i = 0; i < l; i++) {
            int p = (uint8_t)s[c.so + i], q = (uint8_t)s[pos + i];
            if (p != q && !(x->icase && k_tolower(p) == k_tolower(q))) return 0;
        }
        return next(x, pos + l, k); }
    case R_CAT: {
        struct cont c = { .node = n->b, .next = k };
        return m(x, n->a, pos, &c); }
    case R_ALT:
        if (m(x, n->a, pos, k)) return 1;
        return m(x, n->b, pos, k);
    case R_GROUP: {
        struct cont c = { .grp = n->grp, .grpstart = pos, .next = k };
        return m(x, n->a, pos, &c); }
    case R_REP: {
        struct rnode *a = n->a;
        if (a->type == R_CHAR || a->type == R_ANY || a->type == R_SET) {
            /* one character an iteration: count how many it takes, then leave
             * after the most first and after fewer down to min (the order the
             * general case below tries them in), with no frame per character */
            int lim = x->n - pos, c = 0;
            if (n->max >= 0 && n->max < lim) lim = n->max;
            while (c < lim && one(x, a, pos + c)) c++;
            x->steps += c;
            for (; c >= n->min; c--) {
                if (next(x, pos + c, k)) return 1;
                if (x->deep) return 0;
            }
            return 0;
        }
        struct cont c = { .rep = n, .repcount = 0, .repstart = -1, .next = k };
        return next(x, pos, &c); }
    }
    return 0;
}
int rx_exec(const struct regex *r, const char *s, int n, int from, int notbol, struct rx_match *mt, int nm)
{
    struct mx x = { .s = s, .n = n, .notbol = notbol, .icase = !!(r->flags & RX_ICASE), .longest = !(r->flags & RX_NOSUB) };
    for (int st = from; st <= n; st++) {
        if (st > 0 && r->root->type == R_BOL) break;
        x.best = -1;
        x.steps = 0;
        for (int i = 0; i < 10; i++) x.cap[i].so = x.cap[i].eo = -1;
        x.notbol = notbol || st > 0;
        /* R_BOL checks pos == 0 relative to the line: use the original start */
        x.notbol = notbol;
        x.deep = 0;
        m(&x, r->root, st, 0);
        if (x.deep && x.best < 0) { rx_deep = 1; return 0; }   /* the next start would go as deep */
        if (x.best >= 0) {
            if (mt && nm > 0) {
                mt[0].so = st;
                mt[0].eo = x.best;
                for (int i = 1; i < nm && i < 10; i++) mt[i] = x.bestcap[i];
            }
            return 1;
        }
    }
    return 0;
}
