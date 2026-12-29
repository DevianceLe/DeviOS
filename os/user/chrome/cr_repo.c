/* cr_repo.c -- Google Chrome from Google's own repository for Debian, the way apt brings it (docs/chrome.md):
 *
 *   1. https://dl.google.com/linux/chrome/deb/dists/stable/Release and Release.gpg: Google's signature is checked (cr_pgp.c) with the keys of
 *      Google's Linux package signing key that this program carries;
 *   2. main/binary-amd64/Packages: its size and SHA-256 must be the ones the signed Release names;
 *   3. google-chrome-stable's entry there names the package: its file, its size and its SHA-256, which the fetched file must have;
 *   4. its data.tar.xz is unpacked by DeviOS's dvtar into a folder of its own, and opt/google/chrome becomes CR_PROGS/VERSION.  The package's
 *      install scripts are not run (they set up apt and cron for Debian); nothing of it goes anywhere else.
 *
 * Nothing of Google's is in DeviOS's packages: this runs on the computer that uses Chrome, at its first start and then once a day at most.  A Release
 * older than the last one taken, or a version older than the one installed, is not taken (Google's Release has no Valid-Until).  The version that runs
 * keeps its folder until no process runs it (cr_tidy). */
#include "chrome.h"
#include "tls.h"
#include "devupd.h"

#define NEW   CR_PROGS "/.new"                          /* on the same file system as the versions, so that a rename puts one in place */
#define NR_getdents64 217
#define NR_readlink    89

static int fetch(const char *url, const char *to)
{
    char *av[] = { "/usr/bin/curl", "-s", "-f", "-L", "-o", (char *)to, (char *)url, 0 };
    return cr_run(av);
}

static int put_file(const char *path, const char *text)        /* whole, under its name, or not at all */
{
    char tmp[200];
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd < 0) return fd;
    long n = dv_write(fd, text, strlen(text));
    dv_close(fd);
    if (n != (long)strlen(text)) { dv_unlink(tmp); return -EIO; }
    return dv_rename(tmp, path);
}

static int copy_file(const char *from, const char *to)
{
    void *b = 0;
    size_t n = 0;
    char tmp[200];
    int r = vfs_read_all(from, &b, &n, 4u << 20);
    if (r) return r;
    ksnprintf(tmp, sizeof tmp, "%s.new", to);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    if (fd < 0) { kmfree(b); return fd; }
    long w = dv_write(fd, b, n);
    dv_close(fd);
    kmfree(b);
    if (w != (long)n) { dv_unlink(tmp); return -EIO; }
    return dv_rename(tmp, to);
}

/* a folder and all in it; links are taken away, never followed.  The names are read first and then taken away: taking them away while reading skips some */
static void rm_tree(const char *path, int depth)
{
    struct vfs_stat st;
    if (depth > 24 || vfs_lstat(path, &st)) return;
    if (!S_ISDIR(st.mode)) { dv_unlink(path); return; }
    char *names = kmalloc(16384), *sub = kmalloc(1024);
    for (int round = 0; names && sub && round < 4096; round++) {
        int e = 0, k = 0;
        size_t used = 0;
        vfs_file *d = vfs_open(path, O_RDONLY | O_DIRECTORY, 0, &e);
        struct vfs_dirent de;
        if (!d) break;
        while (vfs_readdir(d, &de) == 1) {
            size_t l = strlen(de.name);
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            if (used + l + 1 > 16384) break;
            memcpy(names + used, de.name, l + 1);
            used += l + 1;
            k++;
        }
        vfs_close(d);
        if (!k) break;
        for (size_t o = 0; o < used; o += strlen(names + o) + 1) {
            ksnprintf(sub, 1024, "%s/%s", path, names + o);
            rm_tree(sub, depth + 1);
        }
    }
    kmfree(names);
    kmfree(sub);
    vfs_rmdir(path);
}

