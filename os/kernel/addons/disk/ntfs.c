/* ntfs.c -- NTFS: reading (the add-on ntfs.ko, ntfs_mod.c includes it.
 *
 * Own code for DeviOS, from the published layout of NTFS 3.1 (see ntfs_int.h).  What it reads:
 *  - the boot sector (sectors of 512 to 4096 bytes, clusters of 512 bytes to 2 MiB, records of 1 or 4 KiB);
 *  - MFT records with their update sequence (fixups); attribute lists (a file spread over several records);
 *    resident and non-resident attributes; runlists with holes (sparse files); files over 4 GiB;
 *  - LZNT1 compressed files (compression units of 16 clusters, clusters up to 4 KiB);
 *  - folders: $INDEX_ROOT and $INDEX_ALLOCATION ($I30) with its $BITMAP, looked up as the B+ tree they are,
 *    names compared with the volume's own $UpCase table (as Windows does: case is ignored);
 *  - hard links (every name not in the DOS name space is a link), junctions, symlinks (Windows', WSL's and
 *    the Interix ones ntfs-3g makes) shown as links;
 *  - Windows' compact files (WOF), deduplicated and encrypted files: listed, with their size, but reading
 *    them gives an error (-EOPNOTSUPP, -EACCES) instead of wrong bytes.
 * Alternate data streams, security descriptors, extended attributes and the change journal are not read.
 * Names longer than 255 bytes in UTF-8 (the VFS's limit) are shown cut, with "~" and 8 hex digits of a hash
 * of the whole name; such a name is found again by that form.
 *
 * Nothing in this file writes (ntfs_write.c does).  The log gets counts and errors only, never a name or the
 * label. */
#include "disk_int.h"
#include "debug.h"
#include "task.h"
#include "ntfs_int.h"

/* ------------------------------------------------------------- why a read failed */
/* Every -EIO says why in one log line: the device, the record (when known), the attribute type and a fixed reason;
 * never a name.  The same (record, reason) is logged once; "why" in /proc/ntfs reads the last one back. */
#define NT_CTX (~0ull)
static uint64_t nt_ctx = NT_CTX;                /* the record being read, for reasons from deeper down */
static const char *nt_last_why;
static uint64_t nt_last_rec;
static uint32_t nt_last_type;
static struct { uint64_t rec; const char *why; } nt_eio_seen[32];
static uint32_t nt_eio_seen_n, nt_eio_lines;

static int nt_eio(const struct nt_fs *fs, uint64_t rec, uint32_t type, const char *why)
{
    if (rec == NT_CTX) rec = nt_ctx;
    nt_last_why = why;
    nt_last_rec = rec;
    nt_last_type = type;
    for (uint32_t i = 0; i < 32; i++) if (nt_eio_seen[i].why == why && nt_eio_seen[i].rec == rec) return -EIO;
    nt_eio_seen[nt_eio_seen_n++ % 32].rec = rec;
    nt_eio_seen[(nt_eio_seen_n - 1) % 32].why = why;
    if (nt_eio_lines++ >= 200) return -EIO;
    const char *dev = fs && fs->dev ? ((blk_dev *)fs->dev)->name : "?";
    if (rec == NT_CTX) klog(KLOG_WARN, "ntfs: %s: read error: %s", dev, why);
    else if (type) klog(KLOG_WARN, "ntfs: %s: record %llu, attribute 0x%x: %s", dev, (unsigned long long)rec, type, why);
    else klog(KLOG_WARN, "ntfs: %s: record %llu: %s", dev, (unsigned long long)rec, why);
    return -EIO;
}

static const uint16_t I30[4] = { '$', 'I', '3', '0' };

/* ------------------------------------------------------------- small things */
int64_t nt_unix_time(int64_t t) { return t / 10000000 - 11644473600ll; }
int64_t nt_from_unix(int64_t s) { return (s + 11644473600ll) * 10000000; }

static uint16_t up(const struct nt_fs *fs, uint16_t c) { return c < fs->nupcase ? fs->upcase[c] : c; }

/* ic: case ignored through $UpCase (then the shorter first), else the plain values */
int nt_name_cmp(const struct nt_fs *fs, const uint16_t *a, int al, const uint16_t *b, int bl, int ic)
{
    int n = al < bl ? al : bl;
    for (int i = 0; i < n; i++) {
        uint16_t x = get_le16(a + i), y = get_le16(b + i);
        if (ic) { x = up(fs, x); y = up(fs, y); }
        if (x != y) return x < y ? -1 : 1;
    }
    return al < bl ? -1 : al > bl ? 1 : 0;
}

/* the order of a folder's index (collation "file name"): case ignored first, then the plain values */
int nt_collate(const struct nt_fs *fs, const uint16_t *a, int al, const uint16_t *b, int bl)
{
    int c = nt_name_cmp(fs, a, al, b, bl, 1);
    return c ? c : nt_name_cmp(fs, a, al, b, bl, 0);
}

/* UTF-8 to UTF-16 (a surrogate written as three bytes, as nt_16_to_utf8 makes it, is taken back); units or -errno */
int nt_utf8_to16(const char *s, size_t n, uint16_t *out, int cap)
{
    int k = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c = (uint8_t)s[i], need;
        if (c < 0x80) need = 0;
        else if ((c & 0xE0) == 0xC0) { need = 1; c &= 0x1F; }
        else if ((c & 0xF0) == 0xE0) { need = 2; c &= 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; c &= 0x07; }
        else return -EINVAL;
        if (i + 1 + need > n) return -EINVAL;
        for (uint32_t j = 1; j <= need; j++) {
            uint8_t b = (uint8_t)s[i + j];
            if ((b & 0xC0) != 0x80) return -EINVAL;
            c = c << 6 | (b & 0x3F);
        }
        i += 1 + need;
        if (!c || c > 0x10FFFF) return -EINVAL;
        if (c >= 0x10000) {
            if (k + 2 > cap) return -ENAMETOOLONG;
            c -= 0x10000;
            put_le16(out + k++, (uint16_t)(0xD800 + (c >> 10)));
            put_le16(out + k++, (uint16_t)(0xDC00 + (c & 0x3FF)));
        } else {
            if (k + 1 > cap) return -ENAMETOOLONG;
            put_le16(out + k++, (uint16_t)c);
        }
    }
    return k;
}

/* UTF-16 to UTF-8, a lone surrogate as three bytes; bytes (without the 0 it adds) or -ENAMETOOLONG */
int nt_16_to_utf8(const uint16_t *s, int n, char *out, size_t cap)
{
    size_t k = 0;
    for (int i = 0; i < n; i++) {
        uint32_t c = get_le16(s + i);
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
            uint32_t d = get_le16(s + i + 1);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
        }
        size_t need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (k + need + 1 > cap) return -ENAMETOOLONG;
        if (need == 1) out[k++] = (char)c;
        else if (need == 2) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 0x3F)); }
        else if (need == 3) {
            out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[k++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[k++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[k] = 0;
    return (int)k;
}

/* a name as the VFS gets it: longer than 255 bytes, cut at a character with "~" and a hash of the whole name */
static uint32_t name_hash(const uint16_t *s, int n)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) { uint16_t c = get_le16(s + i); h = (h ^ (c & 0xFF)) * 16777619u; h = (h ^ (c >> 8)) * 16777619u; }
    return h;
}
static int name_out(const uint16_t *s, int n, char *out, size_t cap)
{
    char *b = kmalloc(4 * NT_NAME_MAX + 8);
    if (!b) return -ENOMEM;
    int k = nt_16_to_utf8(s, n, b, 4 * NT_NAME_MAX + 8);
    if (k < 0) { kmfree(b); return k; }
    if ((size_t)k <= VFS_NAME_MAX && (size_t)k < cap) memcpy(out, b, (size_t)k + 1);
    else {
        int cut = 245;
        while (cut > 0 && ((uint8_t)b[cut] & 0xC0) == 0x80) cut--;
        if ((size_t)cut + 10 >= cap) { kmfree(b); return -ENAMETOOLONG; }
        memcpy(out, b, (size_t)cut);
        ksnprintf(out + cut, cap - (size_t)cut, "~%08x", name_hash(s, n));
        k = cut + 9;
    }
    kmfree(b);
    return k;
}

/* ------------------------------------------------------------- records */
/* the update sequence of a record or index block: store 0 takes it off after a read (-EIO when a sector is torn),
 * store 1 puts it on before a write (with the next sequence number) */
int nt_fixup(uint8_t *b, uint32_t size, int store)
{
    uint32_t ofs = get_le16(b + 4), cnt = get_le16(b + 6);
    if (cnt < 2 || (ofs & 1) || ofs < 8 || ofs + cnt * 2 > size) return -EIO;
    uint32_t stride = size / (cnt - 1);
    if (stride < 256 || stride * (cnt - 1) != size || (stride & (stride - 1))) return -EIO;
    uint16_t usn = get_le16(b + ofs);
    if (store) {
        usn = (uint16_t)(usn + 1);
        if (usn == 0 || usn == 0xFFFF) usn = 1;
        put_le16(b + ofs, usn);
    }
    for (uint32_t i = 1; i < cnt; i++) {
        uint8_t *e = b + i * stride - 2;
        if (store) { put_le16(b + ofs + 2 * i, get_le16(e)); put_le16(e, usn); }
        else {
            if (get_le16(e) != usn) return -EIO;
            put_le16(e, get_le16(b + ofs + 2 * i));
        }
    }
    return 0;
}

