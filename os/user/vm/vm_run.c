/* vm_run.c -- Virtual Machines: starting QEMU and talking to it, for the window (vm.c) and for the command:
 *
 *   dv-vm list             a line for each machine: NAME STATE SECONDS (off starting running stopping paused; how long, 0 when off)
 *   dv-vm start NAME       ends when QEMU is up (0) or says in one sentence on stderr why not (1)
 *   dv-vm shutdown NAME    presses its power button, and ends at once
 *   dv-vm poweroff NAME    pulls the plug
 *   dv-vm before-off ...   DeviOS itself turns off (vm_off.c)
 *
 * The command needs no window and no desktop.  QEMU has two monitors: NAME.qmp is the window's, which stays on it; NAME.ctl is for the command, one call at a
 * time. In the run folder (XDG_RUNTIME_DIR) beside them. */
#include "vm.h"

#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_setsid 112
char vm_dir[256], vm_rt[100];
int have_kvm;

int exists(const char *p) { struct vfs_stat st; return vfs_stat(p, &st) == 0; }
void rt_path(char *out, size_t cap, const char *name, const char *end) { ksnprintf(out, cap, "%s/vm-%s.%s", vm_rt, name, end); }

/* ------------------------------------------------------------ other programs */
/* starts av[0]; what it says goes to fd out (-1: nowhere).  own: it lives on when this program ends */
int launch(char *const *av, int out, int own)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return (int)pid;
    int nul = dv_open("/dev/null", 2, 0);
    if (own) dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    if (nul >= 0) { dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0); if (out < 0) out = nul; }
    if (out >= 0) { dv_syscall(NR_dup2, out, 1, 0, 0, 0, 0); dv_syscall(NR_dup2, out, 2, 0, 0, 0, 0); }
    dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
    dv_exit_group(127);
}
int run_wait(char *const *av, int out)
{
    int st = 0;
    long r, pid = launch(av, out, 0);
    if (pid < 0) return (int)pid;
    while ((r = dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0)) == -EINTR) { }
    return r < 0 ? (int)r : (st & 127) ? 128 : (st >> 8 & 255);
}
static void env_default(const char *name, const char *val)
{
    static char *env[130], text[4][160];
    static int used;
    int n = 0;
    if (dv_getenv(name) || used >= 4) return;
    while (dv_environ[n] && n < 128) { env[n] = dv_environ[n]; n++; }
    ksnprintf(text[used], sizeof text[0], "%s=%s", name, val);
    env[n++] = text[used++];
    env[n] = 0;
    dv_environ = env;
}
void vm_paths(void)
{
    env_default("HOME", "/home/user");
    env_default("XDG_RUNTIME_DIR", "/run/user/0");
    env_default("WAYLAND_DISPLAY", "wayland-0");
    env_default("PATH", "/usr/bin:/bin");
    ksnprintf(vm_dir, sizeof vm_dir, "%s/Virtual Machines", dv_getenv("HOME"));
    strlcpy(vm_rt, dv_getenv("XDG_RUNTIME_DIR"), sizeof vm_rt);
    if (vm_dir[0] != '/' || !strcmp(dv_getenv("HOME"), "/") || !strcmp(dv_getenv("HOME"), "/root")) strlcpy(vm_dir, "/home/user/Virtual Machines", sizeof vm_dir);
}
static int have_sound(void)
{
    static struct vfs_dirent de;
    vfs_file *d = vfs_open("/dev/snd", O_RDONLY, 0, 0);
    size_t n;
    int yes = 0;
    while (d && vfs_readdir(d, &de) > 0) if (!strncmp(de.name, "pcm", 3) && (n = strlen(de.name)) && de.name[n - 1] == 'p') yes = 1;
    if (d) vfs_close(d);
    return yes && exists("/usr/lib/qemu/audio-alsa.so");
}
void look_kvm(void)
{
    static char *const av[] = { "/usr/bin/modload", "kvm", 0 };
    static int tried;
    if (!exists("/dev/kvm") && !tried) { tried = 1; run_wait(av, -1); }      /* there is none on a processor that cannot do it */
    int fd = dv_open("/dev/kvm", 2 | DV_O_CLOEXEC, 0);
    have_kvm = fd >= 0;
    if (fd >= 0) dv_close(fd);
}

