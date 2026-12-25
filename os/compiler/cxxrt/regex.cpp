/* regex.cpp -- regular expressions: reads them, makes a small program of each, and runs it over a text.
 *
 * The program tries one way after the other and keeps on a stack of its own where it can go back to, so a long text
 * costs memory but never the thread's stack.  ECMAScript takes the first way that works; the POSIX kinds try all
 * ways and take the longest. */
#include <regex>
#include <ctype.h>
#include <wctype.h>

namespace std {

static const char *const texts[] = {
    "regular expression: an unknown name in [. .] or [= =]", "regular expression: an unknown class of characters in [: :]", "regular expression: a wrong \\ or one at the end",
    "regular expression: a \\1 without its group", "regular expression: a [ without its ]", "regular expression: a ( or ) without the other one", "regular expression: a { without its }",
    "regular expression: wrong numbers in { }", "regular expression: a wrong range in [ ]", "regular expression: it is too large", "regular expression: a * + ? or { with nothing in front",
    "regular expression: it is too complicated", "regular expression: too many groups in each other",
};
regex_error::regex_error(regex_constants::error_type e) : runtime_error(texts[static_cast<unsigned>(e) < sizeof texts / sizeof *texts ? e : 0]), _M_c(e) {}
regex_error::~regex_error() {}

namespace {

using namespace regex_constants;

[[noreturn]] void wrong(error_type e) { throw regex_error(e); }

/* ------------------------------------------------------------------ characters */
constexpr unsigned long code(char c) { return static_cast<unsigned char>(c); }
constexpr unsigned long code(wchar_t c) { return static_cast<unsigned long>(static_cast<unsigned>(c)); }
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; }
wchar_t lower(wchar_t c) { return static_cast<wchar_t>(towlower(static_cast<wint_t>(c))); }
wchar_t upper(wchar_t c) { return static_cast<wchar_t>(towupper(static_cast<wint_t>(c))); }

enum { Alnum = 1, Alpha = 2, Blank = 4, Cntrl = 8, Digit = 16, Graph = 32, Lower = 64, Print = 128, Punct = 256, Space = 512, Upper = 1024, Xdigit = 2048, Word = 4096 };
const struct { const char *name; unsigned bit; } classes[] = {
    {"alnum", Alnum}, {"alpha", Alpha}, {"blank", Blank}, {"cntrl", Cntrl}, {"digit", Digit}, {"graph", Graph}, {"lower", Lower}, {"print", Print}, {"punct", Punct}, {"space", Space}, {"upper", Upper}, {"xdigit", Xdigit},
    {"d", Digit}, {"s", Space}, {"w", Word},
};
bool is(unsigned m, unsigned long c)
{
    const wint_t w = static_cast<wint_t>(c);
    if (c >= 0x80 && c < 0x100 && sizeof(wchar_t) == 1) return false;
    return ((m & Alnum) && iswalnum(w)) || ((m & Alpha) && iswalpha(w)) || ((m & Blank) && iswblank(w)) || ((m & Cntrl) && iswcntrl(w)) || ((m & Digit) && c >= '0' && c <= '9') || ((m & Graph) && iswgraph(w)) || ((m & Lower) && iswlower(w))
        || ((m & Print) && iswprint(w)) || ((m & Punct) && iswpunct(w)) || ((m & Space) && iswspace(w)) || ((m & Upper) && iswupper(w)) || ((m & Xdigit) && iswxdigit(w)) || ((m & Word) && (iswalnum(w) || c == '_'));
}
bool is(unsigned m, char c) { return code(c) < 0x80 && is(m, code(c)); }       /* the bytes of a letter outside of ASCII are of no class */
bool is(unsigned m, wchar_t c) { return is(m, code(c)); }

template<class Ch> struct Set {
    unsigned long bits[4] = {};                             /* the answer for the first 256 characters */
    vector<pair<Ch, Ch>> ranges;                            /* the others */
    unsigned in = 0, out = 0;                               /* classes, and classes that must not be (\D) */
    bool neg = false, icase = false;
    bool raw(Ch c) const
    {
        for (const auto &r : ranges) if (code(r.first) <= code(c) && code(c) <= code(r.second)) return true;
        if (in && is(in, c)) return true;
        for (unsigned b = 1; b <= Word; b <<= 1) if ((out & b) && !is(b, c)) return true;
        return false;
    }
    bool slow(Ch c) const { return (raw(c) || (icase && (raw(lower(c)) || raw(upper(c))))) != neg; }
    void done() { for (unsigned i = 0; i < 256; i++) if (slow(static_cast<Ch>(i))) bits[i / 64] |= 1ul << i % 64; }
    bool has(Ch c) const { const unsigned long u = code(c); return u < 256 ? bits[u / 64] >> u % 64 & 1 : slow(c); }
};

/* ------------------------------------------------------------------ the program */
enum Kind : unsigned char { Char, Any, Of, Run, Split, Jump, Save, Bol, Eol, Edge, NoEdge, Back, Look, NoLook, LookEnd, Mark, Check, Match };
template<class Ch> struct Ins {
    Kind k;
    Kind one = Char;                                        /* Run: what is repeated: Char, Any or Of */
    bool lazy = false;
    Ch c = Ch();
    int x = 0, y = 0;                                       /* the set, the group, or where it goes on */
    int min = 0, max = 0;
    unsigned id = 0;                                        /* Run and Split: the number of this fork */
};
constexpr int endless = 0x7fffffff;

}

