/* ak_start.c -- "Add to Start" and "Remove" (appkit.h).
 * An app made here is my-NAME everywhere: /usr/share/applications/my-NAME.desktop (marked X-DeviOS-MadeHere=NAME),
 * its icons in hicolor, its program in /var/lib/appkit/apps/my-NAME/, and a record in /var/lib/appkit/made/.  A
 * file that is there without our record, or that a package lists, is never touched.  The updater only writes and
 * removes what packages list, so these files stay over an update.  The Start menu starts it with `appkit open
 * my-NAME` (ak_fence.c), never the program itself: that way it is always behind the fence. */
#include "appkit.h"
#include "image.h"
#include "font.h"
#include "devupd.h"
#include "app_int.h"

static void paths(const char *id, char f[3][P_MAX], char *dir, char *rec)
{
    static const char *const fmt[3] = { "/usr/share/applications/my-%s.desktop", "/usr/share/icons/hicolor/48x48/apps/my-%s.png",
                                        "/usr/share/icons/hicolor/128x128/apps/my-%s.png" };
    for (int i = 0; i < 3; i++) ksnprintf(f[i], P_MAX, fmt[i], id);
    ksnprintf(dir, P_MAX, APPS "/my-%s", id);
    ksnprintf(rec, P_MAX, MADE "/%s.conf", id);
}

/* a package that lists path, or 0 */
static const char *package_of(const char *path)
{
    static char who[64];
    char (*v)[64] = kmalloc(400 * 64), f[P_MAX], q[P_MAX];
    int n = v ? list_dir(root("/var/lib/dvpkg/installed"), v, 400) : 0;
    ksnprintf(q, sizeof q, "\"%s\"", path);
    who[0] = 0;
    for (int i = 0; i < n && !who[0]; i++) {
        ksnprintf(f, sizeof f, "%s/%s", root("/var/lib/dvpkg/installed"), v[i]);
        char *t = rd(f, 0);
        if (t && strstr(t, q)) strlcpy(who, v[i], sizeof who);
        kmfree(t);
    }
    kmfree(v);
    char *e = strstr(who, ".json");
    if (e) *e = 0;
    return who[0] ? who : 0;
}

/* 1: the .desktop file is not there or carries our mark, 0: it is somebody else's */
static int marked(const char *desktop, const char *id)
{
    char mark[80], *t = rd(root(desktop), 0);
    ksnprintf(mark, sizeof mark, "\nX-DeviOS-MadeHere=%s\n", id);
    int r = !t || strstr(t, mark) != 0;
    kmfree(t);
    return r;
}

/* ------------------------------------------------------------------ the icon */
static int png_write(const char *path, const struct image *im)
{
    size_t n;
    uint8_t *d = app_kit_png(im->px, im->stride, im->w, im->h, 1, &n);
    int e = d ? wr(path, d, n, 0644) : -ENOMEM;
    kmfree(d);
    return e;
}

