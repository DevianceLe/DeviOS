/* act_shell.c -- the last action, one shell command (actions.h).  The owner sees it word for word and decides; this
 * file is the second lock: it reads the command as the shell would and refuses what it cannot read.  So only plain
 * commands are taken, joined by | && || ; or new lines, with > >> < and quotes: no variables, no $(...), no loops,
 * nothing in the background, no command inside another command's arguments.  In what is left every program and path
 * is looked up in act_never.c.
 *
 * What runs stands on the card: a script's whole text is there, and it must be the same text when the command runs.  A
 * program that no package brought is not started, nor given to one that could start it, and neither is anything the model
 * or an app wrote without a question (act_made): that has its fence, and here there is none.
 *
 * It cannot know what a program of the system does by itself, or what a script starts and loads: the card says so. */
#include "act_int.h"

#define MAXW 200
struct word { char *t; int quoted, glob; };
struct sh {
    struct card *c;
    const char *dir;
    struct sb *notes, *why;
    struct word w[MAXW];
    int n;
    int net, del, brings, wrote;                        /* wrote: a command in it changes files; brings: ones that are not named */
    int runs;                                           /* this command may start or load a file it is given */
    int autos;                                          /* its > goes to a file that DeviOS uses by itself */
    int sed_ok;                                         /* sed's first word was there */
    const char *said[6];                                /* sentences about places that are on the card already */
    char to[4][ACT_PATH];                               /* where > goes */
    int nto;
};

static int no(struct sh *s, const char *fmt, const char *a, const char *b)
{
    if (!s->why->n) sb_fmt(s->why, fmt, a, b);
    return -1;
}

static int one_of(const char *const *l, const char *s)
{
    for (; *l; l++) if (!strcmp(*l, s)) return 1;
    return 0;
}

static void full(struct sh *s, const char *w, char *out)        /* w as a path: from the folder the command starts in */
{
    if (*w == '/') strlcpy(out, w, ACT_PATH);
    else if ((size_t)ksnprintf(out, ACT_PATH, "%s/%s", strcmp(s->dir, "/") ? s->dir : "", w) >= ACT_PATH) strlcpy(out, "/dev", ACT_PATH);   /* too long: refused */
}

static int is_dir(const char *p) { struct vfs_stat st; return !vfs_stat(p, &st) && S_ISDIR(st.mode); }
static int is_there(const char *p) { struct vfs_stat st; return !vfs_lstat(p, &st); }
static int below(const char *p, const char *top) { size_t l = strlen(top); return !strncmp(p, top, l) && p[l] == '/'; }
static int packed(const char *p) { return below(p, "/usr") || below(p, "/bin") || below(p, "/sbin") || below(p, "/lib"); }
static int in_bin(const char *p) { return below(p, "/usr/bin") || below(p, "/bin") || below(p, "/usr/sbin") || below(p, "/sbin"); }

/* f may be written, moved or deleted, or files in the folder f may: does the card have to say something about that place? */
static void place_note(struct sh *s, const char *f)
{
    char p[ACT_PATH], real[ACT_PATH];
    int i = 0;
    ksnprintf(p, sizeof p, is_dir(f) ? "%s/x" : "%s", f);
    const char *is = place_says(p);
    if (!is && !act_resolve(p, real, sizeof real)) is = place_says(real);
    while (is && i < 6 && s->said[i] && s->said[i] != is) i++;
    if (!is || i == 6 || s->said[i]) return;
    s->said[i] = is;
    sb_fmt(s->notes, "%.300s: %s\n", f, is);
}

/* ------------------------------------------------------------ one path */
/* What comes into such a file has to stand on the card, and here only the name would.  below: a whole folder may come there */
static int hides(struct sh *s, const char *f, const char *w, int below)
{
    char real[ACT_PATH];
    if (!place_starts(f, below) && (act_resolve(f, real, sizeof real) || !place_starts(real, below))) return 0;
    return no(s, below ? "%s: a file that DeviOS uses by itself could come there with it. Take a new folder of its own%s"
                       : "%s: DeviOS uses this file by itself, so the owner has to see its text: use write_file%s", w, "");
}

static int path_ok(struct sh *s, const char *w, int wr, int tree)
{
    char f[ACT_PATH];
    const char *is;
    full(s, w, f);
    if ((is = never_touch(f))) return no(s, "%s: %s", w, is);
    if (wr && (is = never_write(f, 1))) return no(s, "%s is not changed by commands: %s", w, is);
    if (s->runs && act_homemade(f)) return no(s, "%s was made here, or is a program that no package brought; it is not given to another one that could start it%s", w, "");
    if (wr) place_note(s, f);
    if (tree && is_dir(f) && tree_secret(f)) return no(s, "in the folder %s there are private things (or too many files to look through). Name the files or a smaller folder%s", w, "");
    return 0;
}

