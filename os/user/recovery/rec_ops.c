/* rec_ops.c -- the settings, the start flag, what went wrong. */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

int vfs_sync(void);

int rec_proc(const char *key, char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0, k = strlen(key);
    out[0] = 0;
    if (vfs_read_all("/proc/recovery", &d, &n, 512) || !d) return -ENOENT;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, key, k) && l[k] == ' ') strlcpy(out, l + k + 1, cap);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return out[0] ? 0 : -ENOENT;
}

/* recovery_module_ok (kernel/recovery.c) names the add-ons of a Recovery start.  A network card that came later is loaded from here, so the
 * core stays as it is; without such a card in this computer the add-on goes again, as at any start */
void rec_cards(void)
{
    static const char *const card[] = { "i219", "aqc113" };
    for (size_t i = 0; i < KARRAY_SIZE(card); i++) {
        char t[40], *l, *f = 0;
        void *d = 0;
        size_t n = 0;
        ksnprintf(t, sizeof t, "modload %s", card[i]);
        if (rec_ctl(t)) continue;                                       /* the kernel's log says why */
        ksnprintf(t, sizeof t, "\n%s ", card[i]);
        if (vfs_read_all("/proc/modules", &d, &n, 1u << 20) || !d) continue;
        if ((l = strstr(d, t))) {                                       /* name, size, users, uses, state, address, version, its devices */
            f = l + 1;
            for (int k = 0; k < 7 && f; k++) if ((f = strchr(f, ' '))) f++;
        }
        if (f && f[0] == '-') {
            int fd = dv_open("/proc/modules", 02 | DV_O_CLOEXEC, 0);
            ksnprintf(t, sizeof t, "unload %s", card[i]);
            if (fd >= 0) { dv_write(fd, t, strlen(t)); dv_close(fd); }
        } else klog(KLOG_NOTICE, "recovery: the network card's add-on %s is loaded", card[i]);
        kmfree(d);
    }
}

int rec_want(const char *mode)
{
    vfs_mkdir_p(REC_DIR, 0755);
    rec_move_forget();
    int rc = vfs_write_all(REC_DIR "/want", mode, strlen(mode));
    vfs_sync();
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "recovery: the next start: %s%s", mode, rc ? ": cannot be written" : "");
    return rc;
}

/* moved into old-settings/, never deleted; what an earlier reset left there gets a number */
static int put_away(const char *path)
{
    char to[200];
    struct vfs_stat sb;
    const char *b = strrchr(path, '/') + 1;
    if (vfs_lstat(path, &sb)) return 1;
    int rc = vfs_mkdir_p(REC_DIR "/old-settings", 0700);
    if (rc) return rc;
    ksnprintf(to, sizeof to, REC_DIR "/old-settings/%s", b);
    for (int i = 2; !vfs_lstat(to, &sb) && i < 1000; i++) ksnprintf(to, sizeof to, REC_DIR "/old-settings/%s.%d", b, i);
    rc = vfs_rename(path, to);
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "recovery: %s %s%s", path, rc ? "could not be put away: " : "is put away in ", rc ? kstrerror(rc) : to);
    return rc;
}

int rec_reset(int what, char *why, size_t cap)
{
    static const char *const set[3][3] = {
        { "/etc/devios/ui.conf", "/etc/devios/brightness.conf", 0 },
        { "/var/lib/devios/session.json", "/var/lib/devios/session", 0 },
        { "/etc/devios/wifi.conf", 0, 0 } };
    int done = 0, rc = 0;
    why[0] = 0;
    if (what < 0 || what > 2) return -EINVAL;
    for (int i = 0; i < 3 && set[what][i]; i++) {
        int r = put_away(set[what][i]);
        if (r < 0) { rc = r; ksnprintf(why, cap, "%s could not be put away (%s).", set[what][i], kstrerror(r)); }
        else if (!r) done++;
    }
    vfs_sync();
    return rc ? rc : done ? 0 : 1;
}

/* ------------------------------------------------------------ what went wrong */
static const char CRASH[] = "/var/log/devios-crash.txt";

