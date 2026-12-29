/* ext4_int.h -- the ext4 driver (ext4.ko, kernel/addons/disk/ext4*.c), shared between
 *   ext4.c        super block, groups, inodes, block maps, reading
 *   ext4_cache.c  the write-back block cache and the JBD2 journal
 *   ext4_dir.c    directories, linear and indexed (htree)
 *   ext4_alloc.c  free blocks and inodes
 *   ext4_write.c  everything that changes a file system, and the operations the VFS calls
 *   ext4_mod.c    the add-on
 * On-disk layout as in the Linux kernel's fs/ext4/ext4.h, ext4_extents.h and include/linux/jbd2.h (little-endian; the
 * journal big-endian).  Written for DeviOS; the directory hash functions in ext4_dir.c follow Linux's fs/ext4/hash.c
 * (GPL-2.0).
 *
 * THE MODEL (that of xfs_cache.c).  Every operation holds fs->oplk.  It changes metadata in cached blocks, and inodes,
 * extent lists, group counters in memory; nothing of that reaches the disk by itself.  A commit runs between operations:
 * it writes what is dirty in memory into the blocks (e4_prepare), the file data the new state refers to, and then all
 * dirty metadata blocks as one JBD2 transaction.  So the disk always holds a whole file system: after a power cut Linux,
 * e2fsck or this driver replays the journal and gets the state of the last commit. */
#ifndef EXT4_INT_H
#define EXT4_INT_H
#include "disk_int.h"
#include "debug.h"
#include "task.h"

#define E4_MAGIC 0xEF53
#ifndef EUCLEAN
#define EUCLEAN 117                   /* what is on the disk is damaged (Linux: "Structure needs cleaning") */
#endif

/* s_feature_compat */
#define EC_HAS_JOURNAL  0x0004u
#define EC_DIR_INDEX    0x0020u
#define EC_SPARSE2      0x0200u
#define EC_FAST_COMMIT  0x0400u
#define EC_ORPHAN_FILE  0x1000u
/* s_feature_incompat */
#define EI_FILETYPE     0x0002u
#define EI_RECOVER      0x0004u
#define EI_JOURNAL_DEV  0x0008u
#define EI_META_BG      0x0010u
#define EI_EXTENTS      0x0040u
#define EI_64BIT        0x0080u
#define EI_MMP          0x0100u
#define EI_FLEX_BG      0x0200u
#define EI_EA_INODE     0x0400u
#define EI_CSUM_SEED    0x2000u
#define EI_LARGEDIR     0x4000u
#define EI_INLINE_DATA  0x8000u
#define EI_ENCRYPT      0x10000u
#define EI_CASEFOLD     0x20000u
#define EI_READ  (EI_FILETYPE | EI_RECOVER | EI_META_BG | EI_EXTENTS | EI_64BIT | EI_MMP | EI_FLEX_BG | EI_EA_INODE | \
                  EI_CSUM_SEED | EI_LARGEDIR | EI_INLINE_DATA | EI_ENCRYPT | EI_CASEFOLD)
#define EI_WRITE (EI_FILETYPE | EI_RECOVER | EI_META_BG | EI_EXTENTS | EI_64BIT | EI_FLEX_BG | EI_CSUM_SEED)
/* s_feature_ro_compat */
#define ER_SPARSE       0x0001u
#define ER_LARGE_FILE   0x0002u
#define ER_HUGE_FILE    0x0008u
#define ER_GDT_CSUM     0x0010u
#define ER_DIR_NLINK    0x0020u
#define ER_EXTRA_ISIZE  0x0040u
#define ER_BIGALLOC     0x0200u
#define ER_METADATA_CSUM 0x0400u
#define ER_ORPHAN_PRESENT 0x10000u
#define ER_WRITE (ER_SPARSE | ER_LARGE_FILE | ER_HUGE_FILE | ER_GDT_CSUM | ER_DIR_NLINK | ER_EXTRA_ISIZE | \
                  ER_METADATA_CSUM | ER_ORPHAN_PRESENT)

/* super block fields used in several files */
#define SB_FREE_LO      0x0C
#define SB_FREE_INODES  0x10
#define SB_STATE        0x3A
#define SB_COMPAT       0x5C
#define SB_INCOMPAT     0x60
#define SB_ROCOMPAT     0x64
#define SB_LAST_ORPHAN  0xE8
#define SB_FREE_HI      0x158
#define SB_ORPHAN_INO   0x280
#define SB_CSUM         0x3FC

/* group flags */
#define EG_INODE_UNINIT 1
#define EG_BLOCK_UNINIT 2
#define EG_ITABLE_ZEROED 4

