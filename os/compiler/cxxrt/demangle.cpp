/* demangle.cpp -- abi::__cxa_demangle: from _ZNSt6vectorIiSaIiEE4sizeEv to std::vector<int, std::allocator<int> >::size()
 *
 * One pass from left to right.  A type is two texts, because names stand in its middle: "void (*" and ")(int)".
 * What a later S1_ means is kept in a list.  A pack (Dp) is read once for each of its elements. */
#include <cxxabi.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <string_view>
#include <vector>

using std::string;
using std::string_view;

namespace {

struct Name {
    string l, r;
    bool fn = false, arr = false;                           /* a function or an array: * and & need brackets */
    string flat() const { return l + r; }
};
struct Arg { Name one; std::vector<Arg> pack; bool is_pack = false; };
struct Sub { Name name; const char *from = nullptr; string last; bool late = false, lambda = false; };
/* from: is read again in a pack; last: the last word of a name; late: has a template parameter in it, which means
 * something else inside ("auto") and outside of the parameters of a lambda */

struct Op { char code[3]; char text[10]; char kind; };      /* kind: 1 in front, 2 between, p behind, n: only as a name */
constexpr Op ops[] = {
    {"aN", "&=", 2}, {"aS", "=", 2}, {"aa", "&&", 2}, {"ad", "&", 1}, {"an", "&", 2}, {"cm", ",", 2}, {"co", "~", 1}, {"dV", "/=", 2}, {"de", "*", 1}, {"dv", "/", 2}, {"eO", "^=", 2}, {"eo", "^", 2}, {"eq", "==", 2},
    {"ge", ">=", 2}, {"gt", ">", 2}, {"lS", "<<=", 2}, {"le", "<=", 2}, {"ls", "<<", 2}, {"lt", "<", 2}, {"mI", "-=", 2}, {"mL", "*=", 2}, {"mi", "-", 2}, {"ml", "*", 2}, {"mm", "--", 'p'}, {"ne", "!=", 2}, {"ng", "-", 1},
    {"nt", "!", 1}, {"oR", "|=", 2}, {"oo", "||", 2}, {"or", "|", 2}, {"pL", "+=", 2}, {"pl", "+", 2}, {"pm", "->*", 2}, {"pp", "++", 'p'}, {"ps", "+", 1}, {"rM", "%=", 2}, {"rS", ">>=", 2}, {"rm", "%", 2}, {"rs", ">>", 2},
    {"ss", "<=>", 2}, {"cl", "()", 'n'}, {"ix", "[]", 'n'}, {"pt", "->", 'n'}, {"nw", " new", 'n'}, {"na", " new[]", 'n'}, {"dl", " delete", 'n'}, {"da", " delete[]", 'n'}, {"aw", " co_await", 'n'},
};
const char *simple(char c)
{
    switch (c) {
    case 'v': return "void"; case 'w': return "wchar_t"; case 'b': return "bool"; case 'c': return "char"; case 'a': return "signed char"; case 'h': return "unsigned char"; case 's': return "short";
    case 't': return "unsigned short"; case 'i': return "int"; case 'j': return "unsigned int"; case 'l': return "long"; case 'm': return "unsigned long"; case 'x': return "long long"; case 'y': return "unsigned long long";
    case 'n': return "__int128"; case 'o': return "unsigned __int128"; case 'f': return "float"; case 'd': return "double"; case 'e': return "long double"; case 'g': return "__float128"; case 'z': return "...";
    }
    return nullptr;
}

struct Reader {
    const char *p, *const end;
    std::vector<Sub> subs;
    std::vector<Arg> args;                                  /* the innermost template arguments: T_, T0_ */
    int at = -1;                                            /* which element of a pack is meant; -1: outside */
    int elements = -1;                                      /* how many the pack just read has */
    bool keep = true;                                       /* write new things into subs */
    int depth = 0;
    string last;                                            /* the last word of the name just read: what a constructor is called */
    bool tmpl = false, plain_end = false;                   /* the name ends in <...>; it is a constructor, destructor or conversion (no result type) */
    string quals;                                           /* const, volatile, & behind a member function */

