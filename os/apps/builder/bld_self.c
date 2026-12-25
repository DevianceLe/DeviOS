/* bld_self.c -- DeviBuilder's window looked at off screen: `appkit devios look` starts it without a keeper, to see what a change of DeviBuilder
 * looks like.  Here is a small one that lives in the same program: it says hello, has two projects, and answers what the model is asked with
 * one sentence.  Everything else is "not in a look".  Only with APPKIT_LOOK in the environment, which the keeper never gives (keeper.h). */
#include "builder.h"

static struct kp S;

int self_look(int *rfd, int *wfd)                            /* 1: it is a look, and these are the pipes */
{
    int a[2], b[2];
    struct kp_w w = { 0 };
    if (!dv_getenv("APPKIT_LOOK") || dv_pipe2(a, DV_O_CLOEXEC) || dv_pipe2(b, DV_O_CLOEXEC)) return 0;
    *rfd = a[0];
    *wfd = b[1];
    kp_open(&S, b[0], a[1], 1);
    kp_u(&w, KP_CONTRACT); kp_u(&w, KP_OLDEST); kp_u(&w, 0); kp_u(&w, 0);
    kp_t(&w, "DeviOS", -1); kp_t(&w, "a look", -1); kp_t(&w, "", 0);
    kp_send(&S, K_HELLO, 0, &w);
    return 1;
}

static void data(uint32_t id, const char *json) { struct kp_w w = { 0 }; kp_t(&w, json, -1); kp_send(&S, K_DATA, id, &w); }

void self_run(void)
{
    static const struct { const char *id, *name; uint32_t build, start; } p[] = { { "egg-timer", "Egg Timer", 3, 1 }, { DEVIOS, "DeviOS", 1, 0 } };
    struct kp_msg *m;
    if (!S.wfd) return;
    kp_run(&S);
    while ((m = kp_next(&S))) {
        struct kp_w w = { 0 };
        int rc = -ENOSYS, more = 0;
        if (m->type == W_PROJECTS) {
            kp_u(&w, 2);
            for (int i = 0; i < 2; i++) { kp_t(&w, p[i].id, -1); kp_t(&w, p[i].name, -1); kp_u(&w, 0); kp_u(&w, p[i].build); kp_u(&w, p[i].start); kp_u(&w, 0); }
            kp_send(&S, K_PROJECTS, m->id, &w);
            rc = 0;
        } else if (m->type == W_OPEN) {
            kp_t(&w, "file main.c 1200\nbuild 3\n", -1);
            kp_send(&S, K_TEXT, m->id, &w);
            rc = 0;
        } else if (m->type == W_CHANGES) {
            kp_u(&w, 1); kp_u(&w, 1);
            kp_u(&w, 1); kp_t(&w, "Taller taskbar", -1); kp_u(&w, OWN_KEPT); kp_u(&w, 2); kp_u(&w, 0); kp_u(&w, 1);
            kp_send(&S, K_CHANGES, m->id, &w);
            rc = 0;
        } else if (m->type == W_MODEL) {
            struct kp_r r = kp_fields(m);
            if (kp_gu(&r) == KM_CHAT) {
                data(m->id, "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"This is an answer in a **look**: the model is not asked here.\"},\"finish_reason\":null}]}");
                data(m->id, "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}");
            } else data(m->id, "{}");
            rc = 0;
            more = 200;
        }
        if (m->id) kp_end(&S, m->id, rc, (uint32_t)more, rc ? "Not in a look." : "");
        kp_free(m);
    }
    kp_run(&S);
}
