/* print.h -- dv-print, DeviOS's own driverless printing (package print, docs/printing.md).
 *
 *   pr_core.c    IPP, mDNS, printers.conf, DeviOS's own PDFs, PWG raster (no system calls)
 *   pr_net.c     the printer's side: IPP over HTTP (ipps with lib/net's TLS), the mDNS question on the network, the jobs
 *   pr_doc.c     a file into what the printer takes: as it is, a PDF of DeviOS's own, or PWG raster through MuPDF's mutool
 *   print.c      the command line, printers.conf
 *   pr_serve.c   `dv-print --serve`: the print service on 127.0.0.1:631 that answers like CUPS (Firefox, Thunderbird, GTK, lp)
 *   pr_dialog.c  `dv-print --dialog FILE`: the toolkit window (printer, copies, pages, sides, colour, paper; the job's progress)
 *
 * Log lines (klog, only from the window; the command line prints to its terminal): "print: dialog up", "print: job <printer> <id>
 * <state>", "print: failed <printer> (<why>)".  Never a document's name or what is in it; a printer's name may be logged. */
#ifndef PRINT_H
#define PRINT_H
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"
#include "net.h"
#include "tls.h"
#include "pr_core.h"

#define PR_CONF_PATH "/etc/devios/printers.conf"           /* $DV_PRINT_CONF instead (tests) */
#define PR_MUTOOL    "/usr/bin/mutool"                     /* $DV_PRINT_MUTOOL instead (tests); package mupdf-tools */

/* how to print */
struct pr_opts {
    int copies;                     /* 1 .. */
    char pages[40];                 /* "" all, "2-5", "1,3,5-7" */
    int sides;                      /* 0 the printer's default, 1 one-sided, 2 two-sided long edge, 3 two-sided short edge */
    int mono;                       /* 1 black and white */
    char media[64];                 /* "" the printer's default */
    int wait;                       /* follow the job until it is done */
};
/* what happens; from the thread that prints */
typedef void (*pr_progress)(void *arg, int permille, const char *words);

/* print.c */
const char *pr_conf_path(void);
int  pr_conf_load(struct pr_conf *c);                       /* 0; no file is an empty list */
int  pr_conf_save(const struct pr_conf *c);
const char *pr_mutool(void);                                /* the mutool to use, 0 when there is none */
void pr_say(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* pr_net.c */
int  pr_attrs(const char *uri, struct pr_caps *c, char *err, size_t ecap);                 /* Get-Printer-Attributes: 0, -errno */
/* Print-Job with the file at path (of mime); job: the printer's job id.  0, -errno with err in words */
int  pr_send(const char *uri, const char *path, const char *mime, const char *jobname, const struct pr_opts *o,
             const struct pr_caps *c, int raster_pages, pr_progress cb, void *arg, int *job, char *err, size_t ecap);
int  pr_job(const char *uri, int id, struct pr_job *j);                                    /* Get-Job-Attributes */
int  pr_jobs(const char *uri, struct pr_job *j, int max);                                  /* Get-Jobs (not completed): how many, -errno */
int  pr_cancel(const char *uri, int id, char *err, size_t ecap);                           /* Cancel-Job */
int  pr_find(struct pr_found *f, int max, int ms);                                         /* mDNS: how many found */
void pr_found_uri(const struct pr_found *f, char *uri, size_t cap);

/* pr_doc.c: file (or test page when file is 0) into what the printer takes, in the folder tmp; *out the path, *mime its type,
 * *pages the raster pages (0 when not raster).  0, -errno with err in words */
int  pr_prepare(const char *file, const struct pr_testinfo *test, const struct pr_caps *c, const struct pr_opts *o,
                const char *tmp, char *out, size_t ocap, const char **mime, int *pages, pr_progress cb, void *arg, char *err, size_t ecap);
int  pr_tmpdir(char *out, size_t cap);
int  pr_pages_valid(const char *sel);                       /* "", "3", "2-5", "1,4-6": 1 */
void pr_rmtree(const char *dir);

/* the whole of it: prepare, send, follow.  0, -errno with err in words */
int  pr_print(const char *printer_name, const char *uri, const char *file, const struct pr_opts *o, pr_progress cb, void *arg,
              int *job, char *err, size_t ecap);

/* pr_serve.c */
int  pr_serve(int argc, char **argv, int port);

/* pr_dialog.c */
int  pr_dialog(int argc, char **argv, const char *file);
#endif