int glob_match(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') {
            while (*p == '*') p++;
            for (;; s++) { if (glob_match(p, s)) return 1; if (!*s) return 0; }
        }
        if (!*s) return 0;
        if (*p == '[') {
            int neg = p[1] == '!' || p[1] == '^', hit = 0;
            const char *q = p + 1 + neg;
            for (int first = 1; *q && (*q != ']' || first); q++, first = 0) {
                if (q[1] == '-' && q[2] && q[2] != ']') { if (*s >= *q && *s <= q[2]) hit = 1; q += 2; }
                else if (*q == *s) hit = 1;
            }
            if (!*q) return 0;
            if (hit == neg) return 0;
            p = q;
        } else if (*p != '?' && *p != *s) return 0;
    }
    return !*s;
}

/* the files a pattern means now: each is looked at, and the card names them */
static int glob_ok(struct sh *s, const char *w, int wr, int tree)
{
    char pre[ACT_PATH], d[ACT_PATH];
    const char *pat = strrchr(w, '/');
    int n = 0, err;
    if (pat) {
        if (pat - w >= ACT_PATH - 1) return no(s, "%s is too long%s", w, "");
        memcpy(pre, w, (size_t)(pat - w + 1));
        pre[pat - w + 1] = 0;
        pat++;
        for (const char *q = pre; *q; q++) if (strchr("*?[", *q)) return no(s, "%s: a pattern can only stand in the last part of a path%s", w, "");
    } else { pre[0] = 0; pat = w; }
    if (!strcmp(pat, "[") || !strcmp(pat, "]")) return 0;
    full(s, pre[0] ? pre : ".", d);
    vfs_file *f = vfs_open(d, O_RDONLY | O_DIRECTORY, 0, &err);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    struct sb names = { 0 };
    int r = 0;
    while (f && e && !r && vfs_readdir(f, e) == 1) {
        char p[ACT_PATH];
        if ((e->name[0] == '.' && pat[0] != '.') || !strcmp(e->name, ".") || !strcmp(e->name, "..") || !glob_match(pat, e->name)) continue;
        if ((size_t)ksnprintf(p, sizeof p, "%s%s", pre, e->name) >= sizeof p) { r = no(s, "%s is too long%s", w, ""); break; }
        r = path_ok(s, p, wr, tree);
        if (++n <= 12) sb_fmt(&names, "%s%s", n > 1 ? ", " : "", plain_text(e->name, (int)strlen(e->name), 0) ? e->name : "(a name that cannot be shown)");
    }
    if (f) vfs_close(f);
    if (!f || !e) r = no(s, "%s: there is no such folder%s", w, "");
    kmfree(e);
    if (!r) sb_fmt(s->notes, "%.200s means %d %s now: ", w, n, n == 1 ? "file" : "files");
    if (!r) { sb_put(s->notes, names.p ? names.p : "none", -1); sb_put(s->notes, n > 12 ? ", ...\n" : "\n", -1); }
    sb_free(&names);
    return r;
}

/* ------------------------------------------------------------ a script of the owner's */
static const char *const shells[] = { "sh", "bash", "dash", "ash", "zsh", "python", "python3", "perl", "ruby", "lua", "node", "php", "tclsh", 0 };

/* the program in a script's first line: one of those, with nothing but plain options */
static int bang_ok(const char *d, size_t n)
{
    char b[120], *a;
    size_t i = 2, k = 0;
    if (n < 2 || d[0] != '#' || d[1] != '!') return 1;      /* none: the shell reads it */
    while (i < n && (d[i] == ' ' || d[i] == '\t')) i++;
    while (i < n && d[i] != '\n' && k + 1 < sizeof b) b[k++] = d[i++];
    while (k && (b[k - 1] == ' ' || b[k - 1] == '\t')) k--;
    b[k] = 0;
    if ((a = strchr(b, ' '))) *a++ = 0;
    if (!in_bin(b)) return 0;
    const char *base = strrchr(b, '/') + 1;
    if (!strcmp(base, "env")) return a && one_of(shells, a);
    if (a && (*a != '-' || !k_isalpha((uint8_t)a[1]))) return 0;
    for (; a && *++a; ) if (!k_isalpha((uint8_t)*a)) return 0;
    return one_of(shells, base);
}

