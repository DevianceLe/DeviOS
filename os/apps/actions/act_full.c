/* act_full.c -- Full mode: the owner has clicked once in the keeper's window (kp_os.c, os_full) that nothing asks them any more.  Then act_never.c's
 * long lists do not count, commands are not read by act_shell.c, and what is asked for runs at once (act_go).  THIS FILE IS THE ONE PLACE THAT SAYS
 * WHAT STAYS SHUT ALL THE SAME, because it cannot be undone or taken back:
 *
 *     SHUT_DRIVES    erasing, formatting or partitioning a drive
 *     SHUT_KEYS      the keys for updates and packages, and the list of the trusted ones
 *     SHUT_SIGNINS   saved passwords and sign-ins: Wi-Fi, the login's files, those of other programs, private keys
 * ask the owner whether they want these open too.  Then it is a 0 here, and the sentence about it in bld_about.c and on the switch's
 * card (kp_os.c).  SHUT_RECORD is ours: what DeviBuilder did is written down for the owner, and its switches are not for the model to turn.
 *
 * HOW FAR IT HOLDS.  The typed actions name one file or one program, and those are judged by their real names: that holds.  A command runs as the
 * administrator, without a fence, and here only its words are looked at, the files they name, and the scripts among those.  That keeps out mistakes
 * and what is asked for openly.  A command that puts a name together while it runs, or a program that was just built, gets past it.  Only linux.ko
 * could hold that (docs/keeper.md).  The lists themselves are those of act_never.c and secret_path(). */
#include "act_int.h"
#include "act_click.h"

int act_full;
enum { SHUT_DRIVES = 1, SHUT_KEYS = 1, SHUT_SIGNINS = 1, SHUT_RECORD = 1 };

static const char DRIVE[] = "erasing, formatting or partitioning a drive stays shut in Full mode too, because nothing brings it back";
static const char KEY[] = "the keys for updates and packages stay shut in Full mode too";
static const char SIGN[] = "saved passwords, sign-ins and private keys stay shut in Full mode too";
static const char RECORD[] = "DeviBuilder's own record of what it did, and its switches, are not changed from here";

static int has_any(const char *s, const char *set) { for (; *s; s++) if (strchr(set, *s)) return 1; return 0; }
static int one_of(const char *const *l, const char *s) { for (; *l; l++) if (!strcmp(*l, s)) return 1; return 0; }
static int below(const char *p, const char *top) { size_t l = strlen(top); return !strncmp(p, top, l) && (!p[l] || p[l] == '/'); }

/* the drives' own files: whoever writes there writes past the files on them */
static int drive(const char *p)
{
    static const char *const d[] = { "sd", "hd", "vd", "nvme", "mmcblk", "dm-", "md", "disk", "mapper", 0 };
    if (strncmp(p, "/dev/", 5)) return 0;
    for (int i = 0; d[i]; i++) if (!strncmp(p + 5, d[i], strlen(d[i]))) return 1;
    return has_any(p + 5, "*?[{");
}

const char *full_path(const char *path)
{
    char real[ACT_PATH];
    if (act_resolve(path, real, sizeof real)) strlcpy(real, path, sizeof real);
    for (int i = 0; i < 2; i++) {
        const char *p = i ? real : path, *is = never_place(p);
        if (SHUT_RECORD && (below(p, "/var/lib/devios/own") || below(p, "/var/lib/devios/devibuilder") || below(p, act_dir))) return RECORD;
        if (SHUT_DRIVES && (drive(p) || (is && !strcmp(is, INST_FILE)))) return DRIVE;
        if (SHUT_KEYS && is && !strcmp(is, KEYS)) return KEY;
        if (SHUT_SIGNINS && is && !strcmp(is, WHO)) return SIGN;
        /* the system's own places have no sign-ins, and the names in the source mean nothing: user/wifi/ */
        /* private-open: the owner's private files are open to DeviBuilder (secret_path says 0 then); in Full mode,
         * where nobody looks first, this computer's own sign-ins and keys outside the home folders stay shut all the same */
        if (SHUT_SIGNINS && !below(p, "/dev") && !below(p, "/proc") && !below(p, "/sys") && !below(p, "/run") && !below(p, "/home/user/Projects") && !below(p, "/usr") &&
            (private_shut() ? secret_path(p) : !below(p, "/home") && secret_path_any(p))) return SIGN;
    }
    return 0;
}

const char *full_program(const char *b)
{
    static const char *const harmless[] = { "dd", "mount", "umount", "losetup", "swapon", "swapoff", "partprobe", "fstrim", 0 };      /* a drive as their target is found by its path */
    static const char *const erases[] = { "dv-install", "netboot-once", 0 };
    static const char *const signs[] = { "passwd", "chpasswd", "useradd", "usermod", "adduser", "dv-login", 0 };
    const char *is = never_listed(b);
    if (SHUT_DRIVES && ((is && !strcmp(is, DISK) && !one_of(harmless, b)) || one_of(erases, b))) return DRIVE;
    return SHUT_SIGNINS && one_of(signs, b) ? SIGN : 0;
}

