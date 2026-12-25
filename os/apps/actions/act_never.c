/* act_never.c -- what DeviBuilder does not do, also not with a click (actions.h): writing to disks, the installer, the
 * boot files, the package and update keys, this check itself; what DeviOS starts or loads by itself, and who may use the
 * computer; reading what bld_facts.c keeps back (secret_path).  For the places in between, place_says() has the sentence
 * that must stand on the card. */
#include "act_int.h"
#include "act_click.h"
#include "names.h"

static int under(const char *p, const char *top)        /* p is top or lies below it */
{
    size_t l = strlen(top);
    return !strncmp(p, top, l) && (!p[l] || p[l] == '/' || l == 1);
}

int act_resolve(const char *path, char *out, int cap)
{
    char rest[ACT_PATH], link[512], next[ACT_PATH];
    int links = 0, n = 0;
    if (*path != '/' || strlcpy(rest, path, sizeof rest) >= sizeof rest) return -ENAMETOOLONG;
    out[0] = 0;
    for (char *p = rest; *p; ) {
        while (*p == '/') p++;
        if (!*p) break;
        char *e = p;
        while (*e && *e != '/') e++;
        int l = (int)(e - p), was = n;
        if (l == 1 && p[0] == '.') { p = e; continue; }
        if (l == 2 && p[0] == '.' && p[1] == '.') {
            while (n > 0 && out[n - 1] != '/') n--;
            if (n > 0) n--;
            out[n] = 0;
            p = e;
            continue;
        }
        if (n + 1 + l >= cap) return -ENAMETOOLONG;
        out[n++] = '/';
        memcpy(out + n, p, (size_t)l);
        n += l;
        out[n] = 0;
        long k = dv_syscall(89, (long)out, (long)link, sizeof link - 1, 0, 0, 0);       /* readlink */
        if (k <= 0) { p = e; continue; }
        if (++links > 40) return -ELOOP;
        link[k] = 0;
        if ((size_t)ksnprintf(next, sizeof next, "%s%s", link, e) >= sizeof next) return -ENAMETOOLONG;
        memcpy(rest, next, sizeof rest);
        p = rest;
        n = link[0] == '/' ? 0 : was;
        out[n] = 0;
    }
    if (!n) strlcpy(out, "/", (size_t)cap);
    return 0;
}

/* ------------------------------------------------------------ places */
struct place { const char *path, *is; };
#define BOOT "it belongs to DeviOS's boot files"
#define PACK "DeviOS's packages own it; programs are installed, updated and removed as packages"
#define MADE "the apps made here are built, added to Start and removed with the tools for that"
#define AUTO "DeviOS starts or loads by itself what stands there, with all rights"
static const struct place hard[] = {
    { "/boot", BOOT }, { "/loader_stub.bin", BOOT }, { "/etc/devios/cmdline", BOOT }, { "/etc/devios/autoinstall", INST_FILE },
    { "/etc/devios/install-fresh", INST_FILE }, { "/etc/devios/update-key.pem", KEYS }, { "/etc/apk/keys", KEYS },
    { OLD_ETC_DIR, BOOT }, { 0, 0 } };                      /* the same files under their older names (names.h), and the Terminal's shell */