static int script_ok(struct sh *s, const char *w)
{
    char f[ACT_PATH], real[ACT_PATH], *d = 0;
    const char *is = 0;
    struct vfs_stat st;
    struct sha256_ctx h;
    size_t n = 0;
    full(s, w, f);
    if ((is = never_touch(f))) return no(s, "%s: %s", w, is);
    if (act_resolve(f, real, sizeof real) || vfs_stat(real, &st) || !S_ISREG(st.mode)) return no(s, "there is no file %s%s", w, "");
    if (act_unread(real)) return no(s, "%s is a program that no package brought: nobody can say what it does, so it is not started this way, also not with a click. An app made here runs behind its fence, with start_app or "
                                       "from the Start menu; other programs are installed as packages%s", w, "");
    if (act_made(real)) return no(s, "%s was written here, by you or by an app, and runs behind its fence only: with start_app or from the Start menu%s", w, "");
    if (s->c->p.nscript == 4) return no(s, "more than four script files at once%s%s", "", "");
    if (st.size > 65536) return no(s, "%s is too long: the owner has to see on the card what runs%s", w, "");
    if (vfs_read_all(real, (void **)&d, &n, 65536)) return no(s, "%s could not be read%s", w, "");
    if (!plain_text(d ? d : "", (int)n, 1)) is = "there are characters in it that are not seen on the card";
    else if (!bang_ok(d, n)) is = "its first line names a program that is not one of the usual ones for scripts";
    else is = never_in_text(d, (int)n, 2);
    if (is) { kmfree(d); return no(s, "in the file %s: %s", w, is); }
    struct script *x = &s->c->p.script[s->c->p.nscript++];
    strlcpy(x->path, real, sizeof x->path);
    sha256_init(&h);                                        /* of the very bytes that are on the card */
    sha256_update(&h, d, n);
    sha256_final(&h, x->sha);
    sb_put(&s->c->exact, "\n\n== ", 5);
    sb_put(&s->c->exact, real, -1);
    sb_put(&s->c->exact, " ==\n", 4);
    sb_put(&s->c->exact, d ? d : "", (int)n);
    kmfree(d);
    sb_fmt(s->notes, "It runs the file %.300s. Its text stands under the command; what it starts or loads from other files does not.\n", real);
    return 0;
}

/* ------------------------------------------------------------ one command with its words */
static int has_flag(struct sh *s, const char *letters, const char *longs)
{
    for (int i = 1; i < s->n; i++) {
        const char *t = s->w[i].t;
        if (t[0] != '-') continue;
        if (t[1] == '-') { if (longs && !strncmp(t + 2, longs, strlen(longs))) return 1; continue; }
        for (t++; *t; t++) if (strchr(letters, *t)) return 1;
    }
    return 0;
}

/* sed's commands that change text only; e starts programs, w and r take files.  1: one of those, or not understood */
static int sed_more(const char *p)
{
    while (*p) {
        if (strchr(" \t\n;{}!,$0123456789~+", *p)) { p++; continue; }
        if (*p == '/' || *p == '\\') {                      /* /lines like this/ */
            char d = *p++;
            if (d == '\\' && !(d = *p++)) return 1;
            while (*p && *p != d) p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p++) return 1;
            while (*p == 'I' || *p == 'M') p++;
            continue;
        }
        char c = *p++;
        if (c == 's' || c == 'y') {
            char d = *p ? *p++ : 0;
            for (int k = 0; k < 2; k++) {
                while (*p && *p != d) p += *p == '\\' && p[1] ? 2 : 1;
                if (!*p++) return 1;
            }
            for (; *p && !strchr(" \t\n;}", *p); p++) if (!strchr("gpiImM0123456789", *p)) return 1;
        } else if (strchr("aic#:btT", c)) while (*p && *p != '\n') p += *p == '\\' && p[1] ? 2 : 1;       /* to the end of the line */
        else if (!strchr("pPdDqQ=nNhHgGxlz", c)) return 1;
    }
    return 0;
}

static int part(const char *s, const char *p)            /* p is somewhere in s, small or capital */
{
    for (; *s; s++) {
        int i = 0;
        while (p[i] && k_tolower((uint8_t)s[i]) == p[i]) i++;
        if (!p[i]) return 1;
    }
    return 0;
}

