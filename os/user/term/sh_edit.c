/* sh_edit.c -- the interactive shell's line editor: raw terminal mode,
 * cursor keys, Home/End, Ctrl-A/B/E/F/K/U/W/L/D, history (Up/Down,
 * ~/.sh_history) and Tab completion of commands and file names.  Works on
 * any VT100-compatible terminal (the Terminal app, COM2).  When the
 * terminal's ECHO is off (`stty -echo`, the test harness), lines are read
 * plainly with no editing and no echo. */
#include "sh.h"

#define HIST_MAX 500
#define LINE_MAX_ED 4096

void sh_hist_add(struct sh *sh, const char *line)
{
    if (!line[0] || line[0] == ' ') return;
    if (sh->nhist && !strcmp(sh->hist[sh->nhist - 1], line)) return;
    if (sh->nhist >= HIST_MAX) {
        kmfree(sh->hist[0]);
        memmove(sh->hist, sh->hist + 1, sizeof(char *) * (size_t)(sh->nhist - 1));
        sh->nhist--;
        sh->hist_base++;
    }
    if (sh->nhist + 1 > sh->hist_cap) {
        int nc = sh->hist_cap ? sh->hist_cap * 2 : 64;
        char **nh = krealloc(sh->hist, sizeof(char *) * (size_t)nc);
        if (!nh) return;
        sh->hist = nh;
        sh->hist_cap = nc;
    }
    sh->hist[sh->nhist++] = kstrdup(line);
    if (sh->hist_file) {
        int fd = p_open(sh->hist_file, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd >= 0) {
            p_write(fd, line, strlen(line));
            p_write(fd, "\n", 1);
            p_close(fd);
        }
    }
}
void sh_hist_load(struct sh *sh)
{
    const char *home = sh_getvar(sh, "HOME");
    if (!home) return;
    char path[VFS_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/.sh_history", home);
    sh->hist_base = 1;
    char abs[VFS_PATH_MAX], *data;
    size_t n;
    if (!p_abspath(path, abs, sizeof abs) && !vfs_read_all(abs, (void **)&data, &n, 4u << 20)) {
        for (char *l = data; *l; ) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            sh_hist_add(sh, l);
            if (!e) break;
            l = e + 1;
        }
        kmfree(data);
    }
    sh->hist_file = kstrdup(path);
}

/* ------------------------------------------------------------ the editor */
struct ed {
    struct sh *sh;
    const char *prompt;
    int plen;                        /* prompt display width */
    char buf[LINE_MAX_ED];
    int len, pos;                    /* bytes */
    int cols, row;                   /* terminal width; cursor row below the prompt start */
    int hidx;
    char *saved;                     /* the line being typed while browsing history */
    int tabs;
    struct bw out;
};
static int disp_width(const char *s, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] == 27) {                    /* skip escape sequences (colours in PS1) */
            i++;
            if (i < n && s[i] == '[') { i++; while (i < n && !(s[i] >= '@' && s[i] <= '~')) i++; }
            continue;
        }
        if (((uint8_t)s[i] & 0xC0) != 0x80) w++;
    }
    return w;
}
static void refresh(struct ed *e)
{
    struct bw *o = &e->out;
    if (e->row > 0) bw_printf(o, "\033[%dA", e->row);
    bw_ch(o, '\r');
    bw_str(o, e->prompt);
    bw_put(o, e->buf, (size_t)e->len);
    bw_str(o, "\033[J");
    int total = e->plen + disp_width(e->buf, e->len);
    if (total > 0 && total % e->cols == 0) bw_str(o, "\r\n");
    int end_row = total / e->cols;
    int target = e->plen + disp_width(e->buf, e->pos);
    int trow = target / e->cols, tcol = target % e->cols;
    if (end_row > trow) bw_printf(o, "\033[%dA", end_row - trow);
    bw_ch(o, '\r');
    if (tcol) bw_printf(o, "\033[%dC", tcol);
    e->row = trow;
    bw_flush(o);
}
static void set_line(struct ed *e, const char *s)
{
    int l = (int)strlen(s);
    if (l >= LINE_MAX_ED) l = LINE_MAX_ED - 1;
    memcpy(e->buf, s, (size_t)l);
    e->len = e->pos = l;
}
static void insert(struct ed *e, const char *s, int n)
{
    if (e->len + n >= LINE_MAX_ED) return;
    memmove(e->buf + e->pos + n, e->buf + e->pos, (size_t)(e->len - e->pos));
    memcpy(e->buf + e->pos, s, (size_t)n);
    e->len += n;
    e->pos += n;
}
static void delete_range(struct ed *e, int a, int b)
{
    if (a < 0) a = 0;
    if (b > e->len) b = e->len;
    if (a >= b) return;
    memmove(e->buf + a, e->buf + b, (size_t)(e->len - b));
    e->len -= b - a;
    if (e->pos > b) e->pos -= b - a;
    else if (e->pos > a) e->pos = a;
}
static int prev_char(struct ed *e, int p) { if (p > 0) p--; while (p > 0 && ((uint8_t)e->buf[p] & 0xC0) == 0x80) p--; return p; }
static int next_char(struct ed *e, int p) { if (p < e->len) p++; while (p < e->len && ((uint8_t)e->buf[p] & 0xC0) == 0x80) p++; return p; }
static int word_left(struct ed *e, int p)
{
    while (p > 0 && e->buf[p - 1] == ' ') p--;
    while (p > 0 && e->buf[p - 1] != ' ' && e->buf[p - 1] != '/') p--;
    return p;
}
static int word_right(struct ed *e, int p)
{
    while (p < e->len && e->buf[p] == ' ') p++;
    while (p < e->len && e->buf[p] != ' ' && e->buf[p] != '/') p++;
    return p;
}

