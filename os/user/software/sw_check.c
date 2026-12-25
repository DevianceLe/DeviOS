/* sw_check.c -- "Check DeviOS's files": the installed files against the signed list of their build, and
 * Repair, which gets only what is broken.
 *
 * The work is Recovery's own (user/recovery/rec_pkg.c: rec_check_run, rec_repair_run), so there is one piece of code
 * that says what is damaged and one that puts a file in place, and it puts only what the signed list names.  That file
 * has pkg.c in it, so dv-software gets pkg.c from here too.  What is added here:
 *   in the background   a process of its own (`dv-software --files 0|1`, started by the daemon): it rests twice as long
 *                       as it works (upd_gentle), and neither the window nor a new updater ends it
 *   what is no damage   files below /etc that the owner may have changed, files that were never put on this computer
 *                       (a part that the install left out), and what an update changed while the check ran
 *   after a repair      a part whose file was broken starts again, as after an update
 * check.txt has how far it is and how the last one ended; anyone may read it (sw_check_get). */
#define REC_IN_SOFTWARE 1
#include "../recovery/rec_pkg.c"
#include "sw_upd.h"

#define F_CHECK  D_ROOT "/check.txt"
#define SELF_BIN "/usr/bin/dv-software"

int rec_proc(const char *key, char *out, size_t cap)          /* a word of /proc/recovery ("abi HEX") */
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

/* ================================================================ check.txt */
static struct sw_check ck;
static int ck_pid, ck_top = 100;             /* ck_top: how far the bar goes in this part of the work */
static uint64_t ck_said;

static void ck_write(void)
{
    char b[640];
    ksnprintf(b, sizeof b, "running=%d\npid=%d\nasked=%llu\npct=%d\nfiles=%d\nbroken=%d\nmended=%d\nwhen=%lld\nok=%d\ntext=%s\n",
              ck.running, ck_pid, (unsigned long long)clock_ms(), ck.pct, ck.files, ck.broken, ck.mended, (long long)ck.when,
              ck.ok, ck.text);
    if (!vfs_write_all(F_CHECK ".new", b, strlen(b))) vfs_rename(F_CHECK ".new", F_CHECK);
    ck_said = clock_ms();
}

/* is it dv-software still?  (after a restart the number may be another program's) */
static int alive(int pid)
{
    char p[48];
    void *d = 0;
    size_t n = 0;
    ksnprintf(p, sizeof p, "/proc/%d/stat", pid);
    if (pid <= 0 || vfs_read_all(p, &d, &n, 1024) || !d) return 0;
    char *z = strrchr(d, ')');
    int r = strstr(d, "(dv-software)") != 0 && !(z && z[1] && z[2] == 'Z');
    kmfree(d);
    return r;
}

void sw_check_get(struct sw_check *c)
{
    void *d = 0;
    size_t n = 0;
    char v[24];
    memset(c, 0, sizeof *c);
    if (vfs_read_all(F_CHECK, &d, &n, 4096) || !d) return;
    const char *t = d;
    #define NUM(k) (word(t, k, v, sizeof v) ? kstrtoll(v, 0, 10) : 0)
    c->running = (int)NUM("running");
    c->pct = (int)NUM("pct");
    c->files = (int)NUM("files");
    c->broken = (int)NUM("broken");
    c->mended = (int)NUM("mended");
    c->when = NUM("when");
    c->ok = (int)NUM("ok");
    word(t, "text", c->text, sizeof c->text);
    if (c->running) {
        int pid = (int)NUM("pid");
        uint64_t asked = (uint64_t)NUM("asked"), now = clock_ms();
        if (pid > 0 ? !alive(pid) : now < asked || now - asked > 15000) {        /* it ended in the middle, or never began */
            c->running = c->ok = 0;
            strlcpy(c->text, "The check was interrupted. Start it again.", sizeof c->text);
        }
    }
    #undef NUM
    kmfree(d);
}

static void ck_prog(int pct, const char *text)
{
    (void)text;                              /* it has the file's name; the window says how far it is */
    if (pct < 0) return;
    pct = pct * ck_top / 100;
    if (pct <= ck.pct || clock_ms() - ck_said < 1000) return;
    ck.pct = pct;
    ck_write();
}

/* ================================================================ the work */
static int good(const struct ufile *f)
{
    char h[65];
    uint64_t sz;
    return !upd_hash_file(f->path, h, &sz) && sz == f->size && !strcmp(h, f->sha);
}