static int sha_file(const char *path, uint64_t *size, char out[65])
{
    static const char hx[] = "0123456789abcdef";
    struct sha256_ctx c;
    uint8_t h[32];
    uint8_t *b = kmalloc(1u << 20);
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    long n;
    *size = 0;
    if (!b || fd < 0) { kmfree(b); if (fd >= 0) dv_close(fd); return fd < 0 ? fd : -ENOMEM; }
    sha256_init(&c);
    while ((n = dv_read(fd, b, 1u << 20)) > 0) { sha256_update(&c, b, (size_t)n); *size += (uint64_t)n; }
    dv_close(fd);
    kmfree(b);
    if (n < 0) return (int)n;
    sha256_final(&c, h);
    for (int i = 0; i < 32; i++) { out[2 * i] = hx[h[i] >> 4]; out[2 * i + 1] = hx[h[i] & 15]; }
    out[64] = 0;
    return 0;
}

/* "Sat, 26 Dec 2026 20:01:33 UTC": UNIX seconds, 0 when it is not that */
static int64_t rfc_date(const char *s)
{
    static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *p = strchr(s, ',');
    if (!p) return 0;
    p++;
    while (*p == ' ') p++;
    int64_t d = kstrtol(p, 0, 10), m = -1, y, hh, mm, ss;
    while (*p >= '0' && *p <= '9') p++;
    while (*p == ' ') p++;
    for (int i = 0; i < 12; i++) if (!strncmp(p, mon + 3 * i, 3)) m = i + 1;
    if (m < 0 || d < 1 || d > 31) return 0;
    p += 3;
    y = kstrtol(p, 0, 10);
    while (*p == ' ') p++;
    while (*p >= '0' && *p <= '9') p++;
    hh = kstrtol(p, 0, 10);
    if (!(p = strchr(p, ':'))) return 0;
    mm = kstrtol(p + 1, 0, 10);
    if (!(p = strchr(p + 1, ':'))) return 0;
    ss = kstrtol(p + 1, 0, 10);
    if (y < 2000 || y > 9999 || hh > 23 || mm > 59 || ss > 60) return 0;
    y -= m <= 2;                                        /* days from 1970-01-01 (H. Hinnant's days_from_civil) */
    int64_t era = y / 400, yoe = y - era * 400, mp = (m + 9) % 12, doy = (153 * mp + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (era * 146097 + doe - 719468) * 86400 + hh * 3600 + mm * 60 + ss;
}

/* the value of "Name: value" at the start of a line in [s, end), copied; 0 when it is not there */
static int field(const char *s, const char *end, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *l = s; l < end; ) {
        const char *e = l;
        while (e < end && *e != '\n') e++;
        if ((size_t)(e - l) > nl + 1 && !strncmp(l, name, nl) && l[nl] == ':') {
            const char *v = l + nl + 1;
            while (v < e && *v == ' ') v++;
            size_t n = (size_t)(e - v);
            if (n && v[n - 1] == '\r') n--;
            if (n >= cap) return 0;
            memcpy(out, v, n);
            out[n] = 0;
            return 1;
        }
        l = e + 1;
    }
    return 0;
}

static int is_hex64(const char *s) { size_t i = 0; for (; s[i]; i++) if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0; return i == 64; }

/* "159.0.8154.112-1": "159.0.8154.112"; 0 when the upstream part is not dotted numbers */
static int upstream(const char *v, char *out, size_t cap)
{
    size_t n = 0;
    while (v[n] && v[n] != '-') n++;
    if (!n || n >= cap || n > 31 || v[0] == '.' || v[n - 1] == '.') return 0;
    for (size_t i = 0; i < n; i++) if (!((v[i] >= '0' && v[i] <= '9') || (v[i] == '.' && v[i + 1] != '.'))) return 0;
    memcpy(out, v, n);
    out[n] = 0;
    return 1;
}
static int vcmp(const char *a, const char *b)            /* dotted numbers */
{
    while (*a || *b) {
        long x = kstrtol(a, 0, 10), y = kstrtol(b, 0, 10);
        if (x != y) return x < y ? -1 : 1;
        while (*a && *a != '.') a++;
        while (*b && *b != '.') b++;
        if (*a) a++;
        if (*b) b++;
    }
    return 0;
}

