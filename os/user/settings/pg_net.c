/* pg_net.c -- Network.  Cable and addresses: /proc/devctl's "if" lines shown, /etc/devios/network.conf
 * written (dv-netd does it; a change is tried from /tmp/network.trial for 15 s and dv-netd itself takes it back).
 * Wi-Fi: /proc/wifi (dv-wifi and the ath10k add-on).  A network's name is drawn, never logged and never given to a toolkit
 * widget that logs; a password goes from the dots straight to /proc/wifi. */
#include "set.h"
#include "net.h"
int net_if_info(int idx, struct net_ifinfo *out);
int net_format_ip(uint32_t ip, char *buf, size_t cap);

#define NCONF "/etc/devios/network.conf"
#define TRIAL "/tmp/network.trial"
enum { ID_USE = 1, ID_CABLE, ID_HOW, ID_ADDR, ID_GW, ID_DNS, ID_WIFI, ID_AUTO, ID_NET, ID_SAVED, ID_SCAN, ID_LEAVE, ID_WSTATE, ID_NAME };
static const char *const how[2] = { "From the network (DHCP)", "Fixed" };
struct wnet { char ssid[40]; int saved, open; };
static struct wnet wn[48];
static char ifn[NET_IF_MAX][16];
static int nwn, card;                                           /* card: 0 not looked, 1 there, -1 none */
static uint64_t on_ms;
static const char *werr;

static const char *wifi_path(void)
{
    const char *p = kcmdline_get("settings.wifi");              /* a test's stand-in file */
    return p && *p ? p : "/proc/wifi";
}
static int has_card(void)
{
    if (card) return card > 0;
    card = -1;
    int e = 0;
    vfs_file *d = vfs_open("/sys/bus/pci/devices", O_RDONLY | O_DIRECTORY, 0, &e);
    struct vfs_dirent de;
    while (d && vfs_readdir(d, &de) > 0) {
        char p[128];
        uint8_t c[4] = { 0, 0, 0, 0 };
        ksnprintf(p, sizeof p, "/sys/bus/pci/devices/%s/config", de.name);
        vfs_file *f = vfs_open(p, O_RDONLY, 0, &e);
        if (!f) continue;
        if (vfs_pread(f, c, 4, 8) == 4 && c[3] == 2 && c[2] == 0x80) card = 1;
        vfs_close(f);
    }
    if (d) vfs_close(d);
    if (exists(wifi_path())) card = 1;
    return card > 0;
}

/* what the fixed-address file says now: the one on trial, else the kept one */
static const char *cur_conf(void) { return exists(TRIAL) ? TRIAL : NCONF; }
static int nval(const char *name, const char *key, char *out, size_t cap)
{
    char k[40];
    ksnprintf(k, sizeof k, "%s.%s", name, key);
    return conf(cur_conf(), k, out, cap);
}