/* options that start another program, or take names or more options from a file: letters, and beginnings or parts of long ones */
static int starts_more(struct sh *s, const char *base)
{
    static const char *const any[] = { "exec", "command", "program", "askpass", "pager", "-pack", "plugin", "hook", "wrapper", "files0", "files-from", "from-file", 0 };
    /* the long ones as short as the program takes them: --fi for --file */
    static const struct { const char *base, *letters, *longs[11]; } l[] = {
        { "sort", "", { "--co", "--fil" } }, { "wc", "", { "--f" } }, { "du", "", { "--f" } }, { "rg", "", { "--pre", "--host" } }, { "xz", "", { "--fi" } }, { "unxz", "", { "--fi" } }, { "unzip", ":", { 0 } },
        { "tar", "IFTP", { "--to-", "--check", "--us", "--inf", "--new-", "--ab", "--rs", "--rm", "--files" } }, { "zip", "T@", { "--unzip" } }, { "rsync", "e", { "--rs" } }, { "man", "PH", { "--ht", "--pa" } },
        { "wget", "ePi", { "--conf", "--use-", "--content-d", "--dir", "--in", "--exe" } }, { "curl", "KJ", { "--conf", "--remote-h", "--output-d" } }, { "git", "", { "--up", "--rec", "--con", "--ext", "--te", "--exe" } },
        { "sed", "fl", { "--fi", "--l" } }, { "awk", "EilD", { "--in", "--lo", "--f", "--e", "--de" } }, { "gawk", "EilD", { "--in", "--lo", "--f", "--e", "--de" } }, { "less", "k", { "--lesskey" } },
        { "cp", "t", { "--t" } }, { "mv", "t", { "--t" } }, { "ln", "t", { "--t" } }, { "install", "t", { "--t" } }, { 0, 0, { 0 } } };
    static const char *const git[] = { "clone", "init", "status", "log", "diff", "show", "add", "rm", "mv", "commit", "branch", "checkout", "switch", "restore", "reset", "tag", "fetch", "pull", "push",
        "merge", "stash", "remote", "blame", "ls-files", "rev-parse", "describe", 0 };
    const char *t;
    int k = 0;
    if (!strcmp(base, "find")) return 0;                    /* it has its own list */
    while (l[k].base && strcmp(l[k].base, base)) k++;
    for (int i = 1; i < s->n; i++) {
        if ((t = s->w[i].t)[0] == '+' && !strcmp(base, "less")) return no(s, "less %s: this is not taken%s", t, "");
        if (t[0] != '-') continue;
        int hit = t[1] != '-' && l[k].base && has_flag(s, l[k].letters, 0);
        for (int j = 0; any[j]; j++) hit |= part(t, any[j]);
        for (int j = 0; l[k].base && j < 11 && l[k].longs[j]; j++) hit |= !strncmp(t, l[k].longs[j], strlen(l[k].longs[j]));
        if (hit) return no(s, "%s %s: this option is not taken: it can start another program, or do something that the card does not show. Write the command in a plainer way", base, t);
    }
    if (!strcmp(base, "tar") && s->n > 1 && s->w[1].t[0] != '-' && (strchr(s->w[1].t, 'I') || strchr(s->w[1].t, 'F'))) return no(s, "tar %s: options that start another program are not taken%s", s->w[1].t, "");
    if (strcmp(base, "git")) return 0;
    if (s->n < 2 || !one_of(git, s->w[1].t)) return no(s, "git: one of the usual commands has to stand right behind it, like clone, status, log, add or commit%s%s", "", "");
    if (!strcmp(s->w[1].t, "clone") && has_flag(s, "cu", 0)) return no(s, "git clone: -c and -u are not taken%s%s", "", "");
    for (int i = 1; i < s->n; i++) if (strstr(s->w[i].t, "ext::")) return no(s, "%s: such an address starts a program%s", s->w[i].t, "");
    return 0;
}

/* cp, mv, ln and the like: where each of its files comes to, when the last one is a folder */
static int into(struct sh *s, int last)
{
    char to[ACT_PATH], src[ACT_PATH], f[ACT_PATH];
    const char *is, *t = s->w[last].t;
    if (s->w[last].glob) return no(s, "%s: the place where files come to has to stand there in full%s", t, "");
    full(s, t, to);
    int in = is_dir(to);
    for (int i = 1; i < last; i++) {
        if ((t = s->w[i].t)[0] == '-') continue;
        size_t n = strlen(t);
        if (s->w[i].glob) {                                 /* names that begin with a dot, or into a folder of settings */
            const char *b = strrchr(t, '/');
            if (((b ? b + 1 : t)[0] == '.' || strstr(to, "/.")) && hides(s, to, s->w[last].t, 1)) return -1;
            continue;
        }
        full(s, t, src);
        int dir = is_dir(src), all = !n || t[n - 1] == '/' || t[n - 1] == '.';           /* T/ and T/. : what is in it */
        if (in && !all) ksnprintf(f, sizeof f, "%s/%s", to, strrchr(src, '/') + 1);
        else strlcpy(f, to, sizeof f);
        if ((is = never_write(f, dir))) return no(s, "%s is not changed by commands: %s", f, is);
        if (hides(s, f, f, dir)) return -1;
        place_note(s, f);
    }
    return 0;
}

/* word i of a sed command, if it is or may be what sed shall do: 0 it only changes text */
static const char *sed_word(struct sh *s, int i)
{
    const char *t = s->w[i].t, *b = i > 1 ? s->w[i - 1].t : "", *e = 0;
    size_t n = strlen(b);
    if (t[0] == '-') {
        if (!strncmp(t, "--e", 3)) e = strchr(t, '=') ? strchr(t, '=') + 1 : 0;
        else if (t[1] != '-' && (e = strchr(t, 'e'))) e++;
    } else if (!s->sed_ok || (b[0] == '-' && b[1] != '-' && b[n - 1] == 'e') || (!strncmp(b, "--e", 3) && !strchr(b, '='))) {
        e = t;
        s->sed_ok = 1;                                      /* the first word: files follow, but for those behind -e */
    }
    return e && sed_more(e) ? "only what changes text is taken, no e, w or r" : 0;
}

