/* rec_pkg.c -- the installed release, for Recovery.  It is
 * built from the updater's own code (pkg.c in here, update.c beside it), so
 * a file is only ever put in place when its SHA-256 is the signed manifest's:
 * the same checks as an update, in a program that needs nothing else. */
#include "../../lib/pkg/pkg.c"
#include "rec.h"
#include "bootextra.h"
#include "own.h"
#include "../software/sw.h"
#include "dvsys.h"

#define KEPT_NEW REC_DIR "/kept-new"

/* dv-software has this file too (user/software/sw_check.c, with REC_IN_SOFTWARE).  Recovery installs no
 * update: what the updater asks its other parts (sw_hold.c, sw_back.c) has nothing to say here */
#ifndef REC_IN_SOFTWARE
void sw_away_set(int away) { (void)away; }
int  sw_away(int64_t *tried) { if (tried) *tried = 0; return 0; }
void sw_hold_init(void) { }
int  sw_restart_tick(int wait, uint64_t offered, uint64_t idle, const char *label) { (void)wait; (void)offered; (void)idle; (void)label; return 0; }
int  sw_restart_in(void) { return 0; }
int64_t sw_pause_get(void) { return 0; }
int  sw_pause_set(int64_t until) { (void)until; return -ENOSYS; }
void sw_progs_daily(void) { }
void sw_rerun_over(void) { }
int  sw_jr_open(void) { return 0; }
int  sw_jr_run(void) { return 0; }
int  sw_jr_begin(struct uctx *c) { (void)c; return -ENOSYS; }
int  sw_jr_step(int step) { (void)step; return -ENOSYS; }
int  sw_jr_room(int on) { (void)on; return 0; }
void sw_jr_end(void) { }
void sw_jr_close(int rc) { (void)rc; }
void sw_jr_fallback(const char *from, const char *to) { (void)from; (void)to; }
int  sw_core_in(const char *path) { (void)path; return -1; }
int  sw_core_version(void) { return 0; }
int  sw_core_patched(void) { return 0; }
int  sw_slot_of(const char *path) { (void)path; return 0; }
int  sw_slot_failed(const char *build) { (void)build; return 1; }
int  sw_kept_build(char *id, size_t cap) { (void)id; (void)cap; return 0; }
int  sw_kept_manifest(struct uctx *c) { (void)c; return 0; }
int  sw_kept_has(struct uctx *c, const struct ufile *f) { (void)c; (void)f; return 0; }
void sw_kept_seed(struct uctx *c) { (void)c; }
int  sw_back_look(struct uctx *c, const char *inst_built) { (void)c; (void)inst_built; return -ENOSYS; }
void sw_back_done(struct uctx *c) { (void)c; }
int  sw_stay_leaves(const struct uman *m) { (void)m; return 0; }
int  sw_went_back(void) { return 0; }
void sw_back_plain(const struct uctx *c, int rc, char *out, size_t cap) { sw_plain(rc, c->why, out, cap); }
int  sw_again_has(const char *name) { (void)name; return 0; }
void sw_again_set(const char *name, int on) { (void)name; (void)on; }
int  sw_builds_print(void) { return 1; }
int  sw_check_print(int repair) { (void)repair; return 1; }
void sw_check_daemon(int repair) { (void)repair; }
int  sw_check_busy(void) { return 0; }
int  sw_apps_now(void) { return 0; }             /* auto-update: Recovery restarts no programs of a desktop */
int  sw_term_cmd_runs(void) { return 0; }        /* term-hold: Recovery has no Terminal windows */
int  sw_restart_auto(void) { return 0; }
void sw_restart_notice(const char *build) { (void)build; }
int  sw_apps_restart(const char *id, const char *from, const char *to) { (void)id; (void)from; (void)to; return 0; }
void sw_apps_run_begin(void) { }
void sw_apps_run_end(void) { }
void sw_apps_tick(void) { }
#endif

static char abi[24];
static const char *abi_id(void)
{
    if (!abi[0]) rec_proc("abi", abi, sizeof abi);
    return abi;
}
static void kept_dir(char *out, size_t cap) { ksnprintf(out, cap, REC_DIR "/kept-%s", abi_id()); }

/* what the kept set holds.  Modules (at its top, where the module loader finds them) and
 * programs that let Recovery, the network and the desktop come up again */
static const char *const kept_mods[] = { "linux", "net", "desktop", "update", "usbcore", "usb-hid", "usb-storage", "e1000", "i219", "aqc113", "rtl81xx",
                                         "r8152", "cdc-ncm", "ath10k", "acpi" };
static const char *const kept_files[] = {
    "/usr/bin/dv-recovery", "/usr/bin/dv-netd", "/usr/bin/dv-wifi", "/usr/bin/dv-session", "/usr/bin/dv-compositor",
    "/usr/bin/dv-shell", "/usr/bin/dv-software", "/usr/bin/dvsh", "/usr/bin/dv-settings", "/usr/share/fonts/devios-ui.dvf",
    "/usr/share/icons/devios-ui.dvi" };

