/* xfs_int.h -- the XFS v5 driver, shared between xfs.c (mount, inodes,
 * reading), xfs_alloc.c (free space, inode chunks, AG btrees) and
 * xfs_write.c (file and directory writes).  On-disk layout as in the Linux
 * kernel's xfs_format.h / xfs_da_format.h; all big-endian except the CRCs.
 *
 * Model: every write goes straight to the disk, in an order that leaves at
 * worst leaked space after a crash (space is taken in the AG btrees before
 * it is used, and given back only after nothing refers to it).  The free
 * space and inode chunks of an AG are held in memory as sorted arrays; on
 * every change the AG's btrees are rebuilt from them over the same blocks
 * (taking or giving AGFL blocks), and the AGFL refilled to the minimum the
 * Linux kernel wants.  The log is never written: a file system is only
 * mounted writable when its log is clean, and stays clean. */
#ifndef XFS_INT_H
#define XFS_INT_H
#include "disk_int.h"
#include "debug.h"
#include "task.h"
#include "tls.h"

#define XFS_SB_MAGIC    0x58465342u
#define XFS_AGF_MAGIC   0x58414746u
#define XFS_AGI_MAGIC   0x58414749u
#define XFS_AGFL_MAGIC  0x5841464cu
#define XFS_ABTB_MAGIC  0x41423342u   /* AB3B */
#define XFS_ABTC_MAGIC  0x41423343u   /* AB3C */
#define XFS_IBT_MAGIC   0x49414233u   /* IAB3 */
#define XFS_FIBT_MAGIC  0x46494233u   /* FIB3 */
#define XFS_BMAP_MAGIC  0x424d4133u   /* BMA3 */
#define XFS_DIR3_BLOCK  0x58444233u   /* XDB3 */
#define XFS_DIR3_DATA   0x58444433u   /* XDD3 */
#define XFS_DIR3_FREE   0x58444633u   /* XDF3 */
#define XFS_DIR3_LEAF1  0x3df1
#define XFS_DIR3_LEAFN  0x3dff
#define XFS_DA3_NODE    0x3ebe
#define XFS_SYMLINK_MAGIC 0x58534c4du /* XSLM */
#define XFS_DINODE_MAGIC 0x494e

#define NULLAGBLOCK 0xffffffffu
#define NULLAGINO   0xffffffffu
#define NULLFSBLOCK 0xffffffffffffffffull

/* feature bits */
#define XFS_SB_VERSION_NUMBITS 0x000f
#define RO_FINOBT   0x1u
#define RO_RMAPBT   0x2u
#define RO_REFLINK  0x4u
#define RO_INOBTCNT 0x8u
#define IN_FTYPE    0x1u
#define IN_SPINODES 0x2u
#define IN_META_UUID 0x4u
#define IN_BIGTIME  0x8u
#define IN_NEEDSREPAIR 0x10u
#define IN_NREXT64  0x20u
#define IN_EXCHANGE 0x40u
#define IN_PARENT   0x80u
#define XFS_RO_KNOWN (RO_FINOBT | RO_INOBTCNT)              /* writable with these */
#define XFS_RO_READABLE (RO_FINOBT | RO_INOBTCNT | RO_RMAPBT | RO_REFLINK)
#define XFS_IN_KNOWN (IN_FTYPE | IN_SPINODES | IN_META_UUID | IN_BIGTIME | IN_NEEDSREPAIR | IN_NREXT64 | IN_EXCHANGE | IN_PARENT)

/* dinode */
#define DI_FMT_DEV 0
#define DI_FMT_LOCAL 1
#define DI_FMT_EXTENTS 2
#define DI_FMT_BTREE 3
#define DI_CORE 176
#define DI_FLAG2_BIGTIME 0x8ull

/* dir */
#define DIR_LEAF_OFFSET (32ull << 30)
#define DIR_FREE_OFFSET (64ull << 30)
#define DIR3_HDR 64                   /* data / block header */
#define DA3_HDR 64                    /* leaf header */

struct xfs_ext { uint64_t off, blk; uint32_t len; uint8_t unwritten; };   /* blk: fsblock */
struct xfs_fext { uint32_t start, len; };                                /* free extent (agbno) */
struct xfs_irec { uint32_t startino; uint16_t holemask; uint8_t count, freecount; uint64_t free; };

struct xfs_ag {
    uint32_t agno, length;
    int loaded;
    /* AGF */
    uint32_t bno_root, cnt_root, bno_level, cnt_level, flcount, freeblks, longest, btreeblks;
    uint32_t agfl_size;
    uint32_t *agfl;                   /* flcount entries, in use order */
    /* AGI */
    uint32_t icount, ifree, newino, ino_root, ino_level, fino_root, fino_level, iblocks, fblocks;
    uint32_t dirino;
    uint8_t *agf_raw, *agi_raw;       /* the header sectors as read; rewritten field by field */
    /* in memory */
    struct xfs_fext *fr; uint32_t nfr, capfr;
    struct xfs_irec *ir; uint32_t nir, capir;
    uint32_t *tb[4]; uint32_t ntb[4], captb[4];   /* blocks of the bno, cnt, ino, fino btrees */
};

