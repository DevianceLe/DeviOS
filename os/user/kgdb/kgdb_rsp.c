/* kgdb_rsp.c -- gdb's remote serial protocol for the kernel debugger (kgdb.h).
 *
 * All-stop as gdb sees it: after a stop reply gdb thinks every thread stopped, though only the tasks the add-on
 * stopped really did; the rest of the kernel runs on (registers of a sleeping task are those it switched away
 * with, a running one's are unknown: gdb shows <unavailable>).  Threads are the kernel's tasks, gdb's thread id is
 * the task id + 1 (0 means "any" to gdb).  The registers come in gdb's amd64 order (rax rbx rcx rdx rsi rdi rbp rsp
 * r8-r15 rip eflags cs ss ds es fs gs); the rest are unavailable.  Breakpoints are Z0 only; hardware breakpoints
 * and watchpoints are not offered (KVM takes the debug registers over).  The add-ons are gdb's shared libraries
 * (qXfer:libraries), their files and a symbol file of the core come over vFile (/kgdb/mod/NAME.ko, /kgdb/core.elf). */
#include "kgdb.h"

#define MAXT 2048
struct thr { int tid; char state; char flags[8]; char name[40]; };

#define KG_FILES 128                    /* files gdb holds open over vFile: the core and every add-on (about 40) */
static struct {
    int fd;
    int noack;
    int gtid, ctid;                     /* Hg, Hc: gdb's choice (task ids; -1 any) */
    int running;                        /* gdb waits for a stop reply */
    int step_tid;                       /* the task gdb stepped, -1 none */
    int told[64]; int ntold;            /* stopped tasks gdb has heard of (they are resumed by name) */
    struct { int tid; int step; uint64_t addr; } q[64]; int nq;   /* stops gdb has not heard of yet */
    uint64_t bps[256]; int nbps;        /* what gdb put in: out again when it goes */
    int errmsg;                         /* gdb takes "E.text" */
    uint32_t mods_sig;                  /* /proc/modules as last told (library:; in a stop reply when it changed) */
    char in[KGDB_PKT * 2 + 64]; int nin;
    struct thr *thr; int nthr;
    uint8_t *core; size_t ncore;        /* /kgdb/core.elf, made at the first open */
    struct { int used; uint8_t *data; size_t len; } files[KG_FILES];   /* gdb keeps every symbol file open: the core and each add-on */
    const char *peer;
    uint64_t last_ping;
} S;

/* ------------------------------------------------------------ packets */
static const char hexd[] = "0123456789abcdef";
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static void send_all(const void *p, size_t n)
{
    const char *b = p;
    while (n) {
        long r = dv_write(S.fd, b, n);
        if (r == -EINTR || r == -EAGAIN) { dv_sleep_ms(1); continue; }
        if (r <= 0) return;
        b += r;
        n -= (size_t)r;
    }
}
/* one packet; data may hold any byte (binary replies: escaped here) */
static void put_pkt(const char *d, size_t n)
{
    static char out[KGDB_PKT * 2 + 16];
    size_t k = 0;
    uint8_t sum = 0;
    out[k++] = '$';
    for (size_t i = 0; i < n && k < sizeof out - 8; i++) {
        char c = d[i];
        if (c == '$' || c == '#' || c == '}' || c == '*') {
            out[k++] = '}';
            sum = (uint8_t)(sum + '}');
            c = (char)(c ^ 0x20);
        }
        out[k++] = c;
        sum = (uint8_t)(sum + (uint8_t)c);
    }
    out[k++] = '#';
    out[k++] = hexd[sum >> 4];
    out[k++] = hexd[sum & 15];
    send_all(out, k);
}
static void put_str(const char *s) { put_pkt(s, strlen(s)); }
static void put_fmt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void put_fmt(const char *fmt, ...)
{
    char b[512];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    put_str(b);
}
static void put_err(int e, const char *why)
{
    if (S.errmsg && why && *why) {
        char b[300];
        ksnprintf(b, sizeof b, "E.%s", why);
        put_str(b);
    } else put_fmt("E%02x", e < 0 ? -e & 0xFF : e & 0xFF);
}
/* a line for gdb's console (only while gdb waits for a stop reply, or for monitor) */
static void console(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void console(const char *fmt, ...)
{
    static char b[8192];
    char o[1100];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    for (size_t i = 0; b[i];) {                          /* a long text in several packets */
        size_t k = 0;
        o[k++] = 'O';
        for (; b[i] && k < sizeof o - 3; i++) { o[k++] = hexd[(uint8_t)b[i] >> 4]; o[k++] = hexd[b[i] & 15]; }
        put_pkt(o, k);
    }
}

/* ------------------------------------------------------------ the kernel's side */
static int kc(char **ans, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int kc(char **ans, const char *fmt, ...)
{
    char b[1100];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    char *a = 0;
    int rc = kc_cmd(b, &a);
    S.last_ping = clock_ms();
    if (ans) *ans = a;
    else kmfree(a);
    return rc;
}
static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == ' ')) s[--n] = 0;
}

