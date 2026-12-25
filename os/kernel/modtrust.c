/* modtrust.c -- the module loader's trust check in the kernel
 * (module.c: upd_module_trusted).  The updater runs in ring 3 now
 * (dv-software); a module still loads only when its SHA-256 is in the
 * installed build's signed manifest, so the kernel keeps update.c's manifest
 * parser, the feed's public key and the signature check: update.c built with
 * UPD_TRUST_ONLY (everything else in it is dv-software's). */
#define UPD_TRUST_ONLY 1
static int own_lists(const char *path, const char *hex);
#include "update.c"
#include "recovery.h"
#include "bootslot.h"
#include "bootinfo.h"
#include "handover.h"

/* the second list (apps/keeper/own.h): the owner's own builds of add-ons and live patches of the core, put on it
 * by update.ko for DeviBuilder's keeper after a click.  Asked only when no signed list has the file.  Read anew each time: a load is
 * rare.  linux.ko lets no program change the file.  An entry of a set on trial counts only in the start that it was tried in, so an
 * add-on that hangs the computer is not loaded by the next one. */
#define OWN_LIST "/var/lib/devios/own/allowed"
struct own_ent { uint32_t size, kind, set, start; uint8_t sha[32]; char path[144]; };      /* struct own_allow */
static int own_try(void)                          /* this core is on its one try */
{
    const volatile struct bootinfo *b = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    return !handover_active() && b->magic == BOOTINFO_MAGIC && (b->flags & BI_SLOT) && (b->flags & BI_DISKBOOT) && b->slot_boot == BOOTSLOT_BOOT_TRY;
}
static int own_lists(const char *path, const char *hex)
{
    void *d = 0;
    size_t n = 0;
    int ok = 0;
    uint8_t h[32];
    char x[65];
    if (recovery_safe() || recovery_wanted() || vfs_read_all(OWN_LIST, &d, &n, 1u << 20)) return 0;
    const uint8_t *b = d;
    uint32_t k = n >= 40 ? get_le32(b + 4) : 0;
    if (k && get_le32(b) == 0x314C4F44u && n == 40 + (size_t)k * sizeof(struct own_ent)) {
        sha256(b + 40, n - 40, h);
        for (uint32_t i = 0; !memcmp(h, b + 8, 32) && i < k && !ok; i++) {
            const struct own_ent *e = (const struct own_ent *)(const void *)(b + 40) + i;
            hex32(e->sha, x);
            if (strncmp(e->path, path, sizeof e->path) || strcmp(x, hex)) continue;
            int64_t now = clock_time(), at = e->start;
            ok = !at || (at == 1 ? own_try() : at <= now + 1 && at >= now - (int64_t)(clock_ms() / 1000));
        }
    }
    kmfree(d);
    if (ok) klog(KLOG_NOTICE, "update: %s is the owner's own (the second list has it)", path);
    return ok;
}
int upd_is_hex64(const char *s) { return is_hex64(s); }
/* the installed manifest changed (devupd.c: after an update, a module or a live patch): read it again */
void upd_trust_reset_core(void) { trust_reset(); }
