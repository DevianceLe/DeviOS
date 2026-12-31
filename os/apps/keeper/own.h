/* own.h -- the owner's own builds of DeviOS's parts: put in, tried, kept, taken back (docs/keeper.md).
 *
 * WHO USES IT.  A library (own.c, own_rec.c: static, only libdvsys below it, no window, no network, no other program) in
 *   dv-keeper     everything (its file is /usr/bin/dv-builder: keeper.h)
 *   dv-recovery   own_read, own_all_back: "Start without my own changes"; `dv-recovery own-back` in its Terminal
 *   dv-software   own_is ("changed by you", never repaired unasked), own_updated after an update
 * and the kernel's second list, at the end of this file.
 *
 * WORDS.  A CHANGE is what the owner wished, with a number that is never used again and a name ("Taller taskbar"); its source is kept in the
 *   project (keeper.h).  A PART is one file of the running system: a program, an add-on, the core.  A SET is what is put in at once: the parts as
 *   built from DeviOS's source with some of the changes, all or none of it.  Two changes may be in one program, so one change is taken back by a new
 *   set without it, never by swapping a file of it.  Set 0 is DeviOS's original: no files at all.
 *
 * THE FILES, below OWN_DIR (root, 0700; apps/actions refuses everything there: act_never.c, /var/lib/devios)
 *   record        what is so now: below.  Written whole or not at all: record.new, fsync, rename, fsync of the folder
 *   sets/G/1..n   the bytes of set G's files, in the record's order.  Of a core: the kernel.bin; next to it to.dvlp when dvpatch could make
 *                 one (--to own<G>, no DV_ATPATCH: the patcher takes it out again).  Only the sets that `now`, `before` and `trial` name are kept
 *   old/          files that were replaced while a program may still run from them; the next start empties it
 *   orig/SHA      DeviOS's original of every file that one of those sets replaces, named by its SHA-256 (hex)
 *   allowed       the kernel's second list; written by the kernel only
 *   protect       "1\n": the switch for the protecting parts is on.  Written by the keeper after a click in ITS window: Settings only starts
 *                 `dv-builder --protect`, because Settings is a program that can be changed too.  No file, anything else: off
 *   full          the same for Full mode: nothing asks the owner any more (docs/keeper.md).  It has `protect` in it
 *   unfenced      the same for "Run DeviBuilder outside the fence": its window starts as an ordinary program (`dv-builder --fence`)
 *   unfenced-apps/ID   the same for one app DeviBuilder made (its id in ~/Projects and Start, so later builds keep it): `appkit open` and a trial
 *                 run start its own program without the fence.  Written by the keeper only, after a click on its card "Run NAME outside the
 *                 fence?" (own_app_out_set); read with more checks than the others (own_app_out): a plain file of the reader's own, "1\n", not
 *                 writable by others, in folders that are no links and not writable by others.  Anything else: the app stays behind the fence
 *
 * THE RECORD: text, a line each, fields with a blank between, the free text always last.  Unknown words are skipped.
 *     devios-own 1                                  OWN_FORMAT; a higher one is -EPROTO
 *     now 4                                         runs, kept
 *     before 3                                      was kept before that one; where a kept set that breaks goes back to
 *     trial 5                                       0: none is on trial
 *     change 7 kept 260 1766619000 Taller taskbar   number, state (own_words), DeviOS build it was made on, when, name
 *     set 5 0123456789abcdef                        its number and the build id of DeviOS it was built from
 *     with 7                                        a change that is in it, one line each
 *     file KIND FLAGS SHA ORIG PATH                 SHA-256 in hex; ORIG "-": DeviOS has no such file.  Of the core: PATH "core"
 *     end SHA                                       the SHA-256 of all bytes before this line.  Missing or wrong: -EPROTO
 *   A damaged record is never guessed at: own_all_back() then puts back what the signed list says (rec_repair_run), core and all.
 *
 * ONE SET GOES IN (own_put), in this order, so that a power cut at any point is only "a trial that never ended":
 *   1  the keeper has copied the files out of the build into sets/G itself and made the SHA-256 from its copy.  The kit is not asked
 *   2  each file in place is DeviOS's (`orig`) or this record's own; else -ESTALE and nothing is done.  Originals to orig/SHA
 *   3  the record with trial = G, state "tried"; sync.  Then `dv-recovery own-watch G` starts
 *   4  the kernel's list: DVU_OWN_ALLOW for each add-on and to.dvlp, for this start only
 *   5  all files by PATH.new and rename; add-ons go in live (DVU_MOD_UPDATE), programs start anew (DVU_APP_RESTART; the compositor also with
 *      windows open: the card says that they close; the daemons by svc.c, up to 13 s later)
 *   6  the core: to.dvlp live when it is there, the kernel.bin into the other slot only once it is kept (as "kept-G"); else DVU_SLOT_WRITE with
 *      the id "own-G", own_put gives 1, and the restart comes after a click of its own.  With OWN_F_ABI all add-ons lie in /lib/modules/NEW ABI/,
 *      DeviOS's stay where they are
 * THEN: each program that ran shows that the new one runs within OWN_UP_MS ("tried" -> "asking"); "Keep it?" in the keeper's window for OWN_KEEP_MS
 *   (after a restart for a core: OWN_KEEP_CORE_MS from "wm: desktop up").  Keep: before = now, now = G, trial = 0, "kept".  Go back, no
 *   answer, a crash: own_back(): "given-up".  The one who waits is `dv-recovery own-watch G`, a process without a window that is none of
 *   DeviBuilder's: the compositor or the keeper itself may be what broke.  The keeper reads the record again to see how it went.
 *   `dv-recovery own-start`, started by linux.ko (svc.c) before the first daemon and before the desktop, gives up a trial that a restart
 *   ended, but for a core that runs in its tried slot now.  An own core that is not kept is not confirmed: nobody is restarted by force, the next
 *   start is the one before; until then its record stays (`trial`, with "given-up" changes).
 * A KEPT SET THAT BREAKS LATER: "Use the previous version" of the session goes back to `before` through own_back() (dv-software's
 *   pkg-rollback); after three starts that did not get to a desktop Recovery offers "Start without my own changes".
 *
 * AN UPDATE OF DeviOS puts its files in as always, over own ones too, and its core into the other slot.  Then own_updated(): when DeviOS has a newer
 *   original of any part of the set, the whole set goes back to DeviOS's originals (its parts belong together; the record does not say which
 *   change is in which program), and every change in it is "behind".  Nothing newer for any of them: the set stays as it is.  The keeper says it
 *   once and offers to bring them over (keeper.h, W_BRING).  Nothing of the changes is deleted.  A trial is given up first.
 *   `dv-recovery --keep` takes DeviOS's originals from orig/, never an own file; what the updater keeps as "the version before" is made
 *   DeviOS's too, so going back a version does not bring an own file back. */
