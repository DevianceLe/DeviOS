/* comp_sess.c -- the sessions of the accounts signed in at once (comp_sess.h, docs/accounts.md).  A window's session is
 * kept beside it here, by its slot and handle: ui_window (ui_priv.h) is the toolkit's and keeps its form. */
#include "ui_priv.h"
#include "comp.h"
#include "comp_sess.h"
#include "lock.h"

#define SLOTS 256
int csess_cur, csess_creating;
static struct { ui_window *h; int uid; uint8_t hid; } tag[SLOTS];   /* hid: its layer was shown and we hid it */

static int slot_of(const struct ui_window *w)
{
    ui_window *h = wm_handle((struct ui_window *)w);
    int s = (int)((uintptr_t)h & 0xFF) - 1;
    return h && s >= 0 && s < SLOTS ? s : -1;
}

void csess_tag(struct ui_window *w)
{
    int s = slot_of(w);
    if (s < 0) return;
    tag[s].h = wm_handle(w);
    tag[s].uid = csess_creating ? csess_creating : csess_cur;
    tag[s].hid = 0;
}

int csess_of(const struct ui_window *w)
{
    int s = slot_of(w);
    if (s < 0 || tag[s].h != wm_handle((struct ui_window *)w)) return 0;
    return tag[s].uid;
}

int csess_hides(const struct ui_window *w)
{
    int u = w ? csess_of(w) : 0;
    return u && csess_cur && u != csess_cur;
}

/* what is shown follows the session: its windows' layers on, the others' off (and remembered) */
static void apply(void)
{
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        int s = slot_of(w);
        if (s < 0 || !w->L) continue;
        if (csess_hides(w)) {
            if (w->L->visible) { w->L->visible = 0; tag[s].hid = 1; wm_damage(w->L->x - 40, w->L->y - 40, w->L->w + 80, w->L->h + 80); }
        } else if (tag[s].hid) {
            tag[s].hid = 0;
            if (!w->minimized) { w->L->visible = 1; wm_damage(w->L->x - 40, w->L->y - 40, w->L->w + 80, w->L->h + 80); }
        }
    }
}

void csess_show(int uid)
{
    int was = csess_cur;
    csess_cur = uid;
    if (was && was != uid) {
        int n = 0;
        for (int i = 0; ; i++) { struct ui_window *w = wm_win_by_index(i); if (!w) break; n += csess_of(w) == was; }
        klog(KLOG_INFO, "comp: another session on the screen (%d window%s of the last one hidden)", n, n == 1 ? "" : "s");
    }
    /* windows made before anybody signed in (none, mostly) belong to the first session */
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        int s = slot_of(w);
        if (s >= 0 && (tag[s].h != wm_handle(w) || !tag[s].uid)) { tag[s].h = wm_handle(w); tag[s].uid = uid; tag[s].hid = 0; }
    }
    apply();
    wm_damage_all();
}

void csess_end(int uid)
{
    int n = 0;
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        if (csess_of(w) != uid) continue;
        wm_request_close(w);
        n++;
    }
    klog(KLOG_INFO, "comp: %d window%s of the session asked to close", n, n == 1 ? "" : "s");
}

void csess_tick(void)
{
    static uint64_t t;
    uint64_t now = clock_ms();
    if (now - t < 200) return;
    t = now;
    apply();                                  /* a program of a hidden session may show its window again */
}
