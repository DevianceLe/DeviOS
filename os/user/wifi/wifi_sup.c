/* wifi_sup.c -- dv-wifi's supplicant, moved out of the kernel's
 * wlan_sta.c (the station; its policy, its handshake and its log
 * lines are unchanged).  No I/O of its own:
 * Included (one translation unit) by both, after wlan_sec.c.
 *
 * STAYING ON (as before).  Once Wi-Fi is on with a saved network, the
 * station keeps one up: a failed try or a lost link retries after 2, 5, 10,
 * then every 30 s (the strongest saved network in range, preferring another
 * AP of the same name for a minute); a password refused 3 times stops and
 * notifies; nothing received for 10 s, a beacon miss or a kickout starts a
 * link check (ARP to the gateway each second, its answer within 4 s); associated with no
 * address for 60 s tries again.  Disconnect (the user's) stops it.
 *
 * THE GATEWAY'S SILENCE needs no event from the firmware and no quiet: other machines'
 * broadcasts go on when nothing else does (ws_gw_watch, below).
 *
 * SAVED NETWORKS: /etc/devios/wifi.conf (mode 0600), the SSID and the
 * PBKDF2 key in hex; the password itself is never kept or logged. */
#include "wifictl.h"

#define WS_SAVED_MAX  16
#define WS_BSS_MAX    48
#define WS_QUIET_MS   10000                     /* nothing received this long: check the link */
#define WS_PROBE_MS   4000                      /* how long the check waits for the gateway's answer */
#define WS_KICK_MS    300000                    /* the 3rd kickout within this time: reconnect whatever answers */
#define WS_GW_ASK_MS    10000                   /* the gateway unheard this long: ask it ... */
#define WS_GW_GAP_MS    2000                    /* ... this often */
#define WS_GW_SILENT_MS 20000                   /* no answer this long, WS_GW_ASKED asked: silent */
#define WS_GW_ASKED     5
#define WS_GW_LOST_MS   60000                   /* silent, traffic passes, but the AP acknowledges none of our ARP */
#define WS_GW_GOOD_MS   300000                  /* answering this long: the next silence starts from the first try */
#define WS_CONF "/etc/devios/wifi.conf"

struct ws_saved { uint8_t ssid_len; char ssid[33]; uint8_t open; uint8_t pmk[32]; };
struct ws_bss { struct wifi_bss b; uint64_t seen_ms; };

enum { PH_NONE, PH_SCAN, PH_JOIN, PH_HANDSHAKE, PH_KEYS, PH_AUTH };
enum { AS_NONE, AS_CONNECT, AS_RETRY, AS_STARTUP };

static const char *const ws_sec_name[] = { "open", "WEP", "WPA", "WPA2", "WPA3", "WPA2/WPA3", "802.1X", "OWE" };

static void sup_tx(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen);   /* the caller's */
static void sup_notify(const char *text);                                                       /* the caller's */

static struct {
    int state;
    char msg[128];
    /* the card */
    int card, card_up;
    uint8_t mac[6];
    /* the last scan */
    struct ws_bss bss[WS_BSS_MAX], nbss_tmp[WS_BSS_MAX];
    int nbss, ntmp, scan_asked, after_scan;
    uint64_t scan_t0, last_scan_ms;
    /* the network */
    char ssid[33];
    int ssid_len;
    uint8_t bssid[6];
    int sec, group_tkip;
    uint8_t rsn_ie[22];
    int rsn_len;
    /* keys */
    uint8_t pmk[32], ptk[48], anonce[32], snonce[32], gtk[32];
    uint8_t replay[8];
    int have_replay, gtk_len, gtk_idx, eapol_ver;
    int keys_in, m1_seen, mic_bad;
    int keyq[4], nkeyq;                         /* the kinds of WQ_KEY waiting for their WE_KEY */
    /* progress */
    int phase;
    uint64_t t0, deadline, connected_ms;
    int deauth, deauth_reason;
    /* requests */
    int req_connect, req_have_pass;
    char req_ssid[33], req_pass[64];
    uint32_t req_seq, done_seq;
    /* saved */
    struct ws_saved saved[WS_SAVED_MAX];
    int nsaved, autoconnect, conf_loaded;
    /* staying on */
    int want, fails, pw_fails, fail_pw, fail_final, user_pass;
    uint64_t retry_at;
    uint64_t last_rx_ms, probe_t0, probe_next;
    uint32_t rx_seen;
    uint8_t gw_seen;                            /* wifi_link.gw */
    uint64_t kick_ms[2];                        /* the last two kickouts on this link */
    int probing, configured;
    const char *probe_why;
    /* the gateway's silence */
    struct wifi_link lk, lk0;                   /* the last record, and the one when the gateway last answered */
    int lk_full;                                /* the driver counts what this needs */
    int gw_ever, gw_asked, gw_left;             /* it answered on this network; asked since; "left alone" is logged */
    char gw_ssid[33];
    uint64_t gw_ok_ms, gw_ask_ms, gw_good_ms;   /* last answer; last question; answering since */
    uint64_t uni_ms[5];                         /* the last 5 records in which traffic for us had come in */
    int mend_try, mend_open, mend_said, new_vdev;
    uint64_t mend_ms;
    uint8_t avoid[6];
    uint64_t avoid_until;
    uint32_t reconnects;
    /* what the kernel was told last */
    uint8_t st_sent[sizeof(struct wifi_state) + WS_SAVED_MAX * 33];
    int st_len;
} ws;

static void ws_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ws_say(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(ws.msg, sizeof ws.msg, fmt, ap);
    __builtin_va_end(ap);
    sup_tx(WQ_SAY, ws.msg, (uint32_t)strlen(ws.msg), 0, 0);
}

static void ws_mac_str(const uint8_t *m, char *b)
{
    ksnprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* -------------------------------------------------------------- the config */
static int ws_hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static int ws_unhex(const char *s, uint8_t *out, int cap)
{
    int n = 0;
    while (ws_hexval(s[0]) >= 0 && ws_hexval(s[1]) >= 0 && n < cap) { out[n++] = (uint8_t)(ws_hexval(s[0]) << 4 | ws_hexval(s[1])); s += 2; }
    return n;
}
static char *ws_hex(char *o, const uint8_t *p, int n)
{
    static const char h[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { *o++ = h[p[i] >> 4]; *o++ = h[p[i] & 15]; }
    *o = 0;
    return o;
}

static void ws_conf_load(void)
{
    char *b = 0;
    size_t n = 0;
    ws.conf_loaded = 1;
    ws.nsaved = 0;
    ws.autoconnect = 0;
    if (vfs_read_all(WS_CONF, (void **)&b, &n, 16384)) return;
    for (char *l = b; l && *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "autoconnect=", 12)) ws.autoconnect = l[12] == '1';
        else if (!strncmp(l, "network ", 8) && ws.nsaved < WS_SAVED_MAX) {
            struct ws_saved *s = &ws.saved[ws.nsaved];
            memset(s, 0, sizeof *s);
            const char *p = l + 8;
            int sl = ws_unhex(p, (uint8_t *)s->ssid, 32);
            p = strchr(p, ' ');
            if (sl > 0 && p) {
                s->ssid_len = (uint8_t)sl;
                p++;
                if (!strncmp(p, "open", 4)) s->open = 1;
                else if (ws_unhex(p, s->pmk, 32) != 32) sl = 0;
                if (sl) ws.nsaved++;
            }
        }
        l = e ? e + 1 : 0;
    }
    crypto_wipe(b, n);
    kmfree(b);
}