static void wifi_build(void)
{
    char *t = rd(wifi_path(), 16384), c[24], state[24], msg[160], ssid[48], b[120];
    int on = 0;
    field(t, "card", c, sizeof c);
    if (!strcmp(c, "on") || !strcmp(c, "starting")) { on = 1; on_ms = 0; }
    else if (on_ms && clock_ms() - on_ms < 15000) on = 1;       /* asked, the card starts */
    f_head("Wi-Fi");
    f_switch(ID_WIFI, 0, "Wi-Fi", werr, on);
    f_busy(on && strcmp(c, "on") && !werr);
    nwn = 0;
    if (!t) return;
    field(t, "message", msg, sizeof msg);
    field(t, "state", state, sizeof state);
    int in = field(t, "ssid", ssid, sizeof ssid), linked = in && !strcmp(state, "connected");
    if (on && msg[0]) f_state(ID_WSTATE, "State", msg);
    f_switch(ID_AUTO, 0, "Join saved networks when the computer starts", 0, field(t, "autoconnect", c, sizeof c) && c[0] == '1');
    if (on) {
        f_head("Networks in range");
        for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
            if (strncmp(l, "net ", 4) || nwn >= (int)KARRAY_SIZE(wn)) continue;
            char *f[4], line[160];
            size_t k = 0;
            int nf = 0;
            for (const char *s = l + 4; *s && *s != '\n' && k < sizeof line - 1; s++) line[k++] = *s;
            line[k] = 0;
            f[nf++] = line;
            for (char *s = line; *s && nf < 4; s++) if (*s == '\t') { *s = 0; f[nf++] = s + 1; }
            if (nf < 4) continue;
            struct wnet *w = &wn[nwn];
            strlcpy(w->ssid, f[0], sizeof w->ssid);
            w->open = !strcmp(f[2], "open");
            w->saved = f[3][0] == '1';
            int db = (int)kstrtol(f[1], 0, 10), here = in && !strcmp(ssid, w->ssid);
            ksnprintf(b, sizeof b, "%s signal, %s%s", db > -55 ? "Strong" : db > -70 ? "Good" : "Weak",
                      w->open ? "open: anyone nearby can read what is not encrypted" : "with a password", w->saved && !here ? ", saved" : "");
            f_item(here && linked ? ID_LEAVE : ID_NET, nwn, 0, w->ssid, b, here ? (linked ? "Connected" : "Joining...") : 0,
                   here && linked ? "Leave" : "Join", w->saved ? "Forget" : 0, 0);
            nwn++;
        }
        f_button(ID_SCAN, 0, nwn ? "Not here?" : "No network found yet", 0, "Look again");
    }
    int first = 1;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, "saved ", 6) || nwn >= (int)KARRAY_SIZE(wn)) continue;
        struct wnet *w = &wn[nwn];
        size_t k = 0;
        for (const char *s = l + 6; *s && *s != '\n' && k < sizeof w->ssid - 1; s++) w->ssid[k++] = *s;
        w->ssid[k] = 0;
        int seen = 0;
        for (int i = 0; i < nwn; i++) if (!strcmp(wn[i].ssid, w->ssid)) seen = 1;
        if (seen) continue;
        if (first) { f_head("Saved, not in range"); first = 0; }
        f_item(ID_SAVED, nwn, 0, w->ssid, 0, 0, "Forget", 0, 0);
        nwn++;
    }
    kmfree(t);
}
/* /proc/netwhy (net.ko): the step that an interface waits for; 0 when it works */
static const char *why_not(const char *name, char *b, size_t cap)
{
    char *t = rd("/proc/netwhy", 4096);
    size_t n = strlen(name), k = 0;
    for (char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, name, n) || strncmp(l + n, ": ", 2)) continue;
        for (l += n + 2; *l && *l != '\n' && k < cap - 1; l++) b[k++] = *l;
        break;
    }
    b[k] = 0;
    kmfree(t);
    if (!k || !strcmp(b, "works")) return 0;
    b[0] = (char)(b[0] >= 'a' && b[0] <= 'z' ? b[0] - 32 : b[0]);
    return b;
}
static void build(void)
{
    struct net_ifinfo in;
    char w[240];
    char a[20], b[120], v[40], g[20];
    int best = -1, rank = -1, ncable = 0;
    for (int i = 0; i < NET_IF_MAX && !net_if_info(i, &in); i++) {
        strlcpy(ifn[i], in.name, sizeof ifn[i]);
        int r = in.configured && in.gateway ? (in.link_up ? 2 : 0) + (in.name[0] != 'w') : -1;
        if (r > rank) { rank = r; best = i; }
    }
    f_head("In use");
    if (best < 0 || net_if_info(best, &in)) f_state(ID_USE, "Connection", "None: this computer is not in a network");
    else {
        net_format_ip(in.addr, a, sizeof a);
        ksnprintf(b, sizeof b, "%s, address %s", in.name[0] == 'w' ? "Wi-Fi" : "Cable", a);
        f_state(ID_USE, "Connection", b);
        if (rank >= 2) f_note("A cable is used before Wi-Fi when both work.");
    }
    name_get(b, sizeof b);
    f_item(ID_NAME, 0, 0, "Computer name", "What your router and the other computers see.", b, "Change", 0, 0);
    if (has_card()) wifi_build();
    for (int i = 0; i < NET_IF_MAX && !net_if_info(i, &in); i++) {
        if (!in.driver[0] && !in.configured) continue;
        int wl = in.name[0] == 'w', fixed = nval(in.name, "addr", v, sizeof v) && v[0];
        ksnprintf(b, sizeof b, wl ? "Addresses on Wi-Fi" : ncable ? "Cable %d" : "Cable", ncable + 1);
        if (!wl) ncable++;
        f_head(b);
        if (!wl) {
            if (in.link_up) ksnprintf(b, sizeof b, "Plugged in, %u Mb/s", in.mbps);
            else strlcpy(b, "Nothing plugged in", sizeof b);
            f_state(ID_CABLE, "Cable", b);
            if (why_not(in.name, w, sizeof w)) f_note(w);
        }
        f_choice(ID_HOW, i, "Address", 0, how, 2, fixed);
        net_format_ip(in.addr, a, sizeof a);
        if (fixed) f_item(ID_ADDR, i, 0, "Address / network size", 0, v, "Change", 0, 0);
        else f_state(ID_ADDR, "Address now", in.configured ? a : "None yet");
        net_format_ip(in.gateway, g, sizeof g);
        if (fixed) f_item(ID_GW, i, 0, "Router (gateway)", 0, nval(in.name, "gw", v, sizeof v) && v[0] ? v : "None", "Change", 0, 0);
        else if (in.configured) f_state(ID_GW, "Router (gateway)", in.gateway ? g : "None");
        int own = nval(in.name, "dns", v, sizeof v) && v[0];
        net_format_ip(in.dns[0], a, sizeof a);
        f_item(ID_DNS, i, 0, "Name server", "Finds the address of a website's name.", own ? v : in.dns[0] ? a : "None", "Change", own ? "From the network" : 0, 0);
    }
}