template<class Ch> class __re_prog {
public:
    vector<Ins<Ch>> code_;
    vector<Set<Ch>> sets;
    unsigned groups = 0, marks = 0, forks = 0;
    bool refs = false;
    bool icase = false, multi = false, longest = false, ecma = true, anchored = false, empty = false;
    unsigned long first[4] = {};                            /* which characters a match can begin with (unless empty) */

    bool one(Kind k, Ch want, int set, Ch c) const
    {
        switch (k) {
        case Char: return c == want || (icase && lower(c) == want);
        case Any: return ecma ? c != static_cast<Ch>('\n') && c != static_cast<Ch>('\r') && (sizeof(Ch) == 1 || (code(c) != 0x2028 && code(c) != 0x2029)) : c != Ch();
        default: return sets[static_cast<size_t>(set)].has(c);
        }
    }
    void starts(size_t pc, vector<char> &seen)
    {
        for (;; pc++) {
            if (seen[pc]) return;
            seen[pc] = 1;
            const Ins<Ch> &i = code_[pc];
            switch (i.k) {
            case Char: case Any: case Of: case Run:
                for (unsigned c = 0; c < 256; c++) if (one(i.k == Run ? i.one : i.k, i.c, i.x, static_cast<Ch>(c))) first[c / 64] |= 1ul << c % 64;
                if (i.k != Run || i.min > 0) return;
                break;
            case Split: starts(static_cast<size_t>(i.x), seen); pc = static_cast<size_t>(i.y) - 1; break;
            case Jump: pc = static_cast<size_t>(i.x) - 1; break;
            case Check: starts(static_cast<size_t>(i.y), seen); break;
            case Look: case NoLook: pc = static_cast<size_t>(i.y) - 1; break;
            case Back: case Match: case LookEnd: empty = true; return;
            default: break;
            }
        }
    }
};

