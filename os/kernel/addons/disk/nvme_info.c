/* nvme_info.c -- part of nvme.c: the command nvmeinfo (modcmd.h).
 *
 *   nvmeinfo                     the drives, their health, what this start did with them
 *   nvmeinfo test [DISK] [SECS]  the reading test: for the first try on a real drive.  IT WRITES NOTHING, and shows it
 *                                with the drive's own count of write commands, before and after.
 *   nvmeinfo fault main|maindead|mainfull|mainstuck|mainbeats  the main loop itself reads: the answer is lost, all are, all are and the queue is full, a wait without an end, one that beats for ever
 *   nvmeinfo fault lose|dead|gone    QEMU's drive only, with blk.faults=1 on the fw_cfg command line
 *   nvmeinfo efi [install | back]    devios.efi on the EFI partition this start came from (nvme_esp.c): what is there; the release's
 *                                    /boot/devios.efi onto it (the one before stays as devios.efi.old); the one before back */

static uint64_t t_seed = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    t_seed ^= t_seed << 13; t_seed ^= t_seed >> 7; t_seed ^= t_seed << 17;
    return t_seed;
}

struct smart { uint64_t rd_units, wr_units, rd_cmds, wr_cmds, unsafe, media; int temp, spare, used, warn; };
static int smart_get(struct nvc *c, struct smart *s)
{
    kmutex_lock(&c->rmx);
    int rc = c->state == ST_LIVE ? health(c) : -EIO;
    const uint8_t *b = c->idbuf;
    s->warn = b[0]; s->temp = (int)get_le16(b + 1) - 273; s->spare = b[3]; s->used = b[5];
    s->rd_units = get_le64(b + 32); s->wr_units = get_le64(b + 48);
    s->rd_cmds = get_le64(b + 64); s->wr_cmds = get_le64(b + 80);
    s->unsafe = get_le64(b + 144); s->media = get_le64(b + 160);
    kmutex_unlock(&c->rmx);
    return rc;
}

static void show(struct nvc *c)
{
    static const char *const st[] = { "starting", "working", "being reset", "given up" };
    struct smart s;
    p_printf("nvme%d: \"%s\", firmware %s, %04x:%04x, NVMe %u.%u: %s\n", c->no, c->model, c->fw, c->pd->vendor, c->pd->device,
             c->vs >> 16, c->vs >> 8 & 0xFF, st[c->state]);
    if (c->state == ST_INIT) return;
    for (int i = 0; i < MAXNS; i++) {
        blk_dev *d = &c->ns[i].dev;
        if (c->ns[i].reg) p_printf("  %s: %llu MB, sectors of %u bytes, %s\n", d->name, (unsigned long long)(d->sectors / 2000),
                                   512u << c->ns[i].shift, d->flags & BLK_WRITABLE ? "WRITING IS ALLOWED" : "only read");
    }
    p_printf("  %u KB a command, %d commands at once, %s, ready in %u ms%s\n", c->maxb / 1024, c->io.depth - 1,
             c->irq ? "interrupts" : "polled", c->start_ms, c->hmpre ? ", no memory of its own" : "");
    p_printf("  the main loop itself waited for %u reads or writes, %u ms in all\n", c->by_main, c->by_main_ms);
    p_printf("  this start: %llu commands, %llu MB read, %llu MB written, %llu errors, %llu resets\n", (unsigned long long)c->cmds,
             (unsigned long long)(c->rbytes / 1000000), (unsigned long long)(c->wbytes / 1000000), (unsigned long long)c->errors,
             (unsigned long long)c->resets);
    if (c->state == ST_LIVE && !smart_get(c, &s))
        p_printf("  its health: %d C, %d%% worn, %d%% spare, %llu damaged places, warnings %02x; in its life %llu GB read, %llu GB written, "
                 "%llu power cuts\n", s.temp, s.used, s.spare, (unsigned long long)s.media, s.warn,
                 (unsigned long long)(s.rd_units * 512 / 1000000), (unsigned long long)(s.wr_units * 512 / 1000000), (unsigned long long)s.unsafe);
}

/* ------------------------------------------------------------ the reading test */
static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) { crc ^= *p++; for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0); }
    return ~crc;
}

/* a partition table (GPT) checks itself: what was read is what the drive holds.  1 good, 0 none there, -1 wrong */
static int gpt_good(blk_dev *d, uint64_t at, uint32_t u, uint8_t *b, uint64_t *other)
{
    uint8_t h[512];
    if (blk_read(d, at, 1, h)) return -1;
    if (memcmp(h, "EFI PART", 8)) return 0;
    uint32_t hs = get_le32(h + 12), crc = get_le32(h + 16), n = get_le32(h + 80), es = get_le32(h + 84);
    uint64_t arr = get_le64(h + 72) * u;
    *other = get_le64(h + 32) * u;
    if (hs < 92 || hs > 512 || n > 1024 || es != 128) return -1;
    memset(h + 16, 0, 4);
    if (crc32_of(0, h, hs) != crc) return -1;
    if (blk_read(d, arr, (n * es + 511) / 512, b)) return -1;
    return crc32_of(0, b, (size_t)n * es) == get_le32(h + 88) ? 1 : -1;
}

