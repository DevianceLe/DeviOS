/* dc_notify.c -- Discord's notifications: org.freedesktop.Notifications on the stayer's bus (dc_bus.c), shown as the desktop's toasts.
 *
 * Discord (Electron's libnotify, GDBus) calls Notify on the session bus for a message or a call; without anybody on that name it shows
 * nothing.  Here the stayer answers it (the name's owner is :1.0, as the portal's) and sends the summary and the body to the desktop
 * through dv_session_v1.notify (dc_wl.c, the compositor's own connection): a toast at the lower right like every other, in the clock's
 * list too.  The desktop's toasts have no buttons for a program behind the fence, so the capabilities are "body" alone (no "actions":
 * a client then sends none and waits for no ActionInvoked); NotificationClosed comes when the toast's time is up (reason 1) or the
 * client closes it (3).  At most NN are remembered for that; the rest only show.  As dc_bus.c: nothing a client sends makes it fall. */
#include "discord.h"

#define NOTIF   "org.freedesktop.Notifications"
#define NPATH   "/org/freedesktop/Notifications"
#define NN      16
#define SHOW_MS 5000                                    /* how long the desktop shows a toast (user/shell/sh_note.c) */

static struct { uint32_t id, owner; uint64_t until; } live[NN];
static uint32_t next_id;

static void closed(int i, uint32_t why)
{
    static struct dbw b;
    b.n = 0;
    b.bad = 0;
    dbw_u32(&b, live[i].id);
    dbw_u32(&b, why);
    bus_signal(live[i].owner, NPATH, NOTIF, "NotificationClosed", "uu", &b);
    live[i].id = 0;
}

static void clean(char *d, size_t cap, const char *s)   /* one line or a few, printable; markup is not asked for (no body-markup) */
{
    size_t k = 0;
    for (; s && *s && k + 1 < cap; s++) d[k++] = (uint8_t)*s < ' ' && *s != '\n' ? ' ' : *s;
    d[k] = 0;
}

static void notify(const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    if (!m->sig || strcmp(m->sig, "susssasa{sv}i")) { bus_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "Notify takes susssasa{sv}i"); return; }
    const char *app = dbr_str(r);
    uint32_t replaces = dbr_u32(r);
    dbr_str(r);                                         /* app_icon: the desktop draws its own */
    const char *summary = dbr_str(r), *body = dbr_str(r);
    dbr_skip(r, "as", 0);                               /* actions: none are offered */
    dbr_skip(r, "a{sv}", 0);                            /* hints */
    int32_t expire = (int32_t)dbr_u32(r);
    if (r->bad) { bus_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "a Notify that does not read"); return; }
    char t[64], x[160];
    clean(t, sizeof t, summary[0] ? summary : app[0] ? app : "Discord");
    clean(x, sizeof x, body);
    uint32_t id = 0;
    for (int i = 0; i < NN && !id; i++) if (replaces && live[i].id == replaces && live[i].owner == m->from) { id = replaces; live[i].id = 0; }
    if (!id) { if (!++next_id) next_id = 1; id = next_id; }
    uint64_t ms = expire > 0 && (uint32_t)expire < SHOW_MS ? (uint32_t)expire : SHOW_MS;
    b.n = 0;
    b.bad = 0;
    dbw_u32(&b, id);
    bus_return(m, "u", &b, -1);                         /* the answer first: the desktop's round trip never keeps the client waiting */
    int shown = !wl_ask(4, "sss", t, x, "info");
    for (int i = 0; i < NN; i++) if (!live[i].id) { live[i].id = id; live[i].owner = m->from; live[i].until = clock_ms() + (shown ? ms : 0); break; }
}

void notif_call(const struct dbm *m, struct dbr *r)
{
    static struct dbw b;
    const char *ifc = m->iface ? m->iface : NOTIF, *mb = m->member ? m->member : "";
    b.n = 0;
    b.bad = 0;
    if (!strcmp(ifc, "org.freedesktop.DBus.Peer") && !strcmp(mb, "Ping")) { bus_return(m, "", 0, -1); return; }
    if (!strcmp(ifc, "org.freedesktop.DBus.Introspectable") && !strcmp(mb, "Introspect")) {
        dbw_str(&b, "<node><interface name=\"" NOTIF "\">"
                    "<method name=\"Notify\"><arg type=\"s\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
                    "<arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/>"
                    "<arg type=\"a{sv}\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/><arg type=\"u\" direction=\"out\"/></method>"
                    "<method name=\"CloseNotification\"><arg type=\"u\" direction=\"in\"/></method>"
                    "<method name=\"GetCapabilities\"><arg type=\"as\" direction=\"out\"/></method>"
                    "<method name=\"GetServerInformation\"><arg type=\"s\" direction=\"out\"/><arg type=\"s\" direction=\"out\"/>"
                    "<arg type=\"s\" direction=\"out\"/><arg type=\"s\" direction=\"out\"/></method>"
                    "<signal name=\"NotificationClosed\"><arg type=\"u\"/><arg type=\"u\"/></signal>"
                    "<signal name=\"ActionInvoked\"><arg type=\"u\"/><arg type=\"s\"/></signal></interface></node>");
        bus_return(m, "s", &b, -1);
        return;
    }
    if (strcmp(ifc, NOTIF)) { bus_error(m, "org.freedesktop.DBus.Error.UnknownInterface", "no such interface here"); return; }
    if (!strcmp(mb, "Notify")) { notify(m, r); return; }
    if (!strcmp(mb, "CloseNotification")) {
        uint32_t id = dbr_u32(r);
        if (r->bad) { bus_error(m, "org.freedesktop.DBus.Error.InvalidArgs", "CloseNotification takes u"); return; }
        for (int i = 0; i < NN; i++) if (live[i].id == id && live[i].owner == m->from) closed(i, 3);
        bus_return(m, "", 0, -1);
        return;
    }
    if (!strcmp(mb, "GetCapabilities")) {
        uint32_t at = dbw_arr(&b, 's');
        dbw_str(&b, "body");
        dbw_arr_end(&b, at, 's');
        bus_return(m, "as", &b, -1);
        return;
    }
    if (!strcmp(mb, "GetServerInformation")) {
        dbw_str(&b, "DeviOS");
        dbw_str(&b, "DeviOS");
        dbw_str(&b, "1.0");
        dbw_str(&b, "1.2");
        bus_return(m, "ssss", &b, -1);
        return;
    }
    bus_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "the notifications have no such method");
}

void notif_tick(void)                                   /* from bus_fds: the toasts whose time is up */
{
    uint64_t now = clock_ms();
    for (int i = 0; i < NN; i++) if (live[i].id && now >= live[i].until) closed(i, 1);
}

void notif_gone(uint32_t client)
{
    for (int i = 0; i < NN; i++) if (live[i].owner == client) live[i].id = 0;
}
