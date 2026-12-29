/* spawnwarm.h -- before the main loop starts a program, a task of the add-on reads the program file's inode and its first
 * bytes, so that the core's spawn (proc.c: resolve's vfs_stat and classify's 256-byte read of the head, both on the
 * caller) finds them in memory and the main loop does not wait for the disk.  On the test laptop's hard disk it did
 * before every start: "disk: the main loop waited 54 ms for a disk read in ... ext4:er_read ext4:l_read vfs_pread
 * vfs_read" just before "app: launch discord", "app: launch devibuilder", "netd: dv-wifi starts" (about 15 a day).  The
 * program itself is read by its own task (linux.ko's exec), not here.
 *
 * Static: each add-on that includes it (once, in its one translation unit) has its own copy.
 *   sw_ready(self, path)  1: start it now (read in the last 5 s; or not on the main loop; or no task could start);
 *                         0: a task reads it now: ask again on a later pass, and start it then.
 * A bare name is looked for in /usr/bin, /bin, /usr/sbin and /sbin. */
#ifndef SPAWNWARM_H
#define SPAWNWARM_H
#include "task.h"
#include "module.h"
#include "vfs.h"
#include "klib.h"
#include "clock.h"

#define SW_N        8
#define SW_FRESH_MS 5000                    /* read this long ago: still in memory */
#define SW_HANG_MS  3000                    /* a read that takes longer (a disk lock held long): start it anyway */
static struct { char path[128]; uint64_t t; int state; } sw_tab[SW_N];   /* state 1: a task reads it (since t); 2: read at t */

static void sw_task(void *arg)
{
    int i = (int)(uintptr_t)arg;
    static const char *const dirs[] = { "/usr/bin/", "/bin/", "/usr/sbin/", "/sbin/", 0 };
    char path[160];
    struct vfs_stat st;
    int found = 0;
    if (strchr(sw_tab[i].path, '/')) {
        strlcpy(path, sw_tab[i].path, sizeof path);
        found = !vfs_stat(path, &st);
    } else {
        for (int d = 0; dirs[d] && !found; d++) {
            ksnprintf(path, sizeof path, "%s%s", dirs[d], sw_tab[i].path);
            found = !vfs_stat(path, &st);
        }
    }
    if (found && S_ISREG(st.mode)) {
        int e;
        vfs_file *f = vfs_open(path, O_RDONLY, 0, &e);
        if (f) {
            char head[256];
            (void)vfs_read(f, head, sizeof head);
            vfs_close(f);
        }
    }
    sw_tab[i].t = clock_ms();
    __atomic_store_n(&sw_tab[i].state, 2, __ATOMIC_RELEASE);
}

static int sw_ready(struct module *self, const char *path)
{
    if (!self || !path || !*path || !task_in_main() || strlen(path) >= sizeof sw_tab[0].path) return 1;
    uint64_t now = clock_ms();
    int slot = -1;
    for (int i = 0; i < SW_N && slot < 0; i++) {
        if (strcmp(sw_tab[i].path, path)) continue;
        int s = __atomic_load_n(&sw_tab[i].state, __ATOMIC_ACQUIRE);
        if (s == 1) return now - sw_tab[i].t >= SW_HANG_MS;
        if (s == 2 && now - sw_tab[i].t < SW_FRESH_MS) return 1;
        slot = i;                                                     /* read too long ago: again */
    }
    if (slot < 0) {                                                   /* a free place, else the one read longest ago */
        uint64_t oldest = ~0ull;
        for (int i = 0; i < SW_N; i++) {
            if (__atomic_load_n(&sw_tab[i].state, __ATOMIC_ACQUIRE) == 1) continue;
            if (!sw_tab[i].path[0]) { slot = i; break; }
            if (sw_tab[i].t < oldest) { oldest = sw_tab[i].t; slot = i; }
        }
        if (slot < 0) return 1;                                       /* every place is being read: start it as before */
        strlcpy(sw_tab[slot].path, path, sizeof sw_tab[slot].path);
    }
    sw_tab[slot].t = now;
    __atomic_store_n(&sw_tab[slot].state, 1, __ATOMIC_RELEASE);
    if (mod_task_spawn(self, "spawnwarm", sw_task, (void *)(uintptr_t)slot, 0) < 0) {
        __atomic_store_n(&sw_tab[slot].state, 0, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}
#endif
