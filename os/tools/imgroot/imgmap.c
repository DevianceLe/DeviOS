/* imgmap.c -- the map of DeviOS's image file (kernel/imgmap.h), made and checked on Linux.
 *
 *   imgmap make FILE OUT.map                 FILE on NTFS (ntfs3), as root: the map of where its pieces lie on the drive
 *   imgmap check MAP [--start] [--disk DEV]  is the map still true?  (--start: Windows' log has to be clean, as at a start)
 *   imgmap show MAP                          what the map says
 *   imgmap fiemap MAP FILE                   does the file system's own answer (FIEMAP) for FILE match the map?  (no root needed)
 *   imgmap log FILE                          the kernel's log that DeviOS left in its image file (imgmap.h, IMGLOG_LBA)
 *   imgmap make --disk DEV --part-lba N --record R OUT.map    the same from a drive or an image of one (tests: no mount)
 *
 * Making a map reads the drive itself (O_DIRECT, read only) with the very code devios.efi and nvme.ko check it with, and
 * compares the answer with the file system's own (FIEMAP): both have to say the same, piece by piece.  Nothing is written but
 * OUT.map (first OUT.map.new, then renamed).
 * Built static for any x86-64 Linux: gcc -O1 -march=x86-64 -static -I kernel -o imgmap tools/imgroot/imgmap.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>
#include "imgmap.h"

static int fd = -1;
static uint8_t *bounce;

static int rd(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
    (void)ctx;
    for (uint32_t done = 0; done < n; ) {
        uint32_t k = n - done > 256 ? 256 : n - done;
        if (pread(fd, bounce, (size_t)k * 512, (off_t)((lba + done) * 512)) != (ssize_t)k * 512) return -1;
        memcpy((uint8_t *)buf + (size_t)done * 512, bounce, (size_t)k * 512);
        done += k;
    }
    return 0;
}

static void die(const char *f, const char *a)
{
    fprintf(stderr, "imgmap: ");
    fprintf(stderr, f, a);
    fprintf(stderr, "\n");
    exit(1);
}

static int open_disk(const char *path)
{
    int f = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
    if (f < 0) f = open(path, O_RDONLY | O_CLOEXEC);          /* a file (tests): O_DIRECT is not needed there */
    return f;
}

static char *slurp(const char *p, char *buf, size_t cap)
{
    int f = open(p, O_RDONLY | O_CLOEXEC);
    ssize_t n = f < 0 ? -1 : read(f, buf, cap - 1);
    if (f >= 0) close(f);
    if (n < 0) return 0;
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) buf[--n] = 0;
    return buf;
}

/* the partition under FILE: its drive's /dev path and its first sector, from sysfs */
static void where(const char *file, struct stat *st, char *disk, size_t cap, uint64_t *start)
{
    char p[256], t[600], link[512];
    snprintf(p, sizeof p, "/sys/dev/block/%u:%u", major(st->st_dev), minor(st->st_dev));
    ssize_t n = readlink(p, link, sizeof link - 1);
    if (n < 0) die("%s is not on a partition of a drive (no /sys/dev/block entry)", file);
    link[n] = 0;
    snprintf(t, sizeof t, "%s/start", p);
    if (!slurp(t, t, sizeof t)) die("%s is not on a partition (a whole drive, a loop device?)", file);
    *start = strtoull(t, 0, 10);
    char *e = strrchr(link, '/');
    if (!e) die("cannot read %s", p);
    *e = 0;                                                  /* .../nvme0n1/nvme0n1p3 -> .../nvme0n1 */
    e = strrchr(link, '/');
    snprintf(disk, cap, "/dev/%s", e ? e + 1 : link);
}