static const struct place mine[] = {
    { "/dev", "it is a device" }, { "/proc", "it belongs to the running system" }, { "/sys", "it belongs to the running system" }, { "/run", "it belongs to the running system" },
    { "/bin", PACK }, { "/sbin", PACK }, { "/lib", PACK }, { "/lib64", PACK }, { "/usr/share/apk", KEYS }, { "/usr", PACK }, { "/firmware", PACK }, { "/compiler", PACK },
    { "/etc/apk", KEYS }, { "/etc/ssl", KEYS }, { "/etc/devios/update.conf", KEYS }, { "/etc/devios-release", BOOT }, { OLD_RELEASE, BOOT },
    { "/var/lib/dvpkg", PACK }, { "/var/lib/apk", PACK }, { "/var/cache/dvpkg", PACK }, { "/var/cache/dvupd", PACK }, { "/var/cache/devios-update", PACK }, { OLD_CACHE_DIR, PACK },
    { "/var/lib/devios", SELF }, { OLD_VAR_DIR, SELF }, { "/var/lib/appkit", MADE },
    /* read or run without anybody asking for it: by DeviOS itself, by every shell, by every program that starts; the lower rows
     * by what can be installed from Alpine */
    { "/etc/devios/wl-autostart", AUTO }, { "/etc/devios/modules", AUTO }, { "/etc/devios/coreswap", AUTO }, { "/etc/profile", AUTO }, { "/etc/profile.d", AUTO }, { "/etc/bash.bashrc", AUTO },
    { "/etc/bash", AUTO }, { "/etc/bashrc", AUTO }, { "/etc/skel", AUTO }, { "/etc/environment", AUTO }, { "/etc/xdg", AUTO }, { "/etc/ld-musl-x86_64.path", AUTO }, { "/etc/ld.so.preload", AUTO },
    { "/etc/ld.so.conf", AUTO }, { "/etc/ld.so.conf.d", AUTO }, { "/etc/ld.so.cache", AUTO },
    { "/etc/zsh", AUTO }, { "/etc/zshrc", AUTO }, { "/etc/zshenv", AUTO }, { "/etc/zprofile", AUTO }, { "/etc/fish", AUTO }, { "/etc/init.d", AUTO }, { "/etc/conf.d", AUTO }, { "/etc/local.d", AUTO },
    { "/etc/runlevels", AUTO }, { "/etc/inittab", AUTO }, { "/etc/rc.conf", AUTO }, { "/etc/rc.local", AUTO }, { "/etc/rc.d", AUTO }, { "/etc/systemd", AUTO }, { "/etc/periodic", AUTO },
    { "/etc/crontab", AUTO }, { "/etc/crontabs", AUTO }, { "/etc/cron.d", AUTO }, { "/etc/cron.hourly", AUTO }, { "/etc/cron.daily", AUTO }, { "/etc/cron.weekly", AUTO }, { "/etc/cron.monthly", AUTO },
    { "/etc/anacrontab", AUTO }, { "/var/spool", AUTO }, { "/etc/fstab", AUTO }, { "/etc/modules", AUTO }, { "/etc/modules-load.d", AUTO }, { "/etc/modprobe.d", AUTO }, { "/etc/sysctl.conf", AUTO },
    { "/etc/sysctl.d", AUTO }, { "/etc/udev", AUTO }, { "/etc/mdev.conf", AUTO }, { "/etc/acpi", AUTO }, { "/etc/network", AUTO }, { "/etc/udhcpc", AUTO }, { "/etc/ppp", AUTO }, { "/etc/dbus-1", AUTO },
    { "/etc/passwd", WHO }, { "/etc/group", WHO }, { "/etc/shells", WHO }, { "/etc/devios/login.conf", WHO }, { "/etc/devios/login-set", WHO },
    { "/etc/devios/remote-off.conf", WHO }, { "/etc/pam.d", WHO }, { "/etc/pam.conf", WHO }, { "/etc/security", WHO }, { "/etc/doas.conf", WHO }, { "/etc/doas.d", WHO }, { "/etc/ssh", WHO }, { 0, 0 } };

static const char *in_places(const struct place *l, const char *p, int below)
{
    for (; l->path; l++) if (under(p, l->path) || (below && under(l->path, p))) return l->is;
    return 0;
}

const char *never_place(const char *p)                 /* what the two lists call it, 0: it is on neither */
{
    const char *is = in_places(hard, p, 0);
    return is ? is : in_places(mine, p, 0);
}

static int harmless(const char *p)                      /* the few of /dev and /proc that hold nothing */
{
    static const char *const ok[] = { "/dev/null", "/dev/zero", "/dev/urandom", "/dev/random", "/dev/stdin", "/dev/stdout", "/dev/stderr", "/proc/cpuinfo",
        "/proc/meminfo", "/proc/uptime", "/proc/version", "/proc/loadavg", 0 };
    for (int i = 0; ok[i]; i++) if (!strcmp(p, ok[i])) return 1;
    return 0;
}

int act_foreign(const char *p)                          /* neither the owner's own places nor temporary ones */
{
    static const char *const own[] = { "/home", "/root", "/mnt", "/media", "/tmp", "/var/tmp", 0 };
    for (int i = 0; own[i]; i++) if (under(p, own[i])) return 0;
    return 1;
}