struct treader { blk_dev *d; uint32_t sect; uint64_t end_us, seed, n, us; int rc; volatile int done; };
static void t_reader(void *arg)
{
    struct treader *t = arg;
    uint8_t *b = kmalloc(t->sect * 512u);
    uint64_t x = t->seed, t0 = clock_us();
    if (!b) t->rc = -ENOMEM;
    while (b && !t->rc && clock_us() < t->end_us) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        t->rc = blk_read(t->d, (x % (t->d->sectors - t->sect)) & ~7ull, t->sect, b);
        t->n++;
    }
    t->us = clock_us() - t0;
    kmfree(b);
    t->done = 1;
}

/* many tasks at once read random places for secs; prints how fast.  0 or the error */
static int t_speed(struct nvc *c, blk_dev *d, int tasks, uint32_t sect, uint32_t ms)
{
    struct treader *t = kzalloc(sizeof *t * (size_t)tasks);
    uint64_t n = 0, us = 1;
    int rc = 0;
    if (!t) return -ENOMEM;
    for (int i = 0; i < tasks; i++) {
        t[i].d = d; t[i].sect = sect; t[i].seed = rnd() | 1; t[i].end_us = clock_us() + ms * 1000ull;
        if (mod_task_spawn(c->self, "nvmetest", t_reader, &t[i], 0) < 0) { t[i].done = 1; t[i].rc = -ENOMEM; }
    }
    for (int i = 0; i < tasks; i++) {
        while (!t[i].done) task_sleep_ms(2);
        n += t[i].n;
        if (t[i].us > us) us = t[i].us;
        if (t[i].rc) rc = t[i].rc;
    }
    kmfree(t);
    p_printf("  %2d at once, %4u KB each: %6llu a second, %5llu MB/s%s%s\n", tasks, sect / 2, (unsigned long long)(n * 1000000 / us),
             (unsigned long long)(n * sect * 512 / us), rc ? ": " : "", rc ? kstrerror(rc) : "");
    return rc;
}

#define T_SECT 2048u                 /* 1 MiB */
#define T_ROOM 8192u                 /* around it: shows a command that wrote too far */
/* the same MiB once in one piece and once in small ones, into buffers that lie awkwardly.  0 the same */
static int t_compare(blk_dev *d, uint64_t lba, uint8_t *a, uint8_t *b, int *data)
{
    static const uint16_t piece[] = { 1, 8, 3, 128, 7, 64, 129, 255, 16, 2, 1000, 9 };
    static const uint16_t off[] = { 0, 4, 1, 512, 2048, 3, 4092, 8, 4095, 1024 };
    memset(a, 0xA5, T_SECT * 512 + 2 * T_ROOM);
    int rc = blk_read(d, lba, T_SECT, a + T_ROOM);
    if (rc) return rc;
    for (uint32_t i = 0; i < T_ROOM; i++) if (a[i] != 0xA5 || a[T_ROOM + T_SECT * 512 + i] != 0xA5) return -EFAULT;
    for (uint32_t i = 0; i < T_SECT * 512; i += 64) if (a[T_ROOM + i]) { *data = 1; break; }
    uint32_t at = 0;
    for (uint32_t i = (uint32_t)rnd() & 0xFF; at < T_SECT; i++) {
        uint32_t n = piece[i % KARRAY_SIZE(piece)], o = off[i % KARRAY_SIZE(off)];
        if (n > T_SECT - at) n = T_SECT - at;
        memset(b, 0x5A, 4096 + n * 512 + 4096);
        if ((rc = blk_read(d, lba + at, n, b + o))) return rc;
        if (memcmp(b + o, a + T_ROOM + at * 512, n * 512)) return -EILSEQ;
        for (uint32_t k = 0; k < o; k++) if (b[k] != 0x5A) return -EFAULT;
        for (uint32_t k = 0; k < 64; k++) if (b[o + n * 512 + k] != 0x5A) return -EFAULT;
        at += n;
    }
    return 0;
}

static int t_say(int *bad, int good, const char *what, const char *more)
{
    p_printf("  %-4s %s%s%s\n", good ? "ok" : "BAD", what, more && more[0] ? ": " : "", more ? more : "");
    if (!good) ++*bad;
    return good;
}