/* the attribute after prev (0: the first) of a fixed-up record; 0 at the end or where the record is damaged */
uint8_t *nt_rec_attr(uint8_t *rec, uint32_t size, uint8_t *prev)
{
    uint32_t used = get_le32(rec + 24);
    if (used > size) used = size;
    uint32_t at = prev ? (uint32_t)(prev - rec) + get_le32(prev + 4) : get_le16(rec + 20);
    if (at + 8 > used) return 0;
    if (get_le32(rec + at) == AT_END) return 0;
    uint32_t len = get_le32(rec + at + 4);
    if (len < 24 || (len & 7) || at + len > used) return 0;
    if (rec[at + 8] && len < 64) return 0;
    return rec + at;
}

static int attr_named(const uint8_t *a, const uint16_t *name, uint32_t nlen)
{
    uint32_t len = get_le32(a + 4), nl = a[9], no = get_le16(a + 10);
    if (nl != nlen) return 0;
    if (!nl) return 1;
    if (no + nl * 2 > len) return 0;
    for (uint32_t i = 0; i < nl; i++) if (get_le16(a + no + 2 * i) != name[i]) return 0;
    return 1;
}

/* a resident attribute's value: 0 when damaged */
static const uint8_t *res_val(const uint8_t *a, uint32_t *vlen)
{
    uint32_t len = get_le32(a + 4), vl = get_le32(a + 16), vo = get_le16(a + 20);
    if (a[8] || vo > len || vl > len - vo) return 0;
    *vlen = vl;
    return a + vo;
}

/* 0, or why record b is not a good FILE record */
static const char *rec_bad(const struct nt_fs *fs, uint8_t *b)
{
    if (!memcmp(b, "BAAD", 4)) return "the record is marked bad (BAAD: chkdsk found it torn)";
    if (memcmp(b, "FILE", 4)) return get_le32(b) ? "no FILE signature" : "no FILE signature (zeros: never written, or past the MFT's runs)";
    if (nt_fixup(b, fs->rec, 0)) return "update sequence does not match (a torn write, or a bad sequence array)";
    uint32_t ao = get_le16(b + 20), used = get_le32(b + 24);
    if (ao < 42 || ao >= used || used > fs->rec || (ao & 7)) return "header out of range (attribute offset or bytes in use)";
    return 0;
}

static int rec_check(const struct nt_fs *fs, uint8_t *b)
{
    const char *why = rec_bad(fs, b);
    return why ? nt_eio(fs, NT_CTX, 0, why) : 0;
}

static int runs_add(struct nt_runs *rl, uint64_t vcn, uint64_t len, int64_t lcn)
{
    if (rl->n) {
        struct nt_run *l = &rl->r[rl->n - 1];
        if (l->vcn + l->len == vcn && ((lcn < 0 && l->lcn < 0) || (lcn >= 0 && l->lcn >= 0 && l->lcn + (int64_t)l->len == lcn))) {
            l->len += len;
            return 0;
        }
    }
    if (rl->n == rl->cap) {
        uint32_t c = rl->cap ? rl->cap * 2 : 8;
        struct nt_run *r = krealloc(rl->r, c * sizeof *r);
        if (!r) return -ENOMEM;
        rl->r = r;
        rl->cap = c;
    }
    rl->r[rl->n].vcn = vcn;
    rl->r[rl->n].len = len;
    rl->r[rl->n].lcn = lcn;
    rl->n++;
    return 0;
}

/* the mapping pairs at p (up to end) from vcn on, added to rl */
static int runs_decode(const struct nt_fs *fs, const uint8_t *p, const uint8_t *end, uint64_t vcn, struct nt_runs *rl)
{
    int64_t lcn = 0;
    while (p < end && *p) {
        uint32_t ln = *p & 15, on = *p >> 4;
        p++;
        if (!ln || ln > 8 || on > 8 || p + ln + on > end) return nt_eio(fs, NT_CTX, 0, "runlist: a bad header byte or past its attribute");
        uint64_t len = 0;
        for (uint32_t i = 0; i < ln; i++) len |= (uint64_t)p[i] << (8 * i);
        p += ln;
        if (!len || (int64_t)len < 0) return nt_eio(fs, NT_CTX, 0, "runlist: a run of length 0");
        int rc;
        if (on) {
            uint64_t d = 0;
            for (uint32_t i = 0; i < on; i++) d |= (uint64_t)p[i] << (8 * i);
            if (on < 8 && (p[on - 1] & 0x80)) d |= ~0ull << (8 * on);
            p += on;
            lcn += (int64_t)d;
            if (lcn < 0 || (uint64_t)lcn + len > fs->nclus || (uint64_t)lcn + len < len)
                return nt_eio(fs, NT_CTX, 0, "runlist: a run outside the volume");
            rc = runs_add(rl, vcn, len, lcn);
        } else rc = runs_add(rl, vcn, len, -1);
        if (rc) return rc;
        vcn += len;
    }
    return 0;
}

/* the run holding vcn, 0 when vcn is past the runs */
static const struct nt_run *run_find(const struct nt_runs *rl, uint64_t vcn)
{
    uint32_t lo = 0, hi = rl->n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (rl->r[mid].vcn <= vcn) lo = mid + 1; else hi = mid;
    }
    if (!lo) return 0;
    const struct nt_run *r = &rl->r[lo - 1];
    return vcn < r->vcn + r->len ? r : 0;
}

/* bytes [off, off+n) of what rl maps; holes and what lies past the runs read as zeros */
int nt_runs_read(struct nt_fs *fs, const struct nt_runs *rl, uint64_t off, void *buf, size_t n)
{
    uint8_t *b = buf;
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, vcn = pos >> fs->cshift;
        uint32_t in = (uint32_t)(pos & (fs->clus - 1));
        const struct nt_run *r = run_find(rl, vcn);
        uint64_t avail = r ? ((r->vcn + r->len - vcn) << fs->cshift) - in : fs->clus - in;
        size_t k = avail < n - done ? (size_t)avail : n - done;
        if (k > (4u << 20)) k = 4u << 20;
        if (!r || r->lcn < 0) memset(b + done, 0, k);
        else {
            int rc = blk_pread(fs->dev, (((uint64_t)r->lcn + vcn - r->vcn) << fs->cshift) + in, b + done, k);
            if (rc) return rc;
        }
        done += k;
        if (done < n && (done & ((1u << 22) - 1)) < k) task_yield();
    }
    return 0;
}

/* record no of the MFT, fixed up and checked, into out */
int nt_rec_get(struct nt_fs *fs, uint64_t no, uint8_t *out)
{
    uint32_t slot = (uint32_t)(no % NT_RCACHE);
    if (fs->rc_no[slot] == no) { memcpy(out, fs->rc_buf + (size_t)slot * fs->rec, fs->rec); return 0; }
    if ((no + 1) * fs->rec > fs->mft_bytes) return -ENOENT;
    int rc = nt_runs_read(fs, &fs->mft, no * fs->rec, out, fs->rec);
    if (rc) return rc;
    const char *why = rec_bad(fs, out);
    if (why) return nt_eio(fs, no, 0, why);
    /* The record's own number (offset 44) exists only when its update sequence starts at 48 (the 3.1 header).
     * Linux's ntfs3 writes the older header, the update sequence at 42: then bytes 44-47 belong to that array.
     * A 3.1 header whose number is stale is read too (magic and fixups passed): noted once per volume, never an
     * error.  ntfs_write.c puts the right number in before it writes such a record back. */
    if (fs->ver_major >= 3 && get_le16(out + 4) >= 48 && get_le32(out + 44) != (uint32_t)no && !fs->n_stale++)
        klog(KLOG_NOTICE, "ntfs: %s: a record carries a stale number field (as Linux's ntfs3 can write it): read as it is",
             fs->dev ? ((blk_dev *)fs->dev)->name : "?");
    fs->rc_no[slot] = no;
    memcpy(fs->rc_buf + (size_t)slot * fs->rec, out, fs->rec);
    return 0;
}

/* ------------------------------------------------------------- attributes */
void nt_attr_free(struct nt_attr *a)
{
    kmfree(a->val);
    kmfree(a->runs.r);
    memset(a, 0, sizeof *a);
}

