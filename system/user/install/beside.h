/* beside.h -- dv-install's part for a drive that others use too (docs/shared-drive.md, kernel/bootarea.h): the drive's
 * partition table (beside.c), and the few writes on its EFI partition (fatadd.c).  Both reach the drive through one
 * function, so test/shared-drive/host.c runs them on this PC. */
#ifndef BESIDE_H
#define BESIDE_H
#include <stdint.h>
#include <stddef.h>
#include "bootarea.h"

/* n sectors at lba, from (wr) or into buf: 0 or -errno */
typedef int (*bs_rw)(uint64_t lba, uint32_t n, void *buf, int wr);

#define BS_PARTS 132
struct bs_part {
    int      no;                                /* its number, 1.. */
    uint64_t lba, n;
    uint8_t  type[16];                          /* GPT; MBR: type[0], the rest 0 */
    char     what[20];                          /* "NTFS", "ext4", ... */
    uint64_t fs;                                /* the file system's own size in sectors, ~0: it does not say */
    uint8_t  uuid[16];                          /* GPT: the entry's own (Linux: PARTUUID) */
};
struct bs_table {
    bs_rw    rw;
    uint64_t sectors, lo, hi;                   /* the drive; where partitions may lie: [lo, hi) */
    int      gpt, np;
    struct bs_part p[BS_PARTS];                 /* by place */
    uint8_t  id[16];                            /* area_id.drive */
    int      gone;                              /* the number of the partition that is given up (bs_give_up), 0: none */
    uint32_t nent;
    int      nraw;                              /* the sectors that hold the table, in the order to write them */
    struct { uint64_t lba; uint32_t n, at; } raw[5];
    uint32_t total;                             /* sectors in old and in new */
    uint8_t *old, *new;
};
/* where DeviOS goes */
struct bs_plan {
    uint64_t area, root, root_n, left;
    int      area_no, root_no;
    int      again;                             /* the two partitions are there: 1 from an install that was cut off, 2 whole (at most the menu is missing) */
    uint8_t  uuid[16];
    uint32_t sig;
};

/* each returns 0 or why not */
const char *bs_read(struct bs_table *t, bs_rw rw, uint64_t sectors);
const char *bs_give_up(struct bs_table *t, const uint8_t uuid[16]);     /* before bs_place: this one partition's place is free, its entry goes in the same write that brings ours */
const char *bs_place(struct bs_table *t, struct bs_plan *p, uint64_t least, uint64_t most);
const char *bs_make(struct bs_table *t, struct bs_plan *p, const uint8_t rnd[52]);      /* t->new, p->uuid, p->sig */
const char *bs_keep(struct bs_table *t, struct bs_plan *p);     /* our boot partition, unfinished, with the old and the new table in it */
const char *bs_write(struct bs_table *t);                       /* the table; the old one must still be there */
const char *bs_back(struct bs_table *t);                        /* the old one again */
const char *bs_done(struct bs_table *t, struct bs_plan *p, const uint8_t root_uuid[16]);
const char *bs_fresh(bs_rw rw, uint64_t sectors, const uint8_t rnd[36]);   /* a new GPT on a drive that is erased: one EFI partition, formatted and empty */
/* storage: a new GPT on a drive that is erased for data: one Linux partition (name: ASCII, up to 36), not formatted; where it lies */
const char *bs_fresh_data(bs_rw rw, uint64_t sectors, const uint8_t rnd[32], const char *name, uint64_t *lba, uint64_t *n);
int  bs_cut_off(struct bs_table *t, bs_rw rw, uint64_t sectors);  /* 1: a write of the table was cut off here: bs_back(t) takes it back */
void bs_free(struct bs_table *t);
int  bs_esp(const struct bs_table *t);                          /* index of the EFI partition, -1 */
uint64_t bs_gap(const struct bs_table *t, uint64_t *n);         /* the biggest free piece, on whole MiB */

/* fatadd.c: the menu (systemd-boot) on the EFI partition at lba */
struct fa_file { const char *path; const void *data; uint32_t len; };
const char *fa_menu(bs_rw rw, uint64_t lba, uint64_t sectors, const struct fa_file *f, int nf, int write);
const char *fa_undo(void);
extern int fa_any;                                              /* 1: no start menu is needed (an EFI partition of our own) */
int fa_format(bs_rw rw, uint64_t lba, uint32_t sectors, uint32_t serial);    /* an empty FAT32 */
#define ESP_SECTORS (260u << 11)                                /* 260 MiB */
#endif