/* FIEMAP's answer, as drive sectors, against the map's pieces: 0 the same, else why not */
static const char *fiemap_same(int f, const void *map, uint64_t part, int *none)
{
    const struct imgmap_head *m = map;
    const struct imgmap_run *r = imgmap_runs(map);
    uint32_t i = 0;
    uint64_t off = 0, done = 0, want = m->sectors, next = 0;
    struct fiemap *fm = calloc(1, sizeof *fm + 512 * sizeof(struct fiemap_extent));
    *none = 0;
    for (;;) {
        memset(fm, 0, sizeof *fm);
        fm->fm_start = next;
        fm->fm_length = ~0ull - next;
        fm->fm_flags = FIEMAP_FLAG_SYNC;
        fm->fm_extent_count = 512;
        if (ioctl(f, FS_IOC_FIEMAP, fm)) { *none = 1; free(fm); return strerror(errno); }
        if (!fm->fm_mapped_extents) break;
        for (uint32_t k = 0; k < fm->fm_mapped_extents; k++) {
            struct fiemap_extent *x = &fm->fm_extents[k];
            if (x->fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | FIEMAP_EXTENT_ENCODED | FIEMAP_EXTENT_NOT_ALIGNED | FIEMAP_EXTENT_DATA_INLINE |
                               FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_DATA_ENCRYPTED)) { free(fm); return "an extent of it is not plain data on the drive"; }
            if (x->fe_logical != done * 512 || x->fe_physical % 512 || x->fe_length % 512) { free(fm); return "its extents leave a hole or are not whole sectors"; }
            uint64_t lba = part + x->fe_physical / 512, n = x->fe_length / 512;
            while (n && done < want) {
                if (i >= m->nruns) { free(fm); return "it has more extents than the map"; }
                uint64_t k2 = r[i].sectors - off;
                if (k2 > n) k2 = n;
                if (k2 > want - done) k2 = want - done;
                if (lba != r[i].lba + off) { free(fm); return "an extent lies elsewhere than the map says"; }
                lba += k2; n -= k2; off += k2; done += k2;
                if (off == r[i].sectors) { i++; off = 0; }
            }
            next = x->fe_logical + x->fe_length;
            if (x->fe_flags & FIEMAP_EXTENT_LAST) { k = fm->fm_mapped_extents; next = ~0ull; }
        }
        if (next == ~0ull || done >= want) break;
    }
    free(fm);
    return done == want && i == m->nruns ? 0 : "its extents are fewer than the map's pieces";
}

static void show(const void *map, uint64_t len)
{
    const struct imgmap_head *m = map;
    char name[65];
    for (int i = 0; i < m->name_len && i < 64; i++) name[i] = m->name[i] < 128 ? (char)m->name[i] : '?';
    name[m->name_len < 64 ? m->name_len : 64] = 0;
    printf("map of %s: %llu MiB in %u pieces (%llu bytes of map)\n", name, (unsigned long long)(m->sectors / 2048), m->nruns, (unsigned long long)len);
    if (m->fs == IMGMAP_FS_EXT4)
        printf("  ext4 partition at sector %llu, %llu sectors, blocks of %u bytes; inode %llu (generation %u)\n", (unsigned long long)m->part_lba,
               (unsigned long long)m->part_sectors, m->cluster_bytes, (unsigned long long)m->mft_record, m->generation);
    else
        printf("  NTFS partition at sector %llu, %llu sectors, serial %016llx, clusters of %u bytes; MFT record %llu (sequence %u)\n",
               (unsigned long long)m->part_lba, (unsigned long long)m->part_sectors, (unsigned long long)m->ntfs_serial, m->cluster_bytes,
               (unsigned long long)m->mft_record, m->mft_seq);
    printf("  the device in DeviOS: model \"%s\", serial img-", IMGMAP_MODEL);
    for (int i = 0; i < 8; i++) printf("%02x", m->uuid[i]);
    printf("\n  first piece at sector %llu, %llu sectors\n", (unsigned long long)imgmap_runs(map)[0].lba, (unsigned long long)imgmap_runs(map)[0].sectors);
}

static void *read_map(const char *p, uint64_t *len)
{
    void *m = calloc(1, IMGMAP_MAX_BYTES + 1);
    int f = open(p, O_RDONLY | O_CLOEXEC);
    ssize_t n = f < 0 ? -1 : read(f, m, IMGMAP_MAX_BYTES + 1);
    if (f >= 0) close(f);
    if (n < 0) die("cannot read %s", p);
    const char *w = imgmap_bad(m, (uint64_t)n);
    if (w) die("the map is not usable: %s", w);
    *len = (uint64_t)n;
    return m;
}

/* the drive with the map's disk GUID among the NVMe and SATA drives */
static void find_disk(const void *map, char *out, size_t cap)
{
    static const char *const pat[] = { "/dev/nvme%dn1", "/dev/sd%c" };
    uint8_t s[512] __attribute__((aligned(4096)));
    int n = 0;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < 16; i++) {
            char p[32];
            if (k) snprintf(p, sizeof p, pat[k], 'a' + i); else snprintf(p, sizeof p, pat[k], i);
            int f = open_disk(p);
            if (f < 0) continue;
            if (pread(f, bounce, 4096, 0) == 4096) {
                memcpy(s, bounce + 512, 512);
                if (!memcmp(s, "EFI PART", 8) && !memcmp(s + 56, ((const struct imgmap_head *)map)->disk_guid, 16)) { snprintf(out, cap, "%s", p); n++; }
            }
            close(f);
        }
    if (n != 1) die(n ? "%s: two drives have the map's GPT" : "%s: no drive has the map's GPT", "");
}

