/* ntfs_int.h -- the NTFS add-on's own structures: ntfs.c reads, ntfs_write.c writes, ntfs_mod.c is the add-on.
 *
 * Own code for DeviOS, written from the published layout of NTFS 3.1 (no code of Linux's fs/ntfs3 or of ntfs-3g
 * is in it.
 *
 * A node is named by its MFT record number (48 bits); the root folder is record 5.  Records 0-15 are the volume's
 * own files ($MFT, $Bitmap ...): they are never shown, looked up or changed.  All calls of one volume run under its
 * lock (nt_fs.lk), taken by ntfs_mod.c's wrappers; nothing here sleeps on anything but the disk. */
#ifndef NTFS_INT_H
#define NTFS_INT_H
#include <stdint.h>
#include <stddef.h>

/* the volume's own files */
#define NT_MFT       0
#define NT_MFTMIRR   1
#define NT_LOGFILE   2
#define NT_VOLUME    3
#define NT_ROOT      5
#define NT_BITMAP    6
#define NT_BOOT      7
#define NT_SECURE    9
#define NT_UPCASE   10
#define NT_EXTEND   11
#define NT_FIRST_USER 16        /* records below are hidden and never changed */
#define NT_FIRST_FREE 24        /* new records are never taken below this one (16-23 stay reserved, as Windows does) */

/* attribute types */
#define AT_STD      0x10
#define AT_LIST     0x20
#define AT_FNAME    0x30
#define AT_OBJID    0x40
#define AT_SECDESC  0x50
#define AT_VNAME    0x60
#define AT_VINFO    0x70
#define AT_DATA     0x80
#define AT_IROOT    0x90
#define AT_IALLOC   0xA0
#define AT_BITMAP   0xB0
#define AT_REPARSE  0xC0
#define AT_EAINFO   0xD0
#define AT_EA       0xE0
#define AT_END      0xFFFFFFFFu

/* attribute flags */
#define AF_COMPRESSED 0x0001
#define AF_ENCRYPTED  0x4000
#define AF_SPARSE     0x8000

/* file attributes ($STANDARD_INFORMATION, $FILE_NAME) */
#define FA_READONLY   0x0001
#define FA_HIDDEN     0x0002
#define FA_SYSTEM     0x0004
#define FA_ARCHIVE    0x0020
#define FA_SPARSE     0x0200
#define FA_REPARSE    0x0400
#define FA_COMPRESSED 0x0800
#define FA_ENCRYPTED  0x4000
#define FA_DIR_INDEX  0x10000000u   /* $FILE_NAME: a folder */

/* record flags */
#define RF_INUSE 0x0001
#define RF_DIR   0x0002

/* $FILE_NAME name spaces */
#define NS_POSIX 0
#define NS_WIN32 1
#define NS_DOS   2
#define NS_BOTH  3

/* $VOLUME_INFORMATION flags */
#define VF_DIRTY 0x0001

/* reparse tags */
#define RT_MOUNT   0xA0000003u      /* a junction (or a volume's mount point) */
#define RT_SYMLINK 0xA000000Cu
#define RT_LXLINK  0xA000001Du      /* WSL's symlink: the target in UTF-8 */
#define RT_WOF     0x80000017u      /* Windows' compact files ("compact /exe") */
#define RT_DEDUP   0x80000013u

#define NT_MREF(x) ((x) & 0x0000FFFFFFFFFFFFull)
#define NT_NAME_MAX 255             /* UTF-16 units of one name */

/* what a node is to the VFS */
#define NK_REG 1
#define NK_DIR 2
#define NK_LNK 3

struct nt_run { uint64_t vcn, len; int64_t lcn; };          /* lcn -1: a hole */
struct nt_runs { struct nt_run *r; uint32_t n, cap; };

/* one attribute with all its pieces (an attribute list may spread a long runlist over several records) */
struct nt_attr {
    uint32_t type;
    uint8_t  nonres;
    uint8_t  cu_shift;              /* compressed: a unit is 2^cu_shift clusters */
    uint16_t flags;                 /* AF_* */
    uint64_t size, alloc, init, comp;
    uint8_t *val;                   /* resident: a copy of the value */
    uint32_t vlen;
    struct nt_runs runs;
    uint64_t rec;                   /* the record of its first piece (lowest VCN 0) */
    uint32_t pieces;                /* how many records hold it */
};