#ifndef OWN_H
#define OWN_H
#include <stdint.h>
#include <stddef.h>

#define OWN_FORMAT   1
#define OWN_DIR      "/var/lib/devios/own"
#define OWN_RECORD   OWN_DIR "/record"
#define OWN_SETS     OWN_DIR "/sets"
#define OWN_ORIG     OWN_DIR "/orig"
#define OWN_ALLOWED  OWN_DIR "/allowed"
#define OWN_PROTECT  OWN_DIR "/protect"
#define OWN_FULL     OWN_DIR "/full"
#define OWN_UNFENCED OWN_DIR "/unfenced"   /* "1\n": DeviBuilder's own window starts without the fence (written like `protect`, after a click on the keeper's card) */
#define OWN_APPS_OUT OWN_DIR "/unfenced-apps"     /* a file "1\n" for each app the owner let out of the fence, named by its id (above) */
#define OWN_CORE_PATH "core"
#define OWN_UP_MS        20000
#define OWN_KEEP_MS      60000
#define OWN_KEEP_CORE_MS 120000

#define OWN_MAXCHANGE 200                    /* changes in the record */
#define OWN_MAXSET    3                      /* now, before, trial */
#define OWN_MAXFILE   160                    /* files of one set: a new ABI is the core and every add-on */
#define OWN_MAXREC    (512u * 1024)          /* a longer record is damaged */