/* own: the command is a script of the owner's, looked at already */
static int command_args(struct sh *s, const char *base, int own)
{
    static const char *const readers[] = { "cat", "ls", "head", "tail", "wc", "sort", "uniq", "cut", "grep", "egrep", "fgrep", "rg", "find", "diff", "cmp", "comm", "du", "df", "stat", "file", "sha256sum",
        "sha1sum", "sha512sum", "md5sum", "od", "hexdump", "strings", "echo", "printf", "date", "uptime", "free", "ps", "uname", "hostname", "id", "whoami", "which", "test", "[", "true", "false", "pwd",
        "basename", "dirname", "realpath", "readlink", "sleep", "sed", "awk", "gawk", "mawk", "tr", "fold", "nl", "tac", "rev", "seq", "expr", "paste", "less", "more", "dmesg", "man", "jq", "tree",
        "ping", "host", "nslookup", "ip", "ifconfig", "ss", "netstat", "hwinfo", "gpuinfo", "mixer", "powerplan", "pkg", "apk", "app", "play", 0 };
    static const char *const names_only[] = { "mkdir", "rmdir", "touch", 0 };
    static const char *const nets[] = { "curl", "wget", "git", "rsync", "scp", "sftp", "ftp", "ping", "host", "nslookup", 0 };
    /* these only copy, pack, make or take apart what they are given */
    static const char *const carry[] = { "cp", "mv", "rm", "ln", "unlink", "chmod", "chown", "tee", "tar", "dvtar", "gzip", "gunzip", "zip", "unzip", "xz", "unxz", "bzip2", "bunzip2", "zstd", "base64", "xxd",
        "cc", "as", "ld", "ar", "strip", "nm", "objdump", "readelf", "curl", "wget", 0 };
    static const char *const last_only[] = { "cp", "mv", "ln", "install", "rsync", 0 };         /* what they write is their last file */
    static const char *const seen[] = { "echo", "printf", "sed", "rm", "chmod", "chown", "unlink", 0 };       /* what they do to a file stands in the command */
    const char *is, *t;
    int i, files = 0, last = 0;
    for (i = 1; i < s->n; i++) if (s->w[i].t[0] != '-') { files++; last = i; }
    if (starts_more(s, base)) return -1;
    int unpack = !strcmp(base, "unzip") || ((!strcmp(base, "tar") || !strcmp(base, "dvtar")) && (has_flag(s, "x", "extract") || has_flag(s, "x", "get") || (s->n > 1 && s->w[1].t[0] != '-' && strchr(s->w[1].t, 'x'))));
    if (unpack || !strcmp(base, "rsync") || (!strcmp(base, "git") && (!strcmp(s->w[1].t, "clone") || !strcmp(s->w[1].t, "pull")))) s->brings = 1;
    if (one_of(nets, base)) s->net = 1;
    if (!strcmp(base, "rm") || !strcmp(base, "rmdir") || !strcmp(base, "unlink")) s->del = 1;
    int script = one_of(shells, base) ? 1 : 0;               /* the word that is the script: it is run, not written */
    if (script) {
        if (s->n < 2 || s->w[1].t[0] == '-' || s->w[1].glob) return no(s, "%s: a script has to be a file, named right after it; code in the command itself, options before the file and code from a pipe are not taken%s", base, "");
        if (script_ok(s, s->w[1].t)) return -1;
        own = 1;
    }
    if (!strcmp(base, "pkg") || !strcmp(base, "apk") || !strcmp(base, "app"))
        if (s->n < 2 || (strcmp(s->w[1].t, "list") && strcmp(s->w[1].t, "info") && strcmp(s->w[1].t, "search"))) return no(s, "%s: there is an action of its own for that%s", base, "");
    if (!strcmp(base, "find"))
        for (i = 1; i < s->n; i++) {
            t = s->w[i].t;
            if (!strncmp(t, "-exec", 5) || !strncmp(t, "-ok", 3) || !strcmp(t, "-delete") || !strncmp(t, "-fprint", 7) || !strcmp(t, "-fls")) return no(s, "find %s: find is only used to look; name the files in a command of their own%s", t, "");
        }
    int prog = !strcmp(base, "awk") || !strcmp(base, "gawk") || !strcmp(base, "mawk"), sed = !strcmp(base, "sed");
    int wr = !one_of(readers, base) || (sed && has_flag(s, "i", "in-place")) || (!strcmp(base, "sort") && has_flag(s, "o", "output")) || (!strcmp(base, "uniq") && files > 1) ||
             ((!strcmp(base, "tree") || !strcmp(base, "less")) && has_flag(s, "oO", "log"));
    int cp = !strcmp(base, "cp");                                               /* the others are only read */
    int lasts = one_of(last_only, base), takes = wr && !one_of(names_only, base) && !one_of(seen, base);
    int grep = (!strcmp(base, "grep") || !strcmp(base, "egrep") || !strcmp(base, "fgrep")) && has_flag(s, "rR", "recursive");
    int tree = grep || !strcmp(base, "rg") || (wr && !one_of(names_only, base)), there = 0;
    if (prog && has_flag(s, "f", "file")) return no(s, "%s -f: the program has to stand in the command%s", base, "");
    s->runs = wr && !one_of(names_only, base) && !one_of(carry, base);
    /* many programs write where they are started, without naming it: curl -O, unzip, a script */
    if (wr && (is = never_write(s->dir, 1))) return no(s, "not in the folder %s: %s. Leave `folder` out, or take one of the owner's", s->dir, is);
    if (s->runs && act_homemade(s->dir)) return no(s, "not in the folder %s: what lies there was made here, and %s could start it", s->dir, base);
    if (unpack && !has_flag(s, "Cd", "directory") && hides(s, s->dir, s->dir, 1)) return -1;
    if (s->autos && strcmp(base, "echo") && strcmp(base, "printf")) return no(s, "%s: it writes to a file that DeviOS uses by itself, so the owner has to see its text: use write_file%s", base, "");
    if (wr) place_note(s, s->dir);
    if (lasts && files > 1 && into(s, last)) return -1;
    for (i = 1; i < s->n; i++) {
        struct word *w = &s->w[i];
        char f[ACT_PATH];
        int w1 = wr && !(cp && i != last) && !(script && i == script);
        t = w->t;
        if (prog && w->quoted) {
            const char *pr = strstr(t, "print");
            if (strstr(t, "system") || strstr(t, "getline") || strchr(t, '|') || (pr && strchr(pr, '>'))) return no(s, "%s: a program that starts commands or writes files is not taken%s", base, "");
        }
        if ((is = never_in_text(t, (int)strlen(t), prog || sed || w1))) return no(s, "%s: %s", t, is);
        for (int k = 0; k < 2 && t[0] == '-'; k++) {            /* -oname, --output=name, -xf/some/path */
            const char *v = k ? strchr(t, '/') : t[1] == '-' ? strchr(t, '=') : t[1] ? t + 1 : 0;
            if (!v || !v[1]) continue;
            full(s, k ? v : v + 1, f);
            if ((is = never_touch(f)) || (wr && (is = never_write(f, is_dir(f))))) return no(s, "%s: %s", t, is);
            if (s->runs && act_homemade(f)) return no(s, "%s: that was made here, or no package brought it%s", t, "");
            if (takes && hides(s, f, t, unpack)) return -1;
            if (wr) place_note(s, f);
        }
        if (sed && (is = sed_word(s, i))) return no(s, "sed %s: %s", t, is);
        if (t[0] == '-' || !t[0]) continue;
        if (takes && !lasts && !w->glob && !(script && i == script)) { full(s, t, f); if (hides(s, f, t, unpack && is_dir(f))) return -1; }
        if (w->glob) { if (glob_ok(s, t, w1, tree)) return -1; there++; continue; }
        if (w->quoted && strlen(t) >= ACT_PATH - 300) continue;                 /* a text */
        full(s, t, f);
        if (!strchr(t, '/') && strcmp(t, ".") && strcmp(t, "..") && !is_there(f)) {
            if (w1 && (is = never_write(f, 0))) return no(s, "%s is not changed by commands: %s", f, is);
            if (w1) place_note(s, f);
            continue;
        }
        if (strstr(t, "://")) {                                 /* never_in_text has looked at it; the file it leaves here has its last name */
            char name[200];
            const char *b = strrchr(t, '/') + 1;
            int l = 0;
            while (b[l] && b[l] != '?' && b[l] != '#' && l + 1 < (int)sizeof name) l++;
            if (!wr || !l) continue;
            memcpy(name, b, (size_t)l);
            name[l] = 0;
            full(s, name, f);
            if ((is = never_write(f, 0))) return no(s, "%s is not changed by commands: %s", f, is);
            if (hides(s, f, f, 0)) return -1;
            place_note(s, f);
            continue;
        }
        if (!strcmp(base, "echo") || !strcmp(base, "printf")) continue;
        there++;
        if (path_ok(s, t, w1, tree && !(lasts && i == last && strcmp(base, "rsync")))) return -1;      /* files only come there, into() has looked; rsync can delete */
    }
    if (tree && !wr && !there && path_ok(s, ".", 0, 1)) return -1;       /* grep -r word: the folder itself */
    if (wr && !own && !one_of(names_only, base)) s->wrote = 1;
    return 0;
}

