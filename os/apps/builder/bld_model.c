/* bld_model.c -- the language model, through the keeper (builder.h).  The window has no network: the talk (apps/chat/chat_talk.c) calls
 * net_start() as it does in Chat, and here that becomes one question W_MODEL.  The keeper knows where the model is; host and port count for nothing. */
#include "builder.h"

static struct answer *req;                                   /* one request at a time in each session (bld_sess.c); the keeper lets a few go at once */
static void (*on_data)(const char *p, int n);
static void (*on_done)(int err, int http);
static char why[500];                                        /* the keeper's sentence about the last failure */
static int queued = -1;                                      /* the keeper's K_LINE "queued N": so many wait before it; -1 it is asked (or nothing waits) */

int model_queued(void) { return req && queued >= 0; }
void model_vars(varfn v) { SV(req); SV(on_data); SV(on_done); SV(why); SV(queued); }

static void turn(struct answer *a, const char *l)            /* "queued N", "asking" */
{
    (void)a;
    queued = !strncmp(l, "queued ", 7) ? (int)kstrtol(l + 7, 0, 10) : -1;
    view_dirty = 1;
}

static void data_came(struct answer *a, struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    uint32_t n;
    (void)a;
    if (m->type != K_DATA) return;
    const char *p = kp_gt(&r, 4 * KP_MB, &n);
    if (!r.bad) on_data(p, (int)n);                          /* may end in net_stop(): a is gone then */
}

static void ended(struct answer *a)
{
    void (*done)(int, int) = on_done;
    int err = a->rc < 0 ? NE_LOST : a->rc, http = (int)a->more;       /* NE_*; below 0 the keeper could not even begin */
    strlcpy(why, a->why, sizeof why);
    done(err, http);
}

int net_start(const char *host, int port, const char *path, struct sb *body, void (*data)(const char *p, int n), void (*done)(int err, int http))
{
    struct kp_w w = { 0 };
    int kind = !strcmp(path, "/props") ? KM_PROPS : !strcmp(path, "/v1/models") ? KM_MODELS : KM_CHAT, bad = body && body->bad;
    (void)host; (void)port;
    net_stop();
    why[0] = 0;
    if (!bad) {
        kp_u(&w, (uint32_t)kind);
        kp_t(&w, body && body->p ? body->p : "", body ? body->n : 0);
    }
    if (body) sb_free(body);
    if (bad) return NE_MEM;
    if (!(req = ask_keeper(W_MODEL, &w, ended))) return NE_MEM;
    req->part = data_came;
    req->line = turn;
    req->mine = &req;
    queued = -1;
    on_data = data;
    on_done = done;
    return 0;
}

void net_stop(void)
{
    if (req) drop_answer(req);
}

int  net_fd(short *events) { (void)events; return -1; }      /* the keeper's pipe is watched in bld_link.c */
void net_run(void) { }

/* the one picked in the talk, else the one the settings name (/etc/devios/chat.conf), else the one the server runs: a new install has no settings
 * and the keeper's address (MAIN's model router) is right, so "No model named" only stands there until the server has answered */
const char *model_name(void) { return talk_model[0] ? talk_model : win_model[0] ? win_model : talk_found(); }

const char *model_why(int err)                               /* what the owner reads about it; 0: the talk has words of its own */
{
    if (err != NE_HOST && err != NE_NOPC && err != NE_REFUSED && err != NE_NONET) return 0;
    if (why[0]) return why;
    return err == NE_HOST ? "The address of your PC in the settings is not usable." : err == NE_REFUSED ? "Your PC is there, but the language model is not running on it. Start it there, then try again." :
           err == NE_NOPC ? "Your PC can't be reached. Is it switched on, and on the same network as this computer?" : 0;
}