namespace {

/* ------------------------------------------------------------------ reading */
struct Node { enum K : unsigned char { Empty, One, List, Either, Group, Times, Test, Ahead, Ref } k; Kind op = Char; int a = -1, next = -1; int min = 0, max = 0; bool lazy = false; unsigned long c = 0; };

template<class Ch> struct Reader {
    using Prog = __re_prog<Ch>;
    const Ch *p, *const end;
    Prog &g;
    enum { Ecma, Basic, Ext, Awk } kind;
    bool lines, nosubs;                                     /* a new line is an | */
    vector<Node> n;
    vector<char> closed;                                    /* which groups are complete */
    int depth = 0;

    Reader(const Ch *b, const Ch *e, unsigned f, Prog &q) : p(b), end(e), g(q), lines(f & (grep | egrep)), nosubs(f & regex_constants::nosubs), closed(1)
    {
        kind = f & (regex_constants::basic | grep) ? Basic : f & (extended | egrep) ? Ext : f & awk ? Awk : Ecma;
        const unsigned kinds = f & (ECMAScript | regex_constants::basic | extended | awk | grep | egrep);
        if (kinds & (kinds - 1)) throw_kind();
        g.icase = f & icase;
        g.multi = (f & multiline) && kind == Ecma;
        g.ecma = kind == Ecma;
        g.longest = kind != Ecma;
    }
    [[noreturn]] static void throw_kind() { __throw_invalid_argument("std::regex: more than one kind of expression"); }

    bool at(char c, int k = 0) const { return end - p > k && p[k] == static_cast<Ch>(c); }
    bool take(char c) { if (!at(c)) return false; p++; return true; }
    bool take2(char a, char b) { if (!at(a) || !at(b, 1)) return false; p += 2; return true; }
    int add(Node x) { n.push_back(x); if (n.size() > 1000000) wrong(error_space); return static_cast<int>(n.size()) - 1; }
    int one(Kind op, unsigned long c) { Node x{Node::One}; x.op = op; x.c = c; return add(x); }
    int letter(Ch c) { return one(Char, code(g.icase ? lower(c) : c)); }
    int cls(unsigned in, unsigned out) { Set<Ch> s; s.in = in; s.out = out; return set(s); }
    int set(Set<Ch> &s) { s.icase = g.icase; s.done(); g.sets.push_back(static_cast<Set<Ch> &&>(s)); return one(Of, g.sets.size() - 1); }
    int test(Kind op) { Node x{Node::Test}; x.op = op; return add(x); }

    bool bar() { return (kind != Basic && take('|')) || (lines && take('\n')); }
    bool at_bar() const { return (kind != Basic && at('|')) || (lines && at('\n')); }
    bool at_close() const { return kind == Basic ? at('\\') && at(')', 1) : at(')'); }

    int either()
    {
        if (++depth > 1000) wrong(error_stack);
        const int first = list();
        int r = first;
        if (at_bar()) {
            Node x{Node::Either};
            x.a = first;
            int last = first;
            while (bar()) { const int k = list(); n[static_cast<size_t>(last)].next = k; last = k; }
            r = add(x);
        }
        depth--;
        return r;
    }
    int list()
    {
        Node x{Node::List};
        int last = -1;
        bool begin = true;
        while (p != end && !at_bar() && !at_close()) {
            const int k = term(begin);
            begin = kind == Basic && begin && n[static_cast<size_t>(k)].k == Node::Test;       /* \(*a\) and ^*a: the * is a plain one */
            if (last < 0) x.a = k; else n[static_cast<size_t>(last)].next = k;
            last = k;
        }
        return add(x);
    }
    int term(bool begin)
    {
        int a;
        bool may = true;                                    /* can be repeated */
        const Ch c = *p;
        if (c == static_cast<Ch>('\\')) { p++; a = escape(may); }
        else if (c == static_cast<Ch>('^') && (kind != Basic || begin)) { p++; a = test(Bol); may = false; }
        else if (c == static_cast<Ch>('$') && (kind != Basic || end - p == 1 || (at('\\', 1) && at(')', 2)) || (lines && at('\n', 1)))) { p++; a = test(Eol); may = false; }
        else if (c == static_cast<Ch>('.')) { p++; a = one(Any, 0); }
        else if (c == static_cast<Ch>('[')) { p++; a = brackets(); }
        else if (c == static_cast<Ch>('(') && kind != Basic) {
            p++;
            if (kind == Ecma && take2('?', ':')) { a = either(); if (!take(')')) wrong(error_paren); }
            else if (kind == Ecma && at('?')) {
                Node x{Node::Ahead};
                if (take2('?', '=')) x.op = Look; else if (take2('?', '!')) x.op = NoLook; else wrong(error_paren);
                x.a = either();
                if (!take(')')) wrong(error_paren);
                a = add(x);
                may = false;
            } else a = group();
        }
        else if (kind != Basic && (c == static_cast<Ch>('*') || c == static_cast<Ch>('+') || c == static_cast<Ch>('?') || c == static_cast<Ch>('{'))) wrong(error_badrepeat);
        else if (kind == Basic && c == static_cast<Ch>('*') && !begin) wrong(error_badrepeat);
        else { p++; a = letter(c); }
        for (;;) {
            Node x{Node::Times};
            if (take('*')) { x.min = 0; x.max = endless; if (kind == Basic && !may) { p--; return a; } }
            else if (kind != Basic && take('+')) { x.min = 1; x.max = endless; }
            else if (kind != Basic && take('?')) { x.min = 0; x.max = 1; }
            else if (kind == Basic ? take2('\\', '{') : take('{')) braces(x);
            else return a;
            if (!may) wrong(error_badrepeat);
            if (kind == Ecma && take('?')) x.lazy = true;
            x.a = a;
            a = add(x);
        }
    }
    int group()
    {
        Node x{Node::Group};
        if (nosubs) { x.k = Node::List; x.a = either(); }
        else {
            const unsigned k = ++g.groups;
            closed.push_back(0);
            x.min = static_cast<int>(k);
            x.a = either();
            closed[k] = 1;
        }
        if (kind == Basic ? !take2('\\', ')') : !take(')')) wrong(error_paren);
        return add(x);
    }
    int number()
    {
        if (p == end || *p < static_cast<Ch>('0') || *p > static_cast<Ch>('9')) return -1;
        int v = 0;
        for (; p != end && *p >= static_cast<Ch>('0') && *p <= static_cast<Ch>('9'); p++) { v = v * 10 + static_cast<int>(*p - static_cast<Ch>('0')); if (v > 10000000) wrong(error_badbrace); }
        return v;
    }
    void braces(Node &x)
    {
        x.min = x.max = number();
        if (x.min < 0) wrong(error_badbrace);
        if (take(',')) { x.max = number(); if (x.max < 0) x.max = endless; }
        if (kind == Basic ? !take2('\\', '}') : !take('}')) wrong(p == end ? error_brace : error_badbrace);
        if (x.max < x.min) wrong(error_badbrace);
    }
    unsigned long hex(int digits)
    {
        unsigned long v = 0;
        for (; digits--; p++) {
            if (p == end || code(*p) > 127 || !isxdigit(static_cast<int>(code(*p)))) wrong(error_escape);
            const unsigned long c = code(*p);
            v = v * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
        }
        return v;
    }
    /* \n and its like; -1: not one of these */
    long plain_escape(Ch c)
    {
        switch (code(c)) {
        case 'n': return '\n'; case 't': return '\t'; case 'r': return '\r'; case 'f': return '\f'; case 'v': return '\v';
        case '0': return kind == Ecma ? 0 : -1;
        case 'a': return kind == Awk ? '\a' : -1;
        case 'b': return kind == Awk ? '\b' : -1;
        case 'c':
            if (kind != Ecma) return -1;
            if (p == end || code(*p) > 127 || !isalpha(static_cast<int>(code(*p)))) wrong(error_escape);
            return static_cast<long>(code(*p++) & 31);
        case 'x': return kind == Ecma ? static_cast<long>(hex(2)) : -1;
        }
        return -1;
    }
    static unsigned class_of(Ch c) { switch (code(c) | 32) { case 'd': return Digit; case 's': return Space; case 'w': return Word; } return 0; }
    long octal(Ch c)                                        /* awk: \101 */
    {
        if (kind != Awk || c < static_cast<Ch>('0') || c > static_cast<Ch>('7')) return -1;
        long v = static_cast<long>(code(c)) - '0';
        for (int k = 0; k < 2 && p != end && *p >= static_cast<Ch>('0') && *p <= static_cast<Ch>('7'); k++) v = v * 8 + static_cast<long>(code(*p++)) - '0';
        return v;
    }
    int escape(bool &may)
    {
        if (p == end) wrong(error_escape);
        const Ch c = *p++;
        const unsigned long u = code(c);
        if (kind == Ecma) {
            if (u == 'b' || u == 'B') { may = false; return test(u == 'b' ? Edge : NoEdge); }
            if (const unsigned m = u < 128 ? class_of(c) : 0) return u >= 'a' ? cls(m, 0) : cls(0, m);
            if (u == 'u') {
                const unsigned long v = hex(4);
                if (sizeof(Ch) > 1 || v < 0x80) return letter(static_cast<Ch>(v));
                Node x{Node::List};                         /* its UTF-8 bytes */
                const int b1 = v < 0x800 ? letter(static_cast<Ch>(0xc0 | v >> 6)) : letter(static_cast<Ch>(0xe0 | v >> 12));
                int last = b1;
                if (v >= 0x800) { const int k = letter(static_cast<Ch>(0x80 | (v >> 6 & 63))); n[static_cast<size_t>(last)].next = k; last = k; }
                const int k = letter(static_cast<Ch>(0x80 | (v & 63)));
                n[static_cast<size_t>(last)].next = k;
                x.a = b1;
                return add(x);
            }
        }
        if (kind == Basic) {
            if (u == '(') return group();
            if (u == ')') wrong(error_paren);
            if (u == '{') wrong(error_badrepeat);
        }
        if (u >= '1' && u <= '9' && (kind == Ecma || kind == Basic)) {
            size_t v = u - '0';
            while (kind == Ecma && p != end && code(*p) >= '0' && code(*p) <= '9') { v = v * 10 + code(*p++) - '0'; if (v > 100000) wrong(error_backref); }
            if (v >= closed.size() || !closed[v]) wrong(error_backref);
            Node x{Node::Ref};
            x.min = static_cast<int>(v);
            return add(x);
        }
        if (kind == Ecma || kind == Awk) {
            if (const long v = octal(c); v >= 0) return letter(static_cast<Ch>(v));
            if (const long v = plain_escape(c); v >= 0) return letter(static_cast<Ch>(v));
            if (kind == Ecma) return letter(c);
        }
        for (const char *s = kind == Basic ? ".[]\\*^$/" : kind == Awk ? "^$\\.*+?()[]{}|\"/" : "^$\\.*+?()[]{}|"; *s; s++) if (u == code(*s)) return letter(c);
        wrong(error_escape);
    }
    /* [. .], [= =], [: :] behind the [ and the sign */
    /* what a [. .] means: the character itself, or its name in the POSIX locale */
    static Ch letter_named(const basic_string<Ch> &w)
    {
        if (w.size() == 1) return w[0];
        static const struct { const char *name; char c; } names[] = {
            {"NUL", '\0'}, {"alert", '\a'}, {"backspace", '\b'}, {"tab", '\t'}, {"newline", '\n'}, {"vertical-tab", '\v'}, {"form-feed", '\f'}, {"carriage-return", '\r'}, {"space", ' '}, {"exclamation-mark", '!'}, {"quotation-mark", '"'},
            {"number-sign", '#'}, {"dollar-sign", '$'}, {"percent-sign", '%'}, {"ampersand", '&'}, {"apostrophe", '\''}, {"left-parenthesis", '('}, {"right-parenthesis", ')'}, {"asterisk", '*'}, {"plus-sign", '+'}, {"comma", ','}, {"hyphen", '-'},
            {"hyphen-minus", '-'}, {"period", '.'}, {"full-stop", '.'}, {"slash", '/'}, {"solidus", '/'}, {"zero", '0'}, {"one", '1'}, {"two", '2'}, {"three", '3'}, {"four", '4'}, {"five", '5'}, {"six", '6'}, {"seven", '7'}, {"eight", '8'}, {"nine", '9'},
            {"colon", ':'}, {"semicolon", ';'}, {"less-than-sign", '<'}, {"equals-sign", '='}, {"greater-than-sign", '>'}, {"question-mark", '?'}, {"commercial-at", '@'}, {"left-square-bracket", '['}, {"backslash", '\\'}, {"reverse-solidus", '\\'},
            {"right-square-bracket", ']'}, {"circumflex", '^'}, {"circumflex-accent", '^'}, {"underscore", '_'}, {"low-line", '_'}, {"grave-accent", '`'}, {"left-curly-bracket", '{'}, {"left-brace", '{'}, {"vertical-line", '|'},
            {"right-curly-bracket", '}'}, {"right-brace", '}'}, {"tilde", '~'}, {"DEL", '\177'},
        };
        for (const auto &k : names) {
            size_t i = 0;
            while (i < w.size() && k.name[i] && static_cast<Ch>(k.name[i]) == w[i]) i++;
            if (i == w.size() && !k.name[i]) return static_cast<Ch>(k.c);
        }
        wrong(error_collate);
    }
    basic_string<Ch> named(char sign)
    {
        const Ch *const b = p;
        while (p != end && !(at(sign) && at(']', 1))) p++;
        if (p == end) wrong(sign == ':' ? error_ctype : error_collate);
        basic_string<Ch> s(b, p);
        p += 2;
        return s;
    }
    /* one thing in brackets: a character (true), or a class, which it puts into the set */
    bool item(Set<Ch> &s, Ch &c)
    {
        c = *p++;
        if (c == static_cast<Ch>('[') && (at('.') || at('='))) {
            const char sign = static_cast<char>(*p++);
            c = letter_named(named(sign));
            return true;
        }
        if (c == static_cast<Ch>('[') && take(':')) {
            string w;
            for (const Ch x : named(':')) w += code(x) < 128 ? lower(static_cast<char>(x)) : '?';
            for (const auto &k : classes) if (w == k.name) { s.in |= g.icase && (k.bit & (Lower | Upper)) ? static_cast<unsigned>(Alpha) : k.bit; return false; }
            wrong(error_ctype);
        }
        if (c == static_cast<Ch>('\\') && (kind == Ecma || kind == Awk)) {
            if (p == end) wrong(error_escape);
            c = *p++;
            if (kind == Ecma) {
                if (const unsigned m = code(c) < 128 ? class_of(c) : 0) { (code(c) >= 'a' ? s.in : s.out) |= m; return false; }
                if (c == static_cast<Ch>('b')) { c = static_cast<Ch>('\b'); return true; }
                if (c == static_cast<Ch>('u')) { const unsigned long v = hex(4); if (sizeof(Ch) == 1 && v > 127) wrong(error_escape); c = static_cast<Ch>(v); return true; }
            }
            if (const long v = octal(c); v >= 0) c = static_cast<Ch>(v); else if (const long w = plain_escape(c); w >= 0) c = static_cast<Ch>(w);
        }
        return true;
    }
    int brackets()
    {
        Set<Ch> s;
        s.neg = take('^');
        bool start = kind != Ecma;                          /* []a]: there the first ] is a plain one */
        for (;; start = false) {
            if (p == end) wrong(error_brack);
            if (!start && take(']')) return set(s);
            Ch a, b;
            const bool plain = item(s, a);
            if (at('-') && end - p > 1 && !at(']', 1)) {
                p++;
                if (!plain || !item(s, b) || code(b) < code(a)) wrong(error_range);
                s.ranges.push_back({a, b});
            } else if (at('-') && end - p == 1) wrong(plain ? error_range : error_brack);
            else if (plain) s.ranges.push_back({a, a});
        }
    }

    /* -------------------------------------------------------------- writing the program */
    int put(Ins<Ch> i) { if (i.k == Run || i.k == Split) i.id = g.forks++; g.code_.push_back(i); if (g.code_.size() > 200000) wrong(error_space); return static_cast<int>(g.code_.size()) - 1; }
    int here() const { return static_cast<int>(g.code_.size()); }
    Ins<Ch> &ins(int i) { return g.code_[static_cast<size_t>(i)]; }
    static Ins<Ch> make(Kind k, int x = 0, int y = 0) { Ins<Ch> i{k}; i.x = x; i.y = y; return i; }
    void write(int at)
    {
        const Node x = n[static_cast<size_t>(at)];
        switch (x.k) {
        case Node::Empty: break;
        case Node::One: { Ins<Ch> i{x.op}; if (x.op == Char) i.c = static_cast<Ch>(x.c); else i.x = static_cast<int>(x.c); put(i); break; }
        case Node::List: for (int k = x.a; k >= 0; k = n[static_cast<size_t>(k)].next) write(k); break;
        case Node::Either: {
            vector<int> ends;
            for (int k = x.a; k >= 0;) {
                const int next = n[static_cast<size_t>(k)].next;
                if (next < 0) { write(k); break; }
                const int s = put(make(Split));
                ins(s).x = here();
                write(k);
                ends.push_back(put(make(Jump)));
                ins(s).y = here();
                k = next;
            }
            for (const int e : ends) ins(e).x = here();
            break;
        }
        case Node::Group: put(make(Save, 2 * x.min)); write(x.a); put(make(Save, 2 * x.min + 1)); break;
        case Node::Test: put(make(x.op)); break;
        case Node::Ref: put(make(Back, x.min)); g.refs = true; break;
        case Node::Ahead: { const int l = put(make(x.op)); write(x.a); put(make(LookEnd)); ins(l).y = here(); break; }
        case Node::Times: times(x); break;
        }
    }
    void times(const Node &x)
    {
        int only = x.a;                                     /* a single character?  Then it is one instruction. */
        while (n[static_cast<size_t>(only)].k == Node::List && n[static_cast<size_t>(only)].a >= 0 && n[static_cast<size_t>(n[static_cast<size_t>(only)].a)].next < 0) only = n[static_cast<size_t>(only)].a;
        const Node &o = n[static_cast<size_t>(only)];
        if (o.k == Node::One) {
            Ins<Ch> i{Run};
            i.one = o.op;
            if (o.op == Char) i.c = static_cast<Ch>(o.c); else i.x = static_cast<int>(o.c);
            i.min = x.min; i.max = x.max; i.lazy = x.lazy;
            put(i);
            return;
        }
        for (int k = 0; k < x.min; k++) write(x.a);
        const auto fork = [&](int s, int body, int out) { ins(s).x = x.lazy ? out : body; ins(s).y = x.lazy ? body : out; };
        if (x.max == endless) {
            const int s = put(make(Split)), m = static_cast<int>(g.marks++);
            put(make(Mark, m));
            write(x.a);
            const int c = put(make(Check, m));
            put(make(Jump, s));
            ins(c).y = here();                              /* a round that took nothing is the last one */
            fork(s, s + 1, here());
        } else {
            vector<int> forks;
            for (int k = x.min; k < x.max; k++) { forks.push_back(put(make(Split))); write(x.a); }
            for (const int s : forks) fork(s, s + 1, here());
        }
    }
    void all()
    {
        const int top = either();
        if (p != end) wrong(error_paren);                   /* a ) too many */
        write(top);
        put(make(Match));
        vector<char> seen(g.code_.size());
        g.starts(0, seen);
        size_t i = 0;
        while (g.code_[i].k == Save) i++;
        g.anchored = g.code_[i].k == Bol && !g.multi;
    }
};

/* ------------------------------------------------------------------ running */
template<class Ch> struct Machine {
    using Prog = __re_prog<Ch>;
    enum Way : int { Alt, Shorter, Longer, Dead, Cap, Mrk };
    struct Step { Way w; int pc; const Ch *a, *b; int left; };
    const Prog &g;
    const Ch *const first, *const last;
    const unsigned f;
    const bool whole;
    const Ch *begin = nullptr;
    vector<const Ch *> cap, mark, best;
    const Ch *best_end = nullptr;
    vector<Step> stack;
    /* An expression like (a*)*b has very many ways, but not many places: when it takes long, a bit for each fork and
     * each character says that all ways from there were tried and lead nowhere (Dead on the stack: when the machine
     * comes back to it, that is so).  With a \1 it is not only the place that counts: there it cannot be used. */
    vector<unsigned long> tried;
    size_t steps = 0;
    enum { Off, On, Never } memo;

    Machine(const Prog &p, const Ch *b, const Ch *e, unsigned flags, bool w) : g(p), first(b), last(e), f(flags), whole(w), cap(2 * p.groups + 2), mark(p.marks), memo(p.refs ? Never : Off) {}
    size_t place(unsigned id, const Ch *s) const { return id * (static_cast<size_t>(last - first) + 1) + static_cast<size_t>(s - first); }
    bool dead(const Ins<Ch> &i, const Ch *s)
    {
        if (memo != On) {
            const size_t n = static_cast<size_t>(last - first) + 1;
            if (memo == Never || ++steps < 1000 + 8 * n) return false;
            if (g.forks > (size_t(1) << 31) / n) { memo = Never; return false; }
            tried.assign(g.forks * n / 64 + 1, 0);
            memo = On;
        }
        const size_t b = place(i.id, s);
        return tried[b / 64] >> b % 64 & 1;
    }
    void fork(const Ins<Ch> &i, const Ch *s) { if (memo == On) push(Dead, static_cast<int>(i.id), s); }
    bool word(const Ch *s) const { return is(Word, *s); }
    bool line_end(Ch c) const { return c == static_cast<Ch>('\n') || c == static_cast<Ch>('\r'); }
    bool holds(Kind k, const Ch *s) const
    {
        const bool before = s != first || (f & match_prev_avail);
        if (k == Bol) return !before ? !(f & match_not_bol) : g.multi && line_end(s[-1]);
        if (k == Eol) return s == last ? !(f & match_not_eol) : g.multi && line_end(*s);
        bool edge;
        if ((s == first && !before && (f & match_not_bow)) || (s == last && (f & match_not_eow))) edge = false;
        else edge = (before && word(s - 1)) != (s != last && word(s));
        return edge == (k == Edge);
    }
    void push(Way w, int pc, const Ch *a, const Ch *b = nullptr, int left = 0) { stack.push_back(Step{w, pc, a, b, left}); }
    void undo(size_t base) { while (stack.size() > base) { const Step t = stack.back(); stack.pop_back(); if (t.w == Cap) cap[static_cast<size_t>(t.pc)] = t.a; else if (t.w == Mrk) mark[static_cast<size_t>(t.pc)] = t.a; } }
    /* from the instruction pc on at s; true: it worked, then s is where it ended */
    bool run(int pc, const Ch *&s)
    {
        const size_t base = stack.size();
        for (;;) {
            const Ins<Ch> &i = g.code_[static_cast<size_t>(pc)];
            switch (i.k) {
            case Char: case Any: case Of: if (s == last || !g.one(i.k, i.c, i.x, *s)) break; s++; pc++; continue;
            case Run: {
                if (dead(i, s)) break;
                const Ch *t = s;
                int k = 0;
                const int want = i.lazy ? i.min : i.max;
                if (i.one == Of) { const Set<Ch> &m = g.sets[static_cast<size_t>(i.x)]; while (k < want && t != last && m.has(*t)) { t++; k++; } }
                else while (k < want && t != last && g.one(i.one, i.c, i.x, *t)) { t++; k++; }
                if (k < i.min) break;
                if (i.lazy ? i.max > i.min : k > i.min) fork(i, s);
                if (i.lazy) { if (i.max > i.min) push(Longer, pc, t, nullptr, i.max == endless ? endless : i.max - i.min); }
                else if (k > i.min) push(Shorter, pc + 1, t, s + i.min);
                s = t;
                pc++;
                continue;
            }
            case Split: if (dead(i, s)) break; fork(i, s); push(Alt, i.y, s); pc = i.x; continue;
            case Jump: pc = i.x; continue;
            case Save: push(Cap, i.x, cap[static_cast<size_t>(i.x)]); cap[static_cast<size_t>(i.x)] = s; pc++; continue;
            case Mark: push(Mrk, i.x, mark[static_cast<size_t>(i.x)]); mark[static_cast<size_t>(i.x)] = s; pc++; continue;
            case Check: pc = mark[static_cast<size_t>(i.x)] == s ? i.y : pc + 1; continue;
            case Bol: case Eol: case Edge: case NoEdge: if (!holds(i.k, s)) break; pc++; continue;
            case Back: {
                const Ch *b = cap[static_cast<size_t>(2 * i.x)], *const e = cap[static_cast<size_t>(2 * i.x + 1)];
                if (!b || !e || e < b || last - s < e - b) break;
                const Ch *t = s;
                while (b != e && (*b == *t || (g.icase && lower(*b) == lower(*t)))) { b++; t++; }
                if (b != e) break;
                s = t;
                pc++;
                continue;
            }
            case Look: case NoLook: {
                const size_t here = stack.size();
                const Ch *t = s;
                const bool ok = run(pc + 1, t);
                if (i.k == NoLook) { undo(here); if (ok) break; }
                else {
                    if (!ok) break;
                    size_t k = here;                        /* what it found stays, its other ways are forgotten */
                    for (size_t j = here; j < stack.size(); j++) if (stack[j].w >= Cap) stack[k++] = stack[j];
                    stack.resize(k, Step());
                }
                pc = i.y;
                continue;
            }
            case LookEnd: return true;
            case Match:
                if ((whole && s != last) || ((f & match_not_null) && s == begin)) break;
                if (!g.longest) return true;
                if (!best_end || s > best_end) { best_end = s; best = cap; }
                if (s == last || (f & match_any)) return true;
                break;
            }
            /* it did not work: back to the last place with another way */
            for (;;) {
                if (stack.size() == base) return false;
                Step &t = stack.back();
                if (t.w == Alt) { pc = t.pc; s = t.a; stack.pop_back(); break; }
                if (t.w == Shorter) { s = --t.a; pc = t.pc; if (t.a == t.b) stack.pop_back(); break; }
                if (t.w == Longer) {
                    const Ins<Ch> &r = g.code_[static_cast<size_t>(t.pc)];
                    if (t.a == last || !g.one(r.one, r.c, r.x, *t.a)) { stack.pop_back(); continue; }
                    s = ++t.a;
                    pc = t.pc + 1;
                    if (t.left != endless && --t.left == 0) stack.pop_back();
                    break;
                }
                if (t.w == Dead) { const size_t b = place(static_cast<unsigned>(t.pc), t.a); tried[b / 64] |= 1ul << b % 64; }
                else (t.w == Cap ? cap : mark)[static_cast<size_t>(t.pc)] = t.a;
                stack.pop_back();
            }
        }
    }
    bool from(const Ch *s, const Ch *&e)
    {
        begin = s;
        stack.clear();
        if ((f & match_not_null) && memo == On) tried.assign(tried.size(), 0);     /* there it counts where it began */
        for (auto &c : cap) c = nullptr;
        e = s;
        const bool ok = run(0, e);
        if (!g.longest) return ok;
        if (!best_end) return false;
        e = best_end;
        cap = best;
        return true;
    }
};

}