static void load_threads(void)
{
    char *a = 0;
    if (!S.thr) S.thr = kmalloc(sizeof *S.thr * MAXT);
    S.nthr = 0;
    if (!S.thr || kc(&a, "threads") || !a) { kmfree(a); return; }
    for (char *l = a; *l && S.nthr < MAXT;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *q;
        struct thr *t = &S.thr[S.nthr];
        t->tid = (int)kstrtol(l, &q, 10);
        while (*q == ' ') q++;
        t->state = *q ? *q++ : '?';
        while (*q == ' ') q++;
        int k = 0;
        while (*q && *q != '\t' && *q != ' ' && k < 7) t->flags[k++] = *q++;
        t->flags[k] = 0;
        while (*q && *q != '\t') q++;
        if (*q == '\t') q++;
        strlcpy(t->name, q, sizeof t->name);
        if (l[0] >= '0' && l[0] <= '9') S.nthr++;
        if (!e) break;
        l = e + 1;
    }
    kmfree(a);
}
static struct thr *thread_of(int tid)
{
    for (int i = 0; i < S.nthr; i++)
        if (S.thr[i].tid == tid) return &S.thr[i];
    return 0;
}

/* 24 registers and which are known: 0, or -errno */
static int get_regs(int tid, uint64_t *v, uint32_t *avail)
{
    char *a = 0, *q;
    int rc = kc(&a, "regs %x", tid);
    *avail = 0;
    if (rc || !a) { kmfree(a); return rc ? rc : -ENOMEM; }
    *avail = (uint32_t)kstrtoull(a, &q, 16);
    for (int i = 0; i < 24; i++) v[i] = kstrtoull(q, &q, 16);
    kmfree(a);
    return 0;
}

/* the task gdb means: Hg's, else the one it heard stopped last, else the main loop */
static int cur_tid(void)
{
    if (S.gtid >= 0) return S.gtid;
    if (S.ntold) return S.told[S.ntold - 1];
    return 0;
}

/* ------------------------------------------------------------ stops */
static int told_has(int tid)
{
    for (int i = 0; i < S.ntold; i++)
        if (S.told[i] == tid) return 1;
    return 0;
}
static int queued(int tid)
{
    for (int i = 0; i < S.nq; i++)
        if (S.q[i].tid == tid) return 1;
    return 0;
}

