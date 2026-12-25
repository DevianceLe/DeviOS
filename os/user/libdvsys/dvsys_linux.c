/* dvsys_linux.c -- libdvsys's bottom: the process start, the Linux x86-64
 * system calls, threads (clone + futex) and shared memory.
 *
 * This is the only file that knows the system-call ABI (the Linux ABI in
 * DeviOS; the same binary runs on the PC's Linux for tests).  When
 * the musl arrives, a dvsys_musl.c with the same functions replaces it.
 * Written in the OS compiler's dialect: no asm labels on variables, so the
 * 4th-6th syscall arguments travel through memory (rbx points at them). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "dvsys.h"

#define NR_read 0
#define NR_write 1
#define NR_open 2
#define NR_close 3
#define NR_poll 7
#define NR_mmap 9
#define NR_munmap 11
#define NR_sched_yield 24
#define NR_getpid 39
#define NR_socket 41
#define NR_connect 42
#define NR_sendmsg 46
#define NR_recvmsg 47
#define NR_clone 56
#define NR_exit 60
#define NR_kill 62
#define NR_fcntl 72
#define NR_ftruncate 77
#define NR_rename 82
#define NR_mkdir 83
#define NR_unlink 87
#define NR_gettid 186
#define NR_futex 202
#define NR_sched_getaffinity 204
#define NR_clock_gettime 228
#define NR_exit_group 231
#define NR_pipe2 293
#define NR_memfd_create 319

long dv_syscall(long nr, long a, long b, long c, long d, long e, long f)
{
    long more[3];
    long ret;
    more[0] = d; more[1] = e; more[2] = f;
    __asm__ volatile ("movq (%%rbx), %%r10\n\tmovq 8(%%rbx), %%r8\n\tmovq 16(%%rbx), %%r9\n\tsyscall"
                      : "=a"(ret)
                      : "0"(nr), "D"(a), "S"(b), "d"(c), "b"(more)
                      : "rcx", "r11", "r8", "r9", "r10", "memory", "cc");
    return ret;
}

static long sys3(long nr, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "0"(nr), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r11", "memory", "cc");
    return ret;
}

long dv_read(int fd, void *buf, size_t n) { return sys3(NR_read, fd, (long)buf, (long)n); }
long dv_write(int fd, const void *buf, size_t n) { return sys3(NR_write, fd, (long)buf, (long)n); }
int  dv_open(const char *path, int flags, int mode) { return (int)sys3(NR_open, (long)path, flags, mode); }
int  dv_close(int fd) { return (int)sys3(NR_close, fd, 0, 0); }
int  dv_fcntl(int fd, int cmd, long arg) { return (int)sys3(NR_fcntl, fd, cmd, arg); }
int  dv_pipe2(int fds[2], int flags) { return (int)sys3(NR_pipe2, (long)fds, flags, 0); }
int  dv_ftruncate(int fd, long len) { return (int)sys3(NR_ftruncate, fd, len, 0); }
int  dv_unlink(const char *path) { return (int)sys3(NR_unlink, (long)path, 0, 0); }
int  dv_rename(const char *from, const char *to) { return (int)sys3(NR_rename, (long)from, (long)to, 0); }
int  dv_mkdir(const char *path, int mode) { return (int)sys3(NR_mkdir, (long)path, mode, 0); }
int  dv_getpid(void) { return (int)sys3(NR_getpid, 0, 0, 0); }
int  dv_gettid(void) { return (int)sys3(NR_gettid, 0, 0, 0); }
int  dv_kill(int pid, int sig) { return (int)sys3(NR_kill, pid, sig, 0); }
int  dv_poll(struct dv_pollfd *fds, int n, int timeout_ms) { return (int)sys3(NR_poll, (long)fds, n, timeout_ms); }
int  dv_socket(int domain, int type, int proto) { return (int)sys3(NR_socket, domain, type, proto); }
int  dv_connect(int fd, const void *addr, uint32_t len) { return (int)sys3(NR_connect, fd, (long)addr, len); }
long dv_sendmsg(int fd, const struct dv_msghdr *m, int flags) { return sys3(NR_sendmsg, fd, (long)m, flags); }
long dv_recvmsg(int fd, struct dv_msghdr *m, int flags) { return sys3(NR_recvmsg, fd, (long)m, flags); }

void dv_exit_group(int code)
{
    for (;;) sys3(NR_exit_group, code, 0, 0);
}

void dv_exit_thread(int code)
{
    for (;;) sys3(NR_exit, code, 0, 0);
}

void *dv_mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    long r = dv_syscall(NR_mmap, (long)addr, (long)len, prot, flags, fd, off);
    if (r < 0 && r > -4096) return DV_MAP_FAILED;
    return (void *)r;
}

int dv_munmap(void *addr, size_t len) { return (int)sys3(NR_munmap, (long)addr, (long)len, 0); }

/* ------------------------------------------------------------ shared memory */
int dv_shm_create(const char *name, size_t len)
{
    int fd = (int)sys3(NR_memfd_create, (long)name, 1 /* MFD_CLOEXEC */, 0);
    if (fd < 0) {
        /* no memfd: a file in the runtime folder, unlinked at once */
        static int seq;
        char path[160];
        const char *dir = dv_getenv("XDG_RUNTIME_DIR");
        if (!dir || !*dir) dir = "/tmp";
        ksnprintf(path, sizeof path, "%s/dvui-shm-%d-%d", dir, dv_getpid(), ++seq);
        fd = dv_open(path, 02 | 0100 | 0200 | DV_O_CLOEXEC, 0600);     /* O_RDWR|O_CREAT|O_EXCL */
        if (fd < 0) return fd;
        dv_unlink(path);
    }
    int e = dv_ftruncate(fd, (long)len);
    if (e < 0) { dv_close(fd); return e; }
    return fd;
}

