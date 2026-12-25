#include <stdint.h>
#include <stddef.h>
#ifdef WLAN_HOST_TEST
#include <string.h>
#include <errno.h>
#else
#include "klib.h"             /* memcpy, strlen, errno codes: the OS's compiler has no libc headers */
#endif
/* wlan_scan.c -- the networks a scan found.  Generic
 * 802.11: beacons and probe responses go in (wlan_rx_mgmt), a table of
 * BSSes comes out (wlan_bss[], wlan_list).  Included by ath10k.c. */

#define WLAN_MAX_BSS    64
#define WLAN_IE_MAX     256                     /* the IEs we keep per BSS (RSN, rates, HT) */

/* security, as the list shows it */
#define WSEC_OPEN       0
#define WSEC_WEP        1
#define WSEC_WPA        2                       /* WPA1 (vendor IE), TKIP */
#define WSEC_WPA2       3                       /* RSN with PSK */
#define WSEC_WPA3       4                       /* RSN with SAE only */
#define WSEC_WPA23      5                       /* RSN with PSK and SAE (transition) */
#define WSEC_8021X      6                       /* enterprise */
#define WSEC_OWE        7

struct wlan_bss {
    uint8_t  used;
    uint8_t  bssid[6];
    uint8_t  ssid_len;
    char     ssid[33];
    uint16_t freq;
    uint8_t  chan;
    int8_t   rssi;
    uint8_t  sec;
    uint8_t  ccmp;                              /* RSN pairwise has CCMP */
    uint16_t capab, beacon_int;
    uint64_t seen_ms;
    uint16_t ie_len;
    uint8_t  ie[WLAN_IE_MAX];                   /* SSID, rates, RSN, HT cap: what assoc requests copy */
};

static struct wlan_bss wlan_bss[WLAN_MAX_BSS];
static uint32_t wlan_beacons;                   /* frames seen since the scan started */

static const char *const wlan_sec_name[] = {
    "open", "WEP", "WPA", "WPA2", "WPA3", "WPA2/WPA3", "802.1X", "OWE",
};

static int wlan_freq_chan(int f)
{
    if (f == 2484) return 14;
    if (f >= 2412 && f <= 2472) return (f - 2407) / 5;
    if (f >= 5000 && f <= 5925) return (f - 5000) / 5;
    return 0;
}
static int wlan_chan_freq(int c)
{
    if (c == 14) return 2484;
    if (c >= 1 && c <= 13) return 2407 + 5 * c;
    if (c >= 32 && c <= 177) return 5000 + 5 * c;
    return 0;
}

/* RSN IE body (after id and len): which AKMs and whether CCMP is offered */
static void wlan_rsn(const uint8_t *p, int l, int *psk, int *sae, int *eap, int *owe, int *ccmp)
{
    if (l < 2) return;
    int o = 2;                                  /* version */
    if (o + 4 > l) { *eap = 1; *ccmp = 1; return; }   /* the standard's defaults: CCMP, 802.1X */
    o += 4;                                     /* group cipher */
    if (o + 2 > l) return;
    int n = p[o] | p[o + 1] << 8;
    o += 2;
    for (int i = 0; i < n && o + 4 <= l; i++, o += 4)
        if (p[o] == 0x00 && p[o + 1] == 0x0f && p[o + 2] == 0xac && p[o + 3] == 4) *ccmp = 1;
    if (o + 2 > l) return;
    n = p[o] | p[o + 1] << 8;
    o += 2;
    for (int i = 0; i < n && o + 4 <= l; i++, o += 4) {
        if (p[o] != 0x00 || p[o + 1] != 0x0f || p[o + 2] != 0xac) continue;
        switch (p[o + 3]) {
        case 1: case 3: case 5: case 11: case 12: case 13: *eap = 1; break;
        case 2: case 6: *psk = 1; break;
        case 8: case 9: case 24: case 25: *sae = 1; break;
        case 18: *owe = 1; break;
        default: break;
        }
    }
}

