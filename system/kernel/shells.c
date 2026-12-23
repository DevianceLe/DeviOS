/* shells.c -- GNU bash as the default shell (shells.h).
 *
 *  - /bin/bash and /bin/sh are synthetic links.  /bin/bash -> /usr/bin/bash
 *    (the bash package's file; dangling when it is not installed).  /bin/sh
 *    -> /usr/bin/bash while that is an executable file, else -> /bin/dvsh,
 *    the built-in shell, so scripts keep running without bash.  /bin/dvsh
 *    -> /usr/bin/dvsh (the built-in shell is a ring-3 program).
 *  - /dev/fd/0../dev/fd/31: the caller's own descriptors, like /dev/stdin
 *    (bash's process substitution hands "/dev/fd/N" to other programs).
 *  - /home/user's start files: /etc/skel/dot.X is copied to /home/user/.X
 *    when that is missing (FreeBSD's naming: the media manifest leaves out
 *    hidden files).
 *  - shells_pick(): the shell a Terminal starts: the cmdline's term.shell=,
 *    else the first word of /etc/deviance/shell, else /bin/bash when
 *    /usr/bin/bash is there, else /bin/dvsh.
 */
#include "shells.h"
#ifndef UI_BACKEND_WAYLAND
#include "proc.h"
#include "uproc.h"
#endif
#include "vfs.h"
#include "klib.h"
#include "debug.h"

#define BASH_FILE "/usr/bin/bash"
#define DVSH      "/bin/dvsh"
#define DVSH_FILE "/usr/bin/dvsh"   /* app-terminal's ring-3 shell */

static int is_exec_file(const char *path)
{
    struct vfs_stat st;
    return vfs_stat(path, &st) == 0 && S_ISREG(st.mode) && (st.mode & 0111);
}

#ifndef UI_BACKEND_WAYLAND      /* dv-term (ring 3) builds only shells_pick and shells_home_skel */
/* ------------------------------------------------------------ the links */
static ssize_t link_put(void *buf, size_t cap, const char *s)
{
    size_t n = strlen(s);
    if (n > cap) n = cap;
    memcpy(buf, s, n);
    return (ssize_t)n;
}
static const char *sh_target(void) { return is_exec_file(BASH_FILE) ? BASH_FILE : DVSH; }
static ssize_t sh_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    return link_put(buf, n, sh_target());
}
static uint64_t sh_size(void *ctx) { (void)ctx; return strlen(sh_target()); }
static const struct vfs_node_ops sh_link_ops = { .read = sh_read, .size = sh_size };

static ssize_t fixed_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    return link_put(buf, n, (const char *)ctx);
}
static uint64_t fixed_size(void *ctx) { return strlen((const char *)ctx); }
static const struct vfs_node_ops fixed_link_ops = { .read = fixed_read, .size = fixed_size };

/* ------------------------------------------------------------- /dev/fd/N */
static ssize_t fd_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)o; (void)f; return p_read((int)(uintptr_t)c, b, n); }
static ssize_t fd_write(void *c, const void *b, size_t n, uint64_t o, int f) { (void)o; (void)f; return p_write((int)(uintptr_t)c, b, n); }
static int fd_poll(void *c)
{
    int r = proc_fd_poll((int)(uintptr_t)c);
    return r < 0 ? VFS_POLLHUP : r;
}
static const struct vfs_node_ops fd_ops = { .read = fd_read, .write = fd_write, .poll = fd_poll };

/* ------------------------------------------------------------ setting up */
/* the built-in shell is a ring-3 program now (app-terminal's
 * /usr/bin/dvsh, user/term); /bin/dvsh is a link to it, so kernel code and
 * scripts that name /bin/dvsh or /bin/sh keep working.  Once, on first use,
 * not at boot only, so that a live patch brings it to a running core
 * (builder-rules: modular2 is the last restart): proc_init calls it at boot,
 * proc_poll on every main-loop pass and the Terminal before it starts a shell.
 * shells_done is the only state. */
static int shells_done;

