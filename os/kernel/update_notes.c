/* update_notes.c -- split out by the
 * release notes as short titles (update_progress.h), for the update
 * notification (the kernel) and the Software window (dv-software). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "update_progress.h"

static void cut_utf8(char *t, size_t n)            /* t[n] = 0, not inside a character */
{
    while (n > 0 && ((unsigned char)t[n] & 0xC0) == 0x80) n--;
    t[n] = 0;
}

int update_notes_titles(const char *notes, char out[][120], int max, int *nmore)
{
    int merges = 0, n = 0, more = 0;
    for (const char *l = notes; l && *l; ) {
        if (!strncmp(l, "Merge ", 6)) merges = 1;
        l = strchr(l, '\n');
        if (l) l++;
    }
    for (const char *l = notes; l && *l; ) {
        const char *e = strchr(l, '\n');
        const char *s = l, *end = e ? e : l + strlen(l);
        int m = !strncmp(l, "Merge ", 6);
        if (!merges || m) {
            if (m) {                                   /* "Merge <branch> (<commit>): <summary>" */
                const char *q = 0;
                for (const char *p = l; p + 2 < end && !q; p++) if (p[0] == ')' && p[1] == ':' && p[2] == ' ') q = p + 3;
                s = q ? q : l + 6;
            }
            for (const char *p = s; p < end; p++) if (*p == ';') { end = p; break; }
            while (s < end && *s == ' ') s++;
            while (end > s && end[-1] == ' ') end--;
            if (end > s) {
                char t[120];
                size_t k = (size_t)(end - s);
                if (k > sizeof t - 1) k = sizeof t - 1;
                memcpy(t, s, k);
                t[k] = 0;
                cut_utf8(t, k);
                if (t[0] >= 'a' && t[0] <= 'z') t[0] = (char)(t[0] - 32);
                int dup = 0;
                for (int i = 0; i < n && !dup; i++) dup = !strcmp(out[i], t);
                if (!dup) {
                    if (n < max) strlcpy(out[n++], t, sizeof t);
                    else more++;
                }
            }
        }
        l = e ? e + 1 : 0;
    }
    if (nmore) *nmore = more;
    return n;
}
