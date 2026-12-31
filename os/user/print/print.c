/* print.c -- dv-print, DeviOS's own driverless printing (package print, docs/printing.md): the command line and printers.conf.
 *
 *   dv-print --list [--raw]            the printers of this computer and those found on the network
 *   dv-print --find [--raw]            only look on the network (mDNS, _ipp._tcp and _ipps._tcp)
 *   dv-print --add URI [NAME] [--force]   ipp://HOST[:631]/ipp/print (ipps:// too); asks the printer first
 *   dv-print --remove NAME | --default NAME
 *   dv-print --info [NAME]             state, why, what it takes, ink or toner, its queue ("key value" lines: Settings reads them)
 *   dv-print [--printer NAME] [--copies N] [--pages A-B,C] [--sides one|two|two-short] [--mono] [--media PWG-NAME] [--no-wait] FILE
 *   dv-print --test [--printer NAME]   DeviOS's test page
 *   dv-print --jobs | --cancel [NAME:]ID
 *   dv-print --dialog FILE             the toolkit window (pr_dialog.c)
 *   dv-print --write-test-page OUT.pdf [MEDIA]   the test page as a file
 *   dv-print --serve [--port N]        the print service for Firefox, Thunderbird and GTK: answers like CUPS on 127.0.0.1:631 (pr_serve.c)
 * printers.conf is the computer's (/etc/devios/printers.conf, both accounts share the printers): see pr_core.c's format. */
#include "print.h"

static int raw;

void pr_say(int fd, const char *fmt, ...)
{
    char t[1200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(t, sizeof t, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof t - 1) n = (int)sizeof t - 1;
    if (n > 0) dv_write(fd, t, (size_t)n);
}
#define out(...) pr_say(1, __VA_ARGS__)
#define fail(...) pr_say(2, __VA_ARGS__)

/* ------------------------------------------------------------ printers.conf */
const char *pr_conf_path(void)
{
    const char *p = dv_getenv("DV_PRINT_CONF");
    return p && *p ? p : PR_CONF_PATH;
}
int pr_conf_load(struct pr_conf *c)
{
    char *t = 0;
    size_t n = 0;
    int r = vfs_read_all(pr_conf_path(), (void **)&t, &n, 1 << 20);
    if (r) { memset(c, 0, sizeof *c); kmfree(t); return r == -ENOENT ? 0 : r; }
    t[n] = 0;
    pr_conf_parse(t, c);
    kmfree(t);
    return 0;
}
int pr_conf_save(const struct pr_conf *c)
{
    struct pb b = { 0 };
    pr_conf_format(c, &b);
    if (b.bad) { pb_free(&b); return -ENOMEM; }
    const char *path = pr_conf_path();
    char tmp[300], dir[300];
    strlcpy(dir, path, sizeof dir);
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) { *sl = 0; vfs_mkdir_p(dir, 0755); }
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644);
    int r = fd < 0 ? fd : 0;
    if (fd >= 0) {
        long w = dv_write(fd, b.d, b.n);
        if (w != (long)b.n) r = w < 0 ? (int)w : -EIO;
        dv_close(fd);
        if (!r) r = vfs_rename(tmp, path);
        if (r) vfs_unlink(tmp);
    }
    pb_free(&b);
    return r;
}
const char *pr_mutool(void)
{
    const char *p = dv_getenv("DV_PRINT_MUTOOL");
    if (!p || !*p) p = PR_MUTOOL;
    struct vfs_stat st;
    return vfs_stat(p, &st) ? 0 : p;
}

