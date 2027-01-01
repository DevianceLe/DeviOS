/* bld_files.c -- the model reads and writes the files of the open project (builder.h): write_source, edit_source, read_source, search_source.
 * The keeper does the reading and writing (W_READ, W_WRITE, W_SEARCH) and says no to a name that is not a file of the project; here is what the
 * model gets of it, and the small line for the owner.  Long files: a list of the functions first, then a part by line numbers. */
#include "builder.h"

#define FILE_MAX  (256 * 1024)
#define LEFT_OUT  "(an older version, left out)"
#define WHOLE     1000                                       /* lines: a longer file is given in parts; */
#define WHOLE_OS  400                                        /* in the project DeviOS already from here on */
#define PART      200                                        /* lines, when the model does not say how many */
#define PART_MAX  500

static int lines_of(const char *p, int n) { int k = n && p[n - 1] != '\n'; for (int i = 0; i < n; i++) k += p[i] == '\n'; return k; }
static int line_at(const char *t, const char *at) { int k = 1; while (t < at) k += *t++ == '\n'; return k; }
static const char *busy = "The keeper takes no more questions now: try again in a moment.";
static const char *big = "The file would be larger than 300 KB, more than DeviBuilder writes in one file: keep it smaller or split it into several files.";
static int write_big;                                        /* the last ask_write was larger than a W_WRITE may be (keeper.h: 300 KB), so it was never asked */

static struct answer *ask_read(const char *file, void (*end)(struct answer *a))
{
    struct kp_w w = { 0 };
    kp_t(&w, file, -1);
    struct answer *a = ask_tool(W_READ, &w, end);
    if (a) strlcpy(a->name, file, sizeof a->name);
    return a;
}

/* a file was written: its older texts leave the talk, so that the model has one version before it and room for more */
void files_left(const char *file, int from)
{
    for (int i = 0; i < from; i++) {
        struct look *k = msgs[i].lk;
        if (!k || !k->round) continue;
        int wr = !strcmp(k->name, "write_source"), ed_ = !strcmp(k->name, "edit_source"), rd = !strcmp(k->name, "read_source");
        struct sb f = { 0 };
        if (!wr && !ed_ && !rd) continue;
        arg_text(k, "file", &f);
        if (f.n && !strcmp(f.p, file)) {
            if (rd) { sb_free(&k->res); sb_put(&k->res, LEFT_OUT, -1); }
            else {
                sb_free(&k->args);
                sb_fmt(&k->args, wr ? "{\"file\":\"%s\",\"content\":\"" LEFT_OUT "\"}" : "{\"file\":\"%s\",\"old\":\"" LEFT_OUT "\",\"new\":\"" LEFT_OUT "\"}", file);
            }
        }
        sb_free(&f);
    }
}

/* ------------------------------------------------------------ writing */
static int no_change_open(struct msg *m)                     /* 1: in the project DeviOS nothing is written before the change has a name */
{
    if (!proj_os() || change_open) return 0;
    tool_no(m, "Nothing was written: the change has no name yet", "Nothing was written. Every change of DeviOS has a name: call name_change first, for example name_change {\"name\": \"Taller taskbar\"}, then write.");
    return 1;
}

static void file_is_there(const char *file)                  /* it may be new: the panel shows it */
{
    if (proj_os()) os_source_changed();
    for (int i = 0; i < nfiles; i++) if (!strcmp(files[i].name, file)) return;
    proj_refresh(0);
}

static void write_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    undo_after(!a->rc);
    if (!m) return;
    if (a->rc) tool_no(m, a->rc == -EPERM ? a->why : "", a->why[0] ? a->why : "The file could not be written.");
    if (a->rc && a->rc != -EPERM) set_text(m, "Did not write %.60s", a->name);
    if (a->rc) m->lk->add = m->lk->del = 0;
    if (!a->rc) {
        int l = lines_of(a->keep.p, a->keep.n);
        sb_fmt(&m->lk->res, "Written, %d lines.", l);
        set_text(m, "Wrote %.60s, %d line%s", a->name, l, l == 1 ? "" : "s");
        show(m->lk, a->name, a->keep.p, a->keep.n);
        files_left(a->name, (int)(m - msgs));
        file_is_there(a->name);
    }
    talk_tool_done();
}

