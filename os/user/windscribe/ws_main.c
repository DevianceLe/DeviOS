/* ws_main.c -- windscribe: the window of dv-windscribe (ws.h).  The owner adds the files Windscribe's site made for the account, picks one and
 * presses Connect; the kill switch and "the local network too" are two ticks.  An OpenVPN file that asks for a login gets a small window with an
 * empty password box; what is typed there goes to openvpn's management socket and is forgotten. */
#include "ws.h"

#define MAXF 32
enum { C_LIST = 1, C_ADD, C_ADD_R, C_REMOVE, C_GO, C_KILL, C_LAN, C_GET, L_USER, L_PASS, L_OK, L_CANCEL, C_DIRECT, C_DIRECT_SAVE };

static ui_window *win;
static ui_widget *l_state, *l_info, *l_note, *list, *b_add, *b_rm, *b_go, *b_get, *c_kill, *c_lan, *t_direct, *b_direct;
static char files[MAXF][256];
static int nfiles, sel = -1, kill_on, lan_on, busy;
static char conf_path[256];

static void say(const char *t) { ui_message_box(win, "Windscribe", t, UI_ICON_INFO, 0, 0, 0); }
static const char *base(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }

/* ------------------------------------------------------------ the settings: paths and ticks, nothing of the files */
static void save(void)
{
    static char b[MAXF * 270 + 64];
    int n = ksnprintf(b, sizeof b, "kill %d\nlan %d\nlast %d\n", kill_on, lan_on, sel);
    for (int i = 0; i < nfiles; i++) n += ksnprintf(b + n, sizeof b - (size_t)n, "file %s\n", files[i]);
    vfs_write_all(conf_path, b, (size_t)n);
}
static void load(void)
{
    void *d;
    size_t n;
    if (vfs_read_all(conf_path, &d, &n, 64 * 1024) < 0) return;
    for (char *l = d, *nx; l && *l; l = nx) {
        nx = strchr(l, '\n');
        if (nx) *nx++ = 0;
        if (!strncmp(l, "kill ", 5)) kill_on = l[5] == '1';
        else if (!strncmp(l, "lan ", 4)) lan_on = l[4] == '1';
        else if (!strncmp(l, "last ", 5)) sel = (int)kstrtol(l + 5, 0, 10);
        else if (!strncmp(l, "file ", 5) && nfiles < MAXF) strlcpy(files[nfiles++], l + 5, sizeof files[0]);
    }
    kmfree(d);
    if (sel >= nfiles) sel = nfiles - 1;
}

