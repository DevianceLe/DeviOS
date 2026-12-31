/* dc_wl.c -- the desktop's dv_session_v1 by hand: a notice, a web address that is asked for, one that comes */
#include "discord.h"

static int fd = -1;
static uint8_t in[8192];
static int nin;
static uint32_t name;                                   /* dv_session_v1's number in the registry */
#if defined(DC_SESSION_V3)                              /* discord-one, dv-discord: version 3 when the desktop has it (show_fence), else what it has */
#define SESS_WANT 3u
#elif defined(DC_SESSION_V2)                            /* version 2 when the desktop has it (activate_again) */
#define SESS_WANT 2u
#endif
#ifdef SESS_WANT
static uint32_t ver;
#define SESS_VER (ver >= SESS_WANT ? SESS_WANT : ver >= 2 ? ver : 1u)
#else                                                   /* dv-chrome: version 1, as before */
#define SESS_VER 1u
#endif
enum { REG = 2, SYNC = 3, SESS = 4, SYNC2 = 5 };

static int put(uint32_t id, int op, const char *sig, __builtin_va_list ap)
{
    uint8_t b[1400];
    uint32_t n = 8;
    for (; *sig; sig++) {
        if (*sig == 's') {
            const char *s = __builtin_va_arg(ap, const char *);
            uint32_t l = (uint32_t)strlen(s) + 1, p = (l + 3) & ~3u;
            if (n + 4 + p > sizeof b) return -1;
            memcpy(b + n, &l, 4);
            memset(b + n + 4, 0, p);
            memcpy(b + n + 4, s, l);
            n += 4 + p;
        } else {
            uint32_t v = __builtin_va_arg(ap, uint32_t);
            memcpy(b + n, &v, 4);
            n += 4;
        }
    }
    uint32_t h = n << 16 | (uint32_t)op;
    memcpy(b, &id, 4);
    memcpy(b + 4, &h, 4);
    for (uint32_t k = 0; k < n; ) {
        long r = dv_write(fd, b + k, n - k);
        if (r == -EINTR) continue;
        if (r <= 0) return -1;
        k += (uint32_t)r;
    }
    return 0;
}
static int say(uint32_t id, int op, const char *sig, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, sig);
    int r = put(id, op, sig, ap);
    __builtin_va_end(ap);
    return r;
}
static int more(int ms)                                 /* 1 something came, 0 nothing, -1 the end */
{
    struct dv_pollfd p = { fd, DV_POLLIN, 0 };
    int r = dv_poll(&p, 1, ms);
    if (r <= 0) return r == -EINTR ? 0 : r;
    long n = dv_read(fd, in + nin, sizeof in - (size_t)nin);
    if (n == -EINTR || n == -EAGAIN) return 0;
    if (n <= 0) return -1;
    nin += (int)n;
    return 1;
}
/* the next message: its object, its number, its text; 0: none is whole yet, -1: nonsense */
static int next(uint32_t *id, uint32_t *op, uint8_t *body, uint32_t *len)
{
    uint32_t h;
    if (nin < 8) return 0;
    memcpy(id, in, 4);
    memcpy(&h, in + 4, 4);
    uint32_t n = h >> 16;
    if (n < 8 || n > sizeof in - 8) return -1;
    if (nin < (int)n) return 0;
    *op = h & 0xFFFF;
    *len = n - 8;
    memcpy(body, in + 8, n - 8);
    memmove(in, in + n, (size_t)nin - n);
    nin -= (int)n;
    return 1;
}
static int wait_for(uint32_t sync)                      /* until the desktop has done all that was asked before it */
{
    static uint8_t b[sizeof in];
    uint32_t id, op, n;
    for (uint64_t end = clock_ms() + 5000; clock_ms() < end; ) {
        int r = next(&id, &op, b, &n);
        if (r < 0) return -1;
        if (!r) { if (more(200) < 0) return -1; continue; }
        if (id == 1 && !op) return -1;                  /* wl_display.error */
        if (id == sync) return 0;
        if (id == REG && !op && n > 24 && !strncmp((char *)b + 8, "dv_session_v1", 14)) {
            memcpy(&name, b, 4);
#ifdef SESS_WANT
            if (n >= 28) memcpy(&ver, b + 24, 4);
#endif
        }
    }
    return -1;
}
int wl_join(void)
{
    const char *dir = dv_getenv("XDG_RUNTIME_DIR"), *sock = dv_getenv("WAYLAND_DISPLAY");
    struct dv_sockaddr_un a = { DV_AF_UNIX, "" };
    if (fd >= 0) return fd;
    nin = 0;
    name = 0;
#ifdef SESS_WANT
    ver = 0;
#endif
    ksnprintf(a.path, sizeof a.path, "%s/%s", dir ? dir : "/run/user/0", sock ? sock : "wayland-0");
    if ((fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0)) < 0) { fd = -1; return -1; }
    if (dv_connect(fd, &a, (uint32_t)(2 + strlen(a.path) + 1)) || say(1, 1, "u", REG) || say(1, 0, "u", SYNC) || wait_for(SYNC) || !name ||
        say(REG, 0, "usuu", name, "dv_session_v1", SESS_VER, (uint32_t)SESS)) wl_leave();
    return fd;
}
#ifdef SESS_WANT
int wl_session_ver(void) { return fd >= 0 ? (int)SESS_VER : 0; }      /* 2: activate_again (6) is there; 3: show_fence (7) too */
#endif
void wl_leave(void)
{
    if (fd >= 0) dv_close(fd);
    fd = -1;
}
int wl_ask(int op, const char *sig, ...)
{
    __builtin_va_list ap;
    if (wl_join() < 0) return -1;
    __builtin_va_start(ap, sig);
    int r = put(SESS, op, sig, ap);
    __builtin_va_end(ap);
    if (r || say(1, 0, "u", SYNC2) || wait_for(SYNC2)) { wl_leave(); return -1; }
    return 0;
}
int wl_open_event(char *url, size_t cap)
{
    static uint8_t b[sizeof in];
    uint32_t id, op, n, l;
    if (more(0) < 0) { wl_leave(); return -1; }
    for (;;) {
        int r = next(&id, &op, b, &n);
        if (r < 0 || (r && id == 1 && !op)) { wl_leave(); return -1; }
        if (!r) return 0;
        if (id != SESS || op != 3 || n < 8) continue;   /* `open` */
        memcpy(&l, b, 4);
        if (!l || l > n - 4 || l > cap || b[4 + l - 1]) continue;
        memcpy(url, b + 4, l);
        return 1;
    }
}
