/* sw_back.c -- going back to any build, and a run that a power cut stopped.
 *
 * GOING BACK is an install of an older release: the same signed manifest, the same checks of every file, the same
 * copy of what it replaces (previous/, so it can be undone), the same slots for the core.  What is different is at
 * pkg_apply (lib/pkg/pkg.c).  Here is what is around it:
 *
 *   which builds   the one that previous/ holds (nothing to download), and what the feed still has.  The feed says so
 *                  in builds/index.txt (one build a line, its id first; not signed: it is only a list of names).
 *                  Without that file the builds of this computer's history are asked for one by one.  Each build is
 *                  known by its own signed manifest and planned like an update; one that does not fit is left out
 *   not offered    a build with another core while a new core waits for its first start (two cores nobody has seen
 *                  start would hang on one confirmed one); a build older than BACK_RELEASE, unless this computer has it
 *   afterwards     the automatic mode leaves every build alone up to the one that was the newest when the owner went
 *                  back: stay.txt for this updater, update-skip (one build id) for an older one that takes over now.
 *                  "Update now" and the next newer build end that
 *   packages       that the owner had added and the older build does not have go, and are noted (again.txt): the
 *                  next build that has them brings them back.  What the owner removed stays away
 *   not touched    /home, the settings in /etc that the owner changed, the programs from the Catalog and their
 *                  database (/lib/apk: the same records), the queue of Software
 *
 * THE JOURNAL (apply/): from the moment that every file of a release is here until all of it is written.  "state" has
 * the step, "release.json" the release's signed manifest, so that it can be finished without the network:
 *   step 0  nothing is changed yet; previous/ is being made anew
 *   step 1  files are being written.  The new release's manifest is first.json too: new add-ons are trusted at the
 *           next start, although the installed one does not list them yet
 *   step 2  all files, the boot area and the lists are written; going back: only the updater's own program is not
 * A start that finds it finishes the run before anything else.  Three tries, then everything goes back as it was. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "task.h"
#include "ui.h"
#include "proc.h"
#include "pkg.h"
#include "buildnum.h"          /* Build 289.1 */
#include "bootslot.h"
#include "sw.h"
#include "sw_upd.h"
#include "sw_eng.h"

#define BACK_RELEASE 185                    /* The oldest one that this was tried with */

#define D_PREV   D_ENG "/previous"
#define D_REL    D_PREV "/_release"
#define J_DIR    D_ENG "/apply"
#define J_ST     J_DIR "/state"
#define J_MAN    J_DIR "/release.json"
#define F_FIRST  D_ENG "/first.json"
#define F_STAY   D_ENG "/stay.txt"
#define F_AGAIN  D_ENG "/again.txt"
#define SELF     "/usr/bin/dv-software"
#define KERNEL   "/boot/kernel.bin"
#define C_BUILDS "/var/cache/dvbuilds"      /* the manifests of the builds the feed has */
#define JR_TRIES 3

/* ================================================================ small things */
/* "key=value" lines: the value of key into out, 1; 0: there is none */
static int val(const char *t, const char *key, char *out, size_t cap)
{
    size_t k = strlen(key);
    out[0] = 0;
    for (const char *l = t; l && *l; ) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        if (n > k && !strncmp(l, key, k) && l[k] == '=') {
            n -= k + 1;
            if (n >= cap) n = cap - 1;
            memcpy(out, l + k + 1, n);
            out[n] = 0;
            return 1;
        }
        l = e ? e + 1 : 0;
    }
    return 0;
}

static size_t upto(const char *s, const char *any)          /* the length before the first of these characters */
{
    size_t n = 0;
    while (s[n] && !strchr(any, s[n])) n++;
    return n;
}

static int vnum(const char *t, const char *key)
{
    char v[24];
    return val(t, key, v, sizeof v) ? (int)kstrtol(v, 0, 10) : 0;
}

static char *text_of(const char *path, size_t max)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, max) || !d) return 0;
    ((char *)d)[n] = 0;
    return d;
}

static int write_safe(const char *path, const char *text)
{
    char tmp[128];
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    int rc = vfs_write_all(tmp, text, strlen(text));
    return rc ? rc : vfs_rename(tmp, path);
}

static int there(const char *path)
{
    struct vfs_stat sb;
    return !vfs_stat(path, &sb);
}

static int id_fits(const char *s)
{
    size_t n = 0;
    for (; s && s[n]; n++) if (!((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'z'))) return 0;
    return n >= 4 && n <= 16;
}

/* a signed manifest on this computer into c->m; its signature is checked like the feed's */
static int man_file(struct uctx *c, const char *path)
{
    void *raw = 0, *sig = 0;
    size_t rn = 0, sn = 0;
    char sp[160];
    ksnprintf(sp, sizeof sp, "%s.sig", path);
    int rc = vfs_read_all(path, &raw, &rn, MAN_MAX);
    if (!rc) rc = vfs_read_all(sp, &sig, &sn, 1024);
    if (rc) ksnprintf(c->why, sizeof c->why, "%s cannot be read", path);
    if (!rc) rc = upd_load_key(c);
    if (!rc && !upd_sig_ok(c, raw, rn, sig, sn)) {
        ksnprintf(c->why, sizeof c->why, "%s does not match its signature", path);
        rc = -EBADMSG;
    }
    if (!rc) rc = upd_man_parse(&c->m, raw, rn, c->why, sizeof c->why);
    if (rc) { kmfree(raw); kmfree(sig); return rc; }
    c->m.raw = raw;
    c->m.rawn = rn;
    c->m.sig = sig;
    c->m.sign = sn;
    return 0;
}

/* ================================================================ the core that runs */
static int run_id(char *id)                 /* its id (/proc/modset), 0: it does not say */
{
    char *b = text_of("/proc/modset", 512);
    id[0] = 0;
    if (b && !strncmp(b, "core ", 5)) { strlcpy(id, b + 5, 17); id[upto(id, " \n")] = 0; }
    kmfree(b);
    return id[0] != 0;
}

/* a core's id is the FNV-1a of its code and constants, the beginning of kernel.bin (module.c, mod_core_id): how much
 * of it is not written down, but no other beginning has the same sum */
