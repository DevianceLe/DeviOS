/* dvmake.h -- dvmake, DeviOS's build tool (a build-file runner).
 *
 * Provider: user/build/dvmake.c: the portable core; since stage 9
 *           user/build/dvbuild.c is the OS host, a ring-3 program in package
 *           pkg-build: `dvmake`, `devios-rebuild`, the selfbuild=1 mode, which
 *           kernel/addons/update/buildhook.c starts; the same core
 *           over libc on the PC.
 *
 * THE BUILD FILE (build.dv at the tree's root; docs/selfbuild.md)
 *   One statement per line; a backslash at the end of a line joins the next.
 *   '#' starts a comment.  Leading blanks are ignored.
 *
 *   NAME = text      NAME := text      NAME += text      NAME ?= text
 *        make's variables: '=' expands when used, ':=' when assigned.
 *        $(NAME) ${NAME} $X, $(NAME:.o=.c), $$, and the functions wildcard,
 *        sort, foreach, if, filter, filter-out, addprefix, addsuffix,
 *        patsubst, subst, notdir, basename, dir, strip, firstword, words,
 *        shell (always empty: dvmake runs no shell).
 *        Variables given on the command line (NAME=VALUE) win over the files.
 *   ifeq (A,B) / ifneq (A,B) / ifdef NAME / ifndef NAME / else / endif
 *   include FILE... / -include FILE...
 *        FILE may end in a '*' pattern (kernel/mk/ *.mk without the blank).  A file whose name
 *        ends in .dv is a build file; any other (Makefile, *.mk) is read the
 *        way make reads it, but only for its variables: its rules and their
 *        TAB-led recipes are skipped.  That is how build.dv shares KOBJS,
 *        R3_KOBJS and the flags with the PC's Makefile.
 *   step NAME        a named step (top level only).  Each finished step is
 *                    reported (the self-build prints "selfbuild: step NAME ok").
 *   need PROG...     the step needs these programs (found in PATH).  When one
 *                    is missing the step fails -- or, in stand-in mode, runs
 *                    its stand-in lines instead.
 *   run PROG ARG...  run a program in the current directory (see cd); a
 *                    non-zero exit fails the step.
 *   cd DIR           the directory later runs use (relative to the root).
 *   for V in WORDS... / end        the lines between, once per word ($(V)).
 *   repeat N / end   the lines between, until a `ksyms` finds the table
 *                    settled (then it leaves the loop) -- at most N times.
 *   uptodate OUT IN...   inside for: skip the rest of this pass when OUT is
 *                    newer than every IN (incremental rebuilds).
 *   output REPO DISK declare an output: REPO path, DISK path on the OS disk
 *                    or '-' (selfbuild/outputs.txt).
 *   standin FROM TO  stand-in mode only: copy FROM (a path on the builder's
 *                    disk) to TO when the step could not make TO itself.  A
 *                    step whose tool is missing, or (stand-in mode keeps
 *                    going) one of whose runs failed, ends with a second pass
 *                    over its standin, carry and chmod lines (the step's
 *                    top-level ones: not in loops; conditionals are not
 *                    evaluated in that pass, so keep them out of ifeq).
 *   carry FROM TO    copy FROM (a path on the builder's disk) to TO: for
 *                    outputs no tool in the OS can make (logged as carried).
 *   Built-in commands (no program runs):
 *     mkdir DIR...   rm FILE...   cp FROM TO   chmod +x FILE...
 *     echo TEXT      write FILE TEXT          cmp A B (fails when they differ)
 *     elf2bin ELF BIN        the flat image of an ELF, as `objcopy -O binary`
 *                            makes it (GNU ld's own --oformat binary skips its
 *                            string merging, so it is not used)
 *     kmax KERNEL STAGE2     the kernel against stage 2's "KMAX" load limit
 *                            and kernel layout 2's "DVKL" header
 *     ksyms --placeholder C  the empty symbol table (tools/mksyms.py)
 *     ksyms ELF C            the kernel's symbol table (v2: every function and
 *                            data object, statics as file.c:name; format in
 *                            kernel/ksyms.c): leaves `repeat` when the table
 *                            linked into ELF is ELF's own, otherwise writes C
 *                            for the next link
 *     panicart PNG C         the panic picture (tools/art/mkpanicart.py)
 *     kabi SRC OUT [VAR]     the module ABI hash (tools/kabi.py): FNV-1a 64
 *                            of SRC and the headers it includes, written to
 *                            OUT as KABI_HASH; VAR gets its 16 hex digits
 *     packages PKGDIR OUTDIR LIST   every PKGDIR/<name>.pkg becomes the
 *                            package manifest OUTDIR/<name>.json (with each
 *                            file's size and SHA-256), LIST one line each
 *                            "<name> <kind> OUTDIR/<name>.json" (docs/packages.md)
 *     tar OUT MEMBER...      a ustar archive, members in the order given:
 *                            NAME=PATH stores the file PATH as NAME; mode
 *                            0644, owner 0, time 0 (the same files, the same
 *                            bytes)
 *     dvpatch [--kabi HASH] [--no-layout] PREV NEW OUT RESULT OBJ...
 *                            the core's live patch (user/build/dvpatch.c): PREV the previous
 *                            release's kobj.tar unpacked ("-": none), NEW this build's
 *                            objects; writes OUT only when the core can be
 *                            patched live (and declares it an output), and
 *                            always RESULT, whose first line is
 *                            "core-patch <from> -> this: <n> functions" or
 *                            "core-patch none (<reason>)" (dvmake.c says more)
 *
 * Plain C of the round-start compiler's subset ("bootstrap rule"): no function-like macros,
 * designated initializers, compound literals or variadic definitions, no system headers. */