/* a rounded tile in the app's colour, lighter at the top, with one to three letters; drawn at 4 times the size */
static int draw_icon(const struct project *p, int size, struct image *out)
{
    int N = size * 4, m = N / 16, R = N / 5;
    struct image big = { N, N, N, kzalloc((size_t)N * (size_t)N * 4), 1 };
    uint32_t c = (uint32_t)kstrtoul(p->color[0] == '#' ? p->color + 1 : "149C98", 0, 16) & 0xFFFFFF;
    if (!big.px) return -ENOMEM;
    for (int y = m; y < N - m; y++)
        for (int x = m; x < N - m; x++) {
            int dx = x < m + R ? m + R - x : x >= N - m - R ? x - (N - m - R - 1) : 0;
            int dy = y < m + R ? m + R - y : y >= N - m - R ? y - (N - m - R - 1) : 0;
            if (dx * dx + dy * dy > R * R) continue;
            int up = 70 - 90 * (y - m) / (N - 2 * m);        /* +70 at the top to -20 at the bottom */
            uint32_t v = 0xFF;
            for (int s = 16; s >= 0; s -= 8) { int k = (int)(c >> s & 255) + up; v = v << 8 | (uint32_t)KCLAMP(k, 0, 255); }
            big.px[y * N + x] = v;
        }
    font_pack_load();
    const struct font *f = font_pack_face(6);
    if (!f) f = &font_mono;
    char t[8];
    strlcpy(t, p->icon[0] ? p->icon : p->name, sizeof t);
    int n = 0, w = 0, top = 999, bot = -999;
    uint32_t cp[3];
    for (const char *s = t; *s && n < (p->icon[0] ? 3 : 1); n++) { s += utf8_decode(s, strlen(s), &cp[n]); if (cp[n] < 128) cp[n] = (uint32_t)k_toupper((int)cp[n]); }
    for (int i = 0; i < n; i++) {
        const struct font_glyph *g = font_glyph(f, cp[i]);
        if (!g) continue;
        w += g->adv;
        if (g->h && g->by < top) top = g->by;
        if (g->h && g->by + g->h > bot) bot = g->by + g->h;
    }
    if (w && bot > top) {
        /* the letters fill 52 % of the height or 68 % of the width */
        int num = N * 52 / 100, den = bot - top;
        if ((long)w * num / den > N * 68 / 100) { num = N * 68 / 100; den = w; }
        int ox = (N - w * num / den) / 2, oy = (N - (bot - top) * num / den) / 2, pen = 0;
        for (int i = 0; i < n; i++) {
            const struct font_glyph *g = font_glyph(f, cp[i]);
            if (!g) continue;
            int x0 = ox + (pen + g->bx) * num / den, y0 = oy + (g->by - top) * num / den, gw = g->w * num / den, gh = g->h * num / den;
            for (int y = 0; y < gh; y++)
                for (int x = 0; x < gw; x++) {
                    int fx = x * 256 * den / num, fy = y * 256 * den / num, gx = fx >> 8, gy = fy >> 8, X = x0 + x, Y = y0 + y;
                    if (X < 0 || Y < 0 || X >= N || Y >= N || gx >= g->w || gy >= g->h) continue;
                    const uint8_t *a = f->a + g->off;
                    int a00 = a[gy * g->w + gx], a01 = gx + 1 < g->w ? a[gy * g->w + gx + 1] : 0;
                    int a10 = gy + 1 < g->h ? a[(gy + 1) * g->w + gx] : 0, a11 = gx + 1 < g->w && gy + 1 < g->h ? a[(gy + 1) * g->w + gx + 1] : 0;
                    int u = fx & 255, v = fy & 255, al = ((a00 * (256 - u) + a01 * u) * (256 - v) + (a10 * (256 - u) + a11 * u) * v) >> 16;
                    al = KCLAMP((al - 128) * 5 + 128, 0, 255);            /* the small letter made large has soft edges */
                    uint32_t d = big.px[Y * N + X], r = 0xFF;
                    for (int s = 16; s >= 0; s -= 8) { int k = (int)(d >> s & 255); r = r << 8 | (uint32_t)(k + (255 - k) * al / 255); }
                    big.px[Y * N + X] = r;
                }
            pen += g->adv;
        }
    }
    int e = image_scale(&big, size, size, out);
    image_free(&big);
    return e;
}

/* the icon of the sources in src: a picture of the owner's (icon.png ...), else icon.txt (ak_icon.c), else the letters */
int icon_draw(const struct project *p, const char *src, int size, struct image *out)
{
    static const char *const own[] = { "icon.png", "icon.bmp", "icon.jpg", 0 };
    struct image a;
    char f[P_MAX];
    for (int i = 0; own[i]; i++) {
        ksnprintf(f, sizeof f, "%s/%s", src, own[i]);
        if (!is_file(f) || image_load(f, &a)) continue;
        int e = image_scale(&a, size, size, out);
        image_free(&a);
        return e;
    }
    ksnprintf(f, sizeof f, "%s/icon.txt", src);
    char *t = is_file(f) ? rd(f, 0) : 0;
    int e = t ? icon_text(t, size, out, 0, 0) : draw_icon(p, size, out);
    kmfree(t);
    return e;
}

