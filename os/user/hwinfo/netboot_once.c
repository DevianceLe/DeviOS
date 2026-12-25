/* netboot_once.c -- `reboot` and `netboot-once` as ring-3
 * programs (they were kernel commands in kernel/addons/net/netonce.c).  One source, two
 * programs; the name picks the command.
 *
 *   reboot [--network [--via=auto|rom|int18]]
 *       restart (Linux reboot(2): the kernel's safe shutdown, power_request);
 *       --network writes "reboot VIA" to /proc/netonce: the drive's
 *       boot-control sector asks for one network start, then the restart
 *   netboot-once [--via=auto|rom|int18] | --status | --cancel
 *       arm (or look at, or take back) the one network start, no restart
 *
 * /proc/netonce (kernel/addons/net/netonce.c) says why when it refuses ("last ..."). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "dvsys.h"

static void out(int fd, const char *s) { dv_write(fd, s, strlen(s)); }

/* the value of "key " in /proc/netonce's text, "" when absent */
static void field(const char *t, const char *key, char *val, size_t cap)
{
    size_t kl = strlen(key);
    val[0] = 0;
    for (const char *l = t; l && *l; ) {
        const char *e = strchr(l, '\n');
        if (!strncmp(l, key, kl) && l[kl] == ' ') {
            size_t n = (size_t)((e ? e : l + strlen(l)) - (l + kl + 1));
            if (n >= cap) n = cap - 1;
            memcpy(val, l + kl + 1, n);
            val[n] = 0;
            return;
        }
        l = e ? e + 1 : 0;
    }
}

static int state(char *st, char *via, char *why, char *last)
{
    char *t = 0;
    size_t n = 0;
    int rc = vfs_read_all("/proc/netonce", (void **)&t, &n, 4096);
    if (rc) return rc;
    field(t, "state", st, 32);
    field(t, "via", via, 16);
    field(t, "why", why, 200);
    field(t, "last", last, 200);
    kmfree(t);
    return 0;
}

static int ask(const char *cmd, const char *via)
{
    char b[48];
    int e;
    ksnprintf(b, sizeof b, "%s %s\n", cmd, via);
    vfs_file *f = vfs_open("/proc/netonce", O_WRONLY, 0, &e);
    if (!f) return e;
    ssize_t r = vfs_write(f, b, strlen(b));
    vfs_close(f);
    return r < 0 ? (int)r : 0;
}

static void refused(const char *prog, const char *what, int rc)
{
    char st[32], via[16], why[200], last[200], b[512];
    if (state(st, via, why, last)) last[0] = why[0] = 0;
    ksnprintf(b, sizeof b, "%s: %s%s\n", prog, what, last[0] ? last : why[0] ? why : kstrerror(rc));
    out(2, b);
}

static int valid_via(const char *v) { return !strcmp(v, "auto") || !strcmp(v, "rom") || !strcmp(v, "int18"); }

static int reboot_main(int argc, char **argv)
{
    int net = 0;
    const char *via = "auto";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--network")) net = 1;
        else if (!strncmp(argv[i], "--via=", 6) && valid_via(argv[i] + 6)) { net = 1; via = argv[i] + 6; }
        else {
            char b[160];
            ksnprintf(b, sizeof b, "reboot: unknown option %s\nUsage: reboot [--network [--via=auto|rom|int18]]\n", argv[i]);
            out(2, b);
            return 2;
        }
    }
    if (net) {
        out(1, "Restarting: from the network once, then from this drive again.\n");
        int rc = ask("reboot", via);
        if (rc) { refused("reboot", "cannot start from the network once: ", rc); return 1; }
        return 0;
    }
    out(1, "Restarting.\n");
    /* Linux reboot(2), LINUX_REBOOT_CMD_RESTART: the kernel's safe shutdown */
    long rc = dv_syscall(169, 0xfee1deadL, 672274793L, 0x01234567L, 0, 0, 0);
    if (rc) { refused("reboot", "", (int)rc); return 1; }
    return 0;
}

static int netboot_once_main(int argc, char **argv)
{
    int status = 0, cancel = 0;
    const char *via = "auto";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--status")) status = 1;
        else if (!strcmp(argv[i], "--cancel")) cancel = 1;
        else if (!strncmp(argv[i], "--via=", 6) && valid_via(argv[i] + 6)) via = argv[i] + 6;
        else if (!strcmp(argv[i], "--help")) {
            out(1, "Usage: netboot-once [--via=auto|rom|int18] | --status | --cancel\n"
                   "Arm a one-time network boot for the next start, without restarting (reboot\n"
                   "--network does both).  --status says whether one is armed and whether this\n"
                   "drive can do it; --cancel takes it back.\n");
            return 0;
        } else {
            char b[128];
            ksnprintf(b, sizeof b, "netboot-once: unknown option %s (see netboot-once --help)\n", argv[i]);
            out(2, b);
            return 2;
        }
    }
    char st[32], v[16], why[200], last[200], b[320];
    if (status) {
        int rc = state(st, v, why, last);
        if (rc) { ksnprintf(b, sizeof b, "netboot-once: /proc/netonce: %s\n", kstrerror(rc)); out(2, b); return 1; }
        if (!strcmp(st, "unavailable")) { ksnprintf(b, sizeof b, "network boot once: not available: %s\n", why); out(1, b); return 1; }
        if (!strcmp(st, "armed")) ksnprintf(b, sizeof b, "network boot once: armed (via %s): the next start is from the network\n", v);
        else ksnprintf(b, sizeof b, "network boot once: available, not armed\n");
        out(1, b);
        return 0;
    }
    if (cancel) {
        int rc = ask("cancel", "");
        if (rc) { refused("netboot-once", "", rc); return 1; }
        out(1, "network boot once: cancelled\n");
        return 0;
    }
    int rc = ask("arm", via);
    if (rc) { refused("netboot-once", "", rc); return 1; }
    ksnprintf(b, sizeof b, "network boot once: armed (via %s): the next start is from the network, then from this drive again\n", via);
    out(1, b);
    return 0;
}

int main(int argc, char **argv)
{
    const char *me = argc > 0 && argv[0] ? argv[0] : "netboot-once";
    const char *b = strrchr(me, '/');
    b = b ? b + 1 : me;
    if (!strcmp(b, "reboot")) return reboot_main(argc, argv);
    return netboot_once_main(argc, argv);
}