static int command(struct sh *s)
{
    static const char *const words[] = { "if", "then", "else", "elif", "fi", "for", "while", "until", "do", "done", "case", "esac", "select", "function", "!", "[[", "]]", "in", 0 };
    char where[ACT_PATH], real[ACT_PATH];
    const char *is, *t = s->w[0].t, *base = strrchr(t, '/');
    base = base ? base + 1 : t;
    if (s->w[0].glob) return no(s, "%s: the program's name has to stand there in full%s", t, "");
    if (one_of(words, t)) return no(s, "\"%s\": loops and conditions are not taken; write a script file and run that%s", t, "");
    int i = 0;
    while (k_isalnum((uint8_t)t[i]) || t[i] == '_') i++;
    if (i && (t[i] == '=' || (t[i] == '+' && t[i + 1] == '='))) return no(s, "%s: variables are not taken; write the values themselves%s", t, "");
    if ((is = never_program(base))) return no(s, "%s is not run: %s", base, is);
    if (strchr(t, '/')) full(s, t, where);
    else {
        ksnprintf(where, sizeof where, "/usr/bin/%s", t);
        if (!is_there(where)) ksnprintf(where, sizeof where, "/bin/%s", t);
    }
    if (!strcmp(t, "[")) return command_args(s, base, 0);       /* sh has it built in */
    if (!is_there(where) || is_dir(where)) return no(s, "there is no program %s on this computer%s", t, "");
    if (act_resolve(where, real, sizeof real)) return no(s, "%s: its path cannot be followed%s", t, "");
    const char *rb = strrchr(real, '/') + 1;
    int multi = !strcmp(rb, "busybox") || !strcmp(rb, "dvsh");  /* one program under many names: sh, less */
    if (strcmp(rb, base) && (is = never_program(rb)) && !(multi && (!strchr(t, '/') || one_of(shells, base)))) return no(s, "%s is not run: %s", rb, is);
    if (strchr(t, '/') && !multi && one_of(shells, rb)) base = rb;
    int own = s->c->p.nscript;
    if (!packed(real)) { if (script_ok(s, t)) return -1; }
    else if (strchr(t, '/') && !in_bin(where)) return no(s, "%s: only the programs that have a command of their own are started, not the parts of others%s", t, "");
    return command_args(s, base, s->c->p.nscript > own);
}