/* a new value on trial: the trial file is the kept one with this change */
static void undo(void) { dv_unlink(TRIAL); klog(KLOG_INFO, "settings: network address back"); }
static void keep(void)
{
    char *t = rd(TRIAL, 8192);
    int r = t ? save(NCONF, t, 0644) : -ENOENT;
    dv_unlink(TRIAL);
    kmfree(t);
    if (r) say_error("The new address could not be kept.", r);
    klog(KLOG_INFO, "settings: network address kept");
}
static int begin(void)
{
    if (exists(TRIAL)) return 0;
    char *t = rd(NCONF, 8192);
    int r = save(TRIAL, t ? t : "", 0644);
    kmfree(t);
    return r;
}
static int put(int i, const char *key, const char *v)
{
    char k[40];
    ksnprintf(k, sizeof k, "%s.%s", ifn[i], key);
    return conf_set(TRIAL, k, v);
}
static void tried(int r)
{
    if (r) { dv_unlink(TRIAL); say_error("The new address could not be tried.", r); return; }
    set_keep("Does the network still work?", undo, keep);
}
static int good(const char *t, int bits, int two)
{
    char b[64];
    uint32_t ip;
    strlcpy(b, t, sizeof b);
    char *s = strchr(b, bits ? '/' : ',');
    if (s) *s++ = 0;
    if (net_parse_ip(b, &ip) || !ip) return 0;
    if (bits) return s && kstrtol(s, 0, 10) >= 8 && kstrtol(s, 0, 10) <= 30;
    return !s || (two && !net_parse_ip(s, &ip) && ip);
}
static void typed(const char *t, int arg)
{
    int i = arg & 15, id = arg >> 4;
    char b[64];
    size_t k = 0;
    for (const char *s = t; *s && k < sizeof b - 1; s++) if (*s != ' ') b[k++] = *s;
    b[k] = 0;
    if (!good(b, id == ID_ADDR, id == ID_DNS) && !(id == ID_GW && !b[0])) {
        ui_message_box(set_win, "Network", id == ID_ADDR ? "Write it like 192.168.1.20/24: the address, then how many bits the network has."
                       : "Write an address like 192.168.1.1.", UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    int r = begin();
    if (!r) r = put(i, id == ID_ADDR ? "addr" : id == ID_GW ? "gw" : "dns", b[0] ? b : 0);
    tried(r);
}
static int bits_of(uint32_t m) { int n = 0; while (m & 0x80000000u) { n++; m <<= 1; } return n; }

/* ---- Wi-Fi */
static void wsay(int rc)
{
    if (rc >= 0) { werr = 0; return; }
    werr = rc == -ENODEV ? "No Wi-Fi card that DeviOS knows is in this computer." : rc == -ENOTCONN ? "The Wi-Fi service is not running." :
           "The Wi-Fi driver did not take that.";
    klog(KLOG_WARN, "settings: wifi: %s", kstrerror(rc));
}
static void join(int i, const char *pass)
{
    char c[160];
    ksnprintf(c, sizeof c, "connect %s\n%s", wn[i].ssid, pass);
    klog(KLOG_INFO, "settings: wifi join row %d", i);
    wsay(wr(wifi_path(), c));
    memset(c, 0, sizeof c);
}
static char want[40];
static void password(const char *t, int arg)
{
    (void)arg;
    size_t l = strlen(t);
    if (l < 8 || l > 63) { ui_message_box(set_win, "Wi-Fi password", "A Wi-Fi password has 8 to 63 characters.", UI_ICON_WARNING, 0, 0, 0); return; }
    for (int i = 0; i < nwn; i++) if (!strcmp(wn[i].ssid, want)) { join(i, t); return; }     /* the list may have moved meanwhile */
    ui_message_box(set_win, "Wi-Fi", "That network is no longer in range.", UI_ICON_WARNING, 0, 0, 0);
}
static void forget(int arg)
{
    char c[80];
    (void)arg;
    ksnprintf(c, sizeof c, "forget %s", want);
    klog(KLOG_INFO, "settings: wifi forget");
    wsay(wr(wifi_path(), c));
}
static void event(int id, int arg, int v)
{
    struct net_ifinfo in;
    char a[24], b[80], c[120];
    switch (id) {
    case ID_HOW:
        if (net_if_info(arg, &in)) return;
        if (v == (nval(ifn[arg], "addr", b, sizeof b) && b[0])) return;
        { int r = begin();
          if (v) {                                              /* starts with the address it has: nothing breaks */
              if (in.configured) net_format_ip(in.addr, a, sizeof a); else strlcpy(a, "192.168.1.20", sizeof a);
              ksnprintf(b, sizeof b, "%s/%d", a, in.configured ? bits_of(in.netmask) : 24);
              if (!r) r = put(arg, "addr", b);
              net_format_ip(in.gateway, a, sizeof a);
              if (!r && in.gateway) r = put(arg, "gw", a);
          } else { if (!r) r = put(arg, "addr", 0); if (!r) r = put(arg, "gw", 0); }
          tried(r); }
        break;
    case ID_ADDR: case ID_GW: case ID_DNS:
        if (id == ID_DNS && v == 1) { int r = begin(); if (!r) r = put(arg, "dns", 0); tried(r); break; }
        nval(ifn[arg], id == ID_ADDR ? "addr" : id == ID_GW ? "gw" : "dns", b, sizeof b);
        ask_text(id == ID_ADDR ? "Address" : id == ID_GW ? "Router" : "Name server",
                 id == ID_ADDR ? "The address and the size of the network, like 192.168.1.20/24:" : id == ID_GW ? "The router's address:"
                 : "The name server's address; a second one after a comma:", b, 0, typed, id << 4 | (arg & 15));
        break;
    case ID_NAME: name_ask(); break;
    case ID_WIFI: {
        int r;
        werr = 0;
        klog(KLOG_INFO, "settings: wifi %s", v ? "on" : "off");
        if (!v) { on_ms = 0; wsay(wr(wifi_path(), "off")); break; }
        r = exists(wifi_path()) ? 0 : devctl("modload ath10k");
        if (r >= 0) { on_ms = clock_ms(); r = wr(wifi_path(), "on"); }
        if (r < 0) on_ms = 0;
        wsay(r);
        break;
    }
    case ID_AUTO: wsay(wr(wifi_path(), v ? "autoconnect 1" : "autoconnect 0")); klog(KLOG_INFO, "settings: wifi at start %d", v); break;
    case ID_SCAN: wsay(wr(wifi_path(), "scan")); break;
    case ID_NET: case ID_LEAVE: case ID_SAVED:
        if (arg < 0 || arg >= nwn) break;
        strlcpy(want, wn[arg].ssid, sizeof want);
        if (id == ID_SAVED || v == 1) { ask("Forget this network", "Its password is removed from this computer. To join it again the password has to be typed.", "Forget", forget, 0); break; }
        if (id == ID_LEAVE) { klog(KLOG_INFO, "settings: wifi leave"); wsay(wr(wifi_path(), "disconnect")); break; }
        if (wn[arg].open || wn[arg].saved) { join(arg, ""); break; }
        ksnprintf(c, sizeof c, "The password of %s:", want);
        ask_text("Wi-Fi password", c, "", 1, password, 0);
        break;
    }
}
const struct page pg_net = { "network", "Network", G_NET, "network wifi wi-fi wlan net internet cable ethernet lan address ip dhcp dns gateway router computer name hostname host", build, event, 0 };