/* ------------------------------------------------------------ left out of the VPN (docs/vpn.md) */
/* the words of NETVPN_DIRECT_FILE on one line (the default with no file); dv-netd turns them into net.ko's list while a VPN is up */
static void direct_load(char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0, o = 0;
    if (vfs_read_all(NETVPN_DIRECT_FILE, &d, &n, 16384) || !d) { strlcpy(out, NETVPN_DIRECT_DEFAULT, cap); return; }
    int skip = 0;
    for (size_t i = 0; i < n && o + 2 < cap; i++) {
        char c = ((char *)d)[i];
        if (c == '#') skip = 1;
        if (c == '\n') { skip = 0; c = ' '; }
        if (skip || (c == ' ' && (!o || out[o - 1] == ' '))) continue;
        out[o++] = c == '\t' || c == ',' ? ' ' : c;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = 0;
    kmfree(d);
}
static void direct_save(void)
{
    static char t[2048], b[2400];
    ui_widget_text(t_direct, t, sizeof t);
    for (char *p = t; *p; p++) if (*p == ',' || *p == ';' || *p == '\t') *p = ' ';
    int n = ksnprintf(b, sizeof b, "# Left out of the VPN (dv-windscribe, docs/vpn.md): host names or networks; they go by the card, as with no VPN.\n"
                      "# Names are looked up when a VPN comes up and every 5 minutes.\n%s\n", t);
    int r = vfs_write_all(NETVPN_DIRECT_FILE, b, (size_t)n);
    say(r < 0 ? "The list could not be saved." : ws.state == WS_UP ? "Saved. It counts within a minute." : "Saved. It counts while the VPN is on.");
    klog(KLOG_INFO, "windscribe: the list left out of the VPN %s", r < 0 ? "was not saved" : "was saved");
}

/* ------------------------------------------------------------ what the window shows */
static void fill(void)
{
    ui_list_clear(list);
    for (int i = 0; i < nfiles; i++) {
        int k = ws_kind_of(files[i]);
        char row[300];
        ksnprintf(row, sizeof row, "%s\t%s", base(files[i]), k == 'w' ? "WireGuard" : k == 'o' ? "OpenVPN" : "cannot be read");
        ui_list_add(list, row, 0);
    }
    if (sel >= 0) ui_list_select(list, sel);
}
static void human(char *o, size_t cap, uint64_t b)
{
    if (b >= 1u << 30) ksnprintf(o, cap, "%llu.%llu GB", (unsigned long long)(b >> 30), (unsigned long long)((b & ((1u << 30) - 1)) * 10 >> 30));
    else if (b >= 1u << 20) ksnprintf(o, cap, "%llu.%llu MB", (unsigned long long)(b >> 20), (unsigned long long)((b & ((1u << 20) - 1)) * 10 >> 20));
    else ksnprintf(o, cap, "%llu KB", (unsigned long long)(b >> 10));
}
void ws_changed(void *arg)
{
    (void)arg;
    static const char *const names[] = { "Off", "Starting...", "Connecting...", "Connected", "Turning off..." };
    char info[200], rx[24], tx[24];
    int have = ws_have_programs(), on = ws.state != WS_OFF;
    ui_widget_set_text(l_state, names[ws.state]);
    if (ws.state == WS_UP) {
        uint64_t s = (clock_ms() - ws.since_ms) / 1000;
        human(rx, sizeof rx, ws.rx);
        human(tx, sizeof tx, ws.tx);
        ksnprintf(info, sizeof info, "%s for %llu:%02llu:%02llu. Received %s, sent %s.%s", ws.kind == 'w' ? "WireGuard" : "OpenVPN",
                  (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60), rx, tx,
                  kill_on ? " The kill switch is on." : "");
    } else if (ws.state == WS_CONNECTING && ws.kind == 'w') strlcpy(info, "Waiting for the server's answer.", sizeof info);
    else if (ws.state == WS_CONNECTING || ws.state == WS_STARTING) strlcpy(info, kill_on ? "Connecting. The kill switch comes on when it is up." : "Connecting.", sizeof info);
    else if (!have) strlcpy(info, "WireGuard and OpenVPN come from the Alpine catalog: about 5 MB, once (Get the programs).", sizeof info);
    else if (ws.why[0]) strlcpy(info, ws.why, sizeof info);
    else if (!nfiles) strlcpy(info, "Add the WireGuard or OpenVPN file that Windscribe's site made for your account (its config generator).", sizeof info);
    else strlcpy(info, "Pick a file and press Connect.", sizeof info);
    ui_widget_set_text(l_info, info);
    ui_widget_set_text(b_go, on ? "Disconnect" : "Connect");
    ui_widget_enable(b_go, !busy && (on ? ws.state != WS_STOPPING && ws.state != WS_STARTING : have && sel >= 0 && sel < nfiles));
    ui_widget_enable(b_add, !on);
    ui_widget_enable(b_rm, !on && sel >= 0);
    ui_widget_enable(list, !on);
    ui_widget_show(b_get, !have);
    ui_widget_enable(b_get, !busy);
    ui_widget_enable(c_lan, kill_on);
}

/* ------------------------------------------------------------ the work, on a thread */
static struct { char path[256], user[128], pass[128]; int kill, lan; } job;
static void job_done(void *a) { (void)a; busy = 0; ws_changed(0); }
static void connect_task(void *a)
{
    (void)a;
    ws_connect(job.path, job.kill, job.lan, job.user[0] ? job.user : 0, job.pass);
    memset(job.user, 0, sizeof job.user);
    memset(job.pass, 0, sizeof job.pass);
    ui_post(job_done, 0);
}
static void disconnect_task(void *a) { (void)a; ws_disconnect(); ui_post(job_done, 0); }
static void get_task(void *a) { (void)a; ws_get_programs(); ui_post(job_done, 0); }
static void start(void)
{
    busy = 1;
    strlcpy(job.path, files[sel], sizeof job.path);
    job.kill = kill_on;
    job.lan = lan_on;
    ui_task_spawn(connect_task, 0);
    ws_changed(0);
}

/* the login for an OpenVPN file */
static struct { ui_window *w; ui_widget *user, *pass; } L;
static int login_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_CLOSE || ev->type == UI_EV_DESTROY) { L.w = 0; return 0; }
    if (ev->type != UI_EV_COMMAND) return 0;
    if (ev->command.id == L_CANCEL) { ui_window_close(L.w); L.w = 0; return 1; }
    if (ev->command.id == L_OK || ev->command.id == L_PASS) {
        ui_widget_text(L.user, job.user, sizeof job.user);
        ui_widget_text(L.pass, job.pass, sizeof job.pass);
        ui_widget_set_text(L.pass, "");
        if (!job.user[0] || !job.pass[0]) { memset(job.pass, 0, sizeof job.pass); return 1; }
        ui_window_close(L.w);
        L.w = 0;
        start();
        return 1;
    }
    if (ev->command.id == L_USER) { ui_widget_focus(L.pass); return 1; }
    return 0;
}
static void login_open(void)
{
    if (L.w) { ui_window_focus(L.w); return; }
    struct ui_window_desc d = { "Windscribe login", UI_POS_CENTER, 0, 420, 196, 0, 0, UI_WIN_DIALOG | UI_WIN_MODAL, UI_ICON_PROGRAM, win, login_event, 0, 0 };
    if (!(L.w = ui_window_open(&d))) return;
    ui_label(L.w, 16, 12, 388, 40, "The OpenVPN user name and password from Windscribe's config page (not the account's own).", UI_TEXT_WRAP | UI_LABEL_SMALL);
    ui_label(L.w, 16, 62, 110, 34, "User name", UI_VALIGN_MIDDLE);
    L.user = ui_textfield(L.w, 130, 62, 274, 34, "", L_USER);
    ui_label(L.w, 16, 106, 110, 34, "Password", UI_VALIGN_MIDDLE);
    L.pass = ui_textfield(L.w, 130, 106, 274, 34, "", L_PASS);
    ui_textfield_set_flags(L.pass, UI_TF_PASSWORD);
    ui_button(L.w, 190, 150, 100, 34, "Cancel", L_CANCEL);
    ui_button_set_style(ui_button(L.w, 304, 150, 100, 34, "Connect", L_OK), UI_BUTTON_DEFAULT);
    ui_widget_focus(L.user);
}

