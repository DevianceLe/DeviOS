/* update_int.h -- what update.c (the feed: fetch, signature,
 * manifests, the installed list) shares with pkg.c (packages, modular
 * contract section 4).  Internal to the updater: no other file includes it. */
#ifndef UPDATE_INT_H
#define UPDATE_INT_H
#include <stdint.h>
#include <stddef.h>
#include "update.h"

#define P_KEY   "/etc/devios/update-key.pem"
#define P_CONF  "/etc/devios/update.conf"
#define P_REL   "/etc/devios-release"
#define P_SHOWN "/var/lib/dvpkg/first-start.txt"   /* the build whose new core showed the desktop and is not confirmed yet */
#define P_VAR   "/var/lib/devios"
#define P_LIST  "/var/lib/devios/update-files.txt"
#define P_INST  "/var/lib/devios/installed.json"
#define P_INSIG "/var/lib/devios/installed.json.sig"
#define P_SKIP  "/var/lib/devios/update-skip"
#define P_RB    "/var/lib/devios/rollback"
/* a new folder.  Build 107's updater kept every download in
 * the old one, flat, and a failed run left them there: ~500 names fill a
 * directory this XFS writer can still grow (leaf form), after which no
 * download could be written (ENOSPC; on the test laptop also ENOENT, then EIO).
 * The old folder is removed when a fetch starts (best effort). */
#define P_CACHE "/var/cache/dvupd"
#define P_CACHE_OLD "/var/cache/devios-update"
#define MAN_MAX (4u << 20)

#define K_KERNEL  1
#define K_BOOT    2
#define K_RELEASE 3
#define K_PROGRAM 4
#define K_DATA    5

struct ufile {
    char *path;
    uint64_t size;
    char sha[65];
    uint8_t kind, chg, gone;
    int16_t pkg;                  /* package mode: the owning package (index in uman.pk), -1 none */
    /* smaller downloads (feeds that have them; 0 otherwise).
     * gz: the size of files/<sha>.gz; nd deltas from uman.dl[d0]: files/<sha>.from-<old> */
    uint64_t gz;
    int32_t d0;
    uint8_t nd;
#ifdef UPD_RING3
    uint8_t way;                  /* how it comes (update.c, bar_plan): FW_*; 0: not decided */
    int16_t dsel;                 /* FW_DELTA: which of its deltas */
#endif
};

/* one "delta" of a manifest entry: files/<sha>.from-<from>, size bytes */
struct udelta {
    char from[65];
    uint64_t size;
};

/* latest.json "packages" */
struct upkref {
    char *name, *version, *kind;
    char sha[65];                 /* the manifest's SHA-256 */
    uint64_t size;
    int number;                   /* "number": the DeviOS Build that made this version, 0: not said */
    int first;                    /* "first": 1 -- the updater package, installed before the rest */
    /* updater-archive repo: this package's compressed tar.gz in the feed.  An
     * absent archive (all zero path) means the old per-file files/<sha> path. */
    char arch_path[160];
    uint64_t arch_size;
    char arch_sha[65];
};

struct uman {                     /* a manifest (or the installed list: f, n, raw) */
    char build[32], built[24];
    int number;                   /* "number": the release tool's build number (DeviOS Build 101), 0:
                                   * none */
#ifdef UPD_RING3
    int point;                    /* "point": Build 289.1 = number 289, point 1 (the same kernel); 0: none (the core's copy has no point) */
#endif
    struct ufile *f;
    int n;
    char *pool, *notes;
    int nnotes;
    char *raw;                    /* the signed bytes; the list's text */
    size_t rawn;
    uint8_t *sig;
    size_t sign;
    int has_src;
    uint64_t src_size;
    char src_sha[65];
    /* the package keys (absent in a feed: pkg_format 0) */
    uint64_t release, pkg_format;
    struct upkref *pk;
    int npk;
    /* updater-archive repo: the base (unpackaged files) compressed tar.gz */
    char base_arch[160];
    uint64_t base_arch_size;
    char base_arch_sha[65];
    struct udelta *dl;            /* the entries' deltas */
    int ndl;
};

struct pkg_plan;                  /* pkg.c */