/* one piece of an attribute (header a) into out */
static int attr_take(struct nt_fs *fs, const uint8_t *a, struct nt_attr *out, int first)
{
    uint32_t len = get_le32(a + 4);
    if (first) {
        out->type = get_le32(a);
        out->nonres = a[8];
        out->flags = get_le16(a + 12);
    }
    if (!a[8]) {
        uint32_t vl;
        const uint8_t *v = res_val(a, &vl);
        if (!v) return nt_eio(fs, NT_CTX, get_le32(a), "resident value out of range");
        if (!first) return nt_eio(fs, NT_CTX, get_le32(a), "a resident piece after the first piece");
        out->val = kmalloc(vl ? vl : 1);
        if (!out->val) return -ENOMEM;
        memcpy(out->val, v, vl);
        out->vlen = vl;
        out->size = out->alloc = out->init = out->comp = vl;
        return 0;
    }
    if (!out->nonres) return nt_eio(fs, NT_CTX, get_le32(a), "resident and non-resident pieces mixed");
    uint64_t low = get_le64(a + 16), high = get_le64(a + 24);
    uint32_t mpo = get_le16(a + 32);
    if (mpo > len || (mpo == len && high + 1 != low)) return nt_eio(fs, NT_CTX, get_le32(a), "mapping pairs offset out of range");
    if (high + 1 < low) return nt_eio(fs, NT_CTX, get_le32(a), "highest VCN below lowest VCN");
    if (low == 0) {
        out->alloc = get_le64(a + 40);
        out->size = get_le64(a + 48);
        out->init = get_le64(a + 56);
        out->comp = (out->flags & (AF_COMPRESSED | AF_SPARSE)) && mpo >= 72 ? get_le64(a + 64) : out->alloc;
        out->cu_shift = a[34];
        if (out->init > out->size) out->init = out->size;
    }
    uint64_t at = out->runs.n ? out->runs.r[out->runs.n - 1].vcn + out->runs.r[out->runs.n - 1].len : 0;
    if (low < at) return nt_eio(fs, NT_CTX, get_le32(a), "pieces overlap or are out of order");
    if (low > at) {
        int rc = runs_add(&out->runs, at, low - at, -1);       /* a gap between pieces: a hole */
        if (rc) return rc;
    }
    out->pieces++;
    return runs_decode(fs, a + mpo, a + len, low, &out->runs);
}

/* the value of an attribute list (resident or not), kmalloc'ed */
static int list_value(struct nt_fs *fs, const uint8_t *a, uint8_t **out, uint32_t *olen)
{
    struct nt_attr l;
    memset(&l, 0, sizeof l);
    int rc = attr_take(fs, a, &l, 1);
    if (!rc && (l.size > (1u << 20) || !l.size)) rc = nt_eio(fs, NT_CTX, AT_LIST, "attribute list empty or over 1 MiB");
    if (!rc && l.nonres) {
        uint8_t *v = kmalloc((size_t)l.size);
        rc = !v ? -ENOMEM : nt_runs_read(fs, &l.runs, 0, v, (size_t)l.size);
        if (rc) kmfree(v); else { *out = v; *olen = (uint32_t)l.size; }
    } else if (!rc) { *out = l.val; *olen = l.vlen; l.val = 0; }
    nt_attr_free(&l);
    return rc;
}

/* the attribute (type, name) of record ino with all its pieces: 0, -ENOENT, -EIO */
int nt_attr_get(struct nt_fs *fs, uint64_t ino, uint32_t type, const uint16_t *name, uint32_t nlen, struct nt_attr *out)
{
    memset(out, 0, sizeof *out);
    uint8_t *base = kmalloc(2 * (size_t)fs->rec), *ext = base + fs->rec;
    if (!base) return -ENOMEM;
    uint64_t ctx = nt_ctx;
    nt_ctx = ino;
    int rc = nt_rec_get(fs, ino, base);
    uint8_t *a = 0, *list = 0;
    if (!rc) {
        while ((a = nt_rec_attr(base, fs->rec, a)) && get_le32(a) != AT_LIST) {}
        if (!a) {
            rc = -ENOENT;
            while ((a = nt_rec_attr(base, fs->rec, a)))
                if (get_le32(a) == type && attr_named(a, name, nlen)) { rc = attr_take(fs, a, out, 1); out->rec = ino; break; }
        } else {
            uint32_t ll = 0;
            rc = list_value(fs, a, &list, &ll);
            uint64_t have = ~0ull;
            int found = 0;
            /* the pieces in the order of their first VCN, whatever order the list has them in */
            uint32_t *ord = 0, nord = 0, cap = 0;
            for (uint8_t *p = list; !rc && p + 26 <= list + ll;) {
                uint32_t el = get_le16(p + 4), nl = p[6], no = p[7];
                if (el < 26 || p + el > list + ll || no + nl * 2 > el) break;
                int match = get_le32(p) == type && nl == nlen;
                for (uint32_t i = 0; match && i < nl; i++) if (get_le16(p + no + 2 * i) != name[i]) match = 0;
                if (match) {
                    if (nord == cap) {
                        uint32_t *o = krealloc(ord, (cap = cap ? 2 * cap : 16) * sizeof *o);
                        if (!o) { rc = -ENOMEM; break; }
                        ord = o;
                    }
                    uint32_t at = nord++;
                    while (at && get_le64(list + ord[at - 1] + 8) > get_le64(p + 8)) { ord[at] = ord[at - 1]; at--; }
                    ord[at] = (uint32_t)(p - list);
                }
                p += el;
            }
            for (uint32_t k = 0; !rc && k < nord; k++) {
                uint8_t *p = list + ord[k];
                {
                    uint64_t r = NT_MREF(get_le64(p + 16));
                    uint16_t inst = get_le16(p + 24);
                    uint8_t *rb = base;
                    if (r != ino) {
                        if (r != have) { rc = nt_rec_get(fs, r, ext); have = rc ? ~0ull : r; }
                        if (!rc && NT_MREF(get_le64(ext + 32)) != ino)
                            rc = nt_eio(fs, ino, type, "attribute list: the extension record belongs to another file");
                        rb = ext;
                    }
                    uint8_t *x = 0;
                    while (!rc && (x = nt_rec_attr(rb, fs->rec, x)))
                        if (get_le32(x) == type && get_le16(x + 14) == inst && attr_named(x, name, nlen)) break;
                    /* an instance number that does not match (written by another driver): the piece with this first
                     * VCN, as ntfs3 finds it */
                    while (!rc && !x && (x = nt_rec_attr(rb, fs->rec, x)))
                        if (get_le32(x) == type && attr_named(x, name, nlen) &&
                            (x[8] ? get_le64(x + 16) == get_le64(p + 8) : !get_le64(p + 8))) break;
                    if (!rc && !x) rc = nt_eio(fs, ino, type, "attribute list: its record has no such attribute");
                    if (!rc) {
                        if (!found) out->rec = r;
                        rc = attr_take(fs, x, out, !found);
                        found = 1;
                    }
                }
            }
            kmfree(ord);
            if (!rc && !found) rc = -ENOENT;
            kmfree(list);
        }
    }
    kmfree(base);
    if (rc) nt_attr_free(out);
    nt_ctx = ctx;
    return rc;
}

/* LZNT1: one compression unit; what the input does not fill reads as zeros */
static int lznt1(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen)
{
    size_t ip = 0, op = 0;
    while (op < outlen && ip + 2 <= inlen) {
        uint32_t h = get_le16(in + ip);
        if (!h) break;
        size_t clen = (h & 0xFFF) + 1;
        ip += 2;
        if (ip + clen > inlen) return nt_eio(0, NT_CTX, AT_DATA, "compressed data: a chunk past its unit");
        size_t cs = op, ce = op + 4096 < outlen ? op + 4096 : outlen;
        if (!(h & 0x8000)) {
            size_t k = clen < ce - op ? clen : ce - op;
            memcpy(out + op, in + ip, k);
            op += k;
        } else {
            const uint8_t *p = in + ip, *pe = p + clen;
            while (p < pe && op < ce) {
                uint32_t fl = *p++;
                for (int b = 0; b < 8 && p < pe && op < ce; b++, fl >>= 1) {
                    if (!(fl & 1)) { out[op++] = *p++; continue; }
                    if (p + 2 > pe) return nt_eio(0, NT_CTX, AT_DATA, "compressed data: a token cut off");
                    uint32_t t = get_le16(p);
                    p += 2;
                    size_t pos = op - cs;
                    if (!pos) return nt_eio(0, NT_CTX, AT_DATA, "compressed data: a back reference at the start");
                    uint32_t lg = 0;
                    for (size_t i = pos - 1; i >= 0x10; i >>= 1) lg++;
                    size_t back = (t >> (12 - lg)) + 1, len = (t & (0xFFFu >> lg)) + 3;
                    if (back > pos) return nt_eio(0, NT_CTX, AT_DATA, "compressed data: a back reference too far");
                    for (; len && op < ce; len--, op++) out[op] = out[op - back];
                }
            }
        }
        ip += clen;
        if (op < ce) { memset(out + op, 0, ce - op); op = ce; }      /* a chunk that ended early: zeros to its end */
    }
    if (op < outlen) memset(out + op, 0, outlen - op);
    return 0;
}

/* a compressed attribute's bytes */
static int cread(struct nt_fs *fs, const struct nt_attr *a, uint64_t off, uint8_t *buf, size_t n)
{
    uint32_t ucl = 1u << a->cu_shift;
    uint64_t ub = (uint64_t)fs->clus << a->cu_shift;
    if (a->cu_shift > 8 || ub > (1u << 20) || !fs->cu_buf) return -EOPNOTSUPP;
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, vcn0 = (pos / ub) << a->cu_shift;
        size_t in = (size_t)(pos % ub), k = ub - in < n - done ? (size_t)(ub - in) : n - done;
        uint32_t used = 0, holes = 0;
        for (uint64_t v = vcn0; v < vcn0 + ucl;) {
            const struct nt_run *r = run_find(&a->runs, v);
            uint64_t take = r ? r->vcn + r->len - v : 1;
            if (take > vcn0 + ucl - v) take = vcn0 + ucl - v;
            if (!r || r->lcn < 0) holes += (uint32_t)take;
            else { if (holes) return nt_eio(fs, a->rec, a->type, "compressed data: a hole before data in a unit"); used += (uint32_t)take; }
            v += take;
        }
        int rc = 0;
        if (used == ucl) rc = nt_runs_read(fs, &a->runs, pos, buf + done, k);
        else if (!used) memset(buf + done, 0, k);
        else {
            if (fs->cu_ino != a->rec + 1 || fs->cu_vcn != vcn0) {
                fs->cu_ino = 0;
                rc = nt_runs_read(fs, &a->runs, vcn0 << fs->cshift, fs->cu_in, (size_t)used << fs->cshift);
                if (!rc) rc = lznt1(fs->cu_in, (size_t)used << fs->cshift, fs->cu_buf, (size_t)ub);
                if (!rc) { fs->cu_ino = a->rec + 1; fs->cu_vcn = vcn0; }
            }
            if (!rc) memcpy(buf + done, fs->cu_buf + in, k);
        }
        if (rc) return rc;
        done += k;
    }
    return 0;
}