/* ------------------------------------------------------------ the machines' files */
int vm_save(const struct vm *m)
{
    char p[400], q[404];
    ksnprintf(p, sizeof p, "%s/%s.conf", vm_dir, m->name);
    ksnprintf(q, sizeof q, "%s~", p);
    int r = vfs_write_all(q, m->conf, strlen(m->conf));
    return r < 0 ? r : vfs_rename(q, p);
}
int vm_load(struct vm *m, const char *name)                       /* 0, or -1: there is none */
{
    char p[400];
    void *data = 0;
    size_t len = 0;
    memset(m, 0, sizeof *m);
    m->fd = -1;
    ksnprintf(p, sizeof p, "%s/%s.conf", vm_dir, name);
    if (!name_ok(name) || vfs_read_all(p, &data, &len, CONF_MAX - 1) < 0) return -1;
    memcpy(m->conf, data, len);
    m->conf[len] = 0;
    kmfree(data);
    strlcpy(m->name, name, sizeof m->name);
    return 0;
}
/* the next machine in the folder d (vfs_open(vm_dir)): its name, or 0 */
const char *vm_next(vfs_file *d, char *name, size_t cap)
{
    static struct vfs_dirent de;
    while (d && vfs_readdir(d, &de) > 0) {
        size_t n = strlen(de.name);
        if (n < 6 || n > 37 || strcmp(de.name + n - 5, ".conf")) continue;
        strlcpy(name, de.name, n - 4 < cap ? n - 4 : cap);
        if (name_ok(name)) return name;
    }
    return 0;
}