struct uctx {
    int out;                      /* fd for the command's lines, -1 none */
    int automatic;
    char url[160];
    const char *url_arg;
    char target[32];              /* --to <id> */
    struct uman m, old;
    int have_list;
    char inst[32];
    uint8_t pub[65];
    uint64_t done_bytes, total_bytes;
    int fi, nf;                   /* the file being downloaded, of nf */
    char why[200];
    struct pkg_plan *plan;        /* package mode (m.pkg_format 1) */
    int restart_now;              /* devios-update --apply --restart: "restart yes" */
    int first_only;               /* this run installs only the updater package (UPD_RERUN) */
#ifdef UPD_RING3
    int away;                     /* the last request got no answer at all */
    int ready;                    /* the owner pressed Update now: the look at the server is the beginning of it */
    int looked;                   /* do_check began: */
    int was_state, was_pct;       /* ... the status before it, which stays when nobody answers */
    char was_stage[96];
    uint64_t rest_wire, rest_size;    /* first_only: what the rest of this update downloads, and its files' bytes */
    /* sw_back.c: */
    int back;                     /* target is an older build than the installed one: the updater itself goes last */
    int here;                     /* ... whose signed manifest this computer had (previous/_release) */
    int resume;                   /* an interrupted run goes on: 1 nothing was changed yet, 2 files were */
    char nw_id[32], nw_built[24]; /* the newest build that is known: the automatic mode leaves everything up to it */
    int nw_number;
#endif
};

/* the updater as a package (sys-updater: the module updater.ko).
 * A release whose updater package changed is taken in two parts in one run:
 * the updater package alone (run() returns UPD_RERUN), then the core's
 * dispatcher (updmod.c) starts the new updater, which does the rest. */
/* the updater package: the one with the updater module's file (pkg/names.txt
 * names it; the code finds it by this file, or by "first": 1 in latest.json) */
int upd_is_updater_file(const char *path);
#define UPD_RERUN   77
extern int upd_fallback;            /* pkg.c: a failed core try is being rolled back */
struct upd_runargs { int op, out; const char *to, *url; int automatic; };
#if !defined(UPD_MODULE) && !defined(UPD_RING3)     /* ring 3 has no updater package */
/* updmod.c (the core): a call goes to the updater package when it runs.
 * 1 and *r: it did; 0: the core's own updater does it.  _fwd never starts
 * the package (the app and the taskbar ask often); _cmd and _run do. */
int updmod_fwd(const char *hook, long a, long b, long c, long d, long *r);
int updmod_cmd(const char *hook, int argc, char **argv, int *r);
int updmod_run(const struct upd_runargs *a, int *rc);
int upd_run_args(const struct upd_runargs *a);     /* update.c: the core's own updater runs it */
#define UPD_FWD(h, a, b, c, d, r) updmod_fwd(h, (long)(a), (long)(b), (long)(c), (long)(d), r)
#else
#define UPD_FWD(h, a, b, c, d, r) 0
#endif

/* update.c, for pkg.c */
struct upd_status *upd_sp(void);      /* the status (update.c's st) */
int  upd_fail(struct uctx *c, int rc);
void upd_say(struct uctx *c, const char *s);
void upd_stage(int state, int pct, const char *text);
void upd_bump(void);
#ifdef UPD_RING3
/* a fresh system's packages, and what a run is about, in words */
int  pkg_known(void);                 /* 1: there is a package database */
int  pkg_adopt(struct uctx *c);       /* c->m is the installed build's list: its complete packages go in */
void pkg_now_write(struct uctx *c);
void pkg_now_clear(void);
void pkg_leave_out(struct uctx *c);   /* cancelled: the default parts it was to add stay away */
#endif
int  upd_get(struct uctx *c, const char *rel, size_t max, uint8_t **body, size_t *len);
int  upd_feed_url(struct uctx *c);
int  upd_load_key(struct uctx *c);
int  upd_sig_ok(struct uctx *c, const void *data, size_t n, const uint8_t *sig, size_t sn);
int  upd_man_parse(struct uman *m, const char *s, size_t n, char *why, size_t wcap);
void upd_man_free(struct uman *m);
/* the bytes a changed file should take to fetch (its smallest delta, its .gz, or whole) */
uint64_t upd_xfer_size(const struct uman *m, const struct ufile *f);
/* the same for this computer: the delta from the file it has (c->old), nothing for what is already here */
uint64_t upd_xfer_here(struct uctx *c, const struct ufile *f);
struct ufile *upd_ufind(struct ufile *v, int n, const char *path);
int  upd_list_load(struct uman *l);
int  upd_list_load_from(struct uman *l, const char *path);   /* another list (previous/_release) */
int  upd_hash_file(const char *path, char *hex, uint64_t *size);
int  upd_write_file(const char *p, const void *d, size_t n);
int  upd_mkparent(const char *path);
int  upd_rm_tree(const char *p);
int  upd_dir_names(const char *dir, char **out);
int  upd_copy_file(const char *from, const char *to);
/* every update is a new build: build= and number= on the release file say this
 * release (other lines kept); after an apply with no restart, the running
 * build follows it (debug_build_reload; "update: now DeviOS Build N (id)") */