/* what a part is: from the build files (which output is a program, one of the modules' list, kernel.bin), never from a list by hand.  An add-on that
 * lies in the core's image (BOOT_MODULES: ata, ahci, xfs, ext4, panic, ps2, mediafs, rescue) is OWN_CORE */
enum { OWN_PROGRAM = 1, OWN_ADDON, OWN_CORE, OWN_BOOT };
/* OWN_BOOT: boot.asm, anim.asm: built, never put in: nothing could bring back a computer that does not start */
enum {
    OWN_F_PROTECTS = 1,                      /* it protects the owner (below): only while the switch is on, and a card that looks different */
    OWN_F_DISK     = 2,                      /* it writes the drive: a plain warning and a second click; no way back mends a damaged file */
    OWN_F_RESTART  = 4,                      /* it needs a restart */
    OWN_F_ABI      = 8,                      /* the ABI's headers changed: the core and all add-ons are one set */
    OWN_F_WINDOW   = 16,                     /* DeviBuilder's window: the keeper puts it in by KP_DIR/which (keeper.h), own_put leaves it alone */
};
/* the states of a change */
enum { OWN_NONE, OWN_MADE, OWN_TRIED, OWN_ASKING, OWN_KEPT, OWN_GIVEN_UP, OWN_TAKEN_BACK, OWN_BEHIND, OWN_NSTATE };
#define OWN_STATE_WORDS { "none", "made", "tried", "asking", "kept", "given-up", "taken-back", "behind" }
/*   made        its source is there, no set with it is in            made, given-up, taken-back, behind -> tried       (own_put)
 *   tried       put in, not seen running yet                         tried  -> asking (it runs), given-up, kept (*)
 *   asking      runs, waits for "Keep it?"                           asking -> kept, given-up
 *   kept        the owner said Keep                                  kept   -> taken-back, behind (an update), given-up (it broke), tried (*)
 *   (*) a kept change that was changed further is tried again; when that is given up, it is kept as it stands in `now` */

/* WHAT PROTECTS THE OWNER, the one list by hand.  By name without folder and ending (* at the end: all that begin so), because a refactor moves
 * files.
 *   parts      never built into a set while the switch is off, whatever changed below them (they link the same klib as everybody)
 *   sources    W_WRITE says no while it is off; and the object made of each must be byte for byte DeviOS's: so a header, a macro or a flag
 *              does not do it either.  A set in which one differs has OWN_F_PROTECTS.
 * What this cannot do: any other code of linux.ko or of the core could go round the fence too, and a changed dv-compositor could lie about what is in
 * plain sight.  The cards of the kinds 2 and 3 and of dv-compositor say so in words. */
#define OWN_PROTECT_PARTS   "/usr/bin/dv-builder", "/usr/bin/dv-recovery", "/usr/bin/appkit"        /* the kit: it puts the fence around apps, and the keeper learns from it what a build is made of */
#define OWN_PROTECT_SOURCES "kp_*", "keeper", "own", "own_*", "act_*", "actions", "rec_*", "ux_fence", "wl_fence", "fence", \
                            "modtrust", "module", "update", "appkit", "ak_*", "src_*", "ctext", "devupd", "livepatch", "crypto_*", "bootslot", "trywd", "recovery", "svc"
/* what writes the drive: OWN_F_DISK for the part it ends up in */
#define OWN_DISK_SOURCES    "xfs*", "ext4*", "mkfs_*", "ahci", "ata", "blk", "part", "swap*", "usb_msc"