int cr_current(char *ver, size_t cap)
{
    char p[160], b[48];
    void *d = 0;
    size_t n = 0;
    struct vfs_stat st;
    if (vfs_read_all(CR_VERSION, &d, &n, 64)) return -ENOENT;
    memcpy(b, d, n < sizeof b - 1 ? n : sizeof b - 1);
    b[n < sizeof b - 1 ? n : sizeof b - 1] = 0;
    kmfree(d);
    char *nl = strchr(b, '\n');
    if (nl) *nl = 0;
    if (!upstream(b, ver, cap) || strcmp(b, ver)) return -ENOENT;
    ksnprintf(p, sizeof p, CR_PROGS "/%s/chrome", ver);
    return vfs_stat(p, &st) || st.size < (1u << 20) ? -ENOENT : 0;
}

static void stamp_read(int64_t *when, int64_t *date)
{
    void *d = 0;
    size_t n = 0;
    *when = *date = 0;
    if (vfs_read_all(CR_CHECKED, &d, &n, 128)) return;
    char b[129];
    memcpy(b, d, n);
    b[n] = 0;
    kmfree(d);
    *when = kstrtol(b, 0, 10);
    char *sp = strchr(b, ' ');
    if (sp) *date = kstrtol(sp + 1, 0, 10);
}

int cr_due(void)
{
    int64_t when, date, now = clock_time();
    stamp_read(&when, &date);
    return !when || now - when >= CR_DAY || when - now > CR_DAY;
}

/* one fetch at a time, for all accounts: the file holds the pid, and a file whose process is gone does not count */
static int lock(void)
{
    char b[32];
    for (int i = 0; i < 2; i++) {
        int fd = dv_open(CR_BUSY, DV_O_WRONLY | DV_O_CREAT | O_EXCL | DV_O_CLOEXEC, 0644);
        if (fd >= 0) {
            ksnprintf(b, sizeof b, "%d\n", dv_getpid());
            dv_write(fd, b, strlen(b));
            dv_close(fd);
            return 0;
        }
        void *d = 0;
        size_t n = 0;
        struct vfs_stat st;
        long pid = 0;
        if (!vfs_read_all(CR_BUSY, &d, &n, 31)) { memcpy(b, d, n); b[n] = 0; pid = kstrtol(b, 0, 10); kmfree(d); }
        ksnprintf(b, sizeof b, "/proc/%ld", pid);
        if (pid > 1 && !vfs_stat(b, &st)) return -EBUSY;
        dv_unlink(CR_BUSY);
    }
    return -EBUSY;
}
static void unlock(void) { dv_unlink(CR_BUSY); }

/* the .deb: an ar archive.  Its member data.tar.xz is copied to `to` */
static int deb_data(const char *deb, const char *to)
{
    uint8_t h[60];
    char num[11];
    int r = -EINVAL;
    int fd = dv_open(deb, DV_O_CLOEXEC, 0), out = -1;
    uint8_t *b = kmalloc(1u << 20);
    if (fd < 0 || !b) { kmfree(b); if (fd >= 0) dv_close(fd); return fd < 0 ? fd : -ENOMEM; }
    if (dv_read(fd, h, 8) != 8 || memcmp(h, "!<arch>\n", 8)) goto out;
    for (int m = 0; m < 8; m++) {                       /* debian-binary, control.tar.*, data.tar.*: the 60 bytes of a header, its size as text at 48 */
        if (dv_read(fd, h, 60) != 60 || h[58] != '`' || h[59] != '\n') goto out;
        memcpy(num, h + 48, 10);
        num[10] = 0;
        uint64_t k = (uint64_t)kstrtol(num, 0, 10), left = k + (k & 1);
        int want = !memcmp(h, "data.tar.xz", 11) && (h[11] == ' ' || h[11] == '/');
        if (want && (out = dv_open(to, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644)) < 0) { r = out; goto out; }
        while (left) {
            long n = dv_read(fd, b, left < (1u << 20) ? (size_t)left : (1u << 20));
            if (n <= 0) goto out;
            uint64_t use = want ? ((uint64_t)n > k ? k : (uint64_t)n) : 0;
            if (use && dv_write(out, b, (size_t)use) != (long)use) { r = -EIO; goto out; }
            if (want) k -= use;
            left -= (uint64_t)n;
        }
        if (want) { r = 0; goto out; }
    }
out:
    if (out >= 0) dv_close(out);
    dv_close(fd);
    kmfree(b);
    return r;
}

