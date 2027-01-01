/* bld_ask.c -- everything the owner has to click for (builder.h): a new app, the Start menu, the internet, and the administrative actions.
 * The card with Yes and No is not here and cannot be: the keeper draws it in a window of its own and takes the click.  Here is only the
 * question, and what the talk says about it.  One card at a time: a new one takes the place of the one before. */
#include "builder.h"

static struct answer *card;                                  /* the one that waits, or runs */
static int kind;                                             /* KC_ADD ..; ACTION, NEWAPP, OTHER (bld_changes.c) */
enum { ACTION = 100, NEWAPP, OTHER };

int  card_on(void) { return card && card->card == 1; }
int  card_always(void) { return card_on() && (card->card_flags & KCF_ALWAYS); }
const char *card_title(void) { return card ? card->title : ""; }
int  card_runs(char *out, int cap)
{
    if (!card || card->card != 2) return 0;
    strlcpy(out, card->title, (size_t)cap);
    return 1;
}

void card_gone(struct answer *a) { if (a == card) { card = 0; view_dirty = 1; } }

static void is_card(struct answer *a, int k, const char *name, int model)
{
    card_drop();
    card = a;
    kind = k;
    a->tool = model;
    strlcpy(a->name, name, sizeof a->name);
}

void ask_change(struct answer *a, const char *title) { is_card(a, OTHER, title, a->tool); }

/* K_CARD: it waits for the click now, or the owner said yes and it runs.  An action's line in the talk says so, on the disk too: an update or
 * a restart may follow */
void card_moved(struct answer *a)
{
    struct msg *m = a->tool ? talk_tool() : 0;
    klog(KLOG_INFO, "dv-builder: the card \"%s\" %s", a->title, a->card == 1 ? "waits for the click" : FULL ? "goes on without a click" : "is agreed to");
    view_dirty = 1;
    if (!m || a != card || kind != ACTION) return;
    if (a->card == 2) m->t0 = clock_ms();                    /* the time it takes counts from the yes */
    set_text(m, "%s: %s", a->card != 2 ? "Asks" : FULL ? "At work" : a->card_flags & KCF_AGAIN ? "Allowed (Always)" : "You said yes", a->title);
    talk_save(0);
}

const char *card_ended(const struct answer *a)
{
    return !a->rc ? 0 : a->rc == -EACCES ? "You said no" : a->rc == -ETIMEDOUT ? "No answer, not done" : a->rc == -ECANCELED ? "Not done" : "Did not work";
}

void card_drop(void)                                         /* Stop, New chat, another project: what waits is not done, what runs is stopped */
{
    struct answer *a = card;
    if (!a) return;
    struct msg *m = a->tool ? talk_tool() : 0;
    const char *w = a->card == 2 ? "Stopped" : "Not done", *t = a->title[0] ? a->title : a->name;
    if (m) set_text(m, "%s: %s", w, t);
    else if (kind != NEWAPP) line_add(0, "%s: %s", w, t);
    card = 0;
    if (kind == OTHER) os_other(0, 0);
    drop_answer(a);
}

/* ------------------------------------------------------------ DeviBuilder's own cards */
/* the line in the talk, and what the model reads when it asked */
static void over(struct answer *a, const char *done, const char *yes, const char *no)
{
    const char *w = card_ended(a);
    struct msg *m = a->tool ? talk_tool() : 0;
    char line[400];
    if (w) ksnprintf(line, sizeof line, "%s: %s \"%s\"", w, a->title[0] ? a->title : "a card", a->name);
    else strlcpy(line, done, sizeof line);
    if (!m) {
        if (w && a->rc != -EACCES && a->rc != -ETIMEDOUT && a->why[0]) view_say(a->why);
        line_add(0, "%s", line);
        talk_save(0);
        return;
    }
    set_text(m, "%s", line);
    if (!w && !FULL) sb_put(&m->lk->res, "The owner agreed. ", -1);
    sb_put(&m->lk->res, !w ? yes : a->rc == -EACCES ? no : a->rc == -ETIMEDOUT ? "Not done: the owner did not answer. Do not ask again unless the owner says so." : a->why[0] ? a->why : "It did not work.", -1);
    if (w) m->lk->vain = 1;
    talk_tool_done();
}

static const char said_no[] = "The owner said no. Do not ask for this again; go on without it or ask what they want.";