/* ------------------------------------------------------------ reading the line */
static int put_word(struct sh *s, struct sb *b, int quoted, int glob)
{
    if (s->n == MAXW) return no(s, "the command has too many words%s%s", "", "");
    char *t = kmalloc((size_t)b->n + 1);
    if (!t || b->bad) { kmfree(t); return no(s, "not enough memory%s%s", "", ""); }
    memcpy(t, b->p ? b->p : "", (size_t)b->n);
    t[b->n] = 0;
    s->w[s->n].t = t;
    s->w[s->n].quoted = quoted;
    s->w[s->n].glob = glob;
    s->n++;
    return 0;
}

static void words_free(struct sh *s)
{
    while (s->n) kmfree(s->w[--s->n].t);
}

/* the word at p: 1 there was one, 0 none, -1 refused.  *pp moves behind it */
static int get_word(struct sh *s, const char **pp, const char *e, struct sb *b, int *quoted, int *glob)
{
    const char *p = *pp;
    int any = 0;
    sb_free(b);
    *quoted = *glob = 0;
    while (p < e && !strchr(" \t\n|&;<>", *p)) {
        char ch = *p++;
        if (ch == '\'') {
            const char *q = p;
            while (q < e && *q != '\'') q++;
            if (q == e) return no(s, "a quote is not closed%s%s", "", "");
            sb_put(b, p, (int)(q - p));
            p = q + 1;
            *quoted = any = 1;
        } else if (ch == '"') {
            while (p < e && *p != '"') {
                if (*p == '$' || *p == '`') return no(s, "variables and $(...) are not taken: write what is meant itself%s%s", "", "");
                if (*p == '\\' && p + 1 < e && strchr("\"\\$`", p[1])) p++;
                sb_put(b, p++, 1);
            }
            if (p == e) return no(s, "a quote is not closed%s%s", "", "");
            p++;
            *quoted = any = 1;
        } else if (ch == '\\') {
            if (p == e || *p == '\n') return no(s, "a line that goes on in the next one is not taken%s%s", "", "");
            sb_put(b, p++, 1);
            *quoted = any = 1;
        } else if (ch == '$' || ch == '`') return no(s, "variables and $(...) are not taken: write what is meant itself%s%s", "", "");
        else if (ch == '(' || ch == ')' || ch == '{' || ch == '}') return no(s, "( ) { } are not taken outside quotes%s%s", "", "");
        else if (ch == '#' && !any) return no(s, "a remark (#) is not taken%s%s", "", "");
        else if (ch == '~' && !any) {
            if (p < e && *p != '/' && !strchr(" \t\n|&;<>", *p)) return no(s, "write the folder's path instead of ~name%s%s", "", "");
            sb_put(b, "/home/user", -1);
            any = 1;
        } else {
            if (ch == '*' || ch == '?' || ch == '[') *glob = 1;
            sb_put(b, &ch, 1);
            any = 1;
        }
    }
    *pp = p;
    if (*glob && *quoted) return no(s, "a pattern (* ? [) and quotes in one word are not taken%s%s", "", "");
    if (*glob && (!strcmp(b->p, "[") )) *glob = 0;
    return any;
}

