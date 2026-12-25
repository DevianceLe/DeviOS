/* wifictl.h -- /dev/wifi, between the Wi-Fi driver and dv-wifi.
 *
 *   driver   (the ath10k module: ath10k*.c, wlan_scan.c, wlan_sta.c; like
 *            Linux's driver + mac80211) the card, scanning and the network
 *            list, joining an AP (channel, peer, open authentication,
 *            association), the data path and wlan0, putting keys into the
 *            card, the link's health (beacon miss, kickout, frames received, the gateway's answers),
 *            /proc/wifi (Settings > Network, the `wifi` command).
 *   dv-wifi  (ring 3, user/wifi; like wpa_supplicant) the saved networks
 *            (/etc/devios/wifi.conf), which network to join, the security
 *            checks, the key from the password (PBKDF2), the WPA2 4-way and
 *            group key handshakes (user/wifi/wlan_sec.c), retrying and
 *            staying on, the link check's policy, the status line.
 *
 * A small, stable interface: any Wi-Fi driver that serves these records can
 * have dv-wifi sign it in.  The driver owns the node (vfs_synth_node_mod);
 * when the module goes away dv-wifi's reads fail with -ENODEV and it waits
 * for the node to come back (kernel/addons/net/netd.c starts dv-wifi while it exists).
 * The link stays up when dv-wifi ends (keys stay in the card); a restarted
 * dv-wifi takes it over from WE_CARD + WE_LINK (it cannot answer a group
 * rekey without the PTK, so the AP may drop us later: then it reconnects).
 *
 * WIRE: as netctl.h: records u32 op, u32 len, then len bytes; whole records
 * per read() and write(); one client at a time; WQ_HELLO first.  The
 * password never crosses this device: only the PMK's products do (WQ_KEY
 * carries the temporal keys the card needs).  Requests from /proc/wifi
 * (WE_REQ "connect <ssid>\n<password>") do carry a typed password, once,
 * wiped on both sides after use. */
#ifndef WIFICTL_H
#define WIFICTL_H
#include <stdint.h>

#define WIFI_DEV   "/dev/wifi"
#define WIFI_PROTO 1
#define WIFI_MAXREC 2048

/* security (struct wifi_bss .sec, struct wifi_join .sec): wlan_scan.c's WSEC_* */
#ifndef WSEC_OPEN
#define WSEC_OPEN       0
#define WSEC_WEP        1
#define WSEC_WPA        2
#define WSEC_WPA2       3
#define WSEC_WPA3       4
#define WSEC_WPA23      5
#define WSEC_8021X      6
#define WSEC_OWE        7
#endif

/* card states (WE_CARD), as ath10k.c's A_* */
#define WC_OFF      0
#define WC_BOOTING  1
#define WC_UP       2
#define WC_FAILED   3
#define WC_CRASHED  4

/* the station's states (WQ_STATE, /proc/wifi "state"), as wlan_sta.c's WS_* */
#define WS_IDLE        0
#define WS_CONNECTING  1
#define WS_HANDSHAKE   2
#define WS_CONNECTED   3
#define WS_FAILED      4

/* ------------------------------------------------------- dv-wifi -> driver */
#define WQ_HELLO     1   /* u32 WIFI_PROTO */
#define WQ_SCAN      2   /* -: scan now (WE_BSS records, then WE_SCAN) */
#define WQ_JOIN      3   /* struct wifi_join: tune, peer, authenticate, associate */
#define WQ_EAPOL     4   /* an EAPOL frame for the AP */
#define WQ_KEY       5   /* struct wifi_key: into the card (pairwise: after the last EAPOL frame is on the air) */
#define WQ_AUTHORIZE 6   /* -: the handshake is done (or an open network): wlan0's link is up */
#define WQ_LEAVE     7   /* -: deauthenticate, tear down, wlan0's link down */
#define WQ_PROBE     8   /* -: one ARP request for wlan0's gateway (the link check) */
#define WQ_SAY       9   /* text: the status line (/proc/wifi "message") */
#define WQ_STATE    10   /* struct wifi_state + nsaved x (u8 len, 32 bytes): for /proc/wifi */
#define WQ_NOTIFY   11   /* text: a desktop notification ("Wi-Fi", warning icon) */
#define WQ_LOG      12   /* u32 level, then text: one kernel log line */

