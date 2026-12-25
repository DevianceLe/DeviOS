/* sw_live.h -- an update goes in while the computer runs (sw_live.c). */
#ifndef SW_LIVE_H
#define SW_LIVE_H
#include <stddef.h>
#include "sw.h"

/* The release's live patches of add-ons, one file each: the release tool puts them into the package
 * core-patch */
#define LIVE_PATCHES "/boot/patch"

/* A changed add-on, its new file in place and trusted: its live patch, else a reload.  0: the new version runs (or the
 * loader said it takes it by itself), else the loader's answer: the file waits for the next start.  what: "net r187 ->
 * r188", for the log.  back: an older version came back; patches that made the newer one are taken out again. */
int sw_live_module(const char *path, const char *what, int back);

/* The boot drivers (bootmods.h) that differ in two kernel.bin files: their names, "xfs ahci"; how many, or -1: a file
 * cannot be read or has none */
int sw_live_boot_changed(const char *oldf, const char *newf, char *names, size_t cap);
/* 1: the installed kernel.bin brings the add-on name itself, as a boot driver */
int sw_live_in_boot(const char *name);
/* its package goes now, and after that its file is nobody's: it is loaded while it still can be, so a drive that needs it works until the next start too */
void sw_live_stay(const char *name, const char *path);
/* their live patches; names keeps the ones that wait for the next start: how many.  One that is not loaded does not wait: nothing old of it runs */
int sw_live_boot(char *names, size_t cap);
/* those names in words the owner knows: "xfs ahci ps2" -> "disk and keyboard" */
const char *sw_live_boot_words(const char *names, char *out, size_t cap);

/* The words of an offer: what its restart is about, one or two sentences */
void sw_live_offer_words(const struct sw_offer *o, char *out, size_t cap);
/* the patcher's reason in words the owner can read, for waiting.txt */
void sw_live_plain(const char *why, char *out, size_t cap);
/* why a new core waits for a restart (sw_wait kind 'c', its "what"), a sentence with a blank in front, or "" */
void sw_live_wait_words(const struct sw_wait *w, char *out, size_t cap);
#endif
