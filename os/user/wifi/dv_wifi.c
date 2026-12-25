/* dv_wifi.c -- dv-wifi, DeviOS's Wi-Fi sign-in (ring 3, like
 * wpa_supplicant).  The kernel's Wi-Fi driver (the ath10k module) joins
 * APs, carries frames and holds the keys; this program decides which
 * network, keeps the saved ones (/etc/devios/wifi.conf), runs the WPA2
 * handshake (wlan_sec.c, wifi_sup.c) and stays on.  The two talk over
 * /dev/wifi (kernel/wifictl.h).  kernel/addons/net/netd.c starts it while /dev/wifi
 * exists and again if it ends.
 *
 *   dv-wifi --daemon     the sign-in (what the kernel starts)
 *   dv-wifi --selftest   the WPA2 cryptography against the standard's vectors */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "crypto.h"
#include "tls.h"
#include "dvsys.h"
#include "netsys.h"
#include "wifictl.h"
#include "wlan_sec.c"

static int wfd = -1;
static void sup_tx(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    if (wfd >= 0) netsys_send(wfd, op, a, alen, b, blen);
}
static void sup_notify(const char *text) { sup_tx(WQ_NOTIFY, text, (uint32_t)strlen(text), 0, 0); }

#include "wifi_sup.c"

static int selftest(void)
{
    static const uint8_t pmk_ieee[8] = { 0xf4, 0x2c, 0x6f, 0xc5, 0x2d, 0xf0, 0xeb, 0xef };
    static const uint8_t prf1[8] = { 0xbc, 0xd4, 0xc6, 0x50, 0xb3, 0x0b, 0x96, 0x84 };
    static const uint8_t kek[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    static const uint8_t wrapped[24] = { 0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8,
                                         0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5 };
    uint8_t out[64], k[20];
    int fails = 0;
    uint64_t t = clock_ms();
    ws_pmk("password", (const uint8_t *)"IEEE", 4, out);
    int ok = !memcmp(out, pmk_ieee, 8);
    klog(KLOG_INFO, "PBKDF2 \"password\"/\"IEEE\" (802.11 J.4)   %s (%u ms)", ok ? "ok" : "FAIL", (unsigned)(clock_ms() - t));
    fails += !ok;
    memset(k, 0x0b, 20);
    ws_prf(k, 20, "prefix", (const uint8_t *)"Hi There", 8, out, 64);
    ok = !memcmp(out, prf1, 8);
    klog(KLOG_INFO, "PRF-512 test case 1 (802.11 J.3)        %s", ok ? "ok" : "FAIL");
    fails += !ok;
    ok = !ws_unwrap(kek, wrapped, 24, out) && out[0] == 0x00 && out[1] == 0x11 && out[15] == 0xff;
    klog(KLOG_INFO, "AES key unwrap (RFC 3394 4.1)           %s", ok ? "ok" : "FAIL");
    fails += !ok;
    klog(KLOG_INFO, "wifi: selftest %s", fails ? "FAILED" : "ok");
    return fails != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--selftest")) return selftest();
    for (int tries = 0; wfd < 0; tries++) {
        wfd = dv_open(WIFI_DEV, 2 /* O_RDWR */ | DV_O_CLOEXEC, 0);
        if (wfd >= 0) break;
        if (wfd != -EBUSY || tries >= 20) { klog(KLOG_ERR, "dv-wifi: %s: %s", WIFI_DEV, kstrerror(wfd)); return 1; }
        dv_sleep_ms(500);                              /* the one before us is still closing */
    }
    netsys_log_to(wfd, WQ_LOG);
    uint32_t proto = WIFI_PROTO;
    sup_tx(WQ_HELLO, &proto, 4, 0, 0);
    sup_start();
    uint8_t *buf = kmalloc(65536);
    if (!buf) return 1;
    for (;;) {
        struct dv_pollfd pf = { wfd, DV_POLLIN, 0 };
        dv_poll(&pf, 1, 100);
        long n = (pf.revents & DV_POLLIN) ? dv_read(wfd, buf, 65536) : 0;
        if (n < 0 && n != -EAGAIN && n != -EINTR) {
            /* the module went away (modunload, modreload): the kernel starts us again when /dev/wifi is back */
            klog(KLOG_INFO, "dv-wifi: %s: %s", WIFI_DEV, kstrerror((int)n));
            return 0;
        }
        for (long o = 0; n > 0 && o + 8 <= n;) {
            uint32_t op, len;
            memcpy(&op, buf + o, 4);
            memcpy(&len, buf + o + 4, 4);
            if (o + 8 + len > (uint64_t)n) break;
            sup_event(op, buf + o + 8, len);
            crypto_wipe(buf + o + 8, len);
            o += 8 + len;
        }
        sup_tick();
    }
}
