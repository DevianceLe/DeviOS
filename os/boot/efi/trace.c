/* trace.c -- part of main.c: what devios.efi did, for a computer whose screen nobody sees.
 *
 * Every line it shows goes into \EFI\DeviOS\start.log on the partition it was started from too, with a few lines that are
 * only for the file (the options, the processor, the picture's modes, the hand-over).  Written through the firmware's own
 * file system at a few moments: after the start's first lines, before it gives up (stop), before Windows once, and just before
 * ExitBootServices, after which nothing can be written.  The file never grows past TR_MAX: the newest TR_KEEP bytes are kept.
 * It is the one file written there; with no room, or a partition that cannot be written, the start goes on as ever.
 *
 * A crash report that DeviOS's kernel left in memory (kernel/crashrec.h: at 4 GiB, kept over a warm restart on most computers)
 * goes into the file at the next start, once. */
#define TR_MAX  65536u
#define TR_KEEP 24576u

static const struct efi_loaded_image *tr_li;
static uint32_t tr_broken;
static char16 tr_name[] = u"\\EFI\\DeviOS\\start.log";
static char tr_old[TR_KEEP];

static struct efi_file *tr_open(int write)
{
    static const struct efi_guid fg = GUID_SIMPLE_FS;
    struct efi_simple_fs *fs = 0;
    struct efi_file *root = 0, *f = 0;
    if (!tr_li || bs->handle_protocol(tr_li->device, &fg, (void **)&fs) || !fs || fs->open_volume(fs, &root) || !root) return 0;
    if (root->open(root, &f, tr_name, write ? 0x8000000000000003ull : 1, 0)) f = 0;          /* read, write, create */
    root->close(root);
    return f;
}

/* the lines so far into the file; nothing when it cannot be written (said once on the screen) */
static void tr_flush(void)
{
    struct efi_file *f;
    uint64_t size = 0, n;
    if (!tr_n || tr_broken) return;
    if (!(f = tr_open(1)) || f->set_position(f, ~0ull) || f->get_position(f, &size)) {
        if (f) f->close(f);
        tr_broken = 1;
        if (st->con_out) st->con_out->output_string(st->con_out, u"(start.log cannot be written)\r\n");
        return;
    }
    if (size + tr_n > TR_MAX) {                         /* the newest TR_KEEP bytes stay, from a line's start */
        uint64_t keep = size < TR_KEEP ? size : TR_KEEP, k = keep, at = 0;
        if (f->set_position(f, size - keep) || f->read(f, &k, tr_old) || k != keep || f->del(f)) { tr_broken = 1; return; }   /* del closes it */
        while (at < keep && tr_old[at] != '\n') at++;
        if (!(f = tr_open(1))) { tr_broken = 1; return; }
        n = 25;
        f->write(f, &n, "(older lines left out)\r\n\n");
        n = keep - at;
        if (at < keep) f->write(f, &n, tr_old + at + 1);
    } else f->set_position(f, size);
    n = tr_n;
    if (f->write(f, &n, tr_buf) || n != tr_n) tr_broken = 1;
    f->flush(f);
    f->close(f);
    tr_n = 0;
}

/* is this text in the file's last 8 KiB? */
static int tr_has(const char *s)
{
    struct efi_file *f = tr_open(0);
    uint64_t size = 0, n;
    uint32_t l = 0;
    int yes = 0;
    while (s[l]) l++;
    if (!f) return 0;
    if (!f->set_position(f, ~0ull) && !f->get_position(f, &size)) {
        n = size < 8192 ? size : 8192;
        if (!f->set_position(f, size - n) && !f->read(f, &n, tr_old))
            for (uint64_t i = 0; i + l <= n && !yes; i++) yes = same(tr_old + i, s, l);
    }
    f->close(f);
    return yes;
}

/* the options as one line of plain characters */
static void tr_options(void)
{
    tr_quiet = 1;
    say("options:");
    if (!opts_n) say(" (none)");
    else { put(' '); for (uint32_t i = 0; i < opts_n; i++) put(opts[i] >= ' ' && opts[i] < 127 ? (char)opts[i] : '?'); }
    say("\n");
    tr_quiet = 0;
}

