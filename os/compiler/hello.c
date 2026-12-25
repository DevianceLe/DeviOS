/* hello.c -- the F1 build's program: the OS's own 64-bit toolchain end to end.
 *
 * F1 on the desktop opens a Terminal that runs
 *   cc -c /hello.c -o /tmp/hello.o && ld -static -e _start /tmp/hello.o -o /tmp/hello && /tmp/hello
 * (/usr/bin/cc and /usr/bin/ld, package devtools).  No C library is needed:
 * this file brings its own _start and its two Linux system calls (write,
 * exit_group), so it builds on any DeviOS with devtools, musl or not.  It
 * exercises the compiler: arithmetic, a counted loop, ordinary and recursive
 * functions, pointers, arrays, a struct and globals, and prints the COMPUTED
 * values.
 *
 * Expected output:
 *   hello: start
 *   hello: sum=15        sum_array over {1,2,3,4,5}
 *   hello: sq=100        square(10)
 *   hello: fact=120      fact(5), recursive
 *   hello: ptr=3         *ptr where ptr = &arr[2]
 *   hello: point=3,4     struct Point p {x=3,y=4}
 *   hello: gcount=55     g_init(40) + sum(15), via a global
 *   hello: done
 */

int g_count;              /* uninitialized global  -> .bss  */
int g_init = 40;          /* initialized global    -> .data */

struct Point { int x; int y; };

static long sys3(long nr, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "0"(nr), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory", "cc");
    return ret;
}

static void put(const char *s)
{
    long n = 0;
    while (s[n]) n++;
    sys3(1, 1, (long)s, n);               /* write(1, s, n) */
}

int square(int n) { return n * n; }

int fact(int n) { if (n <= 1) return 1; return n * fact(n - 1); }

int sum_array(int *a, int n)
{
    int s = 0;
    for (int i = 0; i < n; i++) s += a[i];
    return s;
}

void put_num(int v)
{
    char buf[16];
    int i = 15;
    buf[i] = 0;
    if (v == 0) buf[--i] = '0';
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + v % 10); v /= 10; }
    put(buf + i);
}

static void line(const char *name, int v)
{
    put("hello: ");
    put(name);
    put("=");
    put_num(v);
    put("\n");
}

int main(void)
{
    put("hello: start\n");
    int arr[5];
    for (int i = 0; i < 5; i++) arr[i] = i + 1;
    int sum = sum_array(arr, 5);
    line("sum", sum);
    line("sq", square(10));
    line("fact", fact(5));
    int *ptr = &arr[2];
    line("ptr", *ptr);
    struct Point p;
    p.x = 3;
    p.y = 4;
    put("hello: point=");
    put_num(p.x);
    put(",");
    put_num(p.y);
    put("\n");
    g_count = g_init + sum;
    line("gcount", g_count);
    put("hello: done\n");
    return 0;
}

void _start(void)
{
    sys3(231, main(), 0, 0);              /* exit_group(main()) */
    for (;;) {}
}