static const char *in_home(const char *p)               /* the path from the home it lies in ("": that itself), 0: in none */
{
    if (under(p, "/root")) return p[5] ? p + 6 : "";
    if (strncmp(p, "/home/", 6) || !p[6]) return 0;
    p = strchr(p + 6, '/');
    return p ? p + 1 : "";
}

/* where the model or an app of its writes without a question.  Nobody has read what lies there: it runs behind the fence only */
int act_made(const char *p)
{
    return under(p, "/home/user/Projects") || under(p, "/var/lib/appkit") || strstr(p, "/.builds/") || strstr(p, "/.local/share/my-");
}

/* the owner's own files that DeviOS starts or loads without anybody opening them */
int place_starts(const char *p, int below)
{
    static const char *const starts[] = { ".profile", ".bash_profile", ".bash_login", ".bashrc", ".bash_logout", ".bash_aliases", ".inputrc", ".shrc", ".ashrc", ".kshrc", ".mkshrc", ".zshrc", ".zshenv",
        ".zprofile", ".zlogin", ".zlogout", ".config/fish", ".config/autostart", ".config/systemd", ".config/environment.d", ".local/share/applications", ".local/share/dbus-1", ".local/lib", ".local/bin",
        ".xinitrc", ".xprofile", ".xsession", 0 };
    const char *r = in_home(p);
    for (int i = 0; r && starts[i]; i++) if (under(r, starts[i]) || (below && (!*r || under(starts[i], r)))) return 1;
    return below && !strcmp(p, "/home");
}

/* what the card must say about the place of a file that is written, put back or deleted: 0 nothing, the owner knows it */
const char *place_says(const char *p)
{
    const char *r = in_home(p);
    if (place_starts(p, 0)) return "DeviOS uses this file by itself, for example each time a Terminal opens. What stands in it then runs with all rights and without a question.";
    if (r && (*r == '.' || strstr(r, "/."))) return "It belongs to the settings of a program. With some programs such a file can start other programs.";
    if (!strcmp(p, "/etc/devios/chat.conf")) return "It decides which computer DeviBuilder and Chat send your words to.";
    if (act_foreign(p)) return "It lies outside your own files. DeviOS or one of its programs uses it, and what stands in it can decide what they do and what they start.";
    return 0;
}

const char *never_touch(const char *path)
{
    char real[ACT_PATH];
    const char *w;
    if (act_full) return full_path(path);
    if (harmless(path)) return 0;
    if (act_resolve(path, real, sizeof real)) return "its path cannot be followed";
    if ((w = in_places(hard, path, 0)) || (w = in_places(hard, real, 0))) return w;
    if (under(real, "/dev")) return "it is a device";
    if (under(real, act_dir)) return SELF;
    return secret_path(path) || secret_path(real) ? "it may hold passwords, keys or private data" : 0;
}

const char *never_write(const char *path, int below)
{
    char real[ACT_PATH];
    const char *w = never_touch(path);
    if (w || act_full) return w;
    if (harmless(path)) return 0;
    if (act_resolve(path, real, sizeof real)) return "its path cannot be followed";
    if ((w = in_places(mine, path, below)) || (w = in_places(mine, real, below)) || (below && ((w = in_places(hard, path, 1)) || (w = in_places(hard, real, 1))))) return w;
    return below && under(act_dir, real) ? SELF : 0;
}