int main(int argc, char **argv)
{
    static uint8_t buf[IMGMAP_BUF] __attribute__((aligned(4096)));
    struct imgmap_seen seen;
    const char *w;
    if (posix_memalign((void **)&bounce, 4096, 256 * 512)) return 1;
    if (argc == 3 && !strcmp(argv[1], "show")) {
        uint64_t len;
        void *m = read_map(argv[2], &len);
        show(m, len);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "log")) {
        struct imglog_head h;
        int f = open(argv[2], O_RDONLY | O_CLOEXEC);
        if (f < 0 || pread(f, &h, sizeof h, IMGLOG_LBA * 512) != (ssize_t)sizeof h) die("cannot read %s", argv[2]);
        if (memcmp(h.magic, IMGLOG_MAGIC, 8) || h.len > IMGLOG_TEXT) { printf("no DeviOS log in %s\n", argv[2]); return 1; }
        char *t = malloc(h.len + 1);
        ssize_t n = pread(f, t, h.len, (IMGLOG_LBA + 1) * 512);
        h.note[sizeof h.note - 1] = 0;
        printf("DeviOS's log in %s: write %u of that start, %llu s after it began: %s\n", argv[2], h.seq, (unsigned long long)(h.up_ms / 1000), h.note);
        if (n > 0) fwrite(t, 1, (size_t)n, stdout);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "fiemap")) {
        uint64_t len, part;
        struct stat st;
        char disk[256];
        int none, f = open(argv[3], O_RDONLY | O_CLOEXEC);
        void *m = read_map(argv[2], &len);
        if (f < 0 || fstat(f, &st)) die("cannot open %s", argv[3]);
        where(argv[3], &st, disk, sizeof disk, &part);
        w = fiemap_same(f, m, part, &none);
        if (w) { printf("NOT THE SAME: %s\n", w); return 1; }
        printf("the same: %s on %s from sector %llu, %u pieces\n", argv[3], disk, (unsigned long long)part, ((struct imgmap_head *)m)->nruns);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "check")) {
        uint64_t len;
        char disk[64] = "";
        int start = 0;
        void *m = read_map(argv[2], &len);
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "--start")) start = 1;
            else if (!strcmp(argv[i], "--disk") && i + 1 < argc) snprintf(disk, sizeof disk, "%s", argv[++i]);
            else die("check: what is %s?", argv[i]);
        }
        if (!disk[0]) find_disk(m, disk, sizeof disk);
        if ((fd = open_disk(disk)) < 0) die("cannot open %s (root?)", disk);
        w = imgmap_check(m, rd, 0, buf, start, &seen);
        if (w) { printf("NOT TRUE on %s: %s\n", disk, w); return 1; }
        if (((struct imgmap_head *)m)->fs == IMGMAP_FS_EXT4)
            printf("true on %s: %u extents in ext4; %s; its journal %s\n", disk, seen.pieces, seen.dirty ? "it once had errors" : "no errors noted",
                   seen.log ? "NEEDS RECOVERY" : "is clean");
        else
            printf("true on %s: %u pieces in NTFS%s; C: %s; Windows' log %s\n", disk, seen.pieces, seen.list ? " (in several MFT records)" : "",
                   seen.dirty ? "carries the dirty mark" : "is not marked dirty", seen.log == 2 ? "not looked at" : seen.log ? "NOT CLEAN" : "clean");
        return 0;
    }
    if (argc < 4 || strcmp(argv[1], "make")) {
        fprintf(stderr, "usage: imgmap make FILE OUT.map | make --disk DEV --part-lba N --record R OUT.map | check MAP [--start] [--disk DEV] | show MAP | fiemap MAP FILE | log FILE\n");
        return 2;
    }
    static uint8_t map[IMGMAP_MAX_BYTES];
    struct imgmap_head *m = (struct imgmap_head *)map;
    const char *out = argv[argc - 1];
    char disk[256], tmp[512];
    uint64_t part = 0, rec = 0, len = 0, fsize = 0;
    const char *base = 0;
    int file = -1;
    int ext4 = 0;
    if (!strcmp(argv[2], "--disk")) {
        if (argc != 9 || strcmp(argv[4], "--part-lba") || strcmp(argv[6], "--record")) die("make --disk DEV --part-lba N --record R OUT.map%s", "");
        snprintf(disk, sizeof disk, "%s", argv[3]);
        part = strtoull(argv[5], 0, 0);
        rec = strtoull(argv[7], 0, 0);
        base = "devios.img";
    } else {
        struct stat st;
        if (argc != 4) die("make FILE OUT.map%s", "");
        if ((file = open(argv[2], O_RDONLY | O_CLOEXEC)) < 0 || fstat(file, &st)) die("cannot open %s", argv[2]);
        if (!S_ISREG(st.st_mode)) die("%s is not a file", argv[2]);
        if (fsync(file) || syncfs(file)) die("cannot flush the file system of %s", argv[2]);
        if ((uint64_t)st.st_blocks * 512 < (uint64_t)st.st_size) die("%s has holes (sparse): it has to be written whole (prepare.sh)", argv[2]);
        struct statfs sf;
        if (fstatfs(file, &sf)) die("cannot ask the file system of %s", argv[2]);
        ext4 = sf.f_type == 0xEF53;
        if (!ext4 && sf.f_type != 0x7366746e) die("%s is neither on NTFS (ntfs3) nor on ext4", argv[2]);
        where(argv[2], &st, disk, sizeof disk, &part);
        rec = (uint64_t)st.st_ino;                           /* ntfs3: the inode number is the MFT record's; ext4: the inode's */
        fsize = (uint64_t)st.st_size;
        base = strrchr(argv[2], '/') ? strrchr(argv[2], '/') + 1 : argv[2];
    }
    if ((fd = open_disk(disk)) < 0) die("cannot open %s (as root?)", disk);
    if (!ext4 && file < 0) {                                 /* --disk: what lies at the partition decides */
        uint8_t sb[1024] __attribute__((aligned(4096)));
        ext4 = !rd(0, part + 2, 2, sb) && sb[56] == 0x53 && sb[57] == 0xEF;
    }
    for (int tries = 0;; tries++) {
        memset(map, 0, sizeof map);
        if (getrandom(m->uuid, 16, 0) != 16) die("no random numbers%s", "");
        m->made = (uint64_t)time(0);
        w = ext4 ? imgmap_make_ext4(map, &len, part, rec, base, rd, 0, buf) : imgmap_make(map, &len, part, rec, rd, 0, buf);
        if (!w) w = imgmap_check(map, rd, 0, buf, 0, &seen);
        if (!w && file >= 0) {                               /* the record that was read is this very file: its name, its size, its extents */
            int none, k = 0;
            while (base[k] && k < m->name_len && m->name[k] == (unsigned char)base[k]) k++;
            if (base[k] || k != m->name_len) die("MFT record %s is not the file (another name): nothing was written", argv[2]);
            if (m->sectors * 512 != fsize) die("the record of %s has another size than the file: nothing was written", argv[2]);
            if (ext4) {
                int gen = 0;
                if (ioctl(file, FS_IOC_GETVERSION, &gen) || (uint32_t)gen != m->generation) die("the inode of %s has another generation than the file: nothing was written", argv[2]);
            }
            w = fiemap_same(file, map, part, &none);
            if (w && none) die("the file system gives no FIEMAP answer to compare with (%s): nothing was written", w);
        }
        if (!w) break;
        /* ext4 keeps new extent records in its journal before it writes them in their place: freeze and thaw it once (that writes
         * them out), then read again */
        if (!ext4 || file < 0 || tries) die("no map: %s; nothing was written", w);
        fprintf(stderr, "imgmap: the drive's records do not show the file yet (%s): the file system is frozen for a moment, then read again\n", w);
        if (ioctl(file, FIFREEZE, 0) == 0) ioctl(file, FITHAW, 0);
        else fprintf(stderr, "imgmap: it cannot be frozen (%s)\n", strerror(errno));
        sync();
    }
    if (file >= 0) printf("FIEMAP says the same, piece by piece\n");
    snprintf(tmp, sizeof tmp, "%s.new", out);
    int o = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (o < 0 || write(o, map, len) != (ssize_t)len || fsync(o) || close(o) || rename(tmp, out)) die("cannot write %s", out);
    show(map, len);
    printf("written: %s (%u pieces in %s%s)\n", out, seen.pieces, ext4 ? "ext4" : "NTFS", seen.list ? ", in several MFT records" : "");
    return 0;
}