int sw_core_in(const char *path)
{
    char id[17];
    void *d = 0;
    size_t n = 0;
    int r = 0;
    if (!run_id(id)) return -1;
    if (vfs_read_all(path, &d, &n, 16u << 20) || !d) return 0;
    const uint8_t *p = d;
    uint64_t want = (uint64_t)kstrtoull(id, 0, 16), h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n && !r; i++) {
        h ^= i >= 8 && i < 12 ? 0 : p[i];
        h *= 0x100000001b3ull;
        r = h == want && i > 4096;
    }
    kmfree(d);
    return r;
}

/* a release's kernel.bin (its hash) and the version of its core package */
static int man_core(const char *path, char *sha, int *ver)
{
    void *d = 0;
    size_t n = 0;
    char why[96];
    struct uman *m = kzalloc(sizeof *m);
    int ok = 0;
    sha[0] = 0;
    *ver = 0;
    if (m && !vfs_read_all(path, &d, &n, MAN_MAX) && !upd_man_parse(m, d, n, why, sizeof why)) {
        struct ufile *f = upd_ufind(m->f, m->n, KERNEL);
        for (int i = 0; i < m->npk; i++)
            if (!strcmp(m->pk[i].kind, "core") && m->pk[i].version[0] == 'r') *ver = (int)kstrtol(m->pk[i].version + 1, 0, 10);
        if (f) { strlcpy(sha, f->sha, 65); ok = 1; }
        upd_man_free(m);
    }
    kmfree(d);
    kmfree(m);
    return ok;
}

/* the running core's kernel.bin, as the signed lists on this computer have it: its hash and its release.  The folder
 * of its own modules has the list of its release; else it is the installed one, whichever list that is in just now */
static int core_known(char *sha, int *ver)
{
    static const char *const lists[] = { P_INST, J_MAN, D_REL "/installed.json" };
    char id[17], p[96], h[65];
    uint64_t sz;
    sha[0] = 0;
    *ver = 0;
    if (!run_id(id)) return 0;
    ksnprintf(p, sizeof p, "/lib/modules/core-%s/installed.json", id);
    if (man_core(p, sha, ver)) return 1;
    if (sw_core_in(KERNEL) != 1 || upd_hash_file(KERNEL, h, &sz)) return 0;
    for (size_t i = 0; i < KARRAY_SIZE(lists); i++) if (man_core(lists[i], sha, ver) && !strcmp(sha, h)) return 1;
    strlcpy(sha, h, 65);
    *ver = 0;
    return 1;
}

int sw_core_version(void)
{
    char sha[65];
    int v;
    if (core_known(sha, &v) && v) return v;
    return there("/proc/bootslot") ? 189 : 0;              /* no list names it (a fresh copy): only r189 and later have that file */
}

/* where the drive's boot area has this kernel (bootslot.h, bootslot.c have the block's layout) */
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* the drive that DeviOS starts from, and its slots block: 1 valid, 0 none, -1 cannot be read */
struct slots { uint32_t active, tr, state; char build[2][17]; };
static int slots_read(char *dev, size_t cap, struct slots *b)
{
    char *m = text_of("/proc/mounts", 4096);
    uint8_t s0[512], s[512];
    uint32_t sum = 0;
    int err = 0, r = -1;
    dev[0] = 0;
    for (char *l = m; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        char *q = strchr(l, ' ');
        if (!strncmp(l, "/dev/", 5) && q && q[1] == '/' && q[2] == ' ' && (size_t)(q - l) < cap) {
            memcpy(dev, l, (size_t)(q - l));
            dev[q - l] = 0;
        }
    }
    kmfree(m);
    for (size_t i = strlen(dev); i > 0 && dev[i - 1] >= '0' && dev[i - 1] <= '9'; i--) dev[i - 1] = 0;
    /* a drive shared with others: "area /dev/PART" (kernel/bootarea.h), and all sectors count from there */
    char *bs = text_of("/proc/bootslot", 4096), *a = bs ? strstr(bs, "\narea /dev/") : 0;
    if (a) {
        size_t n = 0;
        for (a += 6; a[n] && a[n] != '\n'; n++) { }
        if (n < cap) { memcpy(dev, a, n); dev[n] = 0; }
    }
    kmfree(bs);
    memset(b, 0, sizeof *b);
    b->tr = BOOTSLOT_NONE;
    vfs_file *f = dev[0] ? vfs_open(dev, O_RDONLY, 0, &err) : 0;
    if (f && vfs_pread(f, s0, 512, 0) == 512 && vfs_pread(f, s, 512, (uint64_t)BOOTSLOT_CTL_LBA * 512) == 512) {
        r = 0;
        for (int i = 0; i < BOOTSLOT_BLOCK_LEN; i += 4) sum += le32(s + BOOTSLOT_BLOCK_OFF + i);
        if (!memcmp(s + 32, "DVSLOTS1", 8) && !sum && le32(s + 40) == le32(s0 + 440) && le32(s + 44) <= 1) {
            b->active = le32(s + 44);
            b->tr = le32(s + 48);
            b->state = le32(s + 52);
            memcpy(b->build[0], s + 64, 16);
            memcpy(b->build[1], s + 80, 16);
            r = 1;
        }
    }
    if (f) vfs_close(f);
    return r;
}

static int slot_same(vfs_file *f, uint32_t slot, const uint8_t *k, size_t n)
{
    uint8_t *b = kmalloc(65536);
    uint64_t at = (uint64_t)(slot ? BOOTSLOT_LBA_B : BOOTSLOT_LBA_A) * 512;
    int same = b != 0;
    for (size_t o = 0; o < n && same; o += 65536) {
        size_t w = n - o < 65536 ? n - o : 65536, r = (w + 511) & ~(size_t)511;
        same = vfs_pread(f, b, r, at + o) == (ssize_t)r && !memcmp(b, k + o, w);
    }
    kmfree(b);
    return same;
}