static void new_ended(struct answer *a)
{
    char done[200], id[40];
    if (!a->rc && proj_id(TEXT(a, 0), id)) { if (a->tool) proj_open(id, 1); else proj_pick(id); }     /* the model's: this session goes on there; the owner's: a clean one */
    if (!a->tool) {                                          /* the owner typed the name into the keeper's window: its talk is open now, that says enough */
        if (a->rc && a->rc != -EACCES && a->rc != -ECANCELED) view_say(a->why[0] ? a->why : "The project was not made.");
        return;
    }
    ksnprintf(done, sizeof done, "New app: \"%s\"", a->name);
    over(a, done, "The project is made and open. It has app.conf and an example to replace: write the whole main file now.", said_no);
}

int ask_new(struct msg *m, const char *name, int python)
{
    struct kp_w w = { 0 };
    kp_t(&w, name, -1);
    kp_u(&w, (uint32_t)python);
    set_text(m, "A new app: \"%.60s\"", name);
    struct answer *a = ask_tool(W_NEW, &w, new_ended);
    if (!a) return tool_no(m, "The new app was not made", "The keeper takes no more questions now: try again in a moment.");
    is_card(a, NEWAPP, name, 1);
    return 1;
}

/* ------------------------------------------------------------ a folder of the owner's as a project (W_FOLDER; the keeper's kp_folders.c, bld_proj.c) */
static void folder_ended(struct answer *a)
{
    char id[40], c[40], done[200];
    strlcpy(id, TEXT(a, 0), sizeof id);
    int ok = !a->rc && proj_id(id, c) && !strcmp(c, id);
    if (!a->tool) {                                          /* the owner chose it in the keeper's window: a clean session in it */
        if (ok) { proj_known(id); proj_pick(id); proj_refresh(0); }
        else if (a->rc && a->rc != -ECANCELED && a->rc != -EACCES) view_say(a->why[0] ? a->why : "The folder could not be opened.");
        return;
    }
    if (ok) proj_open(id, 1);                                /* the model asked: this session goes on in it, with its talk */
    ksnprintf(done, sizeof done, "Opened the folder \"%.80s\" as this session's project", a->name);
    over(a, done, "The folder is this session's project now. list_folder with . shows what is in it; read_source, edit_source, write_source and search_source "
                  "take names from the folder on, like src/main.c; compile and run_command run in it.",
         "The owner said no: the folder stays shut. Do not ask for it again; ask the owner what they want.");
}

void proj_open_folder(void)                                  /* "Open folder...": the owner chooses it in the keeper's window */
{
    struct kp_w w = { 0 };
    kp_u(&w, KD_PICK);
    kp_t(&w, "", 0);
    if (!ask_keeper(W_FOLDER, &w, folder_ended)) view_say("The keeper takes no more questions now: try again in a moment.");
}

int tool_open_folder(struct msg *m)                          /* the model's, for a folder the owner named: the keeper asks on its card */
{
    struct sb p = { 0 };
    struct kp_w w = { 0 };
    arg_text(m->lk, "path", &p);
    if (!p.n) { sb_free(&p); return tool_no(m, "No folder was named", "Give the folder's path, like ~/Documents/myproject."); }
    kp_u(&w, KD_PATH);
    kp_t(&w, p.p, p.n);
    set_text(m, "Open the folder \"%.80s\" as the project", p.p);
    struct answer *a = ask_tool(W_FOLDER, &w, folder_ended);
    if (a) is_card(a, OTHER, p.p, 1);
    sb_free(&p);
    return a ? 1 : tool_no(m, "The folder was not opened", "The keeper takes no more questions now: try again in a moment.");
}

void new_owner(void)
{
    struct kp_w w = { 0 };
    if (talk_busy) { view_say("The model is still answering here. Wait for it, or press Stop."); return; }
    kp_t(&w, "", 0);
    kp_u(&w, 0);
    struct answer *a = ask_keeper(W_NEW, &w, new_ended);
    if (a) is_card(a, NEWAPP, "", 0);
}

static void card_over(struct answer *a)
{
    char done[200];
    int k = (int)(a->n & 0xff);
    if (k == KC_OUT) {
        int back = (a->n & 0x100) != 0;                      /* it was out: the card was "Put the fence back" */
        ksnprintf(done, sizeof done, back ? "\"%s\" runs behind the fence again, from its next start on" : "\"%s\" runs outside the fence, from its next start on", a->name);
        if (!a->rc) proj_refresh(0);
        over(a, done, back ? "The owner put the fence back: from its next start the app has its window, sound and its own folder only." :
             "The owner let the app run outside the fence: from its next start (start_app, and from Start) it can do whatever the owner's account can. "
             "Its build and look_at_app still run behind the fence, so a look shows the fence's refusals: they do not hold when it is started.",
             "The owner said not now: the app stays behind the fence. Do not ask for it again; make it work with what the fence allows, or say in a sentence "
             "what it cannot do there.");
        return;
    }
    ksnprintf(done, sizeof done, k == KC_ADD ? "\"%s\" is in the Start menu now" : k == KC_REMOVE ? "\"%s\" is out of the Start menu" :
              "\"%s\" may use the internet, from its next start on", a->name);
    if (!a->rc) proj_refresh(0);
    over(a, done, k == KC_NET ? "The app may use the internet from its next look and its next start on." :
         "It is done.",
         k != KC_NET ? said_no : "The owner said no: the app gets nothing from the internet. Do not ask for it again in this answer, and do not build something else in its place. "
         "Say in a sentence or two what the app can do without it, and ask whether they want that.");
}