/* ------------------------------------------------------------ QEMU's monitor */
int vm_connect(const char *name, const char *which)               /* which: "qmp" or "ctl"; an fd, or < 0 when it does not run */
{
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    ksnprintf(a.path, sizeof a.path, "%s/vm-%s.%s", vm_rt, name, which);
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) return fd;
    int r = dv_connect(fd, &a, sizeof a);
    if (r < 0) { dv_close(fd); return r; }
    return fd;
}
void vm_tell(int fd, const char *cmd)
{
    char b[120];
    ksnprintf(b, sizeof b, "{\"execute\":\"%s\"}\n", cmd);
    if (fd >= 0) dv_write(fd, b, strlen(b));
}
/* reads lines until one has want in it (1), one is an error (0), QEMU goes or ms are over (-1) */
int hear(int fd, const char *want, char *l, size_t cap, int ms)
{
    size_t n = 0;
    uint64_t end = clock_ms() + (uint64_t)ms;
    for (;;) {
        struct dv_pollfd p = { fd, DV_POLLIN, 0 };
        int64_t left = (int64_t)(end - clock_ms());
        char c;
        if (left <= 0 || dv_poll(&p, 1, (int)left) <= 0) return -1;
        if (dv_read(fd, &c, 1) != 1) return -1;
        if (c != '\n') { if (n < cap - 1) l[n++] = c; continue; }
        l[n] = 0;
        n = 0;
        if (strstr(l, want)) return 1;
        if (strstr(l, "\"error\"")) return 0;
    }
}
int ctl_open(const char *name)                             /* the command's monitor, ready for a command; < 0: it does not run or does not answer */
{
    char l[2048];
    int fd = vm_connect(name, "ctl");
    if (fd < 0) return fd;
    if (hear(fd, "\"QMP\"", l, sizeof l, 3000) == 1) {
        vm_tell(fd, "qmp_capabilities");
        if (hear(fd, "\"return\"", l, sizeof l, 3000) == 1) return fd;
    }
    dv_close(fd);
    return -EAGAIN;
}
void vm_button(const char *name, int fd)                          /* its power button; the mark tells everybody that it was pressed */
{
    char p[200];
    rt_path(p, sizeof p, name, "stop");
    vfs_write_all(p, "1\n", 2);
    vm_tell(fd, "cont");
    vm_tell(fd, "system_powerdown");
}
static int vm_pid(const char *name)                               /* its QEMU's number, 0 when there is none */
{
    char p[200];
    void *data = 0;
    size_t len = 0;
    int pid = 0;
    rt_path(p, sizeof p, name, "pid");
    if (vfs_read_all(p, &data, &len, 20) < 0) return 0;
    for (size_t i = 0; i < len && ((char *)data)[i] >= '0' && ((char *)data)[i] <= '9'; i++) pid = pid * 10 + ((char *)data)[i] - '0';
    kmfree(data);
    ksnprintf(p, sizeof p, "/proc/%d/comm", pid);                 /* the number may be another program's by now (DeviOS has no cmdline of others) */
    data = 0;
    if (pid < 2 || vfs_read_all(p, &data, &len, 256) < 0) return 0;
    if (!strstr((char *)data, "qemu-system")) pid = 0;
    kmfree(data);
    return pid;
}
void vm_kill(const char *name) { int pid = vm_pid(name); if (pid) dv_kill(pid, 9); }      /* whatever QEMU does: it ends */
int vm_alive(const char *name)                                    /* also one that has only just started, or does not answer */
{
    if (vm_pid(name)) return 1;
    int fd = vm_connect(name, "ctl");
    if (fd >= 0) dv_close(fd);
    return fd >= 0;
}
int vm_last_words(const char *name, char *out, size_t cap)        /* the last thing QEMU said before it ended */
{
    char p[200];
    void *data = 0;
    size_t len = 0;
    int found = 0;
    rt_path(p, sizeof p, name, "log");
    if (vfs_read_all(p, &data, &len, 256 * 1024) < 0) return 0;
    char *b = data;
    for (char *l = b, *e; l < b + len; l = e + 1) {
        for (e = l; e < b + len && *e != '\n'; e++) { }
        *e = 0;                                                   /* there is a 0 behind the last one already */
        if (!strncmp(l, "qemu-system-x86_64: ", 20) && strncmp(l + 20, "warning", 7) && strncmp(l + 20, "terminating", 11)) { strlcpy(out, l + 20, cap); found = 1; }
    }
    kmfree(data);
    return found;
}

