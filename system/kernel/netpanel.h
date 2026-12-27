/* netpanel.h -- Settings > Network (netpanel.c) and
 * Wi-Fi at start-up.  Users: settings.c (the page), taskbar.c (the tray's
 * Wi-Fi signal, netpanel_tick for the start-up check). */
#ifndef NETPANEL_H
#define NETPANEL_H
#include "ui.h"

/* the page's command ids (settings.c leaves 80..89 to it) */
enum { NP_ON = 80, NP_AUTO, NP_LIST, NP_PASS, NP_CONNECT, NP_DISCONNECT, NP_FORGET, NP_SCAN };

void netpanel_build(ui_window *win, int shown);    /* the widgets, hidden unless shown */
void netpanel_show(int on);
void netpanel_refresh(void);                       /* once a second while shown */
void netpanel_paint(ui_gc *g);                     /* the headings */
int  netpanel_event(const struct ui_event *ev);    /* 1 when it was the page's */
void netpanel_closed(void);
int  netpanel_wifi_signal(void);                   /* kernel/addons/net/netd.c : 0 = no Wi-Fi link, else dBm */
#endif