/* ------------------------------------------------------------ programs */
#define INST "it belongs to the installer or the start of the computer"
#define KERN "it changes the running kernel"
#define OTHR "it runs or hides another command; the command itself has to stand there"
#define TYPD "there is an action of its own for that"
#define SIGN "it is about passwords and who may sign in"
#define CODE "it runs what stands in another file, and that is not on the card"
const char *never_listed(const char *b)
{
    static const struct place l[] = {
        { "dd", DISK }, { "fdisk", DISK }, { "sfdisk", DISK }, { "cfdisk", DISK }, { "gdisk", DISK }, { "sgdisk", DISK }, { "parted", DISK }, { "partprobe", DISK },
        { "wipefs", DISK }, { "blkdiscard", DISK }, { "blockdev", DISK }, { "hdparm", DISK }, { "mkswap", DISK }, { "swapon", DISK }, { "swapoff", DISK }, { "losetup", DISK },
        { "mount", DISK }, { "umount", DISK }, { "mdadm", DISK }, { "cryptsetup", DISK }, { "lvm", DISK }, { "debugfs", DISK }, { "tune2fs", DISK }, { "resize2fs", DISK },
        { "badblocks", DISK }, { "shred", DISK }, { "blkfault", DISK }, { "fsck", DISK }, { "mke2fs", DISK }, { "fstrim", DISK },
        { "dv-install", INST }, { "netboot-once", INST }, { "bootslot", INST }, { "devios-rebuild", INST }, { "dv-recovery", INST }, { "devios-bootcheck", INST },
        { "coreswap", KERN }, { "livepatch", KERN }, { "modload", KERN }, { "modunload", KERN }, { "modreload", KERN }, { "insmod", KERN }, { "rmmod", KERN }, { "modprobe", KERN },
        { "sysctl", KERN }, { "kexec", KERN }, { "lptest", KERN },
        { "eval", OTHR }, { "exec", OTHR }, { "source", OTHR }, { ".", OTHR }, { "command", OTHR }, { "builtin", OTHR }, { "env", OTHR }, { "nohup", OTHR }, { "setsid", OTHR },
        { "timeout", OTHR }, { "nice", OTHR }, { "ionice", OTHR }, { "xargs", OTHR }, { "parallel", OTHR }, { "watch", OTHR }, { "script", OTHR }, { "busybox", OTHR }, { "time", OTHR },
        { "chroot", OTHR }, { "unshare", OTHR }, { "nsenter", OTHR }, { "coproc", OTHR }, { "trap", OTHR }, { "alias", OTHR }, { "set", OTHR }, { "shopt", OTHR }, { "export", OTHR },
        { "enable", OTHR }, { "hash", OTHR }, { "declare", OTHR }, { "typeset", OTHR }, { "read", OTHR }, { "cd", "the folder is given apart from the command" }, { "pushd", "the folder is given apart from the command" },
        { "popd", "the folder is given apart from the command" }, { "sudo", OTHR }, { "su", SIGN }, { "doas", OTHR }, { "at", OTHR }, { "crontab", OTHR }, { "crond", OTHR }, { "expect", OTHR }, { "gdb", OTHR }, { "strace", OTHR },
        { "bwrap", OTHR }, { "flock", OTHR }, { "stdbuf", OTHR }, { "chrt", OTHR }, { "taskset", OTHR }, { "setpriv", OTHR }, { "runuser", OTHR }, { "pkexec", OTHR }, { "run-parts", OTHR },
        { "start-stop-daemon", OTHR }, { "openrc", OTHR }, { "rc-service", OTHR }, { "rc-update", OTHR }, { "service", OTHR }, { "systemctl", OTHR }, { "sshd", OTHR }, { "make", CODE }, { "gmake", CODE },
        { "dvmake", CODE }, { "ninja", CODE }, { "java", CODE }, { "pip", CODE }, { "pip3", CODE }, { "pipx", CODE }, { "npm", CODE }, { "npx", CODE }, { "cargo", CODE }, { "go", CODE }, { "gem", CODE },
        { "gdk-pixbuf-query-loaders", CODE }, { "gtk-query-immodules-3.0", CODE }, { "gio-querymodules", CODE },
        { "ssh", OTHR }, { "scp", OTHR }, { "sftp", OTHR }, { "ftp", OTHR }, { "telnet", OTHR }, { "nc", OTHR }, { "ncat", OTHR }, { "socat", OTHR }, { "dvsh", OTHR }, { "dv-term", OTHR }, { "tmux", OTHR }, { "screen", OTHR }, { "ed", OTHR }, { "vi", OTHR }, { "vim", OTHR },
        { "passwd", SIGN }, { "chpasswd", SIGN }, { "useradd", SIGN }, { "usermod", SIGN }, { "adduser", SIGN }, { "addgroup", SIGN }, { "login", SIGN }, { "dv-login", SIGN }, { "ssh-keygen", SIGN }, { "gpg", SIGN },
        { "dv-wifi", "Wi-Fi is set up in Settings" }, { "wpa_supplicant", "Wi-Fi is set up in Settings" }, { "wpa_passphrase", "Wi-Fi is set up in Settings" },
        { "dv-builder", SELF }, { "dv-actions", SELF }, { "dv-software", TYPD }, { "devios-update", TYPD },
        { "appkit", "an app made here is built and started with the tools for that" }, { "open", TYPD }, { "gio", TYPD }, { "gtk-launch", TYPD }, { "gapplication", TYPD },
        { "firefox", TYPD }, { "Telegram", TYPD }, { "prism", TYPD }, { "prismlauncher", TYPD },
        { "kill", TYPD }, { "killall", TYPD }, { "pkill", TYPD }, { "reboot", TYPD }, { "poweroff", TYPD }, { "halt", TYPD }, { "shutdown", TYPD }, { "init", TYPD },
        { "dv-session", KERN }, { "dv-compositor", KERN }, { "dv-shell", KERN }, { "dv-netd", KERN }, { "dv-power", KERN }, { "dv-sound", KERN }, { 0, 0 } };
    if (!strncmp(b, "mkfs", 4) || !strncmp(b, "mkfs.", 5) || !strncmp(b, "fsck.", 5) || !strncmp(b, "xfs_", 4) || !strncmp(b, "wpa_", 4) || !strcmp(b, "e2fsck") || !strcmp(b, "mke2fs") ||
        !strcmp(b, "tune2fs") || !strcmp(b, "resize2fs") || !strcmp(b, "debugfs") || !strcmp(b, "e2image") || !strcmp(b, "e2undo") || !strcmp(b, "badblocks") || !strcmp(b, "drive-check") || !strcmp(b, "drive-to-ext4")) return DISK;
    if (!strncmp(b, "ld-", 3) || !strncmp(b, "ld.so", 5) || !strncmp(b, "libc.", 5)) return OTHR;       /* the loader: ld-musl-x86_64.so.1 PROGRAM */
    for (int i = 0; l[i].path; i++) if (!strcmp(b, l[i].path)) return l[i].is;
    return !strncmp(b, "dv-", 3) || !strncmp(b, "xdg-", 4) ? TYPD : 0;
}
const char *never_program(const char *b) { return act_full ? full_program(b) : never_listed(b); }