/* what rec_check_run found, less what is no damage.  The caller has the lock: no update changes anything now */
static void settle(struct rec_check *r)
{
    struct uctx *c = wk.c, *ft = upd_ctx_new(-1);
    struct uman l;
    memset(&l, 0, sizeof l);
    int have = !upd_list_load(&l), first = ft && !man_signed(ft, D_FIRST);
    for (int i = 0; i < c->m.n; i++) {
        struct ufile *f = &c->m.f[i], *o;
        struct vfs_stat sb;
        if (!f->chg) continue;
        /* the updater went first, and the rest of that update is still to come: these are its signed files */
        if (first && (o = upd_ufind(ft->m.f, ft->m.n, f->path)) && good(o)) { f->chg = 0; r->nbroken--; continue; }
        int there = !vfs_lstat(f->path, &sb), no = 0;
        if (!there && have && !upd_ufind(l.f, l.n, f->path)) { no = 1; r->files--; }          /* it never was here */
        else if (there && sb.size && !strncmp(f->path, "/etc/", 5)) { no = 1; r->settings++; }     /* the owner's */
        else if (there && good(f)) no = 1;                                    /* an update wrote it while the check looked */
        if (!no) continue;
        f->chg = 0;
        r->nbroken--;
    }
    if (!pkg_known()) r->db = 0;             /* a new system: its list of parts comes with the first look at the server */
    upd_man_free(&l);
    if (ft) upd_ctx_free(ft);
}

/* what the last check found: a repair within an hour of it, of the same build, looks only at these files and not at all of them
 * once more.  The list says where to look, never what a file should be: that is the signed list's */
#define F_FOUND  D_ROOT "/check-found.txt"
static char *found_l;
static int found_has(const char *path)
{
    size_t n = strlen(path);
    for (const char *p = found_l; (p = strstr(p, path)) != 0; p += n) if (p > found_l && p[-1] == '\n' && p[n] == '\n') return 1;
    return 0;
}
static void found_save(const struct uctx *c, const char *build, int files)
{
    size_t cap = 160, o;
    for (int i = 0; i < c->m.n; i++) if (c->m.f[i].chg) cap += strlen(c->m.f[i].path) + 1;
    char *b = kmalloc(cap);
    if (!b) return;
    o = (size_t)ksnprintf(b, cap, "build=%s\nwhen=%lld\nfiles=%d\nthese:\n", build, (long long)clock_time(), files);
    for (int i = 0; i < c->m.n; i++) if (c->m.f[i].chg) o += (size_t)ksnprintf(b + o, cap - o, "%s\n", c->m.f[i].path);
    vfs_write_all(F_FOUND, b, o);
    kmfree(b);
}
static int found_load(const char *build)                      /* how many files that check looked at; 0: look at all of them */
{
    void *d = 0;
    size_t n = 0;
    char v[40];
    if (vfs_read_all(F_FOUND, &d, &n, 1 << 20) || !d) return 0;
    int64_t t = clock_time(), w = word(d, "when", v, sizeof v) ? kstrtoll(v, 0, 10) : 0;
    int files = word(d, "files", v, sizeof v) ? (int)kstrtol(v, 0, 10) : 0;
    if (w > t || t - w > 3600 || !word(d, "build", v, sizeof v) || strcmp(v, build)) files = 0;
    if (files > 0) found_l = d;
    else kmfree(d);
    return files;
}

/* the parts with a mended file: what an update does after it wrote them.  hit: by package */
static void start_again(struct uctx *c, const uint8_t *hit)
{
    char why[160];
    nmodq = nwq = 0;
    core_run = sw_core_version();
    for (int j = 0; j < c->m.npk; j++) {
        struct pman *m = hit[j] ? man_get(c, c->m.pk[j].sha, why, sizeof why) : 0;
        if (!m) continue;
        if (m->kc == KC_MODULE) kind_module(0, m, m->version);
        else if (m->kc == KC_APP) kind_app(m, m->version);
        else if (m->kc == KC_PROGRAM) kind_program(m, m->version);
        pman_free(m);
    }
    mods_reload();
    if (nwq) {                               /* something of it waits for the restart: with what waited before */
        struct sw_wait *w = kcalloc(16, sizeof *w);
        char b[40] = "";
        int n = w ? sw_wait_load(b, sizeof b, w, 16) : 0;
        for (int i = 0; w && i < nwq && n < 16; i++) w[n++] = wq[i];
        if (w) sw_wait_write(c->m.build, w, n);
        kmfree(w);
        if (upd_sp()->restart && !upd_sp()->restart_build[0]) strlcpy(upd_sp()->restart_build, c->m.build, sizeof upd_sp()->restart_build);
        nwq = 0;
    }
}