static int test(const char *name, uint32_t secs)
{
    struct nvc *c = 0;
    blk_dev *d = 0;
    for (int i = 0; i < MAXC && !d; i++)
        for (int k = 0; ctrl[i] && k < MAXNS && !d; k++) {
            blk_dev *x = &ctrl[i]->ns[k].dev;
            if (ctrl[i]->ns[k].reg && (!name || !strcmp(name, x->name))) { d = x; c = ctrl[i]; }
        }
    if (!d) { p_printf("nvmeinfo: no such NVMe disk\n"); return 1; }
    if (d->sectors < 4 * T_SECT) { p_printf("nvmeinfo: %s is too small for the test\n", d->name); return 1; }
    struct smart s0, s1;
    uint8_t *a = kmalloc(T_SECT * 512 + 2 * T_ROOM), *b = kmalloc(T_SECT * 512 + 2 * T_ROOM);
    char t[160];
    int bad = 0, rc, places = 0, data = 0;
    uint64_t e0 = c->errors, r0 = c->resets, w0 = c->wbytes;
    if (!a || !b) { kmfree(a); kmfree(b); return 1; }
    t_seed ^= clock_ns();
    p_printf("%s \"%s\": the reading test (nothing is written)\n", d->name, d->model);
    int h0 = smart_get(c, &s0);
    t_say(&bad, !(d->flags & BLK_WRITABLE), "the drive is locked against writing", 0);

    /* 1. the ends */
    rc = blk_read(d, d->sectors - 1, 1, a);
    t_say(&bad, !rc, "the last sector", rc ? kstrerror(rc) : 0);
    t_say(&bad, blk_read(d, d->sectors, 1, a) == -EINVAL && blk_read(d, d->sectors - 1, 2, a) == -EINVAL, "nothing past the end", 0);
    /* 2. a partition table checks itself, at both ends of the drive */
    uint32_t u = 1u << ((struct nvns *)d->drv)->shift;
    uint64_t other = 0, back = 0;
    int g = gpt_good(d, u, u, b, &other);
    if (!g) p_printf("  -    no GPT partition table to check\n");
    else {
        t_say(&bad, g > 0, "the partition table's checksums", 0);
        g = g > 0 && other < d->sectors ? gpt_good(d, other, u, b, &back) : -1;
        t_say(&bad, g > 0 && back == u, "its copy at the end of the drive", 0);
    }
    /* 3. the same places read in two ways */
    uint64_t end = clock_ms() + secs * 1000ull;
    rc = 0;
    for (; places < 400 && !rc && !p_signal_pending() && (places < 8 || clock_ms() < end); places++) {
        uint64_t lba = places == 0 ? 0 : places == 1 ? d->sectors - T_SECT : rnd() % (d->sectors - T_SECT);
        int nz = 0;
        if (places % 4 != 3) lba &= ~7ull;                       /* every fourth starts at an odd sector */
        rc = t_compare(d, lba, a, b, &nz);
        data += nz;
        if (rc) ksnprintf(t, sizeof t, "at sector %llu: %s", (unsigned long long)lba, rc == -EILSEQ ? "two reads differ" :
                          rc == -EFAULT ? "a read wrote past its buffer" : kstrerror(rc));
    }
    if (!rc) ksnprintf(t, sizeof t, "%d MB, %d of them not empty", places, data);
    t_say(&bad, !rc, "read in one piece and in small ones", t);
    /* 4. speed */
    if (!bad && !p_signal_pending()) {
        uint32_t ms = secs * 250;
        uint64_t t0 = clock_us(), lba = (d->sectors / 3) & ~7ull, n = 0;
        for (; !rc && clock_us() - t0 < ms * 1000ull; n++, lba += T_SECT) {
            if (lba + T_SECT > d->sectors) lba = 0;
            rc = blk_read(d, lba, T_SECT, a);
        }
        uint64_t us = clock_us() - t0;
        p_printf("  one after the other, 1024 KB each: %llu MB/s\n", (unsigned long long)(n * T_SECT * 512 / (us ? us : 1)));
        t_say(&bad, !rc && !t_speed(c, d, 1, 8, ms) && !t_speed(c, d, 16, 8, ms) && !t_speed(c, d, 4, 2048, ms), "many readers at once", 0);
    }
    /* 5. the drive's own books */
    if (!h0 && !smart_get(c, &s1)) {
        ksnprintf(t, sizeof t, "%llu before, %llu after; read commands %llu, %llu", (unsigned long long)s0.wr_cmds, (unsigned long long)s1.wr_cmds,
                  (unsigned long long)s0.rd_cmds, (unsigned long long)s1.rd_cmds);
        t_say(&bad, s0.wr_cmds == s1.wr_cmds && s0.wr_units == s1.wr_units && s0.media == s1.media, "the drive counted no write", t);
    } else p_printf("  -    the drive does not tell its counts\n");
    ksnprintf(t, sizeof t, "%llu errors, %llu resets", (unsigned long long)(c->errors - e0), (unsigned long long)(c->resets - r0));
    t_say(&bad, c->errors == e0 && c->resets == r0 && c->wbytes == w0, "no trouble", t);
    p_printf("%s: %s\n", d->name, bad ? "THE TEST FAILED" : "all good");
    klog(KLOG_NOTICE, "nvme: reading test of %s: %s (%d MB compared)", d->name, bad ? "FAILED" : "all good", places);
    kmfree(a);
    kmfree(b);
    return bad ? 1 : 0;
}

