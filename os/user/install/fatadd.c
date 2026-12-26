/* fatadd.c -- DeviOS's two files on an EFI partition that another system made (beside.h): FAT32 or FAT16, folders that
 * are missing, new files only.  Nothing that is there is changed: the only sectors written are free clusters, the FAT's
 * entries for them, unused places in folders and the count of free clusters.
 *
 * All of it is worked out in memory first (an overlay of sectors, reads go through it).  Then it is written in an order in
 * which a cut does no harm: the new clusters, the FATs, and the folders last, in the order of the files: before the
 * folder's sector is written, what was taken is only space that nobody uses. */
#include "beside.h"
#include "klib.h"

#define MAXSEC 1024
struct sec { uint64_t lba; int kind; uint8_t was[512], now[512]; };     /* kind 0 new cluster, 1 FAT, 2 folder, 3 the free count */
static struct sec *ov[MAXSEC];
static int nov, nwrote;
static bs_rw rw;
static uint64_t base;
static uint32_t spc, fat_lba, fat_n, nfats, data_lba, nclus, root_clus, root_lba, root_secs, eoc, last_free;
static int fat32, taken;
int fa_any;                                     /* any FAT, no start menu needed */
static const char *err;

static struct sec *sector(uint64_t lba, int kind)
{
    for (int i = 0; i < nov; i++) if (ov[i]->lba == lba) { if (kind >= 0 && ov[i]->kind < 0) ov[i]->kind = kind; return ov[i]; }
    static struct sec tmp;
    struct sec *s = &tmp;
    if (kind >= 0) {
        if (nov == MAXSEC || !(s = kmalloc(sizeof *s))) { err = "too much to write on the EFI partition"; return &tmp; }
        ov[nov++] = s;
    }
    s->lba = lba;
    s->kind = kind;
    if (rw(base + lba, 1, s->was, 0)) { err = "the EFI partition cannot be read"; memset(s->was, 0, 512); }
    memcpy(s->now, s->was, 512);
    return s;
}

static uint32_t fat_get(uint32_t c)
{
    uint32_t o = c * (fat32 ? 4 : 2);
    const uint8_t *b = sector(fat_lba + o / 512, -1)->now + o % 512;
    return fat32 ? get_le32(b) & 0x0FFFFFFF : get_le16(b);
}

static void fat_set(uint32_t c, uint32_t v)
{
    uint32_t o = c * (fat32 ? 4 : 2);
    for (uint32_t k = 0; k < nfats; k++) {
        uint8_t *b = sector(fat_lba + k * fat_n + o / 512, 1)->now + o % 512;
        uint32_t had = fat32 ? get_le32(b) : get_le16(b);
        if (k && (had & 0x0FFFFFFF) != last_free) err = "the copies of the EFI partition's FAT differ";
        if (!k) last_free = had & 0x0FFFFFFF;
        if (fat32) put_le32(b, (had & 0xF0000000) | v);
        else put_le16(b, (uint16_t)v);
    }
}

static uint32_t clus_lba(uint32_t c) { return data_lba + (c - 2) * spc; }

/* a free cluster, taken and empty; after prev (0: none) */
static uint32_t take(uint32_t prev)
{
    static uint32_t at;
    if (!taken) at = 2;
    for (; at < nclus + 2 && !err; at++)
        if (!fat_get(at)) break;
    if (at >= nclus + 2 || err) { if (!err) err = "the EFI partition is full"; return 2; }
    uint32_t c = at++;
    fat_set(c, eoc);
    if (prev) fat_set(prev, c);
    for (uint32_t i = 0; i < spc; i++) memset(sector(clus_lba(c) + i, 0)->now, 0, 512);
    taken++;
    return c;
}

/* the i-th sector of a folder (clus 0: FAT16's root), 0 at its end */
static uint32_t dir_sec(uint32_t clus, uint32_t i, uint32_t *last)
{
    if (!clus) return i < root_secs ? root_lba + i : 0;
    for (uint32_t k = i / spc; ; k--) {
        *last = clus;
        if (!k) return clus_lba(clus) + i % spc;
        clus = fat_get(clus);
        if (clus < 2 || clus >= nclus + 2 || err) return 0;
    }
}

