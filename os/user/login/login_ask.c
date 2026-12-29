/* login_ask.c -- asking dv-compositor to lock, or to read the settings again (user/comp/lock.c listens;
 * there is no request that opens the desktop).  Apart from login_auth.c, so dv-shell can link it alone. */
#include "login_auth.h"
#include "klib.h"
#include "dvsys.h"

int la_ask(const char *what)
{
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, LA_SOCK, sizeof a.path);
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    int r = dv_connect(fd, &a, sizeof a);
    if (!r) {
        struct dv_iovec v = { (void *)(uintptr_t)what, strlen(what) };
        struct dv_msghdr m = { 0, 0, &v, 1, 0, 0, 0 };
        long s = dv_sendmsg(fd, &m, DV_MSG_NOSIGNAL);
        r = s == (long)v.len ? 0 : s < 0 ? (int)s : -EIO;
        if (!r) {                                 /* until the compositor has read it and closed: it asks the fence about us first */
            struct dv_pollfd p = { fd, DV_POLLIN, 0 };
            if (dv_poll(&p, 1, 1000) > 0) { char c; dv_read(fd, &c, 1); }
        }
    }
    dv_close(fd);
    return r;
}