int sw_slot_of(const char *path)
{
    char dev[40];
    struct slots b;
    void *k = 0;
    size_t n = 0;
    int err = 0, r = 0;
    if (slots_read(dev, sizeof dev, &b) < 0 || vfs_read_all(path, &k, &n, 16u << 20)) return 0;
    vfs_file *f = vfs_open(dev, O_RDONLY, 0, &err);
    if (f) {
        int on = b.tr <= 1 && b.tr != b.active && (b.state == BOOTSLOT_ST_ARMED || b.state == BOOTSLOT_ST_TRYING);
        if (slot_same(f, b.active, k, n)) r |= SLOT_CONFIRMED;
        if (on && slot_same(f, b.tr, k, n)) r |= b.state == BOOTSLOT_ST_ARMED ? SLOT_ARMED : SLOT_TRYING;
        else if (on && b.state == BOOTSLOT_ST_ARMED) r |= SLOT_OTHER;
        vfs_close(f);
    }
    kmfree(k);
    return r;
}

/* the first start of this build's core failed, and nothing was written to the slots since */
static int slot_failed(const char *build)
{
    char dev[40];
    struct slots b;
    return slots_read(dev, sizeof dev, &b) == 1 && b.state == BOOTSLOT_ST_FAILED && !strncmp(b.build[1 - b.active], build, 16);
}

/* the kernel says that this build's core did not start.  A core that came by a restart without a power-off says so of itself
 * when one before it had failed: it has the words of the last real start (bootslot.c), and the updater took a good new core
 * back again.  The slots know: 0: this one did not fail */
int sw_slot_failed(const char *build)
{
    char dev[40];
    struct slots b;
    return slots_read(dev, sizeof dev, &b) != 1 || slot_failed(build);
}

int sw_core_patched(void)
{
    char *v = 0;
    size_t n = 0;
    int r = 0;
    if (sw_req(DVU_LP_STATE, 0, 0, (void **)&v, &n) == 0 && v) {      /* base, effective, the patches as a list */
        size_t o = strlen(v) + 1;
        if (o < n) o += strlen(v + o) + 1;
        r = o < n && v[o] && strcmp(v + o, "[]");
    }
    kmfree(v);
    return r;
}

/* ================================================================ what previous/ has */
static int rel_pair(char *to, char *from)    /* previous/_release/build */
{
    char *b = text_of(D_REL "/build", 4096);
    int ok = b && val(b, "to", to, 32) && val(b, "from", from, 32);
    kmfree(b);
    return ok;
}

int sw_kept_build(char *id, size_t cap)
{
    char to[32], from[32], inst[32];
    upd_inst_read(inst, sizeof inst);
    if (!rel_pair(to, from) || strcmp(from, inst) || !strcmp(to, inst) || !there(D_REL "/installed.json") ||
        !there(D_REL "/installed.json.sig")) return 0;
    strlcpy(id, to, cap);
    return 1;
}

int sw_kept_manifest(struct uctx *c)
{
    char id[32];
    if (!c->target[0] || !sw_kept_build(id, sizeof id) || strcmp(id, c->target)) return 0;
    if (man_file(c, D_REL "/installed.json") || strcmp(c->m.build, id)) {
        upd_man_free(&c->m);
        c->why[0] = 0;
        return 0;
    }
    c->here = 1;
    return 1;
}

static struct uman *km;                      /* the kept build's list, read once for each state of previous/ */
static int64_t km_t;
static struct uman *kept_list(void)
{
    struct vfs_stat sb;
    void *d = 0;
    size_t n = 0;
    char why[96];
    if (vfs_stat(D_REL "/installed.json", &sb)) return 0;
    if (km && km_t == sb.mtime) return km;
    if (km) upd_man_free(km);
    else km = kzalloc(sizeof *km);
    km_t = sb.mtime;
    if (km && !vfs_read_all(D_REL "/installed.json", &d, &n, MAN_MAX)) {
        upd_man_parse(km, d, n, why, sizeof why);
        kmfree(d);
    }
    return km;
}

static int kept_path(struct uctx *c, const struct ufile *f, char *out, size_t cap)
{
    struct uman *k = kept_list();
    struct ufile *o = k && k->n ? upd_ufind(k->f, k->n, f->path) : 0;
    struct vfs_stat sb;
    if (!o || o->size != f->size || strcmp(o->sha, f->sha)) return 0;
    ksnprintf(out, cap, D_PREV "/%s/files%s", f->pkg >= 0 ? c->m.pk[f->pkg].name : "_files", f->path);
    return !vfs_stat(out, &sb) && sb.size == f->size;
}

int sw_kept_has(struct uctx *c, const struct ufile *f)
{
    char p[VFS_PATH_MAX];
    return kept_path(c, f, p, sizeof p);
}

void sw_kept_seed(struct uctx *c)
{
    char p[VFS_PATH_MAX], cp[128], h[65];
    uint64_t sz, all = 0;
    int n = 0;
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (!f->chg || !kept_path(c, f, p, sizeof p)) continue;
        if (!n && !c->back) upd_stage(UPD_FETCHING, 0, "Getting the files ready");
        upd_cache_path(cp, sizeof cp, f->sha, 0);
        if (there(cp) || upd_mkparent(cp)) continue;
        if (upd_copy_hashed(p, cp, h, &sz) || sz != f->size || strcmp(h, f->sha)) { vfs_unlink(cp); continue; }
        n++;
        all += sz;
    }
    if (n) klog(KLOG_NOTICE, "update: %d files (%llu bytes) of build %s are on this computer already", n, (unsigned long long)all,
                c->m.build);
}

/* ================================================================ packages that come back later */
int sw_again_has(const char *name)
{
    char *b = text_of(F_AGAIN, 8192);
    size_t l = strlen(name);
    int r = 0;
    for (char *s = b; s && *s && !r; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : 0) r = !strncmp(s, name, l) && (s[l] == '\n' || !s[l]);
    kmfree(b);
    return r;
}