/* ------------------------------------------------------------ time */
struct dv_timespec { long sec, nsec; };

uint64_t dv_mono_ns(void)
{
    struct dv_timespec ts;
    sys3(NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts, 0);
    return (uint64_t)ts.sec * 1000000000ull + (uint64_t)ts.nsec;
}

uint64_t dvsys_real_ms(void)
{
    struct dv_timespec ts;
    sys3(NR_clock_gettime, 0 /* CLOCK_REALTIME */, (long)&ts, 0);
    return (uint64_t)ts.sec * 1000ull + (uint64_t)ts.nsec / 1000000ull;
}

int dv_sleep_ms(uint32_t ms)
{
    return dv_poll(0, 0, (int)ms);
}

/* ------------------------------------------------------------ CPUs */
int dv_ncpus(void)
{
    uint64_t mask[16];
    memset(mask, 0, sizeof mask);
    long r = sys3(NR_sched_getaffinity, 0, sizeof mask, (long)mask);
    if (r <= 0) return 1;
    int n = 0;
    for (int i = 0; i < 16; i++)
        for (uint64_t m = mask[i]; m; m &= m - 1) n++;
    return n > 0 ? n : 1;
}

/* ------------------------------------------------------------ futex, mutex */
void dv_futex_wait(volatile int *addr, int val, int timeout_ms)
{
    struct dv_timespec ts, *tp = 0;
    if (timeout_ms >= 0) { ts.sec = timeout_ms / 1000; ts.nsec = (long)(timeout_ms % 1000) * 1000000; tp = &ts; }
    dv_syscall(NR_futex, (long)addr, 128 /* FUTEX_WAIT_PRIVATE */, val, (long)tp, 0, 0);
}

void dv_futex_wake(volatile int *addr, int n)
{
    dv_syscall(NR_futex, (long)addr, 129 /* FUTEX_WAKE_PRIVATE */, n, 0, 0, 0);
}

