/* clock_strftime.h -- clock_strftime (clock.h), the code itself.  Out of the core, which writes no
 * dates. */
#ifndef CLOCK_STRFTIME_H
#define CLOCK_STRFTIME_H
#include "klib.h"
#include "clock.h"

/* ------------------------------------------------------------- strftime */
size_t clock_strftime(char *buf, size_t cap, const char *f, const struct clock_tm *tm)
{
    static const char wd[] = "SunMonTueWedThuFriSat", mo[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    static const char *const wdl[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const mol[] = { "January", "February", "March", "April", "May", "June", "July",
                                       "August", "September", "October", "November", "December" };
    size_t n = 0;
    if (!cap) return 0;
    for (; *f; f++) {
        char t[32];
        const char *s = t;
        if (*f != '%') { t[0] = *f; t[1] = 0; }
        else {
            int wdi = tm->wday >= 0 && tm->wday < 7 ? tm->wday : 0, mi = tm->mon >= 1 && tm->mon <= 12 ? tm->mon - 1 : 0;
            switch (*++f) {
            case 'Y': ksnprintf(t, sizeof t, "%d", tm->year); break;
            case 'y': ksnprintf(t, sizeof t, "%02d", tm->year % 100); break;
            case 'm': ksnprintf(t, sizeof t, "%02d", tm->mon); break;
            case 'd': ksnprintf(t, sizeof t, "%02d", tm->mday); break;
            case 'e': ksnprintf(t, sizeof t, "%2d", tm->mday); break;
            case 'H': ksnprintf(t, sizeof t, "%02d", tm->hour); break;
            case 'I': ksnprintf(t, sizeof t, "%02d", tm->hour % 12 ? tm->hour % 12 : 12); break;
            case 'M': ksnprintf(t, sizeof t, "%02d", tm->min); break;
            case 'S': ksnprintf(t, sizeof t, "%02d", tm->sec); break;
            case 'j': ksnprintf(t, sizeof t, "%03d", tm->yday + 1); break;
            case 'u': ksnprintf(t, sizeof t, "%d", wdi ? wdi : 7); break;
            case 'w': ksnprintf(t, sizeof t, "%d", wdi); break;
            case 'p': s = tm->hour < 12 ? "AM" : "PM"; break;
            case 'a': ksnprintf(t, sizeof t, "%.3s", wd + 3 * wdi); break;
            case 'A': s = wdl[wdi]; break;
            case 'b': case 'h': ksnprintf(t, sizeof t, "%.3s", mo + 3 * mi); break;
            case 'B': s = mol[mi]; break;
            case 'Z': s = tm->zone[0] ? tm->zone : "UTC"; break;
            case 'z': {
                int32_t o = tm->utcoff < 0 ? -tm->utcoff : tm->utcoff;
                ksnprintf(t, sizeof t, "%c%02d%02d", tm->utcoff < 0 ? '-' : '+', (int)(o / 3600), (int)(o / 60 % 60));
                break;
            }
            case 's': ksnprintf(t, sizeof t, "%ld", (long)(clock_timegm(tm) - tm->utcoff)); break;
            case 'F': case 'T': case 'D': case 'R': case 'c': case 'x': case 'X': {
                const char *sub = *f == 'F' ? "%Y-%m-%d" : *f == 'T' || *f == 'X' ? "%H:%M:%S" :
                                  *f == 'D' || *f == 'x' ? "%m/%d/%y" : *f == 'R' ? "%H:%M" : "%a %b %e %H:%M:%S %Y";
                if (!clock_strftime(t, sizeof t, sub, tm)) t[0] = 0;
                break;
            }
            case 'n': s = "\n"; break;
            case 't': s = "\t"; break;
            case '%': s = "%"; break;
            case 0: f--; s = ""; break;
            default: ksnprintf(t, sizeof t, "%%%c", *f); break;
            }
        }
        size_t k = strlen(s);
        if (n + k >= cap) { buf[0] = 0; return 0; }
        memcpy(buf + n, s, k);
        n += k;
    }
    buf[n] = 0;
    return n;
}

#endif /* CLOCK_STRFTIME_H */