static struct answer *ask_write(const char *file, const struct sb *text, void (*end)(struct answer *a))
{
    struct kp_w w = { 0 };
    kp_t(&w, file, -1);
    kp_t(&w, text->p ? text->p : "", text->n);
    write_big = w.n > 300 * KP_KB;                           /* kp_send would say -EMSGSIZE, and "try again" would only make the model try again */
    if (write_big) { kmfree(w.p); return 0; }
    struct answer *a = ask_tool(W_WRITE, &w, end);
    if (a) strlcpy(a->name, file, sizeof a->name);
    return a;
}

static void write_was(struct answer *a)                      /* what stands there now: the same text again changes nothing */
{
    struct msg *m = talk_tool();
    struct sb text = { 0 };
    if (!m) return;
    arg_text(m->lk, "content", &text);
    if (!a->rc && a->text[0].n == text.n && text.n && !memcmp(TEXT(a, 0), text.p, (size_t)text.n)) {
        char l[100];
        ksnprintf(l, sizeof l, "%.60s has this text already", a->name);
        tool_no(m, l, "The file has exactly this text already: nothing was changed.");
        talk_tool_done();
    } else {
        struct answer *q = ask_write(a->name, &text, write_ended);
        if (q) {
            steps_count(m->lk, a->rc ? "" : TEXT(a, 0), a->rc ? 0 : a->text[0].n, text.p, text.n);
            undo_before(a->name, a->rc ? 0 : TEXT(a, 0), a->rc ? 0 : a->text[0].n, !a->rc, text.p, text.n);
            q->keep = text;
            return;
        }
        tool_no(m, "Not written", write_big ? big : busy);
        talk_tool_done();
    }
    sb_free(&text);
}

int tool_write(struct msg *m)
{
    struct sb file = { 0 }, text = { 0 };
    char l[100];
    int r = 0;
    arg_text(m->lk, "file", &file);
    arg_text(m->lk, "content", &text);
    ksnprintf(l, sizeof l, "Did not write %.60s", file.n ? file.p : "a file");
    if (no_change_open(m)) { }
    else if (!text.n) tool_no(m, l, "The content is missing: send the whole file as \"content\".");
    else if (text.n > FILE_MAX) tool_no(m, l, "That is too long: 256 KB at most.");
    else if (strstr(text.p, LEFT_OUT)) tool_no(m, l, "Not written: \"" LEFT_OUT "\" only stands for an older text in this talk. Send the whole file.");
    else if (!ask_read(file.p ? file.p : "", write_was)) tool_no(m, l, busy);
    else { set_text(m, "Writing %.60s", file.p); r = 1; }
    sb_free(&file);
    sb_free(&text);
    return r;
}

/* ------------------------------------------------------------ one place in a file */
static void edit_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    undo_after(!a->rc);
    if (!m) return;
    if (a->rc) {
        tool_no(m, "", a->why[0] ? a->why : "The file could not be written.");
        set_text(m, "Did not change %.60s", a->name);
    } else {
        struct sb was = { 0 }, is = { 0 };
        sb_fmt(&m->lk->res, "Changed, in line %ld.", a->n);
        arg_text(m->lk, "old", &was);
        arg_text(m->lk, "new", &is);
        steps_count(m->lk, was.p, was.n, is.p, is.n);
        int nl = 1;                                          /* the lines it stands in now: the path and where, on the step itself */
        for (int i = 0; i + 1 < is.n; i++) nl += is.p[i] == '\n';
        if (nl > 1) set_text(m, "Changed %.60s, lines %ld to %ld", a->name, a->n, a->n + nl - 1);
        else set_text(m, "Changed %.60s, line %ld", a->name, a->n);
        sb_fmt(&a->keep, "Before, in line %ld:\n\n%s\n\nNow:\n\n%s\n", a->n, was.p ? was.p : "", is.n ? is.p : "(nothing)");
        show(m->lk, a->name, a->keep.p, a->keep.n);
        sb_free(&was);
        sb_free(&is);
        file_is_there(a->name);
    }
    talk_tool_done();
}