/* 0 free, 1 locked, 2 locked with waiters (Drepper's "Futexes are tricky") */
void dv_mutex_lock(struct dv_mutex *m)
{
    int c = 0;
    if (__atomic_compare_exchange_n(&m->v, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) return;
    if (c != 2) c = __atomic_exchange_n(&m->v, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        dv_futex_wait(&m->v, 2, -1);
        c = __atomic_exchange_n(&m->v, 2, __ATOMIC_ACQUIRE);
    }
}

void dv_mutex_unlock(struct dv_mutex *m)
{
    if (__atomic_fetch_sub(&m->v, 1, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(&m->v, 0, __ATOMIC_RELEASE);
        dv_futex_wake(&m->v, 1);
    }
}

/* ------------------------------------------------------------ threads
 * clone through a few bytes of code (the trick runtime.c uses for _start):
 *   49 89 CA        mov r10, rcx         4th argument
 *   B8 38 00 00 00  mov eax, 56          clone
 *   0F 05           syscall
 *   C3              ret
 * The parent returns to its caller.  The child starts on the new stack, whose
 * first word is the address of thread_entry, so its `ret` lands there; the
 * two words after it are fn and arg, which thread_entry finds just above its
 * frame (rbp + 8, rbp + 16). */
struct dv_code { unsigned char b[16]; };
__attribute__((section(".text.dvsys_clone"), used))
const struct dv_code dvsys_clone_code = { { 0x49, 0x89, 0xCA, 0xB8, 0x38, 0x00, 0x00, 0x00, 0x0F, 0x05, 0xC3,
                                            0xCC, 0xCC, 0xCC, 0xCC, 0xCC } };
typedef long (*clone_call)(unsigned long flags, void *stack, int *ptid, int *ctid, unsigned long tls);

__attribute__((noinline, used))
static void thread_entry(void)
{
    long *fp = (long *)__builtin_frame_address(0);
    void (*fn)(void *) = (void (*)(void *))fp[1];
    void *arg = (void *)fp[2];
    fn(arg);
    dv_exit_thread(0);
}

int dv_thread_spawn(void (*fn)(void *), void *arg, size_t stack)
{
    if (stack < 65536) stack = 65536;
    stack = (stack + 4095) & ~(size_t)4095;
    char *base = dv_mmap(0, stack, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
    if (base == DV_MAP_FAILED) return -ENOMEM;
    long *sp = (long *)(((uintptr_t)(base + stack) - 64) & ~(uintptr_t)15);
    sp[0] = (long)(uintptr_t)thread_entry;
    sp[1] = (long)(uintptr_t)fn;
    sp[2] = (long)(uintptr_t)arg;
    /* CLONE_VM FS FILES SIGHAND THREAD SYSVSEM; the stack is never freed (threads are long-lived) */
    unsigned long flags = 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000;
    clone_call cl = (clone_call)(uintptr_t)&dvsys_clone_code;
    long r = cl(flags, sp, 0, 0, 0);
    if (r < 0) { dv_munmap(base, stack); return (int)r; }
    return (int)r;
}

/* ------------------------------------------------------------ the start
 * The same bytes as compiler/runtime.c's Linux _start:
 *   xor ebp, ebp; mov rdi, rsp; and rsp, -16; call [rip + 1] (_start_c); hlt */
int main(int argc, char **argv);
void dvsys_init(void);
void _start_c(long *sp);
struct dv_start_stub { unsigned char code[16]; void (*entry)(long *); };
__attribute__((section(".text._start"), used))
const struct dv_start_stub _start = {
    { 0x31, 0xED, 0x48, 0x89, 0xE7, 0x48, 0x83, 0xE4,
      0xF0, 0xFF, 0x15, 0x01, 0x00, 0x00, 0x00, 0xF4 },
    _start_c
};

char **dv_environ;
int dv_argc;
char **dv_argv;
static int main_tid;

int dv_main_tid(void) { return main_tid; }

const char *dv_getenv(const char *name)
{
    size_t l = strlen(name);
    if (!dv_environ) return 0;
    for (char **e = dv_environ; *e; e++)
        if (!strncmp(*e, name, l) && (*e)[l] == '=') return *e + l + 1;
    return 0;
}

__attribute__((used))
void _start_c(long *sp)
{
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    dv_environ = argv + argc + 1;
    dv_argc = argc;
    dv_argv = argv;
    main_tid = dv_gettid();
    dvsys_init();
    dv_exit_group(main(argc, argv));
}
