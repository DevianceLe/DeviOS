/* ntfs_write.c -- NTFS: writing (ntfs_mod.c includes it after ntfs.c.
 *
 * Own code for DeviOS (see ntfs_int.h).  ntfs_mod.c calls in here only for a volume mounted for changes: the owner
 * allowed it in Settings, it is clean (no dirty mark, Windows not hibernated, an empty $LogFile), it is not one of
 * the hard blocks, and the write gate opened its partition.  What it does:
 *  - files: create, write, grow, shrink; small ones stay in their record, then clusters from $Bitmap (one piece when
 *    there is room for it);
 *  - folders: create, remove when empty; names into and out of the folder's B+ tree ($I30): blocks split when full,
 *    a block that empties leaves the tree, so it stays sorted and every leaf at the same depth; a folder spread over
 *    several records (Linux's ntfs3 spreads big ones) is changed in place: its allocation may be in pieces, new
 *    blocks go into the last piece, a bitmap that outgrows its record moves to clusters;
 *  - rename and move (also over an existing file), hard links' names, delete (the last name frees the record and
 *    all its clusters, also of a file spread over several records);
 *  - $MFT grows when no record is free; $MFTMirr gets every change of the records it copies;
 *  - times and the archive flag in $STANDARD_INFORMATION; the copies of sizes and times in the folders' index
 *    entries follow at the next sync (as Windows and ntfs-3g keep them: the record's own $FILE_NAME is left alone).
 * Refused with -EOPNOTSUPP, the file stays as it is: writing compressed, encrypted or sparse files, files with a
 * reparse point, files spread over several records (an attribute list); deleting a file with a reparse point or an
 * object id (their indexes in $Extend are not changed here); a change in a folder that would need its attribute
 * list changed (a new piece of its index in another record, or a root or bitmap in pieces).
 * No links, devices or pipes are made.  A new name goes into the POSIX name space (as ntfs-3g does) and must suit
 * Windows (no \ / : * ? " < > |, no control characters, no space or dot at the end, no CON, NUL, COM1 ...).
 * A new file gets its folder's security: the same security id, or a copy of its security descriptor.
 * The volume: mounting for changes empties the (clean) $LogFile with 0xFF, as ntfs-3g does (Windows starts a new
 * one), and sets the dirty mark; a clean unmount takes the mark off; after a failed write it stays, so Windows checks
 * the volume.  There is no format, mkfs, resize or repartition: files and folders only.
 * The log gets counts and errors, never a name. */

#include "clock.h"

#define NT_IXDEPTH 16
#define NT_IXSET   24               /* records an index may be spread over (Linux's ntfs3 spreads a big folder's) */

static int64_t nt_now(void) { return nt_from_unix(clock_time()); }
static uint32_t al8(uint32_t x) { return (x + 7) & ~7u; }

/* ------------------------------------------------------------- the disk */
/* bytes at a byte offset of the volume; parts of sectors are read, changed and written back */
static int dev_write(struct nt_fs *fs, uint64_t off, const void *buf, size_t n)
{
    const uint8_t *b = buf;
    uint8_t *sb = 0;
    int rc = 0;
    while (n && !rc) {
        uint64_t lba = off / 512;
        uint32_t skip = (uint32_t)(off % 512);
        if (!skip && n >= 512) {
            size_t k = n / 512;
            if (k > 2048) k = 2048;
            rc = blk_write(fs->dev, lba, (uint32_t)k, b);
            b += k * 512; off += k * 512; n -= k * 512;
            continue;
        }
        if (!sb && !(sb = kmalloc(512))) { rc = -ENOMEM; break; }
        size_t k = 512 - skip < n ? 512 - skip : n;
        rc = blk_read(fs->dev, lba, 1, sb);
        if (!rc) { memcpy(sb + skip, b, k); rc = blk_write(fs->dev, lba, 1, sb); }
        b += k; off += k; n -= k;
    }
    kmfree(sb);
    if (rc) fs->errors++;
    return rc;
}

/* bytes [off, off+n) of what rl maps (buf 0: the byte fill); a hole there is an error */
static int runs_write(struct nt_fs *fs, const struct nt_runs *rl, uint64_t off, const void *buf, size_t n, int fill)
{
    const uint8_t *b = buf;
    uint8_t *fb = 0;
    if (!b) {
        if (!(fb = kmalloc(NT_BMW))) return -ENOMEM;
        memset(fb, fill, NT_BMW);
    }
    size_t done = 0;
    int rc = 0;
    while (!rc && done < n) {
        uint64_t pos = off + done, vcn = pos >> fs->cshift;
        uint32_t in = (uint32_t)(pos & (fs->clus - 1));
        const struct nt_run *r = run_find(rl, vcn);
        if (!r || r->lcn < 0) { rc = -EIO; break; }
        uint64_t avail = ((r->vcn + r->len - vcn) << fs->cshift) - in;
        size_t k = avail < n - done ? (size_t)avail : n - done;
        if (fb && k > NT_BMW) k = NT_BMW;
        if (k > (4u << 20)) k = 4u << 20;
        rc = dev_write(fs, (((uint64_t)r->lcn + vcn - r->vcn) << fs->cshift) + in, fb ? fb : b + done, k);
        done += k;
        if ((done & ((1u << 22) - 1)) < k) task_yield();
    }
    kmfree(fb);
    return rc;
}

/* ------------------------------------------------------------- records */
/* record no (as nt_rec_get gives it, without its update sequence) to the disk, and to $MFTMirr when it copies it */
static int rec_put(struct nt_fs *fs, uint64_t no, uint8_t *rec)
{
    uint8_t *b = kmalloc(fs->rec);
    if (!b) return -ENOMEM;
    /* the 3.1 header (update sequence at 48) holds the record's own number at 44: a stale one (Linux's ntfs3 can
     * leave it) is put right before the record goes back.  The older header (update sequence at 42, as ntfs3
     * writes it) has no such field: bytes 44-47 are the update sequence array and are left to nt_fixup. */
    if (get_le16(rec + 4) >= 48 && get_le32(rec + 44) != (uint32_t)no) put_le32(rec + 44, (uint32_t)no);
    memcpy(b, rec, fs->rec);
    int rc = nt_fixup(b, fs->rec, 1);
    if (!rc) {
        uint32_t uo = get_le16(rec + 4);
        put_le16(rec + uo, get_le16(b + uo));             /* the next write counts on from here */
        rc = runs_write(fs, &fs->mft, no * fs->rec, b, fs->rec, 0);
        if (!rc && no < fs->mirr_recs) rc = runs_write(fs, &fs->mirr, no * fs->rec, b, fs->rec, 0);
    }
    kmfree(b);
    uint32_t slot = (uint32_t)(no % NT_RCACHE);
    if (!rc) { fs->rc_no[slot] = no; memcpy(fs->rc_buf + (size_t)slot * fs->rec, rec, fs->rec); }
    else { if (fs->rc_no[slot] == no) fs->rc_no[slot] = ~0ull; fs->errors++; }
    nt_node_drop(fs, no);
    return rc;
}

/* the end marker of a record (0: damaged) */
static uint8_t *rec_end(struct nt_fs *fs, uint8_t *r)
{
    uint8_t *a = 0, *last = 0;
    while ((a = nt_rec_attr(r, fs->rec, a))) last = a;
    uint32_t at = last ? (uint32_t)(last - r) + get_le32(last + 4) : get_le16(r + 20);
    return at + 8 <= fs->rec && get_le32(r + at) == AT_END ? r + at : 0;
}

static uint8_t *rec_find(struct nt_fs *fs, uint8_t *r, uint32_t type, const uint16_t *name, uint32_t nlen)
{
    uint8_t *a = 0;
    while ((a = nt_rec_attr(r, fs->rec, a))) if (get_le32(a) == type && attr_named(a, name, nlen)) return a;
    return 0;
}

/* attribute a of record r gets nl bytes (a multiple of 8); what follows moves.  -ENOSPC: the record is full */
static int attr_resize(struct nt_fs *fs, uint8_t *r, uint8_t *a, uint32_t nl)
{
    uint8_t *e = rec_end(fs, r);
    if (!e) return -EIO;
    uint32_t used = (uint32_t)(e - r) + 8, len = get_le32(a + 4), at = (uint32_t)(a - r);
    if (nl > len && used + (nl - len) > fs->rec) return -ENOSPC;
    memmove(a + nl, a + len, used - at - len);
    if (nl > len) memset(a + len, 0, nl - len);
    else memset(r + used - (len - nl), 0, len - nl);
    put_le32(a + 4, nl);
    put_le32(r + 24, used + nl - len);
    return 0;
}

/* a resident attribute's value gets vl bytes (new ones are zeros) */
static int res_resize(struct nt_fs *fs, uint8_t *r, uint8_t *a, uint32_t vl)
{
    uint32_t vo = get_le16(a + 20), old = get_le32(a + 16);
    int rc = attr_resize(fs, r, a, al8(vo + vl));
    if (rc) return rc;
    if (vl > old) memset(a + vo + old, 0, vl - old);
    put_le32(a + 16, vl);
    return 0;
}

/* attribute h (len bytes) into record r at its place by type, with the record's next instance number; 0: no room */
static uint8_t *rec_insert(struct nt_fs *fs, uint8_t *r, const uint8_t *h, uint32_t len)
{
    uint8_t *e = rec_end(fs, r), *a = 0, *pos = 0;
    if (!e) return 0;
    uint32_t used = (uint32_t)(e - r) + 8, type = get_le32(h);
    if (used + len > fs->rec) return 0;
    while ((a = nt_rec_attr(r, fs->rec, a))) if (get_le32(a) > type) { pos = a; break; }
    if (!pos) pos = e;
    uint32_t at = (uint32_t)(pos - r);
    memmove(pos + len, pos, used - at);
    memcpy(pos, h, len);
    uint16_t inst = get_le16(r + 40);
    put_le16(pos + 14, inst);
    put_le16(r + 40, (uint16_t)(inst + 1));
    put_le32(r + 24, used + len);
    return pos;
}

static void rec_remove(struct nt_fs *fs, uint8_t *r, uint8_t *a)
{
    uint8_t *e = rec_end(fs, r);
    if (!e) return;
    uint32_t used = (uint32_t)(e - r) + 8, len = get_le32(a + 4), at = (uint32_t)(a - r);
    memmove(a, a + len, used - at - len);
    memset(r + used - len, 0, len);
    put_le32(r + 24, used - len);
}

/* an empty record for file no */
static void rec_format(struct nt_fs *fs, uint8_t *r, uint64_t no, uint16_t seq, uint16_t flags)
{
    uint32_t cnt = fs->rec / 512 + 1, ao = al8(48 + 2 * cnt);
    memset(r, 0, fs->rec);
    memcpy(r, "FILE", 4);
    put_le16(r + 4, 48);
    put_le16(r + 6, (uint16_t)cnt);
    put_le16(r + 16, seq);
    put_le16(r + 20, (uint16_t)ao);
    put_le16(r + 22, flags);
    put_le32(r + 24, ao + 8);
    put_le32(r + 28, fs->rec);
    put_le32(r + 44, (uint32_t)no);
    put_le32(r + ao, AT_END);
}

/* a resident attribute (header, name, value) in out; its length */
static uint32_t res_make(uint8_t *out, uint32_t type, const uint16_t *name, uint32_t nlen, const void *val, uint32_t vl, int indexed)
{
    uint32_t vo = al8(24 + 2 * nlen), len = al8(vo + vl);
    memset(out, 0, len);
    put_le32(out, type);
    put_le32(out + 4, len);
    out[9] = (uint8_t)nlen;
    put_le16(out + 10, 24);
    put_le32(out + 16, vl);
    put_le16(out + 20, (uint16_t)vo);
    out[22] = (uint8_t)indexed;
    for (uint32_t i = 0; i < nlen; i++) put_le16(out + 24 + 2 * i, name[i]);
    if (vl) memcpy(out + vo, val, vl);
    return len;
}

/* ------------------------------------------------------------- runlists */
static int sbytes(int64_t v)
{
    int n = 1;
    while (n < 8 && (v < -(1ll << (8 * n - 1)) || v >= (1ll << (8 * n - 1)))) n++;
    return n;
}

/* the runs as mapping pairs with the 0 after them (out 0: only counted); bytes, or -ENOSPC past cap */
static int mp_encode(const struct nt_runs *rl, uint8_t *out, uint32_t cap)
{
    uint32_t k = 0;
    int64_t prev = 0;
    for (uint32_t i = 0; i < rl->n; i++) {
        const struct nt_run *r = &rl->r[i];
        int ln = sbytes((int64_t)r->len), on = r->lcn < 0 ? 0 : sbytes(r->lcn - prev);
        if (out) {
            if (k + 1 + (uint32_t)ln + (uint32_t)on > cap) return -ENOSPC;
            out[k] = (uint8_t)(on << 4 | ln);
            for (int j = 0; j < ln; j++) out[k + 1 + j] = (uint8_t)(r->len >> (8 * j));
            for (int j = 0; j < on; j++) out[k + 1 + ln + j] = (uint8_t)((uint64_t)(r->lcn - prev) >> (8 * j));
        }
        k += 1 + (uint32_t)ln + (uint32_t)on;
        if (r->lcn >= 0) prev = r->lcn;
    }
    if (out) {
        if (k + 1 > cap) return -ENOSPC;
        out[k] = 0;
    }
    return (int)k + 1;
}

/* the runs of a non-resident attribute's piece in its record */
static int attr_runs(struct nt_fs *fs, const uint8_t *a, struct nt_runs *rl)
{
    memset(rl, 0, sizeof *rl);
    uint32_t len = get_le32(a + 4), mpo = get_le16(a + 32);
    if (!a[8] || mpo >= len) return -EIO;
    int rc = runs_decode(fs, a + mpo, a + len, get_le64(a + 16), rl);
    if (rc) { kmfree(rl->r); memset(rl, 0, sizeof *rl); }
    return rc;
}

static uint64_t runs_end(const struct nt_runs *rl) { return rl->n ? rl->r[rl->n - 1].vcn + rl->r[rl->n - 1].len : 0; }

/* where the next clusters after these should go */
static uint64_t runs_hint(struct nt_fs *fs, const struct nt_runs *rl)
{
    for (uint32_t i = rl->n; i-- > 0;) if (rl->r[i].lcn >= 0) return (uint64_t)rl->r[i].lcn + rl->r[i].len;
    return fs->alloc_hint;
}