void sw_again_set(const char *name, int on)
{
    if (sw_again_has(name) == !!on) return;
    char *b = text_of(F_AGAIN, 8192), *n = kzalloc((b ? strlen(b) : 0) + strlen(name) + 4);
    size_t l = strlen(name), o = 0;
    for (char *s = b; n && s && *s; ) {
        char *e = strchr(s, '\n');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k && !(k == l && !strncmp(s, name, l))) { memcpy(n + o, s, k); o += k; n[o++] = '\n'; }
        s = e ? e + 1 : 0;
    }
    if (n && on) { memcpy(n + o, name, l); o += l; n[o++] = '\n'; }
    if (n && o) write_safe(F_AGAIN, n);
    else vfs_unlink(F_AGAIN);
    kmfree(b);
    kmfree(n);
}

/* ================================================================ which builds the automatic mode leaves alone */
int sw_stay_leaves(const struct uman *m)
{
    char *b = text_of(F_STAY, 512), t[24], at[32], inst[32];
    int r = 0;
    if (!b) return 0;
    upd_inst_read(inst, sizeof inst);
    if (!val(b, "at", at, sizeof at) || strcmp(at, inst)) vfs_unlink(F_STAY);      /* the owner's choice is not what is here now */
    else r = val(b, "built", t, sizeof t) && t[0] && m->built[0] && strcmp(m->built, t) <= 0;
    kmfree(b);
    return r;
}

int sw_went_back(void)
{
    char *b = text_of(F_STAY, 512), at[32], inst[32];
    upd_inst_read(inst, sizeof inst);
    int r = b && val(b, "at", at, sizeof at) && !strcmp(at, inst);
    kmfree(b);
    return r;
}

void sw_back_done(struct uctx *c)
{
    struct upd_status *st = upd_sp();
    if (c->target[0] && c->nw_id[0] && strcmp(c->m.built, c->nw_built) < 0) {
        char b[160];
        ksnprintf(b, sizeof b, "at=%s\nbuild=%s\nnumber=%d\nbuilt=%s\n", c->m.build, c->nw_id, c->nw_number, c->nw_built);
        write_safe(F_STAY, b);
        vfs_write_all(P_SKIP, c->nw_id, strlen(c->nw_id));             /* what an older updater understands */
        strlcpy(st->skip, c->nw_id, sizeof st->skip);
        klog(KLOG_NOTICE, "update: the owner chose %s: the automatic mode leaves everything up to %s", c->m.build, c->nw_id);
    } else if (there(F_STAY)) vfs_unlink(F_STAY);
    char *b = text_of(F_AGAIN, 8192);                                  /* the ones this build brought back */
    for (char *s = b; s && *s; ) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        if (pkg_installed(s, 0, 0)) sw_again_set(s, 0);
        s = e ? e + 1 : 0;
    }
    kmfree(b);
}

/* the newest build that is known: the feed's, the last look's, or the installed one */
static void newest(struct uctx *c, const char *inst_built)
{
    struct upd_status *st = upd_sp();
    struct dvupd_info in;
    strlcpy(c->nw_id, c->inst, sizeof c->nw_id);
    strlcpy(c->nw_built, inst_built, sizeof c->nw_built);
    c->nw_number = st->number;
    if (st->latest[0] && strcmp(st->latest_built, c->nw_built) > 0) {
        strlcpy(c->nw_id, st->latest, sizeof c->nw_id);
        strlcpy(c->nw_built, st->latest_built, sizeof c->nw_built);
        c->nw_number = st->latest_number;
    }
    if (sw_info(&in) || !in.net_up || (c->here && sw_away(0))) return;        /* nobody answered a moment ago */
    struct uctx *n = upd_ctx_new(-1);
    if (!n) return;
    n->url_arg = c->url_arg;
    if ((c->url[0] ? (strlcpy(n->url, c->url, sizeof n->url), 0) : upd_feed_url(n)) == 0 && !upd_load_key(n)) {
        int rc = upd_man_fetch(n, "latest-full.json", &n->m);
        if (rc == -ENOENT) rc = upd_man_fetch(n, "latest.json", &n->m);
        if (!rc && strcmp(n->m.built, c->nw_built) >= 0) {
            strlcpy(c->nw_id, n->m.build, sizeof c->nw_id);
            strlcpy(c->nw_built, n->m.built, sizeof c->nw_built);
            c->nw_number = n->m.number;
            strlcpy(st->latest, n->m.build, sizeof st->latest);        /* a look like any other */
            strlcpy(st->latest_built, n->m.built, sizeof st->latest_built);
            st->latest_number = n->m.number;
            upd_pt_set(st, 2, n->m.point);
            strlcpy(st->notes, n->m.notes ? n->m.notes : "", UPD_NOTES_MAX);   /* the bytes after it say the points */
            st->nnotes = n->m.nnotes;
            st->checked = clock_time();
        }
    }
    upd_ctx_free(n);
}

/* can this computer go from here to the build in c->m (its plan comes later): 0, or -errno and c->why */
static int reachable(struct uctx *c)
{
    struct ufile *k = upd_ufind(c->m.f, c->m.n, KERNEL);
    char sha[65];
    int ver;
    if (c->m.pkg_format != 1 || !c->m.npk || !k || !upd_ufind(c->m.f, c->m.n, SELF) || (!c->here && c->m.release < BACK_RELEASE)) {
        ksnprintf(c->why, sizeof c->why, "build %s is too old for this updater to go back to", c->m.build);
        return -EOPNOTSUPP;
    }
    /* a core from before ext4 was in kernel.bin finds no root on such a drive.  The release that brought it has the drive's check too */
    struct vfs_statfs fs;
    if (!vfs_statfs("/", &fs) && !strcmp(fs.fstype, "ext4") && !upd_ufind(c->m.f, c->m.n, "/usr/lib/drive-check/e2fsck")) {
        ksnprintf(c->why, sizeof c->why, "build %s is too old for this computer's drive (ext4): it could not start from it", c->m.build);
        return -EOPNOTSUPP;
    }
    if (upd_sp()->core_pending && core_known(sha, &ver) && strcmp(sha, k->sha)) {
        ksnprintf(c->why, sizeof c->why, "a new core waits for its first start: restart first, then go back to %s", c->m.build);
        return -EBUSY;
    }
    if (upd_sp()->core_pending && !sha[0]) {
        ksnprintf(c->why, sizeof c->why, "a new core waits for its first start, and the one that runs is not known");
        return -EBUSY;
    }
    return 0;
}

