/* wl.h -- the Wayland server in the window manager,
 * and the kernel's own sockets it is built on (ux_sock.c).
 *
 * The kernel socket calls run on CPU 0 and never block: the server polls
 * them from the main loop (kloop) and is kicked through kpoll (kobj.h). */
#ifndef WL_H
#define WL_H
#include "klib.h"

struct pfile;
struct usock;

/* a listening AF_UNIX stream socket at path (a stale name is replaced): the
 * socket, or 0 and *err */
struct usock *usock_listen_unix(const char *path, int backlog, int *err);
struct usock *usock_accept(struct usock *l);          /* a connection waiting, or 0 */
/* bytes received (0 = the peer closed, -EAGAIN = nothing yet); fds that came
 * with them are stored in fds[] (references the caller drops with
 * proc_pfile_put), *nfds of them; more than max are closed */
long usock_recv(struct usock *s, void *buf, size_t n, struct pfile **fds, int *nfds, int max);
/* all n bytes queued (fds referenced, not taken) or nothing: n, -EAGAIN, -EPIPE */
long usock_send(struct usock *s, const void *buf, size_t n, struct pfile **fds, int nfds);
int  usock_room(struct usock *s);                     /* bytes the peer can still take */
int  usock_poll(struct usock *s);                     /* KP_* bits */
int  usock_peer_pid(struct usock *s);
void usock_close(struct usock *s);

/* wl_server.c: start listening (desktop.c, once the window manager is up) */
void wl_server_start(void);

#endif /* WL_H */