template<class Ch> shared_ptr<const __re_prog<Ch>> __re_make(const Ch *b, const Ch *e, unsigned f)
{
    shared_ptr<__re_prog<Ch>> g = make_shared<__re_prog<Ch>>();
    Reader<Ch>(b, e, f, *g).all();
    return g;
}
template<class Ch> unsigned __re_groups(const __re_prog<Ch> *g) noexcept { return g->groups; }
template<class Ch> bool __re_run(const __re_prog<Ch> *g, const Ch *first, const Ch *last, unsigned f, bool whole, __re_part<Ch> *r)
{
    if (f & match_prev_avail) f &= ~static_cast<unsigned>(match_not_bol | match_not_bow);
    static const Ch nothing[1] = {};
    if (!first) first = last = nothing;                     /* an empty text without an address */
    Machine<Ch> m(*g, first, last, f, whole);
    const bool once = whole || (f & match_continuous) || g->anchored;
    for (const Ch *s = first;; s++) {
        if (!g->empty && !once) while (s != last && code(*s) < 256 && !(g->first[code(*s) / 64] >> code(*s) % 64 & 1)) s++;
        const Ch *e;
        if ((s != last || g->empty) && m.from(s, e)) {
            r[0].__b = s; r[0].__e = e;
            for (unsigned k = 1; k <= g->groups; k++) if (m.cap[2 * k] && m.cap[2 * k + 1] && m.cap[2 * k] <= m.cap[2 * k + 1]) { r[k].__b = m.cap[2 * k]; r[k].__e = m.cap[2 * k + 1]; }
            return true;
        }
        if (once || s == last) return false;
    }
}
template<class Ch> void __re_format(basic_string<Ch> &o, const Ch *b, const Ch *e, const __re_part<Ch> *r, size_t n, unsigned f)
{
    const auto put = [&](size_t k) { if (r[k].__b) o.append(r[k].__b, r[k].__e); };
    const auto digit = [&](const Ch *p) { return p != e && *p >= static_cast<Ch>('0') && *p <= static_cast<Ch>('9'); };
    if (f & format_sed) {
        for (; b != e; b++) {
            if (*b == static_cast<Ch>('&')) { if (n) put(0); }
            else if (*b == static_cast<Ch>('\\') && b + 1 != e) { b++; if (digit(b)) { const size_t k = static_cast<size_t>(*b - static_cast<Ch>('0')); if (k < n) put(k); } else o += *b; }
            else o += *b;
        }
        return;
    }
    while (b != e) {
        if (*b != static_cast<Ch>('$') || b + 1 == e) { o += *b++; continue; }
        const Ch c = b[1];
        b += 2;
        if (c == static_cast<Ch>('$')) o += c;
        else if (c == static_cast<Ch>('&')) { if (n) put(0); }
        else if (c == static_cast<Ch>('`')) put(n);
        else if (c == static_cast<Ch>('\'')) put(n + 1);
        else if (digit(b - 1)) { size_t k = static_cast<size_t>(c - static_cast<Ch>('0')); if (digit(b)) k = k * 10 + static_cast<size_t>(*b++ - static_cast<Ch>('0')); if (k < n) put(k); }
        else { o += static_cast<Ch>('$'); o += c; }
    }
}
#define ALL(Ch) \
    template shared_ptr<const __re_prog<Ch>> __re_make(const Ch *, const Ch *, unsigned); \
    template unsigned __re_groups(const __re_prog<Ch> *) noexcept; \
    template bool __re_run(const __re_prog<Ch> *, const Ch *, const Ch *, unsigned, bool, __re_part<Ch> *); \
    template void __re_format(basic_string<Ch> &, const Ch *, const Ch *, const __re_part<Ch> *, size_t, unsigned);
ALL(char)
ALL(wchar_t)

}