/* bytes [off, off+n) of an attribute's value, which the caller keeps within a->size */
int nt_attr_read(struct nt_fs *fs, const struct nt_attr *a, uint64_t off, void *buf, size_t n)
{
    uint8_t *b = buf;
    if (off > a->size || n > a->size - off) return nt_eio(fs, a->rec, a->type, "a read past the attribute's size");
    if (!a->nonres) { memcpy(b, a->val + off, n); return 0; }
    size_t real = off >= a->init ? 0 : a->init - off < n ? (size_t)(a->init - off) : n;
    int rc = 0;
    if (real) rc = (a->flags & AF_COMPRESSED) && a->cu_shift ? cread(fs, a, off, b, real) : nt_runs_read(fs, &a->runs, off, b, real);
    if (real < n) memset(b + real, 0, n - real);
    return rc;
}

/* ------------------------------------------------------------- nodes */
static void node_free(struct nt_node *n)
{
    nt_attr_free(&n->data);
    nt_attr_free(&n->ialloc);
    kmfree(n->iroot);
    kmfree(n->ibmp);
    kmfree(n->rp);
    memset(n, 0, sizeof *n);
}

void nt_node_drop(struct nt_fs *fs, uint64_t ino)
{
    for (int i = 0; i < NT_NCACHE; i++) if (fs->nodes[i].ino == ino) node_free(&fs->nodes[i]);
    if (fs->cu_ino) fs->cu_ino = 0;
}

struct node_scan { struct nt_node *n; uint8_t *rp; uint32_t rplen; int have_std; };

static void node_attr(struct node_scan *s, const uint8_t *a)
{
    uint32_t vl, t = get_le32(a);
    const uint8_t *v;
    if (a[8] || !(v = res_val(a, &vl))) return;
    if (t == AT_STD && vl >= 48 && !s->have_std) {
        s->n->t_cr = (int64_t)get_le64(v);
        s->n->t_mod = (int64_t)get_le64(v + 8);
        s->n->t_chg = (int64_t)get_le64(v + 16);
        s->n->t_acc = (int64_t)get_le64(v + 24);
        s->n->fattr = get_le32(v + 32);
        s->n->secid = vl >= 56 ? get_le32(v + 52) : 0;
        s->have_std = 1;
    } else if (t == AT_FNAME && vl >= 66) {
        if (v[65] != NS_DOS) {
            if (!s->n->nlink) s->n->parent = NT_MREF(get_le64(v));
            s->n->nlink++;
        }
    } else if (t == AT_REPARSE && vl >= 8 && !s->rp) {
        s->rp = kmalloc(vl);
        if (s->rp) { memcpy(s->rp, v, vl); s->rplen = vl; }
    }
}

/* a file's facts, from the cache or its records; 0 with *err when it cannot be read */
struct nt_node *nt_node_get(struct nt_fs *fs, uint64_t ino, int *err)
{
    struct nt_node *n = 0;
    *err = 0;
    for (int i = 0; i < NT_NCACHE; i++)
        if (fs->nodes[i].ino == ino) { fs->nodes[i].stamp = ++fs->clock; return &fs->nodes[i]; }
    for (int i = 0; i < NT_NCACHE; i++) {
        struct nt_node *c = &fs->nodes[i];
        if (!c->ino) { n = c; break; }
        if (!n || c->stamp < n->stamp) n = c;
    }
    node_free(n);
    uint8_t *rec = kmalloc(2 * (size_t)fs->rec), *ext = rec + fs->rec;
    struct node_scan s;
    memset(&s, 0, sizeof s);
    s.n = n;
    uint64_t ctx = nt_ctx;
    nt_ctx = ino;
    int rc = !rec ? -ENOMEM : nt_rec_get(fs, ino, rec);
    if (!rc && (!(get_le16(rec + 22) & RF_INUSE) || NT_MREF(get_le64(rec + 32)))) rc = -ENOENT;
    if (!rc) {
        n->seq = get_le16(rec + 16);
        n->rflags = get_le16(rec + 22);
        uint8_t *a = 0;
        while ((a = nt_rec_attr(rec, fs->rec, a)) && get_le32(a) != AT_LIST) {}
        if (!a) {
            while ((a = nt_rec_attr(rec, fs->rec, a))) node_attr(&s, a);
        } else {
            uint8_t *list = 0;
            uint32_t ll = 0;
            uint64_t have = ~0ull;
            n->has_list = 1;
            rc = list_value(fs, a, &list, &ll);
            for (uint8_t *p = list; !rc && p + 26 <= list + ll;) {
                uint32_t el = get_le16(p + 4), t = get_le32(p);
                if (el < 26 || p + el > list + ll) break;
                if (t == AT_STD || t == AT_FNAME || t == AT_REPARSE) {
                    uint64_t r = NT_MREF(get_le64(p + 16));
                    uint8_t *rb = rec, *x = 0;
                    if (r != ino) {
                        if (r != have) { int e = nt_rec_get(fs, r, ext); have = e ? ~0ull : r; }
                        rb = have == r ? ext : 0;
                    }
                    while (rb && (x = nt_rec_attr(rb, fs->rec, x)))
                        if (get_le32(x) == t && get_le16(x + 14) == get_le16(p + 24)) { node_attr(&s, x); break; }
                    if (rb && !x && t != AT_FNAME)             /* an instance that does not match: the one of its type */
                        while ((x = nt_rec_attr(rb, fs->rec, x))) if (get_le32(x) == t) { node_attr(&s, x); break; }
                }
                p += el;
            }
            kmfree(list);
        }
    }
    if (!rc && !s.have_std) rc = nt_eio(fs, ino, AT_STD, "no $STANDARD_INFORMATION (or not resident)");
    if (!rc) {
        int e = nt_attr_get(fs, ino, AT_DATA, 0, 0, &n->data);
        if (e && e != -ENOENT) rc = e;
    }
    if (!rc && (n->rflags & RF_DIR)) {
        struct nt_attr ir;
        rc = nt_attr_get(fs, ino, AT_IROOT, I30, 4, &ir);
        if (rc == -ENOENT) rc = nt_eio(fs, ino, AT_IROOT, "a folder without $INDEX_ROOT $I30");
        else if (!rc && (ir.nonres || ir.vlen < 32)) rc = nt_eio(fs, ino, AT_IROOT, "$INDEX_ROOT non-resident or too small");
        else if (!rc && get_le32(ir.val) != AT_FNAME) rc = nt_eio(fs, ino, AT_IROOT, "$INDEX_ROOT does not index file names");
        if (!rc) { n->iroot = ir.val; n->iroot_len = ir.vlen; ir.val = 0; }
        nt_attr_free(&ir);
        if (!rc) {
            int e = nt_attr_get(fs, ino, AT_IALLOC, I30, 4, &n->ialloc);
            if (!e) {
                struct nt_attr bm;
                e = nt_attr_get(fs, ino, AT_BITMAP, I30, 4, &bm);
                if (!e && bm.size <= (16u << 20)) {
                    n->ibmp = kmalloc((size_t)bm.size + 1);
                    n->ibmp_len = (uint32_t)bm.size;
                    e = !n->ibmp ? -ENOMEM : nt_attr_read(fs, &bm, 0, n->ibmp, (size_t)bm.size);
                } else if (!e) e = nt_eio(fs, ino, AT_BITMAP, "index bitmap over 16 MiB");
                else if (e == -ENOENT) e = nt_eio(fs, ino, AT_BITMAP, "$INDEX_ALLOCATION without its $BITMAP");
                nt_attr_free(&bm);
            } else if (e == -ENOENT) e = 0;
            if (e) rc = e;
        }
        n->kind = NK_DIR;
    } else n->kind = NK_REG;
    if (!rc) {
        if (s.rp) n->reparse = get_le32(s.rp);
        if (n->reparse == RT_SYMLINK || n->reparse == RT_MOUNT || n->reparse == RT_LXLINK) n->kind = NK_LNK;
        else if (n->kind == NK_REG && (n->fattr & FA_SYSTEM) && n->data.size >= 10 && n->data.size <= 8 + 2 * 1024 &&
                 !(n->data.flags & (AF_COMPRESSED | AF_ENCRYPTED))) {
            uint8_t m[8];
            if (!nt_attr_read(fs, &n->data, 0, m, 8) && !memcmp(m, "IntxLNK\1", 8)) n->kind = NK_LNK;   /* ntfs-3g's own links */
        }
        if (n->reparse == RT_WOF || n->reparse == RT_DEDUP) { n->special = -EOPNOTSUPP; fs->n_wof++; }
        else if ((n->data.flags & AF_ENCRYPTED) || (n->fattr & FA_ENCRYPTED)) { n->special = -EACCES; fs->n_enc++; }
        if (n->kind == NK_LNK && s.rp) { n->rp = s.rp; n->rplen = s.rplen; s.rp = 0; }
    }
    kmfree(s.rp);
    kmfree(rec);
    nt_ctx = ctx;
    if (rc) { node_free(n); *err = rc; return 0; }
    n->ino = ino;
    n->stamp = ++fs->clock;
    return n;
}