    explicit Reader(const char *s) : p(s), end(s + strlen(s)) {}
    struct Wrong {};
    [[noreturn]] static void wrong() { throw Wrong(); }
    char peek(int n = 0) const { return end - p > n ? p[n] : '\0'; }
    bool take(const char *s) { const size_t n = strlen(s); if (static_cast<size_t>(end - p) < n || memcmp(p, s, n)) return false; p += n; return true; }
    void need(char c) { if (peek() != c) wrong(); p++; }
    struct Deep { Reader &r; explicit Deep(Reader &x) : r(x) { if (++r.depth > 200) wrong(); } ~Deep() { r.depth--; } };
    long number()
    {
        if (peek() < '0' || peek() > '9') wrong();
        long n = 0;
        while (peek() >= '0' && peek() <= '9') { n = n * 10 + (*p++ - '0'); if (n > 100000000) wrong(); }
        return n;
    }
    long seq()                                              /* _ is 0, 0_ is 1, ... A_ is 11 */
    {
        if (take("_")) return 0;
        long n = 0;
        for (char c; (c = peek()) != '_'; p++) { if (c >= '0' && c <= '9') n = n * 36 + c - '0'; else if (c >= 'A' && c <= 'Z') n = n * 36 + c - 'A' + 10; else wrong(); if (n > 100000) wrong(); }
        p++;
        return n + 1;
    }
    long count() { if (take("_")) return 0; const long n = number(); need('_'); return n + 1; }      /* the same with a decimal number */
    void add(const Name &n, const char *from, bool late = false) { if (keep) subs.push_back(Sub{n, from, last, late, lambda}); }