/* what one file is (a small cache of them in nt_fs; changed files are dropped from it) */
struct nt_node {
    uint64_t ino;                   /* 0: a free slot */
    uint32_t stamp;
    uint16_t seq, rflags;
    uint32_t fattr;
    uint32_t secid;                 /* $STANDARD_INFORMATION's security id (new files copy their folder's) */
    int64_t  t_cr, t_mod, t_chg, t_acc;     /* NTFS time: 100 ns since 1601 */
    uint32_t nlink;
    uint32_t reparse;               /* its tag, or 0 */
    int      kind;                  /* NK_* */
    int      special;               /* 0, or why its data cannot be read: -EOPNOTSUPP (Windows' compact file,
                                     * deduplicated), -EACCES (encrypted) */
    int      has_list;              /* an attribute list: the record is spread over others */
    uint64_t parent;                /* the folder of its first name that is not a DOS name */
    struct nt_attr data;            /* the unnamed $DATA */
    uint8_t *iroot;                 /* folders: the value of $INDEX_ROOT $I30 */
    uint32_t iroot_len;
    struct nt_attr ialloc;          /* $INDEX_ALLOCATION $I30 (nonres 0, size 0: none) */
    uint8_t *ibmp;                  /* $BITMAP $I30 */
    uint32_t ibmp_len;
    uint8_t *rp;                    /* the $REPARSE_POINT value (links turn it into text when asked) */
    uint32_t rplen;
};

#define NT_RCACHE 256               /* records kept */
#define NT_ICACHE 16                /* index blocks kept */
#define NT_NCACHE 32                /* nodes kept */
#define NT_BMW 65536                /* bytes of $Bitmap kept (ntfs_write.c) */

struct nt_fs {
    void    *dev;                   /* blk_dev */
    uint32_t sec, clus, rec, idx;   /* bytes: sector, cluster, MFT record, index block */
    uint32_t idx_vcn;               /* bytes in one VCN of an index allocation */
    uint32_t cshift;                /* clus == 1 << cshift */
    uint64_t nclus, vbytes;
    uint64_t mft_lcn, mirr_lcn, serial;
    uint8_t  ver_major, ver_minor;
    uint16_t vflags;                /* $VOLUME_INFORMATION's flags as found at the mount */
    char     label[3 * 128 + 1];
    uint16_t *upcase;
    uint32_t nupcase;
    struct nt_runs mft;
    uint64_t mft_bytes;             /* $MFT's data size */
    uint32_t mirr_recs;             /* records that $MFTMirr copies */
    /* caches */
    uint32_t clock;
    uint64_t rc_no[NT_RCACHE];      /* ~0: empty */
    uint8_t *rc_buf;                /* NT_RCACHE records */
    uint64_t ic_dir[NT_ICACHE], ic_vcn[NT_ICACHE];
    uint32_t ic_stamp[NT_ICACHE];
    uint8_t *ic_buf;                /* NT_ICACHE index blocks */
    struct nt_node nodes[NT_NCACHE];
    uint8_t *cu_buf, *cu_in;        /* one compression unit, decompressed and as stored */
    uint64_t cu_ino, cu_vcn;        /* which unit cu_buf holds (cu_ino 0: none) */
    uint8_t *tmp;                   /* one record, for the calls that walk records */
    uint8_t *tmp2;
    /* the state at the mount */
    int      rdonly;
    int      dirty, hibernated, log_unclean;
    char     why_ro[96];            /* plain words: why it is mounted read only (empty: asked so, or it is writable) */
    uint32_t n_wof, n_enc;          /* files seen that cannot be read */
    uint32_t n_stale;               /* records read whose own number field is stale (noted once) */
    int64_t  free_clusters;         /* -1: not counted yet */
    /* writing (ntfs_write.c) */
    struct nt_runs mirr;            /* $MFTMirr's clusters */
    struct nt_runs bmruns;          /* $Bitmap's clusters */
    uint64_t bm_bytes;              /* $Bitmap's size */
    uint8_t *bm_buf;                /* a window of $Bitmap (NT_BMW bytes) */
    uint64_t bm_at;                 /* its byte offset in $Bitmap, ~0: none */
    int      bm_dirty;
    struct nt_attr mftbm;           /* $MFT's $BITMAP: which records are in use */
    uint64_t alloc_hint;            /* where the next cluster search starts */
    uint64_t mft_hint;
    uint64_t dup[32];               /* files whose names' copies in their folders wait for new sizes and times */
    int      ndup;
    uint32_t errors;                /* writes that failed half way: the volume stays marked dirty */
    void    *lk;                    /* struct kmutex (ntfs_mod.c) */
};