static int fault_ok(struct nvc *c)
{
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);
    if (n <= 0 || strncmp(c->model, "QEMU", 4)) return 0;
    cl[n] = 0;
    return strstr(cl, "blk.faults=1") != 0;
}

static void t_fill(void *arg)
{
    struct nvc *c = arg;
    uint8_t *b = kmalloc(64u << 20);
    if (b) blk_read(&c->ns[0].dev, 0, 64u << 11, b);
    kmfree(b);
}
/* a read by the main loop, with the desktop on the screen (nvme.c, n_poll) */
static void test_main(struct module *self)
{
    struct nvc *c = ctrl[0];
    int m = t_main;
    static uint8_t b[512];
    if (!c) { t_main = 0; return; }
    if (m == 3) { t_main = 5; c->fault = 2; mod_task_spawn(self, "nvmefill", t_fill, c, 0); return; }
    if (m == 5 && c->io.nfree) return;                    /* not full yet */
    t_main = 0;
    if (m == 4) for (;;) moment(1);
    if (m == 6) for (;;) { debug_heartbeat(); task_main_disk_halt(); }
    if (m < 3) c->fault = m;
    int64_t t0 = now_ms();
    int rc = blk_read(&c->ns[0].dev, 1, 1, b);
    klog(KLOG_NOTICE, "nvme: TEST: the main loop's read: %s after %lld ms", rc ? kstrerror(rc) : "right", (long long)(now_ms() - t0));
}

static int nvmeinfo_main(int argc, char **argv)
{
    int n = 0;
    if (argc >= 2 && !strcmp(argv[1], "test")) {
        uint32_t secs = argc >= 4 ? (uint32_t)kstrtoul(argv[3], 0, 10) : 8;
        const char *d = argc >= 3 ? argv[2] : 0;
        if (d && !strncmp(d, "/dev/", 5)) d += 5;
        return test(d, KCLAMP(secs, 1, 600));
    }
    if (argc == 3 && !strcmp(argv[1], "fault")) {
        int k = !strcmp(argv[2], "main") ? 1 : !strcmp(argv[2], "maindead") ? 2 : !strcmp(argv[2], "mainfull") ? 3 : !strcmp(argv[2], "mainstuck") ? 4 : !strcmp(argv[2], "mainbeats") ? 6 : 0;
        if (k && ctrl[0] && fault_ok(ctrl[0])) { t_main = k; return 0; }
        int f = !strcmp(argv[2], "lose") ? 1 : !strcmp(argv[2], "dead") ? 2 : !strcmp(argv[2], "gone") ? 3 : 0;
        if (!f || !ctrl[0] || !fault_ok(ctrl[0])) { p_printf("nvmeinfo: only on QEMU's drive, with blk.faults=1\n"); return 1; }
        ctrl[0]->fault = f;
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "imglog")) {            /* image-root: the log into DeviOS's image file */
        char note[96] = "";
        int net = argc >= 3 && !strcmp(argv[2], "-n"), i0 = 2 + net;                       /* -n: /proc/netwhy into the log too */
        for (int i = i0, k = 0; i < argc && k < (int)sizeof note - 2; i++) k += ksnprintf(note + k, sizeof note - (size_t)k, "%s%s", k ? " " : "", argv[i]);
        const char *w = img_log(note, net);
        if (w) { p_printf("nvmeinfo: no log written: %s\n", w); return 1; }
        p_printf("the kernel's log is in the image file (sector %u on), %u written in this start\n", IMGLOG_LBA, img_log_seq);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "efi")) return nvmeinfo_efi(argc, argv);
    if (argc != 1) { p_printf("usage: nvmeinfo [test [DISK] [SECONDS]] | imglog [-n] [NOTE] | efi [install | back]\n"); return 2; }
    for (int i = 0; i < MAXC; i++) if (ctrl[i]) { show(ctrl[i]); n++; }
    if (!n) p_printf("no NVMe drive\n");
    return n ? 0 : 1;
}
MODCMD(nvmeinfo, nvmeinfo_main)        /* the program is ring 3: user/sys/addon.c */