static const char *files_n(int n, char *b, size_t cap)
{
    if (n < 1000) ksnprintf(b, cap, "%d file%s", n, n == 1 ? "" : "s");
    else ksnprintf(b, cap, "%d,%03d files", n / 1000, n % 1000);
    return b;
}

/* one check, and the repair when it is asked for.  out: the terminal, or -1.  0: everything is as it should be */
static int check_run(int repair, int out)
{
    struct rec_check *r = kzalloc(sizeof *r);
    struct sw_check was;
    char a[32], b[32], id0[32] = "", id1[32] = "", pl[240], hd[100], tx[160];
    uint8_t *hit = 0, *hurt = 0;             /* by package; by file */
    int rc = -ENOMEM, left = 0, fixed = 0, found = 0, lk = 0, few;
    sw_check_get(&was);
    if (was.running && was.pct > 0) {
        kmfree(r);
        if (out >= 0) p_dprintf(2, "devios-update: the files are being checked already\n");
        return -EBUSY;
    }
    memset(&ck, 0, sizeof ck);
    ck.running = 1;
    ck_pid = dv_getpid();
    ck_top = repair ? 90 : 100;
    upd_inst_read(id0, sizeof id0);
    few = repair ? found_load(id0) : 0;
    if (few) ck.broken = was.broken > 0 ? was.broken : 1;    /* the window says at once that it repairs */
    ck_write();
    for (int t = 0; r && t < 3; t++) {       /* an update came in between: once more, with its list */
        upd_inst_read(id0, sizeof id0);
        rec_only = few ? found_has : 0;
        rc = rec_check_run(r, ck_prog);
        rec_only = 0;
        if (few) r->files = few;
        few = 0;
        upd_inst_read(id1, sizeof id1);
        if (!strcmp(id0, id1)) break;
        ck.pct = 0;
    }
    for (int t = 0; !rc && t < 60 && (lk = upd_enter()); t++) task_sleep_ms(1000);
    if (!rc && lk) rc = -EBUSY;
    if (!rc) {
        upd_inst_read(id1, sizeof id1);
        if (strcmp(id1, r->build) || sw_jr_open()) rc = -EBUSY;         /* or one is still to be finished */
        else settle(r);
        upd_leave();
    }
    if (!rc) {
        struct uctx *c = wk.c;
        found = r->nbroken + r->db;
        hit = kzalloc((size_t)c->m.npk + 1);
        hurt = kzalloc((size_t)c->m.n + 1);
        for (int i = 0; i < c->m.n; i++) {
            struct ufile *f = &c->m.f[i];
            if (!f->chg) continue;
            if (hurt) hurt[i] = 1;           /* rec_repair_run clears chg */
            if (hit && f->pkg >= 0) hit[f->pkg] = 1;
            if (out >= 0) p_dprintf(out, "  damaged or missing: %s\n", f->path);
        }
        left = found;
        if (found) found_save(c, r->build, r->files);
        if (found && repair) {
            static struct upd_status st0;
            struct upd_status *st = upd_sp();
            upd_pull();
            st0 = *st;
            sw_cancel_clear();
            for (int t = 0; (rc = rec_repair_run(r, 0, &fixed)) == -EBUSY && t < 30; t++) task_sleep_ms(1000);     /* a look at the server runs */
            left = hurt ? 0 : found;         /* looked at again: what is not good now was not mended, whatever was said */
            for (int i = 0; hurt && i < c->m.n; i++) {
                if (!hurt[i] || good(&c->m.f[i])) continue;
                left++;
                if (hit && c->m.f[i].pkg >= 0) hit[c->m.f[i].pkg] = 0;         /* it does not start again with a broken file */
            }
            if (rc && r->db) left += r->db;
            if (!left) rc = 0;
            st->nfiles = st0.nfiles;
            st->bytes = st0.bytes;
            strlcpy(st->error, st0.error, sizeof st->error);
            if (hurt && hit) start_again(c, hit);
            upd_stage(st->restart && st0.state == UPD_UPTODATE ? UPD_RESTART : st0.state, st0.pct, st0.stage);
        }
    }
    /* the words */
    if (r && !rc && !found && r->own)                        /* changed with DeviBuilder: no damage, and never repaired unasked */
        ksnprintf(ck.text, sizeof ck.text, "All %s of DeviOS are as they should be. %d of them %s changed by you, with DeviBuilder.",
                  files_n(r->files, a, sizeof a), r->own, r->own == 1 ? "was" : "were");
    else if (r && !rc && !found) ksnprintf(ck.text, sizeof ck.text, "All %s of DeviOS are as they should be.", files_n(r->files, a, sizeof a));
    else if (rc == -EBUSY) strlcpy(ck.text, "An update is running. Check again when it is finished.", sizeof ck.text);
    else if (found && !repair)
        ksnprintf(ck.text, sizeof ck.text, "%s of DeviOS %s damaged or missing. Repair gets %s again.", files_n(found, a, sizeof a),
                  found == 1 ? "is" : "are", found == 1 ? "it" : "them");
    else if (found && !left)
        ksnprintf(ck.text, sizeof ck.text, "%s of DeviOS %s damaged or missing and %s replaced. Everything is as it should be.",
                  files_n(found, a, sizeof a), found == 1 ? "was" : "were", found == 1 ? "is" : "are");
    else {
        sw_plain(rc, r ? r->why : "", pl, sizeof pl);
        sw_plain_split(pl, hd, sizeof hd, tx, sizeof tx);
        int known = strncmp(hd, "The update", 10) != 0 || !strncmp(hd, "The update server", 17);
        if (found && r && strstr(r->why, "answered 404"))
            ksnprintf(ck.text, sizeof ck.text, "%s of %d could not be replaced: the update server no longer has %s. Update DeviOS, then "
                      "repair it again.", files_n(left, b, sizeof b), found, left == 1 ? "it" : "them");
        else if (found) ksnprintf(ck.text, sizeof ck.text, "%s of %d could not be replaced. %s%s", files_n(left, b, sizeof b), found,
                             known ? hd : "Try it again later", known ? "; try it again later." : ".");
        else ksnprintf(ck.text, sizeof ck.text, "The files could not be checked: the signed list of this build is damaged. %s%s",
                       known ? hd : "Try it again later", known ? "; try it again later." : ".");
    }
    ck.files = r ? r->files : 0;
    ck.broken = found;
    ck.mended = repair && found ? found - left : 0;
    ck.when = clock_time();
    ck.ok = !rc && !left;
    ck.pct = 100;
    ck.running = 0;
    if (ck.ok) vfs_unlink(F_FOUND);
    kmfree(found_l);
    found_l = 0;
    ck_write();
    klog(ck.ok ? KLOG_NOTICE : KLOG_WARN, "software: files checked %d of build %s: damaged %d mended %d%s%s", ck.files, r ? r->build : "?",
         found, ck.mended, rc ? ": " : "", rc ? (r && r->why[0] ? r->why : kstrerror(rc)) : "");
    if (out >= 0) p_dprintf(out, "%s\n", ck.text);
    work_free();
    kmfree(hit);
    kmfree(hurt);
    kmfree(r);
    return ck.ok ? 0 : rc < 0 ? rc : -EIO;
}