static void tell_desktop(void)                          /* the desktop looks for the picture again */
{
    struct dvupd_hdr q = { DVU_APPS_CHANGED, 0 };
    int fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0);
    if (fd >= 0) { dv_write(fd, &q, sizeof q); dv_close(fd); }
}

/* Google's word on what is current: Release (signed) -> Packages -> the entry.  0, or it has said why not */
struct entry { char ver[48], up[32], file[200]; uint64_t size; char sha[65]; int64_t date; };
static const char *ask_google(struct entry *x, int quiet)
{
    static char rel[] = NEW "/Release", sig[] = NEW "/Release.gpg", pk[] = NEW "/Packages";
    void *r = 0, *s = 0;
    size_t rn = 0, sn = 0;
    const char *bad = 0;
    char want_sha[65] = "", line[200];
    uint64_t want_size = 0, got;
    char got_sha[65];
    (void)quiet;
    if (fetch(CR_REPO "dists/stable/Release", rel) || fetch(CR_REPO "dists/stable/Release.gpg", sig)) return "Google's server could not be reached";
    if (vfs_read_all(rel, &r, &rn, 1u << 16) || vfs_read_all(sig, &s, &sn, 1u << 15)) { bad = "Google's list could not be read"; goto out; }
    if ((bad = cr_pgp_check(r, rn, s, sn))) goto out;
    char *t = kmalloc(rn + 1);
    if (!t) { bad = "out of memory"; goto out; }
    memcpy(t, r, rn);
    t[rn] = 0;
    if (field(t, t + rn, "Date", line, sizeof line)) x->date = rfc_date(line);
    if (!field(t, t + rn, "Suite", line, sizeof line) || strcmp(line, "stable")) bad = "Google's list is not the one for stable";
    for (char *l = strstr(t, "\nSHA256:"); !bad && l && (l = strchr(l + 1, '\n')) && l[1] == ' '; ) {       /* " HASH SIZE main/binary-amd64/Packages" */
        char *e = strchr(l + 1, '\n'), *a = l + 2, *sp1 = strchr(a, ' '), *sp2 = sp1 ? strchr(sp1 + 1, ' ') : 0;
        if (!e) e = t + rn;
        if (!sp1 || !sp2 || sp2 > e || sp1 - a != 64) continue;
        size_t pl = (size_t)(e - sp2 - 1);
        if (pl == 26 && !strncmp(sp2 + 1, "main/binary-amd64/Packages", 26)) {
            memcpy(want_sha, a, 64);
            want_sha[64] = 0;
            want_size = (uint64_t)kstrtol(sp1 + 1, 0, 10);
        }
    }
    kmfree(t);
    if (bad) goto out;
    if (!is_hex64(want_sha) || !want_size || want_size > (8u << 20)) { bad = "Google's list names no packages for this computer"; goto out; }
    if (fetch(CR_REPO "dists/stable/main/binary-amd64/Packages", pk)) { bad = "Google's server could not be reached"; goto out; }
    if (sha_file(pk, &got, got_sha) || got != want_size || strcmp(got_sha, want_sha)) { bad = "Google's list of packages is not the one that Google signed"; goto out; }
    kmfree(r);
    r = 0;
    if (vfs_read_all(pk, &r, &rn, 8u << 20)) { bad = "Google's list of packages could not be read"; goto out; }
    t = kmalloc(rn + 2);
    if (!t) { bad = "out of memory"; goto out; }
    memcpy(t, r, rn);
    t[rn] = '\n';
    t[rn + 1] = 0;
    bad = "Google's list of packages has no Chrome";
    for (char *st = t; *st; ) {                         /* the entries, an empty line between them */
        char *en = strstr(st, "\n\n");
        if (!en) en = t + rn;
        if (field(st, en, "Package", line, sizeof line) && !strcmp(line, CR_PKG)) {
            char sz[32];
            if (field(st, en, "Version", x->ver, sizeof x->ver) && upstream(x->ver, x->up, sizeof x->up) && field(st, en, "Filename", x->file, sizeof x->file) &&
                field(st, en, "Size", sz, sizeof sz) && field(st, en, "SHA256", x->sha, sizeof x->sha) && is_hex64(x->sha)) {
                x->size = (uint64_t)kstrtol(sz, 0, 10);
                bad = 0;
                for (const char *c = x->file; *c && !bad; c++)
                    if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || strchr("._+~-/", *c)) || (c[0] == '.' && c[1] == '.')) bad = "a strange name";
                if (!bad && (strncmp(x->file, "pool/main/g/" CR_PKG "/", 12 + sizeof CR_PKG) || strlen(x->file) < 12 || strcmp(x->file + strlen(x->file) - 10, "_amd64.deb")))
                    bad = "a strange name";
                if (!bad && (x->size < (16u << 20) || x->size > (512u << 20))) bad = "a strange size";
                if (bad) bad = "Google's list of packages names Chrome strangely";
            }
            break;
        }
        st = *en ? en + 2 : en;
    }
    kmfree(t);