int ask_card(int kc, const char *id, const char *name, int model)
{
    struct kp_w w = { 0 };
    kp_u(&w, (uint32_t)kc);
    kp_t(&w, id, -1);
    struct answer *a = model ? ask_tool(W_CARD, &w, card_over) : ask_keeper(W_CARD, &w, card_over);
    if (!a) return 0;
    a->n = kc;
    is_card(a, kc, name, model);
    return 1;
}

/* "Run NAME outside the fence?": the keeper's card, the click there is the only yes (keeper.h, KC_OUT); why: the model's reason, under "DeviBuilder says" */
int ask_out(const char *id, const char *name, int model, const char *why)
{
    struct kp_w w = { 0 };
    const struct proj *p = proj_find(id);
    kp_u(&w, KC_OUT);
    kp_t(&w, id, -1);
    kp_t(&w, why ? why : "", -1);
    struct answer *a = model ? ask_tool(W_CARD, &w, card_over) : ask_keeper(W_CARD, &w, card_over);
    if (!a) return 0;
    a->n = KC_OUT | (p && p->out ? 0x100 : 0);
    is_card(a, KC_OUT, name, model);
    return 1;
}

/* ------------------------------------------------------------ the administrative actions (apps/actions, in the keeper) */
/* W_ACT gives three texts: the line for the talk, what the model reads, what the program wrote.  Refused: one, why */
static void act_refused(struct msg *m, const char *why)
{
    int n = (int)strlen(why);
    if (!strncmp(why, "There is no", 11) && n < 110) set_text(m, "%.*s", n - (n && why[n - 1] == '.'), why);        /* "There is nothing to clean up." */
    else if (!n || strstr(why, "Nothing was done.")) set_text(m, "Asked for something in a way DeviBuilder can't read");
    else {                                                   /* the first sentence says what and why */
        const char *dot = strstr(why, ". ");
        int l = KMIN(dot ? (int)(dot - why) : n - (why[n - 1] == '.'), 240);
        while (l > 0 && ((uint8_t)why[l] & 0xC0) == 0x80) l--;
        set_text(m, "Not done: %.*s", l, why);
    }
    show(m->lk, "Why not", why, n);
    call_no(m->lk, n ? why : "Refused.");
}

static void act_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!m) return;
    if (win_chat) chat_action_ended(a->rc, a->card);
    if (!a->card && a->rc) act_refused(m, a->ntext ? TEXT(a, 0) : a->why);
    else {
        if (a->text[0].n) {                                  /* "Ran: COMMAND": what looks like a password in it as dots, as on the step */
            struct sb t = { 0 };
            steps_mask(&t, TEXT(a, 0), KMIN(a->text[0].n, 390));
            set_text(m, "%s", t.p ? t.p : "");
            sb_free(&t);
        }
        sb_put(&m->lk->res, a->ntext > 1 ? TEXT(a, 1) : a->why, -1);
        if (a->text[2].n) show(m->lk, a->rc ? "What it wrote before it ended" : "What it wrote", TEXT(a, 2), a->text[2].n);
    }
    talk_tool_done();
}

int ask_action(struct msg *m)
{
    struct kp_w w = { 0 };
    kp_t(&w, m->lk->name, -1);
    kp_t(&w, m->lk->args.p, m->lk->args.n);
    set_text(m, "Asks for %.60s", m->lk->name);
    struct answer *a = ask_tool(W_ACT, &w, act_ended);
    if (!a) return tool_no(m, "Not done", "The keeper takes no more questions now: try again in a moment.");
    a->line = steps_said;                                    /* the command from the checked card, its output while it runs, its exit */
    is_card(a, ACTION, m->lk->name, 1);
    return 1;
}

void ask_vars(varfn v) { SV(card); SV(kind); }                 /* what is each session's own (bld_sess.c) */