/* a program (ELF) that no package brought: nobody can say what it does */
int act_unread(const char *path)
{
    char real[ACT_PATH], b[4];
    struct vfs_stat st;
    if (act_resolve(path, real, sizeof real) || under(real, "/usr") || under(real, "/bin") || under(real, "/sbin") || under(real, "/lib") || vfs_stat(real, &st) || !S_ISREG(st.mode)) return 0;
    int fd = dv_open(real, O_NOFOLLOW | DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
    long n = fd < 0 ? fd : dv_read(fd, b, 4);
    if (fd >= 0) dv_close(fd);
    return n == 4 && !memcmp(b, "\177ELF", 4);
}

/* made here, or a program that no package brought: not started, nor handed to a program that could start it */
int act_homemade(const char *path)
{
    char real[ACT_PATH];
    return act_unread(path) || act_made(path) || (!act_resolve(path, real, sizeof real) && act_made(real));
}

/* a script's text (how 2), a sed or awk program, any longer word (how 1: the command writes, 0: it reads): every path in it,
 * and the programs that are never meant as a plain word.  It finds what stands there, not what a program puts together while
 * it runs. */
const char *never_in_text(const char *p, int n, int how)
{
    static const char *const words[] = { "mkfs", "wipefs", "blkdiscard", "sfdisk", "fdisk", "parted", "dv-install", "netboot-once", "bootslot", "coreswap", "livepatch", "mkswap", "modload", "drive-to-ext4", "of=/dev", 0 };
    char w[ACT_PATH];
    const char *is;
    for (int i = 0; i < n; i++) {
        for (int k = 0; words[k]; k++) {
            int l = (int)strlen(words[k]);
            if (p[i] == words[k][0] && i + l <= n && !memcmp(p + i, words[k], (size_t)l) && (!i || !(k_isalnum((uint8_t)p[i - 1]) || p[i - 1] == '_'))) return "it names a program or a place that DeviBuilder leaves alone";
        }
        if (p[i] != '/') continue;
        const char *home = i && (p[i - 1] == '~' || (i > 4 && !memcmp(p + i - 5, "$HOME", 5)) || (i > 6 && !memcmp(p + i - 7, "${HOME}", 7))) ? "/home/user" : "";
        if (i && !*home && !strchr(" \t\r\n\"'`=(,:;<>|&[{+!@", p[i - 1])) continue;
        int l = 0;
        while (i + l < n && !strchr(" \t\r\n\"'`,;<>|&(){}[]", p[i + l])) l++;
        if (l > 1 && p[i + 1] == '/' && i && p[i - 1] == ':' && (i < 5 || memcmp(p + i - 5, "file", 4))) { i += l; continue; }     /* https://... */
        int h = (int)strlen(home);
        if (l + h < 2 || l + h >= (int)sizeof w) continue;
        memcpy(w, home, (size_t)h);
        memcpy(w + h, p + i, (size_t)l);
        w[h + l] = 0;
        if ((is = how == 1 ? never_write(w, 0) : never_touch(w))) return is;
        if (how == 2 && act_homemade(w)) return "it names something that was made here, or a program that no package brought; that runs behind its fence only";
        i += l - 1;
    }
    return 0;
}

/* ------------------------------------------------------------ files */
static int walk_secret(const char *dir, int depth, int *left)
{
    int err, r = 0;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &err);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    if (!d || !e || depth > 24) { if (d) vfs_close(d); kmfree(e); return d && e ? 1 : 0; }
    while (!r && vfs_readdir(d, e) == 1) {
        char p[ACT_PATH];
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) continue;
        if (--*left < 0 || (size_t)ksnprintf(p, sizeof p, "%s/%s", strcmp(dir, "/") ? dir : "", e->name) >= sizeof p) r = 1;
        else if (e->type != VFS_DT_LNK && never_touch(p)) r = 1;
        else if (e->type == VFS_DT_DIR) r = walk_secret(p, depth + 1, left);
    }
    vfs_close(d);
    kmfree(e);
    return r;
}

