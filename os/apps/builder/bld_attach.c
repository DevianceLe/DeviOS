/* bld_attach.c -- what can go along with a question (builder.h): the picture of the screen, a file, "This computer", the clipboard's text.  The
 * window may read none of them by itself: the keeper takes them, leaves out what is private, and sends them here (K_ATTACH). */
#include "builder.h"

static char front_title[64];                                 /* the front window in the picture of the screen, "" none */
static int  shot;                                            /* a picture of the screen was asked for and is not here yet */

static void base64(struct sb *o, const uint8_t *p, uint32_t n)
{
    static const char c[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char b[4096];
    int k = 0;
    for (uint32_t i = 0; i < n; i += 3) {
        uint32_t left = n - i, v = (uint32_t)p[i] << 16 | (left > 1 ? (uint32_t)p[i + 1] << 8 : 0) | (left > 2 ? p[i + 2] : 0);
        b[k++] = c[v >> 18];
        b[k++] = c[v >> 12 & 63];
        b[k++] = left > 1 ? c[v >> 6 & 63] : '=';
        b[k++] = left > 2 ? c[v & 63] : '=';
        if (k == sizeof b) { sb_put(o, b, k); k = 0; }
    }
    sb_put(o, b, k);
}

int attach_pic(struct att *a, const char *d, uint32_t n)
{
    int jpeg = n > 2 && (uint8_t)d[0] == 0xFF && (uint8_t)d[1] == 0xD8, r = image_decode(d, n, &a->pic);
    if (r) return r;
    a->data.n = 0;
    sb_put(&a->data, jpeg ? "data:image/jpeg;base64," : "data:image/png;base64,", -1);
    base64(&a->data, (const uint8_t *)d, n);
    a->kind = A_PIC;
    return a->data.bad ? -ENOMEM : 0;
}

/* the fields of K_ATTACH into chip `at`, -1: a new one */
static void put(struct kp_msg *m, int at)
{
    struct kp_r r = kp_fields(m);
    uint32_t kind = kp_gu(&r), screen = kp_gu(&r), n;
    const char *name = kp_gt(&r, 1000, 0), *about = kp_gt(&r, 1000, 0), *d = kp_gt(&r, 12 * KP_MB, &n), *front = kp_gt(&r, 1000, 0);
    struct att *a = at >= 0 && at < npend ? &pend[at] : pend_add(name);
    if (r.bad || !a) { if (!a) view_say("Four things at a time are the most. Send these first, or take one away."); return; }
    if (a == view_over_is() || &a->pic == view_over_is() || &a->data == view_over_is()) view_over(0, 0, 0);
    att_free(a);
    strlcpy(a->name, name, sizeof a->name);
    strlcpy(a->about, about, sizeof a->about);
    a->screen = (int)screen;
    if (screen) strlcpy(front_title, front, sizeof front_title);
    if (kind == 1) { a->kind = A_TEXT; sb_put(&a->data, d, (int)n); }
    else if (attach_pic(a, d, n)) { pend_drop((int)(a - pend)); view_say("There is not enough free memory for the picture."); }
    else klog(KLOG_INFO, "dv-builder: a picture of %dx%d in %d bytes", a->pic.w, a->pic.h, (int)n);
    view_dirty = 1;
}

static void came(struct answer *a, struct kp_msg *m) { if (m->type == K_ATTACH) put(m, (int)a->n); }

static void ended(struct answer *a)
{
    if (!strcmp(a->name, "screen")) shot = 0;
    if (!strcmp(a->name, "computer") && !a->rc) {
        struct att *t = pend_add("This computer");
        if (t) {
            sb_put(&t->data, TEXT(a, 0), a->text[0].n);
            t->kind = A_TEXT;
            ksnprintf(t->about, sizeof t->about, "numbers, programs, log: %d KB", (t->data.n + 1023) / 1024);
        }
        return;
    }
    if (a->rc && a->rc != -ECANCELED) view_say(a->why[0] ? a->why : !strcmp(a->name, "screen") ? "The picture of the screen could not be taken." : "That did not work.");
}

static void ask(int type, struct kp_w *w, const char *what, int at)
{
    struct answer *a = ask_keeper(type, w, ended);
    if (!a) { view_say("One moment: there is much at work already."); return; }
    strlcpy(a->name, what, sizeof a->name);
    a->n = at;
    a->part = came;
    if (type == W_SCREEN) shot = 1;
}

void attach_ask(int button)
{
    struct kp_w w = { 0 };
    if (npend == MAXATT) { view_say("Four things at a time are the most. Send these first, or take one away."); return; }
    if (button == B_SCREEN && !shot) { kp_u(&w, 0); ask(W_SCREEN, &w, "screen", -1); }
    else if (button == B_FILE) ask(W_PICK, &w, "file", -1);
    else if (button == B_CLIP) ask(W_CLIP, &w, "clipboard", -1);
    else if (button == B_COMPUTER) {
        kp_u(&w, KF_COMPUTER);
        kp_t(&w, "", 0);
        kp_u(&w, 0);
        kp_u(&w, 0);
        ask(W_FACT, &w, "computer", -1);
    }
}

void attach_front(int i)
{
    struct kp_w w = { 0 };
    if (i >= npend || !pend[i].screen) return;
    kp_u(&w, pend[i].screen == 1 ? 2 : 1);
    ask(W_SCREEN, &w, "front", i);
}

const char *attach_front_title(void) { return front_title[0] ? front_title : 0; }

static void nothing(struct answer *a) { (void)a; }
void attach_forget(void)                                     /* the picture was sent or taken away: the keeper throws its copy away too */
{
    if (front_title[0]) ask_keeper(W_FORGET, 0, nothing);
    front_title[0] = 0;
}

void attach_vars(varfn v) { SV(front_title); SV(shot); }                 /* what is each session's own (bld_sess.c) */