/* non-resident attribute a (the only piece of it) gets runs rl and these sizes */
static int nonres_set(struct nt_fs *fs, uint8_t *r, uint8_t *a, const struct nt_runs *rl, uint64_t alloc, uint64_t size, uint64_t init)
{
    int mp = mp_encode(rl, 0, 0);
    uint32_t mpo = get_le16(a + 32);
    int rc = attr_resize(fs, r, a, al8(mpo + (uint32_t)mp));
    if (rc) return rc;
    rc = mp_encode(rl, a + mpo, get_le32(a + 4) - mpo);
    if (rc < 0) return rc;
    uint64_t nclu = alloc >> fs->cshift;
    put_le64(a + 16, 0);
    put_le64(a + 24, nclu ? nclu - 1 : ~0ull);
    put_le64(a + 40, alloc);
    put_le64(a + 48, size);
    put_le64(a + 56, init);
    return 0;
}

/* a new non-resident attribute in out (cap bytes); its length, 0 when it does not fit */
static uint32_t nonres_make(struct nt_fs *fs, uint8_t *out, uint32_t cap, uint32_t type, const uint16_t *name, uint32_t nlen,
                            const struct nt_runs *rl, uint64_t alloc, uint64_t size, uint64_t init)
{
    uint32_t mpo = al8(64 + 2 * nlen);
    int mp = mp_encode(rl, 0, 0);
    uint32_t len = al8(mpo + (uint32_t)mp);
    if (len > cap) return 0;
    memset(out, 0, len);
    put_le32(out, type);
    put_le32(out + 4, len);
    out[8] = 1;
    out[9] = (uint8_t)nlen;
    put_le16(out + 10, 64);
    for (uint32_t i = 0; i < nlen; i++) put_le16(out + 64 + 2 * i, name[i]);
    put_le16(out + 32, (uint16_t)mpo);
    mp_encode(rl, out + mpo, len - mpo);
    uint64_t nclu = alloc >> fs->cshift;
    put_le64(out + 24, nclu ? nclu - 1 : ~0ull);
    put_le64(out + 40, alloc);
    put_le64(out + 48, size);
    put_le64(out + 56, init);
    return len;
}

/* ------------------------------------------------------------- $Bitmap: the clusters in use */
static int bm_flush(struct nt_fs *fs)
{
    if (!fs->bm_dirty) return 0;
    uint64_t k = fs->bm_bytes - fs->bm_at < NT_BMW ? fs->bm_bytes - fs->bm_at : NT_BMW;
    int rc = runs_write(fs, &fs->bmruns, fs->bm_at, fs->bm_buf, (size_t)k, 0);
    if (!rc) fs->bm_dirty = 0;
    return rc;
}

/* the window that holds cluster lcn's bit */
static int bm_win(struct nt_fs *fs, uint64_t lcn)
{
    uint64_t at = (lcn / 8) & ~(uint64_t)(NT_BMW - 1);
    if (fs->bm_at == at) return 0;
    int rc = bm_flush(fs);
    if (rc) return rc;
    uint64_t k = fs->bm_bytes - at < NT_BMW ? fs->bm_bytes - at : NT_BMW;
    fs->bm_at = ~0ull;
    rc = nt_runs_read(fs, &fs->bmruns, at, fs->bm_buf, (size_t)k);
    if (rc) return rc;
    if (k < NT_BMW) memset(fs->bm_buf + k, 0xFF, NT_BMW - k);
    fs->bm_at = at;
    return 0;
}

static int popc8(uint32_t x) { x = x - ((x >> 1) & 0x55); x = (x & 0x33) + ((x >> 2) & 0x33); return (int)((x + (x >> 4)) & 0x0F); }

/* clusters [lcn, lcn+n) in use (used 1) or free (0) */
static int bm_mark(struct nt_fs *fs, uint64_t lcn, uint64_t n, int used)
{
    if (lcn > fs->nclus || n > fs->nclus - lcn) return -EIO;
    for (uint64_t i = 0; i < n;) {
        uint64_t c = lcn + i;
        int rc = bm_win(fs, c);
        if (rc) return rc;
        uint8_t *p = fs->bm_buf + (c / 8 - fs->bm_at);
        if (!(c & 7) && n - i >= 8) {
            uint8_t nw = used ? 0xFF : 0;
            int ch = popc8((uint32_t)(*p ^ nw));
            fs->free_clusters += used ? -ch : ch;
            *p = nw;
            i += 8;
        } else {
            uint8_t m = (uint8_t)(1u << (c & 7));
            if (used && !(*p & m)) { *p |= m; fs->free_clusters--; }
            else if (!used && (*p & m)) { *p &= (uint8_t)~m; fs->free_clusters++; }
            i++;
        }
        fs->bm_dirty = 1;
    }
    return 0;
}

/* the first free clusters at or after from (before end), at most want of them: *at, *len (0: none) */
static int bm_next_free(struct nt_fs *fs, uint64_t from, uint64_t end, uint64_t want, uint64_t *at, uint64_t *len)
{
    *len = 0;
    uint64_t c = from, seen = 0;
    while (c < end) {
        int rc = bm_win(fs, c);
        if (rc) return rc;
        uint8_t *p = fs->bm_buf + (c / 8 - fs->bm_at);
        if (!(c & 7) && *p == 0xFF) { c += 8; seen += 8; }
        else if (*p & (1u << (c & 7))) { c++; seen++; }
        else {
            uint64_t s = c;
            while (c < end && c - s < want) {
                if ((rc = bm_win(fs, c))) return rc;
                p = fs->bm_buf + (c / 8 - fs->bm_at);
                if (!(c & 7) && *p == 0 && c - s + 8 <= want) { c += 8; continue; }
                if (*p & (1u << (c & 7))) break;
                c++;
            }
            *at = s;
            *len = (c < end ? c : end) - s;
            return 0;
        }
        if (seen >= (1u << 22)) { seen = 0; task_yield(); }
    }
    return 0;
}

static int runs_cut(struct nt_fs *fs, struct nt_runs *rl, uint64_t keep);

/* want clusters, added to rl from vcn on: one piece when there is one (from hint on, then from the start), else the
 * first free ones in pieces */
static int clusters_alloc(struct nt_fs *fs, uint64_t want, uint64_t hint, struct nt_runs *rl, uint64_t vcn)
{
    if (!want) return 0;
    if (fs->free_clusters < 0 || (uint64_t)fs->free_clusters < want) return -ENOSPC;
    if (hint >= fs->nclus) hint = 0;
    uint64_t at = 0, len = 0;
    int rc;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t c = pass ? 0 : hint, end = pass ? hint : fs->nclus;
        while (c < end) {
            if ((rc = bm_next_free(fs, c, end, want, &at, &len))) return rc;
            if (!len) break;
            if (len >= want) {
                if ((rc = bm_mark(fs, at, want, 1))) return rc;
                if ((rc = runs_add(rl, vcn, want, (int64_t)at))) { bm_mark(fs, at, want, 0); return rc; }
                fs->alloc_hint = at + want;
                return 0;
            }
            c = at + len;
        }
    }
    uint64_t got = 0, c = hint;
    int wrapped = 0;
    rc = 0;
    while (!rc && got < want) {
        if ((rc = bm_next_free(fs, c, fs->nclus, want - got, &at, &len))) break;
        if (!len) {
            if (wrapped) { rc = -ENOSPC; break; }
            wrapped = 1;
            c = 0;
            continue;
        }
        if ((rc = bm_mark(fs, at, len, 1))) break;
        if ((rc = runs_add(rl, vcn + got, len, (int64_t)at))) { bm_mark(fs, at, len, 0); break; }
        got += len;
        c = at + len;
        fs->alloc_hint = c;
    }
    if (rc) runs_cut(fs, rl, vcn);                      /* back: what was taken here is free again (the first piece
                                                         * may have joined the last run) */
    return rc;
}

/* the clusters past keep of rl go back to $Bitmap; rl keeps [0, keep) */
static int runs_cut(struct nt_fs *fs, struct nt_runs *rl, uint64_t keep)
{
    int rc = 0;
    while (rl->n && !rc) {
        struct nt_run *x = &rl->r[rl->n - 1];
        if (x->vcn >= keep) {
            if (x->lcn >= 0) rc = bm_mark(fs, (uint64_t)x->lcn, x->len, 0);
            rl->n--;
            continue;
        }
        if (x->vcn + x->len > keep) {
            uint64_t cut = x->vcn + x->len - keep;
            if (x->lcn >= 0) rc = bm_mark(fs, (uint64_t)x->lcn + (keep - x->vcn), cut, 0);
            x->len -= cut;
        }
        break;
    }
    return rc;
}

/* a non-resident attribute's clusters (of its piece in this record) back to $Bitmap */
static int attr_free_clusters(struct nt_fs *fs, const uint8_t *a)
{
    struct nt_runs rl;
    int rc = attr_runs(fs, a, &rl);
    for (uint32_t i = 0; !rc && i < rl.n; i++) if (rl.r[i].lcn >= 0) rc = bm_mark(fs, (uint64_t)rl.r[i].lcn, rl.r[i].len, 0);
    kmfree(rl.r);
    return rc;
}

/* ------------------------------------------------------------- $MFT: records */
static int mftbm_set(struct nt_fs *fs, uint64_t no, int on)
{
    uint64_t byte = no / 8;
    uint8_t m = (uint8_t)(1u << (no & 7)), v = 0;
    if (byte >= fs->mftbm.size) return -EIO;
    if (fs->mftbm.nonres) {
        int rc = nt_attr_read(fs, &fs->mftbm, byte, &v, 1);
        if (rc) return rc;
        v = on ? (uint8_t)(v | m) : (uint8_t)(v & ~m);
        return runs_write(fs, &fs->mftbm.runs, byte, &v, 1, 0);
    }
    uint8_t *r = kmalloc(fs->rec), *a;
    if (!r) return -ENOMEM;
    int rc = nt_rec_get(fs, NT_MFT, r);
    if (!rc && (!(a = rec_find(fs, r, AT_BITMAP, 0, 0)) || a[8] || get_le32(a + 16) <= byte)) rc = -EIO;
    if (!rc) {
        uint8_t *p = a + get_le16(a + 20) + byte;
        *p = on ? (uint8_t)(*p | m) : (uint8_t)(*p & ~m);
        fs->mftbm.val[byte] = *p;
        rc = rec_put(fs, NT_MFT, r);
    }
    kmfree(r);
    return rc;
}

/* $MFT grows by at least 64 records (whole clusters); the new records are written empty, $MFT's bitmap grows along */
static int mft_extend(struct nt_fs *fs)
{
    uint8_t *r = kmalloc(fs->rec), *a, *bm;
    if (!r) return -ENOMEM;
    struct nt_runs rl, brl;
    memset(&rl, 0, sizeof rl);
    memset(&brl, 0, sizeof brl);
    int rc = nt_rec_get(fs, NT_MFT, r);
    if (!rc && rec_find(fs, r, AT_LIST, 0, 0)) rc = -ENOSPC;         /* $MFT spread over records: not grown here */
    if (!rc && (!(a = rec_find(fs, r, AT_DATA, 0, 0)) || !a[8] || get_le64(a + 16))) rc = -EIO;
    if (!rc) rc = attr_runs(fs, a, &rl);
    uint64_t alloc = 0, size = 0, nsize = 0, add = 0, alloc0 = 0, balloc0 = 0;
    int committed = 0;
    if (!rc) {
        alloc = alloc0 = get_le64(a + 40);
        size = get_le64(a + 48);
        nsize = size + 64ull * fs->rec;
        if (nsize > alloc) {
            add = ((nsize - alloc) + fs->clus - 1) >> fs->cshift;
            rc = clusters_alloc(fs, add, runs_hint(fs, &rl), &rl, alloc >> fs->cshift);
            if (!rc) alloc += add << fs->cshift;
        }
        nsize = alloc - (alloc % fs->rec);
        if (!rc && nsize <= size) rc = -ENOSPC;
    }
    /* the new records, empty and not in use */
    uint8_t *e = kmalloc(fs->rec);
    if (!e && !rc) rc = -ENOMEM;
    for (uint64_t no = size / fs->rec; !rc && no < nsize / fs->rec; no++) {
        rec_format(fs, e, no, 1, 0);
        nt_fixup(e, fs->rec, 1);
        rc = runs_write(fs, &rl, no * fs->rec, e, fs->rec, 0);
    }
    kmfree(e);
    /* its bitmap: a bit for every record, in 8-byte steps */
    uint64_t need = (((nsize / fs->rec) + 63) / 64) * 8;
    if (!rc && !(bm = rec_find(fs, r, AT_BITMAP, 0, 0))) rc = -EIO;
    if (!rc && !bm[8] && get_le32(bm + 16) < need) {
        rc = res_resize(fs, r, bm, (uint32_t)need);
        bm = rec_find(fs, r, AT_BITMAP, 0, 0);
    } else if (!rc && bm[8] && get_le64(bm + 48) < need) {
        uint64_t balloc = balloc0 = get_le64(bm + 40), binit = get_le64(bm + 56);
        rc = attr_runs(fs, bm, &brl);
        if (!rc && need > balloc) {
            uint64_t badd = ((need - balloc) + fs->clus - 1) >> fs->cshift;
            rc = clusters_alloc(fs, badd, runs_hint(fs, &brl), &brl, balloc >> fs->cshift);
            if (!rc) balloc += badd << fs->cshift;
        }
        if (!rc && need > binit) rc = runs_write(fs, &brl, binit, 0, (size_t)(need - binit), 0);
        if (!rc) rc = nonres_set(fs, r, bm, &brl, balloc, need, need);
    }
    if (!rc) {
        a = rec_find(fs, r, AT_DATA, 0, 0);
        rc = a ? nonres_set(fs, r, a, &rl, alloc, nsize, nsize) : -EIO;
    }
    if (!rc) {
        kmfree(fs->mft.r);
        fs->mft = rl;
        memset(&rl, 0, sizeof rl);
        committed = 1;
        fs->mft_bytes = nsize;
        rc = rec_put(fs, NT_MFT, r);
    }
    if (!rc) {
        nt_attr_free(&fs->mftbm);
        rc = nt_attr_get(fs, NT_MFT, AT_BITMAP, 0, 0, &fs->mftbm);
    }
    if (rc && !committed) {                            /* nothing written that counts: the clusters go back */
        runs_cut(fs, &rl, alloc0 >> fs->cshift);
        runs_cut(fs, &brl, balloc0 >> fs->cshift);
        klog(KLOG_WARN, "ntfs: the MFT could not grow: %s", kstrerror(rc));
    } else if (rc) { fs->errors++; klog(KLOG_ERR, "ntfs: the MFT could not grow: %s", kstrerror(rc)); }
    else klog(KLOG_INFO, "ntfs: the MFT grew to %llu records", (unsigned long long)(nsize / fs->rec));
    kmfree(rl.r);
    kmfree(brl.r);
    kmfree(r);
    return rc;
}