    /* ---------------------------------------------------------------- types */
    static string open(const Name &n) { return !n.fn && !n.arr ? n.l : n.l + (n.l.empty() || n.l.back() == '(' || n.l.back() == '*' || n.l.back() == '&' || n.l.back() == ' ' ? "(" : " ("); }
    static Name point(const Name &n, const string &sign)
    {
        Name r;
        if (n.fn || n.arr) { r.l = open(n) + sign; r.r = ")" + n.r; }
        else {
            r.l = n.l; r.r = n.r;
            if (sign[0] == '&' && !r.l.empty() && r.l.back() == '&') { if (sign == "&" && r.l.size() > 1 && r.l[r.l.size() - 2] == '&') r.l.pop_back(); }      /* T&& & is T& */
            else r.l += sign;
        }
        return r;
    }
    string cv() { string s; if (take("r")) s += " restrict"; if (take("V")) s += " volatile"; if (take("K")) s += " const"; return s.empty() ? s : order(s); }
    static string order(const string &s) { string r; for (const char *w : {" const", " volatile", " restrict"}) if (s.find(w) != string::npos) r += w; return r; }
    string list()                                           /* the types of parameters up to E or the end */
    {
        string s;
        bool first = true;
        while (peek() && peek() != 'E' && peek() != '.' && !(peek(0) == 'R' && peek(1) == 'E') && !(peek(0) == 'O' && peek(1) == 'E')) {
            const bool pack = peek() == 'D' && peek(1) == 'p';
            const string t = type().flat();
            if (pack && t.empty()) continue;
            if (!first) s += ", ";
            s += t;
            first = false;
        }
        return s == "void" ? string() : s;
    }
    Name function(const string &q)
    {
        string spec;
        if (take("Do")) spec = " noexcept";
        else if (take("DO")) { spec = " noexcept(" + expr() + ")"; need('E'); }
        else if (take("Dw")) { spec = " throw("; for (bool f = true; !take("E"); f = false) { if (!f) spec += ", "; spec += type().flat(); } spec += ")"; }
        take("Dx");
        need('F');
        take("Y");
        const Name res = type();
        Name r;
        r.fn = true;
        const string a = list();
        const char *ref = take("R") ? " &" : take("O") ? " &&" : "";
        need('E');
        r.l = res.l;
        if (res.r.empty()) r.l += ' ';
        r.r = "(" + a + ")" + q + ref + spec + res.r;
        return r;
    }
    Name type() { const bool k = keep_args; keep_args = false; Name r = read_type(); keep_args = k; return r; }
    Name read_type()
    {
        const Deep d(*this);
        const char *const from = p, c = peek();
        const long n0 = params;
        Name r;
        if (c == 'r' || c == 'V' || c == 'K') {
            const string q = cv();
            if (peek() == 'F' || (peek() == 'D' && (peek(1) == 'o' || peek(1) == 'O' || peek(1) == 'w' || peek(1) == 'x'))) r = function(q);
            else {
                r = type();
                if (r.arr) { r.l += q; }                    /* an array of const things */
                else if (!r.fn && (r.l.size() < q.size() || r.l.compare(r.l.size() - q.size(), q.size(), q) != 0)) r.l += q;
                else if (r.fn) r.r += q;
            }
            add(r, from, params != n0);
            return r;
        }
        if (const char *s = simple(c)) { p++; r.l = s; last = s; return r; }
        switch (c) {
        case 'P': p++; r = point(type(), "*"); break;
        case 'R': p++; r = point(type(), "&"); break;
        case 'O': p++; r = point(type(), "&&"); break;
        case 'C': p++; r = type(); r.l += " _Complex"; break;
        case 'G': p++; r = type(); r.l += " _Imaginary"; break;
        case 'F': r = function(""); break;
        case 'A': {
            p++;
            string n;
            if (peek() >= '0' && peek() <= '9') n = std::to_string(number()); else if (peek() != '_') n = expr();
            need('_');
            const Name e = type();
            r.arr = true;
            r.l = e.l;
            r.r = (e.arr ? "[" : " [") + n + "]" + (e.arr && e.r[0] == ' ' ? e.r.substr(1) : e.r);
            if (e.arr) r.r = " " + r.r;
            break;
        }
        case 'M': {
            p++;
            const string k = type().flat();
            const Name m = type();
            if (m.fn) { r.l = open(m) + k + "::*"; r.r = ")" + m.r; }
            else if (m.arr) { r.l = open(m) + k + "::*"; r.r = ")" + m.r; }
            else { r.l = m.l + " " + k + "::*"; r.r = m.r; }
            break;
        }
        case 'T':
            if (peek(1) == 's' || peek(1) == 'u' || peek(1) == 'e') { p += 2; r.l = name(false); break; }
            r = param();
            add(r, from, params != n0);
            if (peek() == 'I') { r = Name{r.flat() + targs(), "", false, false}; add(r, from, params != n0); }
            return r;
        case 'D':
            switch (peek(1)) {
            case 'd': p += 2; r.l = "decimal64"; return r;
            case 'e': p += 2; r.l = "decimal128"; return r;
            case 'f': p += 2; r.l = "decimal32"; return r;
            case 'h': p += 2; r.l = "half"; return r;
            case 'i': p += 2; r.l = "char32_t"; return r;
            case 's': p += 2; r.l = "char16_t"; return r;
            case 'u': p += 2; r.l = "char8_t"; return r;
            case 'a': p += 2; r.l = "auto"; return r;
            case 'c': p += 2; r.l = "decltype(auto)"; return r;
            case 'n': p += 2; r.l = "decltype(nullptr)"; return r;
            case 'F': p += 2; r.l = "_Float" + std::to_string(number()); if (take("x")) r.l += 'x'; else if (take("b")) r.l = "std::bfloat16_t"; else need('_'); return r;
            case 't': case 'T': p += 2; r.l = "decltype (" + expr() + ")"; need('E'); break;
            case 'p': r = pack([this] { return type().flat(); }); add(r, from, params != n0); return r;
            case 'o': case 'O': case 'w': case 'x': r = function(""); break;
            case 'v': { p += 2; string n; if (peek() == '_') { p++; n = expr(); } else n = std::to_string(number()); need('_'); r = type(); r.l += " __vector(" + n + ")"; break; }
            default: wrong();
            }
            break;
        case 'u': p++; r.l = source(); break;
        case 'S':
            if (peek(1) != 't') {
                r = subst();
                if (peek() == 'I') { r = Name{r.flat() + targs(), "", false, false}; add(r, from, params != n0); }
                return r;
            }
            r.l = name(false);
            break;
        case 'U': {                                         /* a vendor's word: U8__vector... */
            if (peek(1) == 't' || peek(1) == 'l') { r.l = name(false); break; }
            p++;
            const string w = source();
            string a;
            if (peek() == 'I') a = targs();
            r = type();
            r.l += " " + w + a;
            break;
        }
        default: r.l = name(false);
        }
        add(r, from, params != n0);
        return r;
    }
    /* reads one pattern once for each element of the pack in it */
    template<class F> Name pack(F read)
    {
        p += 2;
        const char *const from = p;
        const int was = at, had = elements;
        const bool k = keep;
        at = 0;
        elements = -1;
        string s;
        const size_t n0 = subs.size();
        s = read();
        const int n = elements;
        const char *const after = p;
        keep = false;
        if (n == 0) { s.clear(); for (size_t i = n0; i < subs.size(); i++) if (!subs[i].from) subs[i].from = from; }
        for (int i = 1; i < n; i++) { p = from; at = i; s += ", " + read(); }
        p = after;
        at = was;
        elements = had;
        keep = k;
        Name r;
        r.l = n < 0 ? s + "..." : s;
        return r;
    }
    static string join(const std::vector<Arg> &v)
    {
        string s;
        for (const Arg &a : v) { const string t = a.is_pack ? join(a.pack) : a.one.flat(); if (a.is_pack && t.empty()) continue; if (!s.empty()) s += ", "; s += t; }
        return s;
    }
    Name param()
    {
        need('T');
        params++;
        const long n = count();
        if (lambda) { Name r; r.l = "auto:" + std::to_string(n + 1); return r; }
        if (static_cast<size_t>(n) >= args.size()) wrong();
        const Arg &a = args[static_cast<size_t>(n)];
        if (!a.is_pack) return a.one;
        Name r;
        if (at < 0) { r.l = join(a.pack); return r; }
        elements = static_cast<int>(a.pack.size());
        return static_cast<size_t>(at) < a.pack.size() ? a.pack[static_cast<size_t>(at)].one : r;
    }
    long params = 0;                                        /* how many T_ have been read */
    bool lambda = false;                                    /* T_ in the parameters of a generic lambda is "auto" */