/* ------------------------------------------------------------ events */
static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_TIMER) { ws_poll(); if (ws.state == WS_UP) ws_changed(0); return 1; }
    if (ev->type != UI_EV_COMMAND && ev->type != UI_EV_CHANGED) return 0;
    switch (ev->command.id) {
    case C_LIST:
        sel = ui_list_selected(list);
        if (ev->type == UI_EV_COMMAND && sel >= 0 && ws.state == WS_OFF && !busy && ws_have_programs()) goto go;
        ws_changed(0);
        return 1;
    case C_ADD:
        if (ev->type == UI_EV_COMMAND) {
            char d[200];
            const char *h = dv_getenv("HOME");
            ksnprintf(d, sizeof d, "%s/Downloads", h ? h : "/home/user");
            ui_file_dialog(win, UI_FD_OPEN, "Add a WireGuard or OpenVPN file", d, "*.conf;*.ovpn", C_ADD_R);
        }
        return 1;
    case C_ADD_R:
        if (ev->command.value < 0 || !ev->command.text) return 1;
        if (!ws_kind_of(ev->command.text)) { say("This is not a WireGuard (.conf) or OpenVPN (.ovpn) file."); return 1; }
        for (int i = 0; i < nfiles; i++) if (!strcmp(files[i], ev->command.text)) { sel = i; fill(); ws_changed(0); return 1; }
        if (nfiles >= MAXF) { say("The list is full."); return 1; }
        strlcpy(files[nfiles], ev->command.text, sizeof files[0]);
        sel = nfiles++;
        save();
        fill();
        ws_changed(0);
        return 1;
    case C_REMOVE:
        if (ev->type != UI_EV_COMMAND || sel < 0 || sel >= nfiles) return 1;
        for (int i = sel; i + 1 < nfiles; i++) memcpy(files[i], files[i + 1], sizeof files[0]);
        nfiles--;
        if (sel >= nfiles) sel = nfiles - 1;
        save();
        fill();
        ws_changed(0);
        return 1;
    case C_KILL:
        kill_on = ui_widget_value(c_kill);
        save();
        if (ws.state == WS_UP) ws_kill_set(kill_on, lan_on);
        ws_changed(0);
        return 1;
    case C_LAN:
        lan_on = ui_widget_value(c_lan);
        save();
        if (ws.state == WS_UP && kill_on) ws_kill_set(1, lan_on);
        return 1;
    case C_DIRECT_SAVE:
    case C_DIRECT:
        if (ev->type == UI_EV_COMMAND) direct_save();
        return 1;
    case C_GET:
        if (ev->type == UI_EV_COMMAND && !busy) { busy = 1; ui_task_spawn(get_task, 0); ws_changed(0); }
        return 1;
    case C_GO:
        if (ev->type != UI_EV_COMMAND || busy) return 1;
        if (ws.state != WS_OFF) { busy = 1; ui_task_spawn(disconnect_task, 0); ws_changed(0); return 1; }
    go:
        if (sel < 0 || sel >= nfiles) return 1;
        save();
        if (ws_kind_of(files[sel]) == 'o' && ws_needs_login(files[sel])) { login_open(); return 1; }
        job.user[0] = 0;
        start();
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "windscribe")) return 1;
    const char *h = dv_getenv("HOME");
    char dir[200];
    ksnprintf(dir, sizeof dir, "%s/.config/dv-windscribe", h ? h : "/home/user");
    vfs_mkdir_p(dir, 0700);
    ksnprintf(conf_path, sizeof conf_path, "%s/settings", dir);
    load();
    ws_attach();
    struct ui_window_desc d = { "Windscribe", UI_POS_CENTER, 0, 520, 560, 0, 0, 0, ui_app_theme_icon("windscribe"), 0, on_event, 0, 0 };
    if (!d.icon) d.icon = UI_ICON_PROGRAM;
    if (!(win = ui_window_open(&d))) return 1;
    l_state = ui_label(win, 16, 12, 488, 40, "", UI_LABEL_HEADING | UI_VALIGN_MIDDLE);
    l_info = ui_label(win, 16, 54, 488, 44, "", UI_TEXT_WRAP);
    static const int cols[] = { 330, 150 };
    list = ui_list(win, 16, 106, 488, 168, C_LIST);
    ui_widget_set_private(list, 1);                     /* file names: the log gets the row number, never the name */
    ui_list_set_columns(list, cols, 2);
    b_add = ui_button(win, 16, 284, 100, 34, "Add...", C_ADD);
    b_rm = ui_button(win, 126, 284, 100, 34, "Remove", C_REMOVE);
    c_kill = ui_checkbox(win, 16, 330, 488, 28, "Kill switch: nothing goes out past the VPN", kill_on, C_KILL);
    c_lan = ui_checkbox(win, 40, 362, 464, 28, "but the local network can be reached", lan_on, C_LAN);
    ui_label(win, 16, 398, 488, 24, "Left out of the VPN (names or networks; your local networks always are):", UI_LABEL_SMALL | UI_VALIGN_MIDDLE);
    {
        static char dl[2048];
        direct_load(dl, sizeof dl);
        t_direct = ui_textfield(win, 16, 424, 378, 34, dl, C_DIRECT);
        b_direct = ui_button(win, 404, 424, 100, 34, "Save", C_DIRECT_SAVE);
    }
    b_get = ui_button(win, 16, 502, 200, 40, "Get the programs", C_GET);
    b_go = ui_button(win, 344, 502, 160, 40, "Connect", C_GO);
    ui_button_set_style(b_go, UI_BUTTON_DEFAULT);
    l_note = ui_label(win, 226, 502, 110, 40, "", UI_LABEL_SMALL);
    (void)l_note;
    fill();
    ui_timer_start(win, 1, 1000, 1);
    ws_changed(0);
    klog(KLOG_INFO, "windscribe: up, %d files, programs %s, %s", nfiles, ws_have_programs() ? "there" : "not yet", ws.state ? "a VPN is on" : "off");
    return ui_run();
}
