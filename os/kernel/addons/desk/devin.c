/* devin.c -- /dev/input, the
 * kernel's input events for a shell in ring 3.
 *
 * read() gives whole struct input_event records (input.h: key or mouse,
 * absolute pointer position, the buttons held and changed), blocking up to
 * 250 ms (O_NONBLOCK: not at all); poll() says POLLIN while records wait.
 * Every open file gets a copy of every event wm_route sees from then on.
 * DVIN_GRAB (arg 1) keeps the events from the kernel desktop as well while
 * the file is open: only Ctrl+Alt+Shift+T (the Rescue Terminal) still reaches
 * it, so a shell that grabs and then hangs never locks the machine.
 * Markers: "input: grabbed by pid N", "input: grab released". */
#include "ui_priv.h"
#include "devshell.h"
#include "input.h"
#include "proc.h"
#include "r3apps.h"
#include "vfs.h"

#define NREC 512
#define NRD  4

struct rd {
    int used, pid;
    struct waitq q;
    struct input_event r[NREC];
    uint32_t head, tail;
};
static struct rd rds[NRD];
static struct rd *grab;

static int rescue_key(const struct input_event *ev)
{
    const struct input_key *k = &ev->key;
    return ev->type == INPUT_KEY && k->code == KEY_T && (k->mods & MOD_CTRL) && (k->mods & MOD_ALT) && (k->mods & MOD_SHIFT);
}

int devin_take(const struct input_event *ev)
{
    for (int i = 0; i < NRD; i++) {
        struct rd *r = &rds[i];
        if (!r->used) continue;
        if (r->tail - r->head >= NREC) r->head++;      /* full: drop the oldest */
        r->r[r->tail % NREC] = *ev;
        r->tail++;
        waitq_wake_all(&r->q);
    }
    if (!grab) return 0;
    if (rescue_key(ev) || (ev->type == INPUT_KEY && !ev->key.down && ev->key.code == KEY_T)) return 0;
    return 1;
}

static void *in_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    if (proc_self() <= 0) { *err = -EPERM; return 0; }
    for (int i = 0; i < NRD; i++)
        if (!rds[i].used) {
            memset(&rds[i], 0, sizeof rds[i]);
            rds[i].used = 1;
            rds[i].pid = proc_self();
            return &rds[i];
        }
    *err = -EBUSY;
    return 0;
}

static void in_close(void *ctx)
{
    struct rd *r = ctx;
    if (r == grab) { grab = 0; klog(KLOG_INFO, "input: grab released (pid %d)", r->pid); }
    r->used = 0;
    waitq_wake_all(&r->q);
}

static ssize_t in_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct rd *r = ctx;
    if (n < sizeof(struct input_event)) return -EINVAL;
    if (r->tail == r->head) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int e = proc_block(&r->q, 250);
        if (e == -EINTR) return -EINTR;
        if (r->tail == r->head) return -EAGAIN;
    }
    size_t k = 0;
    while (r->head != r->tail && k + sizeof(struct input_event) <= n) {
        memcpy((uint8_t *)buf + k, &r->r[r->head % NREC], sizeof(struct input_event));
        r->head++;
        k += sizeof(struct input_event);
    }
    return (ssize_t)k;
}

static int in_poll(void *ctx)
{
    struct rd *r = ctx;
    return r->tail != r->head ? VFS_POLLIN : 0;
}

static int in_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct rd *r = ctx;
    if (req == VFS_IOC_MMAP) { ((struct vfs_mmap *)arg)->err = -ENXIO; return 0; }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (li->req != DVIN_GRAB) return -ENOTTY;
    if (li->arg) {
        if (grab && grab != r) return -EBUSY;
        if (!grab) klog(KLOG_INFO, "input: grabbed by pid %d", r->pid);
        grab = r;
    } else if (grab == r) {
        grab = 0;
        klog(KLOG_INFO, "input: grab released (pid %d)", r->pid);
    }
    return 0;
}

static const struct vfs_node_ops in_ops = { .read = in_read, .ioctl = in_ioctl, .poll = in_poll, .close = in_close,
                                            .open_priv = in_open };

void devin_init(void)
{
    vfs_synth_node("/dev/input", S_IFCHR | 0666, (13u << 8) | 63, &in_ops, 0);
}
