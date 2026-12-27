/* once.c -- part of main.c: "restart into Windows once" (kernel/bootonce.h).  DeviOS's `restart-to windows` left a request in
 * the boot area; here it is answered, the answer written over it, and with a yes Windows Boot Manager is started from the EFI
 * partition this program was started from.  When that ends or cannot be started, DeviOS starts as ever. */

/* the request is for this start: 0, or why not */
static const char *once_why(const struct bootonce *o, const struct efi_loaded_image *li)
{
    static const struct efi_guid gv = GUID_GLOBAL_VAR, fg = GUID_SIMPLE_FS;
    static const char16 cur[] = u"BootCurrent", order[] = u"BootOrder", mgr[] = u"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
    struct efi_runtime_services *rt = st->runtime;
    uint16_t now = 0, first[64];
    uint64_t n = sizeof now;
    uint32_t attr;
    struct efi_time t;
    if (o->target != BOOTONCE_WINDOWS) return "it asks for something this devios.efi does not know";
    if (!rt || rt->get_variable(cur, &gv, &attr, &n, &now) || n != 2) return "the firmware does not say which entry started this";
    n = sizeof first;
    if (rt->get_variable(order, &gv, &attr, &n, first) || n < 2) return "the firmware has no BootOrder";
    if (first[0] != now) return "DeviOS was chosen for this start (it is not the firmware's first entry)";
    if (o->rtc_ok && !rt->get_time(&t, 0) && t.year >= 2000 && t.month >= 1 && t.month <= 12) {
        int64_t age = bootonce_secs(t.year, t.month, t.day, t.hour, t.minute, t.second) -
                      bootonce_secs(o->year, o->month, o->day, o->hour, o->minute, o->second);
        if (age < -120 || age > BOOTONCE_MAX_S) return "the request is older than 30 minutes";
    }
    struct efi_simple_fs *fs = 0;
    struct efi_file *root = 0, *f = 0;
    if (!li || bs->handle_protocol(li->device, &fg, (void **)&fs) || !fs || fs->open_volume(fs, &root) || !root) return "the EFI partition cannot be read";
    if (root->open(root, &f, mgr, 1, 0) || !f) { root->close(root); return "there is no Windows Boot Manager (\\EFI\\Microsoft\\Boot\\bootmgfw.efi) beside devios.efi"; }
    f->close(f);
    root->close(root);
    return 0;
}

/* Windows Boot Manager by its device path (its own partition's path and the file), so it finds its BCD as when the firmware starts it */
static const char *once_go(efi_handle image, const struct efi_loaded_image *li)
{
    static const char16 mgr[] = u"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
    static uint8_t path[1024];
    const uint8_t *p = dev_path(li->device);
    uint32_t at = 0, fl = 4 + sizeof mgr;
    efi_handle h = 0;
    for (int i = 0; p && i < 32 && p[0] != 0x7F; i++) {
        uint32_t l = node_len(p);
        if (l < 4 || at + l + fl + 4 > sizeof path) return "the EFI partition's device path cannot be read";
        memcpy(path + at, p, l);
        at += l;
        p += l;
    }
    if (!at) return "the EFI partition has no device path";
    path[at] = 4; path[at + 1] = 4; path[at + 2] = (uint8_t)fl; path[at + 3] = (uint8_t)(fl >> 8);      /* media, file path */
    memcpy(path + at + 4, mgr, sizeof mgr);
    at += fl;
    path[at] = 0x7F; path[at + 1] = 0xFF; path[at + 2] = 4; path[at + 3] = 0;
    say("Windows Boot Manager, once\n");
    tr_flush();
    if (bs->load_image(0, image, path, 0, 0, &h) || !h) return "the firmware did not load Windows Boot Manager";
    bs->start_image(h, 0, 0);
    return "Windows Boot Manager came back";
}

/* the request in the boot area of the drive that was found (disk, base): answered, and maybe followed */
static void once(efi_handle image, const struct efi_loaded_image *li)
{
    struct bootonce *o = (struct bootonce *)b->sect;
    const char *why;
    if (!disk || disk->media->read_only || disk_read(disk, base + BOOTONCE_LBA, 1, b->sect) || !bootonce_ok(o, b->bi.disk_sig) || o->state != BOOTONCE_ASKED) return;
    why = once_why(o, li);
    o->state = why ? BOOTONCE_NOT : BOOTONCE_WENT;
    memset(o->why, 0, sizeof o->why);
    for (uint32_t i = 0; why && why[i] && i + 1 < sizeof o->why; i++) o->why[i] = why[i];
    o->check = 0;
    o->check = 0u - bootonce_sum(o);
    /* the answer first: a Windows that does not come back must not find the request again at the next start */
    if (disk->write(disk, disk->media->id, base + BOOTONCE_LBA, 512, b->sect) || disk->flush(disk) ||
        disk_read(disk, base + BOOTONCE_LBA, 1, b->sect) || !bootonce_ok(o, b->bi.disk_sig) || o->state == BOOTONCE_ASKED) {
        say("Windows once: the request cannot be answered on the drive, so it is not followed\n");
        return;
    }
    if (why) { say("Windows once: not now: %s\n", why); return; }
    why = once_go(image, li);
    say("Windows once: %s; DeviOS starts\n", why);
    if (!disk_read(disk, base + BOOTONCE_LBA, 1, b->sect) && bootonce_ok(o, b->bi.disk_sig)) {
        o->state = BOOTONCE_NOT;
        for (uint32_t i = 0; why[i] && i + 1 < sizeof o->why; i++) o->why[i] = why[i];
        o->check = 0;
        o->check = 0u - bootonce_sum(o);
        disk->write(disk, disk->media->id, base + BOOTONCE_LBA, 512, b->sect);
        disk->flush(disk);
    }
}