/* the old text is not there like that: where its first line stands, so that the model reads the right part */
static void not_found(struct sb *o, const char *file, const char *text, const char *old)
{
    char l[200];
    while (k_isspace((uint8_t)*old)) old++;
    size_t n = 0;
    while (old[n] && old[n] != '\n' && n < sizeof l - 1) n++;
    strlcpy(l, old, n + 1);
    while (n && k_isspace((uint8_t)l[n - 1])) l[--n] = 0;
    const char *at = n > 3 ? strstr(text, l) : 0;
    sb_put(o, "The old text does not stand in the file like that. ", -1);
    if (at) {
        int ln = line_at(text, at);
        sb_fmt(o, "Its first line stands in line %d, but what follows is different. Call read_source {\"file\": \"%s\", \"from\": %d, \"lines\": 40} and copy it exactly, with its spaces.", ln, file, KMAX(ln - 5, 1));
    } else sb_put(o, "Read the file with read_source and copy the text exactly, with its spaces.", -1);
}

static void edit_was(struct answer *a)
{
    struct msg *m = talk_tool();
    struct sb old = { 0 }, neu = { 0 }, o = { 0 }, why = { 0 };
    const char *t = TEXT(a, 0), *at;
    if (!m) return;
    arg_text(m->lk, "old", &old);
    arg_text(m->lk, "new", &neu);
    if (a->rc) sb_put(&why, a->why[0] ? a->why : "There is no such file in the project.", -1);
    else if (!(at = old.n ? strstr(t, old.p) : 0)) not_found(&why, a->name, t, old.n ? old.p : "");
    else if (strstr(at + 1, old.p)) sb_fmt(&why, "The old text stands in the file more than once, in line %d and in line %d: take more lines around it.", line_at(t, at), line_at(t, strstr(at + 1, old.p)));
    else {
        sb_put(&o, t, (int)(at - t));
        sb_put(&o, neu.p ? neu.p : "", neu.n);
        sb_put(&o, at + old.n, -1);
        struct answer *q = o.bad ? 0 : ask_write(a->name, &o, edit_ended);
        if (q) { q->n = line_at(t, at); undo_before(a->name, t, a->text[0].n, 1, o.p, o.n); }
        else sb_put(&why, !o.bad && write_big ? big : busy, -1);
    }
    if (why.n) {
        char l[100];
        ksnprintf(l, sizeof l, "Did not change %.60s", a->name);
        tool_no(m, l, why.p);
        talk_tool_done();
    }
    sb_free(&old); sb_free(&neu); sb_free(&o); sb_free(&why);
}

int tool_edit(struct msg *m)
{
    struct sb file = { 0 };
    if (no_change_open(m)) return 0;
    arg_text(m->lk, "file", &file);
    set_text(m, "Changing %.60s", file.p ? file.p : "a file");
    int r = ask_read(file.p ? file.p : "", edit_was) != 0;
    sb_free(&file);
    return r ? 1 : tool_no(m, "Not changed", busy);
}

/* ------------------------------------------------------------ reading */
static int is_c(const char *file) { size_t n = strlen(file); return n > 2 && file[n - 2] == '.' && (file[n - 1] == 'c' || file[n - 1] == 'h'); }

/* Every function, struct and heading of a source file, with the line it begins in.  C: what begins at the left edge and is no declaration */
void outline(struct sb *o, const char *file, const char *text)
{
    int c = is_c(file), ln = 1;
    for (const char *l = text, *e; *l; l = *e ? e + 1 : e, ln++) {
        e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        int n = (int)(e - l), hit = 0;
        if (c && n > 8 && !strncmp(l, "/* -----", 8)) { while (n > 3 && (l[3] == '-' || l[3] == ' ')) { l++; n--; } hit = 1; }
        else if (c && (k_isalpha((uint8_t)*l) || *l == '_')) {
            int decl = 0;
            for (int i = 0; i < n; i++) { if (l[i] == '(') hit = 1; if (l[i] == ';' && !memchr(l, '{', (size_t)i)) decl = 1; }
            hit = (hit && !decl) || !strncmp(l, "struct ", 7) || !strncmp(l, "enum ", 5) || !strncmp(l, "typedef ", 8);
        } else if (!c) hit = !strncmp(l, "def ", 4) || !strncmp(l, "class ", 6) || !strncmp(l, "    def ", 8);
        if (hit) sb_fmt(o, "%d: %.*s\n", ln, KMIN(n, 130), l);
        if (o->n > 24000) { sb_put(o, "(and more)\n", -1); return; }
    }
}

