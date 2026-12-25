/* asld_host.c -- the assembler's and linker's I/O interface (asld.h) over
 * libc, for hostas and hostld on the PC.  Built by gcc only (like
 * host_runtime.c); in the OS the runtime provides the same six calls.
 *
 * The process caps itself (address space and CPU time, lowered only) so a
 * bug that loops or allocates without bound fails fast. */
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/resource.h>

long aio_open(const char *path, int write)
{
    static int capped;
    if (!capped) {
        struct rlimit r;
        capped = 1;
        if (getrlimit(RLIMIT_AS, &r) == 0 && (r.rlim_cur == RLIM_INFINITY || r.rlim_cur > (4UL << 30))) {
            r.rlim_cur = 4UL << 30;
            setrlimit(RLIMIT_AS, &r);
        }
        if (getrlimit(RLIMIT_CPU, &r) == 0 && (r.rlim_cur == RLIM_INFINITY || r.rlim_cur > 300)) {
            r.rlim_cur = 300;
            setrlimit(RLIMIT_CPU, &r);
        }
    }
    if (write == 2) unlink(path);       /* a fresh file, so the mode applies (as GNU ld does) */
    if (write) return open(path, O_WRONLY | O_CREAT | O_TRUNC, write == 2 ? 0777 : 0666);
    return open(path, O_RDONLY);
}

long aio_read(long fd, void *buf, long n)
{
    return (long)read((int)fd, buf, (size_t)n);
}

long aio_write(long fd, const void *buf, long n)
{
    return (long)write((int)fd, buf, (size_t)n);
}

long aio_close(long fd)
{
    return (long)close((int)fd);
}

void aio_exit(int code)
{
    exit(code);
}

void *aio_alloc(unsigned long n)
{
    return calloc(1, n);
}