out:
    kmfree(r);
    kmfree(s);
    return bad;
}

/* the fetched package, checked: its data in place as CR_PROGS/VERSION, the picture, the version file */
static const char *install(const struct entry *x, const char *deb)
{
    static char data[] = NEW "/data.tar.xz", root[] = NEW "/root", from[] = NEW "/root/opt/google/chrome";
    char to[160], sha[65], p[200];
    uint64_t size;
    struct vfs_stat st;
    if (sha_file(deb, &size, sha)) return "the package could not be read";
    if (size != x->size || strcmp(sha, x->sha)) return "what came is not the package that Google's signed list names";
    if (deb_data(deb, data)) return "the package could not be taken apart";
    if (!strncmp(deb, NEW "/", sizeof NEW)) dv_unlink(deb);
    vfs_mkdir_p(root, 0755);
    char *av[] = { "/usr/bin/dvtar", "-x", "-f", data, "-C", root, 0 };
    if (cr_run(av)) return "the package could not be unpacked (is the drive full?)";
    dv_unlink(data);
    ksnprintf(p, sizeof p, "%s/chrome", from);
    if (vfs_stat(p, &st) || st.size < (1u << 20)) return "the package has no Chrome in it";
    ksnprintf(to, sizeof to, CR_PROGS "/%s", x->up);
    char cur[32];
    if (!cr_current(cur, sizeof cur) && !strcmp(cur, x->up)) return 0;       /* it is there already */
    rm_tree(to, 0);                                     /* a half one from before */
    if (dv_rename(from, to)) return "Chrome could not be put into its folder";
    ksnprintf(p, sizeof p, "%s/product_logo_256.png", to);
    copy_file(p, CR_ICON);
    if (put_file(CR_VERSION, x->up) < 0) return "Chrome's version could not be written down";
    return 0;
}