static const char *line_start(const char *t, int ln) { while (ln > 1 && *t) { const char *e = strchr(t, '\n'); if (!e) return t + strlen(t); t = e + 1; ln--; } return t; }

static void read_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!m) return;
    struct look *k = m->lk;
    const char *t = TEXT(a, 0);
    int all = lines_of(t, a->text[0].n), from = (int)arg_num(k, "from", 0), n = (int)KCLAMP(arg_num(k, "lines", PART), 1L, (long)PART_MAX);
    if (a->rc) {
        tool_no(m, "", a->why[0] ? a->why : "There is no such file in the project.");
        set_text(m, "Could not read %.60s", a->name);
    } else if (from < 1 && all <= (proj_os() ? WHOLE_OS : WHOLE)) {
        sb_put(&k->res, t, a->text[0].n);
        if (!k->res.n) sb_put(&k->res, "(the file is empty)", -1);
        set_text(m, "Read %.60s", a->name);
        show(k, a->name, t, a->text[0].n);
    } else if (from < 1) {
        sb_fmt(&k->res, "%s has %d lines. These begin in the line in front of them:\n", a->name, all);
        outline(&k->res, a->name, t);
        sb_fmt(&k->res, "Read the part you need: read_source {\"file\": \"%s\", \"from\": LINE, \"lines\": 120}. To find a word in it, search_source.", a->name);
        set_text(m, "Read what is in %.60s", a->name);
        show(k, a->name, k->res.p, k->res.n);
    } else if (from > all) {
        sb_fmt(&k->res, "%s has only %d lines.", a->name, all);
        k->vain = 1;
        set_text(m, "Could not read %.60s from line %d", a->name, from);
    } else {
        const char *b = line_start(t, from), *e = line_start(b, n + 1);
        int to = KMIN(from + n - 1, all);
        sb_fmt(&k->res, "%s, lines %d to %d of %d:\n", a->name, from, to, all);
        sb_put(&k->res, b, (int)(e - b));
        set_text(m, "Read %.60s, lines %d to %d", a->name, from, to);
        show(k, a->name, b, (int)(e - b));
    }
    talk_tool_done();
}

int tool_read(struct msg *m)
{
    struct sb file = { 0 };
    arg_text(m->lk, "file", &file);
    set_text(m, "Read %.60s", file.p ? file.p : "a file");
    int r = ask_read(file.p ? file.p : "", read_ended) != 0;
    sb_free(&file);
    return r ? 1 : tool_no(m, "Could not read it", busy);
}

/* ------------------------------------------------------------ searching */
static void search_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!m) return;
    int n = 0;                                               /* the lines "FILE:LINE: text" and the names of files, not the notes between them */
    for (const char *l = TEXT(a, 0); *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) n += *l != '\n' && strncmp(l, "note ", 5) && *l != '(';
    if (!a->rc && !n) {
        sb_fmt(&m->lk->res, "\"%s\" stands nowhere in the source: there is no such name. Do not guess names. ", a->name);
        call_no(m->lk, "Not everything has a name of its own: then change the line that you found itself. For something on the screen search for the words that the owner sees there.");
    } else if (a->rc) call_no(m->lk, a->why[0] ? a->why : "The search did not work.");
    else sb_put(&m->lk->res, TEXT(a, 0), a->text[0].n);
    set_text(m, "Looked for \"%.60s\" in the source: %d place%s", a->name, n, n == 1 ? "" : "s");
    if (n) show(m->lk, "Where it stands", TEXT(a, 0), a->text[0].n);
    talk_tool_done();
}

