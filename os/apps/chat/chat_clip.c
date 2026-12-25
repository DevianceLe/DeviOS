/* chat_clip.c -- the clipboard shared with every other program.
 *
 * The panel is a window of the kernel's, not a Wayland one, so it never has the focus that wl_data_device asks for.
 * dv-compositor offers ext-data-control to this program instead (user/comp/wl_clip.h).  When it does not (an older
 * compositor or linux.ko, or a chat that was started before them) the connection is closed again, and copy and paste
 * work inside the chat as before; the next try is when the panel opens.  user/libdvui/ui_clip.c does the rest. */
#include "chat.h"
#include "dvwl_protocols.h"
#include "ui_clip.h"

/* ext-data-control-v1, the parts used; the primary selection's come last and are left alone */
static const struct dvwl_interface I_offer, I_source, I_device;
static const struct dvwl_interface *const t_source[] = { &I_source };
static const struct dvwl_interface *const t_device[] = { &I_device, &dvwl_iface_wl_seat };
static const struct dvwl_interface *const t_offer[] = { &I_offer };
static const struct dvwl_msg offer_rq[] = { { "receive", "sh", 0, 1, 0 }, { "destroy", "", 0, 1, 1 } };
static const struct dvwl_msg offer_ev[] = { { "offer", "s", 0, 1, 0 } };
static const struct dvwl_msg source_rq[] = { { "offer", "s", 0, 1, 0 }, { "destroy", "", 0, 1, 1 } };
static const struct dvwl_msg source_ev[] = { { "send", "sh", 0, 1, 0 }, { "cancelled", "", 0, 1, 0 } };
static const struct dvwl_msg device_rq[] = { { "set_selection", "?o", t_source, 1, 0 }, { "destroy", "", 0, 1, 1 },
                                             { "set_primary_selection", "?o", t_source, 1, 0 } };
static const struct dvwl_msg device_ev[] = { { "data_offer", "n", t_offer, 1, 0 }, { "selection", "?o", t_offer, 1, 0 },
                                             { "finished", "", 0, 1, 0 }, { "primary_selection", "?o", t_offer, 1, 0 } };
static const struct dvwl_msg manager_rq[] = { { "create_data_source", "n", t_source, 1, 0 }, { "get_data_device", "no", t_device, 1, 0 },
                                              { "destroy", "", 0, 1, 1 } };
static const struct dvwl_interface I_offer = { "ext_data_control_offer_v1", 1, 2, offer_rq, 1, offer_ev };
static const struct dvwl_interface I_source = { "ext_data_control_source_v1", 1, 2, source_rq, 2, source_ev };
static const struct dvwl_interface I_device = { "ext_data_control_device_v1", 1, 3, device_rq, 4, device_ev };
static const struct dvwl_interface I_manager = { "ext_data_control_manager_v1", 1, 3, manager_rq, 0, 0 };
static const struct ui_clip_ops ops = { .set_selection = 0, .ev_selection = 1, .ev_send = 0, .ev_cancelled = 1, .receive = 0, .offer_destroy = 1 };

static struct dvwl_conn *C;
static struct dvwl_obj *mgr, *seat;
static struct { int fd, events; void (*cb)(int, int, void *); void *arg; } w[CLIP_FDS - 1];      /* pastes going out */

static int watch(int fd, int events, void (*cb)(int, int, void *), void *arg)
{
    for (int i = 0; i < CLIP_FDS - 1; i++)
        if (!w[i].cb) { w[i].fd = fd; w[i].events = events; w[i].cb = cb; w[i].arg = arg; return 0; }
    return -ENOSPC;
}

static void unwatch(int fd)
{
    for (int i = 0; i < CLIP_FDS - 1; i++) if (w[i].cb && w[i].fd == fd) w[i].cb = 0;
}

static void registry(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op != WL_REGISTRY_EV_GLOBAL || !a[1].s) return;
    if (!strcmp(a[1].s, "ext_data_control_manager_v1") && !mgr) mgr = dvwl_send(o, WL_REGISTRY_BIND, a[0].u, &I_manager, 1u);
    else if (!strcmp(a[1].s, "wl_seat") && !seat) seat = dvwl_send(o, WL_REGISTRY_BIND, a[0].u, &dvwl_iface_wl_seat, 1u);
}

static void drop(void)
{
    ui_clip_stop();
    dvwl_disconnect(C);
    C = 0;
    mgr = seat = 0;
    view_dirty = 1;
}

void clip_connect(void)
{
    int err = 0;
    if (C || !(C = dvwl_connect(0, &err))) return;
    dvwl_set_dispatch(dvwl_send(dvwl_display(C), WL_DISPLAY_GET_REGISTRY), registry, 0);
    err = dvwl_roundtrip(C);
    if (err || !mgr || !seat) { drop(); return; }
    ui_clip_start(C, mgr, seat, &ops, 0, watch, unwatch);
    dvwl_flush(C);
    klog(KLOG_INFO, "dv-chat: the clipboard is shared");
}

int clip_fds(struct dv_pollfd *p)
{
    int n = 0;
    p[n].fd = C ? dvwl_fd(C) : -1; p[n].events = DV_POLLIN; p[n].revents = 0; n++;
    for (int i = 0; i < CLIP_FDS - 1; i++)
        if (w[i].cb) { p[n].fd = w[i].fd; p[n].events = (short)w[i].events; p[n].revents = 0; n++; }
    return n;
}

void clip_run(const struct dv_pollfd *p, int n)
{
    for (int k = 1; k < n; k++)
        for (int i = 0; i < CLIP_FDS - 1 && p[k].revents; i++)
            if (w[i].cb && w[i].fd == p[k].fd) { w[i].cb(w[i].fd, p[k].revents, w[i].arg); break; }
    if (!C || !p[0].revents) return;
    int had = ui_clip_has_text(), r;
    while ((r = dvwl_read(C)) > 0) { }
    dvwl_dispatch_pending(C);
    if (!r || dvwl_error(C)) { drop(); return; }        /* the compositor went away: tried again when the panel opens */
    if (had != ui_clip_has_text()) view_dirty = 1;
}

void clip_flush(void) { if (C) dvwl_flush(C); }
