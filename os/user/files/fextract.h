/* fextract.h -- Files' "Extract here" (user/files/fextract.c): an archive unpacked by Alpine's tools (tar, unzip, gzip, xz,
 * bzip2, zstd from the package pkg-unix-tools) run as a child process, on Files' worker thread.  Only system calls (dv_*).
 * */
#ifndef FEXTRACT_H
#define FEXTRACT_H
#include <stdint.h>
#include <stddef.h>

#define FX_PATH 1024                    /* = VFS_PATH_MAX */
#define FX_NAME 255                     /* = VFS_NAME_MAX */
#define FX_LINE 240

/* what an archive is, by its name (case ignored) */
enum { FX_NONE, FX_ZIP, FX_TAR, FX_TGZ, FX_TXZ, FX_TBZ, FX_TZST, FX_GZ, FX_XZ, FX_BZ2, FX_ZST, FX_NOTOOL };

/* fx_run's results besides 0 and -errno (a step of Files' own: the hidden folder, a move) */
#define FX_E_TOOL   (-1000)             /* the tool ended with an error: status and line say which */
#define FX_E_EMPTY  (-1001)             /* there was nothing in it */
#define FX_E_NOTOOL (-1002)             /* the tool is not installed (tool says which) */

struct fx_job {
    char src[FX_PATH];                  /* the archive, a whole path */
    /* the results */
    int err;                            /* 0 or FX_E_* or -errno */
    int status;                         /* the tool's exit status (-1: it was ended by a signal) */
    int warned;                         /* it unpacked, but the tool warned (unzip's 1, gzip's and xz's 2) */
    const char *tool;                   /* FX_E_NOTOOL: the program that is missing ("unzip") */
    char line[FX_LINE];                 /* the tool's first error line, "" none */
    char made[FX_PATH];                 /* what is beside the archive now */
};

/* FX_* for a name; *ext: the length of the archive's ending (".tar.gz": 7); FX_NOTOOL for .7z and .rar */
int  fx_kind(const char *name, int *ext);
/* the programs a kind needs: the one that runs, and the one tar runs for it (0 none) */
void fx_tools(int kind, const char **prog, const char **helper);
/* 0 and its path when the program is installed (/usr/bin, /bin), else -ENOENT */
int  fx_find(const char *prog, char *out, size_t cap);
/* the first missing program of a kind, 0 when they are all there */
const char *fx_missing(int kind);
/* a free name in dir for name: "name", then "name (2).ext", "name (3).ext" ... (a folder: no .ext) */
int  fx_free_name(const char *dir, const char *name, int is_dir, char *out, size_t cap);
/* a file or a folder with all in it, links not followed */
int  fx_remove(const char *path);
/* unpack j->src beside it (the whole job; 0 or j->err) */
int  fx_run(struct fx_job *j);
#endif