void shells_ready(void)
{
    if (shells_done) return;
    shells_done = 1;
    const struct proc_prog *sh = proc_find_prog("sh");
    if (sh) proc_unregister(sh);            /* an older core's built-in sh */
    sh = proc_find_prog("dvsh");
    if (sh) proc_unregister(sh);
    vfs_synth_remove("/bin/dvsh");
    vfs_synth_remove("/bin/sh");
    vfs_synth_remove("/bin/bash");
    vfs_synth_node("/bin/dvsh", S_IFLNK | 0777, 0, &fixed_link_ops, (void *)DVSH_FILE);
    vfs_synth_node("/bin/bash", S_IFLNK | 0777, 0, &fixed_link_ops, (void *)BASH_FILE);
    vfs_synth_node("/bin/sh", S_IFLNK | 0777, 0, &sh_link_ops, 0);
    for (int i = 0; i < PROC_FD_MAX; i++) {
        char path[24];
        ksnprintf(path, sizeof path, "/dev/fd/%d", i);
        vfs_synth_node(path, S_IFCHR | 0666, 0, &fd_ops, (void *)(uintptr_t)i);
    }
    klog(KLOG_INFO, "shells: /bin/dvsh -> %s; /bin/sh -> %s", DVSH_FILE, sh_target());
}

#endif /* !UI_BACKEND_WAYLAND */

/* ------------------------------------------------------- /home/user's files */
void shells_home_skel(void)
{
    int e;
    vfs_file *d = vfs_open("/etc/skel", O_RDONLY | O_DIRECTORY, 0, &e);
    if (!d) return;
    struct vfs_dirent de;
    char src[VFS_PATH_MAX], dst[VFS_PATH_MAX];
    while (vfs_readdir(d, &de) > 0) {
        if (de.type != VFS_DT_REG || strncmp(de.name, "dot.", 4) || !de.name[4]) continue;
        ksnprintf(src, sizeof src, "/etc/skel/%s", de.name);
        ksnprintf(dst, sizeof dst, "/home/user/.%s", de.name + 4);
        struct vfs_stat st;
        if (vfs_lstat(dst, &st) == 0) continue;
        void *data = 0;
        size_t len = 0;
        if (vfs_read_all(src, &data, &len, 1 << 20)) continue;
        e = vfs_write_all(dst, data, len);
        kmfree(data);
        klog(e ? KLOG_WARN : KLOG_INFO, "shells: %s from %s%s%s", dst, src, e ? ": " : "", e ? kstrerror(e) : "");
    }
    vfs_close(d);
}

/* ------------------------------------------------------------ the choice */
int shells_pick(char *out, size_t cap)
{
    const char *c = kcmdline_get("term.shell");
    char buf[160];
    buf[0] = 0;
    if (c && *c) strlcpy(buf, c, sizeof buf);
    else {
        void *data = 0;
        size_t len = 0;
        if (vfs_read_all("/etc/deviance/shell", &data, &len, 4096) == 0) {
            const char *s = data, *end = s + len;
            while (s < end) {                       /* the first word that is not a comment */
                while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) s++;
                if (s < end && *s == '#') { while (s < end && *s != '\n') s++; continue; }
                size_t n = 0;
                while (s + n < end && s[n] != ' ' && s[n] != '\t' && s[n] != '\n' && s[n] != '\r') n++;
                if (n && n < sizeof buf) { memcpy(buf, s, n); buf[n] = 0; }
                break;
            }
            kmfree(data);
        }
    }
    /* no choice written down (base-shell, which owns /etc/deviance/shell, is not installed):
     * bash if its file is there, else the built-in shell, without a fallback note */
    if (!buf[0] || buf[0] != '/') strlcpy(buf, is_exec_file(BASH_FILE) ? "/bin/bash" : DVSH, sizeof buf);
    /* slim-media: bash chosen but its file not there yet (install media and network images leave
     * it out; an installed drive gets it at its first update): the built-in shell, no note */
    if ((!strcmp(buf, "/bin/bash") || !strcmp(buf, BASH_FILE)) && !is_exec_file(BASH_FILE)) strlcpy(buf, DVSH, sizeof buf);
    if (strlcpy(out, buf, cap) >= cap) return -ENAMETOOLONG;
    return 0;
}
