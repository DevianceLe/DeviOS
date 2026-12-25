/* hello.c -- DeviOS: the first program built against the OS's own
 * musl, by the OS (build.dv step musl-check runs it).  One look at each part a
 * ring-3 program leans on: stdio and printf (with floating point), malloc,
 * strings, qsort, errno (thread-local), the environment, time, and files.
 * Prints "musl-hello: ok" and exits 0, or names what failed and exits 1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("musl-hello: FAILED %s\n", what);
        fails++;
    }
}

static int cmp(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

int main(int argc, char **argv)
{
    char buf[128];
    int v[5] = { 42, 7, 19, 3, 11 };
    snprintf(buf, sizeof buf, "%d %s %5.2f %x %ld", -12, "ab", 3.14159, 255u, 1234567890123L);
    check(!strcmp(buf, "-12 ab  3.14 ff 1234567890123"), "snprintf");
    check(strtod("2.5e3", 0) == 2500.0, "strtod");
    check(fabs(sqrt(2.0) * sqrt(2.0) - 2.0) < 1e-12, "sqrt");
    char *p = malloc(100000);
    check(p != 0, "malloc");
    if (p) { memset(p, 'x', 100000); p = realloc(p, 300000); check(p && p[99999] == 'x', "realloc"); free(p); }
    qsort(v, 5, sizeof v[0], cmp);
    check(v[0] == 3 && v[4] == 42, "qsort");
    errno = 0;
    check(strtol("99999999999999999999", 0, 10) == 9223372036854775807L && errno == ERANGE, "errno");
    setenv("DEVIOS_HELLO", "yes", 1);
    check(getenv("DEVIOS_HELLO") && !strcmp(getenv("DEVIOS_HELLO"), "yes"), "setenv");
    check(time(0) > 1700000000, "time");
    FILE *f = fopen("musl-hello.tmp", "w");
    check(f != 0, "fopen w");
    if (f) {
        fprintf(f, "line %d\n", 1);
        fclose(f);
        f = fopen("musl-hello.tmp", "r");
        check(f && fgets(buf, sizeof buf, f) && !strcmp(buf, "line 1\n"), "fopen r");
        if (f) fclose(f);
        unlink("musl-hello.tmp");
    }
    printf("musl-hello: %s (argc %d, pid %d)\n", fails ? "FAILED" : "ok", argc, (int)getpid());
    (void)argv;
    return fails != 0;
}