/* inode fields and flags */
#define I_MODE   0x00
#define I_UID    0x02
#define I_SIZE   0x04
#define I_ATIME  0x08
#define I_CTIME  0x0C
#define I_MTIME  0x10
#define I_DTIME  0x14
#define I_GID    0x18
#define I_LINKS  0x1A
#define I_BLOCKS 0x1C
#define I_FLAGS  0x20
#define I_BLOCK  0x28
#define I_GEN    0x64
#define I_ACL    0x68
#define I_SIZEHI 0x6C
#define I_BLKHI  0x74
#define I_ACLHI  0x76
#define I_UIDHI  0x78
#define I_GIDHI  0x7A
#define I_CSUMLO 0x7C
#define I_EXTRA  0x80
#define I_CSUMHI 0x82
#define I_CTIMEX 0x84
#define I_MTIMEX 0x88
#define I_ATIMEX 0x8C
#define I_CRTIME 0x90
#define I_CRTIMEX 0x94
#define EF_IMMUTABLE 0x10u           /* chattr +i: nobody changes, renames or deletes it (the image file under image-root is so) */
#define EF_APPEND   0x20u            /* chattr +a: written at its end only, never renamed or deleted */
#define EF_ENCRYPT  0x800u
#define EF_INDEX    0x1000u
#define EF_HUGE     0x40000u
#define EF_EXTENTS  0x80000u
#define EF_INLINE   0x10000000u

#define E4_EXT_MAGIC 0xF30A
#define E4_NOBLK 0ull                 /* block 0 is never a file's */
#define E4_MAXLEN 32768u              /* blocks of one extent (unwritten: one less) */

struct e4_ext { uint64_t pb; uint32_t lb, len; uint8_t unw; };

struct e4_ino {
    struct e4_ino *hnext, *lnext, *lprev, *dnext;
    uint32_t ino;
    uint8_t *raw;                     /* fs->isize bytes; i_block's extent root is written by e4_prepare */
    struct e4_ext *ex; uint32_t nex, capex;
    uint64_t *tb; uint32_t ntb, captb;       /* the extent tree's leaves (a block-mapped inode: its indirect blocks) */
    uint64_t *tn; uint32_t ntn, captn;       /* its index blocks, the lowest level first */
    uint32_t exlo;                    /* extents from here on differ from the tree on the disk */
    uint8_t loaded, compact;          /* ex is read; the leaves are full ones (as we write them) */
    uint8_t dirty;                    /* on fs->dil; 2: the extents too */
    uint8_t orphan;                   /* unlinked, still open: on the orphan list */
    uint8_t advice, dxbad;
    uint32_t opens;                   /* the VFS has it open (ext4_mod.c's hooks) */
    uint32_t ra_win;
    uint64_t wb, we;                  /* blocks kept for the file's next writes */
    uint32_t iseed;                   /* checksum seed of its blocks */
};
#define E4_ADV_NORMAL 0               /* as posix_fadvise */
#define E4_ADV_RANDOM 1
#define E4_ADV_SEQ    2

struct e4_grp {
    uint64_t bb, ib, it;
    uint32_t free, ifree, dirs, unused;
    uint32_t big;                     /* no free run is longer than this */
    uint32_t hint, ihint;             /* where to look first */
    uint16_t flags;
    uint8_t dirty;                    /* 1 counters, 2 block bitmap, 4 inode bitmap */
    uint64_t *busy;                   /* free blocks nobody may take now: freed, not committed yet; or kept for a file */
};

struct e4_page {
    uint64_t pg;                      /* the block */
    struct e4_page *hnext, *prev, *next;
    uint8_t *d;
    uint8_t *ck;                      /* the committed bytes, not yet at their place on the disk */
    uint32_t ino;                     /* data: whose */
    uint32_t opn;                     /* the operation that used it last */
    uint8_t state, flags;
    uint16_t used;                    /* COLD: first use (clock_ms / 256, never 0), 0: none yet */
};
#define EP_ORDERED 1
#define EP_INCKV   2                  /* in xc->ckv (never evicted) */
#define EP_PM      4                  /* d is a program frame, not from chunks */
#define EP_AHEAD   8                  /* read ahead and not used yet */
#define EP_OK      16                 /* its checksum was looked at */
#define EP_OUT     32                 /* written to its place since the mount (e4_check_disk) */