/* the kept copy of an installed path: 1 and its place */
static int kept_place(const char *path, char *out, size_t cap)
{
    char mdir[64];
    size_t l = (size_t)ksnprintf(mdir, sizeof mdir, "/lib/modules/%s/", abi_id());
    if (!strncmp(path, mdir, l)) {
        for (size_t i = 0; i < KARRAY_SIZE(kept_mods); i++) {
            size_t k = strlen(kept_mods[i]);
            if (!strncmp(path + l, kept_mods[i], k) && !strcmp(path + l + k, ".ko")) { strlcpy(out, path + l, cap); return 1; }
        }
        return 0;
    }
    if (!strcmp(path, kept_files[0])) { strlcpy(out, "dv-recovery", cap); return 1; }
    for (size_t i = 1; i < KARRAY_SIZE(kept_files); i++)
        if (!strcmp(path, kept_files[i])) { ksnprintf(out, cap, "files%s", path); return 1; }
    return 0;
}

/* ------------------------------------------------------------ what is installed */
static int word(const char *t, const char *key, char *out, size_t cap)
{
    size_t k = strlen(key);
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

void rec_installed(char *id, size_t cap, int *number)
{
    void *d = 0;
    size_t n = 0;
    char num[16] = "";
    strlcpy(id, "?", cap);
    if (number) *number = 0;
    if (vfs_read_all(P_REL, &d, &n, 4096) || !d) return;
    word(d, "build", id, cap);
    if (word(d, "number", num, sizeof num) && number) *number = (int)kstrtol(num, 0, 10);
    kmfree(d);
}

int rec_installed_point(void)
{
    void *d = 0;
    size_t n = 0;
    char v[16] = "";
    if (vfs_read_all(P_REL, &d, &n, 4096) || !d) return 0;
    int p = word(d, "number", v, sizeof v) && word(d, "point", v, sizeof v) ? (int)kstrtol(v, 0, 10) : 0;
    kmfree(d);
    return p > 0 && p < 1000000 ? p : 0;
}

/* a signed manifest from the disk into c->m: 0, or -errno and c->why */
static int man_signed(struct uctx *c, const char *mp)
{
    void *raw = 0, *sig = 0;
    size_t rn = 0, sn = 0;
    char sp[160];
    ksnprintf(sp, sizeof sp, "%s.sig", mp);
    int rc = vfs_read_all(mp, &raw, &rn, MAN_MAX);
    if (!rc) rc = vfs_read_all(sp, &sig, &sn, 1024);
    if (rc) ksnprintf(c->why, sizeof c->why, "%s cannot be read", mp);
    if (!rc) rc = upd_load_key(c);
    if (!rc && !upd_sig_ok(c, raw, rn, sig, sn)) {
        ksnprintf(c->why, sizeof c->why, "%s does not match its signature", mp);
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

/* 0: DeviOS starts from an NVMe drive here, and the other version is from before it could: update.ko takes no such core, so it is not offered */
static int other_fits(void)
{
    static const char *const what[][2] = { { D_PREV "/core/files/boot/kernel.bin", KNOWS_IM }, { D_PREV "/mod-nvme/files/lib/modules/%s/nvme.ko", KNOWS_KO } };
    char path[200];
    void *d = 0;
    size_t n = 0;
    int fits = 1;
    if (vfs_read_all("/proc/bootslot", &d, &n, 65536) || !d) return 1;
    int nvme = strstr(d, "extra nvme") != 0;
    kmfree(d);
    for (size_t i = 0; nvme && fits && i < KARRAY_SIZE(what); i++) {
        ksnprintf(path, sizeof path, what[i][0], abi_id());
        d = 0;
        if (vfs_read_all(path, &d, &n, 32u << 20) || !d) continue;               /* the same in both versions */
        size_t l = strlen(what[i][1]), k = 0;
        while (k + l <= n && memcmp((char *)d + k, what[i][1], l)) k++;
        fits = k + l <= n;
        kmfree(d);
    }
    return fits;
}

void rec_back_info(struct rec_back *b)
{
    void *d = 0;
    size_t n = 0;
    struct vfs_stat sb;
    memset(b, 0, sizeof *b);
    next_settle();
    if (vfs_read_all(D_REL "/build", &d, &n, 4096) || !d) return;
    b->can = word(d, "to", b->id, sizeof b->id);
    kmfree(d);
    if (b->can && !other_fits()) b->can = 0;
    b->forward = !vfs_stat(D_UNDO, &sb);
    struct uctx *c = upd_ctx_new(-1);
    if (c && b->can && !man_signed(c, D_REL "/installed.json") && !strcmp(c->m.build, b->id)) {
        b->number = c->m.number;
        b->point = c->m.point;
        strlcpy(b->built, c->m.built, sizeof b->built);
    }
    if (c) upd_ctx_free(c);
}

int rec_go_back(rec_prog p, char *why, size_t cap)
{
    struct rec_back b;
    struct dvupd_info in;
    rec_back_info(&b);
    why[0] = 0;
    if (!b.can) { strlcpy(why, "There is no other version on this computer.", cap); return -ENOENT; }
    if (sw_there() && upd_enter()) { strlcpy(why, "An update is running. Try again when it has ended.", cap); return -EBUSY; }
    if (p) p(-1, "Putting the files of the other version back");
    struct uctx *c = upd_ctx_new(-1);
    int rc = -ENOMEM;
    if (c) {
        /* the kernel that runs may be that version's already (the newer one did not start and the
         * kernel slots went back): then it is the files only, and its add-ons are its own again */
        char w[160];
        int own = !sw_info(&in) && !strcmp(in.build_id, b.id);
        if (own) bootslot_disarm(w, sizeof w);
        rb_keep_core = own;
        rc = pkg_rollback_all(c);
        rb_keep_core = 0;
        if (!rc && own) release_core_modules();
        if (rc) strlcpy(why, c->why[0] ? c->why : "The other version could not be put back.", cap);
        vfs_sync();
        upd_ctx_free(c);
    }
    upd_leave();
    klog(rc ? KLOG_ERR : KLOG_NOTICE, "recovery: went %s to %s: %s", b.forward ? "forward" : "back", b.id, rc ? why : "done");
    return rc;
}

/* ------------------------------------------------------------ check */
struct work { struct uctx *c; struct db db; uint8_t *mine; int dbbad[2]; };   /* mine: the package is installed */
static struct work wk;

static void work_free(void)
{
    db_free(&wk.db);
    kmfree(wk.mine);
    if (wk.c) upd_ctx_free(wk.c);
    memset(&wk, 0, sizeof wk);
}

static void pick_url(struct uctx *c) { if (!c->url[0]) upd_feed_url(c); }

/* the installed release's signed manifest: the installed one, the package database's copy, the
 * kept one, or the feed's; it must be this build's */
static int manifest_find(struct uctx *c, const char *build, struct rec_check *r)
{
    char kd[96], km[128], first[200];
    kept_dir(kd, sizeof kd);
    ksnprintf(km, sizeof km, "%s/installed.json", kd);
    const char *const from[] = { P_INST, D_FEED, km };
    first[0] = 0;
    for (int i = 0; i < 3; i++) {
        c->why[0] = 0;
        if (!man_signed(c, from[i])) {
            if (!strcmp(c->m.build, build) || build[0] == '?') { r->list_from = i; return 0; }
            ksnprintf(c->why, sizeof c->why, "%s is build %s's", from[i], c->m.build);
        }
        if (!i) strlcpy(first, c->why, sizeof first);
        upd_man_free(&c->m);
        memset(&c->m, 0, sizeof c->m);
    }
    /* the feed: builds/<id>.json and its signature */
    char rel[80], rs[96];
    uint8_t *raw = 0, *sig = 0;
    size_t rn = 0, sn = 0;
    ksnprintf(rel, sizeof rel, "builds/%s.json", build);
    ksnprintf(rs, sizeof rs, "%s.sig", rel);
    int rc = upd_feed_url(c);
    if (!rc) rc = upd_load_key(c);
    if (!rc) rc = upd_get(c, rel, MAN_MAX, &raw, &rn);
    if (!rc) rc = upd_get(c, rs, 1024, &sig, &sn);
    if (!rc && !upd_sig_ok(c, raw, rn, sig, sn)) rc = -EBADMSG;
    char *z = !rc ? kmalloc(rn + 1) : 0;
    if (z) { memcpy(z, raw, rn); z[rn] = 0; }
    if (!rc) rc = z ? upd_man_parse(&c->m, z, rn, c->why, sizeof c->why) : -ENOMEM;
    if (!rc && strcmp(c->m.build, build)) rc = -EBADMSG;
    kmfree(raw);
    if (rc) {
        kmfree(z);
        kmfree(sig);
        ksnprintf(r->why, sizeof r->why, "The signed list of this version is damaged (%.90s) and the update server's could not be used.", first);
        return rc;
    }
    c->m.raw = z;
    c->m.rawn = rn;
    c->m.sig = sig;
    c->m.sign = sn;
    r->list_from = 3;
    return 0;
}

/* the packages of the release that are installed: their database entry, else (a damaged one)
 * their files in the installed list.  Counts the entries that are damaged */
static void packages_find(struct uctx *c, struct rec_check *r)
{
    char path[160], why[160];
    struct uman l;
    memset(&l, 0, sizeof l);
    int have = !upd_list_load(&l);
    if (!have) r->db++;
    wk.mine = kzalloc((size_t)c->m.npk + 1);
    for (int j = 0; wk.mine && j < c->m.npk; j++) {
        struct vfs_stat sb;
        ksnprintf(path, sizeof path, D_INST "/%s.json", c->m.pk[j].name);
        struct pman *m = pman_read(path, why, sizeof why);
        if (m) { wk.mine[j] = 1; pman_free(m); continue; }
        int there = !vfs_stat(path, &sb);                 /* it is there but cannot be read */
        if (!there && have) {
            char local[128];
            ksnprintf(local, sizeof local, D_MAN "/%s.json", c->m.pk[j].sha);
            m = pman_read(local, why, sizeof why);
            int all = m && m->nf > 0;
            for (int i = 0; m && i < m->nf && all; i++) all = upd_ufind(l.f, l.n, m->f[i].path) != 0;
            pman_free(m);
            there = all;
        }
        if (there) { wk.mine[j] = 2; r->db++; }
    }
    upd_man_free(&l);
}

static void broken_add(struct rec_check *r, const char *path)
{
    if (r->nshown < REC_BROKEN_MAX) strlcpy(r->broken[r->nshown++], path, sizeof r->broken[0]);
    r->nbroken++;
    klog(KLOG_WARN, "recovery: broken or missing: %s", path);
}

static int rec_own_too;           /* own_repair: the owner's own builds count as broken too */
static int (*rec_only)(const char *path);   /* sw_check.c's; a repair after a check looks only at what that one found */
#include "rec_older.c"
int rec_check_run(struct rec_check *r, rec_prog p)
{
    char h[65], t[120], why[160];
    uint64_t sz, bytes = 0, done = 0;
    memset(r, 0, sizeof *r);
    work_free();
    rec_installed(r->build, sizeof r->build, &r->number);
    struct uctx *c = wk.c = upd_ctx_new(-1);
    if (!c) return -ENOMEM;
    if (p) p(-1, "Reading the signed list of this version");
    int rc = manifest_find(c, r->build, r);
    if (rc) { klog(KLOG_ERR, "recovery: check: %s", r->why); return rc; }
    if (r->list_from) r->db++;
    if (r->build[0] == '?') { strlcpy(r->build, c->m.build, sizeof r->build); broken_add(r, P_REL); }
    packages_find(c, r);
    /* whose file is it: the entry's package, else looked up in the manifests kept on the disk */
    int *own = kcalloc((size_t)c->m.n + 1, sizeof *own);
    if (!own || !wk.mine) { kmfree(own); return -ENOMEM; }
    for (int i = 0; i < c->m.n; i++) own[i] = -1;
    for (int j = 0; j < c->m.npk; j++) {
        struct pman *m = man_get(c, c->m.pk[j].sha, why, sizeof why);
        for (int i = 0; m && i < m->nf; i++) {
            struct ufile *f = upd_ufind(c->m.f, c->m.n, m->f[i].path);
            if (f && (own[f - c->m.f] < 0 || !wk.mine[own[f - c->m.f]])) own[f - c->m.f] = j;
        }
        if (!m && wk.mine[j]) klog(KLOG_WARN, "recovery: check: package %s: %s", c->m.pk[j].name, why);
        pman_free(m);
    }
    older_find(c, own);                      /* a package that was put back is no damage */
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        f->pkg = (int16_t)own[i];
        f->chg = 0;
        if (upd_is_home(f->path) || !strcmp(f->path, P_REL) || (own[i] >= 0 && !wk.mine[own[i]]) || (rec_only && !rec_only(f->path))) f->gone = 1;   /* not looked at */
        else bytes += f->size;
    }
    kmfree(own);
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (f->gone) { f->gone = 0; continue; }
        struct vfs_stat sb;
        r->files++;
        ksnprintf(t, sizeof t, "Checking %.90s", f->path);
        if (p && !(i & 7)) p(bytes ? (int)(done * 100 / bytes) : 0, t);
        done += f->size;
        int e = upd_hash_file(f->path, h, &sz);
        if (!e && sz == f->size && !strcmp(h, f->sha)) continue;
        if (!e && upd_is_conf(f->path) && sz) { r->settings++; continue; }    /* the owner's */
        if (!e && !rec_own_too && own_is(f->path, h)) {                       /* changed with DeviBuilder: no damage */
            r->own++;
            klog(KLOG_NOTICE, "recovery: changed by the owner: %s", f->path);
            continue;
        }
        if (f->pkg < 0 && e == -ENOENT && vfs_lstat(f->path, &sb)) {           /* no package's, and not there: only if it was put here */
            struct uman l;
            memset(&l, 0, sizeof l);
            int listed = !upd_list_load(&l) && upd_ufind(l.f, l.n, f->path);
            upd_man_free(&l);
            if (!listed) continue;
        }
        f->chg = F_CHG;
        broken_add(r, f->path);
    }
    klog(KLOG_NOTICE, "recovery: checked %d files of build %s: %d broken, %d of the package list, %d settings of the owner", r->files,
         r->build, r->nbroken, r->db, r->settings);
    return 0;
}

/* ------------------------------------------------------------ repair */
/* a good copy of f that is on this computer goes into the download cache (hashed on the way) */
static int local_copy(struct ufile *f)
{
    char kd[96], rel[200], from[420], cp[128], h[65];
    uint64_t sz;
    upd_cache_path(cp, sizeof cp, f->sha, 0);
    if (upd_mkparent(cp)) return -EIO;
    for (int i = 0; i < 3; i++) {
        if (i == 2) ksnprintf(from, sizeof from, OWN_ORIG "/%s", f->sha);     /* what an own build of the owner's replaced */
        else if (!i) {
            if (!kept_place(f->path, rel, sizeof rel)) continue;
            kept_dir(kd, sizeof kd);
            ksnprintf(from, sizeof from, "%s/%s", kd, rel);
        } else if (f->pkg >= 0) ksnprintf(from, sizeof from, D_PREV "/%s/files%s", wk.c->m.pk[f->pkg].name, f->path);
        else continue;
        if (upd_hash_file(from, h, &sz) || sz != f->size || strcmp(h, f->sha)) continue;
        if (!upd_copy_hashed(from, cp, h, &sz) && sz == f->size && !strcmp(h, f->sha)) return 0;
        vfs_unlink(cp);
    }
    return -ENOENT;
}

/* one file from the cache into place; the broken one is kept in replaced/ */
static int put_good(struct uctx *c, struct ufile *f)
{
    char cp[128], h[65], *tmp = kmalloc(VFS_PATH_MAX), *old = kmalloc(VFS_PATH_MAX);
    uint64_t sz;
    const char *sl = strrchr(f->path, '/'), *x = f->path;
    int rc = tmp && old ? upd_mkparent(f->path) : -ENOMEM;
    if (!rc) {
        upd_cache_path(cp, sizeof cp, f->sha, 0);
        ksnprintf(tmp, VFS_PATH_MAX, "%.*s/.%s.rec", (int)(sl - f->path), f->path, sl + 1);
        rc = upd_copy_hashed(cp, tmp, h, &sz);
        if (!rc && (sz != f->size || strcmp(h, f->sha))) rc = -EBADMSG;         /* never anything else than the signed file */
    }
    if (!rc) {
        uint32_t mode = !strncmp(x, "/bin/", 5) || !strncmp(x, "/sbin/", 6) || !strncmp(x, "/usr/bin/", 9) ? 0755 : 0644;
        if (mode != 0755 && pkg_is_program(tmp)) mode = 0755;
        struct vfs_stat sb;
        int there = !vfs_lstat(f->path, &sb);
        if (mode != 0755 && there && S_ISREG(sb.mode) && (sb.mode & 0777) && !(sb.mode & 077)) mode = 0600;       /* a private file stays private */
        vfs_chmod(tmp, mode);
        ksnprintf(old, VFS_PATH_MAX, REC_DIR "/replaced%s", f->path);
        if (there && !upd_mkparent(old)) vfs_rename(f->path, old);
        rc = vfs_rename(tmp, f->path);
    }
    if (rc && tmp) vfs_unlink(tmp);
    if (rc) ksnprintf(c->why, sizeof c->why, "cannot write %.100s (%s)", f->path, kstrerror(rc));
    klog(rc ? KLOG_ERR : KLOG_NOTICE, "recovery: repair %s: %s", f->path, rc ? kstrerror(rc) : "good again");
    kmfree(tmp);
    kmfree(old);
    return rc;
}

/* the package list: the signed manifest, the entries of the installed packages, the file list */
static int db_repair(struct uctx *c, struct rec_check *r)
{
    char path[160], why[160];
    int rc = 0;
    if (r->list_from) {
        rc = vfs_write_all(P_INST, c->m.raw, c->m.rawn);
        if (!rc) rc = vfs_write_all(P_INSIG, c->m.sig, c->m.sign);
    }
    if (!rc && c->m.npk) {
        struct uctx *t = upd_ctx_new(-1);
        if (t && man_signed(t, D_FEED)) {
            rc = vfs_mkdir_p(D_ROOT, 0755);
            if (!rc) rc = vfs_write_all(D_FEED, c->m.raw, c->m.rawn);
            if (!rc) rc = vfs_write_all(D_FEEDSIG, c->m.sig, c->m.sign);
        }
        if (t) upd_ctx_free(t);
    }
    if (!rc) rc = vfs_mkdir_p(D_INST, 0755);
    for (int j = 0; j < c->m.npk && !rc; j++) {
        if (wk.mine[j] != 2) continue;
        struct pman *m = man_get(c, c->m.pk[j].sha, why, sizeof why);
        ksnprintf(path, sizeof path, D_INST "/%s.json", c->m.pk[j].name);
        if (!m) { rc = -EIO; ksnprintf(c->why, sizeof c->why, "package %s: %.120s", c->m.pk[j].name, why); break; }
        rc = vfs_write_all(path, m->raw, m->rawn);
        klog(KLOG_NOTICE, "recovery: the package list has %s again", c->m.pk[j].name);
        pman_free(m);
    }
    struct uman l;
    memset(&l, 0, sizeof l);
    if (!rc && upd_list_load(&l)) {                        /* the file list: what the installed packages have */
        size_t cap = 1, o = 0;
        for (int i = 0; i < c->m.n; i++) cap += strlen(c->m.f[i].path) + 100;
        char *b = kmalloc(cap);
        struct vfs_stat sb;
        for (int i = 0; b && i < c->m.n; i++) {
            struct ufile *f = &c->m.f[i];
            if (f->pkg >= 0 ? !wk.mine[f->pkg] : vfs_stat(f->path, &sb) != 0) continue;
            o += (size_t)ksnprintf(b + o, cap - o, "%s %llu %s\n", f->path, (unsigned long long)f->size, f->sha);
        }
        rc = b ? vfs_write_all(P_LIST, b, o) : -ENOMEM;
        kmfree(b);
        klog(KLOG_NOTICE, "recovery: the installed file list is written again");
    }
    upd_man_free(&l);
    upd_trust_reset();
    return rc;
}

/* is this file in the download cache, whole? (put_good looks at its hash) */
static int cached(const struct ufile *f)
{
    char cp[128];
    struct vfs_stat sb;
    upd_cache_path(cp, sizeof cp, f->sha, 0);
    return !vfs_stat(cp, &sb) && sb.size == f->size;
}

/* a file that the server does not have must not keep the others away: what is not here yet is asked for
 * one by one.  Nobody answers, or a cancel: enough.  The first trouble stays the reason; far: how many are missing */
static int fetch_rest(struct uctx *c, int rc, int *far)
{
    char why[sizeof c->why];
    uint8_t *want = kzalloc((size_t)c->m.n + 1);
    if (!want) return rc;
    strlcpy(why, c->why, sizeof why);
    for (int i = 0; i < c->m.n; i++) { want[i] = c->m.f[i].chg; c->m.f[i].chg = 0; }
    for (int i = 0, e = rc; i < c->m.n && !c->away && e != -ECANCELED && e != -ENOSPC; i++) {
        if (!want[i] || cached(&c->m.f[i])) continue;
        c->m.f[i].chg = want[i];
        e = upd_do_fetch(c);
        c->m.f[i].chg = 0;
    }
    *far = 0;
    for (int i = 0; i < c->m.n; i++) {
        c->m.f[i].chg = want[i];
        if (want[i] && !cached(&c->m.f[i])) ++*far;
    }
    kmfree(want);
    strlcpy(c->why, *far ? why : "", sizeof c->why);
    return *far ? rc : 0;
}

int rec_repair_run(struct rec_check *r, rec_prog p, int *fixed)
{
    struct uctx *c = wk.c;
    int rc = 0, far = 0, bad = 0;
    *fixed = 0;
    r->why[0] = 0;
    if (!c || !wk.mine) return -EINVAL;
    /* with no update.ko (its file may be what is broken) there is no lock to take, and no update */
    if (sw_there() && upd_enter()) { strlcpy(r->why, "An update is running. Try again when it has ended.", sizeof r->why); return -EBUSY; }
    if (p) p(-1, "Looking for good copies on this computer");
    uint8_t *near = kzalloc((size_t)c->m.n + 1);
    for (int i = 0; near && i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (!f->chg) continue;
        if (!local_copy(f)) { near[i] = 1; f->chg = 0; }
        else far++;
    }
    if (far) {
        char t[96];
        ksnprintf(t, sizeof t, "Getting %d file%s from the update server", far, far == 1 ? "" : "s");
        if (p) p(-1, t);
        pick_url(c);
        upd_sp()->nfiles = far;
        rc = c->url[0] ? upd_do_fetch(c) : -ENETUNREACH;
        if (rc && c->url[0] && far > 1) rc = fetch_rest(c, rc, &far);
        if (rc) ksnprintf(r->why, sizeof r->why, "%d file%s could not be fetched: %.120s", far, far == 1 ? "" : "s",
                          c->why[0] ? c->why : "there is no network");
    }
    if (p) p(-1, "Putting the good files in place");
    for (int i = 0; near && i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i];
        if (!near[i] && (!f->chg || (rc && !cached(f)))) continue;
        if (put_good(c, f)) { bad++; strlcpy(r->why, c->why, sizeof r->why); }
        else (*fixed)++;
        f->chg = 0;
    }
    kmfree(near);
    if (r->db) {
        int e = db_repair(c, r);
        if (e && !rc) { rc = e; ksnprintf(r->why, sizeof r->why, "The package list could not be repaired: %.120s", c->why); }
    }
    vfs_sync();
    upd_rm_tree(P_CACHE);
    upd_leave();
    klog(rc || bad ? KLOG_WARN : KLOG_NOTICE, "recovery: repaired %d of %d files%s%s", *fixed, r->nbroken, r->why[0] ? ": " : "", r->why);
    return rc ? rc : bad ? -EIO : 0;
}