/* ------------------------------------------------------------- why (/proc/ntfs) */
/* Everything about record no that reading it looks at, one fact a line through out(): numbers, types, sizes,
 * offsets, never a name or a value; then whether the driver can read the file, and the reason if not. */
#define WL(...) do { char l_[200]; ksnprintf(l_, sizeof l_, __VA_ARGS__); out(arg, l_); } while (0)

static void why_attrs(struct nt_fs *fs, uint64_t no, uint8_t *r, void (*out)(void *, const char *), void *arg)
{
    uint32_t used = get_le32(r + 24), at = get_le16(r + 20);
    WL("record %llu: seq %u, flags 0x%x%s%s, base %llu, links %u, bytes in use %u of %u, attributes at %u, next instance %u",
       (unsigned long long)no, get_le16(r + 16), get_le16(r + 22), (get_le16(r + 22) & RF_INUSE) ? " in use" : " free",
       (get_le16(r + 22) & RF_DIR) ? " folder" : "", (unsigned long long)NT_MREF(get_le64(r + 32)), get_le16(r + 18),
       used, get_le32(r + 28), at, get_le16(r + 40));
    if (used > fs->rec) used = fs->rec;
    for (int k = 0; k < 64; k++) {
        if (at + 4 > used) { WL("walk: stops at %u: past bytes in use (no end marker)", at); return; }
        uint32_t t = get_le32(r + at);
        if (t == AT_END) { WL("walk: end marker at %u", at); return; }
        if (at + 16 > used) { WL("walk: stops at %u: a header cut off by bytes in use", at); return; }
        uint32_t len = get_le32(r + at + 4);
        const uint8_t *a = r + at;
        if (len < 24 || (len & 7) || at + len > used || (a[8] && len < 64)) {
            WL("walk: stops at %u: type 0x%x with length %u is not valid (bytes in use %u)", at, t, len, used);
            return;
        }
        if (!a[8])
            WL("attr at %u: type 0x%x resident, length %u, value %u at %u, name length %u, flags 0x%x, instance %u%s",
               at, t, len, get_le32(a + 16), get_le16(a + 20), a[9], get_le16(a + 12), get_le16(a + 14),
               t == AT_FNAME && get_le32(a + 16) >= 66 ? (a[get_le16(a + 20) + 65] == NS_DOS ? ", DOS name" :
                   a[get_le16(a + 20) + 65] == NS_WIN32 ? ", Win32 name" : a[get_le16(a + 20) + 65] == 3 ? ", Win32+DOS name" : ", POSIX name") : "");
        else {
            struct nt_runs rl;
            memset(&rl, 0, sizeof rl);
            uint32_t mpo = get_le16(a + 32);
            int rc = mpo < len ? runs_decode(fs, a + mpo, a + len, get_le64(a + 16), &rl) : -1;
            WL("attr at %u: type 0x%x non-resident, length %u, name length %u, flags 0x%x, instance %u, VCN %lld-%lld, "
               "pairs at %u, unit %u%s", at, t, len, a[9], get_le16(a + 12), get_le16(a + 14), (long long)get_le64(a + 16),
               (long long)get_le64(a + 24), mpo, a[34], rc ? ", runs NOT readable" : "");
            if (!get_le64(a + 16))
                WL("attr at %u: allocated %llu, size %llu, initialized %llu, runs %u", at, (unsigned long long)get_le64(a + 40),
                   (unsigned long long)get_le64(a + 48), (unsigned long long)get_le64(a + 56), rl.n);
            kmfree(rl.r);
        }
        at += len;
    }
}

void nt_why(struct nt_fs *fs, uint64_t no, void (*out)(void *, const char *), void *arg)
{
    uint8_t *r = kmalloc(2 * (size_t)fs->rec), *x = r ? r + fs->rec : 0;
    if (!r) return;
    nt_last_why = 0;
    nt_last_type = 0;
    nt_last_rec = NT_CTX;
    int rc = (no + 1) * fs->rec > fs->mft_bytes ? -ENOENT : nt_runs_read(fs, &fs->mft, no * fs->rec, r, fs->rec);
    const char *bad = rc ? 0 : rec_bad(fs, r);
    if (rc) WL("record %llu: cannot be read (%d; the MFT has %llu records)", (unsigned long long)no, rc,
               (unsigned long long)(fs->mft_bytes / fs->rec));
    else if (bad) WL("record %llu: %s", (unsigned long long)no, bad);
    else {
        if (get_le16(r + 4) < 48)
            WL("record %llu: the older header (update sequence at %u): no number field", (unsigned long long)no, get_le16(r + 4));
        else if (get_le32(r + 44) != (uint32_t)no)
            WL("record %llu: its own number field says %u (stale: read anyway)", (unsigned long long)no, get_le32(r + 44));
        why_attrs(fs, no, r, out, arg);
        uint8_t *la = 0;
        while ((la = nt_rec_attr(r, fs->rec, la)) && get_le32(la) != AT_LIST) {}
        uint8_t *list = 0;
        uint32_t ll = 0;
        if (la && !(rc = list_value(fs, la, &list, &ll))) {
            uint64_t seen[16];
            int ns = 0, k = 0;
            for (uint32_t p = 0; p + 26 <= ll && k < 400; k++) {
                uint32_t el = get_le16(list + p + 4), t = get_le32(list + p);
                if (el < 26 || p + el > ll) { WL("list: entry %d at %u has length %u: the list stops", k, p, el); break; }
                uint64_t rno = NT_MREF(get_le64(list + p + 16));
                uint16_t inst = get_le16(list + p + 24);
                const char *st = "found";
                if (rno == no) {
                    uint8_t *y = 0;
                    while ((y = nt_rec_attr(r, fs->rec, y))) if (get_le32(y) == t && get_le16(y + 14) == inst) break;
                    if (!y) st = "MISSING in this record";
                } else {
                    int e = nt_rec_get(fs, rno, x);
                    if (e) st = "its record cannot be read";
                    else if (NT_MREF(get_le64(x + 32)) != no) st = "its record belongs to another file";
                    else {
                        uint8_t *y = 0;
                        while ((y = nt_rec_attr(x, fs->rec, y))) if (get_le32(y) == t && get_le16(y + 14) == inst) break;
                        if (!y) st = "MISSING in its record";
                    }
                    int have = 0;
                    for (int i = 0; i < ns; i++) if (seen[i] == rno) have = 1;
                    if (!have && ns < 16) seen[ns++] = rno;
                }
                WL("list %d: type 0x%x, name length %u, lowest VCN %llu, record %llu%s, instance %u: %s", k, t, list[p + 6],
                   (unsigned long long)get_le64(list + p + 8), (unsigned long long)rno, rno == no ? " (this one)" : "", inst, st);
                p += el;
            }
            for (int i = 0; i < ns; i++) {
                int e = nt_runs_read(fs, &fs->mft, seen[i] * fs->rec, x, fs->rec);
                const char *b2 = e ? "cannot be read" : rec_bad(fs, x);
                if (b2) WL("record %llu: %s", (unsigned long long)seen[i], b2);
                else why_attrs(fs, seen[i], x, out, arg);
            }
        } else if (la) WL("list: cannot be read (%d)", rc);
        kmfree(list);
    }
    /* what the driver makes of it */
    for (int i = 0; i < NT_NCACHE; i++) if (fs->nodes[i].ino == no) node_free(&fs->nodes[i]);
    nt_last_why = 0;
    int e;
    struct nt_node *n = nt_node_get(fs, no, &e);
    if (n) WL("driver: reads it: %s, %u name(s), parent %llu, attributes 0x%x, reparse 0x%x, size %llu%s",
              n->kind == NK_DIR ? "folder" : n->kind == NK_LNK ? "link" : "file", n->nlink, (unsigned long long)n->parent,
              n->fattr, n->reparse, (unsigned long long)n->data.size, n->special ? ", content refused (special)" : "");
    else if (nt_last_why) WL("driver: error %d: %s (record %lld, attribute 0x%x)", e, nt_last_why, (long long)nt_last_rec, nt_last_type);
    else WL("driver: error %d", e);
    kmfree(r);
}

/* ------------------------------------------------------------- links */
static size_t slashes(char *s)
{
    size_t k = 0;
    for (; s[k]; k++) if (s[k] == '\\') s[k] = '/';
    return k;
}

/* the target of link ino as text: Windows' absolute form (the NT prefix, then "C:\a\b": a junction, an absolute symlink) becomes a path from the
 * link to a\b on this volume, as ntfs-3g shows it; relative ones keep their path with "/". */