struct own_change { int id, state, build; uint64_t when; char name[80]; };
struct own_file   { int kind, flags; char sha[65], orig[65]; char path[160]; };          /* orig "": DeviOS has no such file */
struct own_set    { int id; char base[33]; int nwith, with[OWN_MAXCHANGE]; int nfile; struct own_file file[OWN_MAXFILE]; };
struct own {                                 /* about 200 KB: kzalloc, not the stack */
    int now, before, trial, nchange, nset;
    struct own_change change[OWN_MAXCHANGE];
    struct own_set set[OWN_MAXSET];
};
typedef void (*own_prog)(int pct, const char *text);         /* rec.h's rec_prog; may be 0 */

/* ------------------------------------------------------------ own_rec.c: the record.  Works on the PC too */
int  own_parse(struct own *o, const char *text, size_t n, char *why, size_t cap);        /* 0, -EPROTO; every number, name, path and SHA is checked */
char *own_text(const struct own *o, size_t *n, char *why, size_t cap);                   /* the whole record (kmfree), 0: o is not one that own_parse takes */
int  own_read(struct own *o, char *why, size_t cap);         /* 0 (no file: all is DeviOS's), -EPROTO damaged, -errno */
extern const char *own_record;                               /* OWN_RECORD; the tests use another file */
int  own_write(const struct own *o, char *why, size_t cap);  /* whole or not at all */
struct own_set    *own_set_of(struct own *o, int id);        /* 0: none (set 0 too) */
struct own_change *own_change_of(struct own *o, int id);
int  own_state_go(struct own_change *c, int to);             /* 0, -EINVAL: not a way from here (the table above) */
int  own_name_is(const char *const *list, int n, const char *path);      /* 1: the file's name without folder and ending is on the list */
int  own_protected_source(const char *path);
int  own_protected_part(const char *path);
int  own_disk_source(const char *path);
/* A set with OWN_F_ABI and the add-ons it would leave behind: one in the running core's folder that the set does not bring, one of a package
 * elsewhere (/usr/share/devios/<x>/, a package's own) or one that installed.json names, each built for the running core.  How many; `why` the
 * sentence for the owner ("The NVIDIA card's driver (nvidia.ko, ...) would not start with this change ...").  0: none, or no new ABI */
int  own_abi_lost(const struct own_set *s, char *why, size_t cap);
extern const char *own_root;                                 /* "": the files above are the system's; the tests use a folder */
/* "Keep it?" by itself (Full mode, kp_os.c's trial_tick).  own_trial_is: what set g's changes are now: OWN_ASKING (one runs and waits for the answer,
 * none is given up: only then it may be kept by itself), OWN_GIVEN_UP (dv-recovery gave it up, none is tried any more: it waits for the restart
 * that brings the core before, and is never kept), OWN_TRIED (else).  own_keep_gap: after `fails` keeps that failed, how long until the next one
 * by itself (ms), -1: none any more, the window is told why */
#define OWN_KEEP_TRIES  3
#define OWN_KEEP_GAP_MS 5000
int  own_trial_is(struct own *o, int g);
int  own_keep_gap(int fails);
/* 1: a changed keeper (OWN_KEEPER) is left out of this set, which has an add-on or a core: the kernel takes their entries and the core's confirmation
 * only from the keeper DeviOS came with, so with a changed one the set could never be kept.  The keeper's offer_read leaves it out, as with the switch off */
int  own_keeper_stays(const struct own_set *s);

/* "Run NAME outside the fence" (docs/keeper.md): one switch for each app DeviBuilder made, by its id.  own_app_out: 1 when it
 * is on and the file passes every check above; a bad id, a link, a file of somebody else's or one that others may write, other text: 0, the fence.
 * own_app_out_set: the keeper's card only (on), or "Put the fence back" (off); 0 or -errno.  own_app_out_list: the ids that are on, at most max */
extern const char *own_apps_out;                             /* OWN_APPS_OUT; the tests use another folder */
int  own_app_out(const char *id);
int  own_app_out_set(const char *id, int on);
int  own_app_out_list(char (*ids)[40], int max);

/* ------------------------------------------------------------ own.c: the doing.  One at a time: DVU_LOCK, as an update; -EBUSY.
 * After an error `why` is a sentence for the card */