/* a free record (24 on), marked in use */
static int mft_alloc(struct nt_fs *fs, uint64_t *out)
{
    uint8_t *b = kmalloc(4096);
    if (!b) return -ENOMEM;
    int rc = 0;
    for (int round = 0; round < 2 && !rc; round++) {
        uint64_t nrec = fs->mft_bytes / fs->rec;
        if (nrec > fs->mftbm.size * 8) nrec = fs->mftbm.size * 8;
        uint64_t start = fs->mft_hint > NT_FIRST_FREE && fs->mft_hint < nrec ? fs->mft_hint : NT_FIRST_FREE;
        for (int pass = 0; pass < 2 && !rc; pass++) {
            uint64_t from = pass ? NT_FIRST_FREE : start, to = pass ? start : nrec;
            for (uint64_t no = from & ~7ull; no < to && !rc;) {
                uint64_t byte = no / 8;
                size_t k = fs->mftbm.size - byte < 4096 ? (size_t)(fs->mftbm.size - byte) : 4096;
                if ((rc = nt_attr_read(fs, &fs->mftbm, byte, b, k))) break;
                for (size_t i = 0; i < k && no < to; i++) {
                    if (b[i] == 0xFF) { no = (byte + i + 1) * 8; continue; }
                    for (int j = 0; j < 8; j++, no++) {
                        if (no < from || no >= to || (b[i] & (1u << j))) continue;
                        rc = mftbm_set(fs, no, 1);
                        if (!rc) { fs->mft_hint = no + 1; *out = no; }
                        kmfree(b);
                        return rc;
                    }
                }
            }
        }
        if (!rc && round == 0) rc = mft_extend(fs);
    }
    kmfree(b);
    return rc ? rc : -ENOSPC;
}

/* record no is not in use any more: its clusters were freed by the caller */
static int rec_release(struct nt_fs *fs, uint64_t no, uint8_t *r)
{
    put_le16(r + 22, (uint16_t)(get_le16(r + 22) & ~(RF_INUSE | RF_DIR)));
    uint16_t seq = (uint16_t)(get_le16(r + 16) + 1);
    put_le16(r + 16, seq ? seq : 1);
    int rc = rec_put(fs, no, r);
    int rc2 = mftbm_set(fs, no, 0);
    if (no < fs->mft_hint) fs->mft_hint = no;
    return rc ? rc : rc2;
}

/* every attribute of file ino: its base record's, and through an attribute list those in other records (the list's
 * own header too).  cb gets the record's number, the record and the header; a nonzero answer stops the walk */
typedef int (*nt_attr_cb)(struct nt_fs *fs, uint64_t rno, uint8_t *rec, uint8_t *a, void *ctx);
static int attrs_each(struct nt_fs *fs, uint64_t ino, uint8_t *base, nt_attr_cb cb, void *ctx)
{
    uint8_t *a = 0, *la = 0;
    while ((a = nt_rec_attr(base, fs->rec, a))) if (get_le32(a) == AT_LIST) { la = a; break; }
    if (!la) {
        a = 0;
        while ((a = nt_rec_attr(base, fs->rec, a))) { int rc = cb(fs, ino, base, a, ctx); if (rc) return rc; }
        return 0;
    }
    uint8_t *list = 0, *ext = kmalloc(fs->rec);
    uint32_t ll = 0;
    int rc = !ext ? -ENOMEM : list_value(fs, la, &list, &ll);
    uint64_t have = ~0ull;
    for (uint8_t *p = list; !rc && p + 26 <= list + ll;) {
        uint32_t el = get_le16(p + 4), t = get_le32(p);
        if (el < 26 || p + el > list + ll) { rc = -EIO; break; }
        uint64_t rno = NT_MREF(get_le64(p + 16));
        uint8_t *rb = base, *x = 0;
        if (rno != ino) {
            if (rno != have) {
                rc = nt_rec_get(fs, rno, ext);
                if (!rc && NT_MREF(get_le64(ext + 32)) != ino) rc = -EIO;
                have = rc ? ~0ull : rno;
            }
            rb = ext;
        }
        while (!rc && (x = nt_rec_attr(rb, fs->rec, x)))
            if (get_le32(x) == t && get_le16(x + 14) == get_le16(p + 24)) break;
        if (!rc && x && t != AT_LIST) rc = cb(fs, rno, rb, x, ctx);
        p += el;
    }
    if (!rc) rc = cb(fs, ino, base, la, ctx);
    kmfree(list);
    kmfree(ext);
    return rc;
}

struct ff_ctx { uint64_t recs[64]; int n, over; };

static int ff_cb(struct nt_fs *fs, uint64_t rno, uint8_t *rec, uint8_t *a, void *ctx)
{
    struct ff_ctx *c = ctx;
    (void)rec;
    if (a[8]) { int rc = attr_free_clusters(fs, a); if (rc) return rc; }
    int i;
    for (i = 0; i < c->n && c->recs[i] != rno; i++) {}
    if (i == c->n) { if (c->n < 64) c->recs[c->n++] = rno; else c->over = 1; }
    return 0;
}

/* the file in record ino (in base) leaves the volume: its clusters, its other records, then its record */
static int free_file(struct nt_fs *fs, uint64_t ino, uint8_t *base)
{
    struct ff_ctx c;
    memset(&c, 0, sizeof c);
    int rc = attrs_each(fs, ino, base, ff_cb, &c);
    if (!rc && c.over) rc = -EIO;
    uint8_t *ext = kmalloc(fs->rec);
    if (!ext && !rc) rc = -ENOMEM;
    for (int i = 0; !rc && i < c.n; i++) {
        if (c.recs[i] == ino) continue;
        rc = nt_rec_get(fs, c.recs[i], ext);
        if (!rc) rc = rec_release(fs, c.recs[i], ext);
    }
    kmfree(ext);
    if (!rc) rc = rec_release(fs, ino, base);
    if (rc) fs->errors++;
    return rc;
}

/* ------------------------------------------------------------- folders: the B+ tree */
struct ixc {
    struct nt_fs *fs;
    uint64_t dir;
    uint8_t *rec;                   /* the record that holds the index root: the folder's own, or an extension record */
    int rdirty;                     /* set[]'s records changed: written at the end */
    int list;                       /* the folder has an attribute list: attributes change in place, none is added */
    int iapc;                       /* the allocation's pieces (records) when more than one */
    int nset;
    struct { uint64_t no; uint8_t *buf, *orig; } set[NT_IXSET];   /* the folder's record, then the extension records
                                                                   * with its index; orig: as read (unchanged ones are
                                                                   * not written) */
    uint8_t *bmv;                   /* the index's $BITMAP value, a copy (0: none yet); written back at the end */
    uint32_t bml;
    int bmnr, bmdirty;              /* it is non-resident (its runs: bmruns, bmalloc bytes); changed */
    struct nt_runs bmruns;
    uint64_t bmalloc;
    struct nt_attr ia;              /* $INDEX_ALLOCATION $I30 (type 0: none yet) */
    int depth;
    struct { uint64_t vcn; uint32_t pos; uint8_t *blk; } p[NT_IXDEPTH];  /* level 0: the root; pos: an entry's offset */
};

static void ixc_close(struct ixc *c)
{
    for (int i = 0; i < NT_IXDEPTH; i++) kmfree(c->p[i].blk);
    nt_attr_free(&c->ia);
    kmfree(c->bmv);
    kmfree(c->bmruns.r);
    for (int i = 0; i < c->nset; i++) kmfree(c->set[i].buf);
    nt_node_drop(c->fs, c->dir);
    ic_drop(c->fs, c->dir);
    memset(c, 0, sizeof *c);
}

/* the folder's extension record rno joins the set */
static int ixc_load(struct ixc *c, uint64_t rno)
{
    for (int i = 0; i < c->nset; i++) if (c->set[i].no == rno) return 0;
    if (c->nset == NT_IXSET) return -EOPNOTSUPP;
    uint8_t *b = kmalloc(2 * (size_t)c->fs->rec);
    if (!b) return -ENOMEM;
    c->set[c->nset].no = rno;
    c->set[c->nset].orig = b + c->fs->rec;
    c->set[c->nset++].buf = b;
    int rc = nt_rec_get(c->fs, rno, b);
    if (!rc && rno != c->dir && (!(get_le16(b + 22) & RF_INUSE) || NT_MREF(get_le64(b + 32)) != c->dir)) rc = -EIO;
    if (!rc) memcpy(b + c->fs->rec, b, c->fs->rec);
    return rc;
}

/* one of the index's attributes, in whichever record of the set holds it (*rec: that record) */
static uint8_t *ix_attr(struct ixc *c, uint32_t type, uint8_t **rec)
{
    for (int i = 0; i < c->nset; i++) {
        uint8_t *a = rec_find(c->fs, c->set[i].buf, type, I30, 4);
        if (a) { if (rec) *rec = c->set[i].buf; return a; }
    }
    return 0;
}

static int ixc_open(struct ixc *c, struct nt_fs *fs, uint64_t dir)
{
    memset(c, 0, sizeof *c);
    c->fs = fs;
    c->dir = dir;
    int rc = ixc_load(c, dir);
    if (rc) return rc;
    uint8_t *base = c->set[0].buf, *ir, *ia, *la;
    uint16_t fl = get_le16(base + 22);
    if (!(fl & RF_INUSE) || NT_MREF(get_le64(base + 32))) return -ENOENT;
    if (!(fl & RF_DIR)) return -ENOTDIR;
    if ((la = rec_find(fs, base, AT_LIST, 0, 0))) {
        /* a folder spread over several records: its index is changed where it is, if the root and its bitmap
         * are one piece each; the allocation may be in pieces (the list itself never changes here) */
        uint8_t *list = 0;
        uint32_t ll = 0;
        int nir = 0, nia = 0, nbm = 0;
        c->list = 1;
        rc = list_value(fs, la, &list, &ll);
        for (uint32_t p = 0; !rc && p + 26 <= ll;) {
            uint32_t t = get_le32(list + p), el = get_le16(list + p + 4);
            if (el < 26 || p + el > ll) { rc = -EIO; break; }
            if ((t == AT_IROOT || t == AT_IALLOC || t == AT_BITMAP) && list[p + 6] == 4 && list[p + 7] + 8u <= el &&
                !memcmp(list + p + list[p + 7], I30, 8)) {
                if (t == AT_IROOT) nir++; else if (t == AT_IALLOC) nia++; else nbm++;
                rc = ixc_load(c, NT_MREF(get_le64(list + p + 16)));
            }
            p += el;
        }
        kmfree(list);
        if (!rc && (nir != 1 || nbm > 1)) rc = -EOPNOTSUPP;
        if (rc) return rc;
        if (nia > 1) c->iapc = nia;
    }
    if (!(ir = ix_attr(c, AT_IROOT, &c->rec)) || ir[8] || get_le32(ir + 16) < 32 + 16) return -EIO;
    const uint8_t *v = ir + get_le16(ir + 20);
    if (get_le32(v) != AT_FNAME || get_le32(v + 4) != 1 || get_le32(v + 8) != fs->idx) return -EIO;
    if (c->iapc) {                                     /* in pieces: read whole, as the read side does */
        if ((rc = nt_attr_get(fs, dir, AT_IALLOC, I30, 4, &c->ia))) return rc;
        if (!c->ia.nonres || c->ia.pieces != (uint32_t)c->iapc || runs_end(&c->ia.runs) << fs->cshift != c->ia.alloc)
            return -EIO;
        if (c->ia.flags & (AF_COMPRESSED | AF_ENCRYPTED | AF_SPARSE)) return -EOPNOTSUPP;
    } else if ((ia = ix_attr(c, AT_IALLOC, 0))) {
        if (!ia[8] || get_le64(ia + 16)) return -EIO;
        rc = attr_take(fs, ia, &c->ia, 1);
        if (rc) return rc;
    }
    uint8_t *bm = ix_attr(c, AT_BITMAP, 0);
    if (bm && !bm[8]) {
        uint32_t vl = get_le32(bm + 16);
        if (!(c->bmv = kzalloc(vl + 8))) return -ENOMEM;
        memcpy(c->bmv, bm + get_le16(bm + 20), vl);
        c->bml = vl;
    } else if (bm) {                                   /* non-resident (a big folder): one piece */
        uint64_t size = get_le64(bm + 48), init = get_le64(bm + 56);
        if (get_le64(bm + 16) || size > (1u << 20) || init > size) return -EOPNOTSUPP;
        c->bmnr = 1;
        c->bmalloc = get_le64(bm + 40);
        if ((rc = attr_runs(fs, bm, &c->bmruns))) return rc;
        if (runs_end(&c->bmruns) << fs->cshift != c->bmalloc) return -EIO;
        if (!(c->bmv = kzalloc((size_t)size + 8))) return -ENOMEM;
        if (init && (rc = nt_runs_read(fs, &c->bmruns, 0, c->bmv, (size_t)init))) return rc;
        c->bml = (uint32_t)size;
    }
    return 0;
}

/* whether this file can change folder dir's index (before anything is changed) */
static int ix_check(struct nt_fs *fs, uint64_t dir)
{
    struct ixc c;
    int rc = ixc_open(&c, fs, dir);
    ixc_close(&c);
    return rc;
}

static int ix_finish(struct ixc *c, int rc)
{
    if (!rc && c->bmdirty && c->bmv) {                 /* the bitmap's copy goes back */
        uint8_t *bm = ix_attr(c, AT_BITMAP, 0);
        if (!bm) rc = -EIO;
        else if (!bm[8]) memcpy(bm + get_le16(bm + 20), c->bmv, get_le32(bm + 16) < c->bml ? get_le32(bm + 16) : c->bml);
        else rc = runs_write(c->fs, &c->bmruns, 0, c->bmv, c->bml, 0);
        c->rdirty = 1;
    }
    for (int i = 0; !rc && c->rdirty && i < c->nset; i++)
        if (memcmp(c->set[i].buf, c->set[i].orig, c->fs->rec)) rc = rec_put(c->fs, c->set[i].no, c->set[i].buf);
    c->rdirty = 0;
    ixc_close(c);
    return rc;
}

/* the root's index header (0: damaged) */
static uint8_t *root_ih(struct ixc *c, uint8_t **pa)
{
    uint8_t *a = rec_find(c->fs, c->rec, AT_IROOT, I30, 4);
    if (pa) *pa = a;
    return a ? a + get_le16(a + 20) + 16 : 0;
}

static uint8_t *node_ih(struct ixc *c, int level) { return level ? c->p[level].blk + 24 : root_ih(c, 0); }