static uint32_t modules_sig(void)
{
    char *m = kc_file("/proc/modules");
    uint32_t h = 2166136261u;
    for (char *p = m; p && *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    kmfree(m);
    return h;
}

/* what the add-on has: stops into the queue, the rest to gdb's console (while it waits) */
static void poll_events(void)
{
    char *a = 0;
    if (kc(&a, "events") || !a) { kmfree(a); return; }
    for (char *l = a; *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char w[5][40] = { { 0 } };
        int k = 0;
        for (char *p = l; *p && k < 5;) {
            while (*p == ' ') p++;
            int j = 0;
            while (*p && *p != ' ' && j < 39) w[k][j++] = *p++;
            w[k][j] = 0;
            while (*p && *p != ' ') p++;
            if (j) k++;
        }
        if (!strcmp(w[0], "stop") && k >= 4) {
            int tid = (int)kstrtol(w[1], 0, 10);
            if (!told_has(tid) && !queued(tid) && S.nq < 64) {
                S.q[S.nq].tid = tid;
                S.q[S.nq].step = !strcmp(w[2], "step");
                S.q[S.nq].addr = kstrtoull(w[3], 0, 16);
                S.nq++;
            }
        } else if (!strcmp(w[0], "removed") && S.running)
            console("kgdb: breakpoint at 0x%s taken out (%s)\n", w[1], w[2]);
        else if (!strcmp(w[0], "left") && S.running)
            console("kgdb: task %s went on from 0x%s without the debugger (it was told to stop waiting)\n", w[1], w[2]);
        else if (!strcmp(w[0], "ranon") && S.running) {
            console("kgdb: the step of task %s ended at 0x%s, where a task may not stop (%s): it runs on\n", w[1], w[2], w[3]);
            if (S.step_tid == (int)kstrtol(w[1], 0, 10)) S.step_tid = -1;
        }
        if (!e) break;
        l = e + 1;
    }
    kmfree(a);
}

static void stop_reply(int sig, int tid, int swbreak)
{
    char b[120];
    int k = ksnprintf(b, sizeof b, "T%02xthread:%x;", sig, tid + 1);
    if (swbreak) k += ksnprintf(b + k, sizeof b - (size_t)k, "swbreak:;");
    uint32_t sig2 = modules_sig();
    if (sig2 != S.mods_sig) {
        S.mods_sig = sig2;
        k += ksnprintf(b + k, sizeof b - (size_t)k, "library:;");
    }
    S.gtid = S.ctid = -1;
    put_str(b);
}

/* the first queued stop to gdb: 1 told, 0 none */
static int report_queued(void)
{
    if (!S.nq) return 0;
    int i = 0;
    for (int j = 0; j < S.nq; j++)
        if (S.q[j].tid == S.step_tid) i = j;            /* the step gdb waits for first */
    int tid = S.q[i].tid, step = S.q[i].step;
    for (int j = i + 1; j < S.nq; j++) S.q[j - 1] = S.q[j];
    S.nq--;
    if (S.ntold < 64) S.told[S.ntold++] = tid;
    S.running = 0;
    S.step_tid = -1;
    stop_reply(5, tid, !step);
    S.gtid = tid;
    return 1;
}

/* a task to show when nothing stopped (gdb's ?, Ctrl-C): a sleeping one has registers, else the main loop */
static int some_task(void)
{
    load_threads();
    for (int i = 0; i < S.nthr; i++)
        if (S.thr[i].tid > 0 && S.thr[i].state == 'S' && !strchr(S.thr[i].flags, 'r') && !strchr(S.thr[i].flags, 'd'))
            return S.thr[i].tid;
    return 0;
}

/* go on: every stopped task gdb heard of; step: one of them (or any task gdb names) one instruction */
static void resume(int step)
{
    if (step >= 0 && !told_has(step)) {                 /* only a task the debugger stopped can step */
        console("kgdb: task %d is not stopped by the debugger: it cannot step (it runs on its own)\n", step);
        S.running = 0;
        stop_reply(2, step, 0);
        S.gtid = step;
        return;
    }
    S.step_tid = step;
    if (step >= 0) kc(0, "resume %d -2", step);
    for (int i = 0; i < S.ntold; i++)
        if (S.told[i] != step) kc(0, "resume -1 %d", S.told[i]);
    S.ntold = 0;
    S.running = 1;
    if (S.nq) report_queued();                          /* someone already waits: gdb hears at once */
}

/* ------------------------------------------------------------ files gdb reads over vFile */
/* gdb 16's solib-target looks a loaded section's address up by its place among all of the file's sections, not among the
 * loaded ones: a section that is not loaded before the last loaded one (update.ko's .note.dvnopatch, btusb.ko's .comment
 * before its loaded .note.gnu.property) sends it past the end of the list, and Alpine's gdb aborts on the assertion.  So
 * what gdb sees has each such section loaded with size 0 (no address of its own), in the file it reads (gdb_fix) and
 * in the library list (libraries_xml), both by gdb_moved, from the same section table */
static int gdb_bfd_type(uint32_t t) { return t != 0 && t != 2 && t != 3 && t != 4 && t != 9 && t != 17 && t != 18; }
static int gdb_last_alloc(const uint8_t *sh, unsigned nsh)
{
    int last = 0;
    for (unsigned k = 1; k < nsh; k++)
        if (*(const uint64_t *)(sh + 64 * k + 0x08) & 2) last = (int)k;
    return last;
}
static int gdb_moved(const uint8_t *sh, unsigned k, int last)
{
    return (int)k < last && !(*(const uint64_t *)(sh + 64 * k + 0x08) & 2) && gdb_bfd_type(*(const uint32_t *)(sh + 64 * k + 0x04));
}
static void gdb_fix(uint8_t *f, size_t len)
{
    if (len < 64 || memcmp(f, "\177ELF", 4) || f[4] != 2) return;
    uint64_t shoff = *(const uint64_t *)(f + 0x28);
    unsigned nsh = *(const uint16_t *)(f + 0x3C);
    if (!nsh || shoff > len || (uint64_t)nsh * 64 > len - shoff) return;
    uint8_t *sh = f + shoff;
    int last = gdb_last_alloc(sh, nsh);
    for (unsigned k = 1; k < nsh; k++)
        if (gdb_moved(sh, k, last)) {
            *(uint64_t *)(sh + 64 * k + 0x08) |= 2;
            *(uint64_t *)(sh + 64 * k + 0x20) = 0;
        }
}
/* an add-on's section table, read from its file in the kernel (modfile): *nsh headers of 64 bytes, or 0 */
static uint8_t *mod_shdrs(const char *name, unsigned *nsh)
{
    char *a = 0, *q;
    uint8_t eh[64];
    *nsh = 0;
    if (kc(&a, "modfile %s 0 40", name) || !a) { kmfree(a); return 0; }
    kstrtoull(a, &q, 16);
    if (*q == ' ') q++;
    for (int i = 0; i < 64; i++) {
        if (hexv(q[2 * i]) < 0 || hexv(q[2 * i + 1]) < 0) { kmfree(a); return 0; }
        eh[i] = (uint8_t)(hexv(q[2 * i]) << 4 | hexv(q[2 * i + 1]));
    }
    kmfree(a);
    if (memcmp(eh, "\177ELF", 4) || eh[4] != 2) return 0;
    uint64_t shoff = *(const uint64_t *)(eh + 0x28);
    unsigned n = *(const uint16_t *)(eh + 0x3C);
    size_t want = (size_t)n * 64, got = 0;
    uint8_t *sh = n ? kmalloc(want) : 0;
    if (!sh) return 0;
    while (got < want) {
        size_t ask = want - got > 32768 ? 32768 : want - got;
        a = 0;
        if (kc(&a, "modfile %s %llx %x", name, (unsigned long long)(shoff + got), (unsigned)ask) || !a) { kmfree(a); kmfree(sh); return 0; }
        kstrtoull(a, &q, 16);
        if (*q == ' ') q++;
        size_t i = 0;
        while (i < ask && hexv(q[2 * i]) >= 0 && hexv(q[2 * i + 1]) >= 0) { sh[got + i] = (uint8_t)(hexv(q[2 * i]) << 4 | hexv(q[2 * i + 1])); i++; }
        kmfree(a);
        if (!i) { kmfree(sh); return 0; }
        got += i;
    }
    *nsh = n;
    return sh;
}
static int file_open(const char *path)
{
    uint8_t *data = 0;
    size_t len = 0;
    if (!strcmp(path, "/kgdb/core.elf")) {
        if (!S.core) {
            char *ks = kc_file("/proc/ksyms");
            if (ks) S.core = kg_core_elf(ks, &S.ncore);
            kmfree(ks);
        }
        if (!S.core) return -ENOENT;
        data = S.core;
        len = S.ncore;
    } else if (!strncmp(path, "/kgdb/mod/", 10)) {
        char name[64];
        strlcpy(name, path + 10, sizeof name);
        char *dot = strstr(name, ".ko");
        if (!dot || dot[3]) return -ENOENT;
        *dot = 0;
        uint64_t off = 0, total = ~0ull;
        while (off < total) {
            char *a = 0, *q;
            if (kc(&a, "modfile %s %llx %x", name, (unsigned long long)off, 65536) || !a) { kmfree(a); kmfree(data); return -ENOENT; }
            total = kstrtoull(a, &q, 16);
            if (*q == ' ') q++;
            if (!data) {
                if (total > (64u << 20) || !(data = kmalloc(total ? total : 1))) { kmfree(a); return -ENOMEM; }
            }
            size_t got = 0;
            while (hexv(q[2 * got]) >= 0 && hexv(q[2 * got + 1]) >= 0 && off + got < total) {
                data[off + got] = (uint8_t)(hexv(q[2 * got]) << 4 | hexv(q[2 * got + 1]));
                got++;
            }
            kmfree(a);
            if (!got) break;
            off += got;
        }
        len = (size_t)off;
        gdb_fix(data, len);
    } else return -ENOENT;
    for (int i = 0; i < KG_FILES; i++)
        if (!S.files[i].used) {
            S.files[i].used = 1;
            S.files[i].data = data;
            S.files[i].len = len;
            return i + 3;
        }
    if (data != S.core) kmfree(data);
    return -EMFILE;
}
static void file_close(int fd)
{
    if (fd < 3 || fd >= 3 + KG_FILES || !S.files[fd - 3].used) return;
    if (S.files[fd - 3].data != S.core) kmfree(S.files[fd - 3].data);
    S.files[fd - 3].used = 0;
}

static void vfile(char *p)
{
    if (!strncmp(p, "setfs:", 6)) { put_str("F0"); return; }
    if (!strncmp(p, "open:", 5)) {
        char path[256];
        int k = 0;
        char *h = p + 5;
        while (hexv(h[0]) >= 0 && hexv(h[1]) >= 0 && k < 255) { path[k++] = (char)(hexv(h[0]) << 4 | hexv(h[1])); h += 2; }
        path[k] = 0;
        int fd = file_open(path);
        if (fd < 0) put_fmt("F-1,%x", fd == -ENOENT ? 2 : fd == -EMFILE ? 24 : 12);
        else put_fmt("F%x", fd);
        return;
    }
    if (!strncmp(p, "close:", 6)) { file_close((int)kstrtol(p + 6, 0, 16)); put_str("F0"); return; }
    if (!strncmp(p, "pread:", 6) || !strncmp(p, "fstat:", 6)) {
        char *q;
        int fd = (int)kstrtoull(p + 6, &q, 16);
        if (fd < 3 || fd >= 3 + KG_FILES || !S.files[fd - 3].used) { put_str("F-1,9"); return; }
        uint8_t *d = S.files[fd - 3].data;
        size_t len = S.files[fd - 3].len;
        static char b[KGDB_PKT + 64];
        if (p[0] == 'f') {                               /* gdb's struct stat: big-endian, 64 bytes */
            uint8_t st[64];
            memset(st, 0, sizeof st);
            st[10] = 0x81; st[11] = 0xA4;                /* st_mode 0100644 */
            st[15] = 1;                                  /* st_nlink */
            for (int i = 0; i < 8; i++) st[28 + i] = (uint8_t)((uint64_t)len >> (56 - 8 * i));
            st[43] = 0x10;                               /* st_blksize 4096 */
            int k = ksnprintf(b, sizeof b, "F%x;", 64);
            memcpy(b + k, st, 64);
            put_pkt(b, (size_t)k + 64);
            return;
        }
        uint64_t count = kstrtoull(q + 1, &q, 16), off = kstrtoull(q + 1, &q, 16);
        if (count > KGDB_PKT / 2 - 32) count = KGDB_PKT / 2 - 32;     /* escapes may double it */
        if (off > len) off = len;
        if (count > len - off) count = len - off;
        int k = ksnprintf(b, sizeof b, "F%llx;", (unsigned long long)count);
        memcpy(b + k, d + off, (size_t)count);
        put_pkt(b, (size_t)k + (size_t)count);
        return;
    }
    put_str("");
}

/* ------------------------------------------------------------ qXfer */
static void xfer_reply(const char *doc, size_t len, char *args)
{
    char *q;
    uint64_t off = kstrtoull(args, &q, 16), n = kstrtoull(q + 1, &q, 16);
    static char b[KGDB_PKT + 8];
    if (n > KGDB_PKT / 2 - 8) n = KGDB_PKT / 2 - 8;
    if (off >= len) { put_str("l"); return; }
    if (n >= len - off) { n = len - off; b[0] = 'l'; }
    else b[0] = 'm';
    memcpy(b + 1, doc + off, (size_t)n);
    put_pkt(b, (size_t)n + 1);
}

static char *libraries_xml(size_t *len)
{
    char *mods = kc_file("/proc/modules");
    size_t cap = 65536, k = 0;
    char *x = kmalloc(cap);
    if (!x) { kmfree(mods); return 0; }
    k += (size_t)ksnprintf(x + k, cap - k, "<library-list>\n");
    for (char *l = mods; l && *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char name[64], state[16];
        int i = 0;
        while (l[i] && l[i] != ' ' && i < 63) { name[i] = l[i]; i++; }
        name[i] = 0;
        /* name size users deps state ... */
        char *p = l;
        for (int f = 0; f < 4 && p; f++) { p = strchr(p, ' '); if (p) p++; }
        i = 0;
        while (p && p[i] && p[i] != ' ' && i < 15) { state[i] = p[i]; i++; }
        state[i] = 0;
        char *secs = 0;
        if (!strcmp(state, "Live") && !kc(&secs, "sections %s", name) && secs && *secs) {
            if (k + 4096 > cap) {
                char *nx = krealloc(x, cap *= 2);
                if (!nx) { kmfree(secs); break; }
                x = nx;
            }
            k += (size_t)ksnprintf(x + k, cap - k, "  <library name=\"/kgdb/mod/%s.ko\">", name);
            unsigned nsh = 0;
            uint8_t *sh = mod_shdrs(name, &nsh);
            int last = sh ? gdb_last_alloc(sh, nsh) : 0;
            unsigned next = 1;                              /* the file's next section header (gdb_moved ones go in before) */
            uint64_t base = 0;
            for (char *s = secs; *s;) {
                char *se = strchr(s, '\n');
                if (se) *se = 0;
                char *q;
                unsigned idx = (unsigned)kstrtoull(s, &q, 10);
                kstrtoull(q, &q, 16);                       /* flags */
                uint64_t addr = kstrtoull(q, &q, 16);
                if (!base) base = addr;
                for (; sh && next < idx && next < nsh; next++)
                    if (gdb_moved(sh, next, last)) {
                        if (k + 64 > cap) { char *nx = krealloc(x, cap *= 2); if (!nx) break; x = nx; }
                        k += (size_t)ksnprintf(x + k, cap - k, "<section address=\"0x%llx\"/>", (unsigned long long)base);
                    }
                next = idx + 1;
                if (k + 64 > cap) {
                    char *nx = krealloc(x, cap *= 2);
                    if (!nx) break;
                    x = nx;
                }
                k += (size_t)ksnprintf(x + k, cap - k, "<section address=\"0x%llx\"/>", (unsigned long long)addr);
                if (!se) break;
                s = se + 1;
            }
            kmfree(sh);
            k += (size_t)ksnprintf(x + k, cap - k, "</library>\n");
        }
        kmfree(secs);
        if (!e) break;
        l = e + 1;
    }
    k += (size_t)ksnprintf(x + k, cap - k, "</library-list>\n");
    kmfree(mods);
    *len = k;
    return x;
}

/* ------------------------------------------------------------ monitor */
static void monitor(const char *cmd)
{
    char *a = 0;
    if (!strcmp(cmd, "status") || !strcmp(cmd, "hits")) {
        kc(&a, "%s", cmd);
        if (a && !strcmp(cmd, "hits"))
            console("address hits stops passed where (why passed)\n");
        for (char *l = a; l && *l;) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            console("%s\n", l);
            if (!e) break;
            l = e + 1;
        }
        kmfree(a);
        put_str("OK");
        return;
    }
    if (!strcmp(cmd, "force on") || !strcmp(cmd, "force off")) {
        kc(0, "%s", cmd);
        console("tasks %s stop where a spinlock may be held\n", cmd[7] == 'n' ? "now also" : "no longer");
        put_str("OK");
        return;
    }
    if (!strcmp(cmd, "symbols")) {
        /* gdb loads the add-ons itself (info sharedlibrary); for a gdb that reads them from files on its own machine */
        char *mods = kc_file("/proc/modules");
        for (char *l = mods; l && *l;) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            char name[64];
            int i = 0;
            while (l[i] && l[i] != ' ' && i < 63) { name[i] = l[i]; i++; }
            name[i] = 0;
            char *secs = 0, line[1024];
            if (!kc(&secs, "sections %s", name) && secs) {
                int k = ksnprintf(line, sizeof line, "add-symbol-file %s.ko", name);
                for (char *s = secs; *s;) {
                    char *se = strchr(s, '\n');
                    if (se) *se = 0;
                    char *q, sn[64];
                    kstrtoull(s, &q, 10);
                    uint64_t fl = kstrtoull(q, &q, 16), addr = kstrtoull(q, &q, 16), size = kstrtoull(q, &q, 16);
                    while (*q == ' ') q++;
                    strlcpy(sn, q, sizeof sn);
                    if (size && (fl & 2) && k < (int)sizeof line - 80)
                        k += ksnprintf(line + k, sizeof line - (size_t)k, " -s %s 0x%llx", sn, (unsigned long long)addr);
                    if (!se) break;
                    s = se + 1;
                }
                console("%s\n", line);
            }
            kmfree(secs);
            if (!e) break;
            l = e + 1;
        }
        kmfree(mods);
        put_str("OK");
        return;
    }
    console("kgdb monitor commands:\n"
            "  status       on or off, breakpoints, stopped tasks, hits that could not stop and why\n");
    console("  hits         every breakpoint: hits, stops, passes and why\n"
            "  force on|off stop also where a spinlock may be held (risky: may hang the machine)\n");
    console("  symbols      add-symbol-file lines for the add-ons\n");
    put_str(!strcmp(cmd, "help") ? "OK" : "OK");
}