static void ws_conf_save(void)
{
    char *b = kmalloc(256 + WS_SAVED_MAX * 160);
    if (!b) return;
    char *o = b;
    o += ksnprintf(o, 200, "# DeviOS Wi-Fi: saved networks (Settings > Network). The SSID and the key derived\n"
                           "# from the password, in hex; the password itself is not kept.\nautoconnect=%d\n",
                   ws.autoconnect);
    for (int i = 0; i < ws.nsaved; i++) {
        struct ws_saved *s = &ws.saved[i];
        memcpy(o, "network ", 8);
        o += 8;
        o = ws_hex(o, (const uint8_t *)s->ssid, s->ssid_len);
        *o++ = ' ';
        if (s->open) o += ksnprintf(o, 8, "open");
        else o = ws_hex(o, s->pmk, 32);
        *o++ = '\n';
    }
    vfs_mkdir_p("/etc/devios", 0755);
    int err = netsys_write_file(WS_CONF, b, (size_t)(o - b), 0600);
    if (err) klog(KLOG_WARN, "wifi: could not save %s: %s", WS_CONF, kstrerror(err));
    crypto_wipe(b, (size_t)(o - b));
    kmfree(b);
}

static struct ws_saved *ws_saved_find(const char *ssid, int len)
{
    for (int i = 0; i < ws.nsaved; i++)
        if (ws.saved[i].ssid_len == len && !memcmp(ws.saved[i].ssid, ssid, (size_t)len)) return &ws.saved[i];
    return 0;
}

/* a network in the log: its place in the saved ones, 0 when it is not saved; never its name (the log goes to the PC) */
static int ws_num(const char *ssid)
{
    struct ws_saved *s = ws_saved_find(ssid, (int)strlen(ssid));
    return s ? (int)(s - ws.saved) + 1 : 0;
}

static void ws_forget(const char *ssid)
{
    int len = (int)strlen(ssid);
    struct ws_saved *s = ws_saved_find(ssid, len);
    if (!s) return;
    int i = (int)(s - ws.saved);
    memmove(&ws.saved[i], &ws.saved[i + 1], (size_t)(ws.nsaved - i - 1) * sizeof ws.saved[0]);
    ws.nsaved--;
    ws_conf_save();
    klog(KLOG_INFO, "wifi: forgot saved network %d", i + 1);
}

static void ws_remember(void)
{
    struct ws_saved *s = ws_saved_find(ws.ssid, ws.ssid_len);
    if (!s) {
        if (ws.nsaved >= WS_SAVED_MAX) memmove(&ws.saved[0], &ws.saved[1], (WS_SAVED_MAX - 1) * sizeof ws.saved[0]), ws.nsaved--;
        s = &ws.saved[ws.nsaved++];
    }
    memset(s, 0, sizeof *s);
    s->ssid_len = (uint8_t)ws.ssid_len;
    memcpy(s->ssid, ws.ssid, (size_t)ws.ssid_len);
    s->open = ws.sec == WSEC_OPEN;
    if (!s->open) memcpy(s->pmk, ws.pmk, 32);
    ws_conf_save();
}

/* the kernel's copy of what /proc/wifi shows (state, keep, retry_in, the saved names) */
static void ws_state_push(uint64_t now)
{
    uint8_t b[sizeof ws.st_sent];
    struct wifi_state s;
    memset(&s, 0, sizeof s);
    s.state = (uint8_t)ws.state;
    s.want = (uint8_t)ws.want;
    s.autoconnect = (uint8_t)ws.autoconnect;
    s.fails = (uint8_t)(ws.fails > 255 ? 255 : ws.fails);
    s.retry_in_ms = ws.retry_at > now ? (uint32_t)(ws.retry_at - now) : 0;
    s.retry_in_ms = (s.retry_in_ms + 999) / 1000 * 1000;   /* whole seconds: no record every tick */
    s.done_seq = ws.done_seq;
    s.busy = (uint8_t)(ws.req_connect || (ws.phase != PH_NONE && ws.user_pass));
    s.nsaved = (uint8_t)ws.nsaved;
    memcpy(b, &s, sizeof s);
    int n = (int)sizeof s;
    for (int i = 0; i < ws.nsaved; i++, n += 33) {
        b[n] = ws.saved[i].ssid_len;
        memset(b + n + 1, 0, 32);
        memcpy(b + n + 1, ws.saved[i].ssid, ws.saved[i].ssid_len);
    }
    if (n == ws.st_len && !memcmp(b, ws.st_sent, (size_t)n)) return;
    memcpy(ws.st_sent, b, (size_t)n);
    ws.st_len = n;
    sup_tx(WQ_STATE, b, (uint32_t)n, 0, 0);
}

