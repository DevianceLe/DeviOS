/* bld_todo.c -- the model's to-do list (builder.h): the tool todo_write gives the whole list each time, the sidebar shows it, the state keeps it
 * (todo=S:TEXT, S 0 to do, 1 at work, 2 done; older versions skip those lines).  It is the window's own: no keeper, nothing outside changes, so
 * PLAN may call it too. */
#include "builder.h"

struct todo todos[TODO_MAX];
int ntodo;

void todo_clear(void) { ntodo = 0; view_dirty = 1; }

int tool_todo(struct msg *m)
{
    const char *a = m->lk->args.p, *e = a + m->lk->args.n, *l = js_get(a, e, "todos"), *t;
    struct sb s = { 0 }, st = { 0 }, show_ = { 0 };
    int n = 0, done = 0, at = 0;
    if (!l || *l != '[') return tool_no(m, "The to-do list was not changed", "\"todos\" is a list of {\"content\": ..., \"status\": \"pending\" | \"in_progress\" | \"completed\"}.");
    for (int i = 0; (t = js_at(l, e, i)) && n < TODO_MAX; i++) {
        s.n = st.n = 0;
        js_str(js_get(t, e, "content"), e, &s);
        js_str(js_get(t, e, "status"), e, &st);
        if (!s.n) continue;
        struct todo *d = &todos[n++];
        int k = 0;
        for (int j = 0; j < s.n && k < (int)sizeof d->text - 1; j++) d->text[k++] = s.p[j] == '\n' || s.p[j] == '\t' ? ' ' : s.p[j];
        d->text[k] = 0;
        d->st = st.n && !strcmp(st.p, "completed") ? 2 : st.n && !strcmp(st.p, "in_progress") ? 1 : 0;
        done += d->st == 2;
        at += d->st == 1;
        sb_fmt(&show_, "%s %s\n", d->st == 2 ? "[x]" : d->st == 1 ? "[*]" : "[ ]", d->text);
    }
    ntodo = n;
    if (n) set_text(m, "To-do list: %d of %d done", done, n);
    else set_text(m, "To-do list cleared");
    show(m->lk, "To-do list", show_.p ? show_.p : "", show_.n);
    sb_fmt(&m->lk->res, "Saved: %d items, %d done%s. The owner sees the list at the side.", n, done, at > 1 ? "; keep only one in_progress at a time" : "");
    sb_free(&s); sb_free(&st); sb_free(&show_);
    talk_save(0);
    return 0;
}

void todo_save(struct sb *o)
{
    for (int i = 0; i < ntodo; i++) sb_fmt(o, "todo=%d:%s\n", todos[i].st, todos[i].text);
}

int todo_load(const char *l, int n)
{
    if (!l) { ntodo = 0; return 1; }                         /* a state begins */
    if (n < 7 || strncmp(l, "todo=", 5) || l[6] != ':' || ntodo == TODO_MAX) return 0;
    struct todo *d = &todos[ntodo++];
    d->st = KCLAMP(l[5] - '0', 0, 2);
    strlcpy(d->text, l + 7, KMIN((size_t)(n - 7) + 1, sizeof d->text));
    return 1;
}

void todo_vars(varfn v) { SV(todos); SV(ntodo); }                 /* what is each session's own (bld_sess.c) */
