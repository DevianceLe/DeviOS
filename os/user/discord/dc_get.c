/* dc_get.c -- Discord's own installer: fetched from Discord, looked at (size, SHA-256), and four files of it unpacked.  Its package's install script is
 * not run: it is for Debian.  The installer brings Discord itself, with a window of its own, checks what it gets against Discord's list, and keeps it new */
#include "discord.h"
#include "tls.h"
#include "devupd.h"
#include "apk_fmt.h"

static const char *const want[] = { "discord", "updater_bootstrap", "launcher.conf", "discord.png" };
#define NEW DC_START ".new"

int dc_have(void)
{
    struct vfs_stat st;
    for (int i = 0; i < 3; i++) {
        char p[120];
        ksnprintf(p, sizeof p, DC_START "/%s", want[i]);
        if (vfs_stat(p, &st) || !st.size) return 0;
    }
    return 1;
}

static struct { const uint8_t *p; size_t n; } gz;
static long gz_read(void *arg, uint8_t *b, size_t cap)
{
    (void)arg;
    size_t k = cap < gz.n ? cap : gz.n;
    memcpy(b, gz.p, k);
    gz.p += k;
    gz.n -= k;
    return (long)k;
}
static int out = -1, got;
static int t_ent(void *arg, const struct apk_tent *e)
{
    static const char dir[] = "usr/share/discord/";
    (void)arg;
    out = -1;
    const char *n = e->name;
    if (n[0] == '.' && n[1] == '/') n += 2;
    if (e->type != '0' || strncmp(n, dir, sizeof dir - 1) || e->size > (32u << 20)) return 0;
    for (int i = 0; i < 4; i++) {
        char p[120];
        if (strcmp(n + sizeof dir - 1, want[i])) continue;
        ksnprintf(p, sizeof p, NEW "/%s", want[i]);
        if ((out = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, i < 2 ? 0755 : 0644)) < 0) return out;
        got |= 1 << i;
    }
    return 0;
}
static int t_data(void *arg, const uint8_t *p, size_t n)
{
    (void)arg;
    while (out >= 0 && n) {
        long r = dv_write(out, p, n);
        if (r == -EINTR) continue;
        if (r <= 0) return r ? (int)r : -EIO;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}
static int t_end(void *arg, const struct apk_tent *e)
{
    (void)arg; (void)e;
    if (out >= 0) dv_close(out);
    out = -1;
    return 0;
}
static int unpack(const uint8_t *b, size_t n)
{
    struct apk_tars t;
    uint64_t len;
    int r = -EINVAL;
    if (n < 8 || memcmp(b, "!<arch>\n", 8)) return -EINVAL;
    for (size_t o = 8; o + 60 <= n; ) {                 /* ar: 60 bytes of header, its size as text at 48 */
        char num[11];
        memcpy(num, b + o + 48, 10);
        num[10] = 0;
        size_t k = (size_t)kstrtol(num, 0, 10);
        if (k > n - o - 60) return -EINVAL;
        if (!memcmp(b + o, "data.tar.gz", 11)) {
            gz.p = b + o + 60;
            gz.n = k;
            memset(&t, 0, sizeof t);
            t.ent = t_ent;
            t.data = t_data;
            t.end = t_end;
            if ((r = apk_tars_init(&t))) return r;
            r = apk_gunzip(gz_read, 0, apk_tars_feed, &t, &len);
            apk_tars_free(&t);
            t_end(0, 0);
            return r ? r : got == 15 ? 0 : -EINVAL;
        }
        o += 60 + k + (k & 1);
    }
    return r;
}

int dc_get(const char *deb)
{
    static const char hex[] = "0123456789abcdef";
    static char tmp[] = DC_TMP "/installer.deb";
    char sum[65];
    uint8_t h[32];
    struct sha256_ctx c;
    void *b = 0;
    size_t n = 0;
    int r = 0;
    if (!deb) {
        char *av[] = { "/usr/bin/curl", "-s", "-f", "-o", tmp, DC_URL, 0 };
        dc_say(0, "Fetching Discord's installer from Discord (5 MB). Its own window comes next and brings Discord itself (about 150 MB).");
        if (dc_run(av)) { dc_say(1, "Discord's server could not be reached or did not send the installer. Is this computer on the internet? Start Discord again to try once more."); goto no; }
        deb = tmp;
    }
    if ((r = vfs_read_all(deb, &b, &n, 64u << 20))) { dc_say(1, "Discord's installer could not be read: %s.", kstrerror(r)); goto no; }
    sha256_init(&c);
    sha256_update(&c, b, n);
    sha256_final(&c, h);
    for (int i = 0; i < 32; i++) { sum[2 * i] = hex[h[i] >> 4]; sum[2 * i + 1] = hex[h[i] & 15]; }
    sum[64] = 0;
    if (n != DC_SIZE || strcmp(sum, DC_SHA)) { dc_say(1, "What came is not the installer that DeviOS knows (Discord " DC_VER "). It was not used."); goto no; }
    vfs_mkdir_p(NEW, 0755);
    if ((r = unpack(b, n))) { dc_say(1, "Discord's installer could not be unpacked: %s.", kstrerror(r)); goto no; }
    for (int i = 0; i < 4; i++) {                       /* one by one: each is whole when it gets its name */
        char from[120], to[120];
        ksnprintf(from, sizeof from, NEW "/%s", want[i]);
        ksnprintf(to, sizeof to, "%s/%s", i == 3 ? DC_OURS : DC_START, want[i]);
        vfs_mkdir_p(i == 3 ? DC_OURS : DC_START, 0755);
        if ((r = dv_rename(from, to))) { dc_say(1, "Discord's installer could not be put into its folder: %s.", kstrerror(r)); goto no; }
    }
    vfs_rmdir(NEW);
    dv_unlink(tmp);
    kmfree(b);
    struct dvupd_hdr q = { DVU_APPS_CHANGED, 0 };        /* the desktop looks for the picture again */
    int fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0);
    if (fd >= 0) { dv_write(fd, &q, sizeof q); dv_close(fd); }
    klog(KLOG_INFO, "discord: its installer is here, version " DC_VER ", hash right");
    return 0;
no:
    kmfree(b);
    dv_unlink(tmp);
    return 1;
}