/* ----------------------------------------------------------- completion */
struct cands { char **v; int n, cap; char isdir[256]; };
static void cand_add(struct cands *c, const char *s, int isdir)
{
    for (int i = 0; i < c->n; i++) if (!strcmp(c->v[i], s)) return;
    if (c->n >= 256) return;
    if (c->n + 1 > c->cap) {
        int nc = c->cap ? c->cap * 2 : 32;
        char **nv = krealloc(c->v, sizeof(char *) * (size_t)nc);
        if (!nv) return;
        c->v = nv;
        c->cap = nc;
    }
    c->isdir[c->n] = (char)isdir;
    c->v[c->n++] = kstrdup(s);
}
static void list_dir(struct cands *c, const char *dir, const char *prefix, int execs_only)
{
    char abs[VFS_PATH_MAX];
    if (p_abspath(dir, abs, sizeof abs)) return;
    int err;
    vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) return;
    struct vfs_dirent de;
    size_t pl = strlen(prefix);
    while (vfs_readdir(d, &de) == 1) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if (de.name[0] == '.' && prefix[0] != '.') continue;
        if (strncmp(de.name, prefix, pl)) continue;
        int isdir = de.type == VFS_DT_DIR;
        if (de.type == VFS_DT_LNK || de.type == VFS_DT_UNKNOWN) {
            char full[VFS_PATH_MAX * 2];
            struct vfs_stat st;
            ksnprintf(full, sizeof full, "%s/%s", abs, de.name);
            if (!vfs_stat(full, &st)) isdir = S_ISDIR(st.mode);
        }
        if (execs_only && isdir) continue;
        cand_add(c, de.name, isdir);
    }
    vfs_close(d);
}
static int cmp_s(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void complete(struct ed *e)
{
    int ws = e->pos;
    while (ws > 0 && !strchr(" \t;|&<>(`", e->buf[ws - 1])) ws--;
    int k = ws;
    while (k > 0 && (e->buf[k - 1] == ' ' || e->buf[k - 1] == '\t')) k--;
    int cmdpos = k == 0 || strchr(";|&(`", e->buf[k - 1]);
    char word[VFS_PATH_MAX];
    int wl = e->pos - ws;
    if (wl >= (int)sizeof word) return;
    /* drop backslashes typed (or inserted) as escapes */
    int o = 0;
    for (int i = ws; i < e->pos; i++) { if (e->buf[i] == '\\' && i + 1 < e->pos) i++; word[o++] = e->buf[i]; }
    word[o] = 0;
    struct cands c = {0};
    const char *slash = strrchr(word, '/');
    const char *base = slash ? slash + 1 : word;
    if (cmdpos && !slash) {
        size_t bl = strlen(word);
        for (int i = 0; i < sh_builtin_count(); i++)
            if (!strncmp(sh_builtin_at(i)->name, word, bl)) cand_add(&c, sh_builtin_at(i)->name, 0);
        for (struct sh_func *f = e->sh->funcs; f; f = f->next) if (!strncmp(f->name, word, bl)) cand_add(&c, f->name, 0);
        for (struct sh_alias *a = e->sh->aliases; a; a = a->next) if (!strncmp(a->name, word, bl)) cand_add(&c, a->name, 0);
        const char *path = sh_getvar(e->sh, "PATH");
        if (!path) path = "/bin:/usr/bin";
        for (const char *s = path; ; ) {
            const char *cl = strchr(s, ':');
            int l = cl ? (int)(cl - s) : (int)strlen(s);
            char dir[VFS_PATH_MAX];
            ksnprintf(dir, sizeof dir, "%.*s", l ? l : 1, l ? s : ".");
            list_dir(&c, dir, word, 1);
            if (!cl) break;
            s = cl + 1;
        }
    } else {
        char dir[VFS_PATH_MAX];
        if (slash) {
            int dl = (int)(slash - word);
            if (word[0] == '~') {
                const char *home = sh_getvar(e->sh, "HOME");
                ksnprintf(dir, sizeof dir, "%s%.*s", home ? home : "", dl - 1, word + 1);
            } else ksnprintf(dir, sizeof dir, "%.*s", dl ? dl : 1, dl ? word : "/");
        } else strlcpy(dir, ".", sizeof dir);
        list_dir(&c, dir, base, 0);
    }
    if (!c.n) { bw_ch(&e->out, 7); bw_flush(&e->out); kmfree(c.v); return; }
    /* longest common prefix */
    size_t bl = strlen(base), lcp = strlen(c.v[0]);
    for (int i = 1; i < c.n; i++) {
        size_t m = 0;
        while (m < lcp && c.v[i][m] == c.v[0][m]) m++;
        lcp = m;
    }
    char add[VFS_PATH_MAX];
    int al = 0;
    for (size_t i = bl; i < lcp && al < (int)sizeof add - 3; i++) {
        char ch = c.v[0][i];
        if (strchr(" \t\\'\"$`&|;<>()*?[]#~", ch)) add[al++] = '\\';
        add[al++] = ch;
    }
    if (c.n == 1) add[al++] = c.isdir[0] ? '/' : ' ';
    if (al) { insert(e, add, al); e->tabs = 0; refresh(e); }
    else if (++e->tabs >= 2) {
        /* list the candidates below and redraw */
        kqsort(c.v, (size_t)c.n, sizeof(char *), cmp_s);
        int maxw = 0;
        for (int i = 0; i < c.n; i++) { int l = (int)strlen(c.v[i]) + 2; if (l > maxw) maxw = l; }
        int per = e->cols / maxw;
        if (per < 1) per = 1;
        int savepos = e->pos;
        e->pos = e->len;
        refresh(e);
        bw_str(&e->out, "\r\n");
        for (int i = 0; i < c.n; i++) {
            bw_printf(&e->out, "%-*s", maxw, c.v[i]);
            if (i % per == per - 1 || i == c.n - 1) bw_str(&e->out, "\r\n");
        }
        e->row = 0;
        e->pos = savepos;
        refresh(e);
    } else { bw_ch(&e->out, 7); bw_flush(&e->out); }
    for (int i = 0; i < c.n; i++) kmfree(c.v[i]);
    kmfree(c.v);
}

/* plain reading (no tty editing): one line, without the newline */
/* bytes typed ahead: the line editor reads up to 64 bytes at once,
 * and what came after the newline (the next command line, sent before this
 * one ended) was thrown away; it is kept here for the shell's next line */
static char ahead[64];
static int ahead_n;
static struct sh *ahead_sh;
static int ahead_take(struct sh *sh, char *buf, int max)
{
    if (ahead_sh != sh || ahead_n <= 0) return 0;
    int k = ahead_n < max ? ahead_n : max;
    memcpy(buf, ahead, (size_t)k);
    memmove(ahead, ahead + k, (size_t)(ahead_n - k));
    ahead_n -= k;
    return k;
}
static int read_plain(struct sh *sh, const char *prompt, char **out)
{
    out_str(2, prompt);
    struct sbuf b = {0};
    for (;;) {
        char c;
        ssize_t n;
        /* a signal the shell does not act on (SIGCHLD from the job
         * just ended) restarts the read, as the line editor does; returning -2
         * threw away what was typed so far (the COM2 test console lost the
         * start of the next command line when its read was interrupted) */
        if (ahead_take(sh, &c, 1)) n = 1;
        else do n = p_read(0, &c, 1); while (n == -EINTR && !p_signal_pending());
        if (n == -EINTR) { kmfree(b.s); return -2; }
        if (n <= 0) { if (!b.n) { kmfree(b.s); return -1; } break; }
        if (c == '\n') break;
        sb_ch(&b, c);
    }
    *out = sb_take(&b);
    return (int)strlen(*out);
}
int sh_readline(struct sh *sh, const char *prompt, char **out, int continuation)
{
    (void)continuation;
    struct p_termios saved, raw;
    *out = 0;
    if (sh->tty_fd < 0 || p_tcgetattr(0, &saved) || !(saved.flags & P_ECHO)) return read_plain(sh, prompt, out);
    raw = saved;
    raw.flags &= ~(uint32_t)(P_ICANON | P_ECHO | P_ISIG | P_ICRNL);
    raw.vmin = 1;
    raw.vtime = 0;
    p_tcsetattr(0, &raw);
    struct ed *e = kzalloc(sizeof *e);
    if (!e) { p_tcsetattr(0, &saved); return -1; }
    e->sh = sh;
    e->prompt = prompt;
    e->plen = disp_width(prompt, (int)strlen(prompt));
    e->out.fd = 1;
    int rows, cols;
    e->cols = p_winsize(0, &rows, &cols) == 0 && cols > 0 ? cols : 80;
    e->hidx = sh->nhist;
    refresh(e);
    int result = 0;
    char in[64];
    int il = 0, ip = 0;
#define GETC(c) do { \
        if (ip >= il) { \
            ssize_t r_; \
            r_ = ahead_take(sh, in, (int)sizeof in); \
            if (!r_) do r_ = p_read(0, in, sizeof in); while (r_ == -EINTR && !p_signal_pending()); \
            if (r_ <= 0) { result = -1; goto done; } \
            il = (int)r_; ip = 0; \
        } \
        c = (uint8_t)in[ip++]; } while (0)
    for (;;) {
        int c;
        GETC(c);
        if (c != 9) e->tabs = 0;
        switch (c) {
        case '\r': case '\n':
            e->pos = e->len;
            refresh(e);
            bw_str(&e->out, "\r\n");
            bw_flush(&e->out);
            result = e->len;
            goto done;
        case 3:
            e->pos = e->len;
            refresh(e);
            bw_str(&e->out, "^C\r\n");
            bw_flush(&e->out);
            result = -2;
            goto done;
        case 4:
            if (!e->len) { result = -1; goto done; }
            delete_range(e, e->pos, next_char(e, e->pos));
            break;
        case 127: case 8:
            delete_range(e, prev_char(e, e->pos), e->pos);
            break;
        case 1: e->pos = 0; break;
        case 5: e->pos = e->len; break;
        case 2: e->pos = prev_char(e, e->pos); break;
        case 6: e->pos = next_char(e, e->pos); break;
        case 11: e->len = e->pos; break;
        case 21: delete_range(e, 0, e->pos); break;
        case 23: delete_range(e, word_left(e, e->pos), e->pos); break;
        case 12: bw_str(&e->out, "\033[H\033[2J"); e->row = 0; break;
        case 9: complete(e); continue;
        case 16: goto hist_up;
        case 14: goto hist_down;
        case 27: {
            int d;
            GETC(d);
            if (d == 'b') { e->pos = word_left(e, e->pos); break; }
            if (d == 'f') { e->pos = word_right(e, e->pos); break; }
            if (d != '[' && d != 'O') break;
            int num = 0, p2 = 0, semi = 0, f;
            GETC(f);
            while (k_isdigit(f) || f == ';') {
                if (f == ';') semi = 1;
                else if (semi) p2 = p2 * 10 + (f - '0');
                else num = num * 10 + (f - '0');
                GETC(f);
            }
            int ctrl = p2 == 5;
            switch (f) {
            case 'A': goto hist_up;
            case 'B': goto hist_down;
            case 'C': e->pos = ctrl ? word_right(e, e->pos) : next_char(e, e->pos); break;
            case 'D': e->pos = ctrl ? word_left(e, e->pos) : prev_char(e, e->pos); break;
            case 'H': e->pos = 0; break;
            case 'F': e->pos = e->len; break;
            case '~':
                if (num == 1 || num == 7) e->pos = 0;
                else if (num == 4 || num == 8) e->pos = e->len;
                else if (num == 3) delete_range(e, e->pos, next_char(e, e->pos));
                break;
            }
            break; }
        default:
            if (c >= 0x20) { char ch = (char)c; insert(e, &ch, 1); }
            /* a UTF-8 sequence arrives byte by byte; refresh once it is whole */
            if (c >= 0x80 && ip < il && ((uint8_t)in[ip] & 0xC0) == 0x80) continue;
            break;
        }
        refresh(e);
        continue;
    hist_up:
        if (e->hidx > 0) {
            if (e->hidx == sh->nhist) { kmfree(e->saved); e->buf[e->len] = 0; e->saved = kstrdup(e->buf); }
            e->hidx--;
            set_line(e, sh->hist[e->hidx]);
        }
        refresh(e);
        continue;
    hist_down:
        if (e->hidx < sh->nhist) {
            e->hidx++;
            set_line(e, e->hidx == sh->nhist ? (e->saved ? e->saved : "") : sh->hist[e->hidx]);
        }
        refresh(e);
        continue;
    }
done:
    if (result >= 0 && ip < il && ahead_n + (il - ip) <= (int)sizeof ahead) {   /* typed ahead: keep it */
        if (ahead_sh != sh) { ahead_sh = sh; ahead_n = 0; }
        memmove(ahead + (il - ip), ahead, (size_t)ahead_n);
        memcpy(ahead, in + ip, (size_t)(il - ip));
        ahead_n += il - ip;
    }
    p_tcsetattr(0, &saved);
    if (result >= 0) { e->buf[e->len] = 0; *out = kstrdup(e->buf); }
    kmfree(e->saved);
    kmfree(e);
    return result;
#undef GETC
}