int sw_back_look(struct uctx *c, const char *inst_built)
{
    char a[48], b[48], line[160];
    if (c->m.built[0] && inst_built[0]) c->back = strcmp(c->m.built, inst_built) < 0;
    else c->back = c->here || (c->m.number > 0 && build_cmp(c->m.number, c->m.point, upd_sp()->number, UPD_POINT(upd_sp())) < 0);
    newest(c, inst_built);
    if (!c->back) return 0;
    klog(KLOG_NOTICE, "update: going back to %s from %s (the newest is %s)", c->m.build, c->inst, c->nw_id);
    ksnprintf(line, sizeof line, "Going back to %s from %s.", upd_blabel(a, sizeof a, c->m.build, c->m.number, c->m.point),
              upd_blabel(b, sizeof b, c->inst, upd_sp()->number, UPD_POINT(upd_sp())));
    upd_say(c, line);
    if (upd_core_trial()) {
        ksnprintf(c->why, sizeof c->why, "the new core is in its first minute; try again when it is over");
        return -EBUSY;
    }
    return reachable(c);
}

void sw_back_plain(const struct uctx *c, int rc, char *out, size_t cap)
{
    char n[48], x[24];
    if (c->m.number > 0) ksnprintf(n, sizeof n, "Build %s", build_num(x, sizeof x, c->m.number, c->m.point));
    else strlcpy(n, "This build", sizeof n);
    sw_plain(rc, c->why, out, cap);
    if (strstr(c->why, "waits for its first start"))
        strlcpy(out, "Restart first\nDeviOS has a new core that starts with the next restart. After that it can go back.", cap);
    else if (strstr(c->why, "in its first minute"))
        strlcpy(out, "One minute, please\nDeviOS has just started with a new core. Try it again in a minute.", cap);
    else if (strstr(c->why, "everything is as it was"))
        strlcpy(out, "Going back did not work\nA part of the older build could not be installed. Everything is as it was before.", cap);
    else if (rc == -ECANCELED) strlcpy(out, "Cancelled\nNothing was changed.", cap);
    else if (rc == -EOPNOTSUPP) strlcpy(out, "DeviOS can't go back that far\nThis build is too old. Nothing was changed.", cap);
    else if (c->away) ksnprintf(out, cap, "Going back did not happen\nThe update server does not answer, and %s comes from there. Nothing was changed.", n);
    else if (rc == -ENOENT) strlcpy(out, "The update server no longer has this build\nNothing was changed.", cap);
    else if (c->back && !strncmp(out, "The update did not finish", 25)) strlcpy(out, "Going back did not finish\nNothing more was changed. You can try it again.", cap);
}

/* ================================================================ the journal */
struct jr {
    char to[32], from[32], nw_id[32], nw_built[24];
    int step, back, tries, undo, automatic, from_n, nw_number, owner;
    uint64_t bytes;
};
static struct jr J;

static int jr_save(void)
{
    char b[512];
    ksnprintf(b, sizeof b, "to=%s\nfrom=%s\nstep=%d\nback=%d\ntries=%d\nundo=%d\nauto=%d\nowner=%d\nfrom_number=%d\nbytes=%llu\n"
              "newest=%s\nnewest_number=%d\nnewest_built=%s\n", J.to, J.from, J.step, J.back, J.tries, J.undo, J.automatic, J.owner,
              J.from_n, (unsigned long long)J.bytes, J.nw_id, J.nw_number, J.nw_built);
    int rc = write_safe(J_ST, b), r2 = vfs_sync();
    return rc ? rc : r2;
}

static int jr_load(void)
{
    char *b = text_of(J_ST, 4096), v[32];
    memset(&J, 0, sizeof J);
    if (!b) return 0;
    val(b, "to", J.to, sizeof J.to);
    val(b, "from", J.from, sizeof J.from);
    val(b, "newest", J.nw_id, sizeof J.nw_id);
    val(b, "newest_built", J.nw_built, sizeof J.nw_built);
    J.step = vnum(b, "step");
    J.back = vnum(b, "back");
    J.tries = vnum(b, "tries");
    J.undo = vnum(b, "undo");
    J.automatic = vnum(b, "auto");
    J.owner = vnum(b, "owner");
    J.from_n = vnum(b, "from_number");
    J.nw_number = vnum(b, "newest_number");
    if (val(b, "bytes", v, sizeof v)) J.bytes = (uint64_t)kstrtoull(v, 0, 10);
    kmfree(b);
    return J.to[0] && J.from[0];
}

int sw_jr_open(void) { return there(J_ST); }

/* room for the lists at the end of a run (the release file, installed.json, the database: under 6 MB with their new copies
 * beside them).  Another program that filled the disk in between left them empty, and DeviOS did not know which build it was */
#define J_ROOM J_DIR "/room"
#define ROOM_MB 8
int sw_jr_room(int on)
{
    int rc = 0;
    if (!on) { vfs_unlink(J_ROOM); return 0; }
    uint8_t *z = kzalloc(1u << 20);
    vfs_file *f = z ? vfs_open(J_ROOM, O_WRONLY | O_CREAT | O_TRUNC, 0600, &rc) : 0;
    if (!z) return -ENOMEM;
    for (int i = 0; f && i < ROOM_MB && !rc; i++) { ssize_t w = vfs_write(f, z, 1u << 20); rc = w == 1 << 20 ? 0 : w < 0 ? (int)w : -ENOSPC; }
    if (f) { int ce = vfs_close(f); if (!rc) rc = ce; }
    if (rc) vfs_unlink(J_ROOM);
    kmfree(z);
    return rc;
}