/* ntfs.c */
int  nt_probe_boot(const uint8_t *b, uint64_t dev_bytes);
int  nt_open(struct nt_fs *fs, void *dev, uint64_t dev_bytes);   /* reads the boot sector, $MFT, $UpCase, $Volume */
void nt_close(struct nt_fs *fs);
int  nt_rec_get(struct nt_fs *fs, uint64_t no, uint8_t *out);    /* a copy of record no, fixed up and checked */
struct nt_node *nt_node_get(struct nt_fs *fs, uint64_t ino, int *err);
void nt_node_drop(struct nt_fs *fs, uint64_t ino);
int  nt_lookup(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, uint64_t *ino);
int  nt_readdir(struct nt_fs *fs, uint64_t dir, uint64_t *cookie, char *name, size_t cap, uint64_t *ino, int *kind);
long nt_read(struct nt_fs *fs, uint64_t ino, void *buf, size_t n, uint64_t off);
int  nt_attr_get(struct nt_fs *fs, uint64_t ino, uint32_t type, const uint16_t *name, uint32_t nlen, struct nt_attr *out);
void nt_attr_free(struct nt_attr *a);
int  nt_attr_read(struct nt_fs *fs, const struct nt_attr *a, uint64_t off, void *buf, size_t n);
int  nt_runs_read(struct nt_fs *fs, const struct nt_runs *rl, uint64_t off, void *buf, size_t n);
int  nt_count_free(struct nt_fs *fs, uint64_t *out);
int64_t nt_unix_time(int64_t t);
int64_t nt_from_unix(int64_t s);
int  nt_utf8_to16(const char *s, size_t n, uint16_t *out, int cap);
int  nt_16_to_utf8(const uint16_t *s, int n, char *out, size_t cap);
int  nt_name_cmp(const struct nt_fs *fs, const uint16_t *a, int al, const uint16_t *b, int bl, int ic);
int  nt_collate(const struct nt_fs *fs, const uint16_t *a, int al, const uint16_t *b, int bl);
uint8_t *nt_rec_attr(uint8_t *rec, uint32_t size, uint8_t *prev);  /* the next attribute header in a record, 0 at the end */
int  nt_fixup(uint8_t *b, uint32_t size, int store);
int  nt_check_state(struct nt_fs *fs);              /* fills dirty, hibernated, log_unclean */
int  nt_top_has(struct nt_fs *fs, const char *name);/* the root folder holds this name (any case) */
struct vfs_stat;
int  nt_getattr(struct nt_fs *fs, uint64_t ino, struct vfs_stat *st);
int  nt_readlink(struct nt_fs *fs, uint64_t ino, char *buf, size_t cap);
/* everything about record no that reading it looks at, one fact a line through out (no names); /proc/ntfs "why" */
void nt_why(struct nt_fs *fs, uint64_t no, void (*out)(void *, const char *), void *arg);

/* ntfs_write.c */
int  nt_mount_rw(struct nt_fs *fs);                 /* marks the volume dirty, empties a clean $LogFile */
int  nt_unmount_rw(struct nt_fs *fs);               /* writes what waits, clears the dirty mark */
long nt_write(struct nt_fs *fs, uint64_t ino, const void *buf, size_t n, uint64_t off);
int  nt_truncate(struct nt_fs *fs, uint64_t ino, uint64_t len);
int  nt_create(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, int is_dir, uint64_t *ino);
int  nt_unlink(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, int is_rmdir);
int  nt_rename(struct nt_fs *fs, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl);
int  nt_set_mtime(struct nt_fs *fs, uint64_t ino, int64_t unix_s);
int  nt_set_readonly(struct nt_fs *fs, uint64_t ino, int ro);
int  nt_sync(struct nt_fs *fs);

#endif /* NTFS_INT_H */