int tree_secret(const char *dir)
{
    int left = 20000;
    return walk_secret(dir, 0, &left);
}

int plain_text(const char *p, int n, int lines)
{
    for (int i = 0; i < n; ) {
        uint32_t cp;
        int l = 1;
        if ((uint8_t)p[i] < 0x80) cp = (uint8_t)p[i];
        else if ((l = utf8_decode(p + i, (size_t)(n - i), &cp)) < 2) return 0;
        if (cp < 0x20 && !(lines && (cp == '\n' || cp == '\t'))) return 0;
        /* what is not seen, or turns the text round: the card would show something else than what runs */
        if ((cp >= 0x7F && cp <= 0xA0) || cp == 0xAD || cp == 0x34F || cp == 0x61C || cp == 0x115F || cp == 0x1160 || (cp >= 0x17B4 && cp <= 0x17B5) || (cp >= 0x180B && cp <= 0x180F) ||
            (cp >= 0x2000 && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202F) || (cp >= 0x205F && cp <= 0x206F) || cp == 0x3000 || cp == 0x3164 || (cp >= 0xFE00 && cp <= 0xFE0F) ||
            cp == 0xFEFF || cp == 0xFFA0 || (cp >= 0xFFF0 && cp <= 0xFFFB) || cp >= 0xE0000) return 0;
        i += l;
    }
    return 1;
}

int file_was(const char *path, struct was *w)
{
    struct vfs_stat st;
    memset(w, 0, sizeof *w);
    int r = vfs_lstat(path, &st);
    if (r == -ENOENT) return 0;
    if (r) return r;
    w->there = 1;
    w->ino = st.ino;
    w->size = st.size;
    w->mtime = st.mtime;
    w->ctime = st.ctime;
    w->mode = st.mode;
    return 0;
}

int file_sha(const char *path, uint64_t max, uint8_t out[32])
{
    static uint8_t b[16384];
    struct sha256_ctx h;
    uint64_t sum = 0;
    long n;
    int fd = dv_open(path, O_NOFOLLOW | DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
    if (fd < 0) return fd;
    sha256_init(&h);
    while ((n = dv_read(fd, b, sizeof b)) > 0) {
        if ((sum += (uint64_t)n) > max) { n = -EFBIG; break; }
        sha256_update(&h, b, (size_t)n);
    }
    dv_close(fd);
    sha256_final(&h, out);
    return n < 0 ? (int)n : 0;
}