/* ------------------------------------------------------------ what own.c asks this program */
/* DeviOS's files by the signed list, the owner's own ones too: when the record of them is damaged or an original is gone */
int own_repair(own_prog p, char *why, size_t cap)
{
    struct rec_check *r = kzalloc(sizeof *r);
    int fixed = 0, rc = -ENOMEM;
    if (r) {
        rec_own_too = 1;
        rc = rec_check_run(r, p);
        if (!rc && (r->nbroken || r->db)) rc = rec_repair_run(r, p, &fixed);
        rec_own_too = 0;
        if (rc) strlcpy(why, r->why[0] ? r->why : kstrerror(rc), cap);
    }
    kmfree(r);
    return rc;
}

int own_listed_sha(const char *path, char sha[65])
{
    static struct uctx *c;
    static int bad;
    if (!c && !bad) { c = upd_ctx_new(-1); bad = !c || man_signed(c, P_INST); }
    if (bad) return -1;
    struct ufile *f = upd_ufind(c->m.f, c->m.n, path);
    if (f) strlcpy(sha, f->sha, 65);
    return f != 0;
}

int rec_own(char *out, size_t cap)
{
    struct own *o = kzalloc(sizeof *o);
    char why[160], id[24];
    int rc = o ? own_read(o, why, sizeof why) : -ENOMEM, is = rc == -EPROTO || own_core(id, sizeof id);
    size_t k = 0;
    if (cap) out[0] = 0;
    for (int i = 0; !rc && i < o->nset; i++) {
        struct own_set *s = &o->set[i];
        if (s->id != o->now && s->id != o->trial) continue;
        is = 1;
        for (int j = 0; j < s->nwith; j++) {
            struct own_change *c = own_change_of(o, s->with[j]);
            char line[100];
            ksnprintf(line, sizeof line, "    %s\n", c ? c->name : "?");
            if (!strstr(out, line) && k + strlen(line) < cap) k += strlcpy(out + k, line, cap - k);
        }
    }
    if (rc == -EPROTO) strlcpy(out, "    (the list of them is damaged)\n", cap);
    kmfree(o);
    return is;
}