/* ------------------------------------------------------------ printing */
static void when_now(char *b, size_t cap)
{
    struct clock_tm tm;
    clock_localtime(clock_time(), &tm);
    ksnprintf(b, cap, "%04d-%02d-%02d %02d:%02d %s", tm.year, tm.mon, tm.mday, tm.hour, tm.min, tm.zone);
}
static void build_id(char *b, size_t cap)
{
    char *t = 0, v[40] = "", num[16] = "";
    size_t n = 0;
    strlcpy(b, "DeviOS", cap);
    if (vfs_read_all("/etc/devios-release", (void **)&t, &n, 8192) || !t) { kmfree(t); return; }
    t[n] = 0;
    for (char *l = t; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "number=", 7)) strlcpy(num, l + 7, sizeof num);
        if (!strncmp(l, "point=", 6)) { strlcat(num, ".", sizeof num); strlcat(num, l + 6, sizeof num); }
        if (!strncmp(l, "build=", 6)) strlcpy(v, l + 6, sizeof v);
        l = e ? e + 1 : 0;
    }
    kmfree(t);
    if (num[0]) ksnprintf(b, cap, "DeviOS Build %s%s%s%s", num, v[0] ? " (" : "", v, v[0] ? ")" : "");
}
static void formats_short(const struct pr_caps *c, char *b, size_t cap)
{
    b[0] = 0;
    if (c->pdf) strlcat(b, "PDF ", cap);
    if (c->pwg) strlcat(b, "PWG-raster ", cap);
    if (c->pclm) strlcat(b, "PCLm ", cap);
    if (c->urf) strlcat(b, "URF ", cap);
    if (c->jpeg) strlcat(b, "JPEG ", cap);
    if (c->png) strlcat(b, "PNG ", cap);
    size_t l = strlen(b);
    if (l) b[l - 1] = 0;
}
static const char *base_name(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

static int pr_print_test_or_file(const char *name, const char *uri, const char *file, const struct pr_opts *o0, pr_progress cb, void *arg,
                          volatile int *job, char *err, size_t ecap)
{
    struct pr_caps *c = kzalloc(sizeof *c);
    if (!c) return -ENOMEM;
    if (cb) cb(arg, 0, "Asking the printer");
    int r = pr_attrs(uri, c, err, ecap);
    if (r) { kmfree(c); return r; }
    struct pr_opts o = *o0;
    if (o.copies < 1) o.copies = 1;
    if (o.media[0] && c->media[0] && !strstr(c->media, o.media)) o.media[0] = 0;    /* a paper it does not have: its own */
    char tmp[200];
    r = pr_tmpdir(tmp, sizeof tmp);
    if (r) { ksnprintf(err, ecap, "no folder for the job (%s)", kstrerror(r)); kmfree(c); return r; }
    struct pr_testinfo ti;
    char when[48], build[80], fm[80], model[100];
    if (!file) {
        when_now(when, sizeof when);
        build_id(build, sizeof build);
        formats_short(c, fm, sizeof fm);
        strlcpy(model, c->model[0] ? c->model : c->info, sizeof model);
        ti.printer = name; ti.model = model; ti.uri = uri; ti.when = when; ti.formats = fm; ti.build = build;
        ti.color = c->color; ti.duplex = c->duplex;
    }
    char path[300];
    const char *mime = 0;
    int pages = 0;
    r = pr_prepare(file, file ? 0 : &ti, c, &o, tmp, path, sizeof path, &mime, &pages, cb, arg, err, ecap);
    int sends = 1, id = 0;
    if (!r && o.copies > c->copies_max) {                      /* a printer that can't make copies */
        if (pages > 0) o.copies = 1;                            /* the raster has the pages again (pr_doc.c) */
        else { sends = o.copies > 99 ? 99 : o.copies; o.copies = 1; }      /* the job again */
    }
    for (int s = 0; !r && s < sends; s++) {
        if (cb) cb(arg, 0, "Sending");
        r = pr_send(uri, path, mime, file ? base_name(file) : "DeviOS test page", &o, c, pages, cb, arg, &id, err, ecap);
        if (!r && job) *job = id;
    }
    pr_rmtree(tmp);
    if (r || !o.wait) { kmfree(c); return r; }
    /* follow the job */
    uint64_t end = clock_ms() + 15 * 60 * 1000;
    int last = -1;
    char words[160];
    while (clock_ms() < end) {
        struct pr_job j;
        if (!pr_job(uri, id, &j)) {
            if (j.state != last && cb) {
                ksnprintf(words, sizeof words, "%s%s%s", j.state == 5 ? "Printing" : j.state == 3 || j.state == 4 ? "Waiting at the printer" :
                          j.state == 9 ? "Done" : j.state == 6 ? "Stopped at the printer" : ipp_job_state_text(j.state), j.reasons[0] && strcmp(j.reasons, "none") && j.state < 7 ? ": " : "",
                          j.reasons[0] && strcmp(j.reasons, "none") && j.state < 7 ? j.reasons : "");
                cb(arg, -1, words);
            }
            last = j.state;
            if (j.state == 9) { kmfree(c); return 0; }
            if (j.state == 7 || j.state == 8) {
                ksnprintf(err, ecap, "the printer %s the job%s%s", j.state == 7 ? "canceled" : "stopped", j.reasons[0] ? " (" : "",
                          j.reasons[0] ? j.reasons : "");
                if (j.reasons[0]) strlcat(err, ")", ecap);
                kmfree(c);
                return -ECANCELED;
            }
        }
        dv_sleep_ms(1500);
    }
    kmfree(c);
    ksnprintf(err, ecap, "the job is still at the printer after 15 minutes");
    return 0;
}
int pr_print(const char *name, const char *uri, const char *file, const struct pr_opts *o, pr_progress cb, void *arg, int *job, char *err, size_t ecap)
{
    return pr_print_test_or_file(name, uri, file, o, cb, arg, (volatile int *)job, err, ecap);
}

/* ------------------------------------------------------------ the command line */
static int pick(struct pr_conf *c, const char *name, char *uri, size_t ucap, char *nm, size_t ncap)
{
    int i = name && *name ? pr_conf_find(c, name) : c->dflt[0] ? pr_conf_find(c, c->dflt) : c->n == 1 ? 0 : -1;
    if (i >= 0) { strlcpy(uri, c->p[i].uri, ucap); strlcpy(nm, c->p[i].name, ncap); return i; }
    if (name && *name) {
        struct pr_uri u;
        if (!pr_uri_parse(name, &u)) { strlcpy(uri, name, ucap); strlcpy(nm, "printer", ncap); return PR_MAX; }
        fail("dv-print: no printer named %s (dv-print --list)\n", name);
        return -1;
    }
    if (c->n) { fail("dv-print: several printers and none is the default: name one with --printer (dv-print --list)\n"); return -1; }
    struct pr_found f[8];
    int n = pr_find(f, 8, 2000);
    if (n == 1) {
        pr_found_uri(&f[0], uri, ucap);
        pr_name_from(f[0].instance, nm, ncap);
        out("No printer is set up; using the one found on the network: %s\n", nm);
        return PR_MAX;
    }
    if (n > 1) fail("dv-print: no printer is set up and %d were found: add one (dv-print --list, dv-print --add URI)\n", n);
    else fail("dv-print: no printer is set up and none was found on the network: dv-print --add ipp://ADDRESS/ipp/print\n");
    return -1;
}
static void cli_progress(void *arg, int pm, const char *words)
{
    static char last[160];
    (void)arg;
    if (pm >= 0 && !strcmp(words, last)) return;
    strlcpy(last, words, sizeof last);
    out("%s%s\n", words, pm < 0 ? "" : "...");
}
static int cmd_list(int find_only)
{
    struct pr_conf c;
    pr_conf_load(&c);
    if (!find_only) {
        if (!raw) out(c.n ? "Printers (the default has a *):\n" : "No printer is set up (dv-print --add URI).\n");
        for (int i = 0; i < c.n; i++) {
            int d = !strcasecmp(c.p[i].name, c.dflt) || (!c.dflt[0] && c.n == 1);
            if (raw) out("printer\t%s\t%s\t%s\t%d\n", c.p[i].name, c.p[i].uri, c.p[i].info, d);
            else out("%s %-20s %-44s %s\n", d ? "*" : " ", c.p[i].name, c.p[i].uri, c.p[i].info);
        }
    }
    struct pr_found f[16];
    int n = pr_find(f, 16, 2000), shown = 0;
    for (int i = 0; i < n; i++) {
        char uri[220], nm[48];
        pr_found_uri(&f[i], uri, sizeof uri);
        pr_name_from(f[i].instance, nm, sizeof nm);
        int have = 0;
        for (int k = 0; k < c.n; k++) if (!strcmp(c.p[k].uri, uri)) have = 1;
        if (have && !find_only) continue;
        if (raw) out("found\t%s\t%s\t%s\n", nm, uri, f[i].model);
        else {
            if (!shown++) out("%s", find_only ? "Found on the network:\n" : "Found on the network (dv-print --add URI [NAME]):\n");
            out("  %-20s %-44s %s\n", nm, uri, f[i].model);
        }
    }
    if (!raw && !shown) out("%s", find_only || c.n ? "No other printer answered on the network.\n" : "None answered on the network.\n");
    return 0;
}
static int cmd_add(const char *uri, const char *name, int force)
{
    struct pr_uri u;
    if (pr_uri_parse(uri, &u)) { fail("dv-print: %s is not a printer's address: ipp://HOST[:PORT]/ipp/print or ipps://...\n", uri); return 2; }
    struct pr_caps c;
    char err[200], nm[48];
    memset(&c, 0, sizeof c);
    int r = pr_attrs(uri, &c, err, sizeof err);
    if (r && !force) { fail("dv-print: not added: %s (--force adds it anyway)\n", err); return 1; }
    struct pr_conf cf;
    pr_conf_load(&cf);
    if (name && *name) pr_name_from(name, nm, sizeof nm);
    else pr_name_from(c.name[0] ? c.name : c.model[0] ? c.model : u.host, nm, sizeof nm);
    int i = pr_conf_find(&cf, nm);
    for (int k = 0; i < 0 && k < cf.n; k++) if (!strcmp(cf.p[k].uri, uri)) i = k;  /* the same printer again: renamed */
    if (i < 0) {
        if (cf.n >= PR_MAX) { fail("dv-print: there are %d printers already\n", PR_MAX); return 1; }
        i = cf.n++;
        memset(&cf.p[i], 0, sizeof cf.p[i]);
    }
    strlcpy(cf.p[i].name, nm, sizeof cf.p[i].name);
    strlcpy(cf.p[i].uri, uri, sizeof cf.p[i].uri);
    strlcpy(cf.p[i].info, c.model[0] ? c.model : c.info, sizeof cf.p[i].info);
    if (!cf.dflt[0] || pr_conf_find(&cf, cf.dflt) < 0) strlcpy(cf.dflt, nm, sizeof cf.dflt);
    r = pr_conf_save(&cf);
    if (r) { fail("dv-print: %s could not be written (%s)\n", pr_conf_path(), kstrerror(r)); return 1; }
    out("Added %s%s%s%s\n", nm, c.model[0] ? " (" : "", c.model, c.model[0] ? ")" : "");
    if (!c.model[0] && force) out("It did not answer; it is added anyway.\n");
    if (!strcasecmp(cf.dflt, nm)) out("It is the default printer.\n");
    return 0;
}
static int cmd_remove(const char *name, int make_default)
{
    struct pr_conf c;
    pr_conf_load(&c);
    int i = pr_conf_find(&c, name);
    if (i < 0) { fail("dv-print: no printer named %s\n", name); return 1; }
    if (make_default) strlcpy(c.dflt, c.p[i].name, sizeof c.dflt);
    else {
        if (!strcasecmp(c.dflt, c.p[i].name)) c.dflt[0] = 0;
        memmove(&c.p[i], &c.p[i + 1], (size_t)(c.n - i - 1) * sizeof c.p[0]);
        c.n--;
        if (!c.dflt[0] && c.n) strlcpy(c.dflt, c.p[0].name, sizeof c.dflt);
    }
    int r = pr_conf_save(&c);
    if (r) { fail("dv-print: %s could not be written (%s)\n", pr_conf_path(), kstrerror(r)); return 1; }
    out(make_default ? "%s is the default printer.\n" : "Removed %s.\n", make_default ? c.dflt : name);
    return 0;
}
static int cmd_info(const char *name)
{
    struct pr_conf cf;
    char uri[220], nm[48], err[200];
    pr_conf_load(&cf);
    if (pick(&cf, name, uri, sizeof uri, nm, sizeof nm) < 0) return 1;
    out("name %s\nuri %s\n", nm, uri);
    struct pr_caps *c = kzalloc(sizeof *c);
    if (!c) return 1;
    int r = pr_attrs(uri, c, err, sizeof err);
    if (r) { out("state unreachable\nerror %s\n", err); kmfree(c); return 1; }
    char fm[80];
    formats_short(c, fm, sizeof fm);
    out("state %s\nreasons %s\n", ipp_state_text(c->state), c->reasons);
    if (c->message[0]) out("message %s\n", c->message);
    if (c->model[0]) out("model %s\n", c->model);
    if (c->location[0]) out("location %s\n", c->location);
    out("takes %s\nformats %s\ncolor %s\nduplex %s\n", fm, c->formats, c->color ? "yes" : "no", c->duplex ? "yes" : "no");
    if (c->media_default[0]) out("media-default %s\n", c->media_default);
    if (c->pwg) {
        char rs[64] = "";
        for (int i = 0; i < c->nres; i++) { char x[12]; ksnprintf(x, sizeof x, "%s%d", i ? "," : "", c->res[i]); strlcat(rs, x, sizeof rs); }
        out("raster %s dpi, %s, back sides %s\n", rs[0] ? rs : "?", c->pwg_types[0] ? c->pwg_types : "?", c->sheet_back[0] ? c->sheet_back : "normal");
    }
    out("jobs %d\n", c->jobs);
    if (!pr_mutool() && !c->pdf) out("needs mupdf-tools\n");
    for (int i = 0; i < c->nmk; i++)
        out("marker %d\t%s\t%s\t%s\n", c->mk[i].level, c->mk[i].color, c->mk[i].type, c->mk[i].name);
    struct pr_job j[20];
    int n = pr_jobs(uri, j, 20);
    for (int i = 0; i < n; i++) out("job %d\t%s\t%d\t%s\n", j[i].id, ipp_job_state_text(j[i].state), j[i].pages, j[i].name);
    kmfree(c);
    return 0;
}
static int cmd_jobs(void)
{
    struct pr_conf c;
    pr_conf_load(&c);
    int any = 0;
    for (int k = 0; k < c.n; k++) {
        struct pr_job j[32];
        int n = pr_jobs(c.p[k].uri, j, 32);
        if (n < 0) { out("%s: does not answer\n", c.p[k].name); continue; }
        for (int i = 0; i < n; i++) { out("%s:%d\t%-11s %3d pages done\t%s\n", c.p[k].name, j[i].id, ipp_job_state_text(j[i].state), j[i].pages, j[i].name); any++; }
    }
    if (!any) out("No jobs are waiting.\n");
    return 0;
}
static int cmd_cancel(const char *what, const char *printer)
{
    struct pr_conf c;
    char uri[220], nm[48], err[200];
    pr_conf_load(&c);
    const char *colon = strrchr(what, ':');
    char pn[48] = "";
    if (colon) { size_t l = (size_t)(colon - what); if (l >= sizeof pn) l = sizeof pn - 1; memcpy(pn, what, l); pn[l] = 0; what = colon + 1; }
    int id = (int)kstrtol(what, 0, 10);
    if (id <= 0) { fail("dv-print: --cancel takes a job's number (dv-print --jobs)\n"); return 2; }
    if (pick(&c, pn[0] ? pn : printer, uri, sizeof uri, nm, sizeof nm) < 0) return 1;
    int r = pr_cancel(uri, id, err, sizeof err);
    if (r) { fail("dv-print: job %d on %s was not canceled: %s\n", id, nm, err); return 1; }
    out("Canceled job %d on %s.\n", id, nm);
    return 0;
}
static int cmd_write_test(const char *path, const char *media)
{
    int w100, h100;
    if (!media || pr_media_size(media, &w100, &h100)) { w100 = 21000; h100 = 29700; }
    char when[48], build[80];
    when_now(when, sizeof when);
    build_id(build, sizeof build);
    struct pr_testinfo t = { "Office", "A printer of the test", "ipp://192.0.2.10:631/ipp/print", when, "PDF PWG-raster JPEG", build, 1, 1 };
    struct pb b = { 0 };
    int n = pdf_testpage(&b, &t, (int)((long)w100 * 72 / 2540), (int)((long)h100 * 72 / 2540));
    int fd = n > 0 ? dv_open(path, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0644) : -ENOMEM;
    long w = fd >= 0 ? dv_write(fd, b.d, b.n) : fd;
    if (fd >= 0) dv_close(fd);
    pb_free(&b);
    if (w < 0) { fail("dv-print: %s: %s\n", path, kstrerror((int)w)); return 1; }
    return 0;
}
static void usage(void)
{
    fail("usage: dv-print [--printer NAME] [--copies N] [--pages A-B,C] [--sides one|two|two-short] [--mono] [--media a4|letter|PWG-NAME] [--no-wait] FILE\n"
         "       dv-print --list | --find | --add URI [NAME] [--force] | --remove NAME | --default NAME | --info [NAME]\n"
         "       dv-print --test [--printer NAME] | --jobs | --cancel [NAME:]ID | --dialog FILE | --serve [--port N]\n");
}

int main(int argc, char **argv)
{
    struct pr_opts o;
    memset(&o, 0, sizeof o);
    o.copies = 1;
    o.wait = 1;
    const char *printer = 0, *file = 0, *cmd = 0, *a1 = 0, *a2 = 0;
    int force = 0, serve_port = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(a, "--raw")) raw = 1;
        else if (!strcmp(a, "--force")) force = 1;
        else if (!strcmp(a, "--mono")) o.mono = 1;
        else if (!strcmp(a, "--no-wait")) o.wait = 0;
        else if (!strcmp(a, "--printer") && v) { printer = v; i++; }
        else if (!strcmp(a, "--port") && v) { serve_port = (int)kstrtol(v, 0, 10); i++; }
        else if (!strcmp(a, "--copies") && v) { o.copies = (int)kstrtol(v, 0, 10); i++; if (o.copies < 1 || o.copies > 999) { usage(); return 2; } }
        else if (!strcmp(a, "--pages") && v) { strlcpy(o.pages, v, sizeof o.pages); i++; if (!pr_pages_valid(o.pages)) { fail("dv-print: --pages takes 3, 2-5 or 1,4-6\n"); return 2; } }
        else if (!strcmp(a, "--media") && v) {
            static const char *const al[][2] = { { "a4", "iso_a4_210x297mm" }, { "a5", "iso_a5_148x210mm" }, { "a3", "iso_a3_297x420mm" },
                                                 { "letter", "na_letter_8.5x11in" }, { "legal", "na_legal_8.5x14in" } };
            strlcpy(o.media, v, sizeof o.media);
            for (unsigned k = 0; k < sizeof al / sizeof al[0]; k++) if (!strcasecmp(v, al[k][0])) strlcpy(o.media, al[k][1], sizeof o.media);
            i++;
        }
        else if (!strcmp(a, "--sides") && v) {
            o.sides = !strcmp(v, "one") ? 1 : !strcmp(v, "two") || !strcmp(v, "two-long") ? 2 : !strcmp(v, "two-short") ? 3 : -1;
            i++;
            if (o.sides < 0) { usage(); return 2; }
        }
        else if (!strncmp(a, "--", 2) && !cmd) {
            cmd = a;
            if (v && strncmp(v, "--", 2)) { a1 = v; i++; if (i + 1 < argc && strncmp(argv[i + 1], "--", 2)) a2 = argv[++i]; }
        }
        else if (!file && a[0] != '-') file = a;
        else { usage(); return 2; }
    }
    if (cmd && !strcmp(cmd, "--help")) { usage(); return 0; }
    if (cmd && !strcmp(cmd, "--dialog")) return pr_dialog(argc, argv, a1 ? a1 : file);
    if (cmd && !strcmp(cmd, "--serve")) return pr_serve(argc, argv, serve_port);
    if (cmd && !strcmp(cmd, "--list")) return cmd_list(0);
    if (cmd && !strcmp(cmd, "--find")) return cmd_list(1);
    if (cmd && !strcmp(cmd, "--add") && a1) return cmd_add(a1, a2, force);
    if (cmd && !strcmp(cmd, "--remove") && a1) return cmd_remove(a1, 0);
    if (cmd && !strcmp(cmd, "--default") && a1) return cmd_remove(a1, 1);
    if (cmd && !strcmp(cmd, "--info")) return cmd_info(a1 ? a1 : printer);
    if (cmd && !strcmp(cmd, "--jobs")) return cmd_jobs();
    if (cmd && !strcmp(cmd, "--cancel") && a1) return cmd_cancel(a1, printer);
    if (cmd && !strcmp(cmd, "--write-test-page") && a1) return cmd_write_test(a1, a2);
    if (cmd && strcmp(cmd, "--test")) { usage(); return 2; }
    if (cmd && a1 && !printer) printer = a1;                    /* --test NAME */
    if (!cmd && !file) { usage(); return 2; }
    struct pr_conf c;
    char uri[220], nm[48], err[300] = "";
    pr_conf_load(&c);
    int pi = pick(&c, printer, uri, sizeof uri, nm, sizeof nm);
    if (pi < 0) return 1;
    if (pi < c.n) {                                             /* the printer's own settings, unless the command line says */
        if (!o.media[0]) strlcpy(o.media, c.p[pi].media, sizeof o.media);
        if (!o.sides && c.p[pi].sides[0]) o.sides = !strcmp(c.p[pi].sides, "one-sided") ? 1 : !strcmp(c.p[pi].sides, "two-sided-short-edge") ? 3 : 2;
        if (c.p[pi].mono) o.mono = 1;
    }
    int job = 0;
    int r = pr_print(nm, uri, cmd ? 0 : file, &o, cli_progress, 0, &job, err, sizeof err);
    if (r) { fail("dv-print: %s: %s\n", nm, err); return 1; }
    if (job) out(o.wait ? "Printed: job %d on %s is done.\n" : "Sent: job %d on %s (dv-print --jobs).\n", job, nm);
    if (err[0] && !r) out("%s\n", err);
    return 0;
}