int  own_put(struct own *o, struct own_set *s, own_prog p, char *why, size_t cap);       /* steps 2 to 6; an error in between has taken all back.  1: a
                                                              * restart is needed to try it.  s is copied into o; the keeper only (the second list) */
int  own_kept(struct own *o, char *why, size_t cap);         /* the trial is kept; the keeper only.  1: a restart is needed for the rest of it */
int  own_back(struct own *o, int to, int state, own_prog p, char *why, size_t cap);      /* to: a set in the record or 0; state: what the changes that go are now.
                                                              * 0, 1: a restart is needed for the rest of it.  Any root program */
int  own_all_back(own_prog p, char *why, size_t cap);        /* everything DeviOS's again; works with a damaged record, without orig/ (then from the packages: own_repair), without
                                                              * the desktop, DeviBuilder or a network; twice is as good as once; KP_DIR/which too.  0, 1 as own_back */
int  own_start(void);                                        /* dv-recovery own-start, from svc.c */
int  own_watch(int g);                                       /* dv-recovery own-watch G */
int  own_updated(own_prog p, char *why, size_t cap);         /* after an update or going back a version (dv-software): how many changes are behind now, or -errno */
extern int own_have_lock;                                    /* 1: the caller has the updater's lock */
extern int own_restart;                                      /* own_updated: DeviOS's core came into the other slot: the next start has it */
extern char own_not_live[400];                               /* own_all_back: add-ons that are DeviOS's on the drive but run on as they were (", "); then it gives 1 */
int  own_is(const char *path, const char *sha);              /* 1 the owner's, kept or on trial; 0 */
int  own_core(char *id, size_t cap);                         /* 1: the running core is an own one, or has an own live patch */
/* what a program that links own.c may bring (rec_pkg.c does, for dv-recovery and dv-software) */
int  own_repair(own_prog p, char *why, size_t cap) __attribute__((weak));    /* DeviOS's files by its signed list */
int  own_listed_sha(const char *path, char sha[65]) __attribute__((weak));   /* 1 and the SHA, 0 not in the signed list, -1 no list */

/* ------------------------------------------------------------ own_conf.c: the settings files DeviBuilder's changes may have written (undo-all).
 * OWN_CONF: "list" ("devios-conf 1", "since T", "f N SHA|- PATH" with PATH below /etc/devios) and the bytes of each as N: the baseline, made the first
 *   time a set goes in (own_put) or an action or command of DeviBuilder's runs (act_run.c), never again until an undo took it.
 * OWN_UNDONE: the copy of the last "Undo all DeviBuilder changes to DeviOS" (dv-recovery own-back, user/recovery/rec_undo.c): record, sets/, which,
 *   when; conf-now/ (the settings as the undo found them, a list as above), conf/ (the baseline).  The keeper's --undo-back puts it in again. */
#define OWN_CONF      OWN_DIR "/conf"
#define OWN_UNDONE    OWN_DIR "/undone"
#define OWN_CONF_MAX  256
#define OWN_CONF_FILE (256u * 1024)
/* OWN_CONF/wrote: what DeviBuilder itself wrote, "w SHA|- PATH" (the last line of a PATH counts; "-": it deleted it) and "o - PATH" (someone
 *   else changed it since). Undo takes back only a file whose content now is what DeviBuilder wrote; named, left as it is. */
enum { OWN_CONF_SAME, OWN_CONF_CHANGED, OWN_CONF_MADE, OWN_CONF_GONE, OWN_CONF_OTHER };
struct own_conf_file { char path[160]; char before[65], now[65]; int n, how; };     /* before "": it was not there; now "": it is not there now */
struct own_conf { int have, nfile, nother; uint64_t since; struct own_conf_file file[OWN_CONF_MAX]; };   /* have: there is a baseline; nother: of nfile OWN_CONF_OTHER */
extern const char *own_conf_etc, *own_conf_dir;              /* /etc/devios, OWN_CONF; the tests use others */
int  own_conf_snap(void) __attribute__((weak));              /* the baseline, once.  0, -errno.  Weak: own.c calls it where it is linked (the keeper) */
/* around what DeviBuilder itself runs (act_run.c: an action, a command): end 0 right before it (what someone else changed since becomes the baseline
 * and is marked "o"), end 1 when it has ended (each file that changed in between is DeviBuilder's: "w").  0, -errno.  Weak as own_conf_snap */
