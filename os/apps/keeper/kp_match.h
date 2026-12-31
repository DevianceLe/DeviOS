/* kp_match.h -- a word or a small regular expression in a line of the log, any case: watch_log (kp_diag.c).
 * The whole of it:  .  any character;  [abc] [a-z] [^0-9]  one of them, none of them;  \d \w \s  a digit, a letter/digit/_, a space or tab;
 * \.  \[  and the like: that character;  * + ?  after one of those: any number of it, one or more, one or none;  ^ $  the line's start, its end;
 * a|b  either.  No groups.  A plain word is found anywhere in the line.  km_ok() first: it says what is wrong with a pattern. */
#ifndef KP_MATCH_H
#define KP_MATCH_H

#define KM_MAX 120                                           /* a pattern's length at most */
static long km_steps;                                        /* a line costs at most so much; then it does not match */

static int km_low(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int km_atom(const char *p, const char *pe)            /* the length of the atom at p */
{
    if (p >= pe) return 0;
    if (*p == '\\') return p + 1 < pe ? 2 : 1;
    if (*p != '[') return 1;
    const char *q = p + 1;
    if (q < pe && *q == '^') q++;
    if (q < pe && *q == ']') q++;
    while (q < pe && *q != ']') q += *q == '\\' && q + 1 < pe ? 2 : 1;
    return q < pe ? (int)(q + 1 - p) : (int)(pe - p);
}

static int km_class(int e, int c)                            /* \d \w \s, else the character itself */
{
    if (e == 'd') return c >= '0' && c <= '9';
    if (e == 'w') return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    if (e == 's') return c == ' ' || c == '\t';
    return km_low(e) == c;
}

static int km_one(const char *a, int al, int c)              /* the atom takes the character c */
{
    c = km_low((uint8_t)c);
    if (*a == '\\') return al == 2 && km_class(a[1], c);
    if (*a != '[') return *a == '.' || km_low((uint8_t)*a) == c;
    const char *q = a + 1, *e = a + al - 1;                  /* e: the ']' */
    int neg = 0, hit = 0;
    if (q < e && *q == '^') { neg = 1; q++; }
    while (q < e) {
        int lo = (uint8_t)*q;
        if (lo == '\\' && q + 1 < e) { hit |= km_class(q[1], c); q += 2; continue; }
        if (q + 2 < e && q[1] == '-') { int hi = (uint8_t)q[2]; hit |= c >= km_low(lo) && c <= km_low(hi); q += 3; continue; }
        hit |= km_low(lo) == c;
        q++;
    }
    return hit != neg;
}

static int km_here(const char *p, const char *pe, const char *s, const char *se)
{
    if (++km_steps > 200000) return 0;
    if (p >= pe) return 1;
    if (*p == '$' && p + 1 == pe) return s == se;
    int al = km_atom(p, pe);
    const char *n = p + al;
    if (n < pe && (*n == '*' || *n == '+' || *n == '?')) {
        int least = *n == '+', most = *n == '?' ? 1 : 1 << 30, k = 0;
        while (s + k < se && k < most && km_one(p, al, s[k])) k++;
        for (; k >= least; k--) if (km_here(n + 1, pe, s + k, se)) return 1;
        return 0;
    }
    return s < se && km_one(p, al, s[0]) && km_here(n, pe, s + 1, se);
}

static const char *km_alt_end(const char *p)                 /* the end of one alternative: its '|' or the 0 */
{
    while (*p && *p != '|') p += *p == '\\' && p[1] ? 2 : *p == '[' ? km_atom(p, p + strlen(p)) : 1;
    return p;
}

/* 1: the line [s, s + n) has it */
static int km_match(const char *pat, const char *s, int n)
{
    const char *se = s + n;
    km_steps = 0;
    for (const char *p = pat; ; ) {
        const char *e = km_alt_end(p);
        if (p < e && *p == '^') { if (km_here(p + 1, e, s, se)) return 1; }
        else for (const char *t = s; t <= se; t++) if (km_here(p, e, t, se)) return 1;
        if (!*e) return 0;
        p = e + 1;
    }
}

/* 0: it can be used; else the sentence that says why not */
static const char *km_ok(const char *pat)
{
    int n = (int)strlen(pat), quant = 0;
    if (!n) return "Give a word or a pattern to wait for.";
    if (n > KM_MAX) return "The pattern is too long: 120 characters at most.";
    for (const char *p = pat; *p; ) {
        const char *e = km_alt_end(p);
        if (p == e) return "There is an empty side of a |.";
        for (const char *q = p; q < e; ) {
            if ((uint8_t)*q < 32 || (uint8_t)*q > 126) return "The pattern has to be plain letters, digits and signs.";
            if (*q == '*' || *q == '+' || *q == '?') return "A * + or ? has to stand after a character, a . or a [...].";
            if (*q == '(' || *q == ')' || *q == '{' || *q == '}') return "No groups ( ) and no counts { }: write a|b, or the word itself.";
            int al = km_atom(q, e);
            if (*q == '[' && q[al - 1] != ']') return "A [ is not closed with ].";
            q += al;
            if (q < e && (*q == '*' || *q == '+' || *q == '?')) { q++; if (++quant > 6) return "At most six * + ? in a pattern."; }
        }
        if (!*e) break;
        p = e + 1;
        if (!*p) return "There is an empty side of a |.";
    }
    return 0;
}
#endif