static int iblk_in(struct ixc *c, uint64_t vcn, int level)
{
    struct nt_fs *fs = c->fs;
    if (!c->p[level].blk && !(c->p[level].blk = kmalloc(fs->idx))) return -ENOMEM;
    uint8_t *b = c->p[level].blk;
    uint64_t off = vcn * fs->idx_vcn;
    if (!c->ia.type || off + fs->idx > c->ia.size) return -EIO;
    int rc = nt_attr_read(fs, &c->ia, off, b, fs->idx);
    if (!rc && (memcmp(b, "INDX", 4) || nt_fixup(b, fs->idx, 0) || get_le64(b + 16) != vcn)) rc = -EIO;
    c->p[level].vcn = vcn;
    return rc;
}

static int iblk_out(struct ixc *c, uint64_t vcn, uint8_t *b)
{
    struct nt_fs *fs = c->fs;
    uint8_t *t = kmalloc(fs->idx);
    if (!t) return -ENOMEM;
    memcpy(t, b, fs->idx);
    int rc = nt_fixup(t, fs->idx, 1);
    if (!rc) {
        uint32_t uo = get_le16(b + 4);
        put_le16(b + uo, get_le16(t + uo));
        rc = runs_write(fs, &c->ia.runs, vcn * fs->idx_vcn, t, fs->idx, 0);
    }
    kmfree(t);
    return rc;
}

static void iblk_format(struct ixc *c, uint8_t *b, uint64_t vcn, int internal)
{
    uint32_t idx = c->fs->idx, cnt = idx / 512 + 1, eo = al8(40 + 2 * cnt) - 24;
    memset(b, 0, idx);
    memcpy(b, "INDX", 4);
    put_le16(b + 4, 40);
    put_le16(b + 6, (uint16_t)cnt);
    put_le64(b + 16, vcn);
    uint8_t *ih = b + 24;
    put_le32(ih, eo);
    put_le32(ih + 4, eo + 16);
    put_le32(ih + 8, idx - 24);
    ih[12] = (uint8_t)internal;
    put_le16(ih + eo + 8, 16);
    put_le16(ih + eo + 12, 2);
}

/* the entries of a node: the walk from the root to key's entry (1, at p[depth-1].pos) or to the leaf where it would
 * go (0); names compare as the folder's index does (case ignored first) */
static int ix_walk(struct ixc *c, const uint16_t *key, int kl)
{
    struct nt_fs *fs = c->fs;
    c->depth = 0;
    for (int level = 0; level < NT_IXDEPTH; level++) {
        uint8_t *a, *ih = level ? c->p[level].blk + 24 : root_ih(c, &a), *end;
        if (!ih) return -EIO;
        uint32_t room = level ? fs->idx - 24 : get_le32(a + 16) - 16;
        uint8_t *e0 = ih_entries(ih, room, &end), *e = e0;
        if (!e0) return -EIO;
        if (!level) c->p[0].vcn = ~0ull;
        c->depth = level + 1;
        uint32_t fl = 0;
        for (;; e += get_le16(e + 8)) {
            if (!ent_ok(e, end)) return -EIO;
            fl = get_le16(e + 12);
            if (fl & 2) break;
            const uint8_t *fn = e + 16;
            int cmp = nt_collate(fs, key, kl, (const uint16_t *)(fn + 66), fn[64]);
            if (!cmp) { c->p[level].pos = (uint32_t)(e - e0); return 1; }
            if (cmp < 0) break;
        }
        c->p[level].pos = (uint32_t)(e - e0);
        if (!(fl & 1)) return 0;
        int rc = iblk_in(c, get_le64(e + get_le16(e + 8) - 8), level + 1);
        if (rc) return rc;
    }
    return -EIO;
}

static uint8_t *ent_new(const uint8_t *fn, uint32_t fnlen, uint64_t mref, int child, uint64_t cvcn, uint32_t *elen)
{
    uint32_t l = al8(16 + fnlen) + (child ? 8 : 0);
    uint8_t *e = kzalloc(l);
    if (!e) return 0;
    put_le64(e, mref);
    put_le16(e + 8, (uint16_t)l);
    put_le16(e + 10, (uint16_t)fnlen);
    put_le16(e + 12, child ? 1 : 0);
    memcpy(e + 16, fn, fnlen);
    if (child) put_le64(e + l - 8, cvcn);
    *elen = l;
    return e;
}

/* index blocks the bitmap marks free, within the allocation */
static uint64_t ix_free_blocks(struct ixc *c)
{
    uint64_t nblk = c->ia.type ? c->ia.size / c->fs->idx : 0, n = 0;
    uint8_t *v = c->bmv;
    uint32_t vl = c->bml;
    if (!v) return 0;
    for (uint64_t i = 0; i < nblk && i / 8 < vl; i++) if (!(v[i / 8] & (1u << (i % 8)))) n++;
    return n;
}

/* the allocation grows by at least want blocks, and by half of what it has (a growing folder stays in few runs);
 * $INDEX_ALLOCATION and its $BITMAP are made when there are none.  The record changes, written later */
static int ia_pieces_set(struct ixc *c, const struct nt_runs *nr, uint64_t alloc);

static int ix_grow(struct ixc *c, uint64_t want)
{
    struct nt_fs *fs = c->fs;
    uint8_t *br = 0, *iar = 0, *bm;
    struct nt_runs nb;                                 /* a non-resident bitmap's runs, if it needs more clusters */
    memset(&nb, 0, sizeof nb);
    uint64_t nballoc = c->bmalloc;
    uint8_t *keep = kmalloc((size_t)c->nset * fs->rec);   /* the records as they were, for a failure */
    if (!keep) return -ENOMEM;
    for (int i = 0; i < c->nset; i++) memcpy(keep + (size_t)i * fs->rec, c->set[i].buf, fs->rec);
    uint64_t nblk = c->ia.type ? c->ia.size / fs->idx : 0, add = nblk / 2;
    if (add < want) add = want;
    if (add > 1024) add = want > 1024 ? want : 1024;
    uint64_t grow = add * fs->idx, alloc = c->ia.type ? c->ia.alloc : 0;
    grow = (grow + fs->clus - 1) & ~(uint64_t)(fs->clus - 1);
    struct nt_runs nr;
    memset(&nr, 0, sizeof nr);
    for (uint32_t i = 0; c->ia.type && i < c->ia.runs.n; i++) runs_add(&nr, c->ia.runs.r[i].vcn, c->ia.runs.r[i].len, c->ia.runs.r[i].lcn);
    if (c->ia.type && nr.n != c->ia.runs.n) { kmfree(nr.r); kmfree(keep); return -ENOMEM; }
    uint64_t old = alloc;
    int rc = clusters_alloc(fs, grow >> fs->cshift, runs_hint(fs, &nr), &nr, alloc >> fs->cshift);
    if (rc) { kmfree(nr.r); kmfree(keep); return rc; }
    alloc += grow;
    uint8_t *ia = ix_attr(c, AT_IALLOC, &iar);
    if (!ia && c->list) rc = -EOPNOTSUPP;              /* a new attribute would need the attribute list changed */
    else if (!ia) {
        uint8_t h[256];
        uint32_t len = nonres_make(fs, h, sizeof h, AT_IALLOC, I30, 4, &nr, alloc, alloc, alloc);
        rc = len && rec_insert(fs, c->rec, h, len) ? 0 : -ENOSPC;
    } else if (c->iapc) rc = ia_pieces_set(c, &nr, alloc);
    else rc = nonres_set(fs, iar, ia, &nr, alloc, alloc, alloc);
    uint64_t need = al8((uint32_t)(((alloc / fs->idx) + 7) / 8));
    uint8_t *nv = 0;
    if (!rc && need > c->bml && !(nv = kzalloc((size_t)need + 8))) rc = -ENOMEM;
    if (!rc && need > c->bml) {
        bm = ix_attr(c, AT_BITMAP, &br);
        if (!bm && c->list) rc = -EOPNOTSUPP;
        else if (!bm) {
            uint8_t *h = kmalloc(al8(32 + (uint32_t)need) + 8);
            uint32_t len = h ? res_make(h, AT_BITMAP, I30, 4, nv, (uint32_t)need, 0) : 0;
            if (!len || !rec_insert(fs, c->rec, h, len)) rc = -ENOSPC;
            kmfree(h);
        } else if (!bm[8] && (rc = res_resize(fs, br, bm, (uint32_t)need)) == -ENOSPC) {
            /* no room for it in its record: the bitmap moves to clusters (its header gets shorter, an attribute
             * list's entry for it stays as it is); ix_finish writes its copy there */
            uint64_t add = (need + fs->clus - 1) >> fs->cshift;
            uint8_t h[128];
            uint32_t hl = 0;
            rc = clusters_alloc(fs, add, fs->alloc_hint, &nb, 0);
            if (!rc) nballoc = add << fs->cshift;
            if (!rc && !(hl = nonres_make(fs, h, sizeof h, AT_BITMAP, I30, 4, &nb, nballoc, need, need))) rc = -ENOSPC;
            if (!rc) {
                put_le16(h + 14, get_le16(bm + 14));
                if (!(rc = attr_resize(fs, br, bm, hl))) memcpy(bm, h, hl);
            }
        } else if (bm[8]) {
            for (uint32_t i = 0; i < c->bmruns.n; i++) runs_add(&nb, c->bmruns.r[i].vcn, c->bmruns.r[i].len, c->bmruns.r[i].lcn);
            if (nb.n != c->bmruns.n) rc = -ENOMEM;
            if (!rc && need > nballoc) {
                uint64_t add = ((need - nballoc) + fs->clus - 1) >> fs->cshift;
                rc = clusters_alloc(fs, add, runs_hint(fs, &nb), &nb, nballoc >> fs->cshift);
                if (!rc) nballoc += add << fs->cshift;
            }
            if (!rc) rc = nonres_set(fs, br, bm, &nb, nballoc, need, need);
        }
    }
    if (rc) {                                          /* no room in a record: the clusters go back, nothing changed */
        runs_cut(fs, &nb, c->bmalloc >> fs->cshift);
        kmfree(nb.r);
        kmfree(nv);
        runs_cut(fs, &nr, old >> fs->cshift);
        for (int i = 0; i < c->nset; i++) memcpy(c->set[i].buf, keep + (size_t)i * fs->rec, fs->rec);
        kmfree(nr.r);
        kmfree(keep);
        return rc;
    }
    kmfree(keep);
    if (nv) {                                          /* the bitmap's copy grows (new blocks free) */
        if (c->bml) memcpy(nv, c->bmv, c->bml);
        kmfree(c->bmv);
        c->bmv = nv;
        c->bml = (uint32_t)need;
        c->bmdirty = 1;
    }
    if (nb.r) { kmfree(c->bmruns.r); c->bmruns = nb; c->bmalloc = nballoc; c->bmnr = 1; c->bmdirty = 1; }
    kmfree(c->ia.runs.r);
    c->ia.runs = nr;
    c->ia.type = AT_IALLOC;
    c->ia.nonres = 1;
    c->ia.alloc = c->ia.size = c->ia.init = alloc;
    c->rdirty = 1;
    return 0;
}

/* an allocation in pieces (Linux's ntfs3 spreads a big folder's over many records) gets the runs nr, alloc bytes:
 * the new clusters go into the last piece, whose record must have the room (the attribute list never changes here);
 * the sizes stand in the first piece.  Other fields stay as they are (ntfs3 leaves odd flags in later pieces). */
static int ia_pieces_set(struct ixc *c, const struct nt_runs *nr, uint64_t alloc)
{
    struct nt_fs *fs = c->fs;
    uint8_t *lr = 0, *la = 0, *fa = 0;
    uint64_t low = 0;
    for (int i = 0; i < c->nset; i++)
        for (uint8_t *a = 0; (a = nt_rec_attr(c->set[i].buf, fs->rec, a));)
            if (get_le32(a) == AT_IALLOC && a[8] && attr_named(a, I30, 4) && (!la || get_le64(a + 16) > low)) {
                lr = c->set[i].buf;
                la = a;
                low = get_le64(a + 16);
            }
    if (!la || !low) return -EIO;
    struct nt_runs sub;
    memset(&sub, 0, sizeof sub);
    int rc = 0;
    for (uint32_t i = 0; !rc && i < nr->n; i++) {
        const struct nt_run *r = &nr->r[i];
        if (r->vcn + r->len <= low) continue;
        if (r->vcn < low) rc = -EIO;                   /* a run across the border of two pieces */
        else rc = runs_add(&sub, r->vcn, r->len, r->lcn);
    }
    int mp = rc ? 0 : mp_encode(&sub, 0, 0);
    uint32_t mpo = get_le16(la + 32);
    if (!rc) rc = attr_resize(fs, lr, la, al8(mpo + (uint32_t)mp));
    if (!rc && (rc = mp_encode(&sub, la + mpo, get_le32(la + 4) - mpo)) > 0) rc = 0;
    kmfree(sub.r);
    if (rc == -ENOSPC) {                               /* the last piece's record is full: a new piece is not made here */
        klog(KLOG_WARN, "ntfs: a folder's index would need a new piece in another record: not changed");
        return -EOPNOTSUPP;
    }
    if (rc) return rc;
    put_le64(la + 24, (alloc >> fs->cshift) - 1);
    for (int i = 0; !fa && i < c->nset; i++)           /* found again: the resize may have moved it */
        for (uint8_t *a = 0; (a = nt_rec_attr(c->set[i].buf, fs->rec, a));)
            if (get_le32(a) == AT_IALLOC && a[8] && attr_named(a, I30, 4) && !get_le64(a + 16)) { fa = a; break; }
    if (!fa) return -EIO;
    put_le64(fa + 40, alloc);
    put_le64(fa + 48, alloc);
    put_le64(fa + 56, alloc);
    return 0;
}

/* a free index block, marked used (the allocation grows when none is free); the record changes, written later */
static int ix_block_alloc(struct ixc *c, uint64_t *vcn)
{
    struct nt_fs *fs = c->fs;
    uint32_t per = fs->idx / fs->idx_vcn;
    for (int round = 0; round < 2; round++) {
        uint64_t nblk = c->ia.type ? c->ia.size / fs->idx : 0;
        if (c->bmv) {
            uint8_t *v = c->bmv;
            uint32_t vl = c->bml;
            for (uint64_t i = 0; i < nblk && i / 8 < vl; i++)
                if (!(v[i / 8] & (1u << (i % 8)))) {
                    v[i / 8] |= (uint8_t)(1u << (i % 8));
                    c->bmdirty = 1;
                    c->rdirty = 1;
                    *vcn = i * per;
                    return 0;
                }
        }
        if (round) break;
        int rc = ix_grow(c, 1);
        if (rc) return rc;
    }
    return -EIO;
}