void upd_release_stamp(const char *build, int number, int point);
void upd_build_now(const char *build, int number, int point);
/* streamed copy (1 MiB steps) with the SHA-256 (hex, 65) and size of what was copied */
int  upd_copy_hashed(const char *from, const char *to, char *hex, uint64_t *size);
/* P_CACHE/<2 hex>/<sha><suf> (suf may be 0) */
void upd_cache_path(char *out, size_t cap, const char *sha, const char *suf);
void upd_trust_reset(void);
void upd_trust_reset_core(void);     /* the core's copy (the updater package calls it) */
/* "Build 101 (b2b2b2b2b2)", or "build b2b2b2b2b2" without a number: what the owner reads
 * (release numbers r<N> and package versions stay inside) */
const char *upd_blabel(char *out, size_t cap, const char *id, int number, int point);         /* the module trust: read installed.json again */
int  upd_is_home(const char *p);
int  upd_is_conf(const char *p);
int  upd_path_ok(const char *p);
int  upd_is_hex64(const char *s);
void upd_hex32(const uint8_t *h, char *out);
int  upd_installed(void);
int  upd_do_fetch(struct uctx *c);
int  upd_boot_write(struct uctx *c);
int  upd_boot_check(struct uctx *c);   /* the boot area read back after disk trouble */
int  upd_boot_slotted(void);           /* the last boot write armed a kernel slot */
void upd_inst_read(char *id, size_t cap);
void upd_mb(uint64_t b, char *out, size_t cap);
int  upd_enter(void);              /* the one-operation lock: 0, or -EBUSY */
void upd_leave(void);
struct uctx *upd_ctx_new(int out);
void upd_ctx_free(struct uctx *c);

/* tree packages (lib/pkg/trees.c, in dv-software only; docs/packages.md "Tree packages"): a package whose one file is the
 * list PKG_TREES<name>.tree of a folder below /opt, whose files the feed has by their SHA-256 but no release lists.  pkg.c
 * hands trees.c every installed list after a run (weak: Recovery has no trees.c and leaves the folders as they are). */
#define PKG_TREES "/usr/share/devios/trees/"
struct pkg_tree {
    char pkg[48];                 /* the package */
    char list[160];               /* its list on the drive */
    char sha[65];                 /* the list's SHA-256 in the installed manifest */
    int check;                    /* `pkg install` named it: every file is read again (the repair) */
};
/* drop: the packages `pkg remove` was given, whose folders go; one that leaves with an update leaves its files */
int  pkg_trees_sync(struct uctx *c, const struct pkg_tree *t, int n, char (*drop)[48], int ndrop) __attribute__((weak));
/* src-ship (lib/pkg/srcdir.c, in dv-software only; docs/packages.md "The source, readable"): PKG_SRC_TAR (package src) unpacked
 * whole to PKG_SRC_DIR after a run, when it is not the archive last unpacked.  sha: the archive's SHA-256 in the installed
 * manifest, "" when no installed package has it (the copy goes); force: `pkg install` named its package (unpacked again).  It never
 * fails the run (weak: Recovery has no srcdir.c and leaves the copy as it is) */
#define PKG_SRC_TAR "/usr/src/devios.tar"
#define PKG_SRC_DIR "/usr/src/devios"
void pkg_src_sync(struct uctx *c, const char *sha, int force) __attribute__((weak));
/* efi-update (lib/pkg/efi.c, in dv-software only): the release's /boot/devios.efi onto the EFI partition this start came
 * from, through nvme.ko (nvmeinfo efi install), when it is not the one last put there; after every run and when the daemon starts */
void pkg_efi_after(void) __attribute__((weak));
#ifdef UPD_RING3
/* the feed's files/<sha> straight to dst (through part, checked: size and SHA-256); name says whose it is in messages */
int  upd_fetch_to(struct uctx *c, const char *name, const char *sha, uint64_t size, const char *part, const char *dst);
#endif

/* pkg.c, for update.c */
int  pkg_check(struct uctx *c);    /* after a package-mode latest.json: plan; 0 nothing to do, 1 an update, -errno */
int  pkg_apply(struct uctx *c);    /* the plan: 0 or -errno */
int  pkg_rollback_all(struct uctx *c);   /* devios-update --rollback in package mode; 1 = no package rollback here */
void pkg_plan_free(struct uctx *c);
#ifdef UPD_RING3
/* for sw_back.c */
int  upd_man_fetch(struct uctx *c, const char *rel, struct uman *m);   /* a signed manifest from the feed */
int  pkg_plan_release(struct uctx *c);        /* the plan alone, nothing said and nothing written: 0 or -errno */
void pkg_plan_sum(struct uctx *c, uint64_t *bytes, int *files, int *kernel, int *compositor);
void pkg_in_place(struct uctx *c, int done);  /* an interrupted run: what it had written needs no download (0), and counts as done (1) */
int  pkg_undo(struct uctx *c, int own_core);  /* ... or everything back as it was before it */
#endif

#endif /* UPDATE_INT_H */