struct xfs_ino {
    struct xfs_ino *hnext, *lnext, *lprev;
    uint64_t ino;
    uint8_t *raw;                     /* inodesize bytes, as on disk */
    struct xfs_ext *ex; uint32_t nex, capex;
    uint64_t *bmbt; uint32_t nbmbt;   /* blocks of the data fork's bmbt (BTREE format) */
    int ex_loaded;
    uint32_t ra_win;                  /* pages read ahead the last time */
    uint8_t advice;                   /* XFS_ADV_* */
};
#define XFS_ADV_NORMAL 0               /* as posix_fadvise */
#define XFS_ADV_RANDOM 1
#define XFS_ADV_SEQ    2

struct xfs_fs {
    blk_dev *dev;
    int rdonly;
    /* superblock */
    uint8_t sb[512];
    uint32_t bs, blocklog, sectsize, inodesize, inopblock, inopblog, agblklog, agblocks, agcount;
    uint32_t dirblklog, dirbs, logblocks, inoalignmt, spb;
    uint64_t dblocks, rootino, logstart, icount, ifree, fdblocks;
    uint32_t ro_compat, incompat;
    uint8_t uuid[16];                 /* the metadata uuid stamped into headers */
    int finobt, inobtcnt, spinodes, bigtime, ftype;
    uint32_t alloc_maxlevels;
    struct xfs_ag *ag;
    uint32_t rotor;
    /* inode cache */
    struct xfs_ino *ih[1024];
    struct xfs_ino *lru_head, *lru_tail;
    uint32_t ninodes;
    /* metadata block cache (directory blocks), write-through */
    struct { uint64_t daddr; uint32_t len; uint8_t *buf; uint32_t age; } bc[32];
    uint32_t bc_age;
    uint8_t *zero;                    /* one zeroed fs block */
    uint32_t dirty;                   /* superblock counters changed */
    /* every operation holds oplk (xfs_write.c's xfs_fsops); the
     * write-back cache and journal (xfs_cache.c), 0: none (write-through).
     * a sleeping mutex (task.h): its holder may sleep on the
     * disk, a task that wants it sleeps */
    struct kmutex oplk;
    int nrd;                          /* read-only operations under way (RD_OP) */
    struct xcache *xc;
};

/* --- xfs.c --- */
uint32_t xfs_crc(const void *buf, size_t n, size_t crc_off);
void     xfs_set_crc(void *buf, size_t n, size_t crc_off);
uint64_t xfs_fsb_to_daddr(struct xfs_fs *fs, uint64_t fsb);
uint64_t xfs_agb_to_daddr(struct xfs_fs *fs, uint32_t agno, uint32_t agbno);
uint64_t xfs_agb_to_fsb(struct xfs_fs *fs, uint32_t agno, uint32_t agbno);
uint32_t xfs_fsb_agno(struct xfs_fs *fs, uint64_t fsb);
uint32_t xfs_fsb_agbno(struct xfs_fs *fs, uint64_t fsb);
int      xfs_rd(struct xfs_fs *fs, uint64_t daddr, uint32_t sectors, void *buf);
int      xfs_wr(struct xfs_fs *fs, uint64_t daddr, uint32_t sectors, const void *buf);
int      xfs_rd_meta(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk, void **buf);   /* cached */
int      xfs_wr_meta(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk, const void *buf);
int      xfs_wr_meta_if(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk, const void *buf);   /* only when changed */
void     xfs_cache_drop(struct xfs_fs *fs, uint64_t fsb, uint32_t nblk);
/* every mounted, writable XFS's cached inodes and AG headers
 * against the disk; the number that differ (0: all the same), *checked */
int      xfs_check_disk(uint32_t *checked, char *why, size_t cap);
int      xfs_iget(struct xfs_fs *fs, uint64_t ino, struct xfs_ino **out);
int      xfs_iload_ext(struct xfs_fs *fs, struct xfs_ino *ip);
int      xfs_iwrite(struct xfs_fs *fs, struct xfs_ino *ip);
void     xfs_idrop(struct xfs_fs *fs, uint64_t ino);
uint64_t xfs_bmap(struct xfs_ino *ip, uint64_t lblk, uint64_t *run, int *unwritten);   /* NULLFSBLOCK: hole */
uint32_t xfs_dahash(const char *name, size_t len);
int      xfs_dir_lookup(struct xfs_fs *fs, struct xfs_ino *dp, const char *name, size_t nlen, uint64_t *ino,
                        uint8_t *ftype);
int64_t  xfs_get_time(struct xfs_fs *fs, const uint8_t *raw, int off);
void     xfs_put_time(struct xfs_fs *fs, uint8_t *raw, int off, int64_t t);
uint16_t xfs_imode(struct xfs_ino *ip);
uint64_t xfs_isize(struct xfs_ino *ip);
uint32_t xfs_forksize(struct xfs_fs *fs, struct xfs_ino *ip);