static uint8_t lfn_sum(const uint8_t *n) { uint8_t s = 0; for (int i = 0; i < 11; i++) s = (uint8_t)((s >> 1 | s << 7) + n[i]); return s; }
static int up(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static int same(const char *a, const char *b) { while (*a && up(*a) == up(*b)) { a++; b++; } return !*a && !*b; }
static const uint8_t lfn_at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

struct ent { char name[256]; uint8_t raw[32]; uint32_t clus, size; int dir; };

/* the folder's entries one by one: *pos counts them; 0 at the end */
static int next(uint32_t dir, uint32_t *pos, struct ent *e)
{
    char lfn[261];
    int have = 0;
    uint8_t sum = 0;
    for (;; ) {
        uint32_t last, l = dir_sec(dir, *pos / 16, &last);
        if (!l || err || *pos > 65535) return 0;
        const uint8_t *r = sector(l, -1)->now + *pos % 16 * 32;
        if (!r[0]) return 0;
        (*pos)++;
        if (r[0] == 0xE5) { have = 0; continue; }
        if ((r[11] & 0x3F) == 0x0F) {
            int n = r[0] & 0x1F;
            if (r[0] & 0x40) { memset(lfn, 0, sizeof lfn); have = n; sum = r[13]; }
            else if (n != have - 1 || r[13] != sum) { have = 0; continue; }
            else have = n;
            if (n < 1 || n > 20) { have = 0; continue; }
            for (int i = 0; i < 13; i++) {
                uint32_t c = get_le16(r + lfn_at[i]);
                lfn[(n - 1) * 13 + i] = c == 0xFFFF ? 0 : c < 128 ? (char)c : '?';
            }
            continue;
        }
        if (r[11] & 8) { have = 0; continue; }
        memcpy(e->raw, r, 32);
        if (have == 1 && lfn_sum(r) == sum) strlcpy(e->name, lfn, sizeof e->name);
        else {
            int o = 0;
            for (int i = 0; i < 8 && r[i] != ' '; i++) e->name[o++] = (char)r[i];
            if (r[8] != ' ') e->name[o++] = '.';
            for (int i = 8; i < 11 && r[i] != ' '; i++) e->name[o++] = (char)r[i];
            e->name[o] = 0;
        }
        e->clus = get_le16(r + 26) | (fat32 ? get_le16(r + 20) << 16 : 0);
        e->size = get_le32(r + 28);
        e->dir = (r[11] & 0x10) != 0;
        return 1;
    }
}

static int find(uint32_t dir, const char *name, struct ent *e)
{
    uint32_t p = 0;
    while (next(dir, &p, e)) if (same(e->name, name)) return 1;
    return 0;
}

static int read_file(const struct ent *e, uint8_t *to, uint32_t max)
{
    uint32_t c = e->clus, n = e->size;
    if (n > max) return -1;
    for (uint32_t o = 0; o < n && !err; ) {
        if (c < 2 || c >= nclus + 2) return -1;
        for (uint32_t i = 0; i < spc && o < n; i++, o += 512)
            memcpy(to + o, sector(clus_lba(c) + i, -1)->now, n - o < 512 ? n - o : 512);
        c = fat_get(c);
    }
    return err ? -1 : (int)n;
}

/* a new entry in the folder: the long name's pieces and the short one, in unused places next to each other */
static void add(uint32_t dir, const char *name, int isdir, uint32_t clus, uint32_t size)
{
    uint8_t s[11], r[32];
    int len = (int)strlen(name), dot = -1, need = (len + 12) / 13 + 1, cut = 0, o = 0;
    for (int i = 0; i < len; i++) if (name[i] == '.') dot = i;
    memset(s, ' ', 11);
    for (int i = 0; i < (dot < 0 ? len : dot); i++) { if (o < 8 && name[i] != '.') s[o++] = (uint8_t)up(name[i]); else cut = 1; }
    for (int i = dot + 1, k = 0; dot >= 0 && i < len; i++) { if (k < 3) s[8 + k++] = (uint8_t)up(name[i]); else cut = 1; }
    for (int t = 1; ; t++) {                            /* NAME~1.EXT when it is cut or taken */
        struct ent e;
        uint32_t p = 0;
        int hit = 0;
        if (cut || t > 1) { int at = o < 6 ? o : 6; s[at] = '~'; s[at + 1] = (uint8_t)('0' + (cut ? t : t - 1)); }
        while (next(dir, &p, &e)) hit |= !memcmp(e.raw, s, 11);
        if (!hit) break;
        if (t == 9) { err = "a folder of the EFI partition has too many names like DeviOS's"; return; }
    }
    uint32_t p = 0, run = 0, last = dir, l;
    for (; run < (uint32_t)need && !err; p++) {
        if (!(l = dir_sec(dir, p / 16, &last))) {
            if (!dir || p > 65000) { err = "the EFI partition's root folder is full"; return; }
            uint32_t c = take(last);
            if (err) return;
            for (uint32_t i = 0; i < spc; i++) sector(clus_lba(c) + i, 0)->kind = 0;
            l = clus_lba(c);
        }
        uint8_t b = sector(l, -1)->now[p % 16 * 32];
        run = !b || b == 0xE5 ? run + 1 : 0;
    }
    if (err) return;
    p -= (uint32_t)need;
    /* behind the place that ends the folder there may be anything: that end moves on */
    uint32_t end = p + (uint32_t)need, was_end = 0;
    for (uint32_t i = p; i < end; i++) {
        uint32_t x = dir_sec(dir, i / 16, &last);
        if (!sector(x, -1)->now[i % 16 * 32]) was_end = 1;
    }
    for (int i = 0; i < need; i++, p++) {
        memset(r, 0, 32);
        if (i < need - 1) {
            int n = need - 1 - i;
            r[0] = (uint8_t)(n | (i ? 0 : 0x40));
            r[11] = 0x0F;
            r[13] = lfn_sum(s);
            for (int k = 0; k < 13; k++) {
                int at = (n - 1) * 13 + k;
                put_le16(r + lfn_at[k], at < len ? (uint16_t)(uint8_t)name[at] : at == len ? 0 : 0xFFFF);
            }
        } else {
            memcpy(r, s, 11);
            r[11] = isdir ? 0x10 : 0x20;
            put_le16(r + 16, 0x5C99); put_le16(r + 18, 0x5C99); put_le16(r + 24, 0x5C99);     /* DeviOS's files have one date */
            put_le16(r + 20, (uint16_t)(clus >> 16));
            put_le16(r + 26, (uint16_t)clus);
            put_le32(r + 28, size);
        }
        struct sec *t = sector(dir_sec(dir, p / 16, &last), 2);
        memcpy(t->now + p % 16 * 32, r, 32);
    }
    if (was_end && (l = dir_sec(dir, end / 16, &last)) && !err) {
        struct sec *t = sector(l, -1);
        if (t->now[end % 16 * 32]) sector(l, 2)->now[end % 16 * 32] = 0;
    }
}

static const char *put_file(const struct fa_file *f)
{
    static char why[160];
    uint32_t dir = root_clus;
    char part[64];
    struct ent e;
    const char *p = f->path;
    for (;;) {
        size_t n = 0;
        while (p[n] && p[n] != '/') n++;
        if (n >= sizeof part) return "a path is too long";
        memcpy(part, p, n);
        part[n] = 0;
        p += n;
        int have = find(dir, part, &e);
        if (err) return err;
        if (!*p) {
            if (have) {
                uint8_t *b = e.dir || e.size != f->len ? 0 : kmalloc(f->len + 512);
                int is = b && read_file(&e, b, f->len) == (int)f->len && !memcmp(b, f->data, f->len);
                kmfree(b);
                if (is) return 0;
                ksnprintf(why, sizeof why, "%s is on the EFI partition already and is another one", f->path);
                return why;
            }
            uint32_t first = 0, c = 0;
            for (uint32_t o = 0; o < f->len && !err; ) {
                c = take(c);
                if (!first) first = c;
                for (uint32_t i = 0; i < spc && o < f->len && !err; i++, o += 512)
                    memcpy(sector(clus_lba(c) + i, 0)->now, (const uint8_t *)f->data + o, f->len - o < 512 ? f->len - o : 512);
            }
            if (!err) add(dir, part, 0, first, f->len);
            return err;
        }
        p++;
        if (have && !e.dir) return "a folder that the menu needs is a file";
        if (!have) {
            uint32_t c = take(0);
            if (err) return err;
            uint8_t *b = sector(clus_lba(c), 0)->now;
            for (int k = 0; k < 2; k++) {
                uint32_t to = k ? (dir == root_clus ? 0 : dir) : c;
                memset(b + 32 * k, ' ', 11);
                b[32 * k] = '.';
                if (k) b[33] = '.';
                b[32 * k + 11] = 0x10;
                put_le16(b + 32 * k + 24, 0x5C99);
                put_le16(b + 32 * k + 20, (uint16_t)(to >> 16));
                put_le16(b + 32 * k + 26, (uint16_t)to);
            }
            add(dir, part, 1, c, 0);
            if (err) return err;
            dir = c;
        } else dir = e.clus;
    }
}

/* * and ? as in loader.conf */
static int glob(const char *g, const char *s)
{
    if (*g == '*') { do if (glob(g + 1, s)) return 1; while (*s++); return 0; }
    if (!*g || !*s) return !*g && !*s;
    return (*g == '?' || up(*g) == up(*s)) && glob(g + 1, s + 1);
}
static int names(const char *g, const char *entry)
{
    char b[256];
    strlcpy(b, entry, sizeof b);
    if (glob(g, b)) return 1;
    size_t n = strlen(b);
    if (n > 5 && same(b + n - 5, ".conf")) b[n - 5] = 0;
    return glob(g, b);
}

/* systemd-boot is there, and one more entry does not change what starts by itself */
static const char *judge(const char *ours)
{
    struct ent e, d;
    static char conf[8200], def[128];
    if (!find(root_clus, "EFI", &e) || !find(e.clus, "systemd", &e) || !find(e.clus, "systemd-bootx64.efi", &e) ||
        !find(root_clus, "loader", &d) || !find(d.clus, "entries", &e) || !e.dir)
        return err ? err : "its EFI partition has no systemd-boot: this start menu is not supported";
    uint32_t entries = e.clus;
    int n = find(d.clus, "loader.conf", &e) ? read_file(&e, (uint8_t *)conf, 8191 / 512 * 512) : -1;
    if (n < 0) return "loader.conf cannot be read";
    conf[n] = 0;
    def[0] = 0;
    for (char *l = conf; l; l = strchr(l, '\n')) {
        while (*l == '\n' || *l == ' ' || *l == '\t') l++;
        if (strncmp(l, "default", 7) || (l[7] != ' ' && l[7] != '\t')) continue;
        l += 7;
        while (*l == ' ' || *l == '\t') l++;
        size_t k = 0;
        while (l[k] && l[k] != '\n' && l[k] != '\r' && l[k] != ' ' && l[k] != '\t' && k < sizeof def - 1) { def[k] = l[k]; k++; }
        def[k] = 0;
    }
    if (!def[0]) return "loader.conf has no 'default' line: the other system might no longer start by itself";
    uint32_t p = 0;
    int hit = 0;
    while (next(entries, &p, &e)) if (!same(e.name, ours) && strlen(e.name) > 5 && same(e.name + strlen(e.name) - 5, ".conf")) hit |= names(def, e.name);
    if (def[0] == '@' || strchr(def, '[') || names(def, ours) || !hit) return "loader.conf's default does not name an entry of the other system for certain";
    return err;
}

static void drop(void) { while (nov) kmfree(ov[--nov]); nwrote = 0; taken = 0; err = 0; }

const char *fa_menu(bs_rw f_rw, uint64_t lba, uint64_t sectors, const struct fa_file *f, int nf, int write)
{
    uint8_t b[512];
    drop();
    rw = f_rw;
    base = lba;
    if (rw(base, 1, b, 0)) return "the EFI partition cannot be read";
    uint32_t res = get_le16(b + 14), rootents = get_le16(b + 17), tot = get_le16(b + 19) ? get_le16(b + 19) : get_le32(b + 32);
    fat_n = get_le16(b + 22) ? get_le16(b + 22) : get_le32(b + 36);
    spc = b[13];
    nfats = b[16];
    if (get_le16(b + 510) != 0xAA55 || get_le16(b + 11) != 512 || !spc || (spc & (spc - 1)) || !res || nfats < 1 || nfats > 2 || !fat_n || !tot || tot > sectors)
        return "its EFI partition is not a FAT that can be read";
    fat_lba = res;
    root_lba = res + nfats * fat_n;
    root_secs = (rootents * 32 + 511) / 512;
    data_lba = root_lba + root_secs;
    if (data_lba >= tot) return "its EFI partition is not a FAT that can be read";
    nclus = (tot - data_lba) / spc;
    fat32 = nclus >= 65525;
    if (nclus < 4085) return "its EFI partition is too small for this (FAT12)";
    if (fat32 ? rootents || (get_le16(b + 40) & 0x80) || (nclus + 2) * 4ull > fat_n * 512ull : !rootents || (nclus + 2) * 2ull > fat_n * 512ull)
        return "its EFI partition is not a FAT that can be read";
    root_clus = fat32 ? get_le32(b + 44) : 0;
    eoc = fat32 ? 0x0FFFFFFF : 0xFFFF;
    uint32_t c1 = fat32 ? get_le32(sector(fat_lba, -1)->now + 4) : get_le16(sector(fat_lba, -1)->now + 2);
    if (!(c1 & (fat32 ? 0x08000000 : 0x8000)) || (b[fat32 ? 65 : 37] & 1)) return "its EFI partition was not closed properly: start the other system and shut it down first";
    const char *why = err ? err : 0;
    const char *ours = nf ? f[nf - 1].path : "", *sl = strrchr(ours, '/');
    if (!why && !fa_any) why = judge(sl ? sl + 1 : ours);
    for (int i = 0; i < nf && !why; i++) why = put_file(&f[i]);
    if (!why && fat32 && taken) {
        uint32_t fsi = get_le16(b + 48);
        if (fsi && fsi < res) {
            uint8_t *x = sector(fsi, 3)->now;
            uint32_t n = get_le32(x + 488);
            if (get_le32(x) == 0x41615252 && get_le32(x + 484) == 0x61417272 && n != 0xFFFFFFFF && n >= (uint32_t)taken) put_le32(x + 488, n - (uint32_t)taken);
        }
    }
    if (!why) why = err;
    if (why || !write) { drop(); return why; }
    for (int kind = 0; kind < 4; kind++)
        for (int i = 0; i < nov; i++) {                 /* folders in the order in which they were changed */
            if (ov[i]->kind != kind || (kind && !memcmp(ov[i]->was, ov[i]->now, 512))) continue;
            uint8_t v[512];
            nwrote = 1;
            if (rw(base + ov[i]->lba, 1, ov[i]->now, 1) || rw(base + ov[i]->lba, 1, v, 0) || memcmp(v, ov[i]->now, 512)) {
                fa_undo();
                return "writing the EFI partition failed; what was there is back";
            }
        }
    return 0;
}

const char *fa_undo(void)
{
    int bad = 0;
    if (nwrote)
        for (int kind = 3; kind >= 0; kind--)
            for (int i = nov - 1; i >= 0; i--)
                if (ov[i]->kind == kind) bad |= rw(base + ov[i]->lba, 1, ov[i]->was, 1);
    drop();
    return bad ? "THE EFI PARTITION COULD NOT BE PUT BACK" : 0;
}

/* an empty FAT32 for an EFI partition of our own: 2 KiB clusters, two FATs, written and read back */
int fa_format(bs_rw f_rw, uint64_t lba, uint32_t sectors, uint32_t serial)
{
    uint32_t res = 32, per = 4, n = (sectors - res) / per, fat = (n * 4 + 8 + 511) / 512;
    uint8_t *b = kzalloc(64 * 512), *v = kmalloc(64 * 512);
    int rc = b && v ? 0 : -1;
    for (uint32_t at = 0; !rc && at < res + 2 * fat + per; at += 64) {          /* all in front of the files, and the root folder */
        uint32_t k = res + 2 * fat + per - at < 64 ? res + 2 * fat + per - at : 64;
        memset(b, 0, 64 * 512);
        if (!at)
            for (int c = 0; c < 2; c++) {
                uint8_t *s = b + c * 6 * 512, *i = s + 512;
                memcpy(s, "\xEB\x58\x90" "DEVIOS  ", 11);
                put_le16(s + 11, 512); s[13] = (uint8_t)per; put_le16(s + 14, (uint16_t)res); s[16] = 2; s[21] = 0xF8;
                put_le16(s + 24, 63); put_le16(s + 26, 255); put_le32(s + 28, (uint32_t)lba); put_le32(s + 32, sectors);
                put_le32(s + 36, fat); put_le32(s + 44, 2); put_le16(s + 48, 1); put_le16(s + 50, 6);
                s[64] = 0x80; s[66] = 0x29; put_le32(s + 67, serial);
                memcpy(s + 71, "NO NAME    FAT32   ", 19);
                s[510] = 0x55; s[511] = 0xAA;
                put_le32(i, 0x41615252); put_le32(i + 484, 0x61417272);
                put_le32(i + 488, (sectors - res - 2 * fat) / per - 1); put_le32(i + 492, 3); put_le32(i + 508, 0xAA550000);
            }
        for (int c = 0; c < 2; c++) {
            uint32_t f = res + (uint32_t)c * fat;
            if (f < at || f >= at + k) continue;
            put_le32(b + (f - at) * 512, 0x0FFFFFF8); put_le32(b + (f - at) * 512 + 4, 0x0FFFFFFF); put_le32(b + (f - at) * 512 + 8, 0x0FFFFFFF);
        }
        rc = f_rw(lba + at, k, b, 1) || f_rw(lba + at, k, v, 0) || memcmp(b, v, k * 512) ? -1 : 0;
    }
    kmfree(b);
    kmfree(v);
    return rc;
}