/* ------------------------------------------------------------ start */
static int changes_make(struct vm *m, const char *image, const char *fmt)
{
    char p[400], f[48], st[48];
    ksnprintf(f, sizeof f, "%s.changes.qcow2", m->name);
    ksnprintf(p, sizeof p, "%s/%s", vm_dir, f);
    char *av[] = { QEMU_IMG, "create", "-q", "-f", "qcow2", "-F", (char *)fmt, "-b", (char *)image, p, 0 };
    if (image_stamp(image, st, sizeof st) < 0) return -ENOENT;
    if (run_wait(av, -1)) return -EIO;
    kv_set(m->conf, sizeof m->conf, "CHANGES", f);
    kv_set(m->conf, sizeof m->conf, "STAMP", st);
    return vm_save(m);
}
static int image_busy(const struct vm *m, const char *image, char *who, size_t cap)      /* another machine runs from the same image */
{
    static struct vm o;
    char v[512];
    vfs_file *d = vfs_open(vm_dir, O_RDONLY, 0, 0);
    int fd = -1;
    while (fd < 0 && vm_next(d, who, cap)) {
        if (!strcmp(who, m->name) || vm_load(&o, who) || !kv_get(o.conf, "DISK", v, sizeof v) || strcmp(v, image)) continue;
        fd = vm_connect(who, "ctl");
    }
    if (d) vfs_close(d);
    if (fd >= 0) dv_close(fd);
    return fd >= 0;
}
static int lan_ok(char *why, size_t cap)
{
    char *t = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/vmnet", (void **)&t, &n, 4096) < 0) { strlcpy(why, "This DeviOS cannot give a machine an address of its own on your network yet. Press Change and put it behind this computer.", cap); return 0; }
    char *e = strchr(t, '\n');
    if (e) *e = 0;
    int ok = strncmp(t, "no ", 3) != 0;
    if (!ok) ksnprintf(why, cap, "%s Press Change and put the machine behind this computer.", t + 3);
    kmfree(t);
    return ok;
}
static int vnc_password(const struct vm *m, char *p, size_t cap)  /* NAME.vncpass without its line end, for QEMU: 1 when p is that file */
{
    char *t = 0;
    size_t n = 0, k = 0;
    ksnprintf(p, cap, "%s/%s.vncpass", vm_dir, m->name);
    if (vfs_read_all(p, (void **)&t, &n, 256) < 0) return 0;
    while (k < n && k < 8 && t[k] > ' ' && t[k] < 127) k++;       /* the VNC protocol takes 8 characters */
    rt_path(p, cap, m->name, "vncpw");
    dv_unlink(p);
    int fd = k ? dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600) : -1;
    if (fd >= 0) { if (dv_write(fd, t, k) != (long)k) k = 0; dv_close(fd); }
    kmfree(t);
    return fd >= 0 && k;
}
/* The other system on this computer has put a machine's changes into the image: it says so
 * in IMAGE.merged, one line "SIZE:MTIME" (image_stamp) for each changes file that it has taken, # starts a comment */
static int changes_merged(const char *image, const char *changes)
{
    char p[520], st[48];
    void *d = 0;
    size_t n = 0;
    int yes = 0;
    ksnprintf(p, sizeof p, "%s.merged", image);
    if (image_stamp(changes, st, sizeof st) < 0 || vfs_read_all(p, &d, &n, 1u << 20) < 0) { kmfree(d); return 0; }
    size_t l = strlen(st);
    for (const char *s = d, *end = s + n; s < end && !yes; ) {
        const char *e = memchr(s, '\n', (size_t)(end - s));
        size_t k = (size_t)((e ? e : end) - s);
        while (k && (s[k - 1] == '\r' || s[k - 1] == ' ')) k--;
        yes = k == l && !memcmp(s, st, l);
        if (!e) break;
        s = e + 1;
    }
    kmfree(d);
    return yes;
}

