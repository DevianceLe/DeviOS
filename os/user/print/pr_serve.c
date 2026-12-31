/* pr_serve.c -- `dv-print --serve`: a small IPP server on 127.0.0.1:631 that answers like CUPS's cupsd, so that programs that print
 * through libcups (Firefox, Thunderbird, GTK's print dialog, Alpine's lp and lpstat) see DeviOS's printers and print on them.  There is
 * no CUPS: every job goes to dv-print's own printing (pr_print in print.c: what the printer takes, PWG raster through mutool ...).
 * docs/printing.md, "Firefox, Thunderbird and other CUPS programs".
 *
 *   the printers   printers.conf's, the default first; with none set up, the ones found on the network (mDNS, looked up again after 60 s)
 *   what they can  the printer's own answer (Get-Printer-Attributes, kept 30 s), told as cupsd tells it: PDF always (dv-print makes
 *                  of it what the printer takes), its paper, sides, colour; a PPD of the same for GTK (GET /printers/NAME.ppd)
 *   a job          its document goes to a private spool folder (/var/spool/dv-print, $DV_PRINT_SPOOL), one worker prints the jobs
 *                  in turn with dv-print's options (copies, pages, sides, paper, colour, from IPP or from GTK's PPD choices) and
 *                  follows it at the printer; the file is deleted afterwards.  Job states for Get-Jobs as the printer says them.
 *
 * Only 127.0.0.1 (the port: --port N or $DV_PRINT_PORT, for the tests).  HTTP/1.1 with keep-alive, Content-Length or chunked bodies,
 * Expect: 100-continue.  Log: "print: serving on 127.0.0.1:PORT", "print: served job ID on PRINTER STATE": printer names only, never a
 * document's name or what is in it. */
#include "print.h"

#define NR_setsockopt 54
#define NR_listen     50
#define NR_accept4    288
#define NR_execve     59

#define SRV_BODY_MAX   (256u << 20)            /* the largest request (a document) */
#define SRV_IDLE_MS    30000                   /* a keep-alive connection's quiet time */
#define SRV_CONNS      24
#define SRV_JOBS       64                      /* jobs kept (finished ones go first) */
#define SRV_DOCS       8                       /* documents of one job (Send-Document) */

enum { OP_PRINT_JOB = 0x0002, OP_VALIDATE_JOB = 0x0004, OP_CREATE_JOB = 0x0005, OP_SEND_DOCUMENT = 0x0006, OP_CANCEL_JOB = 0x0008,
       OP_GET_JOB_ATTRS = 0x0009, OP_GET_JOBS = 0x000A, OP_GET_PRINTER_ATTRS = 0x000B, OP_PURGE_JOBS = 0x0012, OP_CANCEL_JOBS = 0x0038,
       OP_CANCEL_MY_JOBS = 0x0039, OP_CLOSE_JOB = 0x003B,
       OP_CUPS_GET_DEFAULT = 0x4001, OP_CUPS_GET_PRINTERS = 0x4002, OP_CUPS_GET_CLASSES = 0x4005, OP_CUPS_GET_PPD = 0x400F };
enum { ST_OK = 0x0000, ST_OK_IGNORED = 0x0001, ST_BAD_REQUEST = 0x0400, ST_NOT_POSSIBLE = 0x0404, ST_NOT_FOUND = 0x0406,
       ST_FORMAT = 0x040A, ST_TOO_BIG = 0x0409, ST_INTERNAL = 0x0500, ST_OP_NOT_SUPPORTED = 0x0501 };
enum { JS_PENDING = 3, JS_HELD = 4, JS_PROCESSING = 5, JS_CANCELED = 7, JS_ABORTED = 8, JS_COMPLETED = 9 };

static int port = 631, trace;
static char spool[200];
static int64_t started;
static struct dv_mutex lk;                     /* the printers' caches and the jobs */

static size_t span_not(const char *s, const char *stop)       /* strcspn */
{
    size_t i = 0;
    while (s[i] && !strchr(stop, s[i])) i++;
    return i;
}

/* ------------------------------------------------------------ the printers */
struct sprn { char name[48], uri[220], info[96]; int dflt, mono; char media[64], sides[32]; };
struct capcache { char uri[220]; struct pr_caps c; uint64_t at; int ok; };
static struct capcache caps[PR_MAX];
static struct pr_found found[16];
static int nfound = -1;
static uint64_t found_at;

static int printers(struct sprn *p, int max)
{
    struct pr_conf c;
    pr_conf_load(&c);
    int n = 0, d = c.dflt[0] ? pr_conf_find(&c, c.dflt) : c.n ? 0 : -1;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < c.n && n < max; i++) {
            if ((pass == 0) != (i == d)) continue;
            memset(&p[n], 0, sizeof p[n]);
            strlcpy(p[n].name, c.p[i].name, sizeof p[n].name);
            strlcpy(p[n].uri, c.p[i].uri, sizeof p[n].uri);
            strlcpy(p[n].info, c.p[i].info, sizeof p[n].info);
            strlcpy(p[n].media, c.p[i].media, sizeof p[n].media);
            strlcpy(p[n].sides, c.p[i].sides, sizeof p[n].sides);
            p[n].mono = c.p[i].mono;
            p[n].dflt = i == d;
            n++;
        }
    if (n) return n;
    /* none set up: the ones on the network, so that it works out of the box */
    dv_mutex_lock(&lk);
    if (nfound < 0 || clock_ms() - found_at > 60000) {
        dv_mutex_unlock(&lk);
        struct pr_found f[16];
        int k = pr_find(f, 16, 1500);
        dv_mutex_lock(&lk);
        nfound = k < 0 ? 0 : k;
        memcpy(found, f, (size_t)nfound * sizeof f[0]);
        found_at = clock_ms();
    }
    for (int i = 0; i < nfound && n < max; i++) {
        memset(&p[n], 0, sizeof p[n]);
        pr_name_from(found[i].instance, p[n].name, sizeof p[n].name);
        pr_found_uri(&found[i], p[n].uri, sizeof p[n].uri);
        strlcpy(p[n].info, found[i].model[0] ? found[i].model : found[i].instance, sizeof p[n].info);
        p[n].dflt = n == 0;
        n++;
    }
    dv_mutex_unlock(&lk);
    return n;
}
static int printer_by_name(const char *name, struct sprn *out)
{
    struct sprn p[PR_MAX];
    int n = printers(p, PR_MAX);
    for (int i = 0; i < n; i++)
        if (!name || !*name ? p[i].dflt : !strcasecmp(p[i].name, name)) { *out = p[i]; return 0; }
    return -ENOENT;
}
/* what the printer can (asked again after 30 s); a printer that does not answer: stopped, PDF and A4/Letter */
static void printer_caps(const struct sprn *p, struct pr_caps *out)
{
    dv_mutex_lock(&lk);
    int slot = -1, old = 0;
    for (int i = 0; i < PR_MAX; i++) {
        if (!strcmp(caps[i].uri, p->uri)) { slot = i; break; }
        if (caps[i].at < caps[old].at) old = i;
    }
    if (slot >= 0 && clock_ms() - caps[slot].at < (caps[slot].ok ? 30000u : 120000u)) { *out = caps[slot].c; dv_mutex_unlock(&lk); return; }
    dv_mutex_unlock(&lk);
    char err[200];
    memset(out, 0, sizeof *out);
    int ok = !pr_attrs(p->uri, out, err, sizeof err);
    if (!ok) {
        memset(out, 0, sizeof *out);
        out->state = 5;
        strlcpy(out->reasons, "offline-report", sizeof out->reasons);
        strlcpy(out->message, "The printer does not answer", sizeof out->message);
        out->pdf = 1;
    }
    {                                                          /* custom_min_/custom_max_: a range of sizes, not papers (none offered) */
        char all[600], keep[600] = "";
        strlcpy(all, out->media, sizeof all);
        for (char *w = all, *e; w && *w; w = e) {
            e = strchr(w, ' ');
            if (e) *e++ = 0;
            if (!*w || !strncmp(w, "custom_", 7)) continue;
            if (keep[0]) strlcat(keep, " ", sizeof keep);
            strlcat(keep, w, sizeof keep);
        }
        strlcpy(out->media, keep, sizeof out->media);
    }
    if (!out->media[0]) strlcpy(out->media, "iso_a4_210x297mm na_letter_8.5x11in", sizeof out->media);
    if (!out->media_default[0]) {
        char m[64];
        strlcpy(m, out->media, sizeof m);
        char *sp = strchr(m, ' ');
        if (sp) *sp = 0;
        strlcpy(out->media_default, strstr(out->media, "iso_a4_210x297mm") ? "iso_a4_210x297mm" : m, sizeof out->media_default);
    }
    if (!out->state) out->state = 3;
    dv_mutex_lock(&lk);
    if (slot < 0) slot = old;
    strlcpy(caps[slot].uri, p->uri, sizeof caps[slot].uri);
    caps[slot].c = *out;
    caps[slot].at = clock_ms();
    caps[slot].ok = ok;
    dv_mutex_unlock(&lk);
}

