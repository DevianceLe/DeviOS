/* pr_core.h -- dv-print's thinking without the network or a screen (package print, docs/printing.md): IPP messages (RFC 8010/8011),
 * a printer's answers, one-shot mDNS questions and answers (RFC 6762/6763), printers.conf, the PDFs DeviOS makes itself (plain text,
 * pictures, the test page) and PWG raster (PWG 5102.4).  No system calls. */
#ifndef PR_CORE_H
#define PR_CORE_H
#ifdef PR_HOST_TEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stddef.h>
#define ksnprintf snprintf
#define kstrtol   strtol
#define kmalloc   malloc
#define krealloc  realloc
#define kmfree    free
#define kzalloc(n) calloc(1, n)
#define k_isdigit(c) ((c) >= '0' && (c) <= '9')
#define k_isalnum(c) (((c) >= '0' && (c) <= '9') || ((c) >= 'a' && (c) <= 'z') || ((c) >= 'A' && (c) <= 'Z'))
size_t strlcpy(char *d, const char *s, size_t cap);
size_t strlcat(char *d, const char *s, size_t cap);
#else
#include "klib.h"
#endif

/* ------------------------------------------------------------ a growing buffer */
struct pb { uint8_t *d; size_t n, cap; int bad; };          /* bad: out of memory once (everything after is dropped) */
void pb_put(struct pb *b, const void *d, size_t n);
void pb_u8(struct pb *b, unsigned v);
void pb_be16(struct pb *b, unsigned v);
void pb_be32(struct pb *b, uint32_t v);
void pb_str(struct pb *b, const char *s);
void pb_fmt(struct pb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void pb_free(struct pb *b);

/* ------------------------------------------------------------ IPP (RFC 8010) */
enum { IPP_PRINT_JOB = 0x0002, IPP_VALIDATE_JOB = 0x0004, IPP_CANCEL_JOB = 0x0008, IPP_GET_JOB_ATTRIBUTES = 0x0009,
       IPP_GET_JOBS = 0x000A, IPP_GET_PRINTER_ATTRIBUTES = 0x000B };
enum { IPP_G_OP = 0x01, IPP_G_JOB = 0x02, IPP_G_END = 0x03, IPP_G_PRINTER = 0x04, IPP_G_UNSUPPORTED = 0x05 };
enum { IPP_T_INTEGER = 0x21, IPP_T_BOOLEAN = 0x22, IPP_T_ENUM = 0x23, IPP_T_OCTET = 0x30, IPP_T_DATE = 0x31, IPP_T_RESOLUTION = 0x32,
       IPP_T_RANGE = 0x33, IPP_T_BEGCOL = 0x34, IPP_T_TEXTLANG = 0x35, IPP_T_NAMELANG = 0x36, IPP_T_ENDCOL = 0x37,
       IPP_T_TEXT = 0x41, IPP_T_NAME = 0x42, IPP_T_KEYWORD = 0x44, IPP_T_URI = 0x45, IPP_T_CHARSET = 0x47,
       IPP_T_LANGUAGE = 0x48, IPP_T_MIME = 0x49, IPP_T_MEMBER = 0x4A };
/* a request's start: version 2.0, the operation, its id, the operation group with charset, language and printer-uri */
void ipp_begin(struct pb *b, int op, int reqid, const char *printer_uri);
void ipp_group(struct pb *b, int tag);
void ipp_str(struct pb *b, int tag, const char *name, const char *v);      /* name 0 or "": one more value of the attribute before */
void ipp_int(struct pb *b, int tag, const char *name, int v);              /* integer, enum, boolean */
void ipp_range(struct pb *b, const char *name, int lo, int hi);
void ipp_end(struct pb *b);

struct ipp_attr { uint8_t group, tag; const char *name; int nlen; const uint8_t *v; int vlen; int depth, gno; };   /* gno: which group (1, 2 ...) */
struct ipp_msg {
    int version, status, reqid;                 /* status: the operation's (or a request's operation) */
    struct ipp_attr *a; int n;                  /* attributes in order; members of a collection have depth > 0 */
    size_t data;                                /* where the document starts (a request) */
};
int  ipp_parse(const uint8_t *d, size_t n, struct ipp_msg *m);           /* 0, -1 broken; free with ipp_free */
void ipp_free(struct ipp_msg *m);
const struct ipp_attr *ipp_find(const struct ipp_msg *m, int group, const char *name, int from);   /* first of that name (group 0: any) */
int  ipp_aint(const struct ipp_attr *a);                                  /* integer, enum or boolean value */
int  ipp_astr(const struct ipp_attr *a, char *out, size_t cap);           /* text value (with or without language) */
/* every value of the attribute at index i, joined by sep, into out; returns the number of values */
int  ipp_values(const struct ipp_msg *m, int i, char *out, size_t cap, char sep);
const char *ipp_status_text(int status);
const char *ipp_state_text(int printer_state);                            /* 3 idle, 4 printing, 5 stopped */
const char *ipp_job_state_text(int job_state);                            /* 3 .. 9 */

/* ------------------------------------------------------------ what a printer says of itself */
#define PR_MARKERS 8
#define PR_RES 8
struct pr_marker { char name[48], color[16], type[24]; int level, low, high; };
struct pr_caps {
    char name[64], model[96], info[96], location[96], message[96];
    int state;                                  /* 3 idle, 4 processing, 5 stopped; 0 unknown */
    char reasons[160];                          /* printer-state-reasons, blank separated ("none") */
    char formats[400];                          /* document-format-supported, blank separated */
    int pdf, pwg, pclm, urf, jpeg, png, text;   /* which of them it takes */
    int color, duplex, page_ranges, copies_max, jobs;
    char media_default[64], media[600];         /* PWG names, blank separated */
    char sides_default[32], color_default[24];
    int res[PR_RES], nres;                      /* pwg-raster-document-resolution-supported (x, dpi) */
    char pwg_types[96], sheet_back[24];         /* "sgray_8 srgb_8", "normal" */
    struct pr_marker mk[PR_MARKERS]; int nmk;
};
void pr_caps_read(const struct ipp_msg *m, struct pr_caps *c);
int  pr_caps_takes(const struct pr_caps *c, const char *mime);

struct pr_job { int id, state; char name[64], user[48], reasons[96]; int pages; };
int  pr_jobs_read(const struct ipp_msg *m, struct pr_job *j, int max);   /* Get-Jobs or Get-Job-Attributes: the jobs found */

/* ------------------------------------------------------------ addresses */
struct pr_uri { int tls, port; char host[128], path[160]; };
int  pr_uri_parse(const char *uri, struct pr_uri *u);                     /* ipp, ipps, http, https: 0; -1 not one */
/* a media name's size (PWG 5101.1 self-describing: "iso_a4_210x297mm", "na_letter_8.5x11in") in 1/100 mm: 0, -1 not one */
int  pr_media_size(const char *media, int *w100mm, int *h100mm);

/* ------------------------------------------------------------ mDNS / DNS-SD (one-shot legacy unicast queries, RFC 6762 6.7) */
#define MDNS_PTR 12
#define MDNS_TXT 16
#define MDNS_SRV 33
#define MDNS_A   1
/* a question for each name (type t[i]); with QU set: answer me directly.  Returns the length */
int mdns_query(uint8_t *out, int cap, uint16_t id, const char *const *names, const int *types, int n);
struct mdns_rr { char name[256]; int type; uint32_t ttl;
                 char target[256];              /* PTR's and SRV's name */
                 int port; uint32_t addr;       /* SRV's port, A's address (host order) */
                 char txt[400]; int txtn; };    /* TXT: "key=value" strings joined by '\n' */
int mdns_parse(const uint8_t *p, int len, struct mdns_rr *rr, int max);  /* answers + additional records found, -1 broken */
int mdns_txt(const char *txt, const char *key, char *out, size_t cap);   /* 1 found (key case ignored) */

/* a printer found on the network */
struct pr_found { char instance[128], host[128], rp[96], model[96], pdl[256]; int port, tls, color, duplex; uint32_t addr; };
/* gathers the printers out of the records of every answer (PTR -> SRV/TXT -> A); returns how many */
int  mdns_printers(const struct mdns_rr *rr, int n, struct pr_found *out, int max);
/* what is still missing for found[i] (its SRV, TXT or A): names and types to ask next; returns how many */
int  mdns_missing(const struct pr_found *f, int nf, const struct mdns_rr *rr, int n, char names[][256], int *types, int max);

/* ------------------------------------------------------------ printers.conf */
#define PR_MAX 16
struct pr_conf_printer { char name[48], uri[200], info[96], media[64], sides[32]; int mono; };
struct pr_conf { char dflt[48]; struct pr_conf_printer p[PR_MAX]; int n; };
void pr_conf_parse(const char *text, struct pr_conf *c);
void pr_conf_format(const struct pr_conf *c, struct pb *out);
int  pr_conf_find(const struct pr_conf *c, const char *name);            /* index, -1 (case ignored) */
void pr_name_from(const char *words, char *out, size_t cap);              /* "HP LaserJet M404 [9F2]" -> "HP-LaserJet-M404" */

/* ------------------------------------------------------------ documents */
enum { DOC_UNKNOWN, DOC_PDF, DOC_TEXT, DOC_JPEG, DOC_PNG, DOC_PWG, DOC_IMAGE };
int  doc_kind(const uint8_t *head, size_t n);                             /* from the first bytes */
const char *doc_mime(int kind);
/* PDFs of DeviOS's own: pages of w x h points */
int  pdf_text(struct pb *out, const char *text, size_t n, int wpt, int hpt);
int  pdf_jpeg(struct pb *out, const uint8_t *jpg, size_t n, int wpt, int hpt);            /* -1: not a JPEG we can carry */
int  pdf_rgb(struct pb *out, const uint8_t *rgb, int w, int h, int wpt, int hpt);           /* raw 8-bit RGB pixels */
struct pr_testinfo { const char *printer, *model, *uri, *when, *formats, *build; int color, duplex; };
int  pdf_testpage(struct pb *out, const struct pr_testinfo *t, int wpt, int hpt);
int  pdf_pages(const uint8_t *pdf, size_t n);                                                /* /Type /Page count, rough; 0 unknown */

/* ------------------------------------------------------------ PWG raster (PWG 5102.4) */
#define PWG_HDR 1796
struct pwg_page { int w, h, dpi, gray, duplex, tumble, total, copies; char media[64]; int wpt, hpt; int cross, feed; };   /* cross, feed: -1 a back side turned (0 = 1) */
void pwg_header(uint8_t h[PWG_HDR], const struct pwg_page *p);
/* one line of w pixels of bpp bytes, PackBits as PWG has it (without the line-repeat byte): the encoded length */
int  pwg_encode_line(const uint8_t *line, int w, int bpp, uint8_t *out);
int  pwg_decode_line(const uint8_t *in, int n, int w, int bpp, uint8_t *line);             /* bytes used, -1 broken */
#endif
