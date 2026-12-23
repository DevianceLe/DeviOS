/* dvwl.h -- libdvwl: DeviOS's own small Wayland client library.
 *
 * The wire format, the object map and fd passing (SCM_RIGHTS), with no
 * libwayland and no libffi.  Events reach the app through ONE dispatch
 * function per object that gets the decoded arguments as an array, so no
 * per-event function-pointer tables are needed:
 *
 *   static void on_ping(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
 *   { if (op == XDG_WM_BASE_EV_PING) dvwl_send(o, XDG_WM_BASE_PONG, a[0].u); }
 *
 * Requests are sent with dvwl_send(obj, opcode, args...) in the order of the
 * protocol's arguments, as C values:
 *   i, u, f   int / uint32_t (fixed: wl_fixed, 24.8)
 *   s         const char * (0 for a null string)
 *   o         struct dvwl_obj * (0 = null)
 *   n         nothing: the new object is created and RETURNED, with the
 *             interface of the protocol and the version of the sender
 *   "sun"     (wl_registry.bind's new_id without an interface): pass
 *             const struct dvwl_interface *, uint32_t version; the new object
 *             is returned
 *   a         const struct dvwl_array *
 *   h         int (the fd is sent with the message and NOT closed)
 *
 * Event arguments: a[k].i/.u/.f/.s (0 for null; valid during the call)/
 * .o (0 for null or an unknown id)/.n (the new object, already created with
 * the protocol's interface; the app sets its dispatch)/.a/.h (an fd the app
 * now owns: close it if unused).
 *
 * One thread: everything here runs on the UI thread.  Plain C in the OS
 * compiler's dialect (docs/round4/contracts/c-dialect.md). */
#ifndef DVWL_H
#define DVWL_H
#include <stdint.h>
#include <stddef.h>

struct dvwl_interface;
struct dvwl_msg {
    const char *name;
    const char *sig;                                    /* see above */
    const struct dvwl_interface *const *types;          /* per signature letter (not '?'), or 0 */
    int since;
    int destructor;
};
struct dvwl_interface {
    const char *name;
    int version;
    int nreq;
    const struct dvwl_msg *req;
    int nev;
    const struct dvwl_msg *ev;
};

struct dvwl_array { uint32_t size; void *data; };

struct dvwl_obj;
union dvwl_arg {
    int32_t i;
    uint32_t u;
    int32_t f;
    const char *s;
    struct dvwl_obj *o;
    struct dvwl_obj *n;
    struct dvwl_array a;
    int h;
};

typedef void (*dvwl_dispatch_fn)(void *data, struct dvwl_obj *o, uint32_t opcode, const union dvwl_arg *args);

struct dvwl_conn;
struct dvwl_obj {
    struct dvwl_conn *c;
    uint32_t id;
    uint32_t version;
    const struct dvwl_interface *iface;
    dvwl_dispatch_fn fn;
    void *data;
    int dead;                       /* destroyed by us: events are dropped until delete_id */
};

/* Connects to name (0: $WAYLAND_DISPLAY, default "wayland-0"; a relative name
 * is under $XDG_RUNTIME_DIR, default /run/user/0).  0 and *err = -errno on
 * failure. */
struct dvwl_conn *dvwl_connect(const char *name, int *err);
void   dvwl_disconnect(struct dvwl_conn *c);
int    dvwl_fd(struct dvwl_conn *c);
struct dvwl_obj *dvwl_display(struct dvwl_conn *c);
/* Sends what is buffered: 0, -EAGAIN (the socket is full: poll POLLOUT), or -errno. */
int    dvwl_flush(struct dvwl_conn *c);
/* Reads what the socket has (never blocks): bytes read, 0 at the end of the
 * connection (the compositor went away), -EAGAIN when nothing is there, or -errno. */
int    dvwl_read(struct dvwl_conn *c);
/* Runs the dispatch functions of every complete event read so far: the number
 * dispatched, or -errno once the connection failed (a protocol error included). */
int    dvwl_dispatch_pending(struct dvwl_conn *c);
/* Blocks until the compositor answered everything sent so far (wl_display.sync). */
int    dvwl_roundtrip(struct dvwl_conn *c);
/* 0 while the connection is fine; else -errno, with the compositor's protocol
 * error (object, code, message) logged. */
int    dvwl_error(struct dvwl_conn *c);

struct dvwl_obj *dvwl_send(struct dvwl_obj *o, uint32_t opcode, ...);
void   dvwl_set_dispatch(struct dvwl_obj *o, dvwl_dispatch_fn fn, void *data);
/* The proxy is gone from the app's point of view: send the destructor request
 * first (dvwl_send ... _DESTROY), then call this.  The id is reused after the
 * compositor's delete_id. */
void   dvwl_forget(struct dvwl_obj *o);

/* wl_fixed (24.8) */
static inline int32_t dvwl_fixed_from_int(int v) { return (int32_t)((uint32_t)v << 8); }
static inline int     dvwl_fixed_to_int(int32_t f) { return f / 256; }

/* Debug: DVWL_DEBUG=1 in the environment logs every message (like WAYLAND_DEBUG). */

#endif