/* before a change: blocks for a split on every level and a new root's block, so it cannot stop half way */
static int ix_reserve(struct ixc *c)
{
    uint64_t need = (uint64_t)c->depth + 1, have = ix_free_blocks(c);
    return have >= need ? 0 : ix_grow(c, need - have);
}

static void ix_block_free(struct ixc *c, uint64_t vcn)
{
    uint64_t i = vcn / (c->fs->idx / c->fs->idx_vcn);
    if (!c->bmv || i / 8 >= c->bml) return;
    c->bmv[i / 8] &= (uint8_t)~(1u << (i % 8));
    c->bmdirty = 1;
    c->rdirty = 1;
}

static int node_put(struct ixc *c, int level, uint32_t pos, const uint8_t *ent, uint32_t elen);

/* the root cannot grow in its record: everything in it moves into a new block under it, then ent goes in there */
static int root_push(struct ixc *c, uint32_t pos, const uint8_t *ent, uint32_t elen)
{
    struct nt_fs *fs = c->fs;
    uint8_t *a, *ih = root_ih(c, &a);
    uint32_t eo = get_le32(ih), il = get_le32(ih + 4), n0 = il - eo;
    int internal = ih[12] & 1;
    uint8_t *E = kmalloc(n0), *B = kmalloc(fs->idx);
    int rc = !E || !B ? -ENOMEM : 0;
    if (!rc) {
        memcpy(E, ih + eo, n0);
        rc = res_resize(fs, c->rec, a, 16 + 16 + 24);
    }
    uint64_t bv = 0;
    if (!rc) {
        ih = root_ih(c, &a);
        put_le32(ih, 16);
        put_le32(ih + 4, 16 + 24);
        put_le32(ih + 8, 16 + 24);
        ih[12] = 1; ih[13] = ih[14] = ih[15] = 0;
        memset(ih + 16, 0, 24);
        put_le16(ih + 16 + 8, 24);
        put_le16(ih + 16 + 12, 3);
        c->rdirty = 1;
        rc = ix_block_alloc(c, &bv);
    }
    if (!rc) {
        ih = root_ih(c, &a);
        put_le64(ih + 16 + 16, bv);
        iblk_format(c, B, bv, internal);
        uint8_t *bih = B + 24;
        uint32_t beo = get_le32(bih);
        if (beo + n0 > fs->idx - 24) rc = -EIO;
        else {
            memcpy(bih + beo, E, n0);
            put_le32(bih + 4, beo + n0);
            rc = iblk_out(c, bv, B);
        }
    }
    kmfree(E);
    if (rc) { kmfree(B); return rc; }
    kmfree(c->p[1].blk);
    c->p[1].blk = B;
    c->p[1].vcn = bv;
    c->p[0].pos = 0;
    c->depth = 2;
    return node_put(c, 1, pos, ent, elen);
}

static int root_put(struct ixc *c, uint32_t pos, const uint8_t *ent, uint32_t elen)
{
    uint8_t *a, *ih = root_ih(c, &a);
    if (!ih) return -EIO;
    uint32_t eo = get_le32(ih), il = get_le32(ih + 4);
    int rc = res_resize(c->fs, c->rec, a, 16 + il + elen);
    if (rc == -ENOSPC) return root_push(c, pos, ent, elen);
    if (rc) return rc;
    ih = root_ih(c, &a);
    uint8_t *p = ih + eo + pos;
    memmove(p + elen, p, il - eo - pos);
    memcpy(p, ent, elen);
    put_le32(ih + 4, il + elen);
    put_le32(ih + 8, il + elen);
    c->rdirty = 1;
    return 0;
}

/* a full block splits: the entries before the middle one go into a new block, the middle one up into the parent */
static int node_split(struct ixc *c, int level, uint32_t pos, const uint8_t *ent, uint32_t elen)
{
    struct nt_fs *fs = c->fs;
    uint8_t *b = c->p[level].blk, *ih = b + 24;
    uint32_t eo = get_le32(ih), il = get_le32(ih + 4), n0 = il - eo, tn = n0 + elen;
    int internal = ih[12] & 1;
    uint8_t *T = kmalloc(tn), *L = kmalloc(fs->idx), *M2 = 0;
    uint32_t m2l = 0;
    int rc = !T || !L ? -ENOMEM : 0;
    if (!rc) {
        memcpy(T, ih + eo, pos);
        memcpy(T + pos, ent, elen);
        memcpy(T + pos + elen, ih + eo + pos, n0 - pos);
        uint32_t mo = 0, last = 0, nreal = 0;
        for (uint32_t o = 0; o + 16 <= tn; o += get_le16(T + o + 8)) {
            if (get_le16(T + o + 12) & 2) break;
            if (o > 0 && !mo && o >= tn / 2) mo = o;
            last = o;
            nreal++;
            if (get_le16(T + o + 8) < 16) break;
        }
        if (nreal < 2) rc = -EIO;
        if (!mo) mo = last;
        uint8_t *M = T + mo;
        uint32_t ml = get_le16(M + 8), mfl = get_le16(M + 12), mkl = get_le16(M + 10);
        uint64_t lv = 0;
        if (!rc) rc = ix_block_alloc(c, &lv);
        if (!rc) {
            iblk_format(c, L, lv, internal);
            uint8_t *lih = L + 24, *le;
            uint32_t leo = get_le32(lih);
            memcpy(lih + leo, T, mo);
            le = lih + leo + mo;
            if (mfl & 1) {
                memset(le, 0, 24);
                put_le16(le + 8, 24);
                put_le16(le + 12, 3);
                put_le64(le + 16, get_le64(M + ml - 8));
                put_le32(lih + 4, leo + mo + 24);
            } else {
                memset(le, 0, 16);
                put_le16(le + 8, 16);
                put_le16(le + 12, 2);
                put_le32(lih + 4, leo + mo + 16);
            }
            uint32_t rest = tn - mo - ml;
            memcpy(ih + eo, M + ml, rest);
            put_le32(ih + 4, eo + rest);
            memset(ih + eo + rest, 0, fs->idx - 24 - eo - rest);
            m2l = al8(16 + mkl) + 8;
            if (!(M2 = kzalloc(m2l))) rc = -ENOMEM;
            else {
                memcpy(M2, M, 16 + mkl);
                put_le16(M2 + 8, (uint16_t)m2l);
                put_le16(M2 + 12, 1);
                put_le64(M2 + m2l - 8, lv);
            }
            if (!rc) rc = iblk_out(c, lv, L);
            if (!rc) rc = iblk_out(c, c->p[level].vcn, b);
        }
    }
    kmfree(T);
    kmfree(L);
    if (!rc) rc = node_put(c, level - 1, c->p[level - 1].pos, M2, m2l);
    kmfree(M2);
    return rc;
}

/* entry ent into the node at level, before the entry at pos */
static int node_put(struct ixc *c, int level, uint32_t pos, const uint8_t *ent, uint32_t elen)
{
    if (level == 0) return root_put(c, pos, ent, elen);
    uint8_t *b = c->p[level].blk, *ih = b + 24;
    uint32_t eo = get_le32(ih), il = get_le32(ih + 4), al = get_le32(ih + 8);
    if (il + elen > al) return node_split(c, level, pos, ent, elen);
    uint8_t *p = ih + eo + pos;
    memmove(p + elen, p, il - eo - pos);
    memcpy(p, ent, elen);
    put_le32(ih + 4, il + elen);
    return iblk_out(c, c->p[level].vcn, b);
}

/* the entry at pos leaves the node (in memory; the caller writes) */
static void node_del(struct ixc *c, int level, uint32_t pos)
{
    uint8_t *a = 0, *ih = level ? c->p[level].blk + 24 : root_ih(c, &a);
    uint32_t eo = get_le32(ih), il = get_le32(ih + 4), el = get_le16(ih + eo + pos + 8);
    memmove(ih + eo + pos, ih + eo + pos + el, il - eo - pos - el);
    memset(ih + il - el, 0, el);
    put_le32(ih + 4, il - el);
    if (!level) {
        put_le32(ih + 8, il - el);
        res_resize(c->fs, c->rec, a, 16 + il - el);
        c->rdirty = 1;
    }
}

static int node_write(struct ixc *c, int level) { return level ? iblk_out(c, c->p[level].vcn, c->p[level].blk) : 0; }

static int node_empty(struct ixc *c, int level)
{
    uint8_t *ih = node_ih(c, level);
    return (get_le16(ih + get_le32(ih) + 12) & 2) != 0;
}

/* a copy of an entry without its child: a name that goes in again */
static uint8_t *ent_leaf(const uint8_t *e)
{
    uint32_t kl = get_le16(e + 10), l = al8(16 + kl);
    uint8_t *x = kzalloc(l);
    if (!x) return 0;
    memcpy(x, e, 16 + kl);
    put_le16(x + 8, (uint16_t)l);
    put_le16(x + 12, 0);
    return x;
}

/* the root has no blocks under it any more: the allocation and its bitmap go */
static int ix_drop_alloc(struct ixc *c)
{
    struct nt_fs *fs = c->fs;
    uint8_t *ia = ix_attr(c, AT_IALLOC, 0), *bm;
    int rc = 0;
    if (c->list) return 0;                             /* kept, every block free: the attribute list stays as it is */
    if (ia) {
        rc = attr_free_clusters(fs, ia);
        rec_remove(fs, c->rec, ia);
    }
    if ((bm = ix_attr(c, AT_BITMAP, 0))) {
        if (bm[8]) attr_free_clusters(fs, bm);
        rec_remove(fs, c->rec, bm);
    }
    kmfree(c->bmv);
    c->bmv = 0;
    c->bml = 0;
    c->bmdirty = 0;
    nt_attr_free(&c->ia);
    c->rdirty = 1;
    return rc;
}

/* the block at level holds no name any more: it leaves the tree.  A name of the parent that has to go down again (it
 * pointed to the block, or gives its child away) is returned in *re (an entry without child) for the caller */
static int ix_drop_empty(struct ixc *c, int level, uint8_t **re)
{
    *re = 0;
    for (; level > 0; level--) {
        ix_block_free(c, c->p[level].vcn);
        int pl = level - 1;
        uint8_t *ih = node_ih(c, pl);
        uint32_t eo = get_le32(ih), ppos = c->p[pl].pos;
        uint8_t *pe = ih + eo + ppos;
        if (!(get_le16(pe + 12) & 2)) {
            if (!(*re = ent_leaf(pe))) return -ENOMEM;
            node_del(c, pl, ppos);
            return node_write(c, pl);
        }
        if (ppos > 0) {                                /* under the end entry: the entry before it hands its child over */
            uint32_t q = 0;
            for (uint32_t o = 0; o < ppos; o += get_le16(ih + eo + o + 8)) q = o;
            uint8_t *qe = ih + eo + q;
            put_le64(pe + get_le16(pe + 8) - 8, get_le64(qe + get_le16(qe + 8) - 8));
            if (!(*re = ent_leaf(qe))) return -ENOMEM;
            node_del(c, pl, q);
            if (!pl) c->rdirty = 1;
            return node_write(c, pl);
        }
        /* the parent had nothing else: it is an empty leaf now */
        memset(pe, 0, 24);
        put_le16(pe + 8, 16);
        put_le16(pe + 12, 2);
        put_le32(ih + 4, eo + 16);
        ih[12] = 0;
        if (!pl) {
            uint8_t *a;
            root_ih(c, &a);
            put_le32(ih + 8, eo + 16);
            res_resize(c->fs, c->rec, a, 16 + eo + 16);
            c->rdirty = 1;
            return ix_drop_alloc(c);
        }
    }
    return 0;
}

static int ix_insert(struct nt_fs *fs, uint64_t dir, const uint8_t *fn, uint32_t fnlen, uint64_t mref);

/* the entry at the end of the walk leaves the tree (a leaf's; one inside takes the largest name below it) */
static int ix_cut(struct ixc *c, uint8_t **re)
{
    struct nt_fs *fs = c->fs;
    int lv = c->depth - 1;
    uint32_t pos = c->p[lv].pos;
    uint8_t *ih = node_ih(c, lv), *e = ih + get_le32(ih) + pos;
    *re = 0;
    if (!(get_le16(e + 12) & 1)) {
        node_del(c, lv, pos);
        int rc = node_write(c, lv);
        if (!rc && lv && node_empty(c, lv)) rc = ix_drop_empty(c, lv, re);
        return rc;
    }
    /* inside the tree: the rightmost leaf under it gives its last name */
    uint32_t el = get_le16(e + 8);
    uint64_t child = get_le64(e + el - 8), echild = child;
    int l = lv;
    uint32_t lastpos = 0;
    for (;;) {
        if (++l >= NT_IXDEPTH) return -EIO;
        int rc = iblk_in(c, child, l);
        if (rc) return rc;
        uint8_t *bih = c->p[l].blk + 24, *end, *x = ih_entries(bih, fs->idx - 24, &end);
        int have = 0;
        if (!x) return -EIO;
        for (; ent_ok(x, end) && !(get_le16(x + 12) & 2); x += get_le16(x + 8)) { lastpos = (uint32_t)(x - (bih + get_le32(bih))); have = 1; }
        if (!ent_ok(x, end)) return -EIO;
        if (get_le16(x + 12) & 1) {
            c->p[l].pos = (uint32_t)(x - (bih + get_le32(bih)));
            child = get_le64(x + get_le16(x + 8) - 8);
            continue;
        }
        if (!have) return -EIO;                        /* an empty leaf: not ours to mend */
        c->p[l].pos = lastpos;
        break;
    }
    c->depth = l + 1;
    uint8_t *lih = c->p[l].blk + 24, *P = lih + get_le32(lih) + lastpos;
    uint32_t pkl = get_le16(P + 10), p2l = al8(16 + pkl) + 8;
    uint8_t *P2 = kzalloc(p2l);
    if (!P2) return -ENOMEM;
    memcpy(P2, P, 16 + pkl);
    put_le16(P2 + 8, (uint16_t)p2l);
    put_le16(P2 + 12, 1);
    put_le64(P2 + p2l - 8, echild);
    uint16_t key[NT_NAME_MAX + 1];
    int kl = P2[16 + 64];
    memcpy(key, P2 + 16 + 66, 2 * (size_t)kl);
    node_del(c, l, lastpos);
    int rc = node_write(c, l), empty = node_empty(c, l);
    if (!rc) {
        node_del(c, lv, pos);
        rc = node_put(c, lv, pos, P2, p2l);
    }
    kmfree(P2);
    if (rc || !empty) return rc;
    /* the leaf it came from is empty: find it again under the name that moved up (a split may have moved things) */
    int f = ix_walk(c, key, kl);
    if (f != 1) return f < 0 ? f : -EIO;
    l = c->depth - 1;
    ih = node_ih(c, l);
    e = ih + get_le32(ih) + c->p[l].pos;
    child = get_le64(e + get_le16(e + 8) - 8);
    for (;;) {
        if (++l >= NT_IXDEPTH) return -EIO;
        if ((rc = iblk_in(c, child, l))) return rc;
        uint8_t *bih = c->p[l].blk + 24, *end, *x = ih_entries(bih, fs->idx - 24, &end);
        if (!x) return -EIO;
        while (ent_ok(x, end) && !(get_le16(x + 12) & 2)) x += get_le16(x + 8);
        if (!ent_ok(x, end)) return -EIO;
        c->p[l].pos = (uint32_t)(x - (bih + get_le32(bih)));
        if (!(get_le16(x + 12) & 1)) break;
        child = get_le64(x + get_le16(x + 8) - 8);
    }
    c->depth = l + 1;
    if (!node_empty(c, l)) return -EIO;
    return ix_drop_empty(c, l, re);
}