/* --------------------------------------------------------- the handshake */
static void ws_rsn_build(void)
{
    static const uint8_t ie[22] = { 48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                                    1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
    memcpy(ws.rsn_ie, ie, sizeof ie);
    if (ws.group_tkip) ws.rsn_ie[7] = 2;
    ws.rsn_len = sizeof ie;
}

static void ws_send_eapol(const uint8_t *e, int len) { sup_tx(WQ_EAPOL, e, (uint32_t)len, 0, 0); }

static void ws_key_out(int kind)
{
    struct wifi_key k;
    memset(&k, 0, sizeof k);
    k.kind = (uint8_t)kind;
    if (kind == WK_PAIRWISE) { k.len = 16; memcpy(k.key, ws.ptk + 32, 16); }
    else { k.idx = (uint8_t)ws.gtk_idx; k.tkip = (uint8_t)ws.group_tkip; k.len = (uint8_t)ws.gtk_len; memcpy(k.key, ws.gtk, (size_t)ws.gtk_len); }
    if (ws.nkeyq < 4) ws.keyq[ws.nkeyq++] = kind;
    sup_tx(WQ_KEY, &k, sizeof k, 0, 0);
    crypto_wipe(&k, sizeof k);
}

/* one EAPOL-Key frame from the AP (4-way messages 1 and 3, group message 1) */
static void ws_eapol(const uint8_t *e, int len)
{
    struct ws_key k;
    uint8_t out[512];
    if (ws_parse(e, len, &k)) return;
    int ver = k.info & EK_VER_MASK;
    if (ver != 2 && ver != 1) { klog(KLOG_WARN, "wifi: EAPOL key descriptor version %d (not supported)", ver); return; }
    if (ws.have_replay && memcmp(k.replay, ws.replay, 8) <= 0 && (k.info & EK_MIC)) {
        klog(KLOG_WARN, "wifi: EAPOL replay counter went back: ignored");
        return;
    }
    ws.eapol_ver = e[0];
    if ((k.info & EK_PAIRWISE) && (k.info & EK_ACK) && !(k.info & EK_MIC)) {          /* message 1 */
        ws.m1_seen = 1;
        memcpy(ws.anonce, k.nonce, 32);
        rng_bytes(ws.snonce, 32);
        ws_ptk(ws.pmk, ws.bssid, ws.mac, ws.anonce, ws.snonce, ws.ptk);
        int n = ws_build(out, e[0], e[4], (uint16_t)(ver | EK_PAIRWISE | EK_MIC), k.replay, ws.snonce,
                         ws.rsn_ie, ws.rsn_len, ws.ptk);
        ws_send_eapol(out, n);
        klog(KLOG_INFO, "wifi: 4-way handshake: message 1 in, message 2 out");
        return;
    }
    if (!ws_mic_ok(ws.ptk, e, len)) {
        ws.mic_bad++;
        klog(KLOG_WARN, "wifi: EAPOL message with a bad MIC (wrong password?)");
        return;
    }
    memcpy(ws.replay, k.replay, 8);
    ws.have_replay = 1;
    uint8_t kd[256];
    int kdl = k.data_len;
    if (k.info & EK_ENCDATA) {
        if (ver != 2 || kdl < 24 || kdl > (int)sizeof kd + 8 || ws_unwrap(ws.ptk + 16, k.data, kdl, kd)) {
            klog(KLOG_WARN, "wifi: could not unwrap the key data");
            return;
        }
        kdl -= 8;
    } else {
        if (kdl > (int)sizeof kd) return;
        memcpy(kd, k.data, (size_t)kdl);
    }
    if ((k.info & EK_PAIRWISE) && (k.info & EK_INSTALL)) {                          /* message 3 */
        if (ws.phase != PH_HANDSHAKE) { crypto_wipe(kd, sizeof kd); return; }
        if (memcmp(k.nonce, ws.anonce, 32)) { klog(KLOG_WARN, "wifi: message 3 with another ANonce"); return; }
        int gl = ws_find_gtk(kd, kdl, ws.gtk, &ws.gtk_idx);
        ws.gtk_len = gl > 0 ? gl : 0;
        int n = ws_build(out, e[0], e[4], (uint16_t)(ver | EK_PAIRWISE | EK_MIC | EK_SECURE), k.replay, 0, 0, 0, ws.ptk);
        ws_send_eapol(out, n);
        klog(KLOG_INFO, "wifi: 4-way handshake: message 3 in, message 4 out (group key %d, %d bytes)", ws.gtk_idx, ws.gtk_len);
        /* the driver waits for message 4's completion before the pairwise key goes in */
        ws.nkeyq = 0;
        ws_key_out(WK_PAIRWISE);
        if (ws.gtk_len) ws_key_out(WK_GROUP);
        ws.phase = PH_KEYS;
        crypto_wipe(kd, sizeof kd);
        return;
    }
    if (!(k.info & EK_PAIRWISE) && (k.info & EK_ACK)) {                              /* group message 1 */
        int gl;
        if (e[4] == 2) gl = ws_find_gtk(kd, kdl, ws.gtk, &ws.gtk_idx);
        else { gl = kdl <= 32 ? kdl : -1; if (gl > 0) memcpy(ws.gtk, kd, (size_t)gl); ws.gtk_idx = (k.info >> 4) & 3; }
        crypto_wipe(kd, sizeof kd);
        if (gl <= 0) return;
        ws.gtk_len = gl;
        int n = ws_build(out, e[0], e[4], (uint16_t)(ver | EK_MIC | EK_SECURE), k.replay, 0, 0, 0, ws.ptk);
        ws_send_eapol(out, n);
        ws_key_out(WK_GROUP);
    }
}

/* ------------------------------------------------------------ teardown */
static void ws_leave(void)
{
    sup_tx(WQ_LEAVE, 0, 0, 0, 0);
    ws.phase = PH_NONE;
    ws.keys_in = 0;
    ws.nkeyq = 0;
    crypto_wipe(ws.ptk, sizeof ws.ptk);
    crypto_wipe(ws.gtk, sizeof ws.gtk);
}

static void ws_fail(const char *why)
{
    klog(KLOG_WARN, "wifi: FAILED to connect to network %d: %s", ws_num(ws.ssid), why);
    ws_say("Could not connect to %s: %s.", ws.ssid, why);
    ws_leave();
    ws.state = WS_FAILED;
}

/* --------------------------------------------------------------- connect */
static int ws_ie(const struct wifi_bss *b, int id, const uint8_t **v)
{
    for (int o = 0; o + 2 <= b->ie_len;) {
        int l = b->ie[o + 1];
        if (o + 2 + l > b->ie_len) break;
        if (b->ie[o] == id) { *v = b->ie + o + 2; return l; }
        o += 2 + l;
    }
    return -1;
}

/* an AP that just failed or went quiet: skipped for a minute while another one has its name */
static int ws_avoided(const struct ws_bss *b)
{
    return ws.avoid_until && clock_ms() < ws.avoid_until && !memcmp(b->b.bssid, ws.avoid, 6);
}
static void ws_avoid_current(void)
{
    memcpy(ws.avoid, ws.bssid, 6);
    ws.avoid_until = clock_ms() + 60000;
}

/* the strongest AP with this name (one that is avoided only when it is the only one); the list is strongest first */
static struct ws_bss *ws_find_bss(const char *ssid)
{
    struct ws_bss *any = 0;
    int l = (int)strlen(ssid);
    for (int i = 0; i < ws.nbss; i++)
        if (ws.bss[i].b.ssid_len == l && !memcmp(ws.bss[i].b.ssid, ssid, (size_t)l)) {
            if (!ws_avoided(&ws.bss[i])) return &ws.bss[i];
            if (!any) any = &ws.bss[i];
        }
    return any;
}

static void ws_scan(int after)
{
    ws.after_scan = after;
    if (ws.scan_asked) return;                  /* one is on its way: its end does it */
    ws.scan_asked = 1;
    ws.scan_t0 = clock_ms();
    sup_tx(WQ_SCAN, 0, 0, 0, 0);
}

static void ws_after_connect(void);

/* the second half of ws_connect: the network is in the scan table */
static void ws_join(const char *pass)
{
    char bs[18];
    struct ws_bss *sb = ws_find_bss(ws.ssid);
    if (!sb) { ws_fail("the network is not in range"); ws_after_connect(); return; }
    const struct wifi_bss *b = &sb->b;
    memcpy(ws.bssid, b->bssid, 6);
    ws.sec = b->sec;
    ws_mac_str(ws.bssid, bs);
    klog(KLOG_INFO, "wifi: connecting to network %d (access point ..%s, ch %d, %d dBm, %s)", ws_num(ws.ssid), bs + 15, b->chan, b->rssi, ws_sec_name[b->sec & 7]);
    if (b->sec != WSEC_OPEN && b->sec != WSEC_WPA2 && b->sec != WSEC_WPA23) {
        ws.fail_final = 1;
        ws_fail(b->sec == WSEC_WPA3 ? "it uses WPA3 only, which this driver does not do yet"
                : b->sec == WSEC_8021X ? "it needs an enterprise (802.1X) login, which this driver does not do"
                : b->sec == WSEC_WEP ? "it uses WEP, which is not supported (it is not safe)"
                : "its security type is not supported");
        ws_after_connect();
        return;
    }
    const uint8_t *v;
    int l;
    ws.rsn_len = 0;
    ws.group_tkip = 0;
    if (ws.sec != WSEC_OPEN) {
        if ((l = ws_ie(b, 48, &v)) >= 8) {
            if (v[2] == 0x00 && v[3] == 0x0f && v[4] == 0xac && v[5] == 2) ws.group_tkip = 1;
            else if (!(v[2] == 0x00 && v[3] == 0x0f && v[4] == 0xac && v[5] == 4)) { ws_fail("its group cipher is not supported"); ws_after_connect(); return; }
            int o = 6, np = v[o] | v[o + 1] << 8;
            o += 2 + 4 * np;
            if (o + 2 <= l) { int na = v[o] | v[o + 1] << 8; o += 2 + 4 * na; }
            if (o + 2 <= l && (v[o] & 0x40)) { ws_fail("it requires protected management frames, which this driver does not do yet"); ws_after_connect(); return; }
        }
        if (!b->ccmp) { ws_fail("it offers only TKIP, which is not supported"); ws_after_connect(); return; }
        ws_rsn_build();
        struct ws_saved *sv = ws_saved_find(ws.ssid, ws.ssid_len);
        if (pass && *pass) {
            int pl = (int)strlen(pass);
            if (pl < 8 || pl > 63) { ws.fail_pw = 1; ws_fail("a WPA2 password has 8 to 63 characters"); ws_after_connect(); return; }
            ws_say("Connecting to %s...", ws.ssid);
            uint64_t t = clock_ms();
            ws_pmk(pass, (const uint8_t *)ws.ssid, ws.ssid_len, ws.pmk);
            klog(KLOG_INFO, "wifi: key from the password in %u ms", (unsigned)(clock_ms() - t));
        } else if (sv && !sv->open) {
            memcpy(ws.pmk, sv->pmk, 32);
        } else {
            ws.state = WS_FAILED;
            ws.fail_final = 1;
            ws_say("%s needs a password.", ws.ssid);
            klog(KLOG_INFO, "wifi: network %d needs a password", ws_num(ws.ssid));
            ws_after_connect();
            return;
        }
    }
    ws_say("Connecting to %s...", ws.ssid);
    struct wifi_join j;
    memset(&j, 0, sizeof j);
    memcpy(j.bssid, ws.bssid, 6);
    j.ssid_len = (uint8_t)ws.ssid_len;
    memcpy(j.ssid, ws.ssid, (size_t)ws.ssid_len);
    j.sec = (uint8_t)ws.sec;
    j.rsn_len = (uint8_t)ws.rsn_len;
    memcpy(j.rsn_ie, ws.rsn_ie, (size_t)ws.rsn_len);
    j.rssi = b->rssi;
    j.t0_ms = (uint32_t)(clock_ms() - ws.t0);
    j.flags = ws.new_vdev ? WJ_NEW_VDEV : 0;
    ws.new_vdev = 0;
    ws.phase = PH_JOIN;
    ws.deadline = clock_ms() + 20000;           /* the driver's join takes 10 s at most */
    ws.deauth = 0;
    sup_tx(WQ_JOIN, &j, sizeof j, 0, 0);
}

/* join ssid with pass (0: the saved key, or none for an open network) */
static void ws_connect(const char *ssid, const char *pass)
{
    ws.fail_pw = ws.fail_final = 0;
    if (ws.state != WS_IDLE && ws.state != WS_FAILED) ws_leave();
    ws.have_replay = ws.m1_seen = ws.mic_bad = ws.keys_in = 0;
    memset(ws.bssid, 0, 6);
    strlcpy(ws.ssid, ssid, sizeof ws.ssid);
    ws.ssid_len = (int)strlen(ws.ssid);
    ws.state = WS_CONNECTING;
    ws.t0 = clock_ms();
    ws_say("Looking for %s...", ws.ssid);
    struct ws_bss *b = ws_find_bss(ssid);
    if (!b || clock_ms() - b->seen_ms > 60000) {
        /* scan first; the password waits in req_pass (wiped once used) */
        if (pass != ws.req_pass) {
            strlcpy(ws.req_pass, pass ? pass : "", sizeof ws.req_pass);
            ws.req_have_pass = pass != 0;
        }
        ws.phase = PH_SCAN;
        ws.deadline = clock_ms() + 40000;
        ws_scan(AS_CONNECT);
        return;
    }
    ws_join(pass);
}

/* the next try after a failure or a lost link: 2, 5, 10 s, then every 30 s */
static uint32_t ws_backoff_ms(void)
{
    static const uint16_t s[4] = { 2, 5, 10, 30 };
    return 1000u * s[ws.fails < 4 ? ws.fails : 3];
}
static void ws_schedule_retry(void)
{
    uint32_t d = ws_backoff_ms();
    ws.fails++;
    ws.retry_at = clock_ms() + d;
    klog(KLOG_INFO, "wifi: trying again in %u s (try %d)", d / 1000, ws.fails);
}

static void ws_disconnect(const char *why, int retry)
{
    if (ws.state == WS_IDLE && !ws.retry_at) return;
    if (ws.state == WS_CONNECTED) klog(KLOG_INFO, "wifi: disconnected from network %d: %s", ws_num(ws.ssid), why);
    if (ws.state != WS_IDLE) ws_leave();
    ws.state = WS_IDLE;
    ws.phase = PH_NONE;
    ws.probing = 0;
    if (retry && ws.want) {
        ws.reconnects++;
        ws_schedule_retry();
        ws_say("Lost %s (%s); reconnecting...", ws.ssid, why);
    } else {
        ws.retry_at = 0;
        ws_say(retry ? "Lost %s (%s)." : "Disconnected from %s.", ws.ssid, why);
    }
}

/* the saved key was refused again and again: stop, and ask the user (never loop on it) */
static void ws_password_refused(void)
{
    char m[128];
    ws.want = 0;
    ws.retry_at = 0;
    ws.state = WS_FAILED;
    klog(KLOG_WARN, "wifi: the password for network %d was refused %d times: not trying again until it is entered again",
         ws_num(ws.ssid), ws.pw_fails);
    ksnprintf(m, sizeof m, "The password for %s was not accepted. Enter it again in Settings > Network.", ws.ssid);
    ws_say("%s", m);
    sup_notify(m);
}

static void ws_take_request(void);

/* after every try: success, or what to do next */
static void ws_after_connect(void)
{
    ws.phase = PH_NONE;
    crypto_wipe(ws.req_pass, sizeof ws.req_pass);
    if (ws.state == WS_CONNECTED) {
        ws.want = 1;
        ws.fails = ws.pw_fails = 0;
        ws.retry_at = 0;
    } else if (ws.user_pass && (ws.fail_pw || ws.fail_final)) {   /* the user's own try: say why, and leave it */
        if (ws.want) ws.retry_at = clock_ms() + 30000;             /* back to the saved networks later */
    } else if (ws.fail_pw && ++ws.pw_fails >= 3) {
        ws_password_refused();
    } else {
        if (!ws.fail_pw && !ws.fail_final && (ws.bssid[0] | ws.bssid[1] | ws.bssid[2] | ws.bssid[3] | ws.bssid[4] | ws.bssid[5]))
            ws_avoid_current();                 /* the next try prefers another AP with this name */
        if (ws.want) ws_schedule_retry();
    }
    ws.user_pass = 0;
    if (ws.req_connect) ws_take_request();      /* one that came while this try ran */
}

/* the strongest saved network in the scan table (heard since since_ms), or 0 */
static struct ws_bss *ws_best_saved(uint64_t since_ms)
{
    struct ws_bss *any = 0;
    for (int i = 0; i < ws.nbss; i++) {
        struct ws_bss *b = &ws.bss[i];
        if (b->b.ssid_len && b->seen_ms >= since_ms && ws_saved_find(b->b.ssid, b->b.ssid_len)) {
            if (!ws_avoided(b)) return b;
            if (!any) any = b;
        }
    }
    return any;
}

static void ws_connect_saved(struct ws_bss *b)
{
    char ssid[33];
    memcpy(ssid, b->b.ssid, b->b.ssid_len);
    ssid[b->b.ssid_len] = 0;
    ws.user_pass = 0;
    ws_connect(ssid, 0);
}

/* a retry: scan again (ws_scan_done goes on), then the strongest saved network in range */
static void ws_retry(void)
{
    ws_say("Looking for saved networks...");
    ws.phase = PH_SCAN;
    ws.deadline = clock_ms() + 40000;
    ws_scan(AS_RETRY);
}

/* the card came up (its first scan is in): stay on a saved network */
static void ws_startup(void)
{
    if (ws.nsaved) ws.want = 1;                 /* Wi-Fi on with saved networks: stay on one of them */
    if (ws.req_connect) { ws_take_request(); return; }
    struct ws_bss *b = ws_best_saved(0);
    if (b) {
        klog(KLOG_INFO, "wifi: a saved network is in range: network %d", ws_num(b->b.ssid));
        ws_connect_saved(b);
    } else if (ws.want) {
        klog(KLOG_INFO, "wifi: no saved network in range yet");
        ws_schedule_retry();
        ws_say("No saved network in range; looking again in %u s.", ws_backoff_ms() / 1000);
    }
}

static void ws_scan_done(void)
{
    memcpy(ws.bss, ws.nbss_tmp, (size_t)ws.ntmp * sizeof ws.bss[0]);
    ws.nbss = ws.ntmp;
    ws.ntmp = 0;
    ws.scan_asked = 0;
    ws.last_scan_ms = clock_ms();
    int after = ws.after_scan;
    ws.after_scan = AS_NONE;
    if (!ws.card_up) return;
    if (after == AS_STARTUP) ws_startup();
    else if (after == AS_CONNECT && ws.phase == PH_SCAN) {
        ws.phase = PH_NONE;
        ws_join(ws.req_have_pass ? ws.req_pass : 0);
        crypto_wipe(ws.req_pass, sizeof ws.req_pass);
    } else if (after == AS_RETRY && ws.phase == PH_SCAN) {
        ws.phase = PH_NONE;
        struct ws_bss *b = ws_best_saved(ws.scan_t0);
        if (!b) {
            klog(KLOG_INFO, "wifi: no saved network in range");
            ws.state = WS_IDLE;
            ws_schedule_retry();
            ws_say("No saved network in range; looking again in %u s.", (unsigned)((ws.retry_at - clock_ms() + 999) / 1000));
            return;
        }
        ws_connect_saved(b);
    }
}

/* connected: is the link still alive?  The firmware's beacon-miss / kickout events, or nothing
 * received for WS_QUIET_MS, start a check: ARP to the gateway every second; no answer from it within
 * WS_PROBE_MS and the station reconnects (preferring another AP with the same name).
 *
 * only the gateway's answer to us counts.  Any received frame used to, and the other
 * machines' broadcasts never stop: the AP took nothing we sent
 * for minutes, the firmware said so 37 times, and each time a broadcast "answered" within a second,
 * so Wi-Fi stayed "connected" with the PC and the internet out of reach.  A link that works at the
 * check but is kicked out a third time in WS_KICK_MS is joined again too (healthy links had none). */
static void ws_watch(uint64_t now, int bmiss, int kickout)
{
    if (kickout) {
        int often = ws.kick_ms[1] && now - ws.kick_ms[1] < WS_KICK_MS;
        ws.kick_ms[1] = ws.kick_ms[0];
        ws.kick_ms[0] = now;
        if (often) {
            klog(KLOG_WARN, "wifi: the AP stopped acknowledging 3 times in %u minutes: reconnecting", WS_KICK_MS / 60000);
            ws_avoid_current();
            ws_disconnect("the signal was lost", 1);
            return;
        }
    }
    if (!ws.probing) {
        const char *why = bmiss ? "the firmware lost the AP's beacons" :
                          kickout ? "the firmware says the AP stopped acknowledging" :
                          now - ws.last_rx_ms > WS_QUIET_MS && !(ws.lk_full && ws.lk.gw & WL_GW) ?   /* else ws_gw_watch asks, with its pauses */
                              "nothing received for 10 s" : 0;
        if (!why) {
            /* associated but never got an address: try another AP / a fresh join */
            if (!ws.configured && now - ws.connected_ms > 60000) {
                ws_avoid_current();
                ws_disconnect("no address from the network in 60 s", 1);
            }
            return;
        }
        klog(KLOG_INFO, "wifi: %s: checking the link", why);
        ws.probing = 1;
        ws.probe_why = why;
        ws.probe_t0 = ws.probe_next = now;
    }
    if (now >= ws.probe_next) {
        sup_tx(WQ_PROBE, 0, 0, 0, 0);
        ws.probe_next = now + 1000;
    }
    if (now - ws.probe_t0 > WS_PROBE_MS) {
        klog(KLOG_WARN, "wifi: %s and nothing came back in %u s: reconnecting", ws.probe_why, WS_PROBE_MS / 1000);
        ws_avoid_current();
        ws_disconnect("the signal was lost", 1);
    }
}

/* the gateway must answer us now and then.  the test laptop's Wi-Fi was
 * of no use for eleven minutes: IP frames went out acknowledged, but (as far as that log counts, and in four
 * others) not our ARP frames, so nobody could look our address up and answer.  Why is not known;  The firmware reported
 * nothing (no kickout, no beacon loss) and broadcasts kept coming, so the check above never began.
 *
 * Unheard for WS_GW_ASK_MS, the gateway is asked every WS_GW_GAP_MS.  Silent for WS_GW_SILENT_MS:
 *   - traffic for us passes (in 5 of the last 20 s): left alone, unless the AP acknowledged none of our ARP
 *     frames for WS_GW_LOST_MS (a router that ignores ARP is behind an AP that still acknowledges);
 *   - a gateway that never answered on this network, our ARP acknowledged: left alone, that is its way;
 *   - else join again; silent again: join again, with the firmware's station interface made anew when our
 *     frames are the ones getting lost.  Then after 2, 5, 10, 30 minutes: a router that is off is not
 *     mended from here, and between the tries the link stays up. */
static void ws_gw_heard(uint64_t now)
{
    if (ws.mend_open) {
        klog(KLOG_INFO, "wifi: the gateway answers again, %u s after try %d", (unsigned)((now - ws.mend_ms) / 1000), ws.mend_try);
        ws.mend_open = 0;
    }
    if (!ws.gw_good_ms) ws.gw_good_ms = now;
    if (now - ws.gw_good_ms >= WS_GW_GOOD_MS) ws.mend_try = ws.mend_said = 0;
    ws.gw_ever = 1;
    ws.gw_ok_ms = now;
    ws.gw_asked = ws.gw_left = 0;
    ws.lk0 = ws.lk;
}

static void ws_gw_start(uint64_t now)           /* a new link: its 20 s start here */
{
    ws.gw_ok_ms = now;
    ws.gw_ask_ms = ws.gw_good_ms = 0;
    ws.gw_asked = ws.gw_left = 0;
    memset(ws.uni_ms, 0, sizeof ws.uni_ms);
    ws.lk0 = ws.lk;
}

static void ws_gw_watch(uint64_t now)
{
    static const uint16_t wait_s[] = { 0, 0, 120, 300, 600, 1800 };
    if (!ws.lk_full || !ws.configured || !(ws.lk.gw & WL_GW)) { ws_gw_start(now); return; }
    if (now - ws.gw_ok_ms < WS_GW_ASK_MS) return;
    if (now - ws.gw_ask_ms >= WS_GW_GAP_MS) {
        ws.gw_ask_ms = now;
        ws.gw_asked++;
        sup_tx(WQ_PROBE, 0, 0, 0, 0);
    }
    uint64_t silent = now - ws.gw_ok_ms;
    if (silent < WS_GW_SILENT_MS || ws.gw_asked <= WS_GW_ASKED) return;
    ws.gw_good_ms = 0;
    const struct wifi_link *l = &ws.lk, *o = &ws.lk0;
    int lost = l->arp_noack - o->arp_noack >= WS_GW_ASKED - 1 && l->arp_ok == o->arp_ok;
    int flows = ws.uni_ms[4] && now - ws.uni_ms[4] <= WS_GW_SILENT_MS;
    int left = flows ? !(lost && silent >= WS_GW_LOST_MS) : !lost && !ws.gw_ever;
    int t = ws.mend_try < 5 ? ws.mend_try : 5;
    if (!left && ws.mend_try && now - ws.mend_ms < 1000u * wait_s[t]) return;
    if (left && ws.gw_left) return;
    char n[260];
    ksnprintf(n, sizeof n, "sent %u, acknowledged %u, not %u; ARP sent %u, acknowledged %u, not %u; received for us %u, for all %u; "
              "%u in the card, %u waiting", l->tx - o->tx, l->tx_ok - o->tx_ok, l->tx_noack - o->tx_noack, l->arp_tx - o->arp_tx,
              l->arp_ok - o->arp_ok, l->arp_noack - o->arp_noack, l->rx_uni - o->rx_uni, l->rx_group - o->rx_group, l->slots, l->queue);
    if (left) {
        ws.gw_left = 1;
        klog(KLOG_INFO, "wifi: the gateway has not answered for %u s, but %s: left alone (%s)", (unsigned)(silent / 1000),
             flows ? "traffic passes" : "it never did here", n);
        return;
    }
    ws.mend_try++;
    ws.mend_open = 1;
    ws.mend_ms = now;
    ws.new_vdev = lost && ws.mend_try == 2;
    klog(KLOG_WARN, "wifi: the gateway has not answered for %u s (asked %d times): joining again%s, try %d (%s)", (unsigned)(silent / 1000),
         ws.gw_asked, ws.new_vdev ? " with a new station interface" : "", ws.mend_try, n);
    if (ws.mend_try >= 2 && l->alone && !ws.mend_said) {      /* the first try did not help, and there is no other way out */
        ws.mend_said = 1;
        sup_notify("Wi-Fi stopped answering. DeviOS is reconnecting.");
    }
    ws_avoid_current();
    ws_disconnect("it stopped answering", 1);
}

/* the handshake did not finish (timeout, or the AP sent us away) */
static void ws_handshake_failed(void)
{
    /* our message 2 not answered, a bad MIC, or sent away with "4-way handshake timeout" (15) or
     * "previous authentication no longer valid" (2): the key does not match */
    ws.fail_pw = ws.mic_bad || (ws.m1_seen && !ws.have_replay) ||
                 (ws.deauth && (ws.deauth_reason == 15 || ws.deauth_reason == 2));
    ws_fail(ws.mic_bad || (ws.m1_seen && !ws.have_replay) ? "the password is wrong" :
            ws.deauth ? "the AP sent us away during the handshake" : "the AP did not finish the handshake");
    ws_after_connect();
}

static void ws_authorize(void)
{
    ws.phase = PH_AUTH;
    ws.deadline = clock_ms() + 5000;
    sup_tx(WQ_AUTHORIZE, 0, 0, 0, 0);
}

/* the next waiting request (connect) */
static void ws_take_request(void)
{
    if (!ws.req_connect || !ws.card_up || ws.phase != PH_NONE) return;
    ws.req_connect = 0;
    ws.done_seq = ws.req_seq;
    if (ws.state == WS_CONNECTED && !strcmp(ws.req_ssid, ws.ssid) && !ws.req_have_pass) {
        klog(KLOG_INFO, "wifi: already connected to network %d", ws_num(ws.ssid));
        ws_say("Connected to %s.", ws.ssid);
        return;
    }
    char pass[64];
    strlcpy(pass, ws.req_pass, sizeof pass);
    ws.retry_at = 0;
    ws.user_pass = ws.req_have_pass;
    if (ws.user_pass) ws.pw_fails = 0;          /* a new password: count again */
    int hp = ws.req_have_pass;
    ws_connect(ws.req_ssid, hp ? pass : 0);
    crypto_wipe(pass, sizeof pass);
}

/* a request from /proc/wifi or the `wifi` command (the driver forwards them) */
static void ws_request(uint32_t seq, char *b, int n)
{
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r') && strncmp(b, "connect ", 8)) b[--n] = 0;
    if (!strcmp(b, "disconnect")) {
        ws.want = 0;                            /* the user's choice: no reconnecting */
        ws.req_connect = 0;
        ws.phase = PH_NONE;                     /* a try in progress ends here */
        ws_disconnect("you asked", 0);
    } else if (!strncmp(b, "forget ", 7)) {
        ws_forget(b + 7);
        if (!strcmp(b + 7, ws.ssid) && ws.state != WS_IDLE) {
            ws.want = 0;
            ws.phase = PH_NONE;
            ws_disconnect("you asked", 0);
        }
    } else if (!strncmp(b, "autoconnect ", 12)) {
        ws.autoconnect = b[12] == '1';
        ws_conf_save();
    } else if (!strncmp(b, "connect ", 8)) {
        char *nl = strchr(b + 8, '\n');
        if (nl) *nl = 0;
        if (b[8] && strlen(b + 8) <= 32) {
            strlcpy(ws.req_ssid, b + 8, sizeof ws.req_ssid);
            ws.req_have_pass = nl && nl[1];
            ws.req_pass[0] = 0;
            if (ws.req_have_pass) {
                char *e = nl + 1 + strlen(nl + 1);
                while (e > nl + 1 && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
                strlcpy(ws.req_pass, nl + 1, sizeof ws.req_pass);
            }
            ws.req_connect = 1;
            ws.req_seq = seq;
            ws_say("Connecting to %s...", ws.req_ssid);
            ws_take_request();                  /* now, or when the card is up / the try running ends */
            ws_state_push(clock_ms());
            return;
        }
    }
    ws.done_seq = seq;
}

/* ------------------------------------------------------------ the events */
static void sup_event(uint32_t op, const uint8_t *p, uint32_t len)
{
    uint64_t now = clock_ms();
    if (op == WE_CARD && len >= sizeof(struct wifi_card)) {
        struct wifi_card c;
        memcpy(&c, p, sizeof c);
        memcpy(ws.mac, c.mac, 6);
        int was = ws.card_up;
        ws.card = c.state;
        ws.card_up = c.state == WC_UP;
        if (!ws.card_up) {                      /* off, failed or crashed: nothing joined any more */
            ws.state = WS_IDLE;
            ws.phase = PH_NONE;
            ws.retry_at = 0;
            ws.probing = ws.scan_asked = 0;
            ws.after_scan = AS_NONE;
            if (c.stopped_by_user || c.user_off) ws.want = 0;
        } else if (c.joined) {                  /* dv-wifi started again: the link goes on */
            ws.ssid_len = c.ssid_len > 32 ? 32 : c.ssid_len;
            memcpy(ws.ssid, c.ssid, (size_t)ws.ssid_len);
            ws.ssid[ws.ssid_len] = 0;
            memcpy(ws.bssid, c.bssid, 6);
            ws.sec = c.sec;
            ws.state = WS_CONNECTED;
            ws.phase = PH_NONE;
            ws.connected_ms = ws.last_rx_ms = now;
            ws.configured = 1;
            ws_gw_start(now);
            if (ws.nsaved) ws.want = 1;
            klog(KLOG_INFO, "wifi: dv-wifi takes over the link to network %d (a group rekey reconnects it)", ws_num(ws.ssid));
        } else if (!was || c.fresh) {
            ws.state = WS_IDLE;
            ws.want = ws.fails = ws.pw_fails = ws.probing = 0;
            ws.retry_at = 0;
            ws.phase = PH_NONE;
            if (c.fresh) { ws.after_scan = AS_STARTUP; ws.scan_asked = 1; }   /* the driver's own first scan */
            else ws_scan(AS_STARTUP);
        }
    } else if (op == WE_BSS && len >= sizeof(struct wifi_bss) - WIFI_IE_MAX) {
        if (ws.ntmp < WS_BSS_MAX) {
            struct ws_bss *b = &ws.nbss_tmp[ws.ntmp++];
            memset(b, 0, sizeof *b);
            memcpy(&b->b, p, len < sizeof b->b ? len : sizeof b->b);
            if (b->b.ie_len > WIFI_IE_MAX || sizeof b->b - WIFI_IE_MAX + b->b.ie_len > len) b->b.ie_len = 0;
            b->b.ssid[32] = 0;
            if (b->b.ssid_len > 32) b->b.ssid_len = 32;
            b->seen_ms = now > b->b.age_ms ? now - b->b.age_ms : 0;
        }
    } else if (op == WE_SCAN) {
        ws_scan_done();
    } else if (op == WE_JOIN && len >= sizeof(struct wifi_joined) && ws.phase == PH_JOIN) {
        struct wifi_joined j;
        memcpy(&j, p, sizeof j);
        j.why[sizeof j.why - 1] = 0;
        if (j.rc) {
            ws.phase = PH_NONE;
            klog(KLOG_WARN, "wifi: FAILED to connect to network %d: %s", ws_num(ws.ssid), j.why);
            ws_say("Could not connect to %s: %s.", ws.ssid, j.why);
            ws.state = WS_FAILED;               /* the driver has torn its side down */
            ws_after_connect();
        } else if (ws.sec != WSEC_OPEN) {
            ws.state = WS_HANDSHAKE;
            ws.phase = PH_HANDSHAKE;
            ws.deadline = now + 8000;
            ws_say("Checking the password for %s...", ws.ssid);
        } else {
            ws_authorize();
        }
    } else if (op == WE_EAPOL) {
        if (ws.state == WS_HANDSHAKE || ws.state == WS_CONNECTED) ws_eapol(p, (int)len);
    } else if (op == WE_KEY && len >= 4) {
        int32_t rc;
        memcpy(&rc, p, 4);
        int kind = ws.nkeyq ? ws.keyq[0] : WK_GROUP;
        if (ws.nkeyq) memmove(ws.keyq, ws.keyq + 1, (size_t)--ws.nkeyq * sizeof ws.keyq[0]);
        if (ws.phase == PH_KEYS) {
            if (kind == WK_PAIRWISE) ws.keys_in = !rc;   /* the driver logged why not */
            else if (rc) klog(KLOG_ERR, "wifi: the group key did not go in: %s", kstrerror(rc));
            if (!ws.nkeyq && ws.keys_in) {
                klog(KLOG_INFO, "wifi: keys installed");
                ws_authorize();
            } else if (!ws.nkeyq) ws.phase = PH_HANDSHAKE;    /* no key: the handshake's deadline decides */
        } else if (kind == WK_GROUP && ws.state == WS_CONNECTED) {
            klog(KLOG_INFO, "wifi: new group key %d%s", ws.gtk_idx, rc ? " (not installed)" : "");
        }
    } else if (op == WE_UP && ws.phase == PH_AUTH) {
        ws.state = WS_CONNECTED;
        ws.connected_ms = ws.last_rx_ms = now;
        ws.probing = 0;
        ws.kick_ms[0] = ws.kick_ms[1] = 0;
        ws.configured = 0;
        ws_gw_start(now);
        if (strcmp(ws.gw_ssid, ws.ssid)) {      /* another network: nothing is known of its gateway */
            strlcpy(ws.gw_ssid, ws.ssid, sizeof ws.gw_ssid);
            ws.gw_ever = ws.mend_try = ws.mend_open = ws.mend_said = 0;
        }
        ws_remember();
        ws_after_connect();
    } else if (op == WE_LINK && len >= WL_OLD) {
        struct wifi_link l;
        memset(&l, 0, sizeof l);
        memcpy(&l, p, len < sizeof l ? len : sizeof l);
        ws.lk_full = len >= sizeof l;
        ws.configured = l.configured;
        if (l.deauth && !ws.deauth) { ws.deauth = 1; ws.deauth_reason = l.deauth_reason; }
        if (ws.phase == PH_HANDSHAKE || ws.phase == PH_KEYS) {
            if (ws.deauth) ws_handshake_failed();
        } else if (ws.state == WS_CONNECTED) {
            int rx = 0;
            if (l.rx_data != ws.rx_seen) {
                ws.rx_seen = l.rx_data;
                ws.last_rx_ms = now;
                rx = 1;
            }
            /* no gateway to ask yet (or a driver that does not count its answers): any frame will do */
            if (ws.probing && (l.gw & WL_GW ? l.gw != ws.gw_seen : rx)) {
                klog(KLOG_INFO, "wifi: the link answers again (after %u ms)", (unsigned)(now - ws.probe_t0));
                ws.probing = 0;
            }
            int heard = (l.gw & WL_GW) && (ws.gw_seen & WL_GW) && l.gw != ws.gw_seen;
            if (l.rx_uni != ws.lk.rx_uni) {
                memmove(ws.uni_ms + 1, ws.uni_ms, sizeof ws.uni_ms - sizeof ws.uni_ms[0]);
                ws.uni_ms[0] = now;
            }
            ws.lk = l;
            if (heard) ws_gw_heard(now);
            ws.gw_seen = l.gw;
            if (ws.deauth) {
                klog(KLOG_INFO, "wifi: the AP sent us away (reason %d)", ws.deauth_reason);
                ws_disconnect(ws.deauth_reason == 15 || ws.deauth_reason == 2 ? "the AP asked for the password again"
                              : "the AP ended the connection", 1);
            } else {
                ws_watch(now, l.bmiss, l.kickout);
            }
        }
    } else if (op == WE_REQ && len >= 4) {
        char b[161];
        uint32_t seq;
        memcpy(&seq, p, 4);
        int n = (int)len - 4 < 160 ? (int)len - 4 : 160;
        memcpy(b, p + 4, (size_t)n);
        b[n] = 0;
        ws_request(seq, b, n);
        crypto_wipe(b, sizeof b);
    }
    ws_state_push(now);
}

/* the timers (every 100 ms or so) */
static void sup_tick(void)
{
    uint64_t now = clock_ms();
    if (ws.phase != PH_NONE && ws.deadline && now > ws.deadline) {
        int ph = ws.phase;
        ws.deadline = 0;
        if (ph == PH_HANDSHAKE || ph == PH_KEYS) ws_handshake_failed();
        else {
            ws_fail(ph == PH_SCAN ? "the scan did not finish" : ph == PH_JOIN ? "the Wi-Fi card did not answer"
                                                                 : "the link did not come up");
            ws.scan_asked = 0;
            ws_after_connect();
        }
    }
    if (ws.state == WS_CONNECTED && ws.phase == PH_NONE) {
        ws_watch(now, 0, 0);
        if (ws.state == WS_CONNECTED && !ws.probing) ws_gw_watch(now);
    }
    if (ws.card_up && ws.phase == PH_NONE && (ws.state == WS_IDLE || ws.state == WS_FAILED) && ws.retry_at &&
        now >= ws.retry_at) {
        ws.retry_at = 0;
        ws_retry();
    }
    ws_state_push(now);
}

/* dv-wifi starts: the saved networks, the kernel's copy of them */
static void sup_start(void)
{
    ws_conf_load();
    ws_state_push(clock_ms());
}
