/* dvseat.c -- /dev/dvseat (dvseat.h), part of linux.ko (linux_mod.c includes it). */
#include "dvseat.h"
#include "input.h"

static ssize_t seat_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    char c[40], *e;
    if (!n || n >= sizeof c) return -EINVAL;
    memcpy(c, buf, n);
    c[n] = 0;
    int x, y;
    uint8_t held;
    input_pointer(&x, &y, &held);
    if (!strncmp(c, "awake", 5)) {
        input_push_mouse_abs(x, y, DVSEAT_AWAKE, held, DVSEAT_SRC);
        return (ssize_t)n;
    }
    if (strncmp(c, "put ", 4)) return -EINVAL;
    x = (int)kstrtol(c + 4, &e, 10);
    if (*e != ' ') return -EINVAL;
    y = (int)kstrtol(e + 1, 0, 10);
    input_push_mouse_abs(x, y, DVSEAT_PUT, held, DVSEAT_SRC);     /* it keeps them on the screen */
    return (ssize_t)n;
}
static const struct vfs_node_ops seat_ops = { .write = seat_write };

static void dvseat_init(void) { vfs_synth_node(DVSEAT_DEV, S_IFCHR | 0600, (10u << 8) | 222, &seat_ops, 0); }