/* ------------------------------------------------------------ the kept set */
/* the updater has checked in with the add-on update.ko (/proc/bootslot): only then can this release take the next one */
static int updater_in(void)
{
    void *d = 0;
    size_t n = 0;
    int on = !vfs_read_all("/proc/bootslot", &d, &n, 4096) && d && !strncmp(d, "updater 1", 9);
    kmfree(d);
    return on;
}

/* an add-on that this computer does not have: the driver of another network card, which its owner never chose (i219 on the test
 * laptop) */
static int not_here(const char *path)
{
    struct vfs_stat st;
    return !strncmp(path, "/lib/modules/", 13) && vfs_stat(path, &st) == -ENOENT;
}

int rec_keep(int wait)
{
    char v[24] = "", kd[96], km[128], to[320], rel[200], path[128], h[65];
    /* a good start: the kernel says when the desktop has worked for 10 s; and the updater works */
    for (int i = 0; ; i++) {
        rec_proc("works", v, sizeof v);
        if (v[0] == '1' && (!upd_installed() || updater_in())) break;
        if (!wait || i >= 120) {
            klog(KLOG_NOTICE, "recovery: keep: %s in this start: the set stays as it is",
                 v[0] == '1' ? "the updater has not checked in" : "the desktop has not worked");
            return -EAGAIN;
        }
        dv_sleep_ms(1000);
    }
    if (!upd_installed() || !abi_id()[0]) return -ENODEV;
    km[0] = ' ';
    rec_proc("held", km + 1, sizeof km - 2);                   /* installed ones that are no good (module.c) */
    strlcat(km, " ", sizeof km);
    for (size_t i = 0; i < KARRAY_SIZE(kept_mods); i++) {
        ksnprintf(rel, sizeof rel, " %s ", kept_mods[i]);
        if (!strstr(km, rel)) continue;
        klog(KLOG_NOTICE, "recovery: keep: the installed %s failed in this start: the set stays as it is", kept_mods[i]);
        return 0;
    }
    kept_dir(kd, sizeof kd);
    ksnprintf(km, sizeof km, "%s/list", kd);
    struct uctx *c = upd_ctx_new(-1);
    if (!c) return -ENOMEM;
    int signd = !man_signed(c, P_INST), rc = 0;
    if (!signd) {              /* no update yet: the updater has the signed list of this build from the feed (adopt_write); */
        char id[24] = "";      /* without one the copies are no good after an update */
        upd_man_free(&c->m);
        rec_installed(id, sizeof id, 0);
        signd = !man_signed(c, D_FEED) && !strcmp(id, c->m.build);
        if (!signd) { upd_man_free(&c->m); rc = upd_list_load(&c->m); }
    }
    if (rc) { klog(KLOG_WARN, "recovery: keep: no list of the installed files"); upd_ctx_free(c); return rc; }
    /* the set is current when its list says these same files */
    char *lst = kzalloc(8192);
    void *have = 0;
    size_t hn = 0, o = 0;
    char mods[KARRAY_SIZE(kept_mods)][96];
    const char *all[KARRAY_SIZE(kept_mods) + KARRAY_SIZE(kept_files)];
    int n = 0;
    for (size_t i = 0; i < KARRAY_SIZE(kept_mods); i++) {
        ksnprintf(mods[i], sizeof mods[0], "/lib/modules/%s/%s.ko", abi_id(), kept_mods[i]);
        all[n++] = mods[i];
    }
    for (size_t i = 0; i < KARRAY_SIZE(kept_files); i++) all[n++] = kept_files[i];
    if (!upd_ufind(c->m.f, c->m.n, all[0])) {                  /* a new core's try failed and its release is still here */
        klog(KLOG_NOTICE, "recovery: keep: the installed release is not this core's: the set stays as it is");
        kmfree(lst);
        upd_ctx_free(c);
        return 0;
    }
    if (lst) o = (size_t)ksnprintf(lst, 8192, "build=%s\n", signd ? c->m.build : "-");
    for (int i = 0; i < n && lst; i++) {
        struct ufile *f = not_here(all[i]) ? 0 : upd_ufind(c->m.f, c->m.n, all[i]);
        if (f) o += (size_t)ksnprintf(lst + o, 8192 - o, "%s %s\n", f->sha, f->path);
    }
    int same = lst && !vfs_read_all(km, &have, &hn, 8192) && hn == o && !memcmp(have, lst, o);
    kmfree(have);
    for (int i = 0; i < n && same; i++) {                      /* and every copy is there and whole: a lost one comes back */
        struct ufile *f = upd_ufind(c->m.f, c->m.n, all[i]);
        struct vfs_stat sb;
        if (!f || not_here(f->path) || !kept_place(f->path, rel, sizeof rel)) continue;
        ksnprintf(to, sizeof to, "%s/%s", kd, rel);
        if (vfs_stat(to, &sb) || sb.size != f->size) same = 0;
    }
    if (same || !lst) { kmfree(lst); upd_ctx_free(c); return lst ? 0 : -ENOMEM; }
    upd_rm_tree(KEPT_NEW);
    rc = vfs_mkdir_p(KEPT_NEW, 0755);
    int cnt = 0;
    for (int i = 0; i < n && !rc; i++) {
        struct ufile *f = upd_ufind(c->m.f, c->m.n, all[i]);
        uint64_t sz = 0;
        if (!f || not_here(f->path) || !kept_place(f->path, rel, sizeof rel)) continue;
        ksnprintf(to, sizeof to, KEPT_NEW "/%s", rel);
        rc = upd_mkparent(to);
        if (!rc) rc = upd_copy_hashed(f->path, to, h, &sz);
        if (!rc && strcmp(h, f->sha)) {                         /* the owner's own one lies there: DeviOS's, never that one */
            ksnprintf(path, sizeof path, OWN_ORIG "/%s", f->sha);
            struct vfs_stat ob;
            if (!vfs_stat(path, &ob)) rc = upd_copy_hashed(path, to, h, &sz);
        }
        if (!rc && (sz != f->size || strcmp(h, f->sha))) {      /* not the release's: no set from this start */
            klog(KLOG_WARN, "recovery: keep: %s is not the installed release's", f->path);
            rc = -EBADMSG;
        }
        if (!rc && strncmp(f->path, "/lib/", 5)) vfs_chmod(to, 0755);
        cnt++;
    }
    if (!rc && signd) {
        rc = vfs_write_all(KEPT_NEW "/installed.json", c->m.raw, c->m.rawn);
        if (!rc) rc = vfs_write_all(KEPT_NEW "/installed.json.sig", c->m.sig, c->m.sign);
    }
    if (!rc) rc = vfs_write_all(KEPT_NEW "/list", lst, o);
    vfs_sync();
    if (!rc) {
        struct vfs_stat sb;
        ksnprintf(path, sizeof path, REC_DIR "/kept-old");
        upd_rm_tree(path);
        if (!vfs_stat(kd, &sb)) vfs_rename(kd, path);
        rc = vfs_rename(KEPT_NEW, kd);
        if (rc) vfs_rename(path, kd);
        upd_rm_tree(path);
    }
    if (rc) upd_rm_tree(KEPT_NEW);
    /* sets for a module interface no kernel here has any more */
    char *names = 0;
    int k = upd_dir_names(REC_DIR, &names);
    char *s = names;
    for (int i = 0; i < k; i++, s += strlen(s) + 1) {
        struct vfs_stat sb;
        if (strncmp(s, "kept-", 5) || !strcmp(s + 5, abi_id())) continue;
        ksnprintf(path, sizeof path, "/lib/modules/%.40s", s + 5);
        if (!vfs_stat(path, &sb)) continue;
        ksnprintf(to, sizeof to, REC_DIR "/%.60s", s);
        upd_rm_tree(to);
    }
    kmfree(names);
    vfs_sync();
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "recovery: the kept set %s (%d files of build %s)", rc ? kstrerror(rc) : "is renewed", cnt,
         signd ? c->m.build : "as installed");
    kmfree(lst);
    upd_ctx_free(c);
    return rc;
}