/* ------------------------------------------------------------ one packet */
static int parse_thread(const char *p)
{
    if (p[0] == '-' && p[1] == '1') return -1;
    long v = (long)kstrtoull(p, 0, 16);
    return v <= 0 ? -1 : (int)v - 1;
}

static void forget_all(void)
{
    /* gdb leaves: its breakpoints out, every task it held goes on */
    for (int i = 0; i < S.nbps; i++) kc(0, "unbreak %llx", (unsigned long long)S.bps[i]);
    S.nbps = 0;
    poll_events();
    kc(0, "resume -1 -1");
    S.ntold = S.nq = 0;
}

/* 0 go on, 1 the session ends */
static int handle(char *p, size_t n)
{
    char *q;
    p[n] = 0;
    switch (p[0]) {
    case '?': {
        poll_events();
        if (S.nq) { report_queued(); return 0; }
        if (S.ntold) { stop_reply(5, S.told[S.ntold - 1], 0); return 0; }
        int t = some_task();                            /* nothing stopped: a sleeping task to look at */
        stop_reply(0, t, 0);
        S.gtid = t;
        return 0;
    }
    case 'H': {
        int t = parse_thread(p + 2);
        if (p[1] == 'g') S.gtid = t; else S.ctid = t;
        put_str("OK");
        return 0;
    }
    case 'T': {
        int t = parse_thread(p + 1);
        load_threads();
        put_str(t >= 0 && thread_of(t) ? "OK" : "E01");
        return 0;
    }
    case 'g': {
        uint64_t v[24];
        uint32_t av;
        int rc = get_regs(cur_tid(), v, &av);
        if (rc) { put_err(rc, "no such task"); return 0; }
        char b[400];
        int k = 0;
        for (int i = 0; i < 24; i++) {
            int sz = i < 17 ? 8 : 4;
            for (int j = 0; j < sz; j++) {
                if (av & (1u << i)) { uint8_t x = (uint8_t)(v[i] >> (8 * j)); b[k++] = hexd[x >> 4]; b[k++] = hexd[x & 15]; }
                else { b[k++] = 'x'; b[k++] = 'x'; }
            }
        }
        put_pkt(b, (size_t)k);
        return 0;
    }
    case 'G': {
        int tid = cur_tid(), bad = 0;
        uint64_t v[24];
        uint32_t av;
        if (get_regs(tid, v, &av)) { put_str("E01"); return 0; }
        const char *h = p + 1;
        for (int i = 0; i < 18 && strlen(h) >= (size_t)(i < 17 ? 16 : 8); i++) {
            int sz = i < 17 ? 8 : 4;
            uint64_t x = 0;
            int ok = 1;
            for (int j = sz - 1; j >= 0; j--) {
                int a = hexv(h[2 * j]), b = hexv(h[2 * j + 1]);
                if (a < 0 || b < 0) { ok = 0; break; }
                x = x << 8 | (uint64_t)(a << 4 | b);
            }
            h += 2 * sz;
            if (ok && i != 7 && (av & (1u << i)) && x != v[i] && kc(0, "setreg %x %x %llx", tid, i, (unsigned long long)x)) bad = 1;
        }
        put_str(bad ? "E01" : "OK");
        return 0;
    }
    case 'p':
        put_str("");                                     /* every register comes in 'g' */
        return 0;
    case 'P': {
        int r = (int)kstrtoull(p + 1, &q, 16);
        if (*q != '=' || r >= 18 || r == 7) { put_str("E01"); return 0; }
        uint64_t x = 0;
        int sz = r < 17 ? 8 : 4;
        for (int j = sz - 1; j >= 0; j--) {
            int a = hexv(q[1 + 2 * j]), b = hexv(q[2 + 2 * j]);
            if (a < 0 || b < 0) { put_str("E01"); return 0; }
            x = x << 8 | (uint64_t)(a << 4 | b);
        }
        put_str(kc(0, "setreg %x %x %llx", cur_tid(), r, (unsigned long long)x) ? "E01" : "OK");
        return 0;
    }
    case 'm': {
        uint64_t a = kstrtoull(p + 1, &q, 16), len = kstrtoull(q + 1, &q, 16);
        if (len > KGDB_PKT / 2) len = KGDB_PKT / 2;
        static char b[KGDB_PKT + 8];
        size_t k = 0;
        for (uint64_t off = 0; off < len;) {
            uint64_t c = len - off < 2048 ? len - off : 2048;
            char *ans = 0;
            if (kc(&ans, "read %llx %llx", (unsigned long long)(a + off), (unsigned long long)c) || !ans) {
                kmfree(ans);
                break;
            }
            trim(ans);
            size_t al = strlen(ans);
            memcpy(b + k, ans, al);
            k += al;
            kmfree(ans);
            off += c;
        }
        if (!k) put_str("E14");
        else put_pkt(b, k);
        return 0;
    }
    case 'M': {
        uint64_t a = kstrtoull(p + 1, &q, 16), len = kstrtoull(q + 1, &q, 16);
        char *h = strchr(q, ':');
        if (!h || strlen(h + 1) < 2 * len) { put_str("E01"); return 0; }
        h++;
        for (uint64_t off = 0; off < len; off += 480) {
            uint64_t c = len - off < 480 ? len - off : 480;
            char chunk[968];
            memcpy(chunk, h + 2 * off, (size_t)(2 * c));
            chunk[2 * c] = 0;
            if (kc(0, "write %llx %s", (unsigned long long)(a + off), chunk)) { put_str("E14"); return 0; }
        }
        put_str("OK");
        return 0;
    }
    case 'X':
        put_str("");                                     /* binary writes: gdb uses M */
        return 0;
    case 'Z':
    case 'z': {
        if (p[1] != '0') { put_str(""); return 0; }
        uint64_t a = kstrtoull(p + 3, &q, 16);
        if (p[0] == 'Z') {
            char *why = 0;
            int rc = kc(&why, "break %llx", (unsigned long long)a);
            if (rc) {
                if (why) trim(why);
                put_err(rc, why);
                kmfree(why);
                return 0;
            }
            kmfree(why);
            int have = 0;
            for (int i = 0; i < S.nbps; i++) have |= S.bps[i] == a;
            if (!have && S.nbps < 256) S.bps[S.nbps++] = a;
        } else {
            kc(0, "unbreak %llx", (unsigned long long)a);
            for (int i = 0; i < S.nbps; i++)
                if (S.bps[i] == a) { S.bps[i] = S.bps[--S.nbps]; break; }
        }
        put_str("OK");
        return 0;
    }
    case 'c':
    case 'C':
        resume(-1);
        return 0;
    case 's':
    case 'S':
        resume(S.ctid >= 0 ? S.ctid : cur_tid());
        return 0;
    case 'D':
        forget_all();
        put_str("OK");
        return 1;
    case 'k':
        forget_all();
        return 1;
    case 'v':
        if (!strcmp(p, "vCont?")) { put_str("vCont;c;C;s;S"); return 0; }
        if (!strncmp(p, "vCont;", 6)) {
            int step = -1;
            for (char *a = p + 5; a && *a == ';';) {
                char act = a[1];
                char *colon = strchr(a + 1, ':'), *next = strchr(a + 1, ';');
                if ((act == 's' || act == 'S') && step < 0) {
                    if (colon && (!next || colon < next)) step = parse_thread(colon + 1);
                    else step = S.ctid >= 0 ? S.ctid : cur_tid();
                }
                a = next;
            }
            resume(step);
            return 0;
        }
        if (!strncmp(p, "vFile:", 6)) { vfile(p + 6); return 0; }
        if (!strcmp(p, "vMustReplyEmpty")) { put_str(""); return 0; }
        if (!strncmp(p, "vKill", 5)) { forget_all(); put_str("OK"); return 1; }
        put_str("");
        return 0;
    case 'q':
        if (!strncmp(p, "qSupported", 10)) {
            S.errmsg = strstr(p, "error-message+") != 0;
            put_fmt("PacketSize=%x;QStartNoAckMode+;swbreak+;vContSupported+;qXfer:libraries:read+;"
                    "qXfer:exec-file:read+;qXfer:features:read+%s", KGDB_PKT, S.errmsg ? ";error-message+" : "");
            return 0;
        }
        if (!strcmp(p, "qAttached") || !strncmp(p, "qAttached:", 10)) { put_str("1"); return 0; }
        if (!strcmp(p, "qC")) { put_fmt("QC%x", cur_tid() + 1); return 0; }
        if (!strcmp(p, "qfThreadInfo")) {
            load_threads();
            static char b[MAXT * 6 + 8];
            int k = 0;
            b[k++] = 'm';
            for (int i = 0; i < S.nthr && k < KGDB_PKT - 16; i++)   /* (thousands of tasks: gdb sees the first ones) */
                k += ksnprintf(b + k, sizeof b - (size_t)k, "%s%x", i ? "," : "", S.thr[i].tid + 1);
            put_pkt(b, (size_t)k);
            return 0;
        }
        if (!strcmp(p, "qsThreadInfo")) { put_str("l"); return 0; }
        if (!strncmp(p, "qThreadExtraInfo,", 17)) {
            int t = parse_thread(p + 17);
            struct thr *th = thread_of(t);
            if (!th) { load_threads(); th = thread_of(t); }
            char s[96], b[200];
            if (th)
                ksnprintf(s, sizeof s, "%s [%s%s]", th->name, th->state == 'S' ? "sleeping" : th->state == 'R' ? "ready" : "?",
                          strchr(th->flags, 'b') ? ", stopped by the debugger" : strchr(th->flags, 'm') ? ", main loop" :
                          strchr(th->flags, 'd') ? ", the debugger's own" : strchr(th->flags, 'r') ? ", running" : "");
            else strlcpy(s, "gone", sizeof s);
            int k = 0;
            for (int i = 0; s[i] && k < (int)sizeof b - 2; i++) { b[k++] = hexd[(uint8_t)s[i] >> 4]; b[k++] = hexd[s[i] & 15]; }
            put_pkt(b, (size_t)k);
            return 0;
        }
        if (!strncmp(p, "qXfer:exec-file:read:", 21)) {
            char *args = strchr(p + 21, ':');
            static const char exe[] = "/kgdb/core.elf";
            if (!args) { put_str("E01"); return 0; }
            xfer_reply(exe, sizeof exe - 1, args + 1);
            return 0;
        }
        if (!strncmp(p, "qXfer:features:read:target.xml:", 31)) {
            /* the architecture and "no operating system": gdb then takes the add-ons from qXfer:libraries (not from a
             * Linux program's loader) and uses its own amd64 registers */
            static const char tdesc[] = "<?xml version=\"1.0\"?>\n<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
                                        "<target><architecture>i386:x86-64</architecture><osabi>none</osabi></target>\n";
            xfer_reply(tdesc, sizeof tdesc - 1, p + 31);
            return 0;
        }
        if (!strncmp(p, "qXfer:libraries:read::", 22)) {
            size_t len = 0;
            char *x = libraries_xml(&len);
            if (!x) { put_str("E0c"); return 0; }
            S.mods_sig = modules_sig();
            xfer_reply(x, len, p + 22);
            kmfree(x);
            return 0;
        }
        if (!strncmp(p, "qRcmd,", 6)) {
            char cmd[256];
            int k = 0;
            for (char *h = p + 6; hexv(h[0]) >= 0 && hexv(h[1]) >= 0 && k < 255; h += 2) cmd[k++] = (char)(hexv(h[0]) << 4 | hexv(h[1]));
            cmd[k] = 0;
            monitor(cmd);
            return 0;
        }
        if (!strcmp(p, "qSymbol::")) { put_str("OK"); return 0; }
        put_str("");
        return 0;
    case 'Q':
        if (!strcmp(p, "QStartNoAckMode")) { put_str("OK"); S.noack = 1; return 0; }
        put_str("");
        return 0;
    }
    put_str("");
    return 0;
}