int cr_update(const char *deb, int quiet)
{
    struct entry x;
    char cur[32] = "", msg[200];
    const char *bad = 0;
    int64_t when, last;
    memset(&x, 0, sizeof x);
    vfs_mkdir_p(CR_STATE, 0755);
    vfs_mkdir_p(CR_PROGS, 0755);
    if (lock()) {                                       /* another start (another account) fetches it: this one waits for that, 20 minutes at most */
        struct vfs_stat st;
        if (quiet) return 1;
        cr_say(0, "Google Chrome is being fetched already. It opens when it is ready.");
        for (uint64_t end = clock_ms() + 20 * 60000; clock_ms() < end && !vfs_stat(CR_BUSY, &st); ) dv_sleep_ms(2000);
        return cr_current(cur, sizeof cur) ? 1 : 0;
    }
    rm_tree(NEW, 0);
    vfs_mkdir_p(NEW, 0755);
    int have = !cr_current(cur, sizeof cur);
    if (!quiet && !have) cr_say(0, "Fetching Google Chrome from Google (about 150 MB). It opens by itself when it is ready: this takes a few minutes.");
    if ((bad = ask_google(&x, quiet))) goto out;
    stamp_read(&when, &last);
    if (x.date && last && x.date < last) {              /* an older list than the one taken before: nothing is done with it */
        klog(KLOG_WARN, "chrome: Google's list is older than the last one taken; not used");
        bad = have ? 0 : "Google's server sent an old list";
        goto out;
    }
    if (have && vcmp(x.up, cur) <= 0) {                 /* nothing newer */
        ksnprintf(msg, sizeof msg, "%lld %lld\n", (long long)clock_time(), (long long)x.date);
        put_file(CR_CHECKED, msg);
        klog(KLOG_INFO, "chrome: Google's list checked, %s is current", cur);
        goto out;
    }
    if (!deb) {
        char url[300];
        static char file[] = NEW "/chrome.deb";
        ksnprintf(url, sizeof url, CR_REPO "%s", x.file);
        klog(KLOG_INFO, "chrome: fetching %s from Google, %llu bytes", x.up, (unsigned long long)x.size);
        if (fetch(url, file)) { bad = "Google's server could not be reached, or it did not send Chrome"; goto out; }
        deb = file;
    }
    if (!quiet && !have) cr_say(0, "Google Chrome is here and checked. Setting it up...");
    if ((bad = install(&x, deb))) goto out;
    ksnprintf(msg, sizeof msg, "%lld %lld\n", (long long)clock_time(), (long long)x.date);
    put_file(CR_CHECKED, msg);
    klog(KLOG_INFO, "chrome: %s installed from Google, signature and hashes right", x.up);
    tell_desktop();
out:
    rm_tree(NEW, 0);
    unlock();
    if (bad) {
        klog(KLOG_WARN, "chrome: no new Chrome: %s", bad);
        if (!quiet) cr_say(1, have ? "Google Chrome could not be brought up to date: %s." : "Google Chrome could not be fetched: %s. Start it again to try once more.", bad);
        return 1;
    }
    cr_tidy();
    return 0;
}

/* versions that are not current, and that no process runs from (a Chrome that ran before an update goes on running from its folder) */
void cr_tidy(void)
{
    char cur[32], p[300], exe[300];
    int e = 0;
    struct vfs_dirent de, pe;
    if (cr_current(cur, sizeof cur)) return;
    vfs_file *d = vfs_open(CR_PROGS, O_RDONLY | O_DIRECTORY, 0, &e);
    char old[8][32];
    int n = 0;
    if (!d) return;
    while (vfs_readdir(d, &de) == 1 && n < 8) {
        char up[32];
        if (de.name[0] == '.' || !upstream(de.name, up, sizeof up) || strcmp(up, de.name) || !strcmp(de.name, cur)) continue;
        strlcpy(old[n++], de.name, sizeof old[0]);
    }
    vfs_close(d);
    if (!n) return;
    vfs_file *pr = vfs_open("/proc", O_RDONLY | O_DIRECTORY, 0, &e);
    while (pr && vfs_readdir(pr, &pe) == 1) {
        if (pe.name[0] < '1' || pe.name[0] > '9') continue;
        ksnprintf(p, sizeof p, "/proc/%s/exe", pe.name);
        long k = dv_syscall(NR_readlink, (long)p, (long)exe, sizeof exe - 1, 0, 0, 0);
        if (k <= 0) continue;
        exe[k] = 0;
        for (int i = 0; i < n; i++) {
            size_t l = strlen(CR_PROGS) + 1 + strlen(old[i]);
            if (old[i][0] && !strncmp(exe, CR_PROGS "/", sizeof CR_PROGS) && !strncmp(exe + sizeof CR_PROGS, old[i], strlen(old[i])) && exe[l] == '/') old[i][0] = 0;
        }
    }
    if (pr) vfs_close(pr);
    for (int i = 0; i < n; i++) {
        if (!old[i][0]) continue;
        ksnprintf(p, sizeof p, CR_PROGS "/%s", old[i]);
        rm_tree(p, 0);
        klog(KLOG_INFO, "chrome: version %s taken away", old[i]);
    }
}