    /* ---------------------------------------------------------------- names */
    string source()
    {
        const long n = number();
        if (n < 1 || end - p < n) wrong();
        string s(p, static_cast<size_t>(n));
        p += n;
        if (s.compare(0, 8, "_GLOBAL_") == 0 && s.size() > 9 && s[9] == 'N') s = "(anonymous namespace)";
        return s;
    }
    string tags() { string s; while (take("B")) s += "[abi:" + source() + "]"; return s; }
    Name subst()
    {
        need('S');
        const char c = peek();
        Name r;
        const auto std_name = [&](const char *shrt, const char *full, const char *word) { p++; const bool whole = peek() == 'C' || peek() == 'D'; last = word; r.l = whole ? full : shrt; return r; };
        switch (c) {
        case 't': p++; r.l = last = "std"; return r;
        case 'a': return std_name("std::allocator", "std::allocator", "allocator");
        case 'b': return std_name("std::basic_string", "std::basic_string", "basic_string");
        case 's': return std_name("std::string", "std::basic_string<char, std::char_traits<char>, std::allocator<char> >", "basic_string");
        case 'i': return std_name("std::istream", "std::basic_istream<char, std::char_traits<char> >", "basic_istream");
        case 'o': return std_name("std::ostream", "std::basic_ostream<char, std::char_traits<char> >", "basic_ostream");
        case 'd': return std_name("std::iostream", "std::basic_iostream<char, std::char_traits<char> >", "basic_iostream");
        }
        const size_t n = static_cast<size_t>(seq());
        if (n >= subs.size()) wrong();
        last = subs[n].last;
        const bool other = subs[n].late && subs[n].lambda != lambda;
        if (!subs[n].from || (at < 0 && !other)) return subs[n].name;
        const char *const back = p;                         /* inside a pack: read it again, for this element */
        const bool k = keep;
        const string l = last;
        keep = false;
        p = subs[n].from;
        const int had = elements;
        elements = -1;
        r = type();
        if (elements < 0) { elements = had; if (!other) r = subs[n].name; }
        keep = k;
        p = back;
        last = l;
        return r;
    }
    string targs(const string &behind = string())
    {
        need('I');
        std::vector<Arg> v;
        const string word = last;
        while (!take("E")) { if (take("Q")) { if (keep_args) args = v; expr(); } else v.push_back(arg()); }      /* Q: what "requires" asks; is left out */
        string s = !behind.empty() && behind.back() == '<' ? " <" : "<";
        s += join(v);
        s += s.back() == '>' ? " >" : ">";
        last = word;
        if (keep_args) args = static_cast<std::vector<Arg> &&>(v);
        return s;
    }
    bool keep_args = true;                                  /* these arguments are what T_ means from now on */
    Arg arg()
    {
        const Deep d(*this);
        Arg a;
        const bool k = keep_args;
        keep_args = false;
        if (take("J")) { a.is_pack = true; while (!take("E")) a.pack.push_back(arg()); }
        else if (take("X")) { const bool gt = peek() == 'g' && peek(1) == 't'; a.one.l = expr(); need('E'); if (gt) a.one.l = "(" + a.one.l + ")"; }
        else if (peek() == 'L') a.one.l = expr();
        else a.one = type();
        keep_args = k;
        return a;
    }
    /* the word of a constructor: the name without its scope and arguments */
    string word()
    {
        string s;
        plain_end = false;
        const char c = peek(), d = peek(1);
        if (c >= '0' && c <= '9') s = last = source();
        else if (c == 'L') { p++; s = last = source(); }    /* a static name */
        else if (c == 'C' && d >= '1' && d <= '5') { p += 2; plain_end = true; s = last; }
        else if (c == 'C' && d == 'I') { p += 3; type(); plain_end = true; s = last; }
        else if (c == 'D' && d >= '0' && d <= '5') { p += 2; plain_end = true; s = "~" + last; }
        else if (c == 'D' && d == 'C') { p += 2; s = "["; for (bool f = true; !take("E"); f = false) { if (!f) s += ", "; s += source(); } s += "]"; }
        else if (c == 'U' && d == 't') { p += 2; s = last = "{unnamed type#" + std::to_string(count() + 1) + "}"; }
        else if (c == 'U' && d == 'l') {
            p += 2;
            const bool was = lambda;
            lambda = true;
            while (peek() == 'T' && peek(1) == 'y') p += 2;                         /* []<class T> */
            const string l = list();
            lambda = was;
            need('E');
            s = last = "{lambda(" + l + ")#" + std::to_string(count() + 1) + "}";
        } else s = last = oper();
        return s + tags();
    }
    string oper()
    {
        if (take("cv")) { const bool k = keep_args; keep_args = false; const string s = "operator " + type().flat(); keep_args = k; plain_end = true; return s; }
        if (take("li")) return "operator\"\" " + source();
        for (const Op &o : ops) if (take(o.code)) return string("operator") + o.text;
        wrong();
    }
    /* any name; top: of the whole symbol, so that qualifiers and "has a result type" count */
    string name(bool top)
    {
        const Deep d(*this);
        string s;
        tmpl = false;
        if (take("N")) {
            string q = cv();
            if (take("R")) q += " &"; else if (take("O")) q += " &&";
            if (top) quals = q;
            bool first = true, pushed = false;
            while (!take("E")) {
                const char c = peek();
                pushed = false;
                if (c == 'S') {
                    const bool st = peek(1) == 't';
                    s = subst().flat();
                    first = false;
                    if (st) continue;
                    tmpl = false;
                    continue;
                }
                if (c == 'I') { if (first) wrong(); const bool e = plain_end; s += targs(s); tmpl = true; plain_end = e; }
                else if (c == 'T') { s = param().flat(); }
                else if (c == 'D' && (peek(1) == 't' || peek(1) == 'T')) { p += 2; s = "decltype (" + expr() + ")"; need('E'); }
                else if (c == 'M') { p++; continue; }
                else { const string w = word(); s += (first ? "" : "::") + w; tmpl = false; }
                first = false;
                add(Name{s, "", false, false}, nullptr);
                pushed = true;
            }
            if (pushed && keep) subs.pop_back();            /* the whole: whoever asked for it adds it */
            if (first) wrong();
            return s;
        }
        if (take("Z")) {
            const std::vector<Arg> a = args;
            s = encoding(true);
            need('E');
            if (take("s")) { skip(); return s + "::string literal"; }
            args = a;
            if (take("d")) { const long n = count(); s += "::{default arg#" + std::to_string(n + 1) + "}"; }
            const string in = name(top);
            skip();
            return s + "::" + in;
        }
        if (peek() == 'S' && peek(1) != 't') {
            s = subst().flat();
            if (peek() != 'I') wrong();
            s += targs();
            tmpl = true;
            return s;
        }
        if (take("St")) s = "std::";
        s += word();
        if (peek() == 'I') { add(Name{s, "", false, false}, nullptr); const bool e = plain_end; s += targs(s); tmpl = true; plain_end = e; }
        return s;
    }
    void skip() { if (take("__")) { number(); need('_'); } else if (peek() == '_' && peek(1) >= '0' && peek(1) <= '9') p += 2; }

