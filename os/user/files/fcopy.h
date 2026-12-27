/* fcopy.h -- Files' copy engine (user/files/fcopy.c): a list of items (a file, or a folder with what is in it) copied
 * in pieces on a worker thread, never a whole file in memory.  Only system calls (dv_*). */
#ifndef FCOPY_H
#define FCOPY_H
#include <stdint.h>
#include <stddef.h>

#define FC_PATH 1024                    /* = VFS_PATH_MAX */
#define FC_FILE 0
#define FC_DIR  1
#define FC_LINK 2
#define FC_W_READ  1                    /* where an error came from: reading the original */
#define FC_W_WRITE 2                    /* writing the copy */

struct fc_item {
    char *rel;                          /* the path below the job's roots: "" for the top item, "a/b.txt" */
    uint8_t kind;                       /* FC_* */
    uint8_t made;                       /* the worker made its copy (what a cancel removes) */
    uint32_t mode;
    uint64_t size, blocks;              /* blocks: 512-byte units the original takes */
};

struct fc_job {
    /* the UI thread's, before the start */
    char src[FC_PATH], dst[FC_PATH];    /* the top item and where its copy goes */
    char tmp[FC_PATH];                  /* "" or a hidden name next to dst: the top file is written there and renamed
                                         * over dst at the end (Replace keeps the old file until the copy is whole) */
    struct fc_item *items;
    int nitems, nfiles;
    int move;                           /* the originals go once everything is copied */
    uint64_t total;                     /* bytes of the files */
    char *buf;
    size_t cap;
    void (*tick)(struct fc_job *j);     /* the worker calls it about every 250 ms (it may only post to the UI thread) */
    void *user;
    /* the worker's */
    volatile uint64_t done;             /* bytes read so far */
    volatile int cur;                   /* the item being copied */
    volatile int cancel;                /* the UI thread sets it: the copy stops after the piece it is on */
    int err, where;                     /* the result (0, -ECANCELED, -errno) and FC_W_* */
    int skipped;                        /* links that could not be made */
    int kept;                           /* a move: originals that could not be removed after the copy */
    uint64_t t0_ns, last_ns;
};

int  fc_join(char *out, const char *root, const char *rel);     /* root + "/" + rel; -ENAMETOOLONG */
int  fc_copy_file(const char *src, const char *dst, const struct fc_item *it, int excl, struct fc_job *j);
/* every item; a failure or a cancel removes what the job made (and the originals stay) */
int  fc_run(struct fc_job *j);
#endif