struct e4_cache;
#define E4_NWIN 32
struct e4_fs {
    blk_dev *dev;
    struct vfs_mnt *m;
    int rdonly;
    volatile int dead;                /* the journal could not be written: nothing is written any more */
    uint8_t sb[1024];
    int sbbad;                    /* its checksum is wrong */
    uint32_t bs, blog, spb;           /* block size, its log2, sectors a block */
    uint32_t first, bpg, ipg, isize, ipb, ngroups, descsize, dpb, gdtblocks, resgdt, firstmeta, firstino;
    uint32_t compat, incompat, rocompat, flags, wantextra;
    uint32_t clog;                    /* log2 blocks a cluster (bigalloc) */
    uint64_t blocks, overhead;
    uint32_t inodes;
    int csum;                         /* metadata_csum */
    int gdcsum;                       /* group checksums (either kind): the uninit flags count */
    uint32_t seed;
    uint32_t hseed[4]; uint8_t hver;
    /* counters */
    uint64_t free; uint32_t ifree;
    uint64_t rsv;                     /* the last free blocks: for metadata only */
    uint64_t npend;                   /* freed blocks that are still busy */
    int sbdirty;
    struct e4_grp *g;
    uint32_t *dg, ndg;                /* groups with dirty != 0 */
    uint32_t rotor;
    /* inodes */
    struct e4_ino *ih[1024];
    struct e4_ino *lru_head, *lru_tail;
    uint32_t ninodes;
    struct e4_ino *dil; uint32_t ndi, ntree;   /* dirty inodes; tree blocks they may write */
    struct e4_ino *win[E4_NWIN]; uint32_t winat;
    uint32_t *orph; uint32_t norph, caporph;   /* the on-disk orphan list, head first */
    uint32_t gen;
    struct kmutex oplk;
    int nrd;
    struct e4_cache *xc;
};
static inline struct e4_fs *E4(struct vfs_mnt *m) { return (struct e4_fs *)m->fs; }

/* --- ext4.c --- */
uint32_t e4_crc(uint32_t crc, const void *buf, size_t n);          /* CRC-32C, raw */
int  e4_iget(struct e4_fs *fs, uint64_t ino, struct e4_ino **out);
struct e4_ino *e4_inew(struct e4_fs *fs, uint32_t ino);            /* its cache entry, zeroed, nothing read */
void e4_idrop(struct e4_fs *fs, struct e4_ino *ip);
int  e4_iload(struct e4_fs *fs, struct e4_ino *ip);                /* the extents */
void e4_iseed(struct e4_fs *fs, struct e4_ino *ip);
void e4_icsum(struct e4_fs *fs, struct e4_ino *ip, uint8_t *raw);
int  e4_iplace(struct e4_fs *fs, uint32_t ino, uint64_t *blk, uint32_t *off);
uint64_t e4_bmap(struct e4_ino *ip, uint64_t lb, uint64_t *run, int *unw);   /* E4_NOBLK: a hole */
uint32_t e4_exfind(struct e4_ino *ip, uint64_t lb);
uint8_t *e4_gd(struct e4_fs *fs, uint32_t g, struct e4_page **pg, int *rc);
uint16_t e4_gdcsum(struct e4_fs *fs, uint32_t g, const uint8_t *d);
void e4_sbcsum(struct e4_fs *fs, uint8_t *sb);
int  e4_hassuper(struct e4_fs *fs, uint32_t g);
int  e4_inline(struct e4_fs *fs, struct e4_ino *ip, uint8_t **buf, uint32_t *len);   /* inline data, kmalloc'd */
static inline uint32_t e4_mode(const struct e4_ino *ip) { return get_le16(ip->raw + I_MODE); }
static inline uint64_t e4_size(const struct e4_ino *ip) { return get_le32(ip->raw + I_SIZE) | (uint64_t)get_le32(ip->raw + I_SIZEHI) << 32; }
static inline uint32_t e4_iflags(const struct e4_ino *ip) { return get_le32(ip->raw + I_FLAGS); }
static inline uint64_t e4_gfirst(const struct e4_fs *fs, uint32_t g) { return (uint64_t)g * fs->bpg + fs->first; }

