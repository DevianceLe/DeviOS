/* ws.h -- windscribe: the Windscribe app of DeviOS, /usr/bin/dv-windscribe (docs/vpn.md, package app-windscribe).
 *
 * It connects with the configuration files that Windscribe's site makes for an account (WireGuard ".conf", OpenVPN ".ovpn"): WireGuard by Alpine's
 * wireguard-go, OpenVPN by Alpine's openvpn, both fetched from the catalog on the first press.  The VPN itself is net.ko's and linux.ko's (netvpn.h):
 * the interface, the routes and rules, the name servers, the kill switch.  ws_main.c the window, ws_vpn.c the connection.
 *
 * What it keeps: the paths of the files the owner chose (never their content: the keys stay in the owner's file) and the switches, in
 * ~/.config/dv-windscribe/settings.  Nothing of a file, a key, a password or an address goes to the log. */
#ifndef WS_H
#define WS_H
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "ui.h"
#include "clock.h"
#include "dvsys.h"
#include "net.h"
#include "netvpn.h"                                  /* NETVPN_DIRECT_FILE, what stays out of the VPN */

#define WS_IF      "ws0"                              /* the VPN interface's name (7 letters at most, net.h) */
#define WS_RUN     "/var/run/dv-windscribe"
#define WS_WG_PROG "/usr/bin/wireguard-go"
#define WS_OV_PROG "/usr/sbin/openvpn"
#define WS_MARK_WG 51820                              /* the mark of the VPN program's own packets: they pass the VPN's rule and the kill switch */
#define WS_MARK_OV 51821
#define WS_TABLE   51820
#ifndef UI_LABEL_HEADING
#define UI_LABEL_HEADING 0x10000                      /* the toolkit's label flags (lib/ui/ui_widgets.c, as apps/appkit/kit/app.h names them) */
#define UI_LABEL_SMALL   0x20000
#endif

enum { WS_OFF, WS_STARTING, WS_CONNECTING, WS_UP, WS_STOPPING };
struct ws_state {
    int state, kind;                                  /* kind: 'w' WireGuard, 'o' OpenVPN */
    int pid;                                          /* the VPN program */
    uint32_t server;                                  /* the server's address */
    uint64_t rx, tx, since_ms;                        /* bytes; when it came up */
    int64_t handshake_s;                              /* WireGuard: seconds since the last handshake, -1 none */
    char why[200];                                    /* what went wrong, for the window */
};
extern struct ws_state ws;

/* ws_vpn.c: the blocking parts run on a thread of their own (ui_task_spawn); they post ws_changed when the state changed */
int  ws_kind_of(const char *path);                    /* 'w', 'o' or 0 (not a file this app knows) */
int  ws_needs_login(const char *path);                /* an OpenVPN file that asks for a user name and a password */
void ws_connect(const char *path, int kill, int lan, const char *user, const char *pass);   /* thread */
void ws_disconnect(void);                             /* thread */
void ws_poll(void);                                   /* UI thread, once a second: counters, the handshake, whether the program still runs */
void ws_attach(void);                                 /* at the start: a connection made before this window opened */
int  ws_have_programs(void);
void ws_get_programs(void);                           /* thread: apk add */
void ws_kill_set(int on, int lan);                    /* the kill switch now (while connected) */
void ws_changed(void *arg);                           /* ws_main.c: show ws */
#endif
