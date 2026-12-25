/* ux_cage.h -- chroot into the empty folder and the seccomp filters that may follow it (ux_cage.c), for linux.ko's other files.
 * The mark stands beside the fence's (ux_fence.h): sa[0].flags of a program without a fence.  fork copies it, exec leaves it. */
#ifndef UX_CAGE_H
#define UX_CAGE_H
#define EMPTY_DIR "/var/empty"
struct cage;
#define UCAGE(up) ((up)->sa[0].handler ? 0 : (struct cage *)(uintptr_t)(up)->sa[0].flags)
#define CAGED(t) __builtin_expect(!(t)->up->sa[0].handler && (t)->up->sa[0].flags, 0)
static long cage_call(struct uthread *t, long nr);            /* each call of such a program: NEED = go on, else its answer */
static int  cage_path(char *abs, size_t cap);                 /* at_path */
static void cage_born(struct uproc *up);                      /* a child has the mark now */
static void cage_drop(struct uproc *up);                      /* up_free */
static long cage_chroot(struct uthread *t, const char *abs);
static long cage_filter(struct uthread *t, uint64_t mode, uint64_t uprog);     /* prctl(PR_SET_SECCOMP) */
#endif
