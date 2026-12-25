/* dvpatch.h -- the live-patch maker, `dvpatch`.
 *
 * dvpatch compares the previous release's core objects (built with
 * -ffunction-sections -fdata-sections) with this build's, function by
 * function, and writes a `.dvlp` live patch: an ELF64 relocatable holding the
 * changed functions and what they need, linked against the running core's
 * symbol table (ksyms v2) by kernel/addons/update/livepatch.c.  When the change cannot be
 * patched live it says why (`core-patch none (<reason>)`), and the release
 * ships only its `core` package, applied by a restart the owner chooses.
 *
 * Users: the self-build (dvmake's built-in `dvpatch`), and the PC's
 * tools/dvpatch.  Portable C of the
 * round-start compiler's subset (user/build/dvmake.h): no system headers.
 *
 * THE .dvlp FILE (the kernel side is kernel/livepatch.h)
 *   sections   every changed function's own section (.text.<name>), every
 *              new function and new variable it needs, the string pools and
 *              anonymous tables (switch tables) it uses, then
 *   .dvlp      struct dvlp_info (88 bytes), the struct dvlp_func array
 *              (48 bytes each), the names; pointers by R_X86_64_64
 *   .dvlp.relmask (not loaded) "DVRM", u32 count, then per function: u32 n,
 *              n x u32 (offset | width << 24): the relocated fields of the
 *              function in the `from` core, zeroed before old_hash is taken
 *   symbols    undefined: the running core's symbols, by ksyms v2 key
 *              ("kmalloc", "net_ip.c:arp_age"); global defined: what this
 *              patch adds (new functions and variables, by key), which later
 *              patches may use; local defined: the replacement bodies.
 *   old_hash   the first 16 bytes of the SHA-256 of the function's bytes in
 *              the `from` core with its relocated fields zeroed: the same
 *              whether the running core is the `from` build itself or an
 *              older build with patches up to `from` applied.
 *
 * VERSION 2, for a `from` core that has the add-on livepatch.ko (kernel/lphook.c):
 *   .dvlp      200 bytes: the 88 of version 1, then u32 values, u32 pieces of code, a pointer to each array, the
 *              add-on's name (24, "" for the core), what it is made from and what it makes (32 each: the core's ids as
 *              module.c's mod_core_id says them, 16 hex digits; an add-on's: the SHA-256 of its .ko files)
 *   values     struct dvlp_val (32 bytes: where, with what, size, 0, name), written while all CPUs stand still:
 *              a constant whose contents changed keeps its address (so a table that was registered at the start is
 *              the new one at once), and a variable with DV_NEWVAL gets its new initial value.  One without contents
 *              (size 0) is only a name for later patches: a function-local static has another number now; "where" 0:
 *              the name is a new variable's that this patch does not carry
 *   code       DV_ATPATCH's functions, called after that, at the same stop
 *   and in a function's record, at byte 36: 1: its old body may still be in use when the patch goes in (DV_INUSE_OK)
 * AN ADD-ON'S PATCH (opts.mod) is made from its two .ko files alone: every symbol the old one defines is the running
 * add-on's, every other undefined one is an export of the core or of an add-on it uses already. */
#ifndef DVPATCH_H
#define DVPATCH_H

struct dvp_host {
    void *ctx;
    void *(*alloc)(void *ctx, unsigned long n);          /* zeroed; 0 when short */
    void  (*release)(void *ctx, void *p);
    /* a whole file: *data from alloc with a NUL after it; 0, or < 0 */
    int   (*read_file)(void *ctx, const char *path, char **data, unsigned long *len);
    int   (*write_file)(void *ctx, const char *path, const char *data, unsigned long len);
    void  (*log)(void *ctx, const char *line);           /* one line, no newline */
};

struct dvp_opts {
    const char *old_dir;        /* the `from` release's objects: <old_dir>/<name> */
    const char *new_dir;        /* this build's objects: <new_dir>/<name> */
    int nobjs;
    char **objs;                /* object names, e.g. "task.o" (in link order) */
    const char *old_elf;        /* the `from` release's kernel.elf */
    const char *from_rel;       /* "r141" */
    const char *to_rel;         /* "r142" */
    const char *kabi;           /* KABI_HASH (16 hex) or 0 */
    const char *out;            /* the .dvlp to write (nothing is written unless DVP_OK) */
    int no_layout;              /* objects without .note.dvlayout (gcc): skip check 2, with a warning */
    int verbose;                /* log every changed function */
    const char *new_elf;        /* this build's kernel.elf: for the core's ids (version 2); 0: the ids stay empty */
    /* an add-on's patch: its name; old_elf and new_elf are its .ko files, old_dir, new_dir, objs and kabi are not used */
    const char *mod;
};

#define DVP_OK      0           /* a patch was written; why: the changed functions that only run at the start, "" none */
#define DVP_NONE    1           /* not patchable: why says the first reason */
#define DVP_SAME    2           /* the core (or the add-on) did not change */
#define DVP_ERROR   (-1)        /* bad input: why says what */

#define DVP_MAX_FUNCS 512       /* contract 5.4, rule 6 */

int dvp_build(const struct dvp_host *h, const struct dvp_opts *o, char *why, unsigned long cap);
/* the id of a linked core as module.c's mod_core_id() makes it, 16 hex digits into id (17 bytes); 0, or -1 */
int dvp_core_id(const struct dvp_host *h, const char *elf, char *id, char *why, unsigned long cap);

#endif