    /* ---------------------------------------------------------------- values */
    string expr()
    {
        const Deep d(*this);
        const char c = peek(), e = peek(1);
        if (c == 'L') {
            p++;
            if (take("_Z")) { const string s = encoding(); need('E'); return s; }
            const char k = peek();
            const string t = type().flat();
            string v;
            while (peek() && peek() != 'E') v += *p++;
            need('E');
            if (v[0] == 'n') v[0] = '-';
            switch (k) {
            case 'b': if (v == "0" || v == "1") return v == "1" ? "true" : "false"; break;
            case 'i': return v; case 'j': return v + "u"; case 'l': return v + "l"; case 'm': return v + "ul"; case 'x': return v + "ll"; case 'y': return v + "ull";
            case 'f': case 'd': case 'e': return "(" + t + ")[" + v + "]";
            case 'D': if (t == "decltype(nullptr)") return "(decltype(nullptr))0"; break;
            }
            return "(" + t + ")" + v;
        }
        if (c == 'T') { return param().flat(); }
        if (c == 'f' && (e == 'p' || e == 'L')) {
            if (e == 'L') { p += 2; number(); need('p'); } else p += 2;
            cv();
            if (take("T")) return "this";
            return "{parm#" + std::to_string(count() + 1) + "}";
        }
        if (take("cl")) { string s = expr(); if (s.empty() || !(s.back() == ')')) {} s += "("; for (bool f = true; !take("E"); f = false) { if (!f) s += ", "; s += expr(); } return s + ")"; }
        if (take("cv")) { const string t = type().flat(); if (take("_")) { string s = "(" + t + ")("; for (bool f = true; !take("E"); f = false) { if (!f) s += ", "; s += expr(); } return s + ")"; } return "(" + t + ")" + wrap(); }
        if (take("tl")) { string s = type().flat() + "{"; for (bool f = true; !take("E"); f = false) { if (!f) s += ", "; s += expr(); } return s + "}"; }
        if (take("il")) { string s = "{"; for (bool f = true; !take("E"); f = false) { if (!f) s += ", "; s += expr(); } return s + "}"; }
        if (take("st")) return "sizeof (" + type().flat() + ")";
        if (take("sz")) return "sizeof " + wrap();
        if (take("at")) return "alignof (" + type().flat() + ")";
        if (take("az")) return "alignof " + wrap();
        if (take("nx")) return "noexcept (" + expr() + ")";
        if (take("sZ")) {
            const int was = at, had = elements;
            at = 0; elements = -1;
            const string s = peek() == 'T' ? param().flat() : expr();
            const int n = elements;
            at = was; elements = had;
            return n < 0 ? "sizeof...(" + s + ")" : std::to_string(n);
        }
        if (c == 's' && e == 'p') return pack([this] { return expr(); }).l;
        if (take("ti")) return "typeid (" + type().flat() + ")";
        if (take("te")) return "typeid (" + expr() + ")";
        if (take("dt")) { const string s = wrap(); return s + "." + member(); }
        if (take("pt")) { const string s = wrap(); return s + "->" + member(); }
        if (take("ds")) { const string s = wrap(); return s + ".*" + wrap(); }
        if (take("ix")) { const string s = wrap(); return s + "[" + expr() + "]"; }
        if (take("qu")) { const string a = wrap(), b = wrap(); return a + " ? " + b + " : " + wrap(); }
        if (take("tr")) return "throw";
        if (take("tw")) return "throw " + wrap();
        for (const char *k : {"dc", "sc", "cc", "rc"}) if (take(k)) { const string t = type().flat(); return string(*k == 'd' ? "dynamic" : *k == 's' ? "static" : *k == 'c' ? "const" : "reinterpret") + "_cast<" + t + ">(" + expr() + ")"; }
        if (take("on")) { string s = oper(); if (peek() == 'I') s += plain_args(); return s; }
        if (c == 's' && e == 'r') return scoped();
        if (c >= '0' && c <= '9') { string s = source(); if (peek() == 'I') s += plain_args(); return s; }
        for (const Op &o : ops) {
            if (o.kind == 'n' || !take(o.code)) continue;
            if (o.kind == 'p') { if (take("_")) return o.text + wrap(); return wrap() + o.text; }
            if (o.kind == 1) return o.text + wrap();
            const string a = wrap();
            return a + o.text + wrap();
        }
        wrong();
    }
    string plain_args() { const bool k = keep_args; keep_args = false; const string s = targs(); keep_args = k; return s; }
    string wrap()                                           /* a part of a larger expression, in brackets if it is one itself */
    {
        const char c = peek(), e = peek(1);
        const string s = expr();
        return c == 'T' || (c == 'f' && e == 'p') || (c >= '0' && c <= '9') ? s : "(" + s + ")";
    }
    string member() { if (peek() == 's' && peek(1) == 'r') return scoped(); if (take("on")) return oper(); if (take("dn")) return "~" + (peek() >= '0' && peek() <= '9' ? source() : type().flat()); if (peek() == 'L' || peek() == 'T' || (peek() == 'f' && peek(1) == 'p')) return expr(); string s = source(); if (peek() == 'I') s += plain_args(); return s; }
    string scoped()                                         /* sr <type> <name>, srN <type> <level>+ E <name> */
    {
        p += 2;
        const bool k = keep_args;
        keep_args = false;
        string s;
        if (take("N")) { s = type().flat(); while (!take("E")) { s += "::" + source(); if (peek() == 'I') s += targs(); } }
        else if (peek() >= '0' && peek() <= '9' ) { while (!take("E")) { s += (s.empty() ? "" : "::") + source(); if (peek() == 'I') s += targs(); } }
        else s = type().flat();
        s += "::";
        if (take("on")) s += oper(); else s += source();
        if (peek() == 'I') s += targs();
        keep_args = k;
        return s;
    }