/* --- ext4_cache.c --- */
static inline void e4_oplock(struct e4_fs *fs) { kmutex_lock(&fs->oplk); __atomic_add_fetch(&task_disk_locks, 1, __ATOMIC_RELAXED); }
static inline void e4_opunlock(struct e4_fs *fs) { __atomic_sub_fetch(&task_disk_locks, 1, __ATOMIC_RELAXED); kmutex_unlock(&fs->oplk); }
int  ec_open(struct e4_fs *fs);                                     /* the cache (nothing written) */
int  ec_journal(struct e4_fs *fs);                                  /* find it, replay it, start it */
void ec_close(struct e4_fs *fs);                                    /* unmount: all home, the journal empty */
void ec_free(struct e4_fs *fs);
int  bc_get(struct e4_fs *fs, uint64_t blk, struct e4_page **pg);   /* -EAGAIN: see ec_try */
int  bc_new(struct e4_fs *fs, uint64_t blk, struct e4_page **pg);   /* zeroed, nothing read; not dirty yet */
void bc_dirty(struct e4_fs *fs, struct e4_page *pg);                /* metadata, changed in place */
int  bc_rd(struct e4_fs *fs, uint64_t blk, uint32_t n, uint8_t *buf);
int  bc_data(struct e4_fs *fs, uint64_t blk, uint32_t n, const uint8_t *src, uint32_t ino, int ordered);
int  bc_part(struct e4_fs *fs, uint64_t blk, uint32_t off, uint32_t n, const uint8_t *src, int fresh, uint32_t ino, int ordered);
void bc_forget(struct e4_fs *fs, uint64_t blk, uint64_t n);
int  bc_has(struct e4_fs *fs, uint64_t blk);
void ec_ra(struct e4_fs *fs, uint32_t pages, uint64_t end);
void ec_next(struct e4_fs *fs, uint64_t pg, uint64_t stop);              /* the next windows, by a task of their own */
uint32_t ec_near(struct e4_fs *fs);
void ec_try(struct e4_fs *fs, int k);
int  ec_again(struct e4_fs *fs, int *k);
void ec_op_begin(struct e4_fs *fs);
void ec_op_end(struct e4_fs *fs);
int  ec_wbegin(struct e4_fs *fs, uint64_t blocks);                  /* oplock for a change; <0: not locked */
int  ec_busy(struct e4_fs *fs, uint64_t blk, uint32_t n);           /* freed: busy until its commit is on the disk */
int  ec_sync(struct e4_fs *fs);
int  ec_fsync(struct e4_fs *fs, uint32_t ino, int wait);
int  ec_quiet(struct e4_fs *fs);
int  e4_check_disk(uint32_t *checked, char *why, size_t cap);
/* 1 when this is the ext4 that holds DeviOS's image file, the one devios.efi reads at every start
 * (nvme.ko knows it from the map: nvme_img_host).  On it the super block never says "not unmounted" (RECOVER) while DeviOS writes:
 * devios.efi would refuse the image after a crash.  Its journal is replayed at a mount whenever it holds something */
int  e4_hidden(const struct e4_fs *fs);

/* --- ext4_dir.c --- */
struct e4_dent { uint32_t ino; uint8_t ft; uint8_t nl; };
int  e4_dlookup(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t *ino, uint8_t *ft);
int  e4_dnext(struct e4_fs *fs, struct e4_ino *dp, uint64_t *cookie, struct e4_dent *e, char *name);
int  e4_dempty(struct e4_fs *fs, struct e4_ino *dp);
int  e4_dadd(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t ino, uint8_t ft);
int  e4_ddel(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl);
int  e4_dset(struct e4_fs *fs, struct e4_ino *dp, const char *name, size_t nl, uint32_t ino, uint8_t ft);
int  e4_dinit(struct e4_fs *fs, struct e4_ino *dp, uint32_t parent);
int  e4_dparent(struct e4_fs *fs, struct e4_ino *dp, uint32_t parent);

/* --- ext4_alloc.c --- */
#define EA_META 1                                                   /* may take the last blocks */
uint32_t e4_balloc(struct e4_fs *fs, uint64_t goal, uint32_t want, int how, uint64_t *blk, int *rc);
int  e4_bfree(struct e4_fs *fs, uint64_t blk, uint64_t n);
void e4_unbusy(struct e4_fs *fs, uint64_t blk, uint32_t n);
void e4_mkbusy(struct e4_fs *fs, uint64_t blk, uint32_t n);
int  e4_ialloc(struct e4_fs *fs, uint32_t parent, int isdir, uint32_t *ino);
int  e4_ifree(struct e4_fs *fs, uint32_t ino, int isdir);
uint32_t e4_wintake(struct e4_fs *fs, struct e4_ino *ip, uint64_t goal, uint32_t want, uint64_t *blk);
void e4_winset(struct e4_fs *fs, struct e4_ino *ip, uint64_t blk, uint32_t n);
void e4_windrop(struct e4_fs *fs, struct e4_ino *ip);
void e4_gdirty(struct e4_fs *fs, uint32_t g, int what);
int  e4_groups_out(struct e4_fs *fs);                               /* e4_prepare: counters and checksums into the blocks */

/* --- ext4_write.c --- */
extern const struct vfs_fsops e4_fsops;
int  e4_prepare(struct e4_fs *fs);                                  /* what is dirty in memory into the blocks */
void e4_idirty(struct e4_fs *fs, struct e4_ino *ip, int what);
int  e4_grow(struct e4_fs *fs, struct e4_ino *dp, uint32_t *lb, struct e4_page **pg);   /* a directory's next block */
int  e4_orphans(struct e4_fs *fs);                                  /* mount: finish what a crash left open */
#endif