int sw_jr_begin(struct uctx *c)
{
    memset(&J, 0, sizeof J);
    strlcpy(J.to, c->m.build, sizeof J.to);
    strlcpy(J.from, c->inst, sizeof J.from);
    strlcpy(J.nw_id, c->nw_id, sizeof J.nw_id);
    strlcpy(J.nw_built, c->nw_built, sizeof J.nw_built);
    J.nw_number = c->nw_number;
    J.back = c->back;
    J.owner = c->target[0] != 0;
    J.automatic = c->automatic;
    J.from_n = upd_sp()->number;
    J.bytes = upd_sp()->bytes;
    if (!c->m.raw || !c->m.sig) return -EINVAL;
    int rc = vfs_mkdir_p(J_DIR, 0755);
    if (!rc) rc = vfs_write_all(J_MAN, c->m.raw, c->m.rawn);
    if (!rc) rc = vfs_write_all(J_MAN ".sig", c->m.sig, c->m.sign);
    if (!rc) rc = sw_jr_room(1);
    if (!rc) rc = vfs_sync();                              /* the downloads too: it can be finished from them */
    if (!rc) rc = jr_save();
    if (rc) sw_jr_end();
    return rc;
}

int sw_jr_step(int step)
{
    if (step == 1) {                                       /* from here on new add-ons are on the disk */
        upd_copy_file(J_MAN, F_FIRST);
        upd_copy_file(J_MAN ".sig", F_FIRST ".sig");
    }
    J.step = step;
    return jr_save();
}

void sw_jr_close(int rc)
{
    if (rc < 0 && jr_load() && J.step) return;
    sw_jr_end();
}

/* the core of `from` did not start on this computer, and the whole release goes back to `to` (pkg.c, try_failed_task) */
void sw_jr_fallback(const char *from, const char *to)
{
    memset(&J, 0, sizeof J);
    strlcpy(J.to, from, sizeof J.to);
    strlcpy(J.from, to, sizeof J.from);
    J.step = J.undo = 1;
    if (!vfs_mkdir_p(J_DIR, 0755)) jr_save();
}

void sw_jr_end(void)
{
    if (!there(J_DIR)) return;
    vfs_unlink(J_ST);
    vfs_sync();
    vfs_unlink(J_ST ".new");
    vfs_unlink(J_ROOM);
    vfs_unlink(J_MAN);
    vfs_unlink(J_MAN ".sig");
    vfs_rmdir(J_DIR);
}

/* it is not about what is on this computer any more: an older updater ended that run and left the journal, or
 * Recovery put everything back */
static const char *jr_stale(void)
{
    char inst[32], to[32], from[32], why[96];
    void *d = 0;
    size_t n = 0;
    char *rel = text_of(P_REL, 4096);
    int named = rel && val(rel, "build", inst, sizeof inst) && inst[0];       /* an empty release file is no other build */
    kmfree(rel);
    if (named && strcmp(inst, J.from) && strcmp(inst, J.to)) return "another build is installed";
    if (J.step && (!rel_pair(to, from) || strcmp(to, J.from) || strcmp(from, J.to))) return "another run came after it";
    if (J.step && !vfs_read_all(F_FIRST, &d, &n, MAN_MAX)) {
        struct uman *m = kzalloc(sizeof *m);
        int other = m && !upd_man_parse(m, d, n, why, sizeof why) && strcmp(m->build, J.to);
        if (m) upd_man_free(m);
        kmfree(m);
        kmfree(d);
        if (other) return "the updater of another build came after it";
    }
    return 0;
}

/* everything as it was before the run.  J.undo: 1 the core that runs is the one from before, 2 it is the new one */
static int jr_undo(struct uctx *c)
{
    struct upd_status *st = upd_sp();
    char kp[200], *names = 0;
    if (J.undo != 1 && J.undo != 2) {
        int cnt = upd_dir_names(D_PREV, &names);
        J.undo = 1;
        for (char *s = names; s && cnt > 0; cnt--, s += strlen(s) + 1) {
            ksnprintf(kp, sizeof kp, D_PREV "/%s/files" KERNEL, s);
            if (there(kp) && !sw_core_in(kp)) J.undo = 2;
        }
        kmfree(names);
        jr_save();
    }
    upd_stage(UPD_APPLYING, 20, "Putting everything back as it was");
    pkg_plan_free(c);
    upd_man_free(&c->m);
    strlcpy(c->m.build, J.from, sizeof c->m.build);        /* the slot's name, when a kernel is written */
    sw_jr_room(0);
    int rc = J.step ? pkg_undo(c, J.undo == 1) : 0;
    if (rc < 0) {
        klog(KLOG_ERR, "update: the run into %s cannot be taken back: %s", J.to, c->why);
        if (J.tries > JR_TRIES + 3) sw_jr_end();           /* never for ever: the next check takes it from there */
        return rc;
    }
    if (J.undo == 2 && !(sw_slot_of(KERNEL) & (SLOT_ARMED | SLOT_CONFIRMED)) && !upd_boot_write(c)) {
        st->core_pending = 1;
        strlcpy(st->restart_build, J.from, sizeof st->restart_build);
    } else if (J.undo == 1) st->core_pending = 0;
    sw_jr_end();
    klog(KLOG_NOTICE, "update: the run into %s could not be finished: build %s is back", J.to, J.from);
    ui_notify("Software", J.back ? "Going back could not be finished. DeviOS is as it was before." :
              "An update could not be finished. DeviOS is as it was before.", UI_ICON_WARNING);
    upd_stage(st->restart || st->core_pending ? UPD_RESTART : UPD_UPTODATE, 100,
              st->restart == 1 || st->core_pending ? "Restart to finish" : "Up to date");
    return 0;
}

