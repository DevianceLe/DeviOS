/* kgdb_kern.c -- dv-kgdb's way to the kernel (kgdb.h): the add-on's /proc/kgdb, and /proc files.  The test build
 * (-DKGDB_FAKE) has kgdb_fake.c here instead and never opens any of them. */
#include "kgdb.h"

#ifdef KGDB_FAKE
#include "kgdb_fake.c"
#else

int kc_fake(void) { return 0; }
int kc_init(int argc, char **argv) { (void)argc; (void)argv; return 0; }

static char *read_rest(int fd, int *err)
{
    size_t n = 0, cap = 4096;
    char *b = kmalloc(cap);
    *err = 0;
    for (uint32_t ms = 0;;) {
        if (b && n + 2048 > cap) {
            char *nb = krealloc(b, cap *= 2);
            if (!nb) kmfree(b);
            b = nb;
        }
        if (!b) { *err = -ENOMEM; return 0; }
        long r = dv_read(fd, b + n, cap - n - 1);
        if (r == -EINTR) continue;
        if (r == -EAGAIN) { dv_sleep_ms(ms = ms < 20 ? ms + 1 : 20); continue; }
        if (r < 0) *err = (int)r;
        if (r <= 0) break;
        n += (size_t)r;
    }
    b[n] = 0;
    return b;
}

int kc_cmd(const char *line, char **answer)
{
    int e, fd = dv_open("/proc/kgdb", 2 | DV_O_CLOEXEC, 0);     /* O_RDWR */
    if (answer) *answer = 0;
    if (fd < 0) return fd;
    long r = dv_write(fd, line, strlen(line));
    char *t = read_rest(fd, &e);
    dv_close(fd);
    if (answer) *answer = t;
    else kmfree(t);
    return r < 0 ? (int)r : e;
}

char *kc_file(const char *path)
{
    int e, fd = dv_open(path, DV_O_CLOEXEC, 0);
    if (fd < 0) return 0;
    char *t = read_rest(fd, &e);
    dv_close(fd);
    if (e) { kmfree(t); t = 0; }
    return t;
}
#endif