/* DeviOS's kernel crashed in the start before this one: its report, if memory kept it (kernel/crashrec.h) */
static void tr_crash(void)
{
    const uint8_t *h = (const uint8_t *)0x100000000ull + 4096;
    uint64_t size = sizeof b->map, key, dsize, at = 0x100000000ull;
    uint32_t ver, ok = 0;
    char mark[40];
    if (bs->get_memory_map(&size, b->map, &key, &dsize, &ver)) return;
    for (uint64_t o = 0; o + dsize <= size; o += dsize) {         /* RAM there, and nobody's in particular */
        const struct efi_mem_desc *d = (const struct efi_mem_desc *)(b->map + o);
        if (d->phys <= at && d->phys + (d->pages << 12) >= at + 0x20000 && e820_type(d) == 1) ok = 1;
    }
    if (!ok || !same(h, "DVCRASH1", 8)) return;
    uint32_t len = rd32(h + 8), tcheck = rd32(h + 12), hcheck = rd32(h + 508), v = 2166136261u;
    for (int i = 0; i < 508; i++) { v ^= h[i]; v *= 16777619u; }
    if (v != hcheck || len > 65024) return;
    v = 2166136261u;
    for (uint32_t i = 0; i < len; i++) { v ^= h[512 + i]; v *= 16777619u; }
    if (v != tcheck) return;
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) { mark[i] = hex[hcheck >> (28 - 4 * i) & 15]; mark[8 + i] = hex[tcheck >> (28 - 4 * i) & 15]; }
    mark[16] = 0;
    if (tr_has(mark)) return;
    tr_quiet = 1;
    say("the kernel crashed in a start before this one (report %s, in memory):\n", mark);
    for (uint32_t i = 0; i < len && i < 12288; i++) {
        put(h[512 + i] == '\n' ? '\n' : h[512 + i] >= ' ' && h[512 + i] < 127 ? (char)h[512 + i] : '.');
        if (tr_n > sizeof tr_buf - 512) tr_flush();
    }
    say(len > 12288 ? "\n(the rest left out)\n-- end of the report\n" : "\n-- end of the report\n");
    tr_quiet = 0;
}

/* The kernel's log of the start before, from the area it mirrors it into (kernel/klogmirror.h), when a warm restart kept it; then
 * the area made new for this start.  The area is asked for at its fixed place first: so it is ours before it is read. */
static uint64_t klm_at;
static char klm_buf[32768];
static void tr_klog(uint64_t boot)
{
    uint64_t at = KLM_AT;
    for (int k = 0; k < 2 && !klm_at; k++, at = KLM_AT2)
        if (!bs->allocate_pages(EFI_ALLOC_ADDRESS, EFI_MT_RESERVED, KLM_BYTES / 4096, &at)) klm_at = at;
    if (!klm_at) { trace("kernel log: no room for it at 28 or 30 MB (the firmware has that memory)\n"); return; }
    struct klog_mirror *m = klm_valid((void *)klm_at);
    if (m && m->head) {
        uint32_t n = klm_tail(m, klm_buf, sizeof klm_buf);
        tr_quiet = 1;
        say("the kernel's log of the start before (its last %u of %u bytes; the start's mark %q):\n", n, m->head, m->boot);
        for (uint32_t i = 0; i < n; i++) {
            put(klm_buf[i] == '\n' || (klm_buf[i] >= ' ' && klm_buf[i] < 127) ? klm_buf[i] : '.');
            if (tr_n > sizeof tr_buf - 512) tr_flush();                                  /* more than the buffer holds: into the file as it goes */
        }
        say("\n-- end of that log\n");
        tr_quiet = 0;
    } else trace("kernel log: none from the start before%s\n", m ? " (it wrote nothing)" : "");
    klm_reset((void *)klm_at, boot);
}

/* the start's first lines, written at once: before memory is asked for, before the screen or a drive is touched */
static void tr_begin(const struct efi_loaded_image *li)
{
    struct efi_time t;
    const uint8_t *o = li ? (const uint8_t *)li->options : 0;
    tr_li = li;
    memset(&t, 0, sizeof t);
    if (st->runtime && st->runtime->get_time) st->runtime->get_time(&t, 0);
    trace("\n== devios.efi (made %s %s) starts %u-%u-%u %u:%u:%u, UEFI %x, this program at %q\n", __DATE__, __TIME__, t.year, t.month, t.day,
          t.hour, t.minute, t.second, st->hdr.revision, li ? (uint64_t)li->base : 0);
    trace("options: %u bytes:", li ? li->options_size : 0);
    for (uint32_t i = 0; o && i < li->options_size && i < 48; i++) trace(" %c%c", "0123456789abcdef"[o[i] >> 4], "0123456789abcdef"[o[i] & 15]);
    trace("\n");
    opts_init(li);
    tr_options();
    tr_flush();
    tr_klog((uint64_t)t.year << 40 | (uint64_t)t.month << 32 | (uint64_t)t.day << 24 | (uint64_t)t.hour << 16 | (uint64_t)t.minute << 8 | t.second);
    tr_flush();
}
