/* dc_link.c -- a web link in Discord opens in the web browser: Chrome, else Firefox (xdg-open; docs/discord.md, docs/fence.md).
 *
 * Discord starts `xdg-open ADDRESS`, as every Linux program does.  Behind the fence that is /usr/lib/discord/xdg-open, this program: it asks the desktop.
 * dv-compositor passes the address on only right after a click or a key in one of Discord's windows (user/comp/wl_fence.h), and only to the starter
 * that stands outside.  The starter looks here where it leads, and the browser gets it as one word of its command, never through a shell. */
#include "discord.h"
#include "net.h"

int link_ask(const char *url)
{
    if (strncmp(url, "https://", 8) && strncmp(url, "http://", 7)) return 4;
    return wl_ask(5, "ss", "", url) ? 4 : 0;
}

/* 10., 127., 192.168. and the like: not on the internet */
static int public4(uint32_t a)
{
    static const uint32_t no[][2] = {
        { 0x00000000, 8 }, { 0x0A000000, 8 }, { 0x64400000, 10 }, { 0x7F000000, 8 }, { 0xA9FE0000, 16 }, { 0xAC100000, 12 }, { 0xC0000000, 24 },
        { 0xC0000200, 24 }, { 0xC0A80000, 16 }, { 0xC6120000, 15 }, { 0xC6336400, 24 }, { 0xCB007100, 24 }, { 0xE0000000, 3 } };
    for (unsigned i = 0; i < KARRAY_SIZE(no); i++) if (!((a ^ no[i][0]) >> (32 - no[i][1]))) return 0;
    return 1;
}
static int digits(const char *s, size_t n) { for (size_t i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return 0; return n > 0; }

static size_t upto(const char *s, const char *end) { size_t n = 0; while (s[n] && !strchr(end, s[n])) n++; return n; }

const char *link_bad(const char *url, char *host, size_t cap)
{
    static const char *const home[] = { "localhost", "local", "lan", "home", "internal", "intranet", "corp", "private", "arpa", "test", "invalid", "box", 0 };
    size_t n = strlen(url), h = 0;
    for (size_t i = 0; i < n; i++) if ((uint8_t)url[i] <= ' ' || (uint8_t)url[i] >= 127 || url[i] == '\\') return "it has a character that no address has";
    if (n > 900) return "it is too long";
    const char *p = !strncmp(url, "https://", 8) ? url + 8 : !strncmp(url, "http://", 7) ? url + 7 : 0;
    if (!p) return "it is not a web address";
    size_t len = upto(p, "/?#");
    for (size_t i = 0; i < len; i++) if (p[i] == '@') return "it has a name and password in it";
    const char *colon = 0;
    for (size_t i = 0; i < len && !colon; i++) if (p[i] == ':') colon = p + i;
    if (colon) {
        if (!digits(colon + 1, len - (size_t)(colon + 1 - p))) return "its host is not a name on the internet";       /* also [::1] */
        len = (size_t)(colon - p);
    }
    if (!len || len >= cap || len > 253) return "its host is not a name on the internet";
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || (c == '.' && i && p[i - 1] != '.' && i + 1 < len))) return "its host is not a name on the internet";
        host[h++] = c;
    }
    host[h] = 0;
    const char *last = strrchr(host, '.');
    if (!last) return "its host is a name of the home network";
    last++;
    if (digits(last, strlen(last)) || !strncmp(last, "0x", 2)) {      /* a number: then all four, as everybody writes them (0177.1 is 127.0.0.1 to a browser) */
        uint32_t a = 0;
        const char *s = host;
        for (int i = 0; i < 4; i++) {
            size_t k = upto(s, ".");
            if (!digits(s, k) || k > 3 || (k > 1 && *s == '0') || (i < 3) != (s[k] == '.')) return "its host is a number in an odd form";
            uint32_t v = (uint32_t)kstrtol(s, 0, 10);
            if (v > 255) return "its host is a number in an odd form";
            a = a << 8 | v;
            s += k + 1;
        }
        return public4(a) ? 0 : "it leads to this computer or the home network";
    }
    for (int i = 0; home[i]; i++) if (!strcmp(last, home[i])) return "its host is a name of the home network";
    return 0;
}

#ifndef LINK_TEST
void link_open(const char *url)
{
    char host[256];
    uint32_t a[8];
    const char *bad = link_bad(url, host, sizeof host);
    if (!bad) {                                         /* a name may stand for an address of the home network: whoever has the name says which */
        int n = net_resolve(host, a, 8, 4000);
        if (n <= 0) bad = "its host was not found";
        for (int i = 0; i < n && !bad; i++) if (!public4(a[i])) bad = "it leads to this computer or the home network";
    }
    klog(KLOG_INFO, "discord: a web link %s%s", bad ? "is not opened: " : "goes to the web browser", bad ? bad : "");      /* never which one */
    if (bad) { dc_say(1, "This link was not opened: %s.", bad); return; }
    char *av[] = { "/usr/bin/xdg-open", (char *)url, 0 };          /* dv-session: the account's browser, else Chrome, else Firefox */
    int r = dc_run(av);
    if (r && r != 3) dc_say(1, "The web browser could not be started for the link.");   /* 3: none installed, the session said so */
}
#endif