int sw_jr_run(void)
{
    struct upd_status *st = upd_sp();
    const char *stale;
    if (!jr_load()) { sw_jr_end(); return 0; }
    if ((stale = jr_stale())) {
        klog(KLOG_NOTICE, "update: the run into %s that was open is not any more: %s", J.to, stale);
        sw_jr_end();
        return 0;
    }
    struct uctx *c = upd_ctx_new(-1);
    if (!c) return -ENOMEM;
    int rc = 0, need = 0, automatic = 0;
    if (J.step && !J.undo && slot_failed(J.to)) J.undo = 1;            /* its core did not start: the one from before runs */
    J.tries++;
    jr_save();
    klog(KLOG_NOTICE, "update: the run into %s was stopped (step %d): %s, try %d", J.to, J.step,
         J.undo || J.tries > JR_TRIES ? "taking it back" : "finishing it", J.tries);
    c->back = J.back;
    c->automatic = J.automatic;
    c->resume = J.step ? 2 : 1;
    strlcpy(c->inst, J.from, sizeof c->inst);
    if (J.owner) strlcpy(c->target, J.to, sizeof c->target);
    strlcpy(c->nw_id, J.nw_id, sizeof c->nw_id);
    strlcpy(c->nw_built, J.nw_built, sizeof c->nw_built);
    c->nw_number = J.nw_number;
    if (J.undo || J.tries > JR_TRIES) { rc = jr_undo(c); upd_ctx_free(c); return rc; }
    upd_stage(UPD_APPLYING, 0, J.back ? "Finishing the way back" : "Finishing the update");
    rc = man_file(c, J_MAN);
    if (!rc && J.step == 2) {
        char h[65];
        uint64_t sz;
        struct ufile *f = upd_ufind(c->m.f, c->m.n, SELF);
        if (f && !upd_hash_file(SELF, h, &sz) && !strcmp(h, f->sha)) {       /* only the last words were missing */
            strlcpy(st->build, J.to, sizeof st->build);
            st->number = c->m.number;
            upd_pt_set(st, 1, c->m.point);
            sw_back_done(c);
            goto done;
        }
    }
    if (!rc) rc = pkg_plan_release(c);
    if (!rc) {
        if (c->resume == 2) pkg_in_place(c, 0);
        for (int i = 0; i < c->m.n; i++) {
            char cp[128];
            struct vfs_stat sb;
            if (!c->m.f[i].chg) continue;
            upd_cache_path(cp, sizeof cp, c->m.f[i].sha, 0);
            need += vfs_stat(cp, &sb) || sb.size != c->m.f[i].size;
        }
        sw_cancel_clear();
        if (need) rc = upd_feed_url(c);
        if (!rc) rc = upd_do_fetch(c);
        if (!rc && c->resume == 2) pkg_in_place(c, 1);
        if (!rc) rc = pkg_apply(c);
    }
    if (rc) {
        klog(KLOG_WARN, "update: the run into %s is not finished: %s", J.to, c->why[0] ? c->why : kstrerror(rc));
        if (rc == -ENOSPC) { J.tries--; jr_save(); }       /* it waits for room, however long that takes */
        if (sw_jr_open()) {                                /* else pkg_apply took it back itself */
            if (!J.step) {                                 /* nothing was changed: as if it had not begun */
                sw_jr_end();
                upd_stage(st->restart || st->core_pending ? UPD_RESTART : UPD_UPTODATE, 100, "");
            } else if (J.tries >= JR_TRIES) rc = jr_undo(c);
        }
        upd_ctx_free(c);
        return rc;
    }
done:
    upd_history(c, J.from, J.from_n, J.bytes, J.automatic);
    automatic = J.automatic;
    klog(KLOG_NOTICE, "update: the run into %s is finished", J.to);
    sw_jr_end();
    vfs_unlink(P_VAR "/update-try");                       /* the guard: this run ended */
    upd_ctx_free(c);
    return automatic && (st->restart == 1 || st->core_pending);
}

/* ================================================================ the builds */
static int newer_first(const struct sw_build *a, const char *ab, const struct sw_build *b, const char *bb)
{
    int r = strcmp(ab, bb);
    return r ? r > 0 : build_cmp(a->number, a->point, b->number, b->point) > 0;
}

/* a build's signed manifest into c->m: this computer's copy (its signature is checked again), else the feed's */
static int build_man(struct uctx *c, const char *id)
{
    char rel[64], p[96];
    if (sw_kept_manifest(c)) return 0;
    ksnprintf(p, sizeof p, C_BUILDS "/%s.json", id);
    if (there(p)) {
        if (!man_file(c, p) && !strcmp(c->m.build, id)) return 0;
        upd_man_free(&c->m);
        vfs_unlink(p);
    }
    if (!c->url[0]) return -ENETUNREACH;
    ksnprintf(rel, sizeof rel, "builds/%s.json", id);
    int rc = upd_man_fetch(c, rel, &c->m);
    if (rc) return rc;
    if (strcmp(c->m.build, id)) return -EPROTO;
    vfs_mkdir_p(C_BUILDS, 0755);
    if (!vfs_write_all(p, c->m.raw, c->m.rawn)) {
        strlcat(p, ".sig", sizeof p);
        vfs_write_all(p, c->m.sig, c->m.sign);
    }
    return 0;
}

#define CAND 40
static int cand_add(char (*v)[32], int n, const char *s, size_t l)
{
    char id[32];
    if (l >= sizeof id || n >= CAND) return n;
    memcpy(id, s, l);
    id[l] = 0;
    if (!id_fits(id)) return n;
    for (int i = 0; i < n; i++) if (!strcmp(v[i], id)) return n;
    strlcpy(v[n], id, 32);
    return n + 1;
}

/* the ids of the builds the feed has: its list, else those of this computer's history that it still answers for */
static int feed_builds(struct uctx *c, char (*v)[32])
{
    uint8_t *b = 0;
    size_t bn = 0;
    int n = 0;
    if (!upd_get(c, "builds/index.txt", 64 * 1024, &b, &bn) && b) {
        for (size_t i = 0; i < bn; ) {
            size_t e = i, w;
            while (e < bn && b[e] != '\n') e++;
            for (w = i; w < e && b[w] > ' '; ) w++;
            if (w > i && b[i] != '#') n = cand_add(v, n, (const char *)b + i, w - i);
            i = e + 1;
        }
        kmfree(b);
        return n;
    }
    kmfree(b);
    c->why[0] = 0;
    struct sw_hist *h = kcalloc(SWH_KEEP, sizeof *h);
    char (*w)[32] = kcalloc(CAND, 32);
    int m = h && w ? sw_hist_load(h, SWH_KEEP) : 0, k = 0;
    for (int i = 0; i < m; i++) {
        if (h[i].kind == 'f') continue;
        k = cand_add(w, k, h[i].to, strlen(h[i].to));
        k = cand_add(w, k, h[i].from, strlen(h[i].from));
    }
    for (int i = 0; i < k && i < 20; i++) {
        char rel[64];
        ksnprintf(rel, sizeof rel, "builds/%s.json.sha256", w[i]);
        b = 0;
        if (!upd_get(c, rel, 256, &b, &bn)) n = cand_add(v, n, w[i], strlen(w[i]));
        kmfree(b);
        c->why[0] = 0;
    }
    kmfree(h);
    kmfree(w);
    return n;
}