/* `dv-software --files 0|1`, and devios-update --check-files [--repair] */
int sw_check_main(int repair)
{
    upd_gentle = 1;
    return check_run(repair, -1) ? 1 : 0;
}
int sw_check_print(int repair)
{
    p_printf("Checking DeviOS's files.\n");
    int rc = check_run(repair, 1);
    if (rc && !repair && ck.broken) p_printf("devios-update --check-files --repair does that.\n");
    return rc ? 1 : 0;
}

/* ================================================================ who starts it */
static int child;
static int start(int repair)
{
    char *av[] = { "dv-software", "--files", repair ? "1" : "0", 0 };
    char *ev[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn(SELF_BIN, av, ev, &o);
    if (pid < 0) klog(KLOG_ERR, "software: the check of the files did not start: %s", kstrerror(pid));
    return pid;
}

/* the daemon's: 1 while it runs (a new updater waits so long) */
int sw_check_busy(void)
{
    int st;
    if (child > 0 && proc_wait(child, &st, PROC_WNOHANG) != 0) child = 0;
    return child > 0;
}
void sw_check_daemon(int repair)
{
    if (sw_check_busy()) return;
    child = start(repair);
}

int sw_check_start(int repair)
{
    static struct upd_status k;
    struct sw_check c;
    char line[24];
    upd_get_status(&k);                      /* as it is now: the window's own copy may be from its start */
    if (k.state == UPD_FETCHING || k.state == UPD_APPLYING || k.state == UPD_BUILDING || sw_jr_open()) return -EBUSY;
    sw_check_get(&c);
    if (c.running) return repair ? -EBUSY : 0;
    ck = c;                                  /* seen at once; the process says the rest */
    ck.running = 1;
    ck.pct = ck.ok = 0;
    if (!repair) ck.broken = 0;
    ck.text[0] = 0;
    ck_pid = 0;
    ck_write();
    ksnprintf(line, sizeof line, "check-files %d", !!repair);
    int rc = sw_daemon_request(line);
    if (rc == -ESRCH) { rc = start(repair); if (rc > 0) rc = 0; }
    if (rc) { ck = c; ck_write(); }
    return rc;
}