/* A management frame from the air.  freq in MHz, rssi in dBm. */
static void wlan_rx_mgmt(const uint8_t *f, int len, int freq, int rssi, uint64_t now_ms)
{
    if (len < 24 + 12) return;
    int stype = f[0] >> 4, type = (f[0] >> 2) & 3;
    if (type != 0 || (stype != 8 && stype != 5)) return;   /* beacons and probe responses */
    wlan_beacons++;
    const uint8_t *bssid = f + 16;
    const uint8_t *body = f + 24;
    int capab = body[10] | body[11] << 8, bint = body[8] | body[9] << 8;
    const uint8_t *ie = body + 12;
    int iel = len - 36;

    char ssid[33];
    int ssid_len = 0, ds_chan = 0, ht_chan = 0, wpa1 = 0;
    int psk = 0, sae = 0, eap = 0, owe = 0, ccmp = 0, rsn = 0;
    ssid[0] = 0;
    for (int o = 0; o + 2 <= iel;) {
        int id = ie[o], l = ie[o + 1];
        if (o + 2 + l > iel) break;
        const uint8_t *v = ie + o + 2;
        if (id == 0 && l <= 32) { memcpy(ssid, v, (size_t)l); ssid[l] = 0; ssid_len = l; }
        else if (id == 3 && l >= 1) ds_chan = v[0];
        else if (id == 61 && l >= 1) ht_chan = v[0];
        else if (id == 48) { rsn = 1; wlan_rsn(v, l, &psk, &sae, &eap, &owe, &ccmp); }
        else if (id == 221 && l >= 4 && v[0] == 0x00 && v[1] == 0x50 && v[2] == 0xf2 && v[3] == 1) wpa1 = 1;
        o += 2 + l;
    }
    int chan = ds_chan ? ds_chan : ht_chan ? ht_chan : wlan_freq_chan(freq);
    if (chan && wlan_chan_freq(chan)) freq = wlan_chan_freq(chan);   /* the AP's own channel, not where we heard it */

    struct wlan_bss *b = 0, *freeb = 0, *oldest = &wlan_bss[0];
    for (int i = 0; i < WLAN_MAX_BSS; i++) {
        struct wlan_bss *x = &wlan_bss[i];
        if (x->used && !memcmp(x->bssid, bssid, 6)) { b = x; break; }
        if (!x->used && !freeb) freeb = x;
        if (x->used && x->seen_ms < oldest->seen_ms) oldest = x;
    }
    if (!b) {
        b = freeb ? freeb : oldest;
        memset(b, 0, sizeof *b);
        memcpy(b->bssid, bssid, 6);
        b->used = 1;
        b->rssi = (int8_t)rssi;
    }
    /* hidden networks send an empty or zeroed SSID in beacons: keep a name a probe response gave */
    int hidden = ssid_len == 0 || ssid[0] == 0;
    if (!hidden || !b->ssid_len) {
        memcpy(b->ssid, ssid, (size_t)ssid_len + 1);
        b->ssid_len = (uint8_t)ssid_len;
    }
    b->freq = (uint16_t)freq;
    b->chan = (uint8_t)chan;
    b->rssi = (int8_t)((b->rssi * 3 + rssi) / 4);  /* smooth the bars */
    if (now_ms - b->seen_ms > 10000) b->rssi = (int8_t)rssi;
    b->capab = (uint16_t)capab;
    b->beacon_int = (uint16_t)bint;
    b->seen_ms = now_ms;
    b->ccmp = (uint8_t)ccmp;
    if (rsn) b->sec = owe ? WSEC_OWE : (psk && sae) ? WSEC_WPA23 : sae ? WSEC_WPA3 : psk ? WSEC_WPA2 : eap ? WSEC_8021X : WSEC_WPA2;
    else if (wpa1) b->sec = WSEC_WPA;
    else b->sec = (capab & 0x10) ? WSEC_WEP : WSEC_OPEN;
    int keep = iel < WLAN_IE_MAX ? iel : WLAN_IE_MAX;
    memcpy(b->ie, ie, (size_t)keep);
    b->ie_len = (uint16_t)keep;
}

/* forget networks not heard for max_ms */
static void wlan_expire(uint64_t now_ms, uint64_t max_ms)
{
    for (int i = 0; i < WLAN_MAX_BSS; i++)
        if (wlan_bss[i].used && now_ms - wlan_bss[i].seen_ms > max_ms) wlan_bss[i].used = 0;
}

/* the table sorted by signal, strongest first; returns the count */
static int wlan_sorted(struct wlan_bss **out, int cap)
{
    int n = 0;
    for (int i = 0; i < WLAN_MAX_BSS && n < cap; i++) if (wlan_bss[i].used) out[n++] = &wlan_bss[i];
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && out[j]->rssi > out[j - 1]->rssi; j--) {
            struct wlan_bss *t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    return n;
}

/* one line for a BSS: "SSID  ch 6 2.4 GHz  -48 dBm  WPA2  aa:bb:cc:dd:ee:ff" */
static void wlan_bss_line(const struct wlan_bss *b, char *buf, int cap)
{
    char name[40];
    int j = 0;
    for (int i = 0; i < b->ssid_len && j < 33; i++) {
        uint8_t c = (uint8_t)b->ssid[i];
        name[j++] = (c >= 0x20 && c != 0x7f) ? (char)c : '?';
    }
    name[j] = 0;
    ksnprintf(buf, (size_t)cap, "%-32s ch %3d %s %4d dBm  %-9s %02x:%02x:%02x:%02x:%02x:%02x",
              j ? name : "(hidden)", b->chan, b->freq >= 5000 ? "5 GHz  " : "2.4 GHz", b->rssi,
              wlan_sec_name[b->sec], b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5]);
}
