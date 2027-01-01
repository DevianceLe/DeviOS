/* included by kgdb_kern.c
 * with -DKGDB_FAKE).  It answers /proc/kgdb's commands as kgdb.ko does, from:
 *   --fake-elf FILE     a kernel.elf: its sections are the memory (.bss reads as zeros)
 *   --fake-ksyms FILE   /proc/ksyms' text for it ("ADDRESS SIZE KIND KEY")
 *   --fake-mod FILE     an add-on (.ko) "loaded" at 0x3000000, as the loader lays its sections out
 * Four tasks: 0 the main loop (running), 1 "netd" (asleep: registers of its switch), 2 "worker" (it hits the
 * breakpoints, one at a time, 0.2 s after it was let go), 3 "dv-kgdb" (this program).  Nothing here opens a
 * /proc file. */
#include "../../kernel/addons/debug/kgdb_insn.c"

struct region { uint64_t base, size; uint8_t *data; int exec, wr; };
static struct region rg[256];
static int nrg;
static char *f_ksyms, *f_mods;
static uint8_t *f_ko;
static size_t f_kolen;
static char f_modname[64];
static uint64_t *f_kooff;
static int f_konsh;
#define FAKE_MODBASE 0x3000000ull
#define FAKE_STACK   0x7f00000ull
#define FAKE_STKSZ   0x10000ull

static int f_armed;
static struct { uint64_t addr; uint64_t hits; } f_bp[64];
static int f_nbp, f_lastbp = -1;
static struct { int used; int reason; int reported; uint64_t r[24]; } f_park;
static uint64_t f_hit_at;                  /* clock_ms when the worker hits the next breakpoint (0: not let go) */
static uint64_t f_ret1, f_ret2, f_sleep_rip;
static uint32_t f_cmds;

int kc_fake(void) { return 1; }

static uint8_t *loadfile(const char *path, size_t *len)
{
    void *d = 0;
    if (vfs_read_all(path, &d, len, 256u << 20)) { say(2, "dv-kgdb (test build): cannot read %s\n", path); return 0; }
    return d;
}

static struct region *region_of(uint64_t a, uint64_t n)
{
    for (int i = 0; i < nrg; i++)
        if (a >= rg[i].base && a + n <= rg[i].base + rg[i].size && a + n >= a) return &rg[i];
    return 0;
}
static int fmem(uint64_t a, uint8_t *out, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        struct region *r = region_of(a + i, 1);
        if (!r) return -EFAULT;
        out[i] = r->data ? r->data[a + i - r->base] : 0;
    }
    return 0;
}

/* where a function's first call returns to: a return address as a real stack would have it */
static uint64_t ret_in(uint64_t fn, uint64_t size)
{
    for (uint64_t a = fn; a < fn + size;) {
        uint8_t w[16];
        struct kg_insn in;
        if (fmem(a, w, 16) || kg_insn_decode(w, 16, a, &in) <= 0) break;
        a += (uint64_t)in.len;
        if (in.kind & KGI_CALL) return a;
    }
    return fn + 1;
}

