/* modtrust.c -- the module loader's trust check in the kernel
 * (module.c: upd_module_trusted).  The updater runs in ring 3 now
 * (dv-software); a module still loads only when its SHA-256 is in the
 * installed build's signed manifest, so the kernel keeps update.c's manifest
 * parser, the feed's public key and the signature check: update.c built with
 * UPD_TRUST_ONLY (everything else in it is dv-software's). */
#define UPD_TRUST_ONLY 1
#include "update.c"
int upd_is_hex64(const char *s) { return is_hex64(s); }
/* the installed manifest changed (devupd.c: after an update, a module or a live patch): read it again */
void upd_trust_reset_core(void) { trust_reset(); }