/* 0: QEMU is started (m->pid), VM_CHANGED: the image is not what m's changes were made from (fresh = 1 throws them away), -1: why says why not */
int vm_start(struct vm *m, int fresh, char *why, size_t cap)
{
    char image[512], w[300], p[400], st[48], fmt[12], pw[200];
    int fd;
    if (!exists(QEMU) || !exists(QEMU_IMG)) { strlcpy(why, "QEMU is not there yet. Open Virtual Machines and press Get QEMU.", cap); return -1; }
    if ((fd = vm_connect(m->name, "qmp")) >= 0) { dv_close(fd); strlcpy(why, "It runs already.", cap); return -1; }
    kv_get(m->conf, "DISK", image, sizeof image);
    if (!exists(image)) { strlcpy(why, "The image is not there. Is its drive connected? Files shows the drives under Computer.", cap); return -1; }
    if (image_busy(m, image, w, sizeof w)) { ksnprintf(why, cap, "The machine %s runs from this image now. Shut it down first.", w); return -1; }
    if (!kv_get(m->conf, "FORMAT", fmt, sizeof fmt)) {            /* a file put here by hand */
        const char *f = image_format(image);
        if (!f) { strlcpy(why, "The image cannot be read.", cap); return -1; }
        kv_set(m->conf, sizeof m->conf, "FORMAT", f);
        strlcpy(fmt, f, sizeof fmt);
        vm_save(m);
    }
    if (kv_get(m->conf, "CHANGES", w, sizeof w)) {
        ksnprintf(p, sizeof p, "%s/%s", vm_dir, w);
        int none = !exists(p);
        if (!none && !fresh && kv_get(m->conf, "STAMP", w, sizeof w) && image_stamp(image, st, sizeof st) == 0 && strcmp(st, w)) {
            if (changes_merged(image, p)) {                       /* they are in the image: a new file, the old one is kept (the last one) */
                char q[430];
                ksnprintf(q, sizeof q, "%s/%s.changes.merged.qcow2", vm_dir, m->name);
                if (!vfs_rename(p, q)) { none = 1; klog(KLOG_INFO, "vm: the changes are in the image now: a new file for them, the old one is kept"); }
            }
            if (!none) {
                strlcpy(why, "The image was changed by something else since this machine last ran. Open Virtual Machines to decide.", cap);
                return VM_CHANGED;
            }
        }
        if ((none || fresh) && changes_make(m, image, fmt) < 0) { strlcpy(why, "The file for its changes could not be made. Is the drive full?", cap); return -1; }
    } else if (!image_writable(image)) {
        strlcpy(why, "This machine writes into its image, but the drive with the image can only be read here. Press Change and let the image stay as it is.", cap);
        return -1;
    }
    int mem = kv_num(m->conf, "RAM_MB", 128, 1 << 20, 2048), total = (int)mem_total_mb();
    if (mem > total - 700) { ksnprintf(why, cap, "The machine wants %d MB of memory and this computer has %d MB. Press Change and give it less.", mem, total); return -1; }
    if (kv_get(m->conf, "FIRMWARE", w, sizeof w) && !strcmp(w, "efi")) {
        ksnprintf(p, sizeof p, "%s/%s.efi", vm_dir, m->name);      /* its own copy of what UEFI remembers */
        if (!kv_get(m->conf, "EFI_VARS", w, sizeof w) || strcmp(w, p) || !exists(p)) {
            void *data = 0;
            size_t len = 0;
            if (vfs_read_all(w[0] && strcmp(w, p) ? w : EFI_VARS, &data, &len, 8u << 20) < 0 || vfs_write_all(p, data, len) < 0) { kmfree(data); strlcpy(why, "The settings for UEFI could not be made.", cap); return -1; }
            kmfree(data);
            kv_set(m->conf, sizeof m->conf, "EFI_VARS", p);
            vm_save(m);
        }
    }
    if (kv_get(m->conf, "NET", w, sizeof w) && !strcmp(w, "lan") && !lan_ok(why, cap)) return -1;
    look_kvm();
    struct vm_opts o = { have_kvm, have_sound(), 0, 0 };
    ksnprintf(p, sizeof p, "%s/%s", vm_rt, dv_getenv("WAYLAND_DISPLAY"));
    o.window = exists(p) && exists("/usr/lib/qemu/ui-gtk.so") && !(kv_get(m->conf, "WINDOW", w, sizeof w) && !strcmp(w, "no"));
    if (kv_get(m->conf, "VNC", w, sizeof w) && vnc_password(m, pw, sizeof pw)) o.vncpw = pw;
    if (!o.window && !o.vncpw && kv_get(m->conf, "WINDOW", w, sizeof w) == 0 && !exists("/usr/lib/qemu/ui-gtk.so")) { strlcpy(why, "QEMU's window is not there. Open Virtual Machines and press Get QEMU.", cap); return -1; }
    char **av = vm_argv(m, &o, why, cap);
    if (!av) return -1;
    static const char *const old[] = { "qmp", "ctl", "stop", "pid" };
    for (int i = 0; i < 4; i++) { rt_path(p, sizeof p, m->name, old[i]); dv_unlink(p); }
    rt_path(p, sizeof p, m->name, "log");
    int log = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    m->pid = launch(av, log, 1);
    if (log >= 0) dv_close(log);
    if (m->pid < 0) { m->pid = 0; strlcpy(why, "It could not be started: there is not enough memory.", cap); return -1; }
    klog(KLOG_INFO, "vm: starts a machine, pid %d, %s%s%s", m->pid, have_kvm ? "kvm" : "emulated", o.window ? ", window" : "", o.vncpw ? ", vnc" : "");
    return 0;
}
void vm_up(const char *name)                                      /* QEMU has read it by now */
{
    char p[200];
    rt_path(p, sizeof p, name, "vncpw");
    dv_unlink(p);
}