static int link_text(struct nt_fs *fs, uint64_t ino, char *out, size_t cap)
{
    int rc;
    struct nt_node *n = nt_node_get(fs, ino, &rc);
    if (!n) return rc;
    if (n->kind != NK_LNK) return -EINVAL;
    uint64_t parent = n->parent;
    char *t = kmalloc(4 * 1024 + 16);
    if (!t) return -ENOMEM;
    int abs = 0;
    rc = -EIO;
    if (!n->reparse) {                                   /* Interix: "IntxLNK\1" and the target in UTF-16 */
        uint32_t len = (uint32_t)n->data.size;
        uint8_t *v = kmalloc(len);
        if (v && !nt_attr_read(fs, &n->data, 0, v, len)) rc = nt_16_to_utf8((const uint16_t *)(v + 8), (int)(len - 8) / 2, t, 4 * 1024);
        kmfree(v);
    } else {
        const uint8_t *v = n->rp;
        uint32_t dl = v && n->rplen >= 8 ? get_le16(v + 4) : 0;
        if (dl + 8 > n->rplen) dl = 0;
        if (n->reparse == RT_LXLINK) {
            if (dl >= 4 && dl - 4 < 4 * 1024) { memcpy(t, v + 12, dl - 4); t[dl - 4] = 0; rc = (int)(dl - 4); }
        } else {
            uint32_t hdr = n->reparse == RT_SYMLINK ? 12 : 8;
            if (dl >= hdr) {
                uint32_t so = get_le16(v + 8), sl = get_le16(v + 10);
                if (so + sl <= dl - hdr && !(sl & 1))
                    rc = nt_16_to_utf8((const uint16_t *)(v + 8 + hdr + so), (int)sl / 2, t, 4 * 1024);
                abs = !(n->reparse == RT_SYMLINK && (get_le32(v + 16) & 1));
            }
        }
    }
    if (rc >= 0) {
        slashes(t);
        const char *p = t;
        if (abs && p[0] == '/' && p[1] == '?' && p[2] == '?' && p[3] == '/') p += 4;      /* the NT prefix */
        if (abs && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' && (p[2] == '/' || !p[2])) {
            p += p[2] ? 3 : 2;
            int depth = 0;
            int e;
            for (uint64_t d = parent; d != NT_ROOT && depth < 128; depth++) {
                struct nt_node *pn = nt_node_get(fs, d, &e);
                if (!pn) break;
                d = pn->parent;
            }
            size_t k = 0;
            out[0] = 0;
            for (int i = 0; i < depth && k + 4 < cap; i++) { memcpy(out + k, "../", 3); k += 3; }
            if (!depth && k + 3 < cap) { memcpy(out, "./", 2); k = 2; }
            out[k] = 0;
            if (k + strlen(p) + 1 > cap) rc = -ENAMETOOLONG;
            else { strlcpy(out + k, p, cap - k); rc = (int)strlen(out); }
            while (rc > 1 && out[rc - 1] == '/') out[--rc] = 0;
        } else if (strlen(p) + 1 > cap) rc = -ENAMETOOLONG;
        else { strlcpy(out, p, cap); rc = (int)strlen(out); }
    }
    kmfree(t);
    if (rc == -EIO) nt_eio(fs, ino, AT_REPARSE, "a link's reparse data out of range");
    return rc;
}

/* ------------------------------------------------------------- folders */
static int ent_ok(const uint8_t *e, const uint8_t *end)
{
    if (e + 16 > end) return 0;
    uint32_t el = get_le16(e + 8), kl = get_le16(e + 10), fl = get_le16(e + 12);
    if (el < 16 || (el & 7) || e + el > end) return 0;
    if (fl & 1) { if (el < 24) return 0; }
    if (!(fl & 2)) {
        if (kl < 66 || 16 + kl > el - ((fl & 1) ? 8 : 0)) return 0;
        if (66 + 2 * (uint32_t)e[16 + 64] > kl) return 0;
    }
    return 1;
}

/* an index header's entries: *end, or 0 when damaged */
static uint8_t *ih_entries(uint8_t *ih, uint32_t room, uint8_t **end)
{
    uint32_t eo = get_le32(ih), il = get_le32(ih + 4);
    if (eo < 16 || eo > il || il > room) return 0;
    *end = ih + il;
    return ih + eo;
}

/* index block vcn of folder dn, fixed up (in the cache; valid until the next call) */
static uint8_t *iblock(struct nt_fs *fs, struct nt_node *dn, uint64_t vcn, int *err)
{
    uint32_t idx = get_le32(dn->iroot + 8);
    int slot = -1, old = 0;
    for (int i = 0; i < NT_ICACHE; i++) {
        if (fs->ic_dir[i] == dn->ino && fs->ic_vcn[i] == vcn) { fs->ic_stamp[i] = ++fs->clock; return fs->ic_buf + (size_t)i * fs->idx; }
        if (fs->ic_stamp[i] < fs->ic_stamp[old]) old = i;
    }
    slot = old;
    uint64_t off = vcn * (idx >= fs->clus ? fs->clus : 512);
    uint8_t *b = fs->ic_buf + (size_t)slot * fs->idx;
    fs->ic_dir[slot] = 0;
    if (idx != fs->idx) { *err = nt_eio(fs, dn->ino, AT_IROOT, "index block size differs from the boot sector's"); return 0; }
    if (!dn->ialloc.nonres || off + idx > dn->ialloc.size) { *err = nt_eio(fs, dn->ino, AT_IALLOC, "an index block past $INDEX_ALLOCATION"); return 0; }
    int rc = nt_attr_read(fs, &dn->ialloc, off, b, idx);
    if (!rc && memcmp(b, "INDX", 4)) rc = nt_eio(fs, dn->ino, AT_IALLOC, "an index block without INDX signature");
    if (!rc && nt_fixup(b, idx, 0)) rc = nt_eio(fs, dn->ino, AT_IALLOC, "an index block's update sequence does not match");
    if (!rc && get_le64(b + 16) != vcn) rc = nt_eio(fs, dn->ino, AT_IALLOC, "an index block holds another VCN");
    if (rc) { *err = rc; return 0; }
    fs->ic_dir[slot] = dn->ino;
    fs->ic_vcn[slot] = vcn;
    fs->ic_stamp[slot] = ++fs->clock;
    return b;
}

static void ic_drop(struct nt_fs *fs, uint64_t dir)
{
    for (int i = 0; i < NT_ICACHE; i++) if (fs->ic_dir[i] == dir) fs->ic_dir[i] = 0;
}

static int hidden(uint64_t mref) { return mref < NT_FIRST_USER; }

/* the B+ tree walk: the entry whose name equals key with case ignored (an exact match first) */
static int find_entry(struct nt_fs *fs, uint64_t dir, const uint16_t *key, int kl, uint64_t *mref)
{
    int rc;
    struct nt_node *dn = nt_node_get(fs, dir, &rc);
    if (!dn) return rc;
    if (dn->kind != NK_DIR) return -ENOTDIR;
    uint8_t *ih = dn->iroot + 16, *end, *e = ih_entries(ih, dn->iroot_len - 16, &end);
    for (int depth = 0; e && depth < 32; depth++) {
        uint64_t child = ~0ull, ci = ~0ull;
        for (; ent_ok(e, end); e += get_le16(e + 8)) {
            uint32_t fl = get_le16(e + 12);
            if (fl & 2) { if (fl & 1) child = get_le64(e + get_le16(e + 8) - 8); break; }
            const uint8_t *fn = e + 16;
            int c = nt_name_cmp(fs, key, kl, (const uint16_t *)(fn + 66), fn[64], 1);
            if (!c) {
                if (ci == ~0ull) ci = NT_MREF(get_le64(e));
                if (!nt_name_cmp(fs, key, kl, (const uint16_t *)(fn + 66), fn[64], 0)) { ci = NT_MREF(get_le64(e)); break; }
                continue;
            }
            if (c < 0) { if (fl & 1) child = get_le64(e + get_le16(e + 8) - 8); break; }
        }
        if (ci != ~0ull) {
            if (hidden(ci)) return -ENOENT;
            *mref = ci;
            return 0;
        }
        if (child == ~0ull) return -ENOENT;
        uint8_t *b = iblock(fs, dn, child, &rc);
        if (!b) return rc;
        e = ih_entries(b + 24, fs->idx - 24, &end);
        if (!e) return nt_eio(fs, dn->ino, AT_IALLOC, "an index block's header out of range");
    }
    return e ? nt_eio(fs, dn->ino, AT_IROOT, "the index is deeper than 32 levels")
             : nt_eio(fs, dn->ino, AT_IROOT, "the index root's header out of range");
}