/* directory entries as a list (xfs.c reads, xfs_write.c writes) */
struct xfs_dent { uint64_t ino; uint8_t ftype, nlen; char name[256]; };
int  xfs_dir_list(struct xfs_fs *fs, struct xfs_ino *dp, struct xfs_dent **out, uint32_t *n, uint64_t *parent);
int  xfs_dir_form(struct xfs_fs *fs, struct xfs_ino *dp);   /* 0 sf, 1 block, 2 leaf, 3 node */

/* --- xfs_cache.c --- */
/* the operation lock (sleeping).  Its holder may
 * sleep on the disk (the big kernel lock goes to other tasks and programs
 * meanwhile); another task that wants it sleeps; the main loop runs the
 * holder until it lets go (kmutex_lock).  Never taken twice by one task. */
static inline void xfs_oplock(struct xfs_fs *fs) { kmutex_lock(&fs->oplk); __atomic_add_fetch(&task_disk_locks, 1, __ATOMIC_RELAXED); }
static inline void xfs_opunlock(struct xfs_fs *fs) { __atomic_sub_fetch(&task_disk_locks, 1, __ATOMIC_RELAXED); kmutex_unlock(&fs->oplk); }
int  xc_rd_disk(struct xfs_fs *fs, uint64_t daddr, uint32_t n, void *buf);  /* the disk + what is not home yet */
int  xc_mount(struct xfs_fs *fs, struct vfs_mnt *m, uint64_t log_head);   /* 0, or replay failed */
void xc_unmount(struct xfs_fs *fs);                                         /* commit, checkpoint, free */
int  xc_sync(struct xfs_fs *fs);                                            /* everything to the disk */
int  xc_fsync(struct xfs_fs *fs, uint64_t ino, int wait);   /* wait 0: committed within 1 s */
int  xc_journaled(struct xfs_fs *fs);                             /* a commit with ino's data */
int  xc_rd(struct xfs_fs *fs, uint64_t daddr, uint32_t n, void *buf);
/* a read-only operation as tries (RD_OP), read-ahead: see xfs_cache.c */
void xc_try(struct xfs_fs *fs, int k);
int  xc_again(struct xfs_fs *fs, int *k);
void xc_ra(struct xfs_fs *fs, uint32_t pages, uint64_t end);
int  xc_has(struct xfs_fs *fs, uint64_t daddr);
uint32_t xc_near(struct xfs_fs *fs);
int  xc_quiet(struct xfs_fs *fs);
int  xc_wr(struct xfs_fs *fs, uint64_t daddr, uint32_t n, const void *buf, int data, uint64_t ino, int ordered);
int  xc_free(struct xfs_fs *fs, uint32_t agno, uint32_t agbno, uint32_t len);   /* 1: kept busy */
void xc_op_end(struct xfs_fs *fs);
/* file data (not journaled): ordered = written into blocks this operation allocated */
int  xfs_wr_data(struct xfs_fs *fs, uint64_t daddr, uint32_t n, const void *buf, uint64_t ino, int ordered);

/* --- xfs_alloc.c --- */
int  xfs_ag_load(struct xfs_fs *fs, uint32_t agno);
int  xfs_ag_commit(struct xfs_fs *fs, struct xfs_ag *ag, int which);   /* which: 1 free space, 2 inodes */
int  xfs_alloc(struct xfs_fs *fs, uint32_t agno_hint, uint64_t near_fsb, uint32_t want, uint32_t align,
               int exact_len, uint64_t *fsb, uint32_t *got);    /* in memory; caller commits */
void xfs_free_mem(struct xfs_fs *fs, uint64_t fsb, uint32_t len);
int  xfs_commit_all(struct xfs_fs *fs, uint32_t mask_ag_free, uint32_t mask_ag_ino);
int  xfs_ialloc(struct xfs_fs *fs, uint32_t agno_hint, uint64_t *ino);   /* commits */
int  xfs_ifree(struct xfs_fs *fs, uint64_t ino);                         /* commits */
void xfs_sb_counters(struct xfs_fs *fs);
int  xfs_sb_write(struct xfs_fs *fs);
void xfs_btree_hdr(struct xfs_fs *fs, uint8_t *b, uint32_t magic, uint16_t level, uint16_t numrecs,
                   uint32_t agno, uint32_t agbno, uint32_t left, uint32_t right);

/* touched AGs since the last commit: bit agno (agcount <= 64 for the masks) */
extern uint64_t xfs_touched_free, xfs_touched_ino;

/* --- xfs_write.c --- */
extern const struct vfs_fsops xfs_fsops;
int  xfs_advise(struct vfs_mnt *m, uint64_t ino, int advice);   /* xfs.c */
int  xfs_set_extents(struct xfs_fs *fs, struct xfs_ino *ip);   /* writes the fork (and bmbt) + inode */

static inline struct xfs_fs *XFS(struct vfs_mnt *m) { return (struct xfs_fs *)m->fs; }
#endif