static void when(const char *path, char *out, size_t cap)
{
    struct vfs_stat sb;
    struct clock_tm tm;
    out[0] = 0;
    if (vfs_stat(path, &sb) || sb.mtime < 1000000000) return;
    clock_localtime(sb.mtime, &tm);
    clock_strftime(out, cap, "%e %B %Y, %H:%M", &tm);
}

static int find_line(const char *t, const char *needle, char *out, size_t cap)
{
    const char *p = strstr(t, needle);
    if (!p) return 0;
    while (p > t && p[-1] != '\n') p--;
    size_t n = 0;
    while (p[n] && p[n] != '\n' && n + 1 < cap) { out[n] = p[n]; n++; }
    out[n] = 0;
    return 1;
}

void rec_what_wrong(char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0, o = 0;
    char w[64], l[200], *s;
    struct vfs_stat sb;
#define ADD(...) do { if (o < cap) o += (size_t)ksnprintf(out + o, cap - o, __VA_ARGS__); if (o >= cap) o = cap - 1; } while (0)
    out[0] = 0;
    if (!vfs_read_all(REC_DIR "/failed", &d, &n, 256) && d) {
        char stage[24] = "", build[32] = "";
        long k = 0;
        s = d;
        if (!strncmp(s, "starts=", 7)) k = kstrtol(s + 7, 0, 10);
        char *p = strstr(s, "stage="), *b = strstr(s, "build=");
        for (size_t i = 0; p && p[6 + i] > ' ' && i + 1 < sizeof stage; i++) { stage[i] = p[6 + i]; stage[i + 1] = 0; }
        for (size_t i = 0; b && b[6 + i] > ' ' && i + 1 < sizeof build; i++) { build[i] = b[6 + i]; build[i + 1] = 0; }
        when(REC_DIR "/failed", w, sizeof w);
        ADD("The last start that did not finish%s%s\n", w[0] ? ": noticed " : "", w);
        ADD("%s\n", !strcmp(stage, "drivers") ? "It stopped while the add-ons (drivers) were loading, before the desktop." :
            !strcmp(stage, "desktop") ? "The add-ons were loaded, but the desktop never showed." :
            "The desktop showed, but it did not stay up.");
        if (k > 1) ADD("%ld starts in a row did not finish.\n", k);
        ADD("It ran build %s.\n\n", build);
        kmfree(d);
        d = 0;
    }
    if (!vfs_stat(CRASH, &sb) && !vfs_read_all(CRASH, &d, &n, 1u << 20) && d) {
        s = d;
        when(CRASH, w, sizeof w);
        ADD("The last crash of the system%s%s\n", w[0] ? ": reported " : "", w);
        const char *plain = strstr(s, "watchdog") || strstr(s, "hang") ? "The system stopped answering and was restarted." :
                            strstr(s, "page fault") || strstr(s, "Page fault") ? "A part of the system used memory it must not use." :
                            strstr(s, "out of memory") ? "The computer ran out of memory." : "A part of the system found something it could not go on with.";
        ADD("%s\n", plain);
        if (find_line(s, "PANIC", l, sizeof l)) {
            const char *own = strstr(l, "PANIC: ");
            ADD("In its own words: %s\n", own ? own + 7 : l);
        }
        if (find_line(s, "module", l, sizeof l) && strstr(l, " in ")) ADD("%s\n", l);
        ADD("\n");
        kmfree(d);
    }
    if (!o) ADD("Nothing was noted: no crash report, and every start so far reached the desktop.\n");
#undef ADD
}

char *rec_log(size_t *n)
{
    void *a = 0, *b = 0;
    size_t an = 0, bn = 0;
    vfs_read_all(CRASH, &a, &an, 1u << 20);
    vfs_read_all("/proc/kmsg", &b, &bn, 1u << 20);
    char *t = kmalloc(an + bn + 200);
    size_t o = 0;
    if (t) {
        if (an) {
            o += (size_t)ksnprintf(t + o, 100, "---- the last crash report ----\n");
            memcpy(t + o, a, an);
            o += an;
            t[o++] = '\n';
        }
        o += (size_t)ksnprintf(t + o, 100, "---- the log of this start ----\n");
        if (bn) memcpy(t + o, b, bn);
        o += bn;
        t[o] = 0;
    }
    kmfree(a);
    kmfree(b);
    *n = o;
    return t;
}