int kc_init(int argc, char **argv)
{
    const char *elf = 0, *ks = 0, *ko = 0;
    for (int i = 2; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--fake-elf")) elf = argv[i + 1];
        if (!strcmp(argv[i], "--fake-ksyms")) ks = argv[i + 1];
        if (!strcmp(argv[i], "--fake-mod")) ko = argv[i + 1];
    }
    if (!elf || !ks) { say(2, "dv-kgdb (test build): --fake-elf FILE --fake-ksyms FILE [--fake-mod FILE.ko]\n"); return 2; }
    size_t len;
    uint8_t *e = loadfile(elf, &len);
    if (!e) return 2;
    uint64_t shoff = *(uint64_t *)(e + 0x28);
    int nsh = *(uint16_t *)(e + 0x3C);
    for (int k = 1; k < nsh && nrg < 200; k++) {
        uint8_t *h = e + shoff + 64 * (uint64_t)k;
        uint32_t type = *(uint32_t *)(h + 4);
        uint64_t fl = *(uint64_t *)(h + 8), addr = *(uint64_t *)(h + 16), off = *(uint64_t *)(h + 24), sz = *(uint64_t *)(h + 32);
        if (!(fl & 2) || !addr || !sz) continue;
        rg[nrg].base = addr;
        rg[nrg].size = sz;
        rg[nrg].data = type == 8 ? 0 : e + off;
        rg[nrg].exec = (fl & 4) != 0;
        rg[nrg].wr = type != 8;
        nrg++;
    }
    rg[nrg].base = FAKE_STACK;
    rg[nrg].size = FAKE_STKSZ;
    rg[nrg].data = kzalloc(FAKE_STKSZ);
    rg[nrg].wr = 1;
    nrg++;
    f_ksyms = (char *)loadfile(ks, &len);
    if (!f_ksyms) return 2;
    if (ko) {
        f_ko = loadfile(ko, &f_kolen);
        if (!f_ko) return 2;
        const char *b = strrchr(ko, '/');
        strlcpy(f_modname, b ? b + 1 : ko, sizeof f_modname);
        char *dot = strstr(f_modname, ".ko");
        if (dot) *dot = 0;
        uint64_t mshoff = *(uint64_t *)(f_ko + 0x28);
        f_konsh = *(uint16_t *)(f_ko + 0x3C);
        f_kooff = kzalloc(sizeof(uint64_t) * (size_t)f_konsh);
        uint64_t at = 0;
        for (int k = 1; k < f_konsh; k++) {
            uint8_t *h = f_ko + mshoff + 64 * (uint64_t)k;
            uint32_t type = *(uint32_t *)(h + 4);
            uint64_t fl = *(uint64_t *)(h + 8), off = *(uint64_t *)(h + 24), sz = *(uint64_t *)(h + 32), al = *(uint64_t *)(h + 48);
            f_kooff[k] = ~0ull;
            if (!(fl & 2) || !sz) continue;
            if (al > 1) at = (at + al - 1) & ~(al - 1);
            f_kooff[k] = at;
            if (nrg < 255) {
                rg[nrg].base = FAKE_MODBASE + at;
                rg[nrg].size = sz;
                rg[nrg].data = type == 8 ? 0 : f_ko + off;
                rg[nrg].exec = (fl & 4) != 0;
                rg[nrg].wr = type != 8;
                nrg++;
            }
            at += sz;
        }
        f_mods = kmalloc(256);
        ksnprintf(f_mods, 256, "%s %llu 0 - Live 0x%llx 1.0 - 0 1 \n", f_modname, (unsigned long long)at,
                  (unsigned long long)FAKE_MODBASE);
    } else {
        f_mods = kzalloc(1);
    }
    /* two functions for the worker's stack, one for netd's sleep */
    int found = 0;
    for (char *l = f_ksyms; *l && found < 3;) {
        char *q;
        uint64_t a = kstrtoull(l, &q, 16), sz = kstrtoull(q, &q, 16);
        int kind = (int)kstrtol(q, &q, 10);
        if ((kind & 1) && sz > 64 && region_of(a, sz)) {
            if (found == 0) f_ret1 = ret_in(a, sz);
            else if (found == 1) f_ret2 = ret_in(a, sz);
            else f_sleep_rip = ret_in(a, sz);
            found++;
        }
        char *nl = strchr(l, '\n');
        if (!nl) break;
        l = nl + 1;
    }
    return 0;
}

static void wr64(uint64_t a, uint64_t v)
{
    struct region *r = region_of(a, 8);
    if (r && r->data) memcpy(r->data + (a - r->base), &v, 8);
}

/* the worker comes to breakpoint i */
static void hit(int i)
{
    uint64_t sp = FAKE_STACK + FAKE_STKSZ - 0x200;
    memset(f_park.r, 0, sizeof f_park.r);
    f_park.r[0] = 0x1111;                    /* rax */
    f_park.r[5] = 0x5555;                    /* rdi */
    f_park.r[7] = sp;
    f_park.r[6] = sp + 0x40;                 /* rbp: a frame chain of two callers */
    wr64(sp + 0x40, sp + 0x80);
    wr64(sp + 0x48, f_ret1);
    wr64(sp + 0x80, 0);
    wr64(sp + 0x88, f_ret2);
    f_park.r[16] = f_bp[i].addr;
    f_park.r[17] = 0x246;
    f_park.r[18] = 8;
    f_park.r[19] = 0x10;
    f_park.used = 1;
    f_park.reason = 1;
    f_park.reported = 0;
    f_bp[i].hits++;
    f_lastbp = i;
}
static void let_go(void)
{
    f_park.used = 0;
    f_hit_at = clock_ms() + 200;
}
static void maybe_hit(void)
{
    if (f_park.used || !f_nbp || !f_armed) return;
    if (!f_hit_at) f_hit_at = clock_ms() + 200;
    if (clock_ms() < f_hit_at) return;
    f_hit_at = 0;
    hit((f_lastbp + 1) % f_nbp);
}