    /* ---------------------------------------------------------------- the whole */
    void offset(char c) { if (c == 'h') { take("n"); number(); need('_'); } else if (c == 'v') { take("n"); number(); need('_'); take("n"); number(); need('_'); } else wrong(); }
    string encoding(bool local = false)                     /* local: something else stands in this function; then without the result type */
    {
        const Deep d(*this);
        if (peek() == 'T' && peek(1) != '_' && !(peek(1) >= '0' && peek(1) <= '9')) {
            p++;
            const char c = peek();
            p++;
            switch (c) {
            case 'V': return "vtable for " + type().flat();
            case 'T': return "VTT for " + type().flat();
            case 'I': return "typeinfo for " + type().flat();
            case 'S': return "typeinfo name for " + type().flat();
            case 'h': offset('h'); return "non-virtual thunk to " + encoding();
            case 'v': offset('v'); return "virtual thunk to " + encoding();
            case 'c': { const char a = *p++; offset(a); const char b = *p++; offset(b); return "covariant return thunk to " + encoding(); }
            case 'C': { const string a = type().flat(); number(); need('_'); return "construction vtable for " + type().flat() + "-in-" + a; }
            case 'W': return "TLS wrapper function for " + name(true);
            case 'H': return "TLS init function for " + name(true);
            case 'A': return "template parameter object for " + arg().one.flat();
            }
            wrong();
        }
        if (take("GV")) return "guard variable for " + name(true);
        if (take("GR")) { const string s = name(true); const long n = peek() ? seq() : 0; return "reference temporary #" + std::to_string(n) + " for " + s; }
        if (take("GTt")) return "transaction clone for " + encoding();
        const string q0 = quals;
        quals.clear();
        const bool k = keep_args;
        keep_args = true;
        const string s = name(true);
        keep_args = k;
        const bool result = tmpl && !plain_end;
        const string q = quals;
        quals = q0;
        if (!peek() || peek() == 'E' || peek() == '.') { tmpl = result; return s; }
        Name res;
        if (result) res = type();
        const string a = list();
        string o;
        if (result && !local) { o = res.l; if (res.r.empty()) o += ' '; }
        return o + s + "(" + a + ")" + q + (local ? string() : res.r);
    }
    string symbol()
    {
        string s;
        if (take("_Z") || take("__Z")) {
            s = encoding();
            if (peek() == '.') { s += " [clone " + string(p) + "]"; p = end; }
        } else s = type().flat();
        if (p != end) wrong();
        return s;
    }
};

}

extern "C" char *abi::__cxa_demangle(const char *name, char *space, size_t *n, int *status)
{
    int unused;
    if (!status) status = &unused;
    if (!name || (space && !n)) { *status = -3; return nullptr; }
    try {
        const string s = Reader(name).symbol();
        if (!space || *n < s.size() + 1) {
            char *b = static_cast<char *>(realloc(space, s.size() + 1));
            if (!b) { *status = -1; return nullptr; }
            space = b;
            if (n) *n = s.size() + 1;
        }
        memcpy(space, s.c_str(), s.size() + 1);
        *status = 0;
        return space;
    }
    catch (const Reader::Wrong &) { *status = -2; }
    catch (...) { *status = -1; }
    return nullptr;
}