/* paper names: PPD's (GTK, lp -o media=a4) and PWG's */
static const char *const paper[][3] = {
    { "A4", "iso_a4_210x297mm", "A4" }, { "Letter", "na_letter_8.5x11in", "US Letter" }, { "Legal", "na_legal_8.5x14in", "US Legal" },
    { "A5", "iso_a5_148x210mm", "A5" }, { "A3", "iso_a3_297x420mm", "A3" }, { "A6", "iso_a6_105x148mm", "A6" },
    { "Executive", "na_executive_7.25x10.5in", "Executive" }, { "B5", "jis_b5_182x257mm", "B5 (JIS)" }, { "ISOB5", "iso_b5_176x250mm", "B5" },
    { "4x6", "na_index-4x6_4x6in", "4x6 in photo" }, { "5x7", "na_5x7_5x7in", "5x7 in photo" }, { "Postcard", "jpn_hagaki_100x148mm", "Postcard" },
    { "Env10", "na_number-10_4.125x9.5in", "Envelope #10" }, { "EnvDL", "iso_dl_110x220mm", "Envelope DL" },
    { "EnvC5", "iso_c5_162x229mm", "Envelope C5" }, { "8x10", "na_govt-letter_8x10in", "8x10 in" }, { "Tabloid", "na_ledger_11x17in", "Tabloid" },
};
#define NPAPER ((int)(sizeof paper / sizeof paper[0]))
static const char *ppd_name(const char *pwg)
{
    for (int i = 0; i < NPAPER; i++) if (!strcmp(paper[i][1], pwg)) return paper[i][0];
    return pwg;
}
static const char *paper_label(const char *pwg)
{
    for (int i = 0; i < NPAPER; i++) if (!strcmp(paper[i][1], pwg)) return paper[i][2];
    return pwg;
}
/* "A4", "a4", "iso_a4_210x297mm", "Custom.210x297mm" ... into a PWG name; 0 when it is none */
static int media_from(const char *v, char *out, size_t cap)
{
    int w, h;
    for (int i = 0; i < NPAPER; i++)
        if (!strcasecmp(paper[i][0], v) || !strcmp(paper[i][1], v)) { strlcpy(out, paper[i][1], cap); return 1; }
    if (!pr_media_size(v, &w, &h)) { strlcpy(out, v, cap); return 1; }
    return 0;
}
/* a size (1/100 mm) into the printer's own name for it */
static int media_by_size(const struct pr_caps *c, int w, int h, char *out, size_t cap)
{
    char all[600];
    strlcpy(all, c->media, sizeof all);
    for (char *s = all, *e; s && *s; s = e) {
        e = strchr(s, ' ');
        if (e) *e++ = 0;
        int mw, mh;
        if (pr_media_size(s, &mw, &mh)) continue;
        if (mw - w < 150 && w - mw < 150 && mh - h < 150 && h - mh < 150) { strlcpy(out, s, cap); return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------ the jobs */
struct sjob {
    int id, state, ready, pjob, ndocs, pages;
    volatile int cancel;
    char printer[48], uri[220], user[48], name[96], reasons[64], message[120];
    char docs[SRV_DOCS][240];
    struct pr_opts o;
    int64_t created, processing, completed;
    uint64_t octets;
};
static struct sjob *jobs[SRV_JOBS];
static int next_id = 1;
static volatile int work;                      /* futex: bumped when a job is ready */

static struct sjob *job_find(int id)
{
    for (int i = 0; i < SRV_JOBS; i++) if (jobs[i] && jobs[i]->id == id) return jobs[i];
    return 0;
}
static void job_files_gone(struct sjob *j)
{
    for (int i = 0; i < j->ndocs; i++) vfs_unlink(j->docs[i]);
    j->ndocs = 0;
}
static struct sjob *job_new(void)                /* under lk */
{
    int slot = -1;
    for (int i = 0; i < SRV_JOBS; i++)                          /* Create-Job whose documents never came (multiple-operation-time-out) */
        if (jobs[i] && jobs[i]->state == JS_PENDING && !jobs[i]->ready && clock_time() - jobs[i]->created > 900) {
            job_files_gone(jobs[i]);
            jobs[i]->state = JS_ABORTED;
            strlcpy(jobs[i]->reasons, "aborted-by-system", sizeof jobs[i]->reasons);
        }
    for (int i = 0; i < SRV_JOBS && slot < 0; i++) if (!jobs[i]) slot = i;
    for (int i = 0; i < SRV_JOBS && slot < 0; i++)             /* the oldest finished one goes */
        if (jobs[i]->state >= JS_CANCELED && (slot < 0 || jobs[i]->id < jobs[slot]->id)) slot = i;
    if (slot < 0) return 0;
    if (jobs[slot]) kmfree(jobs[slot]);
    struct sjob *j = kzalloc(sizeof *j);
    if (!j) { jobs[slot] = 0; return 0; }
    j->id = next_id++;
    j->state = JS_PENDING;
    j->created = clock_time();
    jobs[slot] = j;
    return j;
}
static void job_progress(void *arg, int pm, const char *words)
{
    struct sjob *j = arg;
    (void)pm;
    dv_mutex_lock(&lk);
    strlcpy(j->message, words, sizeof j->message);
    dv_mutex_unlock(&lk);
}
/* one document: dv-print prepares and sends it, then the job is followed at the printer (a cancel here cancels it there).  0, -errno */
static int print_doc(struct sjob *j, const char *path, char *err, size_t ecap)
{
    struct pr_opts o = j->o;
    o.wait = 0;
    int pjob = 0;
    int r = pr_print(j->printer, j->uri, path, &o, job_progress, j, &pjob, err, ecap);
    vfs_unlink(path);                                          /* it is at the printer (or failed): the spool keeps nothing */
    if (r) return r;
    dv_mutex_lock(&lk);
    j->pjob = pjob;
    dv_mutex_unlock(&lk);
    uint64_t end = clock_ms() + 30 * 60 * 1000;
    int canceled = 0, last = -1;
    while (pjob > 0 && clock_ms() < end) {
        if (j->cancel && !canceled) { char e2[100]; pr_cancel(j->uri, pjob, e2, sizeof e2); canceled = 1; }
        struct pr_job pj;
        if (!pr_job(j->uri, pjob, &pj)) {
            if (pj.state != last) {
                char words[120];
                ksnprintf(words, sizeof words, "%s", pj.state == 5 ? "Printing" : pj.state == 6 ? "Stopped at the printer" :
                          pj.state < 5 ? "Waiting at the printer" : ipp_job_state_text(pj.state));
                job_progress(j, -1, words);
                last = pj.state;
            }
            if (pj.state == 9) return 0;
            if (pj.state == 7 || pj.state == 8) {
                ksnprintf(err, ecap, "the printer %s the job", pj.state == 7 ? "canceled" : "stopped");
                return -ECANCELED;
            }
        }
        dv_futex_wait(&j->cancel, 0, 1500);                   /* a cancel wakes it at once */
    }
    return canceled ? -ECANCELED : 0;
}
static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        int seen = work;
        struct sjob *j = 0;
        dv_mutex_lock(&lk);
        for (int i = 0; i < SRV_JOBS; i++)
            if (jobs[i] && jobs[i]->ready && jobs[i]->state == JS_PENDING && (!j || jobs[i]->id < j->id)) j = jobs[i];
        if (j) { j->state = JS_PROCESSING; j->processing = clock_time(); strlcpy(j->reasons, "job-printing", sizeof j->reasons); }
        dv_mutex_unlock(&lk);
        if (!j) { dv_futex_wait(&work, seen, 60000); continue; }
        int r = 0;
        char err[300] = "";
        for (int d = 0; d < j->ndocs && !r && !j->cancel; d++) r = print_doc(j, j->docs[d], err, sizeof err);
        dv_mutex_lock(&lk);
        job_files_gone(j);
        j->completed = clock_time();
        if (j->cancel || r == -ECANCELED) { j->state = JS_CANCELED; strlcpy(j->reasons, j->cancel ? "job-canceled-by-user" : "job-canceled-at-device", sizeof j->reasons); }
        else if (r) { j->state = JS_ABORTED; strlcpy(j->reasons, "aborted-by-system", sizeof j->reasons); strlcpy(j->message, err, sizeof j->message); }
        else { j->state = JS_COMPLETED; strlcpy(j->reasons, "job-completed-successfully", sizeof j->reasons); strlcpy(j->message, "Done", sizeof j->message); }
        int id = j->id, st = j->state;
        char pn[48];
        strlcpy(pn, j->printer, sizeof pn);
        dv_mutex_unlock(&lk);
        klog(st == JS_COMPLETED ? KLOG_INFO : KLOG_WARN, "print: served job %d on %s %s", id, pn, ipp_job_state_text(st));
    }
}

/* ------------------------------------------------------------ IPP answers */
struct req {
    const uint8_t *body; size_t n;
    struct ipp_msg m;
    int op, version;
    char want[1200];                            /* requested-attributes, "\n" around each; "" all */
    char host[96];
};
static void str_attr(const struct ipp_msg *m, const char *name, char *out, size_t cap)
{
    const struct ipp_attr *a = ipp_find(m, 0, name, 0);
    out[0] = 0;
    if (a) ipp_astr(a, out, cap);
}
static int wants(const struct req *q, const char *name)
{
    if (!q->want[0]) return 1;
    char k[80];
    ksnprintf(k, sizeof k, "\n%s\n", name);
    if (strstr(q->want, k)) return 1;
    size_t l = strlen(name);                                   /* "printer-defaults": every -default (libcups's dest options) */
    return l > 8 && !strcmp(name + l - 8, "-default") && strstr(q->want, "\nprinter-defaults\n");
}
static void read_wants(struct req *q)
{
    const struct ipp_attr *a = ipp_find(&q->m, IPP_G_OP, "requested-attributes", 0);
    q->want[0] = 0;
    if (!a) return;
    int i = (int)(a - q->m.a);
    strlcpy(q->want, "\n", sizeof q->want);
    for (int j = i; j < q->m.n; j++) {
        const struct ipp_attr *x = &q->m.a[j];
        if (x->depth) continue;
        if (j > i && x->nlen) break;
        char v[64];
        ipp_astr(x, v, sizeof v);
        if (!strcmp(v, "all") || !strcmp(v, "printer-description") || !strcmp(v, "job-template") || !strcmp(v, "job-description")) {
            q->want[0] = 0;
            return;
        }
        strlcat(q->want, v, sizeof q->want);
        strlcat(q->want, "\n", sizeof q->want);
    }
}
static void answer_begin(struct pb *b, const struct req *q, int status)
{
    int v = q->version;
    if (v < 0x0100 || v > 0x0200) v = 0x0200;
    pb_be16(b, (unsigned)v);
    pb_be16(b, (unsigned)status);
    pb_be32(b, (uint32_t)q->m.reqid);
    ipp_group(b, IPP_G_OP);
    ipp_str(b, IPP_T_CHARSET, "attributes-charset", "utf-8");
    ipp_str(b, IPP_T_LANGUAGE, "attributes-natural-language", "en");
}
static void status_message(struct pb *b, const char *msg) { ipp_str(b, IPP_T_TEXT, "status-message", msg); }
/* "a b c" as one attribute of several values */
static void words_attr(struct pb *b, int tag, const char *name, const char *words)
{
    char t[600];
    strlcpy(t, words, sizeof t);
    int k = 0;
    for (char *s = t, *e; s && *s; s = e) {
        e = strchr(s, ' ');
        if (e) { *e++ = 0; while (*e == ' ') e++; }
        if (!*s) continue;
        ipp_str(b, tag, k++ ? 0 : name, s);
    }
    if (!k) ipp_str(b, tag, name, "none");
}
static void printer_uri(char *out, size_t cap, const char *name) { ksnprintf(out, cap, "ipp://localhost:%d/printers/%s", port, name); }
static void member_int(struct pb *b, const char *name, int v)
{
    ipp_str(b, IPP_T_MEMBER, "", name);
    ipp_int(b, IPP_T_INTEGER, "", v);
}
static void media_col(struct pb *b, const char *attr, const char *media, int margin)
{
    int w, h;
    if (pr_media_size(media, &w, &h)) return;
    ipp_str(b, IPP_T_BEGCOL, attr, "");
    ipp_str(b, IPP_T_MEMBER, "", "media-size");
    ipp_str(b, IPP_T_BEGCOL, "", "");
    member_int(b, "x-dimension", w);
    member_int(b, "y-dimension", h);
    ipp_str(b, IPP_T_ENDCOL, "", "");
    member_int(b, "media-bottom-margin", margin);
    member_int(b, "media-left-margin", margin);
    member_int(b, "media-right-margin", margin);
    member_int(b, "media-top-margin", margin);
    ipp_str(b, IPP_T_MEMBER, "", "media-size-name");
    ipp_str(b, IPP_T_KEYWORD, "", media);
    ipp_str(b, IPP_T_ENDCOL, "", "");
}
static int printer_type(const struct sprn *p, const struct pr_caps *c)
{
    /* CUPS_PRINTER_BW 0x8, COLOR 0x4, DUPLEX 0x10, COPIES 0x100, COLLATE 0x200, VARIABLE 0x8000 no; DEFAULT 0x20000 */
    return 0x8 | (c->color ? 0x4 : 0) | (c->duplex ? 0x10 : 0) | 0x100 | 0x200 | (p->dflt ? 0x20000 : 0);
}
static int queued(const char *printer)
{
    int n = 0;
    for (int i = 0; i < SRV_JOBS; i++) if (jobs[i] && jobs[i]->state < JS_CANCELED && !strcasecmp(jobs[i]->printer, printer)) n++;
    return n;
}
static void printer_attrs(struct pb *b, const struct req *q, const struct sprn *p, const struct pr_caps *c, int index)
{
    char uri[200], t[200];
    printer_uri(uri, sizeof uri, p->name);
    const char *model = c->model[0] ? c->model : p->info[0] ? p->info : p->name;
    int margin = 300;                                          /* 3 mm: borderless needs choices not offered here */
#define W(n) if (wants(q, n))
    W("printer-uri-supported") ipp_str(b, IPP_T_URI, "printer-uri-supported", uri);
    W("uri-authentication-supported") ipp_str(b, IPP_T_KEYWORD, "uri-authentication-supported", "none");
    W("uri-security-supported") ipp_str(b, IPP_T_KEYWORD, "uri-security-supported", "none");
    W("printer-name") ipp_str(b, IPP_T_NAME, "printer-name", p->name);
    W("printer-id") ipp_int(b, IPP_T_INTEGER, "printer-id", index + 1);
    W("printer-info") ipp_str(b, IPP_T_TEXT, "printer-info", p->info[0] ? p->info : model);
    W("printer-location") ipp_str(b, IPP_T_TEXT, "printer-location", c->location);
    W("printer-make-and-model") ipp_str(b, IPP_T_TEXT, "printer-make-and-model", model);
    W("device-uri") ipp_str(b, IPP_T_URI, "device-uri", p->uri);
    W("printer-state") ipp_int(b, IPP_T_ENUM, "printer-state", c->state >= 3 && c->state <= 5 ? c->state : 3);
    W("printer-state-reasons") words_attr(b, IPP_T_KEYWORD, "printer-state-reasons", c->reasons[0] ? c->reasons : "none");
    W("printer-state-message") ipp_str(b, IPP_T_TEXT, "printer-state-message", c->message);
    W("printer-state-change-time") ipp_int(b, IPP_T_INTEGER, "printer-state-change-time", (int)started);
    W("printer-up-time") ipp_int(b, IPP_T_INTEGER, "printer-up-time", (int)clock_time());
    W("printer-is-accepting-jobs") ipp_int(b, IPP_T_BOOLEAN, "printer-is-accepting-jobs", 1);
    W("printer-is-shared") ipp_int(b, IPP_T_BOOLEAN, "printer-is-shared", 0);
    W("printer-is-temporary") ipp_int(b, IPP_T_BOOLEAN, "printer-is-temporary", 0);
    W("printer-type") ipp_int(b, IPP_T_ENUM, "printer-type", printer_type(p, c));
    W("queued-job-count") ipp_int(b, IPP_T_INTEGER, "queued-job-count", queued(p->name));
    W("printer-more-info") { ksnprintf(t, sizeof t, "http://localhost:%d/printers/%s", port, p->name); ipp_str(b, IPP_T_URI, "printer-more-info", t); }
    W("auth-info-required") ipp_str(b, IPP_T_KEYWORD, "auth-info-required", "none");
    W("charset-configured") ipp_str(b, IPP_T_CHARSET, "charset-configured", "utf-8");
    W("charset-supported") ipp_str(b, IPP_T_CHARSET, "charset-supported", "utf-8");
    W("natural-language-configured") ipp_str(b, IPP_T_LANGUAGE, "natural-language-configured", "en");
    W("generated-natural-language-supported") ipp_str(b, IPP_T_LANGUAGE, "generated-natural-language-supported", "en");
    W("ipp-versions-supported") words_attr(b, IPP_T_KEYWORD, "ipp-versions-supported", "1.0 1.1 2.0");
    W("operations-supported") {
        static const int ops[] = { OP_PRINT_JOB, OP_VALIDATE_JOB, OP_CREATE_JOB, OP_SEND_DOCUMENT, OP_CANCEL_JOB, OP_GET_JOB_ATTRS, OP_GET_JOBS,
                                   OP_GET_PRINTER_ATTRS, OP_PURGE_JOBS, OP_CANCEL_JOBS, OP_CANCEL_MY_JOBS, OP_CLOSE_JOB, OP_CUPS_GET_DEFAULT, OP_CUPS_GET_PRINTERS, OP_CUPS_GET_PPD };
        for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++) ipp_int(b, IPP_T_ENUM, i ? 0 : "operations-supported", ops[i]);
    }
    W("multiple-document-jobs-supported") ipp_int(b, IPP_T_BOOLEAN, "multiple-document-jobs-supported", 1);
    W("multiple-operation-time-out") ipp_int(b, IPP_T_INTEGER, "multiple-operation-time-out", 900);
    W("multiple-document-handling-supported") words_attr(b, IPP_T_KEYWORD, "multiple-document-handling-supported", "separate-documents-uncollated-copies separate-documents-collated-copies");
    W("document-format-default") ipp_str(b, IPP_T_MIME, "document-format-default", "application/octet-stream");
    W("document-format-supported") words_attr(b, IPP_T_MIME, "document-format-supported", "application/octet-stream application/pdf image/jpeg image/png image/gif image/bmp text/plain");
    W("pdl-override-supported") ipp_str(b, IPP_T_KEYWORD, "pdl-override-supported", "attempted");
    W("compression-supported") ipp_str(b, IPP_T_KEYWORD, "compression-supported", "none");
    W("job-sheets-default") { ipp_str(b, IPP_T_NAME, "job-sheets-default", "none"); ipp_str(b, IPP_T_NAME, 0, "none"); }
    W("job-sheets-supported") ipp_str(b, IPP_T_NAME, "job-sheets-supported", "none");
    W("copies-default") ipp_int(b, IPP_T_INTEGER, "copies-default", 1);
    W("copies-supported") ipp_range(b, "copies-supported", 1, 999);
    W("page-ranges-supported") ipp_int(b, IPP_T_BOOLEAN, "page-ranges-supported", 1);
    W("number-up-default") ipp_int(b, IPP_T_INTEGER, "number-up-default", 1);
    W("number-up-supported") ipp_int(b, IPP_T_INTEGER, "number-up-supported", 1);
    W("orientation-requested-supported") for (int o = 3; o <= 6; o++) ipp_int(b, IPP_T_ENUM, o == 3 ? "orientation-requested-supported" : 0, o);
    W("orientation-requested-default") ipp_int(b, IPP_T_ENUM, "orientation-requested-default", 3);
    W("sides-default") ipp_str(b, IPP_T_KEYWORD, "sides-default", p->sides[0] && c->duplex ? p->sides : "one-sided");
    W("sides-supported") words_attr(b, IPP_T_KEYWORD, "sides-supported", c->duplex ? "one-sided two-sided-long-edge two-sided-short-edge" : "one-sided");
    W("print-color-mode-default") ipp_str(b, IPP_T_KEYWORD, "print-color-mode-default", c->color && !p->mono ? "color" : "monochrome");
    W("print-color-mode-supported") words_attr(b, IPP_T_KEYWORD, "print-color-mode-supported", c->color ? "monochrome color" : "monochrome");
    W("output-mode-default") ipp_str(b, IPP_T_KEYWORD, "output-mode-default", c->color && !p->mono ? "color" : "monochrome");
    W("output-mode-supported") words_attr(b, IPP_T_KEYWORD, "output-mode-supported", c->color ? "monochrome color" : "monochrome");
    W("color-supported") ipp_int(b, IPP_T_BOOLEAN, "color-supported", c->color);
    const char *md = p->media[0] && strstr(c->media, p->media) ? p->media : c->media_default;
    W("media-default") ipp_str(b, IPP_T_KEYWORD, "media-default", md);
    W("media-ready") ipp_str(b, IPP_T_KEYWORD, "media-ready", md);
    W("media-supported") words_attr(b, IPP_T_KEYWORD, "media-supported", c->media);
    W("media-col-supported") words_attr(b, IPP_T_KEYWORD, "media-col-supported", "media-size media-bottom-margin media-left-margin media-right-margin media-top-margin media-size-name");
    W("media-bottom-margin-supported") ipp_int(b, IPP_T_INTEGER, "media-bottom-margin-supported", margin);
    W("media-left-margin-supported") ipp_int(b, IPP_T_INTEGER, "media-left-margin-supported", margin);
    W("media-right-margin-supported") ipp_int(b, IPP_T_INTEGER, "media-right-margin-supported", margin);
    W("media-top-margin-supported") ipp_int(b, IPP_T_INTEGER, "media-top-margin-supported", margin);
    W("media-col-default") media_col(b, "media-col-default", md, margin);
    W("media-col-ready") media_col(b, "media-col-ready", md, margin);
    W("media-col-database") {
        char all[600];
        int k = 0;
        strlcpy(all, c->media, sizeof all);
        for (char *s = all, *e; s && *s; s = e) {
            e = strchr(s, ' ');
            if (e) *e++ = 0;
            int w, h;
            if (*s && !pr_media_size(s, &w, &h)) media_col(b, k++ ? "" : "media-col-database", s, margin);
        }
    }
    W("printer-resolution-default") {                         /* resolution: x, y (4 bytes each), units 3 (dots per inch) */
        int dpi = c->nres ? c->res[0] : 300;
        pb_u8(b, IPP_T_RESOLUTION); pb_be16(b, 26); pb_str(b, "printer-resolution-default");
        pb_be16(b, 9); pb_be32(b, (uint32_t)dpi); pb_be32(b, (uint32_t)dpi); pb_u8(b, 3);
    }
    W("marker-names") for (int i = 0; i < c->nmk; i++) ipp_str(b, IPP_T_NAME, i ? 0 : "marker-names", c->mk[i].name);
    W("marker-colors") for (int i = 0; i < c->nmk; i++) ipp_str(b, IPP_T_NAME, i ? 0 : "marker-colors", c->mk[i].color[0] ? c->mk[i].color : "none");
    W("marker-types") for (int i = 0; i < c->nmk; i++) ipp_str(b, IPP_T_KEYWORD, i ? 0 : "marker-types", c->mk[i].type[0] ? c->mk[i].type : "ink-cartridge");
    W("marker-levels") for (int i = 0; i < c->nmk; i++) ipp_int(b, IPP_T_INTEGER, i ? 0 : "marker-levels", c->mk[i].level);
#undef W
}
static void job_attrs(struct pb *b, const struct req *q, const struct sjob *j)
{
    char t[220];
#define W(n) if (wants(q, n))
    W("job-id") ipp_int(b, IPP_T_INTEGER, "job-id", j->id);
    W("job-uri") { ksnprintf(t, sizeof t, "ipp://localhost:%d/jobs/%d", port, j->id); ipp_str(b, IPP_T_URI, "job-uri", t); }
    W("job-printer-uri") { printer_uri(t, sizeof t, j->printer); ipp_str(b, IPP_T_URI, "job-printer-uri", t); }
    W("job-state") ipp_int(b, IPP_T_ENUM, "job-state", j->state);
    W("job-state-reasons") ipp_str(b, IPP_T_KEYWORD, "job-state-reasons", j->reasons[0] ? j->reasons : j->ready ? "none" : "job-incoming");
    W("job-state-message") ipp_str(b, IPP_T_TEXT, "job-state-message", j->message);
    W("job-name") ipp_str(b, IPP_T_NAME, "job-name", j->name[0] ? j->name : "untitled");
    W("job-originating-user-name") ipp_str(b, IPP_T_NAME, "job-originating-user-name", j->user[0] ? j->user : "devios");
    W("job-printer-up-time") ipp_int(b, IPP_T_INTEGER, "job-printer-up-time", (int)clock_time());
    W("time-at-creation") ipp_int(b, IPP_T_INTEGER, "time-at-creation", (int)j->created);
    W("time-at-processing") ipp_int(b, IPP_T_INTEGER, "time-at-processing", (int)j->processing);
    W("time-at-completed") ipp_int(b, IPP_T_INTEGER, "time-at-completed", (int)j->completed);
    W("job-k-octets") ipp_int(b, IPP_T_INTEGER, "job-k-octets", (int)((j->octets + 1023) / 1024));
    W("copies") ipp_int(b, IPP_T_INTEGER, "copies", j->o.copies);
    W("number-of-documents") ipp_int(b, IPP_T_INTEGER, "number-of-documents", j->ndocs);
#undef W
}