struct wifi_join {
    uint8_t  bssid[6];
    uint8_t  ssid_len, sec;      /* sec: WSEC_* (wlan_scan.c); open = 0 */
    char     ssid[33];
    uint8_t  rsn_len;            /* our RSN element for the association request (0: open) */
    uint8_t  rsn_ie[40];
    int8_t   rssi;
    uint8_t  flags;              /* WJ_* (0 from an older dv-wifi) */
    uint32_t t0_ms;              /* how long ago dv-wifi started this try (for "connected in N ms") */
};

#define WJ_NEW_VDEV 1            /* the firmware's station interface is made anew first */

#define WK_PAIRWISE 0
#define WK_GROUP    1
struct wifi_key {
    uint8_t kind, idx, tkip, len;    /* tkip: the group cipher is TKIP (32 bytes: Michael keys as sent) */
    uint8_t key[32];
};

struct wifi_state {
    uint8_t  state, want, autoconnect, fails;
    uint32_t retry_in_ms;        /* 0: none planned */
    uint32_t done_seq;           /* the last WE_REQ handled */
    uint8_t  nsaved, busy, pad[2];   /* busy: a connect request is being handled */
};

/* ------------------------------------------------------- driver -> dv-wifi */
#define WE_CARD    101   /* struct wifi_card: the card's state changed (and after WQ_HELLO) */
#define WE_BSS     102   /* struct wifi_bss: one network of the last scan */
#define WE_SCAN    103   /* i32 rc: the scan is over (its WE_BSS came first) */
#define WE_JOIN    104   /* struct wifi_joined: the join's end */
#define WE_EAPOL   105   /* an EAPOL frame from the AP */
#define WE_KEY     106   /* i32 rc of the last WQ_KEY */
#define WE_LINK    107   /* struct wifi_link: once a second while joined, at once on a deauth/beacon miss/kickout */
#define WE_REQ     108   /* u32 seq, then the request text ("connect <ssid>\n<password>", "disconnect", "forget <ssid>", "autoconnect 0|1") */
#define WE_UP      109   /* -: authorized, wlan0's link is up */

struct wifi_card {
    uint8_t state, user_off, stopped_by_user, joined;   /* joined: a link to an AP exists (dv-wifi restarted) */
    uint8_t mac[6];
    uint8_t bssid[6];            /* joined: the AP */
    uint8_t ssid_len, sec;
    char    ssid[33];
    uint8_t fresh;               /* the card just came up: the driver's own first scan follows (WE_BSS, WE_SCAN) */
};

#define WIFI_IE_MAX 256
struct wifi_bss {
    uint8_t  bssid[6];
    uint8_t  ssid_len, chan;
    char     ssid[33];
    int8_t   rssi;
    uint8_t  sec, ccmp;
    uint16_t freq, capab, beacon_int, ie_len;
    uint32_t age_ms;             /* since the AP was last heard */
    uint8_t  ie[WIFI_IE_MAX];
};

struct wifi_joined {
    int32_t  rc;                 /* 0: associated (WPA: the handshake is next) */
    uint16_t status, aid;        /* the AP's status code (when it refused) */
    char     why[96];            /* plain English, for "FAILED to connect ...: <why>" */
};

struct wifi_link {
    uint32_t rx_data;            /* data frames received so far */
    uint8_t  deauth, bmiss, kickout, configured;   /* configured: wlan0 has an address */
    uint16_t deauth_reason;
    uint8_t  up;
    uint8_t  gw;                 /* 0 (no gateway known), or WL_GW | the gateway's ARP answers to us, mod 128 */
    /* what the link check judges by, and its log lines' numbers (an older driver's
     * record ends above: WL_OLD bytes).  Data frames; all but the last four count up for good. */
    uint32_t tx, tx_ok, tx_noack;                /* sent, acknowledged by the AP, not acknowledged */
    uint32_t arp_tx, arp_ok, arp_noack;          /* the ARP frames among them */
    uint32_t rx_uni, rx_group;                   /* received: IP to us alone; broadcast and multicast */
    uint16_t slots, queue;                       /* frames in the card now, and waiting for room */
    uint8_t  alone, pad[3];                      /* no other interface has a link and an address */
};
#define WL_GW 0x80
#define WL_OLD 12

#endif /* WIFICTL_H */