/* a package, or a program of the Start menu: only the installer, which erases a drive, and the keys */
int full_name(const char *n)
{
    static const char *const keys[] = { "data-apk-keys", "data-ca", 0 }, *const inst[] = { "install", "pkg-install", "mod-install", 0 };
    return (SHUT_KEYS && one_of(keys, n)) || (SHUT_DRIVES && one_of(inst, n));
}

/* ------------------------------------------------------------ a command */
static int source(const char *b)                            /* xfs_write.c is a file, not the program xfs_something */
{
    static const char *const end[] = { ".c", ".h", ".o", ".ko", ".md", ".txt", ".mk", ".asm", ".log", ".html", ".json", 0 };
    size_t n = strlen(b);
    for (int i = 0; end[i]; i++) if (n > strlen(end[i]) && !strcmp(b + n - strlen(end[i]), end[i])) return 1;
    return 0;
}

static const char *pattern(const char *f)                   /* the files a pattern means now */
{
    char dir[ACT_PATH], p[ACT_PATH];
    const char *pat = strrchr(f, '/'), *is = 0;
    int err;
    if (!pat) return 0;
    memcpy(dir, f, (size_t)(pat - f));
    dir[pat - f] = 0;
    pat++;
    if (has_any(dir, "*?[")) return 0;
    vfs_file *d = vfs_open(dir[0] ? dir : "/", O_RDONLY | O_DIRECTORY, 0, &err);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    while (d && e && !is && vfs_readdir(d, e) == 1)
        if (strcmp(e->name, ".") && strcmp(e->name, "..") && glob_match(pat, e->name) && (size_t)ksnprintf(p, sizeof p, "%s/%s", dir, e->name) < sizeof p) is = full_path(p);
    if (d) vfs_close(d);
    kmfree(e);
    return is;
}

static const char *script(const char *f, const char *dir, int depth)          /* a script that is named: its text too */
{
    struct vfs_stat st;
    char *d = 0;
    size_t n = 0, l = strlen(f);
    const char *is = 0;
    if (depth > 1 || vfs_stat(f, &st) || !S_ISREG(st.mode) || st.size > (256 << 10) || vfs_read_all(f, (void **)&d, &n, 256 << 10)) return 0;
    if (d && ((n > 2 && d[0] == '#' && d[1] == '!') || (l > 3 && (!strcmp(f + l - 3, ".sh") || !strcmp(f + l - 3, ".py"))))) is = full_text(d, (int)n, dir, depth + 1);
    kmfree(d);
    return is;
}

/* the text of a command or a script, word by word: every program, every path, and a relative name in the folder it is in then */
const char *full_text(const char *p, int n, const char *dir, int depth)
{
    static const char gap[] = " \t\r\n\"'`=(),;|&<>:";
    char *t = kmalloc(3 * ACT_PATH), *f = t + ACT_PATH, *at = f + ACT_PATH;
    const char *is = 0;
    int cd = 0, rm = 0, root = 0;                           /* cd: its folder comes next; rm, root: in one command that is all of the drive */
    if (!t) return "there is no memory to look at it";
    strlcpy(at, dir, ACT_PATH);
    for (int i = 0; i < n && !is; ) {
        int l = 0;
        if (strchr(gap, p[i])) { if (strchr(";|&\n", p[i])) rm = root = cd = 0; i++; continue; }
        for (; i < n && p[i] && !strchr(gap, p[i]); i++) if (p[i] != '\\' && l < ACT_PATH - 16) t[l++] = p[i];
        t[l] = 0;
        if (i < n && !p[i]) i++;
        if (!l) continue;
        const char *w = t, *b = strrchr(t, '/');
        b = b ? b + 1 : t;
        if (!source(b) && (is = full_program(b))) break;
        if (!strcmp(b, "rm") || !strcmp(t, "-delete")) rm = 1;
        if (!strcmp(t, "/") || !strcmp(t, "/*") || !strcmp(t, "/.")) root = 1;
        if (SHUT_DRIVES && rm && root) { is = DRIVE; break; }
        if (!strcmp(t, "cd")) { cd = 1; continue; }
        if (*w == '-' && !(w = strchr(w, '/'))) continue;    /* -o/etc/x */
        if (*w == '/' && w[1] == '/') continue;             /* https://... */
        if (*w == '~' && (!w[1] || w[1] == '/')) ksnprintf(f, ACT_PATH, "/home/user%s", w + 1);
        else if (!strncmp(w, "$HOME", 5)) ksnprintf(f, ACT_PATH, "/home/user%s", w + 5);
        else if (!strncmp(w, "${HOME}", 7)) ksnprintf(f, ACT_PATH, "/home/user%s", w + 7);
        else if (*w == '/') strlcpy(f, w, ACT_PATH);
        else ksnprintf(f, ACT_PATH, "%s/%s", strcmp(at, "/") ? at : "", w);
        if (cd) { cd = 0; strlcpy(at, f, ACT_PATH); }
        struct vfs_stat st;
        if (has_any(w, "*?[")) { if (*w == '/' && (is = full_path(f)) == DRIVE) break; is = pattern(f); }
        else if (*w == '/' || *w == '~' || *w == '$' || !vfs_lstat(f, &st)) { if (!(is = full_path(f))) is = script(f, at, depth); }
    }
    kmfree(t);
    return is;
}