static int make_icon(const struct project *p, int size, const char *path)
{
    struct image b;
    char src[P_MAX];
    ksnprintf(src, sizeof src, "%s/.builds/%d/src", p->dir, p->last);
    int e = icon_draw(p, src, size, &b);
    if (!e) { e = png_write(path, &b); image_free(&b); }
    return e;
}

/* appkit icon PROJECT: the icon of its sources as they are now, 128 pixels, in .builds/icon.png (look's step `icon` shows it too).
 * appkit icon --from DIR --out FILE [--size N]: the same for a folder of an app's sources anywhere, for a build */
int icon_file(const struct project *p, const char *src, int size, const char *out)
{
    struct image b;
    int e = icon_draw(p, src, size, &b);
    if (!e) { e = png_write(out, &b); image_free(&b); }
    return e;
}

int icon_text_file(const char *txt, const char *out, int size)
{
    struct image b;
    int bad = 0;
    if (!size) size = 128;
    if (size < 16 || size > 512) return fail("the size goes from 16 to 512");
    char *t = is_file(txt) ? rd(txt, 0) : 0;
    if (!t) return fail("there is no file %s", txt);
    int e = icon_text(t, size, &b, 1, &bad);
    kmfree(t);
    if (!e) { e = png_write(out, &b); image_free(&b); }
    if (e) return fail("%s could not be written: %s", out, kstrerror(e));
    say("result ok icon=%s warnings=%d", out, bad);
    return 0;
}

int cmd_icon(struct project *p, const char *from, const char *out, int size)
{
    char f[P_MAX], a[P_MAX];
    int bad = 0;
    if (!size) size = 128;
    if (size < 16 || size > 512) return fail("the size goes from 16 to 512");
    if (from) {
        char cwd[P_MAX] = "";
        if (from[0] != '/' && dv_syscall(79, (long)cwd, sizeof cwd, 0, 0, 0, 0) > 0) {     /* a build names it from the top of the source */
            ksnprintf(f, sizeof f, "%s/%s", cwd, from);
            from = f;
        }
        if (real_dir(from, a, sizeof a) || !is_dir(a)) return fail("there is no folder %s", from);
        proj_conf(p, a);
        from = a;
    } else {
        ksnprintf(f, sizeof f, "%s/.builds", p->dir);
        vfs_mkdir_p(f, 0755);
        ksnprintf(f, sizeof f, "%s/.builds/icon.png", p->dir);
        out = f;
        from = p->dir;
    }
    bad = icon_check(from);
    int e = icon_file(p, from, size, out);
    if (e) return fail("%s could not be written: %s", out, kstrerror(e));
    if (!strcmp(out, f)) say("shot %s %dx%d", out, size, size);
    say("result ok icon=%s warnings=%d", out, bad);
    return 0;
}