int shell_check(struct card *c, const char *cmd, int n, const char *dir, struct sb *notes, struct sb *why)
{
    struct sh *s = kzalloc(sizeof *s);
    struct sb b = { 0 };
    const char *p = cmd, *e = cmd + n;
    int r = 0, need = 1, cmds = 0;                          /* need: a command has to follow */
    if (!s) return -ENOMEM;
    s->c = c; s->dir = dir; s->notes = notes; s->why = why;
    while (!r) {
        int q, g, fd = 1;
        while (p < e && (*p == ' ' || *p == '\t')) p++;
        if (p == e) break;
        if (k_isdigit((uint8_t)*p) && p + 1 < e && (p[1] == '>' || p[1] == '<')) {
            fd = *p++ - '0';
            if (fd < 1 || fd > 2 || *p == '<') { r = no(s, "only > and 2> are taken%s%s", "", ""); break; }
        }
        char ch = *p, nx = p + 1 < e ? p[1] : 0;
        if (ch == '>' || ch == '<') {
            int app = nx == '>' && ch == '>';
            p += 1 + app;
            if (ch == '>' && p < e && *p == '&') {
                if (p + 1 >= e || (p[1] != '1' && p[1] != '2') || (p + 2 < e && !strchr(" \t\n|&;<>", p[2])) || app) { r = no(s, "only 2>&1 and >&2 are taken%s%s", "", ""); break; }
                p += 2;
                continue;
            }
            if (p < e && (*p == '<' || *p == '>' || *p == '|' || *p == '&')) { r = no(s, "<<, <>, >| and &> are not taken%s%s", "", ""); break; }
            while (p < e && (*p == ' ' || *p == '\t')) p++;
            int k = get_word(s, &p, e, &b, &q, &g);
            if (k < 0) { r = -1; break; }
            if (!k || !b.n || g) { r = no(s, "after > or < there has to be one file%s%s", "", ""); break; }
            char f[ACT_PATH];
            full(s, b.p, f);
            if (path_ok(s, b.p, ch == '>', 0)) { r = -1; break; }
            if (ch == '>' && !act_resolve(f, s->to[KMIN(s->nto, 3)], ACT_PATH) && (place_starts(f, 0) || place_starts(s->to[KMIN(s->nto, 3)], 0))) s->autos = 1;
            if (ch == '>') {
                if (s->nto == 4) { r = no(s, "more than four > in one command%s%s", "", ""); break; }
                act_resolve(f, s->to[s->nto++], ACT_PATH);
            }
            if (ch == '>' && strncmp(f, "/dev/", 5) && is_there(f)) sb_fmt(notes, app ? "It adds to the file %.300s.\n" : "It overwrites the file %.300s; no copy is kept.\n", f);
            continue;
        }
        if (strchr("|&;\n", ch)) {
            int two = (ch == '|' || ch == '&') && nx == ch;
            if (ch == '&' && !two) { r = no(s, "nothing is started in the background (&)%s%s", "", ""); break; }
            if (ch == '|' && nx == '&') { r = no(s, "|& is not taken%s%s", "", ""); break; }
            if (!s->n && ch != '\n') { r = no(s, "a command is missing before %s%s", ch == '|' ? "|" : ch == '&' ? "&&" : ";", ""); break; }
            if (s->n) { r = command(s); cmds++; }
            words_free(s);
            s->runs = s->autos = s->sed_ok = 0;
            p += 1 + two;
            need = ch == '|' || two;
            continue;
        }
        int k = get_word(s, &p, e, &b, &q, &g);
        if (k < 0) r = -1;
        else if (k) r = put_word(s, &b, q, g);
        need = 0;
    }
    if (!r && s->n) { r = command(s); cmds++; }
    if (!r && (need || !cmds)) r = no(s, "the command is not complete%s%s", "", "");
    /* the script on the card must be the one that runs */
    if (!r && c->p.nscript && s->wrote) r = no(s, "a script and a command that changes files are asked for one after the other, not in one command%s%s", "", "");
    for (int i = 0; !r && i < c->p.nscript; i++) for (int k = 0; k < s->nto; k++) if (!strcmp(s->to[k], c->p.script[i].path)) r = no(s, "it writes over the script it runs%s%s", "", "");
    if (!r && s->net) sb_put(notes, "It uses the network.\n", -1);
    if (!r && s->brings) sb_put(notes, "It can bring files whose names are not on this card.\n", -1);
    if (!r && s->del) sb_put(notes, "It deletes; no copy is kept.\n", -1);
    words_free(s);
    sb_free(&b);
    kmfree(s);
    return r;
}