/* the printer a request is for: printer-uri's /printers/NAME (job-uri's job: its printer); "" the default */
static int req_printer(const struct req *q, struct sprn *p)
{
    char uri[300];
    str_attr(&q->m, "printer-uri", uri, sizeof uri);
    const char *s = strstr(uri, "/printers/");
    if (!s) s = strstr(uri, "/classes/");
    char name[64] = "";
    if (s) {
        s = strchr(s + 1, '/') + 1;
        size_t l = span_not(s, "/?");
        if (l >= sizeof name) l = sizeof name - 1;
        memcpy(name, s, l);
        name[l] = 0;
    }
    if (!name[0]) str_attr(&q->m, "printer-name", name, sizeof name);
    return printer_by_name(name, p);
}
static int req_job_id(const struct req *q)
{
    const struct ipp_attr *a = ipp_find(&q->m, IPP_G_OP, "job-id", 0);
    if (a) return ipp_aint(a);
    char uri[200];
    str_attr(&q->m, "job-uri", uri, sizeof uri);
    const char *s = strstr(uri, "/jobs/");
    return s ? (int)kstrtol(s + 6, 0, 10) : 0;
}

/* the job's options from the request (IPP's names, lp's, and GTK's PPD choices), over the printer's own settings */
static void read_opts(const struct req *q, const struct sprn *p, const struct pr_caps *c, struct pr_opts *o)
{
    memset(o, 0, sizeof *o);
    o->copies = 1;
    o->wait = 1;
    strlcpy(o->media, p->media, sizeof o->media);
    if (p->sides[0]) o->sides = !strcmp(p->sides, "one-sided") ? 1 : !strcmp(p->sides, "two-sided-short-edge") ? 3 : 2;
    o->mono = p->mono;
    char v[120];
    for (int i = 0; i < q->m.n; i++) {
        const struct ipp_attr *a = &q->m.a[i];
        if (a->depth || !a->nlen || (a->group != IPP_G_JOB && a->group != IPP_G_OP)) continue;
        char name[48];
        int nl = a->nlen < (int)sizeof name - 1 ? a->nlen : (int)sizeof name - 1;
        memcpy(name, a->name, (size_t)nl);
        name[nl] = 0;
        ipp_astr(a, v, sizeof v);
        if (!strcmp(name, "copies")) { int n = a->tag == IPP_T_INTEGER ? ipp_aint(a) : (int)kstrtol(v, 0, 10); if (n >= 1 && n <= 999) o->copies = n; }
        else if (!strcmp(name, "page-ranges")) {
            char s[40] = "";
            for (int j = i; j < q->m.n; j++) {
                const struct ipp_attr *x = &q->m.a[j];
                if (j > i && (x->nlen || x->depth)) break;
                char r[24];
                if (x->tag == IPP_T_RANGE && x->vlen == 8) {
                    int lo = ipp_aint(x), hi = (int)((uint32_t)x->v[4] << 24 | (uint32_t)x->v[5] << 16 | (uint32_t)x->v[6] << 8 | x->v[7]);
                    if (lo < 1 || hi < lo) continue;
                    if (hi > 9999) hi = 9999;
                    ksnprintf(r, sizeof r, lo == hi ? "%s%d" : "%s%d-%d", s[0] ? "," : "", lo, hi);
                } else { ipp_astr(x, r + 1, sizeof r - 1); r[0] = ','; if (!s[0]) memmove(r, r + 1, strlen(r)); }
                strlcat(s, r, sizeof s);
            }
            if (s[0] && pr_pages_valid(s)) strlcpy(o->pages, s, sizeof o->pages);
        }
        else if (!strcmp(name, "sides")) o->sides = !strcmp(v, "one-sided") ? 1 : !strcmp(v, "two-sided-short-edge") ? 3 : !strcmp(v, "two-sided-long-edge") ? 2 : o->sides;
        else if (!strcmp(name, "Duplex")) o->sides = !strcmp(v, "None") ? 1 : !strcmp(v, "DuplexTumble") ? 3 : !strcmp(v, "DuplexNoTumble") ? 2 : o->sides;
        else if (!strcmp(name, "print-color-mode") || !strcmp(name, "output-mode")) o->mono = strcmp(v, "color") ? 1 : 0;
        else if (!strcmp(name, "ColorModel")) o->mono = !strcasecmp(v, "Gray") || !strcasecmp(v, "Black") || !strcasecmp(v, "KGray") ? 1 : 0;
        else if (!strcmp(name, "media") || !strcmp(name, "PageSize") || !strcmp(name, "PageRegion")) {
            char m[64];
            if (media_from(v, m, sizeof m)) strlcpy(o->media, m, sizeof o->media);
        }
        else if (!strcmp(name, "media-col")) {
            int w = 0, h = 0;
            for (int j = i + 1; j < q->m.n && q->m.a[j].depth; j++) {
                const struct ipp_attr *x = &q->m.a[j];
                if (x->tag != IPP_T_MEMBER || j + 1 >= q->m.n) continue;
                char mn[32];
                ipp_astr(x, mn, sizeof mn);
                if (!strcmp(mn, "x-dimension")) w = ipp_aint(&q->m.a[j + 1]);
                if (!strcmp(mn, "y-dimension")) h = ipp_aint(&q->m.a[j + 1]);
                if (!strcmp(mn, "media-size-name")) { char m[64]; ipp_astr(&q->m.a[j + 1], m, sizeof m); media_from(m, o->media, sizeof o->media); }
            }
            if (w > 0 && h > 0) media_by_size(c, w, h, o->media, sizeof o->media);
        }
    }
    if (o->sides >= 2 && !c->duplex) o->sides = 1;
    if (!c->color) o->mono = 0;                                /* a black and white printer: nothing to choose */
}