/* ------------------------------------------------------------ the session */
int rsp_idle(void)
{
    if (clock_ms() - S.last_ping < 2000) return 0;
    char *a = 0;
    int rc = kc(&a, "ping");
    kmfree(a);
    return rc == -ENOTCONN || rc == -EPERM || rc == -ENOENT ? -1 : 0;
}

void rsp_session(int fd, const char *peer)
{
    S.fd = fd;
    S.noack = 0;
    S.gtid = S.ctid = -1;
    S.running = 0;
    S.step_tid = -1;
    S.ntold = S.nq = S.nbps = S.nin = 0;
    S.errmsg = 0;
    S.peer = peer;
    S.mods_sig = 0;
    for (;;) {
        struct dv_pollfd pf = { fd, DV_POLLIN, 0 };
        int k = dv_poll(&pf, 1, S.running ? 20 : 1000);
        if (k > 0 && (pf.revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR))) {
            if (S.nin >= (int)sizeof S.in - 1) S.nin = 0;
            long r = dv_read(fd, S.in + S.nin, sizeof S.in - 1 - (size_t)S.nin);
            if (r == -EINTR || r == -EAGAIN) continue;
            if (r <= 0) break;                           /* gdb went */
            S.nin += (int)r;
        }
        /* take whole packets out of the buffer */
        int done = 0, used = 0;
        while (used < S.nin && !done) {
            char c = S.in[used];
            if (c == '+' || c == '-') { used++; continue; }
            if (c == 0x03) {                              /* Ctrl-C */
                used++;
                if (S.running) {
                    poll_events();
                    if (!report_queued()) {
                        int t = some_task();
                        S.running = 0;
                        S.step_tid = -1;
                        console("kgdb: nothing stopped: the kernel runs on (task %d shown, it is asleep)\n", t);
                        stop_reply(2, t, 0);
                        S.gtid = t;
                    }
                }
                continue;
            }
            if (c != '$') { used++; continue; }
            int h = -1;
            for (int i = used + 1; i < S.nin; i++)
                if (S.in[i] == '#') { h = i; break; }
            if (h < 0 || h + 2 >= S.nin) break;          /* not all of it yet */
            uint8_t sum = 0;
            static char pk[KGDB_PKT * 2 + 8];
            size_t n = 0;
            for (int i = used + 1; i < h; i++) {
                sum = (uint8_t)(sum + (uint8_t)S.in[i]);
                char d = S.in[i];
                if (d == '}' && i + 1 < h) { i++; sum = (uint8_t)(sum + (uint8_t)S.in[i]); d = (char)(S.in[i] ^ 0x20); }
                if (n < sizeof pk - 1) pk[n++] = d;
            }
            int want = hexv(S.in[h + 1]) << 4 | hexv(S.in[h + 2]);
            used = h + 3;
            if (!S.noack) {
                if (want != sum) { send_all("-", 1); continue; }
                send_all("+", 1);
            }
            if (S.running) continue;                      /* gdb waits: only Ctrl-C counts */
            done = handle(pk, n);
        }
        if (used) { memmove(S.in, S.in + used, (size_t)(S.nin - used)); S.nin -= used; }
        if (done) break;
        if (S.running) {
            poll_events();
            report_queued();
        }
        if (rsp_idle() < 0) {
            if (S.running) console("kgdb: the kernel debugger was turned off\n");
            break;
        }
    }
    forget_all();
    for (int i = 0; i < KG_FILES; i++) file_close(i + 3);
}