/* ------------------------------------------------------------ the command */
static void out(int fd, const char *s) { dv_write(fd, s, strlen(s)); }
static void list_one(const char *name)
{
    char b[120], l[2048], p[200];
    const char *s = "off";
    struct vfs_stat st;
    long sec = 0;
    int fd = vm_connect(name, "ctl");
    if (fd >= 0) {
        dv_close(fd);
        s = "starting";
        if ((fd = ctl_open(name)) >= 0) {
            vm_tell(fd, "query-status");
            rt_path(p, sizeof p, name, "stop");
            if (hear(fd, "\"return\"", l, sizeof l, 3000) == 1) s = exists(p) ? "stopping" : strstr(l, "\"running\": true") ? "running" : "paused";
            dv_close(fd);
        }
        rt_path(p, sizeof p, name, "pid");
        if (vfs_stat(p, &st) == 0) sec = (long)(clock_time() - st.mtime);
        if (sec < 0) sec = 0;
    }
    ksnprintf(b, sizeof b, "%s %s %ld\n", name, s, sec);
    out(1, b);
}
int vm_command(int argc, char **argv)                             /* -1: argv is no command of ours */
{
    static struct vm m;
    char name[40], why[260];
    int fd, st;
    if (argc < 2) return -1;
    if (!strcmp(argv[1], "before-off")) return vm_before_off(argc, argv);
    vm_paths();
    if (!strcmp(argv[1], "list")) {
        vfs_file *d = vfs_open(vm_dir, O_RDONLY, 0, 0);
        while (vm_next(d, name, sizeof name)) list_one(name);
        if (d) vfs_close(d);
        return 0;
    }
    int start = !strcmp(argv[1], "start"), down = !strcmp(argv[1], "shutdown"), off = !strcmp(argv[1], "poweroff");
    if (!start && !down && !off) return -1;
    if (argc != 3 || vm_load(&m, argv[2])) { out(2, "There is no machine of that name.\n"); return 1; }
    if (!start) {
        fd = ctl_open(m.name);
        if (fd == -EAGAIN && off) { vm_kill(m.name); return 0; }
        if (fd < 0) { out(2, fd == -EAGAIN ? "It does not answer.\n" : "It does not run.\n"); return 1; }
        if (down) { vm_button(m.name, fd); hear(fd, "POWERDOWN", why, sizeof why, 1000); }
        else { vm_tell(fd, "quit"); while (hear(fd, "\"SHUTDOWN\"", why, sizeof why, 20000) >= 0) { } vm_kill(m.name); }
        dv_close(fd);
        return 0;
    }
    if (vm_start(&m, 0, why, sizeof why)) { out(2, why); out(2, "\n"); return 1; }
    for (int i = 0; i < 300; i++) {                               /* half a minute at most */
        if (dv_syscall(NR_wait4, m.pid, (long)&st, 1, 0, 0, 0) == m.pid) {
            if (!vm_last_words(m.name, why, sizeof why)) strlcpy(why, "It did not start.", sizeof why);
            vm_up(m.name);
            out(2, why); out(2, "\n");
            return 1;
        }
        if ((fd = ctl_open(m.name)) >= 0) { dv_close(fd); vm_up(m.name); return 0; }
        dv_sleep_ms(100);
    }
    out(2, "QEMU does not answer.\n");
    return 1;
}