static int hexv_f(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* the add-on's answers (kgdb_mod.c kg_cmd), into a buffer */
static char *f_out;
static size_t f_n, f_cap;
static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
    char b[1024];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int k = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (k < 0) return;
    if (f_n + (size_t)k + 1 > f_cap) {
        f_cap = (f_n + (size_t)k + 1) * 2;
        f_out = krealloc(f_out, f_cap);
    }
    memcpy(f_out + f_n, b, (size_t)k + 1);
    f_n += (size_t)k;
}
static void out_hex(const uint8_t *p, uint64_t n)
{
    static const char hx[] = "0123456789abcdef";
    char b[257];
    for (uint64_t i = 0; i < n; i += 128) {
        int k = 0;
        for (uint64_t j = i; j < n && j < i + 128; j++) { b[k++] = hx[p[j] >> 4]; b[k++] = hx[p[j] & 15]; }
        b[k] = 0;
        out("%s", b);
    }
    out("\n");
}

static void status_text(void)
{
    out("state %s\ncontroller %d\nbreakpoints %d\nstopped %d\nstops 0\nforce 0\n", f_armed ? "on" : "off",
        f_armed ? dv_getpid() : 0, f_nbp, f_park.used);
}

static int cmd(char *line)
{
    char *w[4] = { line, "", "", "" };
    int nw = 1;
    for (char *p = line; *p && nw < 4; p++)
        if (*p == ' ') { *p = 0; w[nw++] = p + 1; }
    const char *c = w[0];
    uint64_t a = kstrtoull(w[1], 0, 16), n = kstrtoull(w[2], 0, 16);
    f_cmds++;
    if (!strcmp(c, "status")) { status_text(); return 0; }
    if (!strcmp(c, "on")) { f_armed = 1; out("on %d\n", dv_getpid()); return 0; }
    if (!strcmp(c, "off")) { f_armed = 0; f_nbp = 0; f_park.used = 0; return 0; }
    if (!f_armed) { out("the kernel debugger is off\n"); return -ENOTCONN; }
    if (!strcmp(c, "ping") || !strcmp(c, "hello") || !strcmp(c, "bye") || !strcmp(c, "refused") || !strcmp(c, "force"))
        return 0;
    if (!strcmp(c, "threads")) {
        out("0 R mr\tmain\n1 S -\tnetd\n2 %c %s\tworker\n3 R rd\tdv-kgdb\n", f_park.used ? 'S' : 'R', f_park.used ? "b" : "r");
        return 0;
    }
    if (!strcmp(c, "regs")) {
        uint64_t v[24] = { 0 };
        uint32_t av = 0;
        if (a == 2 && f_park.used) { memcpy(v, f_park.r, sizeof v); av = 0xFFFFFF; }
        else if (a == 1) {
            v[16] = f_sleep_rip; v[7] = FAKE_STACK + 0x1000; v[6] = 0; v[17] = 0x46; v[18] = 8; v[19] = 0x10;
            av = 1u << 1 | 1u << 6 | 1u << 7 | 1u << 12 | 1u << 13 | 1u << 14 | 1u << 15 | 1u << 16 | 1u << 17 | 1u << 18 | 1u << 19;
        } else if (a > 3) return -ESRCH;
        out("%x", av);
        for (int i = 0; i < 24; i++) out(" %llx", (unsigned long long)v[i]);
        out("\n");
        return 0;
    }
    if (!strcmp(c, "setreg")) {
        if (a != 2 || !f_park.used || n >= 18 || n == 7) return -EPERM;
        f_park.r[n] = kstrtoull(w[3], 0, 16);
        return 0;
    }
    if (!strcmp(c, "read")) {
        uint8_t b[2048];
        if (n > 2048) return -EINVAL;
        if (fmem(a, b, n)) return -EFAULT;
        out_hex(b, n);
        return 0;
    }
    if (!strcmp(c, "write")) {
        size_t hl = strlen(w[2]);
        struct region *r = region_of(a, hl / 2);
        if (!r || !r->wr || !r->data || (hl & 1)) return -EFAULT;
        for (size_t i = 0; i < hl / 2; i++) r->data[a - r->base + i] = (uint8_t)(hexv_f(w[2][2 * i]) << 4 | hexv_f(w[2][2 * i + 1]));
        return 0;
    }
    if (!strcmp(c, "break")) {
        struct region *r = region_of(a, 1);
        if (!r || !r->exec) { out("not in the code of the core or of a loaded add-on\n"); return -EFAULT; }
        for (int i = 0; i < f_nbp; i++) if (f_bp[i].addr == a) return 0;
        if (f_nbp >= 64) return -ENOSPC;
        f_bp[f_nbp].addr = a;
        f_bp[f_nbp].hits = 0;
        f_nbp++;
        return 0;
    }
    if (!strcmp(c, "unbreak")) {
        for (int i = 0; i < f_nbp; i++)
            if (f_bp[i].addr == a) { f_bp[i] = f_bp[--f_nbp]; if (f_lastbp >= f_nbp) f_lastbp = -1; return 0; }
        return -ENOENT;
    }
    if (!strcmp(c, "resume")) {
        long st = kstrtol(w[1], 0, 10), on = kstrtol(w[2], 0, 10);
        int k = 0;
        if (f_park.used && st == 2) {
            uint8_t b[16];
            struct kg_insn in;
            uint64_t rip = f_park.r[16];
            int l = fmem(rip, b, 16) ? -1 : kg_insn_decode(b, 16, rip, &in);
            f_park.r[16] = rip + (uint64_t)(l > 0 ? l : 1);
            f_park.reason = 2;
            f_park.reported = 0;
            k++;
        } else if (f_park.used && (on == 2 || (on == -1 && f_park.reported))) { let_go(); k++; }
        out("%d\n", k);
        return 0;
    }
    if (!strcmp(c, "events")) {
        maybe_hit();
        if (f_park.used) {
            out("stop 2 %s %llx %d\n", f_park.reason == 2 ? "step" : "break", (unsigned long long)f_park.r[16], !f_park.reported);
            f_park.reported = 1;
        }
        return 0;
    }
    if (!strcmp(c, "hits")) {
        for (int i = 0; i < f_nbp; i++)
            out("%llx %llu %llu 0 ?\n", (unsigned long long)f_bp[i].addr, (unsigned long long)f_bp[i].hits, (unsigned long long)f_bp[i].hits);
        return 0;
    }
    if (!strcmp(c, "sections") || !strcmp(c, "modfile")) {
        if (!f_ko || strcmp(w[1], f_modname)) return -ENODEV;
        uint64_t shoff = *(uint64_t *)(f_ko + 0x28);
        int shstr = *(uint16_t *)(f_ko + 0x3E);
        const char *names = (const char *)f_ko + *(uint64_t *)(f_ko + shoff + 64 * (uint64_t)shstr + 0x18);
        if (c[0] == 's') {
            for (int k = 1; k < f_konsh; k++) {
                uint8_t *h = f_ko + shoff + 64 * (uint64_t)k;
                uint64_t fl = *(uint64_t *)(h + 8), sz = *(uint64_t *)(h + 32);
                if (!(fl & 2)) continue;
                out("%d %llx %llx %llx %s\n", k, (unsigned long long)fl,
                    (unsigned long long)(FAKE_MODBASE + (f_kooff[k] == ~0ull ? 0 : f_kooff[k])), (unsigned long long)sz,
                    names + *(uint32_t *)h);
            }
        } else {
            uint64_t off = kstrtoull(w[2], 0, 16), len = kstrtoull(w[3], 0, 16);
            if (len > 65536) return -EINVAL;
            if (off > f_kolen) off = f_kolen;
            if (len > f_kolen - off) len = f_kolen - off;
            out("%llx ", (unsigned long long)f_kolen);
            out_hex(f_ko + off, len);
        }
        return 0;
    }
    return -EINVAL;
}

int kc_cmd(const char *line, char **answer)
{
    char l[1100];
    strlcpy(l, line, sizeof l);
    f_n = 0;
    if (!f_out) { f_cap = 4096; f_out = kmalloc(f_cap); }
    f_out[0] = 0;
    int rc = cmd(l);
    if (answer) {
        *answer = kmalloc(f_n + 1);
        if (*answer) memcpy(*answer, f_out, f_n + 1);
    }
    return rc;
}

char *kc_file(const char *path)
{
    const char *src = !strcmp(path, "/proc/ksyms") ? f_ksyms : !strcmp(path, "/proc/modules") ? f_mods : 0;
    if (!strcmp(path, "/proc/kgdb")) {
        f_n = 0;
        if (!f_out) { f_cap = 4096; f_out = kmalloc(f_cap); }
        status_text();
        src = f_out;
    }
    if (!src) return 0;
    size_t n = strlen(src);
    char *c = kmalloc(n + 1);
    if (c) memcpy(c, src, n + 1);
    return c;
}
