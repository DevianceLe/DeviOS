/* net_direct.c -- what stays out of the VPN (docs/vpn.md, "Left out of the VPN"), dv-netd's part.
 *
 * While a VPN interface is up, the words of /etc/devios/vpn-direct (NETVPN_DIRECT_FILE; the default without one) become net.ko's list
 * `direct`: a network or address as it is, a host name by the addresses this resolver finds for it (at most 8 each).  The names are asked
 * when the VPN comes up, when the file changes (looked at each minute) and every 5 minutes.  They are asked like any other name: with the
 * VPN up, its own name servers answer (user/netd/net_dns.c), through the tunnel.  An address the name gets between two askings goes through
 * the tunnel until the next one.  The log names counts only, never a name or an address. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "net.h"
#include "dvsys.h"
#include "netvpn.h"
#include "net_priv.h"

#define DIRECT_MAX  60                   /* net.ko keeps 64 */
static volatile int direct_busy;
static int direct_vpn;                   /* a VPN interface was up at the last look */
static uint64_t direct_next, direct_look_at;
static uint32_t direct_sum;              /* of the file's words: a change asks again */

static uint32_t direct_hash(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h; }
/* the file's words with spaces between, '#' comments gone, into out; the default with no file */
static void direct_words(char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    out[0] = 0;
    if (vfs_read_all(NETVPN_DIRECT_FILE, &d, &n, 16384) || !d) { strlcpy(out, NETVPN_DIRECT_DEFAULT, cap); return; }
    size_t o = 0;
    int skip = 0;
    for (size_t i = 0; i < n && o + 2 < cap; i++) {
        char c = ((char *)d)[i];
        if (c == '#') skip = 1;
        if (c == '\n') skip = 0;
        if (skip) continue;
        if (c == '\n' || c == '\t' || c == ',' || c == '\r') c = ' ';
        if (c == ' ' && (!o || out[o - 1] == ' ')) continue;
        out[o++] = c;
    }
    out[o] = 0;
    kmfree(d);
}
static int direct_vpn_flush(char *line, int *len)
{
    if (*len <= 11) return 0;
    line[(*len)++] = '\n';
    line[*len] = 0;
    int fd = dv_open(NETVPN_STATUS, 1, 0);
    int r = fd < 0 ? fd : (int)dv_write(fd, line, (size_t)*len);
    if (fd >= 0) dv_close(fd);
    *len = ksnprintf(line, 900, "direct add");
    return r < 0 ? r : 0;
}
static void direct_work(void *arg)
{
    (void)arg;
    static char words[4096], line[960];
    direct_words(words, sizeof words);
    int names = 0, nets = 0, addrs = 0, lost = 0, r = 0;
    int len = ksnprintf(line, sizeof line, "direct set");
    uint32_t a[8];
    for (char *w = words, *nx; w && *w; w = nx) {
        nx = strchr(w, ' ');
        if (nx) *nx++ = 0;
        char one[20];
        int k = 0, bits = 32;
        char *sl = strchr(w, '/');
        if (sl) bits = (int)kstrtol(sl + 1, 0, 10);
        if (sl) *sl = 0;
        if (!net_parse_ip(w, &a[0])) { k = 1; nets++; }
        else if (strlen(w) < 254 && strchr(w, '.')) {
            bits = 32;
            k = net_resolve(w, a, 8, 3000);
            if (k > 0) names++; else { k = 0; lost++; }
        }
        if (bits < 1 || bits > 32) k = 0;
        for (int i = 0; i < k && addrs < DIRECT_MAX; i++, addrs++) {
            char ip[16];
            net_format_ip(a[i], ip, sizeof ip);
            int l = ksnprintf(one, sizeof one, " %s/%d", ip, bits);
            if (len + l > 900 && (r = direct_vpn_flush(line, &len)) < 0) break;
            strlcpy(line + len, one, sizeof line - (size_t)len);
            len += l;
        }
        if (r < 0) break;
    }
    if (r >= 0 && !strcmp(line, "direct set")) { strlcpy(line, "direct clear", sizeof line); len = 12; line[len++] = '\n'; line[len] = 0;
        int fd = dv_open(NETVPN_STATUS, 1, 0); if (fd >= 0) { dv_write(fd, line, (size_t)len); dv_close(fd); } }
    else if (r >= 0) r = direct_vpn_flush(line, &len);
    if (r < 0) klog(KLOG_WARN, "dv-netd: the list left out of the VPN was not taken (%d)", r);
    else klog(KLOG_INFO, "dv-netd: left out of the VPN: %d names, %d networks (%d addresses)%s", names, nets, addrs,
              lost ? "; some names found no address" : "");
    direct_busy = 0;
}
/* dv_netd.c's main loop */
void netp_direct_look(uint64_t now)
{
    int vpn = 0;
    for (int i = 0; i < netp_nifs; i++) if (netp_ifs[i].vpn && netp_ifs[i].admin_up && netp_ifs[i].i.configured) vpn = 1;
    if (!vpn) { direct_vpn = 0; return; }
    if (direct_busy) return;
    int ask = !direct_vpn || now >= direct_next;
    if (!ask && now >= direct_look_at) {
        static char w[4096];
        direct_look_at = now + 60000;
        direct_words(w, sizeof w);
        ask = direct_hash(w) != direct_sum;
    }
    if (!ask) return;
    static char w2[4096];
    direct_words(w2, sizeof w2);
    direct_sum = direct_hash(w2);
    direct_vpn = 1;
    direct_next = now + NETVPN_DIRECT_EVERY;
    direct_look_at = now + 60000;
    direct_busy = 1;
    if (dv_thread_spawn(direct_work, 0, 64 * 1024) < 0) direct_busy = 0;
}