/* readdir's position: (node << 16) | entry; node 0 is the index root, node k the index block k-1 */
static int dir_step(struct nt_fs *fs, uint64_t dir, uint64_t *cookie, uint8_t *fnout, uint64_t *mref)
{
    int rc;
    struct nt_node *dn = nt_node_get(fs, dir, &rc);
    if (!dn) return rc;
    if (dn->kind != NK_DIR) return -ENOTDIR;
    uint32_t idx = get_le32(dn->iroot + 8);
    uint64_t vcnb = idx >= fs->clus ? fs->clus : 512;
    uint64_t nblocks = dn->ialloc.nonres && idx == fs->idx ? dn->ialloc.size / idx : 0;
    for (;;) {
        uint64_t node = *cookie >> 16;
        uint32_t want = (uint32_t)(*cookie & 0xFFFF);
        uint8_t *e, *end;
        if (node == 0) e = ih_entries(dn->iroot + 16, dn->iroot_len - 16, &end);
        else {
            uint64_t blk = node - 1;
            if (blk >= nblocks) return 0;
            if (blk / 8 >= dn->ibmp_len || !(dn->ibmp[blk / 8] & (1u << (blk % 8)))) { *cookie = (node + 1) << 16; continue; }
            uint8_t *b = iblock(fs, dn, blk * idx / vcnb, &rc);
            if (!b) return rc;
            e = ih_entries(b + 24, fs->idx - 24, &end);
        }
        uint32_t i = 0;
        for (; e && ent_ok(e, end); e += get_le16(e + 8), i++) {
            if (get_le16(e + 12) & 2) break;
            if (i < want) continue;
            const uint8_t *fn = e + 16;
            uint64_t r = NT_MREF(get_le64(e));
            *cookie = (node << 16) | (i + 1);
            if (fn[65] == NS_DOS || hidden(r)) continue;
            memcpy(fnout, fn, 66 + 2 * (size_t)fn[64]);
            *mref = r;
            return 1;
        }
        *cookie = (node + 1) << 16;
    }
}

int nt_readdir(struct nt_fs *fs, uint64_t dir, uint64_t *cookie, char *name, size_t cap, uint64_t *ino, int *kind)
{
    uint8_t fn[66 + 2 * 256];
    int rc = dir_step(fs, dir, cookie, fn, ino);
    if (rc <= 0) return rc;
    uint32_t fa = get_le32(fn + 56), tag = get_le32(fn + 60);
    *kind = (fa & FA_REPARSE) && (tag == RT_SYMLINK || tag == RT_MOUNT || tag == RT_LXLINK) ? NK_LNK :
            (fa & FA_DIR_INDEX) ? NK_DIR : NK_REG;
    int k = name_out((const uint16_t *)(fn + 66), fn[64], name, cap);
    return k < 0 ? k : 1;
}

int nt_lookup(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, uint64_t *ino)
{
    uint16_t key[NT_NAME_MAX + 1];
    int kl = nt_utf8_to16(name, nl, key, NT_NAME_MAX);
    int rc = kl > 0 ? find_entry(fs, dir, key, kl, ino) : kl == 0 ? -ENOENT : kl;
    if (rc != -ENOENT && rc != -ENAMETOOLONG) return rc;
    /* a cut name ("...~0123abcd"): the folder is read for the name that is shown so */
    if (nl < 200 || nl > VFS_NAME_MAX || name[nl - 9] != '~') return -ENOENT;
    char *b = kmalloc(VFS_NAME_MAX + 1);
    if (!b) return -ENOMEM;
    uint64_t c = 0, r;
    int kind;
    rc = -ENOENT;
    while (nt_readdir(fs, dir, &c, b, VFS_NAME_MAX + 1, &r, &kind) > 0)
        if (strlen(b) == nl && !memcmp(b, name, nl)) { *ino = r; rc = 0; break; }
    kmfree(b);
    return rc;
}

/* the root folder holds this name (case ignored): the hard block for writing (ntfs_mod.c) */
int nt_top_has(struct nt_fs *fs, const char *name)
{
    uint64_t r;
    return nt_lookup(fs, NT_ROOT, name, strlen(name), &r) == 0;
}

/* ------------------------------------------------------------- reading a file */
long nt_read(struct nt_fs *fs, uint64_t ino, void *buf, size_t n, uint64_t off)
{
    int rc;
    struct nt_node *nd = nt_node_get(fs, ino, &rc);
    if (!nd) return rc;
    if (nd->kind == NK_DIR) return -EISDIR;
    if (nd->special) return nd->special;
    if (!nd->data.type || off >= nd->data.size) return 0;
    if (n > nd->data.size - off) n = (size_t)(nd->data.size - off);
    rc = nt_attr_read(fs, &nd->data, off, buf, n);
    return rc ? rc : (long)n;
}

/* ------------------------------------------------------------- the volume */
int nt_probe_boot(const uint8_t *b, uint64_t dev_bytes)
{
    if (memcmp(b + 3, "NTFS    ", 8) || get_le16(b + 510) != 0xAA55) return -EINVAL;
    uint32_t bps = get_le16(b + 11), v = b[13];
    if (bps < 256 || bps > 4096 || (bps & (bps - 1))) return -EINVAL;
    uint32_t spc = v <= 0x80 ? v : (v >= 0xEC ? 1u << (256 - v) : 0);
    if (!spc || (spc & (spc - 1))) return -EINVAL;
    uint64_t clus = (uint64_t)bps * spc;
    if (clus > (2u << 20)) return -EINVAL;
    uint64_t secs = get_le64(b + 40);
    if (!secs || secs * bps > dev_bytes + bps) return -EINVAL;
    uint64_t nclus = secs / spc;
    if (get_le64(b + 48) >= nclus || get_le64(b + 56) >= nclus) return -EINVAL;
    int8_t cr = (int8_t)b[64], ci = (int8_t)b[68];
    uint64_t rec = cr > 0 ? (uint64_t)cr * clus : cr < 0 && cr > -32 ? 1ull << -cr : 0;
    uint64_t idx = ci > 0 ? (uint64_t)ci * clus : ci < 0 && ci > -32 ? 1ull << -ci : 0;
    if (rec < 512 || rec > 65536 || (rec & (rec - 1)) || idx < 512 || idx > 65536 || (idx & (idx - 1))) return -EINVAL;
    return 0;
}

static int load_upcase(struct nt_fs *fs)
{
    struct nt_attr a;
    int rc = nt_attr_get(fs, NT_UPCASE, AT_DATA, 0, 0, &a);
    uint32_t n = !rc && a.size >= 256 && a.size <= 131072 ? (uint32_t)a.size / 2 : 0;
    fs->upcase = kmalloc(131072);
    if (!fs->upcase) { nt_attr_free(&a); return -ENOMEM; }
    for (uint32_t i = 0; i < 65536; i++) fs->upcase[i] = (uint16_t)(i >= 'a' && i <= 'z' ? i - 32 : i);
    if (n && nt_attr_read(fs, &a, 0, fs->upcase, n * 2)) n = 0;
    for (uint32_t i = 0; i < n; i++) fs->upcase[i] = get_le16(fs->upcase + i);   /* the table is little endian */
    fs->nupcase = 65536;
    nt_attr_free(&a);
    if (!n) klog(KLOG_WARN, "ntfs: no $UpCase table: names are compared by plain ASCII case");
    return 0;
}

static void load_volume(struct nt_fs *fs)
{
    struct nt_attr a;
    if (!nt_attr_get(fs, NT_VOLUME, AT_VNAME, 0, 0, &a)) {
        if (!a.nonres && a.vlen <= 256) nt_16_to_utf8((const uint16_t *)a.val, (int)a.vlen / 2, fs->label, sizeof fs->label);
        nt_attr_free(&a);
    }
    if (!nt_attr_get(fs, NT_VOLUME, AT_VINFO, 0, 0, &a)) {
        if (!a.nonres && a.vlen >= 12) {
            fs->ver_major = a.val[8];
            fs->ver_minor = a.val[9];
            fs->vflags = get_le16(a.val + 10);
        }
        nt_attr_free(&a);
    }
}