int  own_conf_mark(int end) __attribute__((weak));
int  own_conf_look(struct own_conf *c);                      /* the files that differ from it now and are DeviBuilder's: how many (the others are in c too), -errno */
int  own_conf_back(const struct own_conf *c, const char *keep, own_prog p, char *why, size_t cap);   /* each of DeviBuilder's back; keep/conf-now first.  How many, -errno */
int  own_conf_redo(const char *keep, own_prog p, char *why, size_t cap);                            /* keep/conf-now in place again, keep/conf the baseline */
int  own_copy_tree(const char *from, const char *to);        /* files and folders; 0, -errno */
void own_rm_tree(const char *path);

/* ------------------------------------------------------------ the kernel's second list
 * module.c's trusted() and the live patcher take a file when a signed manifest lists it (as today) or when this list does: the same path, the
 * same SHA-256.  In the core (modtrust.c, own_lists): the question, and nothing else of it; the file is read anew each time.  In update.ko
 * (devupd.c): the calls below and the check of who asks.  Own patches go without LP_TRUSTED; that word counts from dv-software and dv-recovery only.
 *   ALLOW   one struct own_allow, one entry; the same set and path again replaces it (one path may be there for `now` and for `trial`).  -EPERM
 *           unless the caller's program is the file /usr/bin/dv-builder, that file's SHA-256 stands in the installed build's SIGNED manifest (not
 *           the installer's list), and the caller is not fenced.  So a keeper that the owner has changed (the switch) can put in programs, but
 *           no add-on and no core any more; its card says that.  -EINVAL: the path is not /lib/modules/<16 hex>/<name>.ko nor
 *           OWN_SETS/<number>/to.dvlp.  -ENOSYS: this core has no second list (Build 259's before its live patch)
 *   DROP    int32 set (0: every set), path ("": every path): any root program (Recovery, the updater): less trust needs no proof.  A loaded
 *           add-on stays loaded
 *   LIST    -> the entries
 *   CONFIRM the running core "own-G" is on its try: confirm it now (bootslot_confirm).  The same caller as ALLOW.  Without it bootslot.c does not
 *           confirm a core whose slot id begins with "own-", not after 60 s and not at a clean restart
 * `start` says in which start of the computer an entry counts: OWN_START_ANY; OWN_START_TRY: only while a core is on its one try (add-ons that go
 *   in with a core); OWN_START_NOW: only until the next restart (update.ko writes the time instead).  So an add-on on trial that hangs the
 *   computer is not loaded by the next start: Recovery's kept copy is, until own_start() has put the file before in place.
 * The file OWN_ALLOWED: struct own_allow_file, written whole by the kernel; linux.ko refuses every write, rename, unlink and mount from programs
 * at OWN_ALLOWED and the folders above it (-EPERM).  It has to be the kernel's own file: add-ons load before any program of ours runs
 * (linux.ko is one).  In Recovery and in a safe start the list is not read. */
#define OWN_KEEPER "/usr/bin/dv-builder"
#define OWN_ALLOW_MAGIC 0x314C4F44u          /* "DOL1" */
#define OWN_ALLOW_MAX   480
enum { OWN_START_ANY, OWN_START_TRY, OWN_START_NOW };
struct own_allow { uint32_t size, kind, set, start; uint8_t sha[32]; char path[144]; };      /* 192 bytes; path ends with a 0 */
struct own_allow_file { uint32_t magic, n; uint8_t sum[32]; struct own_allow e[]; };        /* sum: SHA-256 of the entries */
/* the calls: devupd.h's DVU_OWN_* */
#endif
