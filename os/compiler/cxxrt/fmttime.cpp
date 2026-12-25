/* fmttime.cpp -- the % signs in the format of a time */
#include <chrono>
#include <format>
#include <stdio.h>

namespace std {

string __fmt_real(double v) { char b[40]; return string(b, static_cast<size_t>(snprintf(b, sizeof b, "%g", v))); }

static const char days[] = "Sunday\0   Monday\0   Tuesday\0  Wednesday\0Thursday\0 Friday\0   Saturday\0 ";
static const char months[] = "January\0  February\0 March\0    April\0    May\0      June\0     July\0     August\0   September\0October\0  November\0 December\0 ";
static void put(string &o, long v, int places, char with = '0')
{
    char b[24];
    int n = 0;
    do b[n++] = static_cast<char>('0' + v % 10); while (v /= 10);
    while (n < places) b[n++] = with;
    while (n) o += b[--n];
}
static void put_year(string &o, int y) { if (y < 0) o += '-'; put(o, y < 0 ? -y : y, 4); }
/* the week of a date in the count of ISO 8601, and the year it belongs to */
static int iso_week(const __time_parts &p, int &year)
{
    const long wd = (p.__days + 3) % 7, monday0 = p.__days - (wd < 0 ? wd + 7 : wd), thursday = monday0 + 3;
    year = chrono::__from_days(thursday).__y;
    return static_cast<int>((thursday - chrono::__to_days(year, 1, 1)) / 7) + 1;
}
void __fmt_time(format_context &c, const __fmt_spec &spec, string_view how, const __time_parts &p)
{
    __fmt_spec f = spec;
    __fmt_resolve(f, c);
    if (how.empty()) { __fmt_pad(c.__text(), f, p.__plain, __fmt_width(p.__plain), '<'); return; }
    string o;
    bool minus = p.__neg;                                   /* in front of the first thing that can be below zero */
    const auto need = [&](unsigned bits) { if ((p.__has & bits) != bits) __throw_format_error("this kind of time does not have what a % asks for"); };
    const auto sign = [&] { if (minus) o += '-'; minus = false; };
    const auto clock = [&](int parts, bool fraction) {      /* 1: 04, 2: 04:05, 3: 04:05:06.078 */
        need(__time_parts::__clock);
        sign();
        put(o, p.__h, 2);
        if (parts > 1) { o += ':'; put(o, p.__min, 2); }
        if (parts > 2) { o += ':'; put(o, p.__s, 2); if (fraction && !p.__frac.empty()) o += '.' + p.__frac; }
    };
    const auto name = [&](const char *list, int size, unsigned i, bool whole) { const char *s = list + static_cast<unsigned>(size) * i; if (whole) o += s; else o.append(s, 3); };
    const auto weekday = [&] { need(__time_parts::__week); if (p.__w > 6) __throw_format_error("this is no day of the week"); return p.__w; };
    const auto month = [&] { need(__time_parts::__month); if (p.__m < 1 || p.__m > 12) __throw_format_error("this is no month"); return p.__m - 1; };
    const long hour = p.__h % 24, twelve = hour % 12 ? hour % 12 : 12;
    for (const char *s = how.data(), *const e = s + how.size(); s != e; ++s) {
        if (*s != '%') { if (*s == '{') __throw_format_error("a { stands in the format of a time"); o += *s; continue; }
        char mod = 0;
        if (++s != e && (*s == 'E' || *s == 'O')) mod = *s++;
        if (s == e) __throw_format_error("a % has no letter");
        const char k = *s;
        if (mod && !__fmt_any(k, mod == 'E' ? "cCxXyYz" : "deHImMSuUVwWyz")) __throw_format_error("this letter does not go with E or O");
        switch (k) {
        case '%': o += '%'; break;
        case 'n': o += '\n'; break;
        case 't': o += '\t'; break;
        case 'a': case 'A': name(days, 10, weekday(), k == 'A'); break;
        case 'b': case 'h': case 'B': name(months, 10, month(), k == 'B'); break;
        case 'u': { const unsigned w = weekday(); o += static_cast<char>('0' + (w ? w : 7)); break; }
        case 'w': o += static_cast<char>('0' + weekday()); break;
        case 'C': { need(__time_parts::__year); const int y = p.__y, n = y < 0 ? (y - 99) / 100 : y / 100; if (n < 0) o += '-'; put(o, n < 0 ? -n : n, 2); break; }
        case 'y': need(__time_parts::__year); put(o, (p.__y < 0 ? -p.__y : p.__y) % 100, 2); break;
        case 'Y': need(__time_parts::__year); put_year(o, p.__y); break;
        case 'm': need(__time_parts::__month); put(o, p.__m, 2); break;
        case 'd': need(__time_parts::__day); put(o, p.__d, 2); break;
        case 'e': need(__time_parts::__day); put(o, p.__d, 2, ' '); break;
        case 'D': case 'x': need(__time_parts::__year | __time_parts::__month | __time_parts::__day); put(o, p.__m, 2); o += '/'; put(o, p.__d, 2); o += '/'; put(o, (p.__y < 0 ? -p.__y : p.__y) % 100, 2); break;
        case 'F': need(__time_parts::__year | __time_parts::__month | __time_parts::__day); put_year(o, p.__y); o += '-'; put(o, p.__m, 2); o += '-'; put(o, p.__d, 2); break;
        case 'c':
            need(__time_parts::__whole | __time_parts::__clock);
            name(days, 10, weekday(), false); o += ' '; name(months, 10, month(), false); o += ' '; put(o, p.__d, 2, ' '); o += ' '; clock(3, false); o += ' '; put_year(o, p.__y);
            break;
        case 'j': if (p.__has & __time_parts::__length) { sign(); put(o, p.__days, 1); } else { need(__time_parts::__whole); put(o, p.__days - chrono::__to_days(p.__y, 1, 1) + 1, 3); } break;
        case 'U': case 'W': {                               /* the weeks since the first Sunday or Monday of the year */
            need(__time_parts::__whole);
            const long day = p.__days - chrono::__to_days(p.__y, 1, 1), w = k == 'U' ? p.__w : (p.__w + 6) % 7;
            put(o, (day + 7 - w) / 7, 2);
            break;
        }
        case 'V': case 'G': case 'g': {
            need(__time_parts::__whole);
            int y;
            const int w = iso_week(p, y);
            if (k == 'V') put(o, w, 2); else if (k == 'G') put_year(o, y); else put(o, (y < 0 ? -y : y) % 100, 2);
            break;
        }
        case 'H': clock(1, false); break;
        case 'I': need(__time_parts::__clock); sign(); put(o, twelve, 2); break;
        case 'M': need(__time_parts::__clock); sign(); put(o, p.__min, 2); break;
        case 'S': need(__time_parts::__clock); sign(); put(o, p.__s, 2); if (!mod && !p.__frac.empty()) o += '.' + p.__frac; break;
        case 'p': need(__time_parts::__clock); o += hour < 12 ? "AM" : "PM"; break;
        case 'r': need(__time_parts::__clock); sign(); put(o, twelve, 2); o += ':'; put(o, p.__min, 2); o += ':'; put(o, p.__s, 2); o += hour < 12 ? " AM" : " PM"; break;
        case 'R': clock(2, false); break;
        case 'T': clock(3, true); break;
        case 'X': clock(3, false); break;
        case 'q': need(__time_parts::__length); o += p.__unit; break;
        case 'Q': need(__time_parts::__length); sign(); o += p.__count; break;
        case 'z': need(__time_parts::__zone); o += mod ? "+00:00" : "+0000"; break;
        case 'Z': need(__time_parts::__zone); o += "UTC"; break;
        default: __throw_format_error("nobody knows this letter behind a %");
        }
    }
    __fmt_pad(c.__text(), f, o, __fmt_width(o), '<');
}

}
