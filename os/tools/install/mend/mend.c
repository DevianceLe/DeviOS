/* mend.c -- one command with DeviOS's own root (an installed DeviOS on a shared NVMe drive) open for writing, from a DeviOS that runs from memory:
 *   mend 'MODEL|SERIAL' COMMAND [ARG...]          the root is at /mnt/install-target while COMMAND runs
 * Only through install.ko's gate: the drive by model and serial number, writes only inside DeviOS's two partitions.  Nothing else is written. */
#include <stdint.h>
#include <stddef.h>
#include "instdev.h"
static long sc(long n, long a, long b, long c, long d) { register long r10 __asm__("r10") = d; long r; __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory"); return r; }
void *memset(void *p, int c, size_t n) { volatile char *q = p; while (n--) *q++ = (char)c; return p; }
void *memcpy(void *p, const void *s, size_t n) { volatile char *q = p; const char *r = s; while (n--) *q++ = *r++; return p; }
static size_t len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void say(const char *s) { sc(1, 1, (long)s, (long)len(s), 0); }
static void num(long v) { char b[24]; int i = 23; unsigned long u = v < 0 ? (unsigned long)-v : (unsigned long)v; b[i] = 0; do b[--i] = (char)('0' + u % 10); while (u /= 10); if (v < 0) b[--i] = '-'; say(b + i); }
static void out(const char *what, long rc) { say("mend: "); say(what); if (rc) { say(": "); num(rc); } say("\n"); }
static int same(const uint8_t *a, const char *b, int n) { for (int i = 0; i < n; i++) if (a[i] != (uint8_t)b[i]) return 0; return 1; }
static uint64_t g64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint8_t gpt[34 * 512] __attribute__((aligned(4096))), id[512] __attribute__((aligned(512)));
static struct inst_choose c;
static struct inst_drive q;
static struct inst_mount m;
static char path[64], dev[32] = "/dev/";
#define DIE(w, r) do { out(w, r); return 1; } while (0)
int run(long *sp)
{
    long argc = sp[0], r;
    char **argv = (char **)(sp + 1), **envp = argv + argc + 1;
    if (argc < 3) DIE("mend 'MODEL|SERIAL' COMMAND [ARG...]", 0);
    size_t bar = 0, l = len(argv[1]);
    while (bar < l && argv[1][bar] != '|') bar++;
    if (bar == l || !bar || bar > 47 || l - bar - 1 > 23 || l - bar - 1 < 1) DIE("the drive has to be named: 'MODEL|SERIAL'", 0);
    memcpy(c.model, argv[1], bar);
    memcpy(c.serial, argv[1] + bar + 1, l - bar - 1);
    long fd = sc(2, (long)"/dev/install", 2 | 02000000, 0, 0);
    if (fd < 0) DIE("no /dev/install (is install.ko loaded?)", fd);
    if ((r = sc(16, fd, INSTIO_HAND, 0, 0))) DIE("this system may not (started from a drive, or another one is at it)", r);
    int found = 0;
    for (uint32_t i = 0; i < 16 && !found; i++) {
        memset(&q, 0, sizeof q);
        q.i = i;
        if (sc(16, fd, INSTIO_DRIVE, (long)&q, 0)) break;
        found = len(q.model) == len(c.model) && same((uint8_t *)q.model, c.model, (int)len(c.model)) && len(q.serial) == len(c.serial) && same((uint8_t *)q.serial, c.serial, (int)len(c.serial));
    }
    if (!found) DIE("no NVMe drive has that model and serial number", 0);
    memcpy(dev + 5, q.name, len(q.name) + 1);
    long d = sc(2, (long)dev, 0, 0, 0);
    if (d < 0) DIE("cannot open the drive", d);
    if ((r = sc(17, d, (long)gpt, sizeof gpt, 0)) != sizeof gpt || !same(gpt + 512, "EFI PART", 8)) DIE("its partition table cannot be read", r);
    int area = -1, root = -1;
    for (int i = 0; i < 128 && area < 0; i++) {
        const uint8_t *e = gpt + 1024 + 128 * i;
        if (!g64(e + 32) || g64(e + 40) - g64(e + 32) + 1 != 131072) continue;
        if (sc(17, d, (long)id, 512, (long)(g64(e + 32) * 512)) != 512 || !same(id, "DVAREA01", 8)) continue;
        area = i;
    }
    for (int i = 0; i < 128 && area >= 0 && root < 0; i++)
        if (g64(gpt + 1024 + 128 * i + 32) == g64(gpt + 1024 + 128 * area + 40) + 1) root = i;
    sc(3, d, 0, 0, 0);
    if (area < 0 || root < 0) DIE("no installed DeviOS is on it", 0);
    c.nranges = 2;
    c.range[0].lba = g64(gpt + 1024 + 128 * area + 32); c.range[0].n = 131072;
    c.range[1].lba = g64(gpt + 1024 + 128 * root + 32); c.range[1].n = g64(gpt + 1024 + 128 * root + 40) - c.range[1].lba + 1;
    if ((r = sc(16, fd, INSTIO_CHOOSE, (long)&c, 0))) DIE("install.ko does not open it (is something on it in use?)", r);
    memcpy(m.src, dev, len(dev));
    size_t k = len(m.src);
    m.src[k++] = 'p';
    if (root + 1 > 9) m.src[k++] = (char)('0' + (root + 1) / 10);
    m.src[k] = (char)('0' + (root + 1) % 10);
    memcpy(m.dst, INST_DST, sizeof INST_DST);
    memcpy(m.fstype, "ext4", 5);
    if ((r = sc(16, fd, INSTIO_MOUNT, (long)&m, 0))) DIE("its root cannot be mounted", r);
    say("mend: "); say(m.src); say(" is open at " INST_DST "\n");
    int st = 0;
    long pid = sc(57, 0, 0, 0, 0);
    if (!pid) {
        static char p[200];
        sc(59, (long)argv[2], (long)(argv + 2), (long)envp, 0);
        memcpy(p, "/bin/", 5); if (len(argv[2]) < 180) memcpy(p + 5, argv[2], len(argv[2]) + 1);
        sc(59, (long)p, (long)(argv + 2), (long)envp, 0);
        memcpy(p, "/usr/bin/", 9); if (len(argv[2]) < 180) memcpy(p + 9, argv[2], len(argv[2]) + 1);
        r = sc(59, (long)p, (long)(argv + 2), (long)envp, 0);
        out("the command does not start", r);
        sc(60, 127, 0, 0, 0);
    }
    if (pid > 0) while (sc(61, pid, (long)&st, 0, 0) == -4) ;
    out("the command ended, status", pid < 0 ? pid : (st >> 8 & 255) + (st & 127) * 1000);
    sc(16, fd, INSTIO_FLUSH, 1, 0);
    memcpy(path, INST_DST, sizeof INST_DST);
    r = sc(16, fd, INSTIO_UMOUNT, (long)path, 0);
    out(r ? "UMOUNT FAILED" : "closed again, everything is on the drive", r);
    sc(16, fd, INSTIO_FLUSH, 0, 0);
    return r || pid < 0 || st;
}
__attribute__((naked)) void _start(void) { __asm__("mov %rsp, %rdi\n and $-16, %rsp\n call run\n mov %eax, %edi\n mov $231, %eax\n syscall\n"); }