/* a document of the request into the spool folder: 0, or an IPP status */
static int take_document(struct req *q, struct sjob *j, char *msg, size_t mcap)
{
    const uint8_t *d = q->body + q->m.data;
    size_t n = q->n > q->m.data ? q->n - q->m.data : 0;
    char fmt[80];
    str_attr(&q->m, "document-format", fmt, sizeof fmt);
    int kind = doc_kind(d, n > 4096 ? 4096 : n);
    if (kind == DOC_UNKNOWN || kind == DOC_PWG) {
        ksnprintf(msg, mcap, "DeviOS prints PDF, text, JPEG, PNG, GIF and BMP documents (this one: %s)", fmt[0] ? fmt : "unknown");
        return ST_FORMAT;
    }
    if (j->ndocs >= SRV_DOCS) { ksnprintf(msg, mcap, "too many documents in one job"); return ST_NOT_POSSIBLE; }
    char path[240];
    ksnprintf(path, sizeof path, "%s/job-%d-%d", spool, j->id, j->ndocs + 1);
    int fd = dv_open(path, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    if (fd < 0) { ksnprintf(msg, mcap, "the spool folder can't be written"); return ST_INTERNAL; }
    long w = n ? dv_write(fd, d, n) : 0;
    dv_close(fd);
    if (w != (long)n) { vfs_unlink(path); ksnprintf(msg, mcap, "the spool folder is full"); return ST_INTERNAL; }
    strlcpy(j->docs[j->ndocs++], path, sizeof j->docs[0]);
    j->octets += n;
    return 0;
}

static void op_print(struct req *q, struct pb *b, int create, int validate)
{
    struct sprn p;
    if (req_printer(q, &p)) { answer_begin(b, q, ST_NOT_FOUND); status_message(b, "No such printer"); return; }
    struct pr_caps *c = kzalloc(sizeof *c);
    if (!c) { answer_begin(b, q, ST_INTERNAL); return; }
    printer_caps(&p, c);
    struct pr_opts o;
    read_opts(q, &p, c, &o);
    kmfree(c);
    if (validate) { answer_begin(b, q, ST_OK); return; }
    char msg[160] = "";
    dv_mutex_lock(&lk);
    struct sjob *j = job_new();
    if (!j) { dv_mutex_unlock(&lk); answer_begin(b, q, ST_NOT_POSSIBLE); status_message(b, "Too many jobs"); return; }
    strlcpy(j->printer, p.name, sizeof j->printer);
    strlcpy(j->uri, p.uri, sizeof j->uri);
    str_attr(&q->m, "job-name", j->name, sizeof j->name);
    str_attr(&q->m, "requesting-user-name", j->user, sizeof j->user);
    j->o = o;
    int st = 0;
    if (!create) {
        st = take_document(q, j, msg, sizeof msg);
        if (st) { j->state = JS_ABORTED; strlcpy(j->reasons, "document-format-error", sizeof j->reasons); }
        else j->ready = 1;
    } else strlcpy(j->reasons, "job-incoming", sizeof j->reasons);
    struct sjob copy = *j;
    dv_mutex_unlock(&lk);
    if (st) { answer_begin(b, q, st); status_message(b, msg); return; }
    if (!create) { work++; dv_futex_wake(&work, 1); }
    answer_begin(b, q, ST_OK);
    ipp_group(b, IPP_G_JOB);
    char t[200];
    ipp_int(b, IPP_T_INTEGER, "job-id", copy.id);
    ksnprintf(t, sizeof t, "ipp://localhost:%d/jobs/%d", port, copy.id);
    ipp_str(b, IPP_T_URI, "job-uri", t);
    ipp_int(b, IPP_T_ENUM, "job-state", copy.state);
    ipp_str(b, IPP_T_KEYWORD, "job-state-reasons", copy.ready ? "none" : "job-incoming");
}
static void op_send_document(struct req *q, struct pb *b, int close_only)
{
    int id = req_job_id(q);
    const struct ipp_attr *la = ipp_find(&q->m, IPP_G_OP, "last-document", 0);
    int last = close_only || !la || ipp_aint(la);
    char msg[160] = "";
    dv_mutex_lock(&lk);
    struct sjob *j = job_find(id);
    int st = !j ? ST_NOT_FOUND : j->ready || j->state != JS_PENDING ? ST_NOT_POSSIBLE : 0;
    if (!st && !close_only && q->n > q->m.data) {
        st = take_document(q, j, msg, sizeof msg);
        if (st) { job_files_gone(j); j->state = JS_ABORTED; j->completed = clock_time(); strlcpy(j->reasons, "document-format-error", sizeof j->reasons); }
    }
    if (j && !st && last) {
        if (j->ndocs) { j->ready = 1; j->reasons[0] = 0; }
        else { j->state = JS_ABORTED; strlcpy(j->reasons, "aborted-by-system", sizeof j->reasons); strlcpy(j->message, "no document", sizeof j->message); }
    }
    struct sjob copy;
    if (j) copy = *j;
    dv_mutex_unlock(&lk);
    if (st) { answer_begin(b, q, st); status_message(b, st == ST_NOT_FOUND ? "No such job" : msg[0] ? msg : "The job takes no more documents"); return; }
    if (last) { work++; dv_futex_wake(&work, 1); }
    answer_begin(b, q, ST_OK);
    ipp_group(b, IPP_G_JOB);
    q->want[0] = 0;
    job_attrs(b, q, &copy);
}
static void cancel_one(struct sjob *j)                          /* under lk */
{
    if (j->state >= JS_CANCELED) return;
    j->cancel = 1;
    if (j->state == JS_PENDING || j->state == JS_HELD) {
        job_files_gone(j);
        j->state = JS_CANCELED;
        j->completed = clock_time();
        strlcpy(j->reasons, "job-canceled-by-user", sizeof j->reasons);
        klog(KLOG_INFO, "print: served job %d on %s canceled", j->id, j->printer);
    } else dv_futex_wake(&j->cancel, 1);                       /* the worker cancels it at the printer */
}
static void op_cancel(struct req *q, struct pb *b, int purge)        /* purge: every job (of the printer named) */
{
    char uri[300], pn[64] = "";
    str_attr(&q->m, "printer-uri", uri, sizeof uri);
    const char *ps = strstr(uri, "/printers/");
    if (ps) strlcpy(pn, ps + 10, sizeof pn);
    dv_mutex_lock(&lk);
    int st = ST_OK;
    if (purge) { for (int i = 0; i < SRV_JOBS; i++) if (jobs[i] && (!pn[0] || !strcasecmp(pn, jobs[i]->printer))) cancel_one(jobs[i]); }
    else {
        struct sjob *j = job_find(req_job_id(q));
        st = !j ? ST_NOT_FOUND : j->state >= JS_CANCELED ? ST_NOT_POSSIBLE : ST_OK;
        if (!st) cancel_one(j);
    }
    dv_mutex_unlock(&lk);
    answer_begin(b, q, st);
    if (st) status_message(b, st == ST_NOT_FOUND ? "No such job" : "The job is finished already");
}
static void op_jobs(struct req *q, struct pb *b, int one)
{
    struct sjob *list = kmalloc(SRV_JOBS * sizeof *list);
    if (!list) { answer_begin(b, q, ST_INTERNAL); return; }
    char which[24], pn[64] = "";
    str_attr(&q->m, "which-jobs", which, sizeof which);
    const struct ipp_attr *la = ipp_find(&q->m, IPP_G_OP, "limit", 0);
    int limit = la ? ipp_aint(la) : 0, id = one ? req_job_id(q) : 0;
    char uri[300];
    str_attr(&q->m, "printer-uri", uri, sizeof uri);
    const char *s = strstr(uri, "/printers/");
    if (s) strlcpy(pn, s + 10, sizeof pn);
    int n = 0;
    dv_mutex_lock(&lk);
    for (int i = 0; i < SRV_JOBS; i++) {
        struct sjob *j = jobs[i];
        if (!j) continue;
        if (one) { if (j->id == id) list[n++] = *j; continue; }
        int done = j->state >= JS_CANCELED;
        if (!strcmp(which, "completed") ? !done : strcmp(which, "all") ? done : 0) continue;
        if (pn[0] && strcasecmp(pn, j->printer)) continue;
        list[n++] = *j;
    }
    dv_mutex_unlock(&lk);
    if (one && !n) { kmfree(list); answer_begin(b, q, ST_NOT_FOUND); status_message(b, "No such job"); return; }
    for (int a = 0; a < n; a++) for (int k = a + 1; k < n; k++) if (list[k].id < list[a].id) { struct sjob t = list[a]; list[a] = list[k]; list[k] = t; }
    answer_begin(b, q, ST_OK);
    if (!q->want[0] && !one) strlcpy(q->want, "\njob-id\njob-uri\n", sizeof q->want);     /* RFC 8011: those two by default */
    for (int a = 0; a < n && (!limit || a < limit); a++) { ipp_group(b, IPP_G_JOB); job_attrs(b, q, &list[a]); }
    kmfree(list);
}
static void op_printers(struct req *q, struct pb *b, int which)       /* 0 Get-Printer-Attributes, 1 CUPS-Get-Default, 2 CUPS-Get-Printers */
{
    struct sprn p[PR_MAX];
    int n = 0, start = 0;
    if (which == 0) { n = !req_printer(q, &p[0]); }
    else n = printers(p, PR_MAX);
    if (which == 1 && n > 1) n = 1;                             /* the default is first */
    if (!n) { answer_begin(b, q, ST_NOT_FOUND); status_message(b, which == 0 ? "No such printer" : "No printers"); return; }
    const struct ipp_attr *ta = ipp_find(&q->m, IPP_G_OP, "printer-type", 0), *ma = ipp_find(&q->m, IPP_G_OP, "printer-type-mask", 0);
    const struct ipp_attr *la = ipp_find(&q->m, IPP_G_OP, "limit", 0);
    char first[64];
    str_attr(&q->m, "first-printer-name", first, sizeof first);
    int limit = la ? ipp_aint(la) : 0, sent = 0;
    if (first[0]) for (int i = 0; i < n; i++) if (!strcasecmp(p[i].name, first)) start = i;
    struct pr_caps *c = kzalloc(sizeof *c);
    if (!c) { answer_begin(b, q, ST_INTERNAL); return; }
    answer_begin(b, q, ST_OK);
    for (int i = start; i < n && (!limit || sent < limit); i++) {
        printer_caps(&p[i], c);
        int type = printer_type(&p[i], c);
        if (which == 2 && ma && (type & ipp_aint(ma)) != (ta ? ipp_aint(ta) : 0)) continue;
        ipp_group(b, IPP_G_PRINTER);
        dv_mutex_lock(&lk);
        printer_attrs(b, q, &p[i], c, i);
        dv_mutex_unlock(&lk);
        sent++;
    }
    kmfree(c);
}

/* ------------------------------------------------------------ the PPD (GTK's print dialog asks for one) */
static void ppd_text(struct pb *o, const struct sprn *p, const struct pr_caps *c)
{
    const char *model = c->model[0] ? c->model : p->info[0] ? p->info : p->name;
    char m[100];
    int k = 0;
    for (const char *s = model; *s && k < (int)sizeof m - 1; s++) m[k++] = *s == '"' ? '\'' : (*s < 0x20 || *s > 0x7e) ? ' ' : *s;
    m[k] = 0;
    const char *md = p->media[0] && strstr(c->media, p->media) ? p->media : c->media_default;
    pb_fmt(o, "*PPD-Adobe: \"4.3\"\n*%% DeviOS dv-print: driverless, the printer's own answers (docs/printing.md)\n"
              "*FormatVersion: \"4.3\"\n*FileVersion: \"1.0\"\n*LanguageVersion: English\n*LanguageEncoding: ISOLatin1\n"
              "*PCFileName: \"DVPRINT.PPD\"\n*Manufacturer: \"DeviOS\"\n*Product: \"(dv-print)\"\n*ModelName: \"%s\"\n"
              "*ShortNickName: \"dv-print\"\n*NickName: \"%s, driverless (dv-print)\"\n*PSVersion: \"(3010.000) 0\"\n*LanguageLevel: \"3\"\n"
              "*ColorDevice: %s\n*DefaultColorSpace: %s\n*FileSystem: False\n*Throughput: \"1\"\n*LandscapeOrientation: Plus90\n"
              "*TTRasterizer: Type42\n*cupsVersion: 2.4\n*cupsLanguages: \"en\"\n*cupsFilter2: \"application/pdf application/pdf 0 -\"\n",
           m, m, c->color ? "True" : "False", c->color ? "RGB" : "Gray");
    static const char *const kinds[] = { "PageSize", "PageRegion" };
    for (int kd = 0; kd < 2; kd++) {
        pb_fmt(o, "*OpenUI *%s/Media Size: PickOne\n*OrderDependency: 10 AnySetup *%s\n*Default%s: %s\n", kinds[kd], kinds[kd], kinds[kd], ppd_name(md));
        char all[600];
        strlcpy(all, c->media, sizeof all);
        for (char *s = all, *e; s && *s; s = e) {
            e = strchr(s, ' ');
            if (e) *e++ = 0;
            int w, h;
            if (!*s || strlen(ppd_name(s)) > 40 || pr_media_size(s, &w, &h)) continue;
            int wp = (int)((long)w * 72 / 2540), hp = (int)((long)h * 72 / 2540);
            pb_fmt(o, "*%s %s/%s: \"<</PageSize[%d %d]/ImagingBBox null>>setpagedevice\"\n", kinds[kd], ppd_name(s), paper_label(s), wp, hp);
        }
        pb_fmt(o, "*CloseUI: *%s\n", kinds[kd]);
    }
    pb_fmt(o, "*DefaultImageableArea: %s\n*DefaultPaperDimension: %s\n", ppd_name(md), ppd_name(md));
    for (int pass = 0; pass < 2; pass++) {
        char all[600];
        strlcpy(all, c->media, sizeof all);
        for (char *s = all, *e; s && *s; s = e) {
            e = strchr(s, ' ');
            if (e) *e++ = 0;
            int w, h;
            if (!*s || strlen(ppd_name(s)) > 40 || pr_media_size(s, &w, &h)) continue;
            int wp = (int)((long)w * 72 / 2540), hp = (int)((long)h * 72 / 2540), mg = 9;     /* 3 mm in points, rounded up */
            if (!pass) pb_fmt(o, "*ImageableArea %s/%s: \"%d %d %d %d\"\n", ppd_name(s), paper_label(s), mg, mg, wp - mg, hp - mg);
            else pb_fmt(o, "*PaperDimension %s/%s: \"%d %d\"\n", ppd_name(s), paper_label(s), wp, hp);
        }
    }
    if (c->duplex) {
        const char *ds = p->sides[0] ? p->sides : "one-sided";
        pb_fmt(o, "*OpenUI *Duplex/2-Sided Printing: PickOne\n*OrderDependency: 10 AnySetup *Duplex\n*DefaultDuplex: %s\n"
                  "*Duplex None/Off: \"<</Duplex false>>setpagedevice\"\n"
                  "*Duplex DuplexNoTumble/Long-Edge (Portrait): \"<</Duplex true/Tumble false>>setpagedevice\"\n"
                  "*Duplex DuplexTumble/Short-Edge (Landscape): \"<</Duplex true/Tumble true>>setpagedevice\"\n*CloseUI: *Duplex\n",
               !strcmp(ds, "two-sided-long-edge") ? "DuplexNoTumble" : !strcmp(ds, "two-sided-short-edge") ? "DuplexTumble" : "None");
    }
    if (c->color)
        pb_fmt(o, "*OpenUI *ColorModel/Color Mode: PickOne\n*OrderDependency: 10 AnySetup *ColorModel\n*DefaultColorModel: %s\n"
                  "*ColorModel Gray/Grayscale: \"<</cupsColorSpace 18/cupsBitsPerColor 8/cupsColorOrder 0/cupsCompression 0>>setpagedevice\"\n"
                  "*ColorModel RGB/Color: \"<</cupsColorSpace 19/cupsBitsPerColor 8/cupsColorOrder 0/cupsCompression 0>>setpagedevice\"\n"
                  "*CloseUI: *ColorModel\n", p->mono ? "Gray" : "RGB");
    pb_fmt(o, "*DefaultFont: Courier\n*Font Courier: Standard \"(002.004S)\" Standard ROM\n");
}
static void op_get_ppd(struct req *q, struct pb *b)
{
    struct sprn p;
    char name[64];
    str_attr(&q->m, "ppd-name", name, sizeof name);
    int r = name[0] ? printer_by_name(name, &p) : req_printer(q, &p);
    if (r) { answer_begin(b, q, ST_NOT_FOUND); status_message(b, "No such printer"); return; }
    struct pr_caps *c = kzalloc(sizeof *c);
    if (!c) { answer_begin(b, q, ST_INTERNAL); return; }
    printer_caps(&p, c);
    answer_begin(b, q, ST_OK);
    ipp_end(b);
    ppd_text(b, &p, c);
    kmfree(c);
}

/* one IPP request into its answer (b) */
static void ipp_request(struct req *q, struct pb *b)
{
    if (ipp_parse(q->body, q->n, &q->m)) {
        memset(&q->m, 0, sizeof q->m);
        q->version = 0x0200;
        answer_begin(b, q, ST_BAD_REQUEST);
        ipp_end(b);
        return;
    }
    q->op = q->m.status;
    q->version = q->m.version;
    read_wants(q);
    if (trace) {                                               /* $DV_PRINT_TRACE: the operation and its attributes' names (never values) */
        char t[1500];
        ksnprintf(t, sizeof t, "op 0x%04x v%d.%d:", q->op, q->version >> 8, q->version & 255);
        for (int i = 0; i < q->m.n; i++)
            if (q->m.a[i].nlen && !q->m.a[i].depth && strlen(t) + (size_t)q->m.a[i].nlen + 4 < sizeof t) {
                size_t l = strlen(t);
                ksnprintf(t + l, sizeof t - l, " %c:%.*s", "?ojepu"[q->m.a[i].group < 6 ? q->m.a[i].group : 0], q->m.a[i].nlen, q->m.a[i].name);
            }
        pr_say(2, "%s; %lu bytes of document\n", t, (unsigned long)(q->n > q->m.data ? q->n - q->m.data : 0));
    }
    switch (q->op) {
    case OP_PRINT_JOB:          op_print(q, b, 0, 0); break;
    case OP_VALIDATE_JOB:       op_print(q, b, 0, 1); break;
    case OP_CREATE_JOB:         op_print(q, b, 1, 0); break;
    case OP_SEND_DOCUMENT:      op_send_document(q, b, 0); break;
    case OP_CLOSE_JOB:          op_send_document(q, b, 1); break;
    case OP_CANCEL_JOB:         op_cancel(q, b, 0); break;
    case OP_PURGE_JOBS: case OP_CANCEL_JOBS: case OP_CANCEL_MY_JOBS: op_cancel(q, b, 1); break;
    case OP_GET_JOB_ATTRS:      op_jobs(q, b, 1); break;
    case OP_GET_JOBS:           op_jobs(q, b, 0); break;
    case OP_GET_PRINTER_ATTRS:  op_printers(q, b, 0); break;
    case OP_CUPS_GET_DEFAULT:   op_printers(q, b, 1); break;
    case OP_CUPS_GET_PRINTERS:  op_printers(q, b, 2); break;
    case OP_CUPS_GET_PPD:       op_get_ppd(q, b); ipp_free(&q->m); return;     /* ends itself (the PPD follows) */
    case OP_CUPS_GET_CLASSES:   answer_begin(b, q, ST_NOT_FOUND); status_message(b, "No classes"); break;
    default:                    answer_begin(b, q, ST_OP_NOT_SUPPORTED); status_message(b, "Not supported by DeviOS's print service"); break;
    }
    ipp_end(b);
    ipp_free(&q->m);
}

/* ------------------------------------------------------------ HTTP */
struct hconn { int s; uint8_t *buf; size_t n, cap; };
static int h_fill(struct hconn *h, uint32_t ms)
{
    if (h->n == h->cap) {
        size_t nc = h->cap * 2;
        uint8_t *x = krealloc(h->buf, nc);
        if (!x) return -ENOMEM;
        h->buf = x; h->cap = nc;
    }
    ssize_t r = net_recv(h->s, h->buf + h->n, h->cap - h->n, 0, ms);
    if (r <= 0) return r ? (int)r : -ECONNRESET;
    h->n += (size_t)r;
    return 0;
}
static void h_drop(struct hconn *h, size_t k) { memmove(h->buf, h->buf + k, h->n - k); h->n -= k; }
static int h_send(int s, const char *status, const char *type, const void *body, size_t n, int keep)
{
    char hd[300];
    int l = ksnprintf(hd, sizeof hd, "HTTP/1.1 %s\r\nServer: DeviOS dv-print\r\nContent-Type: %s\r\nContent-Length: %lu\r\nConnection: %s\r\n\r\n",
                      status, type, (unsigned long)n, keep ? "Keep-Alive" : "close");
    if (net_send(s, hd, (size_t)l, 0) != l) return -EIO;
    if (n && net_send(s, body, n, 0) != (ssize_t)n) return -EIO;
    return 0;
}
static const char *hdr(const char *h, const char *name)
{
    size_t l = strlen(name);
    for (const char *p = h; (p = strchr(p, '\n')); ) {
        p++;
        if (!strncasecmp(p, name, l) && p[l] == ':') { p += l + 1; while (*p == ' ' || *p == '\t') p++; return p; }
    }
    return 0;
}
/* the body: Content-Length or chunked, into body.  0, -errno */
static int read_body(struct hconn *h, const char *head, struct pb *body)
{
    const char *te = hdr(head, "Transfer-Encoding"), *cl = hdr(head, "Content-Length");
    if (te && !strncasecmp(te, "chunked", 7)) {
        for (;;) {
            char *nl;
            while (!(nl = memchr(h->buf, '\n', h->n))) { if (h->n > 1024) return -EPROTO; int r = h_fill(h, SRV_IDLE_MS); if (r) return r; }
            size_t len = 0;
            for (const uint8_t *p = h->buf; k_isxdigit(*p); p++) len = len * 16 + (size_t)(k_isdigit(*p) ? *p - '0' : (*p | 32) - 'a' + 10);
            h_drop(h, (size_t)((uint8_t *)nl - h->buf) + 1);
            if (body->n + len > SRV_BODY_MAX) return -EFBIG;
            if (!len) {                                         /* the trailer, to its empty line */
                for (;;) {
                    while (!(nl = memchr(h->buf, '\n', h->n))) { int r = h_fill(h, SRV_IDLE_MS); if (r) return r; }
                    size_t ll = (size_t)((uint8_t *)nl - h->buf) + 1;
                    h_drop(h, ll);
                    if (ll <= 2) return 0;
                }
            }
            while (h->n < len + 2) { int r = h_fill(h, SRV_IDLE_MS); if (r) return r; }
            pb_put(body, h->buf, len);
            if (body->bad) return -ENOMEM;
            h_drop(h, len + 2);
        }
    }
    size_t len = cl ? (size_t)kstrtol(cl, 0, 10) : 0;
    if (len > SRV_BODY_MAX) return -EFBIG;
    while (len) {
        if (!h->n) { int r = h_fill(h, SRV_IDLE_MS); if (r) return r; }
        size_t k = h->n < len ? h->n : len;
        pb_put(body, h->buf, k);
        if (body->bad) return -ENOMEM;
        h_drop(h, k);
        len -= k;
    }
    return 0;
}
static int nconns;
static void conns_add(int d) { dv_mutex_lock(&lk); nconns += d; dv_mutex_unlock(&lk); }
static char *head_end(struct hconn *h)
{
    for (size_t i = 0; i + 4 <= h->n; i++) if (!memcmp(h->buf + i, "\r\n\r\n", 4)) return (char *)h->buf + i;
    return 0;
}
static void conn_thread(void *arg)
{
    struct hconn h = { (int)(long)arg, kmalloc(65536), 0, 65536 };
    char *head = kmalloc(16384);
    while (h.buf && head) {
        char *end;
        int r = 0;
        while (!(end = head_end(&h))) {
            if (h.n > 16000) { r = -EPROTO; break; }
            r = h_fill(&h, SRV_IDLE_MS);
            if (r) break;
        }
        if (r) break;
        size_t hl = (size_t)(end - (char *)h.buf) + 4;
        memcpy(head, h.buf, hl);
        head[hl] = 0;
        h_drop(&h, hl);
        char method[12] = "", path[256] = "";
        const char *sp = strchr(head, ' ');
        if (!sp) break;
        size_t ml = (size_t)(sp - head) < sizeof method - 1 ? (size_t)(sp - head) : sizeof method - 1;
        memcpy(method, head, ml);
        size_t pl = span_not(sp + 1, " \r\n");
        if (pl >= sizeof path) pl = sizeof path - 1;
        memcpy(path, sp + 1, pl);
        const char *cn = hdr(head, "Connection"), *ex = hdr(head, "Expect");
        int keep = !(cn && !strncasecmp(cn, "close", 5)) && strstr(head, "HTTP/1.1");
        if (ex && !strncasecmp(ex, "100-continue", 12)) net_send(h.s, "HTTP/1.1 100 Continue\r\n\r\n", 25, 0);
        struct pb body = { 0 };
        r = read_body(&h, head, &body);
        if (trace) pr_say(2, "%s %s\n", method, path);
        if (r) {
            if (r == -EFBIG) h_send(h.s, "413 Request Entity Too Large", "text/plain", "too big\n", 8, 0);
            pb_free(&body);
            break;
        }
        if (!strcmp(method, "POST")) {
            struct req *q = kzalloc(sizeof *q);
            struct pb out = { 0 };
            if (q) {
                q->body = body.d; q->n = body.n;
                ipp_request(q, &out);
                kmfree(q);
            }
            r = !q || out.bad ? h_send(h.s, "500 Internal Server Error", "text/plain", "", 0, 0) : h_send(h.s, "200 OK", "application/ipp", out.d, out.n, keep);
            pb_free(&out);
        } else if (!strcmp(method, "GET") || !strcmp(method, "HEAD")) {
            size_t l = strlen(path);
            struct sprn p;
            char name[64] = "";
            if (!strncmp(path, "/printers/", 10) && l > 14 && !strcmp(path + l - 4, ".ppd") && l - 14 < sizeof name) {
                memcpy(name, path + 10, l - 14);
                name[l - 14] = 0;
            }
            if (name[0] && !printer_by_name(name, &p)) {
                struct pr_caps *c = kzalloc(sizeof *c);
                struct pb out = { 0 };
                if (c) { printer_caps(&p, c); ppd_text(&out, &p, c); kmfree(c); }
                if (!strcmp(method, "HEAD")) {
                    char hd[200];
                    int n = ksnprintf(hd, sizeof hd, "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.cups-ppd\r\nContent-Length: %lu\r\n\r\n", (unsigned long)out.n);
                    r = net_send(h.s, hd, (size_t)n, 0) == n ? 0 : -EIO;
                } else r = h_send(h.s, "200 OK", "application/vnd.cups-ppd", out.d, out.n, keep);
                pb_free(&out);
            } else r = h_send(h.s, "404 Not Found", "text/plain", "Not found\n", 10, keep);
        } else if (!strcmp(method, "OPTIONS")) {
            char hd[200];
            int n = ksnprintf(hd, sizeof hd, "HTTP/1.1 200 OK\r\nAllow: GET, HEAD, OPTIONS, POST\r\nContent-Length: 0\r\n\r\n");
            r = net_send(h.s, hd, (size_t)n, 0) == n ? 0 : -EIO;
        } else r = h_send(h.s, "405 Method Not Allowed", "text/plain", "", 0, 0), keep = 0;
        pb_free(&body);
        if (r || !keep) break;
    }
    kmfree(head);
    kmfree(h.buf);
    net_close(h.s);
    conns_add(-1);
}

/* ------------------------------------------------------------ the service */
static void spool_ready(void)
{
    const char *s = dv_getenv("DV_PRINT_SPOOL");
    strlcpy(spool, s && *s ? s : "/var/spool/dv-print", sizeof spool);
    pr_rmtree(spool);                                          /* what a run before left */
    vfs_mkdir_p(spool, 0700);
}
static int same_program(const char *self, const struct vfs_stat *at_start)
{
    struct vfs_stat st;
    if (vfs_stat(self, &st)) return 0;
    return st.ino == at_start->ino && st.mtime == at_start->mtime && st.size == at_start->size;
}

int pr_serve(int argc, char **argv, int port_arg)
{
    const char *pe = dv_getenv("DV_PRINT_PORT");
    port = port_arg > 0 ? port_arg : pe && *pe ? (int)kstrtol(pe, 0, 10) : 631;
    started = clock_time();
    trace = dv_getenv("DV_PRINT_TRACE") != 0;
    int s = net_socket(NET_TCP);
    if (s < 0) { pr_say(2, "dv-print: no socket (%s)\n", kstrerror(s)); return 1; }
    int one = 1;
    dv_syscall(NR_setsockopt, s, 1 /* SOL_SOCKET */, 2 /* SO_REUSEADDR */, (long)&one, sizeof one, 0);
    int r = net_bind(s, 0x7F000001u, (uint16_t)port);
    if (!r) r = (int)dv_syscall(NR_listen, s, 32, 0, 0, 0, 0);
    if (r) {
        pr_say(2, "dv-print: 127.0.0.1:%d is taken (%s): another print service runs\n", port, kstrerror(r));
        net_close(s);
        return r == -EADDRINUSE ? 0 : 1;
    }
    spool_ready();
    klog(KLOG_INFO, "print: serving on 127.0.0.1:%d", port);
    if (dv_thread_spawn(worker, 0, 256 * 1024) < 0) { pr_say(2, "dv-print: no worker thread\n"); return 1; }
    /* a new dv-print (an update of the package) takes over: the program file changed, so it starts itself again once no job runs */
    const char *self = "/usr/bin/dv-print";
    struct vfs_stat at_start;
    int watch = argv[0] && !strcmp(argv[0], self) && !vfs_stat(self, &at_start);
    uint64_t looked = clock_ms();
    for (;;) {
        struct dv_pollfd pf = { s, DV_POLLIN, 0 };
        int pr = dv_poll(&pf, 1, 60000);
        if (watch && clock_ms() - looked >= 60000) {
            looked = clock_ms();
            int busy = 0;
            dv_mutex_lock(&lk);
            for (int i = 0; i < SRV_JOBS; i++) if (jobs[i] && jobs[i]->state < JS_CANCELED) busy = 1;
            dv_mutex_unlock(&lk);
            if (!busy && !same_program(self, &at_start)) {
                struct vfs_stat st;
                net_close(s);
                if (vfs_stat(self, &st)) { klog(KLOG_INFO, "print: the package print is gone; the print service ends"); return 0; }
                klog(KLOG_INFO, "print: a new dv-print: the print service starts again");
                dv_syscall(NR_execve, (long)self, (long)argv, (long)dv_environ, 0, 0, 0);
                return 1;
            }
        }
        if (pr <= 0) continue;
        int c = (int)dv_syscall(NR_accept4, s, 0, 0, 02000000 /* SOCK_CLOEXEC */, 0, 0);
        if (c < 0) continue;
        conns_add(1);
        if (nconns > SRV_CONNS || dv_thread_spawn(conn_thread, (void *)(long)c, 256 * 1024) < 0) { conns_add(-1); net_close(c); }
    }
    (void)argc;
}
