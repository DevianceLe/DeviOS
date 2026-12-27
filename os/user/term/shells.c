/* shells.c -- which shell a Terminal starts, and the user's start files (shells.h).  Part of dv-term
 * (mk/term.mk), no longer of the kernel: /bin is a link to /usr/bin (proc.c),
 * /usr/bin/bash comes with the package bash, /usr/bin/dvsh with app-terminal, and /usr/bin/sh (user/sys/sh, package
 * pkg-sys) is bash when that is installed, else dvsh.  /dev/fd/N, /dev/stdin ... are linux.ko's (linux_fs.c).
 *
 *  - /home/user's start files: /etc/skel/dot.X is copied to /home/user/.X
 *    when that is missing (FreeBSD's naming: the media manifest leaves out
 *    hidden files).
 *  - shells_pick(): the shell a Terminal starts: the cmdline's term.shell=,
 *    else the first word of /etc/deviance/shell, else /bin/bash when
 *    /usr/bin/bash is there, else /bin/dvsh. */
#include "shells.h"
#include "vfs.h"
#include "klib.h"
#include "debug.h"
#include "dvsys.h"

#define BASH_FILE "/usr/bin/bash"
#define DVSH      "/bin/dvsh"

static int is_exec_file(const char *path)
{
    struct vfs_stat st;
    return vfs_stat(path, &st) == 0 && S_ISREG(st.mode) && (st.mode & 0111);
}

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
        const char *home = dv_getenv("HOME");                 /* the account's (dv-session), else /home/user */
        ksnprintf(dst, sizeof dst, "%s/.%s", home && home[0] == '/' && strlen(home) < 100 ? home : "/home/user", de.name + 4);
        struct vfs_stat st;
        if (vfs_lstat(dst, &st) == 0) continue;
        void *data = 0;
        size_t len = 0;
        if (vfs_read_all(src, &data, &len, 1 << 20)) continue;
        e = vfs_write_all(dst, data, len);
        kmfree(data);
        klog(e ? KLOG_WARN : KLOG_INFO, "shells: ~/.%s from %s%s%s", de.name + 4, src, e ? ": " : "", e ? kstrerror(e) : "");   /* no account's name */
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
    /* bash chosen but its file not there yet (install media and network images leave
     * it out; an installed drive gets it at its first update): the built-in shell, no note */
    if ((!strcmp(buf, "/bin/bash") || !strcmp(buf, BASH_FILE)) && !is_exec_file(BASH_FILE)) strlcpy(buf, DVSH, sizeof buf);
    if (strlcpy(out, buf, cap) >= cap) return -ENAMETOOLONG;
    return 0;
}