/* the name (exactly as stored) of file mref leaves folder dir */
static int ix_remove(struct nt_fs *fs, uint64_t dir, const uint16_t *name, int nl, uint64_t mref)
{
    struct ixc c;
    uint8_t *re = 0;
    int rc = ixc_open(&c, fs, dir);
    if (!rc) rc = ix_walk(&c, name, nl);
    if (rc == 0) rc = -ENOENT;
    int started = 0;
    if (rc == 1) {
        uint8_t *ih = node_ih(&c, c.depth - 1), *e = ih + get_le32(ih) + c.p[c.depth - 1].pos;
        if (NT_MREF(get_le64(e)) != NT_MREF(mref)) rc = -EIO;
        else {
            if (get_le16(e + 12) & 1) ix_reserve(&c);   /* a name inside the tree is replaced: a split may follow */
            started = 1;
            rc = ix_cut(&c, &re);
        }
    }
    rc = ix_finish(&c, rc);
    if (!rc && re) rc = ix_insert(fs, dir, re + 16, get_le16(re + 10), get_le64(re));
    kmfree(re);
    if (rc && (started || re)) {
        fs->errors++;
        klog(KLOG_ERR, "ntfs: a folder's index change stopped half way (%s): the volume stays marked dirty", kstrerror(rc));
    }
    return rc;
}

/* file name fn (fnlen bytes, a $FILE_NAME value) of file mref into folder dir */
static int ix_insert(struct nt_fs *fs, uint64_t dir, const uint8_t *fn, uint32_t fnlen, uint64_t mref)
{
    struct ixc c;
    int rc = ixc_open(&c, fs, dir);
    if (!rc) rc = ix_walk(&c, (const uint16_t *)(fn + 66), fn[64]);
    int started = 0;
    if (rc == 1) rc = -EEXIST;
    else if (rc == 0) {
        uint32_t el;
        uint8_t *e = ent_new(fn, fnlen, mref, 0, 0, &el);
        rc = e ? 0 : -ENOMEM;
        uint8_t *ih = rc ? 0 : node_ih(&c, c.depth - 1);
        /* a block that must split: the blocks for every split up to a new root are taken first, so nothing stops
         * half way.  A root that is the only node needs none ahead: it moves its entries into a new block itself,
         * and when that fails nothing was written */
        if (!rc && c.depth > 1 && get_le32(ih + 4) + el > get_le32(ih + 8)) rc = ix_reserve(&c);
        if (!rc) { started = 1; rc = node_put(&c, c.depth - 1, c.p[c.depth - 1].pos, e, el); }
        kmfree(e);
    }
    rc = ix_finish(&c, rc);
    if (rc && started) fs->errors++;
    return rc;
}

/* the copy of sizes, times and flags in the entry of name (as stored) of file mref in folder dir */
static int ix_update(struct nt_fs *fs, uint64_t dir, const uint16_t *name, int nl, uint64_t mref, const uint8_t *dup52)
{
    struct ixc c;
    int rc = ixc_open(&c, fs, dir);
    if (!rc) rc = ix_walk(&c, name, nl);
    if (rc == 0) rc = -ENOENT;
    if (rc == 1) {
        int lv = c.depth - 1;
        uint8_t *ih = node_ih(&c, lv), *e = ih + get_le32(ih) + c.p[lv].pos;
        if (NT_MREF(get_le64(e)) != NT_MREF(mref)) rc = -EIO;
        else if (memcmp(e + 16 + 8, dup52, 52)) {
            memcpy(e + 16 + 8, dup52, 52);
            if (lv) rc = node_write(&c, lv); else { c.rdirty = 1; rc = 0; }
        } else rc = 0;
    }
    return ix_finish(&c, rc);
}

/* case ignored (an exact match first), the volume's own files too: the entry's file and its $FILE_NAME (fnout) */
static int ix_find_ci(struct nt_fs *fs, uint64_t dir, const uint16_t *key, int kl, uint64_t *mref, uint8_t *fnout)
{
    int rc;
    struct nt_node *dn = nt_node_get(fs, dir, &rc);
    if (!dn) return rc;
    if (dn->kind != NK_DIR) return -ENOTDIR;
    uint8_t *ih = dn->iroot + 16, *end, *e = ih_entries(ih, dn->iroot_len - 16, &end);
    for (int depth = 0; e && depth < 32; depth++) {
        uint64_t child = ~0ull;
        int found = 0;
        for (; ent_ok(e, end); e += get_le16(e + 8)) {
            uint32_t fl = get_le16(e + 12);
            if (fl & 2) { if (fl & 1) child = get_le64(e + get_le16(e + 8) - 8); break; }
            const uint8_t *fn = e + 16;
            int c = nt_name_cmp(fs, key, kl, (const uint16_t *)(fn + 66), fn[64], 1);
            if (!c) {
                int exact = !nt_name_cmp(fs, key, kl, (const uint16_t *)(fn + 66), fn[64], 0);
                if (!found || exact) {
                    *mref = get_le64(e);
                    if (fnout) memcpy(fnout, fn, 66 + 2 * (size_t)fn[64]);
                    found = 1;
                }
                if (exact) break;
                continue;
            }
            if (c < 0) { if (fl & 1) child = get_le64(e + get_le16(e + 8) - 8); break; }
        }
        if (found) return 0;
        if (child == ~0ull) return -ENOENT;
        uint8_t *b = iblock(fs, dn, child, &rc);
        if (!b) return rc;
        e = ih_entries(b + 24, fs->idx - 24, &end);
    }
    return -EIO;
}

/* ------------------------------------------------------------- names and times */
/* a new name: UTF-16 units, or -EINVAL when Windows could not use it */
static int name16(const char *name, size_t nl, uint16_t *key)
{
    int kl = nt_utf8_to16(name, nl, key, NT_NAME_MAX);
    if (kl == 0) return -EINVAL;
    if (kl < 0) return kl;
    for (int i = 0; i < kl; i++) {
        uint16_t ch = key[i];
        if (ch < 0x20 || ch == '"' || ch == '*' || ch == '/' || ch == ':' || ch == '<' || ch == '>' || ch == '?' ||
            ch == '\\' || ch == '|')
            return -EINVAL;
    }
    if (key[kl - 1] == ' ' || key[kl - 1] == '.') return -EINVAL;
    /* the device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9), also with an extension */
    int stem = 0;
    while (stem < kl && key[stem] != '.') stem++;
    while (stem > 0 && key[stem - 1] == ' ') stem--;
    char u[5];
    if (stem == 3 || stem == 4) {
        for (int i = 0; i < stem; i++) { uint16_t ch = key[i]; u[i] = (char)(ch >= 'a' && ch <= 'z' ? ch - 32 : ch < 0x80 ? ch : '#'); }
        u[stem] = 0;
        if (!strcmp(u, "CON") || !strcmp(u, "PRN") || !strcmp(u, "AUX") || !strcmp(u, "NUL")) return -EINVAL;
        if (stem == 4 && (!strncmp(u, "COM", 3) || !strncmp(u, "LPT", 3)) && u[3] >= '1' && u[3] <= '9') return -EINVAL;
    }
    return kl;
}

static uint32_t fn_make(uint8_t *fn, uint64_t pref, const uint8_t *std, uint64_t alloc, uint64_t size, uint32_t flags,
                        uint32_t reparse, const uint16_t *key, int kl, int ns)
{
    memset(fn, 0, 66);
    put_le64(fn, pref);
    memcpy(fn + 8, std, 32);                           /* the four times */
    put_le64(fn + 40, alloc);
    put_le64(fn + 48, size);
    put_le32(fn + 56, flags);
    put_le32(fn + 60, reparse);
    fn[64] = (uint8_t)kl;
    fn[65] = (uint8_t)ns;
    memcpy(fn + 66, key, 2 * (size_t)kl);
    return 66 + 2 * (uint32_t)kl;
}

/* the copies a folder entry keeps (times, allocated, size, flags: 52 bytes from $FILE_NAME's offset 8) */
static int dup_of(struct nt_fs *fs, uint8_t *r, uint8_t *dup52)
{
    uint8_t *s = rec_find(fs, r, AT_STD, 0, 0), *d;
    uint32_t vl;
    const uint8_t *v = s ? res_val(s, &vl) : 0;
    if (!v || vl < 48) return -EIO;
    memset(dup52, 0, 52);
    memcpy(dup52, v, 32);
    uint32_t fa = get_le32(v + 32);
    if (get_le16(r + 22) & RF_DIR) fa |= FA_DIR_INDEX;
    else if ((d = rec_find(fs, r, AT_DATA, 0, 0))) {
        if (d[8]) {
            put_le64(dup52 + 32, (get_le16(d + 12) & (AF_COMPRESSED | AF_SPARSE)) && get_le16(d + 32) >= 72 ? get_le64(d + 64) : get_le64(d + 40));
            put_le64(dup52 + 40, get_le64(d + 48));
        } else {
            put_le64(dup52 + 32, al8(get_le32(d + 16)));
            put_le64(dup52 + 40, get_le32(d + 16));
        }
    }
    put_le32(dup52 + 48, fa);
    return 0;
}

static int dup_flush(struct nt_fs *fs)
{
    int rc = 0;
    uint8_t *r = kmalloc(fs->rec), dup[52];
    if (!r) return -ENOMEM;
    for (int i = 0; i < fs->ndup; i++) {
        uint64_t ino = fs->dup[i];
        if (nt_rec_get(fs, ino, r) || !(get_le16(r + 22) & RF_INUSE) || rec_find(fs, r, AT_LIST, 0, 0) || dup_of(fs, r, dup)) continue;
        uint64_t mref = ino | (uint64_t)get_le16(r + 16) << 48;
        uint8_t *a = 0;
        while ((a = nt_rec_attr(r, fs->rec, a))) {
            uint32_t vl;
            const uint8_t *v;
            if (get_le32(a) != AT_FNAME || !(v = res_val(a, &vl)) || vl < 66 || 66 + 2 * (uint32_t)v[64] > vl) continue;
            int e = ix_update(fs, NT_MREF(get_le64(v)), (const uint16_t *)(v + 66), v[64], mref, dup);
            if (e && e != -ENOENT && !rc) rc = e;
            nt_rec_get(fs, ino, r);                    /* the folder's record may be this one's cache slot */
        }
    }
    fs->ndup = 0;
    kmfree(r);
    return rc;
}

static void dup_mark(struct nt_fs *fs, uint64_t ino)
{
    for (int i = 0; i < fs->ndup; i++) if (fs->dup[i] == ino) return;
    if (fs->ndup == 32) dup_flush(fs);
    fs->dup[fs->ndup++] = ino;
}

/* $STANDARD_INFORMATION: changed now (mod: the contents too, and the archive flag) */
static int std_touch(struct nt_fs *fs, uint8_t *r, int mod)
{
    uint8_t *s = rec_find(fs, r, AT_STD, 0, 0);
    uint32_t vl;
    uint8_t *v = s ? (uint8_t *)res_val(s, &vl) : 0;
    if (!v || vl < 48) return -EIO;
    int64_t now = nt_now();
    if (mod) {
        put_le64(v + 8, (uint64_t)now);
        if (!(get_le16(r + 22) & RF_DIR)) put_le32(v + 32, get_le32(v + 32) | FA_ARCHIVE);
    }
    put_le64(v + 16, (uint64_t)now);
    return 0;
}

/* a folder's contents changed: its times */
static void touch_dir(struct nt_fs *fs, uint64_t dir)
{
    uint8_t *r = kmalloc(fs->rec);
    if (r && !nt_rec_get(fs, dir, r) && !std_touch(fs, r, 1) && !rec_put(fs, dir, r)) dup_mark(fs, dir);
    kmfree(r);
}

/* ------------------------------------------------------------- file data */
/* the unnamed $DATA of a file that may be changed: the record in r, the attribute in *pa */
static int data_open(struct nt_fs *fs, uint64_t ino, uint8_t *r, uint8_t **pa)
{
    int rc;
    if (ino < NT_FIRST_FREE) return -EPERM;
    struct nt_node *n = nt_node_get(fs, ino, &rc);
    if (!n) return rc;
    if (n->kind == NK_DIR) return -EISDIR;
    if (n->kind != NK_REG || n->special || n->reparse || n->has_list) return -EOPNOTSUPP;
    if ((rc = nt_rec_get(fs, ino, r))) return rc;
    uint8_t *a = rec_find(fs, r, AT_DATA, 0, 0);
    if (!a) {
        uint8_t h[32];
        uint32_t len = res_make(h, AT_DATA, 0, 0, 0, 0, 0);
        if (!(a = rec_insert(fs, r, h, len))) return -ENOSPC;
    }
    if (get_le16(a + 12) & (AF_COMPRESSED | AF_ENCRYPTED | AF_SPARSE)) return -EOPNOTSUPP;
    if (a[8] && (get_le64(a + 16) || get_le16(a + 32) < 64)) return -EIO;
    *pa = a;
    return 0;
}