/* the copies of manifests the feed no longer has go */
static void builds_prune(char (*v)[32], int n)
{
    char *names = 0, p[128];
    int cnt = upd_dir_names(C_BUILDS, &names);
    for (char *s = names; s && cnt > 0; cnt--, s += strlen(s) + 1) {
        int keep = 0;
        size_t l = upto(s, ".");
        for (int i = 0; i < n && !keep; i++) keep = strlen(v[i]) == l && !strncmp(v[i], s, l);
        ksnprintf(p, sizeof p, C_BUILDS "/%s", s);
        if (!keep) vfs_unlink(p);
    }
    kmfree(names);
}

int sw_builds(struct sw_build *v, int max)
{
    char (*id)[32] = kcalloc(CAND, 32), (*built)[24] = kcalloc((size_t)max + 1, 24), inst[32], sha[65], kept[32] = "";
    struct sw_hist *h = kcalloc(SWH_KEEP, sizeof *h);
    int n = 0, ni = 0, ver = 0, nh = h ? sw_hist_load(h, SWH_KEEP) : 0, patched = sw_core_patched();
    struct dvupd_info in;
    upd_inst_read(inst, sizeof inst);
    core_known(sha, &ver);
    if (!id || !built || !upd_installed() || sw_jr_open() || !there(P_LIST)) goto out;
    if (sw_kept_build(kept, sizeof kept)) ni = cand_add(id, 0, kept, strlen(kept));
    struct uctx *c = upd_ctx_new(-1);
    char url[160] = "";
    if (c && !sw_info(&in) && in.net_up && !upd_feed_url(c)) {
        char (*f)[32] = kcalloc(CAND, 32);
        int nf = f ? feed_builds(c, f) : 0;
        strlcpy(url, c->url, sizeof url);
        if (nf) builds_prune(f, nf);
        for (int i = 0; i < nf; i++) ni = cand_add(id, ni, f[i], strlen(f[i]));
        kmfree(f);
    }
    upd_ctx_free(c);
    for (int i = 0; i < ni && n < max; i++) {
        struct sw_build b;
        int files = 0, kernel = 0, comp = 0, rc;
        if (!strcmp(id[i], inst) || !(c = upd_ctx_new(-1))) continue;
        memset(&b, 0, sizeof b);
        c->automatic = 1;                                  /* no lines about parts that are skipped */
        c->back = 1;                                       /* the whole plan, not the updater first */
        strlcpy(c->url, url, sizeof c->url);
        strlcpy(c->target, id[i], sizeof c->target);
        strlcpy(c->inst, inst, sizeof c->inst);
        rc = upd_load_key(c);
        if (!rc) rc = build_man(c, id[i]);
        if (!rc) rc = reachable(c);
        if (!rc) rc = pkg_plan_release(c);
        if (rc) {
            klog(KLOG_INFO, "software: build %s is not offered: %s", id[i], c->why[0] ? c->why : kstrerror(rc));
            upd_ctx_free(c);
            continue;
        }
        pkg_plan_sum(c, &b.bytes, &files, &kernel, &comp);
        struct ufile *k = upd_ufind(c->m.f, c->m.n, KERNEL);
        strlcpy(b.id, id[i], sizeof b.id);
        b.number = c->m.number;
        b.point = c->m.point;
        b.kept = !strcmp(id[i], kept) && !b.bytes;
        b.restart = (sha[0] && k ? strcmp(k->sha, sha) != 0 : kernel) || patched || (comp && ver < 186);
        for (int q = 0; q < nh && !b.when; q++) if (h[q].kind != 'f' && !strcmp(h[q].to, b.id)) b.when = h[q].when;
        int at = n;
        while (at > 0 && newer_first(&b, c->m.built, &v[at - 1], built[at - 1])) { v[at] = v[at - 1]; memcpy(built[at], built[at - 1], 24); at--; }
        v[at] = b;
        strlcpy(built[at], c->m.built, 24);
        n++;
        upd_ctx_free(c);
    }
out:
    kmfree(id);
    kmfree(built);
    kmfree(h);
    return n;
}

static void go_task(void *arg)
{
    upd_run_to(arg, -1);
    kmfree(arg);
}

int sw_build_go(const char *id)
{
    char line[48], inst[32];
    upd_inst_read(inst, sizeof inst);
    if (!id || !id_fits(id) || !strcmp(id, inst)) return -EINVAL;
    if (sw_jr_open()) return -EBUSY;
    ksnprintf(line, sizeof line, "to %s", id);
    int rc = sw_daemon_request(line);
    if (rc != -ESRCH) return rc;
    char *a = kstrdup(id);                                 /* no daemon: this process does it */
    return a && task_spawn("update", go_task, a, 64 * 1024) >= 0 ? 0 : -ENOMEM;
}

int sw_builds_print(void)
{
    struct sw_build *v = kcalloc(CAND, sizeof *v);
    char lb[48], z[24], t[24];
    int n = v ? sw_builds(v, CAND) : 0;
    if (!n) p_printf("There is no other build to go to.\n");
    for (int i = 0; i < n; i++) {
        struct clock_tm tm;
        upd_mb(v[i].bytes, z, sizeof z);
        clock_localtime(v[i].when, &tm);
        clock_strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm);
        upd_blabel(lb, sizeof lb, v[i].id, v[i].number, v[i].point);
        lb[0] = 'B';
        p_printf("%-26s %s, %s%s%s\n", lb, v[i].kept ? "on this computer" : z, v[i].restart ? "needs a restart" : "no restart",
                 v[i].when ? ", was here " : "", v[i].when ? t : "");
    }
    if (n) p_printf("devios-update --to ID goes there (the ID is in brackets).\n");
    kmfree(v);
    return 0;
}
