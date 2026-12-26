/* buildnum.h -- point releases (a new build number comes only with a new kernel; everything else counts .1, .2, .3):
 * Build 289.1 has the same kernel as Build 289.  The feed's manifest says it as "number": 289,
 * "point": 1 (none, or 0: no point release), the release file as a line point=1 after number=289.
 *
 * One way for every program to say it: build_num() gives "289" or "289.1" ("" without a number), and
 * build_cmp() compares two of them.  Programs only (update.c, pkg.c, Software, Settings, Recovery): the
 * core's own lines (debug.c, panic.c, the boot intro) keep the kernel's number and never include this.
 */
#ifndef BUILDNUM_H
#define BUILDNUM_H
#include <stddef.h>
#include <stdint.h>
#include "klib.h"
#include "update.h"

static inline const char *build_num(char *out, size_t cap, int number, int point)
{
    if (!cap) return out;
    if (number <= 0) out[0] = 0;
    else if (point > 0) ksnprintf(out, cap, "%d.%d", number, point);
    else ksnprintf(out, cap, "%d", number);
    return out;
}

/* 1 when (number, point) a is a later build than b, -1 earlier, 0 the same */
static inline int build_cmp(int an, int ap, int bn, int bp)
{
    if (ap < 0) ap = 0;
    if (bp < 0) bp = 0;
    if (an != bn) return an > bn ? 1 : -1;
    return ap > bp ? 1 : ap < bp ? -1 : 0;
}

/* "289.1" or "289" (as build_num writes it, or after "Build "): the number and the point; 0 when it is no number */
static inline int build_parse(const char *s, int *point)
{
    int n = 0, p = 0;
    if (point) *point = 0;
    if (!s || *s < '0' || *s > '9') return 0;
    while (*s >= '0' && *s <= '9' && n < 100000000) n = n * 10 + (*s++ - '0');
    if (*s == '.' && s[1] >= '0' && s[1] <= '9') {
        s++;
        while (*s >= '0' && *s <= '9' && p < 100000) p = p * 10 + (*s++ - '0');
    }
    if (point) *point = p;
    return n;
}
/* The updater's status (struct upd_status, update.h) says the points without a new field: the core and its add-ons
 * copy it by its size and know its form, and a point release keeps both.  dv-software keeps the notes to
 * UPD_NOTES_MAX bytes; the 12 after them are UPD_POINT_SET, the installed build's point and the newest build's.
 * A status from a dv-software before point releases has no mark there: its points are 0. */
#define UPD_NOTES_MAX 2036
#define UPD_POINT_SET 0x31746e70                     /* "pnt1" */
static inline int upd_pt_there(const struct upd_status *s)
{
    int32_t w;
    memcpy(&w, s->notes + UPD_NOTES_MAX, sizeof w);
    return w == UPD_POINT_SET;
}
static inline int upd_pt_get(const struct upd_status *s, int i)     /* i 1: the installed build's point, 2: the newest's */
{
    int32_t w[3];
    memcpy(w, s->notes + UPD_NOTES_MAX, sizeof w);
    return w[0] == UPD_POINT_SET && w[i] > 0 && w[i] < 1000000 ? w[i] : 0;
}
static inline void upd_pt_set(struct upd_status *s, int i, int v)
{
    int32_t w[3];
    memcpy(w, s->notes + UPD_NOTES_MAX, sizeof w);
    if (w[0] != UPD_POINT_SET) { w[0] = UPD_POINT_SET; w[1] = w[2] = 0; s->notes[UPD_NOTES_MAX - 1] = 0; }
    w[i] = v > 0 && v < 1000000 ? v : 0;
    memcpy(s->notes + UPD_NOTES_MAX, w, sizeof w);
}
#define UPD_POINT(s)  upd_pt_get((s), 1)
#define UPD_LPOINT(s) upd_pt_get((s), 2)
#endif /* BUILDNUM_H */