/* resident data becomes non-resident with clusters for len bytes (its old bytes at the start) */
static int res_to_nonres(struct nt_fs *fs, uint8_t *r, uint8_t **pa, uint64_t len)
{
    uint8_t *a = *pa;
    uint32_t vl = get_le32(a + 16), vo = get_le16(a + 20);
    uint64_t want = (len + fs->clus - 1) >> fs->cshift;
    struct nt_runs rl;
    memset(&rl, 0, sizeof rl);
    uint8_t *val = kmalloc(vl + 1 + fs->rec), *h = val + vl + 1;
    if (!val) return -ENOMEM;
    memcpy(val, a + vo, vl);
    int rc = clusters_alloc(fs, want, fs->alloc_hint, &rl, 0);
    if (!rc && vl) rc = runs_write(fs, &rl, 0, val, vl, 0);
    uint32_t hl = 0;
    if (!rc && !(hl = nonres_make(fs, h, fs->rec, AT_DATA, 0, 0, &rl, want << fs->cshift, len, vl))) rc = -ENOSPC;
    if (!rc) {
        put_le16(h + 14, get_le16(a + 14));
        rc = attr_resize(fs, r, a, hl);
        if (!rc) memcpy(a, h, hl);
    }
    if (rc) runs_cut(fs, &rl, 0);
    kmfree(rl.r);
    kmfree(val);
    return rc;
}

/* the file's size becomes len; new bytes read as zeros (resident while it fits, else clusters) */
static int data_size(struct nt_fs *fs, uint8_t *r, uint8_t **pa, uint64_t len)
{
    uint8_t *a = *pa;
    int rc;
    if (!a[8]) {
        if (len == get_le32(a + 16)) return 0;
        if (len + 256 <= fs->rec) {
            rc = res_resize(fs, r, a, (uint32_t)len);
            if (rc != -ENOSPC) return rc;
        }
        return res_to_nonres(fs, r, pa, len);
    }
    struct nt_runs rl;
    if ((rc = attr_runs(fs, a, &rl))) return rc;
    uint64_t alloc = get_le64(a + 40), init = get_le64(a + 56);
    uint64_t want = (len + fs->clus - 1) >> fs->cshift, have = alloc >> fs->cshift;
    if (runs_end(&rl) != have) rc = -EIO;
    else if (!len) {                                    /* empty: resident again */
        uint8_t h[32];
        uint32_t hl = res_make(h, AT_DATA, 0, 0, 0, 0, 0);
        put_le16(h + 14, get_le16(a + 14));
        rc = runs_cut(fs, &rl, 0);
        if (!rc) rc = attr_resize(fs, r, a, hl);
        if (!rc) memcpy(a, h, hl);
    } else {
        int took = 0;
        if (want > have && !(rc = clusters_alloc(fs, want - have, runs_hint(fs, &rl), &rl, have))) took = 1;
        if (!rc && want < have) rc = runs_cut(fs, &rl, want);
        if (!rc) rc = nonres_set(fs, r, a, &rl, want << fs->cshift, len, init < len ? init : len);
        if (rc && took) {                               /* the record has no room for the new runs: they go back */
            runs_cut(fs, &rl, have);
            if (rc == -ENOSPC) rc = -EFBIG;
        }
    }
    kmfree(rl.r);
    return rc;
}

long nt_write(struct nt_fs *fs, uint64_t ino, const void *buf, size_t n, uint64_t off)
{
    if (fs->rdonly) return -EROFS;
    if (!n) return 0;
    if (off > (1ull << 44) || n > (1ull << 44) - off) return -EFBIG;
    uint8_t *r = kmalloc(fs->rec), *a = 0;
    if (!r) return -ENOMEM;
    int rc = data_open(fs, ino, r, &a);
    uint64_t end = off + n;
    if (!rc) {
        uint64_t size = a[8] ? get_le64(a + 48) : get_le32(a + 16);
        if (end > size) rc = data_size(fs, r, &a, end);
    }
    if (!rc) {
        if (!a[8]) memcpy(a + get_le16(a + 20) + off, buf, n);
        else {
            uint64_t init = get_le64(a + 56);
            struct nt_runs rl;
            rc = attr_runs(fs, a, &rl);
            if (!rc && off > init) rc = runs_write(fs, &rl, init, 0, (size_t)(off - init), 0);
            if (!rc) rc = runs_write(fs, &rl, off, buf, n, 0);
            if (!rc && end > init) put_le64(a + 56, end);
            kmfree(rl.r);
        }
    }
    if (!rc) rc = std_touch(fs, r, 1);
    if (!rc) rc = rec_put(fs, ino, r);
    if (!rc) dup_mark(fs, ino);
    kmfree(r);
    return rc ? rc : (long)n;
}

int nt_truncate(struct nt_fs *fs, uint64_t ino, uint64_t len)
{
    if (fs->rdonly) return -EROFS;
    if (len > (1ull << 44)) return -EFBIG;
    uint8_t *r = kmalloc(fs->rec), *a = 0;
    if (!r) return -ENOMEM;
    int rc = data_open(fs, ino, r, &a);
    if (!rc) rc = data_size(fs, r, &a, len);
    if (!rc) rc = std_touch(fs, r, 1);
    if (!rc) rc = rec_put(fs, ino, r);
    if (!rc) dup_mark(fs, ino);
    kmfree(r);
    return rc;
}

/* ------------------------------------------------------------- names: create, delete, rename */
int nt_create(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, int is_dir, uint64_t *ino)
{
    if (fs->rdonly) return -EROFS;
    uint16_t key[NT_NAME_MAX + 1];
    int kl = name16(name, nl, key);
    if (kl < 0) return kl;
    uint64_t m;
    int rc = ix_find_ci(fs, dir, key, kl, &m, 0);
    if (!rc) return -EEXIST;
    if (rc != -ENOENT) return rc;
    uint8_t *dr = kmalloc(2 * (size_t)fs->rec + 1024), *r = dr + fs->rec, *h = r + fs->rec;
    if (!dr) return -ENOMEM;
    rc = nt_rec_get(fs, dir, dr);
    uint8_t *ds = 0, *sd = 0, *ir = 0;
    uint32_t dsl = 0, sdl = 0, irl = 0;
    const uint8_t *dsv = 0, *sdv = 0, *irv = 0;
    if (!rc && (!(ds = rec_find(fs, dr, AT_STD, 0, 0)) || !(dsv = res_val(ds, &dsl)) || dsl < 48)) rc = -EIO;
    if (!rc && (ir = rec_find(fs, dr, AT_IROOT, I30, 4)) && (!(irv = res_val(ir, &irl)) || irl < 16)) rc = -EIO;
    if (!rc && (rc = ix_check(fs, dir))) { kmfree(dr); return rc; }   /* a folder this file cannot change: nothing done */
    uint32_t secid = !rc && dsl >= 72 ? get_le32(dsv + 52) : 0;
    if (!rc && !secid && (sd = rec_find(fs, dr, AT_SECDESC, 0, 0)) && !(sdv = res_val(sd, &sdl))) sdl = 0;
    if (!rc && !secid && sdl + 24 + 600 + 72 + 200 > fs->rec) sdl = 0;     /* a descriptor too big to copy into a record */
    uint64_t no = 0;
    if (!rc) rc = mft_alloc(fs, &no);
    if (rc) { kmfree(dr); return rc; }
    uint16_t seq = 1;
    int written = 0;
    if (!nt_rec_get(fs, no, r)) {
        if (get_le16(r + 22) & RF_INUSE) {             /* free in the bitmap, in use in its record: leave both */
            klog(KLOG_ERR, "ntfs: record %llu is in use but marked free", (unsigned long long)no);
            fs->errors++;
            kmfree(dr);
            return -EIO;
        }
        seq = get_le16(r + 16) ? get_le16(r + 16) : 1;
    }
    rec_format(fs, r, no, seq, (uint16_t)(RF_INUSE | (is_dir ? RF_DIR : 0)));
    uint8_t sv[72], fn[66 + 2 * NT_NAME_MAX];
    int64_t now = nt_now();
    memset(sv, 0, sizeof sv);
    for (int i = 0; i < 4; i++) put_le64(sv + 8 * i, (uint64_t)now);
    put_le32(sv + 32, FA_ARCHIVE);
    if (secid) put_le32(sv + 52, secid);
    uint32_t fnlen = fn_make(fn, dir | (uint64_t)get_le16(dr + 16) << 48, sv, 0, 0, FA_ARCHIVE | (is_dir ? FA_DIR_INDEX : 0), 0, key, kl, NS_POSIX);
    if (!rc && !rec_insert(fs, r, h, res_make(h, AT_STD, 0, 0, sv, secid || dsl >= 72 ? 72 : 48, 0))) rc = -ENOSPC;
    if (!rc && !rec_insert(fs, r, h, res_make(h, AT_FNAME, 0, 0, fn, fnlen, 1))) rc = -ENOSPC;
    if (!rc && sdl) {
        uint8_t *x = kmalloc(al8(24 + sdl));
        if (!x || !rec_insert(fs, r, x, res_make(x, AT_SECDESC, 0, 0, sdv, sdl, 0))) rc = -ENOSPC;
        kmfree(x);
    }
    if (!rc && is_dir) {
        uint8_t iv[48];
        memset(iv, 0, sizeof iv);
        put_le32(iv, AT_FNAME);
        put_le32(iv + 4, 1);
        put_le32(iv + 8, fs->idx);
        iv[12] = irv ? irv[12] : fs->idx >= fs->clus ? (uint8_t)(fs->idx / fs->clus) : (uint8_t)(fs->idx / 512);
        put_le32(iv + 16, 16);
        put_le32(iv + 20, 32);
        put_le32(iv + 24, 32);
        put_le16(iv + 32 + 8, 16);
        put_le16(iv + 32 + 12, 2);
        if (!rec_insert(fs, r, h, res_make(h, AT_IROOT, I30, 4, iv, 48, 0))) rc = -ENOSPC;
    } else if (!rc && !rec_insert(fs, r, h, res_make(h, AT_DATA, 0, 0, 0, 0, 0))) rc = -ENOSPC;
    put_le16(r + 18, 1);
    if (!rc && !(rc = rec_put(fs, no, r))) written = 1;
    if (!rc) rc = ix_insert(fs, dir, fn, fnlen, no | (uint64_t)seq << 48);
    if (rc) {                                           /* the record is free again */
        if (written) rec_release(fs, no, r);
        else mftbm_set(fs, no, 0);
    } else {
        touch_dir(fs, dir);
        *ino = no;
    }
    kmfree(dr);
    return rc;
}

/* name (as given by the VFS, also the cut form of a long name) in folder dir: the file and the name as stored */
static int name_find(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, uint64_t *mref, uint8_t *fn)
{
    uint16_t key[NT_NAME_MAX + 1];
    int kl = nt_utf8_to16(name, nl, key, NT_NAME_MAX);
    int rc = kl > 0 ? ix_find_ci(fs, dir, key, kl, mref, fn) : kl ? kl : -ENOENT;
    if (rc != -ENOENT && rc != -ENAMETOOLONG) return rc;
    uint64_t ino;
    if (nt_lookup(fs, dir, name, nl, &ino)) return -ENOENT;
    uint8_t *r = kmalloc(fs->rec), *a = 0;
    char *b = kmalloc(VFS_NAME_MAX + 1);
    rc = !r || !b ? -ENOMEM : nt_rec_get(fs, ino, r);
    if (!rc) rc = -ENOENT;
    while (rc == -ENOENT && (a = nt_rec_attr(r, fs->rec, a))) {
        uint32_t vl;
        const uint8_t *v;
        if (get_le32(a) != AT_FNAME || !(v = res_val(a, &vl)) || vl < 66 || v[65] == NS_DOS || NT_MREF(get_le64(v)) != dir) continue;
        int k = name_out((const uint16_t *)(v + 66), v[64], b, VFS_NAME_MAX + 1);
        if (k > 0 && (size_t)k == nl && !memcmp(b, name, nl)) {
            memcpy(fn, v, 66 + 2 * (size_t)v[64]);
            *mref = ino | (uint64_t)get_le16(r + 16) << 48;
            rc = 0;
        }
    }
    kmfree(r);
    kmfree(b);
    return rc;
}

/* the other name of a Windows pair (the DOS name of a Win32 one, or the other way round) of record r in folder dir */
struct pair_ctx { uint64_t dir; int want; uint8_t *out; int found; };
static int pair_cb(struct nt_fs *fs, uint64_t rno, uint8_t *rec, uint8_t *a, void *ctx)
{
    struct pair_ctx *p = ctx;
    uint32_t vl;
    const uint8_t *v;
    (void)fs; (void)rno; (void)rec;
    if (get_le32(a) != AT_FNAME || !(v = res_val(a, &vl)) || vl < 66 || v[65] != p->want || NT_MREF(get_le64(v)) != p->dir) return 0;
    memcpy(p->out, v, 66 + 2 * (size_t)v[64]);
    p->found = 1;
    return 1;
}

static int name_pair(struct nt_fs *fs, uint64_t ino, uint8_t *r, uint64_t dir, const uint8_t *fn, uint8_t *out)
{
    struct pair_ctx p;
    if (fn[65] != NS_WIN32 && fn[65] != NS_DOS) return 0;
    p.dir = dir;
    p.want = fn[65] == NS_WIN32 ? NS_DOS : NS_WIN32;
    p.out = out;
    p.found = 0;
    int rc = attrs_each(fs, ino, r, pair_cb, &p);
    return rc < 0 ? rc : p.found;
}

/* the $FILE_NAME attribute of record r whose value is fn (parent, name, name space) */
static uint8_t *fname_attr(struct nt_fs *fs, uint8_t *r, const uint8_t *fn)
{
    uint8_t *a = 0;
    while ((a = nt_rec_attr(r, fs->rec, a))) {
        uint32_t vl;
        const uint8_t *v;
        if (get_le32(a) != AT_FNAME || !(v = res_val(a, &vl)) || vl < 66) continue;
        if (NT_MREF(get_le64(v)) == NT_MREF(get_le64(fn)) && v[64] == fn[64] && v[65] == fn[65] && !memcmp(v + 66, fn + 66, 2 * (size_t)fn[64]))
            return a;
    }
    return 0;
}

static int dir_is_empty(struct nt_fs *fs, uint64_t ino)
{
    char *b = kmalloc(VFS_NAME_MAX + 1);
    uint64_t c = 0, r;
    int kind;
    if (!b) return -ENOMEM;
    int rc = nt_readdir(fs, ino, &c, b, VFS_NAME_MAX + 1, &r, &kind);
    kmfree(b);
    return rc < 0 ? rc : rc == 0;
}