/* an app has a few files: they are read one after the other and searched here */
static struct sb hits;
static int nhit;
static int next_file(int i, const char *word);
static void one_file(struct answer *a)
{
    char word[200];
    int ln = 1;
    for (const char *l = TEXT(a, 0), *e; *l; l = *e ? e + 1 : e, ln++) {
        e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        const char *at = strstr(l, a->keep.p);
        if (!at) break;
        if (at < e && ++nhit <= 200) sb_fmt(&hits, "%s:%d: %.*s\n", a->name, ln, KMIN((int)(e - l), 200), l);
    }
    strlcpy(word, a->keep.p, sizeof word);
    if (next_file((int)a->n + 1, word)) return;
    struct msg *m = talk_tool();
    if (!m) return;
    if (!nhit) call_no(m->lk, "It stands in none of the project's files.");
    else sb_put(&m->lk->res, hits.p, hits.n);
    set_text(m, "Looked for \"%.60s\" in the source: %d place%s", word, nhit, nhit == 1 ? "" : "s");
    if (nhit) show(m->lk, "Where it stands", hits.p, hits.n);
    talk_tool_done();
}
static int next_file(int i, const char *word)
{
    if (i >= nfiles) return 0;
    struct answer *a = ask_read(files[i].name, one_file);
    if (!a) return 0;
    a->n = i;
    sb_put(&a->keep, word, -1);
    return 1;
}

int tool_search(struct msg *m)
{
    struct sb word = { 0 }, what = { 0 }, folder = { 0 };
    struct kp_w w = { 0 };
    arg_text(m->lk, "word", &word);
    if (!proj_os() && !proj_folder()) {
        char t[200];
        strlcpy(t, word.p ? word.p : "", sizeof t);
        sb_free(&word);
        sb_free(&hits);
        nhit = 0;
        set_text(m, "Looked for \"%.60s\" in the source", t);
        return t[0] && next_file(0, t) ? 1 : tool_no(m, "", "The project has no files yet.");
    }
    arg_text(m->lk, "what", &what);
    arg_text(m->lk, "folder", &folder);
    const char *k = what.p ? what.p : "";
    kp_u(&w, !strcmp(k, "file names") ? KG_NAME : !strcmp(k, "definition") || !strcmp(k, "any case") ? KG_DEFINED : !strcmp(k, "uses") ? KG_USED : KG_TEXT);
    kp_t(&w, word.p ? word.p : "", word.n);
    kp_t(&w, folder.p ? folder.p : "", folder.n);
    kp_u(&w, (uint32_t)KCLAMP(arg_num(m->lk, "lines", 40), 1L, 200L));
    set_text(m, "Looked for \"%.60s\" in the source", word.p ? word.p : "");
    struct answer *a = ask_tool(W_SEARCH, &w, search_ended);
    if (a) strlcpy(a->name, word.p ? word.p : "", sizeof a->name);
    sb_free(&word); sb_free(&what); sb_free(&folder);
    return a ? 1 : tool_no(m, "Did not look for it", busy);
}

/* ------------------------------------------------------------ what a change did so far, or all of them against DeviOS's original */
static void diff_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!m) return;
    if (a->rc || !a->text[0].n) call_no(m->lk, a->why[0] ? a->why : "Nothing is different.");
    else sb_put(&m->lk->res, TEXT(a, 0), a->text[0].n);
    set_text(m, "Looked at what was changed");
    if (!a->rc) show(m->lk, "What was changed", TEXT(a, 0), a->text[0].n);
    talk_tool_done();
}

int tool_diff(struct msg *m)
{
    struct kp_w w = { 0 };
    char no[16];
    ksnprintf(no, sizeof no, "%ld", KCLAMP(arg_num(m->lk, "change", change_open), 0L, 99999L));
    kp_u(&w, KG_DIFF);
    kp_t(&w, no, -1);
    kp_t(&w, "", 0);
    kp_u(&w, 400);
    return ask_tool(W_SEARCH, &w, diff_ended) ? 1 : tool_no(m, "Did not look at it", busy);
}

void files_vars(varfn v) { SV(hits); SV(nhit); }                 /* what is each session's own (bld_sess.c) */
