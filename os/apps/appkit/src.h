/* src.h -- `appkit devios WORD ...`: DeviOS's own source as a project (docs/self-kit.md).
 *   src_tree.c  the files: unpacked once, what is changed, the changes with their names, back, bringing them to a newer DeviOS
 *   src_diff.c  comparing lines: what is different, and three-way
 *   src_plan.c  the build file read as a list: which part a file ends up in, what hangs on it
 *   src_obj.c   whether two objects differ in more than the compiler's note of the structs' forms
 *   src_build.c building only that, side by side, with DeviOS's own tools behind the fence; the core; trying; a look off screen
 *   src_find.c  search, who uses a name, an outline
 *   ctext.c     definitions in a source text
 *
 * THE FOLDER (/home/user/Projects/devios; SRC below)
 *   everything as in /usr/src/devios.tar (without the archives of ports/), and what a build makes beside it: only files that the list
 *   names, or a change brought in, are "source"
 *   .kit/all       the originals of all files one after the other; .kit/files: OFFSET SIZE NAME, by name; .kit/inc: what each includes
 *   .kit/tar       the SHA-256 of the devios.tar they are from: written last, so without it the folder is unpacked again
 *   .kit/changed   the names of files that are or were changed; .kit/keys: which objects are fresh; .kit/parts: the last build
 *   .changes/N/    name, files, before/FILE, after/FILE (one that is missing there did not exist): a file as it was before N and as N left it
 *   .changes/order the numbers of those that are in, in the order in which they came; .changes/open: the one that is written in now
 *   .orig/         the original tree, only what was needed of it: to compile the original of a changed object */
#ifndef SRC_H
#define SRC_H
#include "appkit.h"
#include "own.h"
#include "ctext.h"

#define SRC_ID  "devios"
#define SRC_TAR "/usr/src/devios.tar"
#define SRC_NAME 160                              /* a file's name with its folders */
#define SRC_BIG (2 * 1024 * 1024)                 /* a larger one is no source: an archive of ports/ */

struct ent {                                      /* a file: source, or made by a unit */
    char *name;
    uint8_t src, was, dir, changed, seen, listed;  /* in the tree now; in the original; a folder; differs from it; seen: marks */
    uint32_t off, size;                           /* the original in .kit/all */
    char *wt;                                     /* ... read once */
    int unit, ounit;                              /* who makes it, -1; the same in the original plan */
    uint64_t hash;                                /* of a changed file's text */
    int ninc, inc_read;
    char *inc;                                    /* "\"a.h\0<b.h\0": what it includes */
    uint64_t key, res;                            /* .kit/keys: what the object there was made from; 1: from the original */
};
enum { T_CC, T_AS, T_LD, T_AR, T_CP, T_GEN };
struct unit {                                     /* a line of the build that makes a file */
    int tool, ac, out, src, nin, orig;            /* src: what cc or as reads; orig: the unit of the original plan, -1 none */
    char **av, *step, *cwd;                       /* cwd: "" or "kernel" */
    int *in;
    int affected;                                 /* -1 not known yet; 1: something it is made of is changed */
    int other;                                    /* its line in the build file is another one */
    int st;                                       /* of this run */
    uint64_t key, res;                            /* res 1: byte for byte DeviOS's */
};
struct spart {
    char path[SRC_NAME], words[200];
    int kind, flags, ent, affected, state;        /* KB_*: keeper.h */
};
struct plan {
    struct unit *u; int nu, cu;
    struct spart *p; int np, cp;
    char kabi[20];
    char **patch; int npatch;                     /* the core's dvpatch line */
};
extern char SRC[P_MAX], ORIG[P_MAX];
extern struct ent *ents;
extern int nents;
extern int abi_new;                               /* the add-ons' ABI is another one than the original's */
extern int build_changed;                         /* a file of the build itself was changed */

/* src_tree.c */
int  src_open(void);                              /* the lists; 0, or 1 after saying why not */
int  ent_find(const char *name);                  /* -1 */
int  ent_add(const char *name);
char *src_text(int e, size_t *n);                 /* as it is now; 0 */
const char *src_was(int e, size_t *n);            /* the original, 0: there is none */
int  src_name_ok(const char *name);
void path_in(char *o, const char *root, const char *name);
int  protect_on(void);                            /* the switch for what protects the owner */
void changed_scan(void);
char *src_all(size_t *n);                         /* .kit/all, whole */
int  src_put(const char *root, const char *name, const void *d, size_t n);
int  tree_marks(int e);                           /* 1: marks of a clash stand in it */
uint64_t fnv(uint64_t h, const void *p, size_t n);
void keys_save(void);

/* src_diff.c */
char *merge3(const char *b, size_t bn, const char *o, size_t on, const char *t, size_t tn, size_t *rn, int *clashes, const char *ours, const char *theirs);
int  diff_say(const char *name, const char *a, size_t an, const char *b, size_t bn, int max);   /* lines as diff -u; the count of changed lines */

/* src_plan.c */
extern struct plan now, was;                      /* was: only filled when the build's own files are changed, else the same as now */
int  plan_make(void);
void plan_affected(void);
int  part_find(const char *path);
int  unit_affected(int u);
void closure(int u, int *v, int *n, int max);     /* every source file it is made of */
void closure_was(int on);
int  src_differs(int u, uint8_t *seen);
int  plan_strip(const char *path, const char *rt, char *o);
int  plan_run(const char *step, const char *rt, int orig, int (*run)(const char *cwd, int ac, char **av));

/* src_obj.c */
int  obj_same(const void *a, size_t n, const void *b, size_t m);  /* 1: the same object but for .note.dvlayout, the compiler's note of the structs */

/* the commands; each says "result ok ..." or "result failed ..." */
int cmd_devios(int argc, char **argv);
int build_errors(void);                           /* how many were said */
int src_build(char **only, int n);
int src_built(void);
int src_verify(char **only, int n);
int src_try(const char *path);
int src_look(const char *path, char *const *steps, int n);
int src_find(const char *kind, const char *word, const char *below, int max);
int src_outline(const char *name);
extern const char src_usage[];
#endif