#ifndef DVMAKE_H
#define DVMAKE_H

/* what dvmake needs from the system it runs on */
struct dvm_host {
    void *ctx;
    /* zeroed memory, 0 when there is none */
    void *(*alloc)(void *ctx, unsigned long n);
    void  (*release)(void *ctx, void *p);
    /* a whole file: *data from alloc with a NUL after the bytes; 0 or < 0 */
    int   (*read_file)(void *ctx, const char *path, char **data, unsigned long *len);
    /* create or replace; exec: mode 0755 instead of 0644 */
    int   (*write_file)(void *ctx, const char *path, const char *data, unsigned long len, int exec);
    /* 1 a file, 2 a directory, 0 missing; *mtime in the host's units (only compared), *size in bytes */
    int   (*stat)(void *ctx, const char *path, long *mtime, unsigned long *size);
    /* the names in dir (no "." or ".."), each with a NUL, then one more NUL;
     * from alloc; the count, or < 0 */
    int   (*list_dir)(void *ctx, const char *dir, char **names);
    int   (*mkdir_p)(void *ctx, const char *path);
    int   (*remove)(void *ctx, const char *path);
    int   (*make_exec)(void *ctx, const char *path);
    /* a program by name (PATH) or path: its full path in out; 0, or < 0 */
    int   (*find_prog)(void *ctx, const char *name, char *out, unsigned long cap);
    /* run argv in the absolute directory cwd, its output into the build log:
     * the exit status 0..255, 128+N for a signal, or < 0 when it could not start */
    int   (*run)(void *ctx, const char *cwd, int argc, char **argv);
    /* one line for the build log (and the console); no newline */
    void  (*log)(void *ctx, const char *line);
    long  (*now_ms)(void *ctx);
    /* zlib inflate: *out from alloc; 0 or < 0 */
    int   (*inflate)(void *ctx, const void *in, unsigned long n, void **out, unsigned long *outlen,
                     unsigned long max);
    /* Ctrl-C and the like: non-zero stops the build */
    int   (*interrupted)(void *ctx);
    /* a step ended: how = 0 ok, 1 by stand-ins, 2 failed */
    void  (*step_end)(void *ctx, const char *name, int how, long ms, const char *why);
};

#define DVM_MAX_OUTPUTS 64          /* stand-ins and carried files */
#define DVM_MAX_ALL_OUTPUTS 32768   /* outputs */
#define DVM_OUT_PATH 256
#define DVM_MAX_VARS    16

struct dvm_opts {
    const char *root;           /* the source tree (absolute, no trailing '/') */
    const char *file;           /* the build file, relative to root ("build.dv") */
    int standin;                /* stand-in mode (also keeps going inside a step) */
    int dry_run;                /* print the commands, run nothing */
    int nvars;
    const char *vars[DVM_MAX_VARS];     /* "NAME=VALUE" from the command line */
    const char *only;           /* run only this step (0 = all) */
};

struct dvm_result {
    int  ok;                    /* 1 when every step finished */
    int  standins;              /* steps finished by stand-ins */
    int  runs, run_failures;    /* programs started, and how many failed */
    char failed_step[64];
    char reason[256];
    /* the outputs: lists that grow as needed (from the host's alloc;
     * the ports install thousands of files), up to DVM_MAX_ALL_OUTPUTS */
    int  noutputs, outcap;
    char (*out_repo)[DVM_OUT_PATH];
    char (*out_disk)[DVM_OUT_PATH];
    char *out_how;                      /* 'b' built, 's' stand-in, 'c' carried */
    char cc[256], as[256], ld[256];     /* the programs `need cc/as/ld` found */
};

/* Run the build file.  0 when it finished, else < 0 (res says where). */
int dvm_build(struct dvm_host *h, const struct dvm_opts *o, struct dvm_result *res);

/* Parallel `for` loops.  A host that can run several jobs at
 * once (the self-build: up to selfbuild.jobs programs at once, user/build/
 * dvbuild.c) sets this before dvm_build and clears it after.
 * A `for` whose body is only `uptodate` and `run` lines then starts each pass
 * as a job (the pass's runs one after another, in the loop's directory) with
 * up to `slots` jobs at once; the loop ends when every job has ended.  Any
 * other loop, dry runs and stand-in mode stay one program at a time.  A new
 * type and a new global, so the core stays live-patchable (no layout change). */
struct dvm_par {
    void *ctx;
    int slots;                  /* jobs at once; < 2: one program at a time */
    /* start a job (copy what is needed: the arrays are freed on return):
     * 0, or < 0 when it cannot (dvmake then runs that pass itself) */
    int (*start)(void *ctx, long tag, const char *cwd, int ncmd, const int *argc, char **const *argv);
    /* wait for a started job to end: *tag, and *status 0, or the first failing
     * command's exit status (128+N for a signal, < 0 it could not start); 0, or
     * < 0 when no job runs */
    int (*wait)(void *ctx, long *tag, int *status);
};
void dvm_set_par(const struct dvm_par *p);      /* 0: one program at a time */

/* Somebody who reads along: each statement of a step (word[0..wl) and its expanded words) before it is done; with
 * dry_run that is the whole build as a list, and nothing is run (apps/appkit/src_plan.c: which part a file ends up in). */
struct dvm_watch {
    void *ctx;
    void (*line)(void *ctx, const char *step, const char *cwd, const char *word, unsigned long wl, int argc, char **argv);
};
void dvm_set_watch(const struct dvm_watch *w);  /* 0: nobody */

/* (stage 9) the SHA-256 of data[0..n): 32 bytes in out */
void dvm_sha256(const void *data, unsigned long n, unsigned char *out);

#endif /* DVMAKE_H */