/* ------------------------------------------------------------------ the Start menu */
/* the kernel's app list and the session manager's read the manifests again */
static int rescan(void)
{
    struct dvupd_hdr h = { DVU_APPS_CHANGED, 0 };
    struct dvupd_rep r = { -EIO, 0 };
    if (root("")[0]) return 0;                           /* a test tree */
    int fd = dv_open(DVUPD_PATH, 02 | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long e = dv_write(fd, &h, sizeof h);
    if (e == (long)sizeof h) e = dv_read(fd, &r, sizeof r);
    dv_close(fd);
    return e < 0 ? (int)e : r.rc;
}

static void mkparent(const char *path)
{
    char d[P_MAX], *s;
    strlcpy(d, path, sizeof d);
    if ((s = strrchr(d, '/')) && s > d) { *s = 0; vfs_mkdir_p(d, 0755); }
}

/* the record of an app made here */
int made_read(const char *id, char *name, size_t ncap, char *project, size_t pcap)
{
    char f[3][P_MAX], dir[P_MAX], rec[P_MAX];
    paths(id, f, dir, rec);
    char *t = is_file(root(rec)) ? rd(root(rec), 0) : 0;
    for (char *s = t; s && *s; ) {
        char *q = strchr(s, '\n');
        if (q) *q = 0;
        if (!strncmp(s, "name=", 5)) strlcpy(name, s + 5, ncap);
        if (!strncmp(s, "project=", 8)) strlcpy(project, s + 8, pcap);
        s = q ? q + 1 : 0;
    }
    kmfree(t);
    return t != 0;
}

/* entries of the first appkit (before the fence) name the program itself: they get the way through the fence */
static int mend_exec(const char *id)
{
    char f[3][P_MAX], dir[P_MAX], rec[P_MAX], ex[80];
    paths(id, f, dir, rec);
    char *t = marked(f[0], id) && !package_of(f[0]) ? rd(root(f[0]), 0) : 0, *e = t ? strstr(t, "\nExec=") : 0, *z = e ? strchr(e + 1, '\n') : 0;
    int n = ksnprintf(ex, sizeof ex, "\nExec=/usr/bin/appkit open my-%s\n", id), did = 0;
    if (z && strncmp(e, ex, (size_t)n)) {
        char *o = kmalloc(strlen(t) + sizeof ex);
        if (o) {
            memcpy(o, t, (size_t)(e - t));
            memcpy(o + (e - t), ex, (size_t)n);
            memcpy(o + (e - t) + n, z + 1, strlen(z + 1) + 1);
            did = !wr(root(f[0]), o, strlen(o), 0644);
            kmfree(o);
        }
    }
    kmfree(t);
    return did;
}

int cmd_add(struct project *p)
{
    char f[3][P_MAX], dir[P_MAX], rec[P_MAX], prog[P_MAX], to[P_MAX], t[1800];
    if (!p->last) return fail("there is no build of this project that works: build it first");
    paths(p->id, f, dir, rec);
    int ours = is_file(root(rec));
    for (int i = 0; i < 3; i++) {
        const char *who = package_of(f[i]);
        struct vfs_stat st;
        if (who) return fail("%s belongs to the package %s: give the app another name", f[i], who);
        if (!ours && !vfs_lstat(root(f[i]), &st)) return fail("%s is there already and was not made here: give the app another name", f[i]);
        mkparent(root(f[i]));
    }
    if (!marked(f[0], p->id)) return fail("%s is no longer the one made here: give the app another name", f[0]);
    vfs_mkdir_p(root(MADE), 0755);
    char fresh[P_MAX];                                   /* the new folder is made beside the old one, which goes when all is there */
    int e = 0;
    ksnprintf(fresh, sizeof fresh, "%s.new", root(dir));
    rm_tree(fresh);
    vfs_mkdir_p(fresh, 0755);
    char (*v)[64] = kmalloc(SRC_MAX * 64), a[P_MAX];     /* what it reads from its project: sounds, pictures, texts; Python's sources */
    ksnprintf(a, sizeof a, "%s/.builds/%d/src", p->dir, p->last);
    if (is_dir(a) && !no_link(a)) return rm_tree(fresh), fail("%s is a link to another place: delete it and build once more", a);
    int n = v ? list_dir(a, v, SRC_MAX) : 0;
    for (int i = 0; i < n && !e; i++) {
        size_t l = strlen(v[i]);
        if (!strcmp(v[i], "app.conf") || (!p->python && l > 2 && (!strcmp(v[i] + l - 2, ".c") || !strcmp(v[i] + l - 2, ".h")))) continue;
        ksnprintf(prog, sizeof prog, "%s/%s", a, v[i]);
        ksnprintf(to, sizeof to, "%s/%s", fresh, v[i]);
        e = copy_file(prog, to, 0644);
    }
    kmfree(v);
    if (!e && !p->python) {
        proj_prog(p, p->last, prog, sizeof prog);
        ksnprintf(to, sizeof to, "%s/my-%s", fresh, p->id);
        e = copy_file(prog, to, 0755);
    }
    if (!e) { rm_tree(root(dir)); e = dv_rename(fresh, root(dir)); }
    if (e) rm_tree(fresh);
    if (e) return fail("the program could not be copied to %s: %s", dir, kstrerror(e));
    /* the record first: whatever is written after it can be removed */
    n = ksnprintf(t, sizeof t, "id=%s\nname=%s\nproject=%s\nbuild=%d\nadded=%lld\n", p->id, p->name, p->dir, p->last, (long long)clock_time());
    if ((e = wr(root(rec), t, (size_t)n, 0644))) return fail("%s could not be written: %s", rec, kstrerror(e));
    e = make_icon(p, 48, root(f[1]));
    if (!e) e = make_icon(p, 128, root(f[2]));
    if (e) say("warning the icon could not be written: %s", kstrerror(e));
    n = ksnprintf(t, sizeof t, "[Desktop Entry]\nType=Application\nName=%s\nComment=%s\nExec=/usr/bin/appkit open my-%s\nIcon=my-%s\nCategories=%s;\n"
                  "X-DeviOS-Instance=single\nX-DeviOS-Restore=%s\nX-DeviOS-MadeHere=%s\n",
                  p->name, p->comment[0] ? p->comment : "Made on this computer with DeviBuilder", p->id, p->id, p->category, p->python ? "none" : "relaunch", p->id);
    if ((e = wr(root(f[0]), t, (size_t)n, 0644))) return fail("%s could not be written: %s", f[0], kstrerror(e));
    if ((e = rescan())) say("warning the Start menu was not told (%s): the app is in it after the next restart", kstrerror(e));
    say("result ok added=my-%s build=%d", p->id, p->last);
    return 0;
}

int cmd_remove(const char *arg, int data)
{
    char f[3][P_MAX], dir[P_MAX], rec[P_MAX];
    const char *id = arg;
    if (id_ok(id)) paths(id, f, dir, rec);
    int named = id_ok(id) && is_file(root(rec));
    if (!strncmp(arg, "my-", 3) && id_ok(arg + 3)) {    /* my-NAME is the app NAME, unless a project is called my-NAME */
        paths(arg + 3, f, dir, rec);
        if (is_file(root(rec))) {
            if (named) return fail("%s can be two apps: say %s or my-%s", arg, arg + 3, arg);
            id = arg + 3;
            named = 1;
        }
    }
    if (!named) return fail("no app \"%s\" was added to Start here", arg);
    paths(id, f, dir, rec);
    if (!marked(f[0], id) || package_of(f[0])) return fail("%s is no longer the one made here; it is left alone", f[0]);
    for (int i = 0; i < 3; i++) if (!i || !package_of(f[i])) dv_unlink(root(f[i]));
    rm_tree(root(dir));
    dv_unlink(root(rec));
    int e = rescan();
    if (e) say("warning the Start menu was not told (%s)", kstrerror(e));
    const char *d = data_dir(id);
    if (data) rm_tree(d);
    else if (is_dir(d)) say("kept its files in %s", d);
    say("result ok removed=my-%s", id);
    return 0;
}

int cmd_made(void)
{
    char (*v)[64] = kmalloc(200 * 64), f[3][P_MAX], dir[P_MAX], rec[P_MAX];
    int n = v ? list_dir(root(MADE), v, 200) : 0, mended = 0;
    for (int i = 0; i < n; i++) {
        char *e = strstr(v[i], ".conf"), name[80] = "", proj[P_MAX] = "";
        if (!e || e[5]) continue;
        *e = 0;
        if (!id_ok(v[i]) || !made_read(v[i], name, sizeof name, proj, sizeof proj)) continue;
        paths(v[i], f, dir, rec);
        mended += mend_exec(v[i]);
        char *t = rd(root(rec), 0), *b = t ? strstr(t, "\nbuild=") : 0;
        say("made my-%s \"%s\" build=%d%s project=%s", v[i], name, b ? (int)kstrtol(b + 7, 0, 10) : 0, is_file(root(f[0])) ? "" : " missing", proj);
        kmfree(t);
    }
    kmfree(v);
    if (mended) rescan();
    say("result ok");
    return 0;
}
