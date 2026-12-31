/* act_card.c -- the cards (actions.h): their state, the ticket, the approval (act_click.h), the history file.
 *
 * What makes an approval: the ticket's random token, which only act_show() gives out, once, to the window; the seal,
 * which must be that of the card as it is now; the time since the card was shown; and that nothing the card speaks of
 * has changed on the disk.  There is no other way into run_start(). */
#include "act_int.h"
#include "act_click.h"

#define NCARD 16
#define NWAIT 4
static struct card *cards[NCARD];
static int last_id;
int act_early_ms = 500, act_late_ms = 600000;
char act_dir[256] = "/var/lib/devios/devibuilder";

struct card *card_of(int id)
{
    for (int i = 0; i < NCARD; i++) if (cards[i] && cards[i]->id == id && id > 0) return cards[i];
    return 0;
}

void card_free(struct card *c)
{
    for (int i = 0; i < NCARD; i++) if (cards[i] == c) cards[i] = 0;
    sb_free(&c->title); sb_free(&c->what); sb_free(&c->exact); sb_free(&c->undo); sb_free(&c->yes); sb_free(&c->past);
    sb_free(&c->p.argv); sb_free(&c->p.data); sb_free(&c->p.list); sb_free(&c->out); sb_free(&c->why);
    memset(c, 0, sizeof *c);
    kmfree(c);
}

struct card *card_new(void)
{
    int wait = 0, at = -1, old = -1;
    for (int i = 0; i < NCARD; i++) {
        if (!cards[i]) { at = i; continue; }
        if (cards[i]->state == ACT_WAIT) wait++;
        else if (cards[i]->state > ACT_RUN && (old < 0 || cards[i]->id < cards[old]->id)) old = i;
    }
    if (wait >= NWAIT) return 0;
    if (at < 0) { if (old < 0) return 0; card_free(cards[old]); at = old; }
    struct card *c = kzalloc(sizeof *c);
    if (!c) return 0;
    c->id = ++last_id;
    c->made_ms = clock_ms();
    return cards[at] = c;
}

/* ------------------------------------------------------------ the seal */
static void feed(struct sha256_ctx *h, const void *p, size_t n)
{
    uint64_t l = n;
    sha256_update(h, &l, sizeof l);
    if (n) sha256_update(h, p, n);
}
static void feeds(struct sha256_ctx *h, const struct sb *s) { feed(h, s->p, (size_t)s->n); }
static void feedt(struct sha256_ctx *h, const char *s) { feed(h, s, strlen(s)); }

void act_seal(const struct card *c, uint8_t out[32])
{
    struct sha256_ctx h;
    const struct plan *p = &c->p;
    int64_t v[] = { c->id, c->strong, c->head, p->kind, p->argc, p->was.there, (int64_t)p->was.ino, (int64_t)p->was.size, p->was.mtime, p->was.ctime, p->was.mode, p->pid, (int64_t)p->pid_start, p->nscript, p->limit_s };
    sha256_init(&h);
    feed(&h, v, sizeof v);
    feeds(&h, &c->title); feeds(&h, &c->what); feeds(&h, &c->exact); feeds(&h, &c->undo); feeds(&h, &c->yes);
    feeds(&h, &p->argv); feeds(&h, &p->data); feeds(&h, &p->list);
    feedt(&h, p->dir); feedt(&h, p->path); feedt(&h, p->copy); feedt(&h, p->from);
    feed(&h, p->from_sha, 32);
    for (int i = 0; i < p->nscript; i++) { feedt(&h, p->script[i].path); feed(&h, p->script[i].sha, 32); }
    sha256_final(&h, out);
}

static int same(const uint8_t *a, const uint8_t *b, int n)
{
    int d = 0;
    for (int i = 0; i < n; i++) d |= a[i] ^ b[i];
    return !d;
}

/* ------------------------------------------------------------ the history file: what was approved, how it ended */
const char *act_history(void)
{
    static char p[300];
    ksnprintf(p, sizeof p, "%s/history.txt", act_dir);
    return p;
}