int nt_open(struct nt_fs *fs, void *dev, uint64_t dev_bytes)
{
    uint8_t *b = kmalloc(65536);
    if (!b) return -ENOMEM;
    fs->dev = dev;
    fs->free_clusters = -1;
    fs->bm_at = ~0ull;
    fs->alloc_hint = 0;
    int rc = blk_pread(dev, 0, b, 512);
    if (!rc) rc = nt_probe_boot(b, dev_bytes);
    if (rc) { kmfree(b); return rc; }
    uint32_t bps = get_le16(b + 11), v = b[13], spc = v <= 0x80 ? v : 1u << (256 - v);
    fs->sec = bps;
    fs->clus = bps * spc;
    for (fs->cshift = 0; (1u << fs->cshift) < fs->clus; fs->cshift++) {}
    fs->nclus = get_le64(b + 40) / spc;
    fs->vbytes = fs->nclus << fs->cshift;
    fs->mft_lcn = get_le64(b + 48);
    fs->mirr_lcn = get_le64(b + 56);
    int8_t cr = (int8_t)b[64], ci = (int8_t)b[68];
    fs->rec = cr > 0 ? (uint32_t)cr * fs->clus : 1u << -cr;
    fs->idx = ci > 0 ? (uint32_t)ci * fs->clus : 1u << -ci;
    fs->idx_vcn = fs->idx >= fs->clus ? fs->clus : 512;
    fs->serial = get_le64(b + 72);
    fs->ver_major = 3;
    for (int i = 0; i < NT_RCACHE; i++) fs->rc_no[i] = ~0ull;
    fs->rc_buf = kmalloc((size_t)NT_RCACHE * fs->rec);
    fs->ic_buf = kmalloc((size_t)NT_ICACHE * fs->idx);
    fs->tmp = kmalloc(2 * (size_t)fs->rec);
    fs->tmp2 = fs->tmp ? fs->tmp + fs->rec : 0;
    if (fs->clus <= 4096) {
        fs->cu_buf = kmalloc((size_t)fs->clus << 4);
        fs->cu_in = kmalloc((size_t)fs->clus << 4);
    }
    if (!fs->rc_buf || !fs->ic_buf || !fs->tmp) { kmfree(b); return -ENOMEM; }
    /* $MFT itself: record 0 lies at mft_lcn; its $DATA's first piece maps the records that hold the rest */
    uint8_t *r0 = b;
    rc = blk_pread(dev, fs->mft_lcn << fs->cshift, r0, fs->rec);
    nt_ctx = 0;
    if (!rc && rec_check(fs, r0)) rc = -EIO;
    struct nt_attr a;
    memset(&a, 0, sizeof a);
    if (!rc) {
        uint8_t *x = 0;
        int list = 0;
        rc = -EIO;
        while ((x = nt_rec_attr(r0, fs->rec, x))) {
            if (get_le32(x) == AT_LIST) list = 1;
            if (get_le32(x) == AT_DATA && !x[9] && x[8] && get_le64(x + 16) == 0) rc = attr_take(fs, x, &a, 1);
        }
        if (!rc) {
            fs->mft = a.runs;
            fs->mft_bytes = a.size;
            memset(&a.runs, 0, sizeof a.runs);
            nt_attr_free(&a);
            if (list) {
                rc = nt_attr_get(fs, NT_MFT, AT_DATA, 0, 0, &a);
                if (!rc) { kmfree(fs->mft.r); fs->mft = a.runs; fs->mft_bytes = a.size; memset(&a.runs, 0, sizeof a.runs); nt_attr_free(&a); }
            }
        }
    }
    kmfree(b);
    if (!rc && fs->mft_bytes < 16ull * fs->rec) rc = nt_eio(fs, 0, AT_DATA, "$MFT smaller than 16 records");
    if (!rc) rc = load_upcase(fs);
    if (!rc) {
        load_volume(fs);
        if (fs->ver_major < 3) klog(KLOG_WARN, "ntfs: NTFS version %u.%u: read only", fs->ver_major, fs->ver_minor);
        if (!nt_attr_get(fs, NT_MFTMIRR, AT_DATA, 0, 0, &a)) { fs->mirr_recs = (uint32_t)(a.size / fs->rec); nt_attr_free(&a); }
        int e;
        struct nt_node *root = nt_node_get(fs, NT_ROOT, &e);
        if (!root || root->kind != NK_DIR) rc = root ? nt_eio(fs, NT_ROOT, 0, "the root is not a folder") : e;
    }
    return rc;
}

void nt_close(struct nt_fs *fs)
{
    for (int i = 0; i < NT_NCACHE; i++) node_free(&fs->nodes[i]);
    kmfree(fs->mft.r);
    kmfree(fs->upcase);
    kmfree(fs->rc_buf);
    kmfree(fs->ic_buf);
    kmfree(fs->tmp);
    kmfree(fs->cu_buf);
    kmfree(fs->cu_in);
    kmfree(fs->bm_buf);
    kmfree(fs->mirr.r);
    kmfree(fs->bmruns.r);
    nt_attr_free(&fs->mftbm);
    fs->mirr.r = 0; fs->bmruns.r = 0;
    memset(fs->nodes, 0, sizeof fs->nodes);
    fs->mft.r = 0; fs->upcase = 0; fs->rc_buf = 0; fs->ic_buf = 0; fs->tmp = 0; fs->cu_buf = 0; fs->cu_in = 0; fs->bm_buf = 0;
}

/* clusters not in use, from $Bitmap (read once, then kept up to date by ntfs_write.c) */
int nt_count_free(struct nt_fs *fs, uint64_t *out)
{
    if (fs->free_clusters >= 0) { *out = (uint64_t)fs->free_clusters; return 0; }
    struct nt_attr a;
    int rc = nt_attr_get(fs, NT_BITMAP, AT_DATA, 0, 0, &a);
    if (rc) return rc;
    uint8_t *b = kmalloc(65536);
    uint64_t used = 0, bytes = (fs->nclus + 7) / 8;
    if (!b) rc = -ENOMEM;
    for (uint64_t o = 0; !rc && o < bytes; o += 65536) {
        size_t k = bytes - o < 65536 ? (size_t)(bytes - o) : 65536;
        if (o + k > a.size) { rc = nt_eio(fs, NT_BITMAP, AT_DATA, "$Bitmap shorter than the volume"); break; }
        rc = nt_attr_read(fs, &a, o, b, k);
        for (size_t i = 0; !rc && i < k; i++) {
            uint32_t x = b[i];
            if (o + i == bytes - 1 && (fs->nclus & 7)) x &= (1u << (fs->nclus & 7)) - 1;
            x = x - ((x >> 1) & 0x55); x = (x & 0x33) + ((x >> 2) & 0x33); used += (x + (x >> 4)) & 0x0F;
        }
        task_yield();
    }
    kmfree(b);
    nt_attr_free(&a);
    if (rc) return rc;
    fs->free_clusters = (int64_t)(fs->nclus - used);
    *out = (uint64_t)fs->free_clusters;
    return 0;
}

/* why writing would be wrong: the dirty mark, Windows hibernated (or "fast startup"), a log not empty */
int nt_check_state(struct nt_fs *fs)
{
    fs->dirty = (fs->vflags & VF_DIRTY) != 0;
    fs->hibernated = 0;
    fs->log_unclean = 0;
    uint64_t h;
    int rc;
    if (!nt_lookup(fs, NT_ROOT, "hiberfil.sys", 12, &h)) {
        struct nt_node *n = nt_node_get(fs, h, &rc);
        uint8_t m[4];
        if (n && n->kind == NK_REG && !n->special && n->data.size >= 4096 && !nt_attr_read(fs, &n->data, 0, m, 4) &&
            (!memcmp(m, "hibr", 4) || !memcmp(m, "HIBR", 4)))
            fs->hibernated = 1;
    }
    struct nt_attr a;
    if (nt_attr_get(fs, NT_LOGFILE, AT_DATA, 0, 0, &a)) { fs->log_unclean = 1; return 0; }
    uint8_t *p = kmalloc(2 * 65536);
    uint64_t best = 0;
    int seen = 0, clean = 1;
    for (uint32_t at = 0, i = 0; p && i < 2; i++) {
        uint32_t ps = 4096;
        if (at + 512 > a.size || nt_attr_read(fs, &a, at, p, 512)) break;
        uint32_t k;
        for (k = 0; k < 512 && p[k] == 0xFF; k++) {}
        if (k == 512) { at += 4096; continue; }                   /* emptied (as ntfs-3g and this driver leave it) */
        if (memcmp(p, "RSTR", 4)) { clean = 0; seen++; break; }   /* "CHKD" and the like: not ours to judge */
        ps = get_le32(p + 16);
        if (ps < 512 || ps > 65536 || (ps & (ps - 1)) || at + ps > a.size || nt_attr_read(fs, &a, at, p, ps) || nt_fixup(p, ps, 0)) {
            clean = 0; seen++; break;
        }
        uint32_t ro = get_le16(p + 24);
        if (ro + 16 > ps) { clean = 0; seen++; break; }
        const uint8_t *ra = p + ro;
        uint64_t lsn = get_le64(ra);
        int c = get_le16(ra + 12) == 0xFFFF || (get_le16(ra + 14) & 0x0002);
        if (!seen || lsn >= best) { best = lsn; clean = c; }
        seen++;
        at += ps;
    }
    kmfree(p);
    nt_attr_free(&a);
    fs->log_unclean = !clean;
    return 0;
}

/* ------------------------------------------------------------- for the VFS */
/* the target's bytes (no 0 after them), cut to cap as readlink() does */
int nt_readlink(struct nt_fs *fs, uint64_t ino, char *buf, size_t cap)
{
    char *t = kmalloc(4 * 1024 + 16);
    if (!t) return -ENOMEM;
    int rc = link_text(fs, ino, t, 4 * 1024 + 16);
    if (rc > 0) { if ((size_t)rc > cap) rc = (int)cap; memcpy(buf, t, (size_t)rc); }
    kmfree(t);
    return rc;
}

int nt_getattr(struct nt_fs *fs, uint64_t ino, struct vfs_stat *st)
{
    int rc;
    struct nt_node *n = nt_node_get(fs, ino, &rc);
    if (!n) return rc;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->blksize = fs->clus;
    st->nlink = n->kind == NK_DIR || !n->nlink ? 1 : n->nlink;
    st->mtime = nt_unix_time(n->t_mod);
    st->ctime = nt_unix_time(n->t_chg);
    st->atime = nt_unix_time(n->t_acc);
    const struct nt_attr *d = &n->data;
    st->blocks = !d->nonres ? 0 : ((d->flags & (AF_COMPRESSED | AF_SPARSE)) ? d->comp : d->alloc) / 512;
    if (n->kind == NK_DIR) { st->mode = S_IFDIR | 0755; return 0; }
    if (n->kind == NK_LNK) {
        char *t = kmalloc(4 * 1024 + 16);
        if (!t) return -ENOMEM;
        rc = link_text(fs, ino, t, 4 * 1024 + 16);
        kmfree(t);
        st->mode = S_IFLNK | 0777;
        st->size = rc > 0 ? (uint64_t)rc : 0;
        return 0;
    }
    st->mode = S_IFREG | ((n->fattr & FA_READONLY) ? 0444 : 0644);
    st->size = d->type ? d->size : 0;
    return 0;
}