/* name fn (as stored) of file mref leaves folder dir; the last name takes the file along */
static int unlink_entry(struct nt_fs *fs, uint64_t dir, uint64_t mref, const uint8_t *fn, int is_rmdir)
{
    uint64_t ino = NT_MREF(mref);
    int rc;
    if (ino < NT_FIRST_FREE) return -EPERM;
    struct nt_node *n = nt_node_get(fs, ino, &rc);
    if (!n) return rc;
    if (n->kind == NK_DIR && !is_rmdir) return -EISDIR;
    if (n->kind != NK_DIR && is_rmdir) return -ENOTDIR;
    int last = n->nlink <= 1;                          /* nlink counts the names that are not DOS names */
    int has_list = n->has_list, reparse = n->reparse != 0;
    if (n->kind == NK_DIR && (rc = dir_is_empty(fs, ino)) != 1) return rc < 0 ? rc : -ENOTEMPTY;
    if (has_list && !last) return -EOPNOTSUPP;
    if (reparse && last) return -EOPNOTSUPP;           /* its entry in $Extend\$Reparse is not changed here */
    uint8_t *r = kmalloc(fs->rec), pair[66 + 2 * NT_NAME_MAX];
    if (!r) return -ENOMEM;
    rc = nt_rec_get(fs, ino, r);
    if (!rc && last && rec_find(fs, r, AT_OBJID, 0, 0)) rc = -EOPNOTSUPP;      /* its entry in $Extend\$ObjId stays */
    int np = 0;
    if (!rc) rc = np = name_pair(fs, ino, r, dir, fn, pair);
    if (rc > 0) rc = 0;
    if (!rc) rc = ix_remove(fs, dir, (const uint16_t *)(fn + 66), fn[64], mref);
    if (!rc && np) rc = ix_remove(fs, dir, (const uint16_t *)(pair + 66), pair[64], mref);
    if (!rc) rc = nt_rec_get(fs, ino, r);
    if (!rc && !last) {
        uint8_t *a = fname_attr(fs, r, fn);
        int gone = 0;
        if (a) { rec_remove(fs, r, a); gone++; }
        if (np && (a = fname_attr(fs, r, pair))) { rec_remove(fs, r, a); gone++; }
        uint16_t links = get_le16(r + 18);
        put_le16(r + 18, (uint16_t)(links > gone ? links - gone : 1));
        rc = std_touch(fs, r, 0);
        if (!rc) rc = rec_put(fs, ino, r);
        if (!rc) dup_mark(fs, ino);
    } else if (!rc) rc = free_file(fs, ino, r);
    kmfree(r);
    if (!rc) touch_dir(fs, dir);
    return rc;
}

int nt_unlink(struct nt_fs *fs, uint64_t dir, const char *name, size_t nl, int is_rmdir)
{
    if (fs->rdonly) return -EROFS;
    uint8_t fn[66 + 2 * NT_NAME_MAX];
    uint64_t mref;
    dup_flush(fs);
    int rc = name_find(fs, dir, name, nl, &mref, fn);
    if (!rc) rc = unlink_entry(fs, dir, mref, fn, is_rmdir);
    return rc;
}

int nt_rename(struct nt_fs *fs, uint64_t sdir, const char *sn, size_t sl, uint64_t ddir, const char *dn, size_t dl)
{
    if (fs->rdonly) return -EROFS;
    uint8_t *sfn = kmalloc(3 * (66 + 2 * NT_NAME_MAX) + 2 * (NT_NAME_MAX + 1)), *dfn = sfn + 66 + 2 * NT_NAME_MAX, *pair = dfn + 66 + 2 * NT_NAME_MAX;
    uint16_t *key = (uint16_t *)(pair + 66 + 2 * NT_NAME_MAX);
    if (!sfn) return -ENOMEM;
    uint64_t smref, dmref;
    dup_flush(fs);
    int rc = name_find(fs, sdir, sn, sl, &smref, sfn), kl = 0;
    uint64_t sino = NT_MREF(smref);
    if (!rc && sino < NT_FIRST_FREE) rc = -EPERM;
    if (!rc) rc = kl = name16(dn, dl, key);
    if (rc > 0) rc = 0;
    struct nt_node *n = 0;
    if (!rc) n = nt_node_get(fs, sino, &rc);
    int is_dir = n && n->kind == NK_DIR;
    if (!rc && n->has_list) rc = -EOPNOTSUPP;
    if (!rc && sdir == ddir && kl == sfn[64] && !memcmp(key, sfn + 66, 2 * (size_t)kl)) { kmfree(sfn); return 0; }
    if (!rc) rc = ix_check(fs, sdir);                  /* both folders can be changed, before anything is */
    if (!rc && ddir != sdir) rc = ix_check(fs, ddir);
    if (!rc) {
        int f = ix_find_ci(fs, ddir, key, kl, &dmref, dfn);
        if (f == 0) {
            if (NT_MREF(dmref) == sino) {
                /* the same file: a new case of this very name goes on below; another of its names: nothing to do */
                if (!(sdir == ddir && dfn[64] == sfn[64] && dfn[65] == sfn[65] && !memcmp(dfn + 66, sfn + 66, 2 * (size_t)sfn[64]))) {
                    kmfree(sfn);
                    return 0;
                }
            } else {
                struct nt_node *dnode = nt_node_get(fs, NT_MREF(dmref), &rc);
                if (dnode) {
                    int ddir_kind = dnode->kind == NK_DIR;
                    if (is_dir && !ddir_kind) rc = -ENOTDIR;
                    else if (!is_dir && ddir_kind) rc = -EISDIR;
                    else rc = unlink_entry(fs, ddir, dmref, dfn, ddir_kind);
                }
            }
        } else if (f != -ENOENT) rc = f;
    }
    if (!rc && is_dir) {                               /* not into itself */
        uint64_t d = ddir;
        for (int i = 0; d != NT_ROOT && i < 4096; i++) {
            if (d == sino) { rc = -EINVAL; break; }
            struct nt_node *pn = nt_node_get(fs, d, &rc);
            if (!pn) break;
            d = pn->parent;
        }
    }
    uint8_t *r = kmalloc(2 * (size_t)fs->rec), *dr = r ? r + fs->rec : 0, *h = 0, *a;
    if (!rc && !r) rc = -ENOMEM;
    if (!rc) rc = nt_rec_get(fs, sino, r);
    if (!rc) rc = nt_rec_get(fs, ddir, dr);
    int np = 0;
    if (!rc) rc = np = name_pair(fs, sino, r, sdir, sfn, pair);
    if (rc > 0) rc = 0;
    uint8_t fn[66 + 2 * NT_NAME_MAX], dup[52];
    uint32_t fnlen = 0;
    int moved = 0;
    if (!rc) rc = dup_of(fs, r, dup);
    if (!rc) {
        int64_t now = nt_now();
        put_le64(dup + 16, (uint64_t)now);
        fnlen = fn_make(fn, ddir | (uint64_t)get_le16(dr + 16) << 48, dup, get_le64(dup + 32), get_le64(dup + 40),
                        get_le32(dup + 48), get_le32(sfn + 60), key, kl, NS_POSIX);
        int gone = 0;
        if ((a = fname_attr(fs, r, sfn))) { rec_remove(fs, r, a); gone++; }
        if (np && (a = fname_attr(fs, r, pair))) { rec_remove(fs, r, a); gone++; }
        if (!(h = kmalloc(24 + fnlen + 8))) rc = -ENOMEM;
        uint32_t hl = h ? res_make(h, AT_FNAME, 0, 0, fn, fnlen, 1) : 0;
        if (!rc && !rec_insert(fs, r, h, hl)) {
            /* no room: resident data moves out to clusters first */
            uint8_t *d = rec_find(fs, r, AT_DATA, 0, 0);
            if (d && !d[8] && get_le32(d + 16)) { rc = res_to_nonres(fs, r, &d, get_le32(d + 16)); moved = !rc; }
            else rc = -ENOSPC;
            if (!rc && !rec_insert(fs, r, h, hl)) rc = -ENOSPC;
        }
        if (!rc) {
            uint16_t links = get_le16(r + 18);
            put_le16(r + 18, (uint16_t)(links - gone + 1 ? links - gone + 1 : 1));
            rc = std_touch(fs, r, 0);
        }
    }
    if (!rc) rc = ix_insert(fs, ddir, fn, fnlen, smref);
    if (rc && moved && (a = rec_find(fs, r, AT_DATA, 0, 0)) && a[8]) attr_free_clusters(fs, a);  /* r is not written */
    if (!rc) rc = rec_put(fs, sino, r);
    if (!rc) rc = ix_remove(fs, sdir, (const uint16_t *)(sfn + 66), sfn[64], smref);
    if (!rc && np) rc = ix_remove(fs, sdir, (const uint16_t *)(pair + 66), pair[64], smref);
    if (!rc) {
        touch_dir(fs, sdir);
        if (ddir != sdir) touch_dir(fs, ddir);
        dup_mark(fs, sino);
    }
    kmfree(h);
    kmfree(r);
    kmfree(sfn);
    return rc;
}

/* ------------------------------------------------------------- times, the read-only flag */
static int std_edit(struct nt_fs *fs, uint64_t ino, int64_t mtime, int ro)
{
    if (ino < NT_FIRST_FREE && ino != NT_ROOT) return -EPERM;
    uint8_t *r = kmalloc(fs->rec), *s;
    if (!r) return -ENOMEM;
    int rc = nt_rec_get(fs, ino, r);
    uint32_t vl;
    uint8_t *v = 0;
    if (!rc && (!(s = rec_find(fs, r, AT_STD, 0, 0)) || !(v = (uint8_t *)res_val(s, &vl)) || vl < 48)) rc = -EIO;
    if (!rc) {
        if (ro < 0) put_le64(v + 8, (uint64_t)mtime);
        else if (!(get_le16(r + 22) & RF_DIR))
            put_le32(v + 32, ro ? get_le32(v + 32) | FA_READONLY : get_le32(v + 32) & ~(uint32_t)FA_READONLY);
        put_le64(v + 16, (uint64_t)nt_now());
        rc = rec_put(fs, ino, r);
    }
    if (!rc) dup_mark(fs, ino);
    kmfree(r);
    return rc;
}

int nt_set_mtime(struct nt_fs *fs, uint64_t ino, int64_t unix_s)
{
    if (fs->rdonly) return -EROFS;
    return std_edit(fs, ino, nt_from_unix(unix_s), -1);
}

int nt_set_readonly(struct nt_fs *fs, uint64_t ino, int ro)
{
    if (fs->rdonly) return -EROFS;
    return std_edit(fs, ino, 0, ro ? 1 : 0);
}

/* ------------------------------------------------------------- the volume */
static int vol_flags(struct nt_fs *fs, uint16_t flags)
{
    uint8_t *r = kmalloc(fs->rec), *a;
    if (!r) return -ENOMEM;
    int rc = nt_rec_get(fs, NT_VOLUME, r);
    uint32_t vl;
    uint8_t *v = 0;
    if (!rc && (!(a = rec_find(fs, r, AT_VINFO, 0, 0)) || !(v = (uint8_t *)res_val(a, &vl)) || vl < 12)) rc = -EIO;
    if (!rc) {
        put_le16(v + 10, flags);
        rc = rec_put(fs, NT_VOLUME, r);
    }
    kmfree(r);
    return rc;
}

/* $LogFile emptied (all 0xFF, as ntfs-3g leaves it; Windows starts a new log): only on a clean volume */
static int log_empty(struct nt_fs *fs)
{
    struct nt_attr a;
    int rc = nt_attr_get(fs, NT_LOGFILE, AT_DATA, 0, 0, &a);
    if (rc) return rc;
    uint8_t *p = kmalloc(8192);
    if (!p) rc = -ENOMEM;
    if (!rc && (!a.nonres || a.size < 8192 || a.init != a.size)) rc = -EIO;
    int empty = 0;
    if (!rc && !(rc = nt_attr_read(fs, &a, 0, p, 8192))) {
        uint32_t k = 0;
        while (k < 8192 && p[k] == 0xFF) k++;
        empty = k == 8192;
    }
    if (!rc && !empty) rc = runs_write(fs, &a.runs, 0, 0, (size_t)a.size, 0xFF);
    kmfree(p);
    nt_attr_free(&a);
    return rc;
}

int nt_mount_rw(struct nt_fs *fs)
{
    if (fs->ver_major != 3 || fs->ver_minor < 1 || fs->dirty || fs->hibernated || fs->log_unclean) return -EROFS;
    struct nt_attr a;
    int rc = nt_attr_get(fs, NT_MFTMIRR, AT_DATA, 0, 0, &a);
    if (!rc && (!a.nonres || a.size < (uint64_t)fs->mirr_recs * fs->rec || !fs->mirr_recs)) rc = -EIO;
    if (!rc) { fs->mirr = a.runs; memset(&a.runs, 0, sizeof a.runs); }
    nt_attr_free(&a);
    if (!rc) rc = nt_attr_get(fs, NT_BITMAP, AT_DATA, 0, 0, &a);
    if (!rc && (!a.nonres || a.size < (fs->nclus + 7) / 8 || a.init != a.size)) rc = -EIO;
    if (!rc) { fs->bmruns = a.runs; fs->bm_bytes = a.size; memset(&a.runs, 0, sizeof a.runs); }
    nt_attr_free(&a);
    if (!rc) rc = nt_attr_get(fs, NT_MFT, AT_BITMAP, 0, 0, &fs->mftbm);
    if (!rc && fs->mftbm.nonres && fs->mftbm.init != fs->mftbm.size) rc = -EIO;
    if (!rc && !(fs->bm_buf = kmalloc(NT_BMW))) rc = -ENOMEM;
    fs->bm_at = ~0ull;
    fs->bm_dirty = 0;
    fs->ndup = 0;
    fs->mft_hint = NT_FIRST_FREE;
    uint64_t fr;
    if (!rc) rc = nt_count_free(fs, &fr);
    if (!rc) rc = log_empty(fs);
    if (!rc) rc = vol_flags(fs, (uint16_t)(fs->vflags | VF_DIRTY));
    if (!rc) rc = blk_flush(fs->dev);
    if (rc) klog(KLOG_ERR, "ntfs: marking the volume for changes failed: %s", kstrerror(rc));
    return rc;
}

int nt_sync(struct nt_fs *fs)
{
    if (fs->rdonly) return 0;
    int rc = dup_flush(fs);
    int rc2 = bm_flush(fs);
    int rc3 = blk_flush(fs->dev);
    return rc ? rc : rc2 ? rc2 : rc3;
}

int nt_unmount_rw(struct nt_fs *fs)
{
    int rc = nt_sync(fs);
    if (!rc && !fs->errors) rc = vol_flags(fs, (uint16_t)(fs->vflags & ~VF_DIRTY));
    else if (!rc) rc = -EIO;
    int rc2 = blk_flush(fs->dev);
    if (fs->errors) klog(KLOG_ERR, "ntfs: %u writes failed: the volume stays marked dirty (Windows checks it)", fs->errors);
    return rc ? rc : rc2;
}