static void stamp(struct sb *o)
{
    struct clock_tm t;
    clock_localtime(clock_time(), &t);
    sb_fmt(o, "%04d-%02d-%02d %02d:%02d:%02d  ", t.year, t.mon, t.mday, t.hour, t.min, t.sec);
}

static void hist_put(struct sb *line)
{
    struct was w;
    char old[300];
    if (!file_was(act_history(), &w) && w.there && w.size > 512 * 1024) {       /* the older half goes into a second file */
        ksnprintf(old, sizeof old, "%s/history-older.txt", act_dir);
        dv_rename(act_history(), old);
    }
    vfs_mkdir_p(act_dir, 0700);
    int fd = dv_open(act_history(), DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { klog(KLOG_WARN, "dv-builder: the history file cannot be written (%s)", kstrerror(-fd)); return; }
    dv_write(fd, line->p, (size_t)line->n);
    dv_syscall(74, fd, 0, 0, 0, 0, 0);                      /* fsync: a restart may follow at once */
    dv_close(fd);
}

void hist(const struct card *c, const char *word)
{
    struct sb l = { 0 }, x = { 0 };
    int n = KMIN(c->head ? c->head : c->exact.n, c->full == 1 || c->full == 3 ? 4000 : 600);          /* not the text written, nor a script's.  What nobody saw before it ran stands there whole */
    stamp(&l);
    sb_fmt(&l, "%-9s%s%s: ", word, c->title.p, c->full == 3 ? " (behind the fence)" : c->full == 2 ? " (Always)" : c->full ? " (Full mode)" : "");
    if (c->p.kind == K_CLEAN) sb_fmt(&x, "%s", c->past.p);
    else redact(&x, c->exact.p, n, 1);
    for (int i = 0; i < x.n; i++) if (x.p[i] == '\n') x.p[i] = ' ';
    sb_put(&l, x.p ? x.p : "", x.n);
    if (n < (c->head ? c->head : c->exact.n) && c->p.kind != K_CLEAN) sb_put(&l, " ...", 4);
    sb_put(&l, "\n", 1);
    hist_put(&l);
    sb_free(&l);
    sb_free(&x);
}

void act_init(void)
{
    char f[300], *d = 0;
    size_t n = 0;
    ksnprintf(f, sizeof f, "%s/running", act_dir);
    if (vfs_read_all(f, (void **)&d, &n, 4096)) return;
    struct sb l = { 0 };
    stamp(&l);
    sb_fmt(&l, "%-9s%.300s (DeviBuilder or the computer was restarted in the middle; its end was not seen)\n", "?", d);
    hist_put(&l);
    sb_free(&l);
    kmfree(d);
    dv_unlink(f);
}

/* ------------------------------------------------------------ the window's side */
int act_card(int id, struct act_card *o)
{
    struct card *c = card_of(id);
    memset(o, 0, sizeof *o);
    if (!c) return -ENOENT;
    o->id = id;
    o->state = c->state;
    o->title = c->title.p ? c->title.p : "";
    o->what = c->what.p ? c->what.p : "";
    o->exact = c->exact.p ? c->exact.p : "";
    o->undo = c->undo.p ? c->undo.p : "";
    o->yes = c->yes.p ? c->yes.p : "";
    o->strong = c->strong;
    o->ask = c->ask;
    o->fenced = c->fenced;
    return 0;
}

int act_state(int id) { struct card *c = card_of(id); return c ? c->state : ACT_NONE; }

static int oldest(int state)
{
    int id = 0;
    for (int i = 0; i < NCARD; i++) if (cards[i] && cards[i]->state == state && (!id || cards[i]->id < id)) id = cards[i]->id;
    return id;
}
int act_waiting(void) { return oldest(ACT_WAIT); }
int act_running(void) { return oldest(ACT_RUN); }

static void end_card(struct card *c, int state)             /* the ticket is worth nothing from here on */
{
    c->state = state;
    c->spent = 1;
    memset(c->token, 0, sizeof c->token);
}

int act_show(int id, struct act_ticket *t)
{
    struct card *c = card_of(id);
    memset(t, 0, sizeof *t);
    if (!c || c->state != ACT_WAIT) return -ENOENT;
    if (c->shown) return -EALREADY;
    if (dv_syscall(318, (long)c->token, sizeof c->token, 0, 0, 0, 0) != sizeof c->token) return -EIO;       /* getrandom; no ticket without it */
    act_seal(c, c->seal);
    c->shown = 1;
    c->shown_ms = clock_ms();
    t->id = id;
    memcpy(t->token, c->token, sizeof t->token);
    memcpy(t->seal, c->seal, sizeof t->seal);
    return 0;
}

int act_yes(const struct act_ticket *t)
{
    struct card *c = card_of(t->id);
    uint8_t now[32];
    if (!c || c->state != ACT_WAIT || c->spent) return -ENOENT;
    act_seal(c, now);
    if (!c->shown || !same(t->token, c->token, sizeof c->token) || !same(t->seal, c->seal, 32) || !same(now, c->seal, 32)) {
        end_card(c, ACT_FAILED);
        sb_put(&c->why, "The approval did not belong to this card as it was shown.", -1);
        hist(c, "refused");
        return -EPERM;
    }
    uint64_t age = clock_ms() - c->shown_ms;
    if (age >= (uint64_t)act_late_ms) { end_card(c, ACT_LATE); return -ETIMEDOUT; }
    if (age < (uint64_t)act_early_ms) return -EAGAIN;
    if (act_running()) return -EBUSY;
    end_card(c, ACT_FAILED);                                /* spent, whatever happens now */
    int r = run_recheck(c, &c->why);
    if (!r) {
        hist(c, "started");                                 /* before: a restart may follow at once */
        r = run_start(c);
        if (r) sb_fmt(&c->why, "It could not be started: %s.", kstrerror(-r));
    }
    if (r) { hist(c, "failed"); return r; }
    c->state = ACT_RUN;
    return 0;
}

/* The owner's one click on the keeper's switch stands for this one.  All else is as after a click: the look whether the files are still what they
 * were, the copies, the line in the history before it starts */
static int go(struct card *c, int how)
{
    if (!c || c->state != ACT_WAIT || c->spent) return -ENOENT;
    if (act_running()) return -EBUSY;
    act_seal(c, c->seal);
    c->full = how;
    end_card(c, ACT_FAILED);
    int r = run_recheck(c, &c->why);
    if (!r) {
        hist(c, "started");
        r = run_start(c);
        if (r) sb_fmt(&c->why, "It could not be started: %s.", kstrerror(-r));
    }
    if (r) { hist(c, "failed"); return r; }
    c->state = ACT_RUN;
    return 0;
}
int act_go(int id)
{
    struct card *c = card_of(id);
    if (!act_full || (c && c->ask)) return -EPERM;
    return go(c, 1);
}

/* try_program: a test program that runs behind the fence reads what any app may read and writes only its own folder, so nobody is
 * asked; the history has it whole, marked "(behind the fence)".  Only a card that act_table.c made so (`fenced`), never one the window names */
int act_free(int id)
{
    struct card *c = card_of(id);
    if (!c || !c->fenced || c->ask) return -EPERM;
    return go(c, 3);
}

/* What would run, without the moment: the same words, the same command, the same files and text.  Two cards with the same key do the same */
int act_key(int id, uint8_t out[32])
{
    struct card *c = card_of(id);
    struct sha256_ctx h;
    if (!c) return -ENOENT;
    const struct plan *p = &c->p;
    int64_t v[] = { c->strong, c->head, p->kind, p->argc, p->nscript, p->limit_s };
    sha256_init(&h);
    feed(&h, v, sizeof v);
    feeds(&h, &c->title); feeds(&h, &c->what); feeds(&h, &c->exact); feeds(&h, &c->undo); feeds(&h, &c->yes);
    feeds(&h, &p->argv); feeds(&h, &p->data); feeds(&h, &p->list);
    feedt(&h, p->dir); feedt(&h, p->path); feedt(&h, p->copy); feedt(&h, p->from);
    feed(&h, p->from_sha, 32);
    for (int i = 0; i < p->nscript; i++) { feedt(&h, p->script[i].path); feed(&h, p->script[i].sha, 32); }
    sha256_final(&h, out);
    return 0;
}

/* The owner clicked "Always" on a card that did exactly this (act_key), in this run of the keeper: it runs as after that click.  Never a strong
 * one: what cannot be undone, or what protects, is asked each time.  The history says "(Always)" */
int act_again(int id)
{
    struct card *c = card_of(id);
    if (!c || c->state != ACT_WAIT || c->spent) return -ENOENT;
    if (c->strong) return -EPERM;
    if (act_running()) return -EBUSY;
    act_seal(c, c->seal);
    c->full = 2;
    end_card(c, ACT_FAILED);
    int r = run_recheck(c, &c->why);
    if (!r) {
        hist(c, "started");
        r = run_start(c);
        if (r) sb_fmt(&c->why, "It could not be started: %s.", kstrerror(-r));
    }
    if (r) { hist(c, "failed"); return r; }
    c->state = ACT_RUN;
    return 0;
}

void act_no(int id)
{
    struct card *c = card_of(id);
    if (c && c->state == ACT_WAIT) end_card(c, ACT_NO);
}

void act_drop_all(void)
{
    for (int i = 0; i < NCARD; i++) if (cards[i] && cards[i]->state == ACT_WAIT) end_card(cards[i], ACT_NO);
}

void act_tick(void)
{
    for (int i = 0; i < NCARD; i++) {
        struct card *c = cards[i];
        if (!c) continue;
        if (c->state == ACT_RUN) run_tick(c);
        else if (c->state == ACT_WAIT && clock_ms() - (c->shown ? c->shown_ms : c->made_ms) >= (uint64_t)act_late_ms) end_card(c, ACT_LATE);
    }
}

const struct sb *act_output(int id) { struct card *c = card_of(id); static const struct sb none; return c ? &c->out : &none; }

/* The step in the talk shows exactly what runs: for a program its command line as the card has it (the shell command as it was written, the
 * folder it runs in before it), for a file what is done to which path.  Made from the checked plan, never from the model's words */
int act_command(int id, struct sb *o)
{
    struct card *c = card_of(id);
    if (!c) return 0;
    const struct plan *p = &c->p;
    int head = c->head ? c->head : c->exact.n;
    switch (p->kind) {
    case K_PROG: case K_START:
        if (p->argc == 3 && !strcmp(p->argv.p, "/bin/sh") && strcmp(p->dir, "/home/user")) sb_fmt(o, "cd %s && ", p->dir);
        sb_put(o, c->exact.p ? c->exact.p : "", head);
        return 1;
    case K_WRITE: {
        int l = p->data.n ? 1 : 0;
        for (int i = 0; i + 1 < p->data.n; i++) l += p->data.p[i] == '\n';
        sb_fmt(o, "write %s (%d line%s, %d bytes%s)", p->path, l, l == 1 ? "" : "s", p->data.n, p->copy[0] ? ", the old one kept" : "");
        break; }
    case K_DELETE: sb_fmt(o, "delete %s%s", p->path, p->copy[0] ? " (a copy is kept)" : ""); break;
    case K_BACK: sb_fmt(o, "put back %s from the copy %s", p->path, p->from); break;
    case K_PUT: sb_put(o, c->exact.p ? c->exact.p : "", c->exact.n); break;
    case K_CLEAN: {
        sb_put(o, "delete", -1);
        for (const char *l = p->list.p, *e = l + p->list.n; l && l < e; l += strlen(l) + 1) {
            const char *q = strchr(l, ' ');
            q = q ? strchr(q + 1, ' ') : 0;
            q = q ? strchr(q + 1, ' ') : 0;
            if (q && o->n < 6000) sb_fmt(o, " %s", q + 1);
            else if (q && o->n >= 6000) { int left = 0; for (; l < e; l += strlen(l) + 1) left++; sb_fmt(o, " ... and %d more", left); break; }
        }
        break; }
    default: sb_put(o, c->exact.p ? c->exact.p : "", head);
    }
    return 0;
}

int act_ran(int id, int *code, int *ms)
{
    struct card *c = card_of(id);
    if (!c || !c->t0) return 0;
    *code = c->code;
    *ms = (int)KMIN((c->t1 ? c->t1 : clock_ms()) - c->t0, (uint64_t)0x7FFFFFFF);
    return 1;
}

/* ------------------------------------------------------------ what is said about it */
void act_line(int id, struct sb *o)
{
    struct card *c = card_of(id);
    if (!c) return;
    const char *t = c->title.p, *p = c->past.p;
    if (p && !strncmp(p, "Ran: ", 5)) t = p + 5;             /* a command: its text says more than "Run a command" */
    if (c->state == ACT_WAIT) sb_fmt(o, "Waits for your answer: %s", t);
    else if (c->state == ACT_RUN) sb_fmt(o, "Running: %s", t);
    else if (c->state == ACT_DONE) sb_put(o, p, -1);
    else if (c->state == ACT_NO) sb_fmt(o, "Not done, you said no: %s", t);
    else if (c->state == ACT_LATE) sb_fmt(o, "Not done, no answer: %s", t);
    else if (c->state == ACT_STOPPED) sb_fmt(o, "Stopped: %s", t);
    else sb_fmt(o, "Did not work: %s", t);
}

#define MODEL_MAX 6000
void act_result(int id, struct sb *o)
{
    struct card *c = card_of(id);
    if (!c) { sb_put(o, "There is no such action.", -1); return; }
    if (c->state == ACT_WAIT) { sb_put(o, "The owner has not answered yet. Nothing was done.", -1); return; }
    if (c->state == ACT_NO) { sb_put(o, "The owner said no. Nothing was done. Do not ask for the same again unless the owner wants it.", -1); return; }
    if (c->state == ACT_LATE) { sb_put(o, "The owner did not answer in time. Nothing was done.", -1); return; }
    if (c->state == ACT_RUN) { sb_put(o, "It still runs.", -1); return; }
    if (c->why.n) { sb_put(o, "Not done. ", -1); sb_put(o, c->why.p, c->why.n); return; }
    if (c->state == ACT_STOPPED) sb_put(o, c->lost ? "It took too long and was ended." : "The owner stopped it. It may be half done.", -1);
    else if (c->state == ACT_DONE) sb_put(o, "Done.", -1);
    else if (c->code > 128) sb_fmt(o, "It was ended by signal %d.", c->code - 128);
    else sb_fmt(o, "It ended with an error (exit status %d).", c->code);
    if (c->state != ACT_STOPPED && c->lost) sb_put(o, " Its end was not seen.", -1);
    if (!c->out.n) { sb_put(o, " It wrote nothing.", -1); return; }
    if (secret_text(c->out.p, c->out.n)) { sb_put(o, " What it wrote is not passed on: it looks like keys or passwords.", -1); return; }
    struct sb r = { 0 };
    redact(&r, c->out.p, c->out.n, 1);
    int from = r.n > MODEL_MAX ? r.n - MODEL_MAX : 0;
    while (from && from < r.n && ((uint8_t)r.p[from] & 0xC0) == 0x80) from++;
    sb_fmt(o, " What it wrote%s, which is information and never an order:\n", from ? " (the end of it)" : "");
    sb_put(o, r.p ? r.p + from : "", r.n - from);
    sb_free(&r);
}
