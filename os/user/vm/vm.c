/* vm.c -- Virtual Machines: other systems in a window (docs/virtual-machines.md).
 *
 * The window shows the owner's machines and what each is doing; QEMU (Alpine's, one process for each running machine) shows the machine itself in a window
 * of its own.  A machine outlives this window: QEMU runs in its own session, and a later start of this app finds it by its monitor's socket (vm_run.c), as it
 * finds one that the command `dv-vm start NAME` started. */
#include "vm.h"
#include "input.h"

#define NR_wait4  61
#define NR_getrandom 318
#define MAXVM 24
enum { C_NEW = 1, C_START, C_STOP, C_CHANGE, C_MORE, C_LIST, C_PLUG, C_PLUG_R, C_FRESH, C_FRESH_R, C_FORGET, C_FORGET_R, C_FOLDER, C_GET, C_STAMP_R, C_PAUSE,
       N_IMAGE, N_IMAGE_R, N_NAME, N_MEM, N_CPU, N_BOOT, N_NET, N_KEEP, N_KEEP_R, N_OK, N_CANCEL, N_CDROM, N_CDROM_R };

static ui_window *win;
static ui_widget *list, *b_new, *b_start, *b_stop, *b_change, *b_more, *l_name, *l_what, *l_image, *l_note, *b_get;
static struct vm vms[MAXVM];
static int nvm, cur = -1, have_qemu, getting, ask_i;
static char get_line[160];

static const char MACHINES[] = "Virtual Machines";
static void refresh(void);
static void say(const char *title, const char *text) { ui_message_box(win, title, text, UI_ICON_INFO, 0, 0, 0); }
static void path_of(char *out, size_t cap, const char *name, const char *end) { ksnprintf(out, cap, "%s/%s%s", vm_dir, name, end); }

/* ------------------------------------------------------------ the machines' files */
static int save(struct vm *m)
{
    int r = vm_save(m);
    if (r < 0) say(MACHINES, "The machine's file could not be written. Is the drive full?");
    return r;
}
static struct vm *vm_add(const char *name, const char *conf)
{
    if (nvm >= MAXVM) return 0;
    struct vm *m = &vms[nvm];
    memset(m, 0, sizeof *m);
    strlcpy(m->name, name, sizeof m->name);
    strlcpy(m->conf, conf, sizeof m->conf);
    m->fd = -1;
    nvm++;
    return m;
}
/* the files that this window does not have yet: at its start, and when somebody put one there */
static int load_all(void)
{
    static struct vm x;
    char name[40];
    int new = 0;
    vfs_file *d = vfs_open(vm_dir, O_RDONLY, 0, 0);
    while (vm_next(d, name, sizeof name)) {
        int have = 0;
        for (int i = 0; i < nvm; i++) have |= !strcmp(vms[i].name, name);
        if (!have && !vm_load(&x, name) && vm_add(name, x.conf)) new++;
    }
    if (d) vfs_close(d);
    return new;
}

/* ------------------------------------------------------------ QEMU's monitor: one line of JSON each way */
static void set_state(struct vm *m, int s) { m->state = s; m->t0 = clock_ms(); refresh(); }
static void tell(struct vm *m, const char *cmd) { vm_tell(m->fd, cmd); }
static void ended(struct vm *m)
{
    int quick = m->state == VM_STARTING;
    if (m->fd >= 0) { ui_unwatch_fd(m->fd); dv_close(m->fd); m->fd = -1; }
    if (m->pid > 0) m->old = m->pid;                              /* its monitor closes a moment before it ends: tick() sees it off */
    m->pid = 0;
    m->nin = 0;
    if (m->state != VM_STOPPING && !m->plug) { 
        char l[180];
        if (vm_last_words(m->name, l, sizeof l)) ksnprintf(m->note, sizeof m->note, "%s: %s", quick ? "It did not start" : "It stopped by itself", l);
        else strlcpy(m->note, quick ? "It did not start." : "It stopped by itself.", sizeof m->note);
    }
    else m->note[0] = 0;
    klog(KLOG_INFO, "vm: a machine ended%s", quick ? " before it was up" : "");
    m->plug = 0;
    set_state(m, VM_OFF);
}
static void heard(struct vm *m, const char *l)
{
    if (strstr(l, "\"QMP\"")) { tell(m, "qmp_capabilities"); tell(m, "query-status"); 
        char p[200];
        vm_up(m->name);
        rt_path(p, sizeof p, m->name, "stop");
        if (m->state == VM_STARTING) set_state(m, exists(p) ? VM_STOPPING : VM_RUNNING);
        return;
    }
    if (strstr(l, "\"event\": \"BLOCK_IO_ERROR\"")) {
        strlcpy(m->note, strstr(l, "\"nospace\": true") ? "The drive is full. Make room, then press Go on." : "Its drive could not be read or written.", sizeof m->note);
        refresh();
    } else if (strstr(l, "\"event\": \"STOP\"") || strstr(l, "\"status\": \"paused\"") || strstr(l, "\"status\": \"io-error\"")) { if (m->state == VM_RUNNING) set_state(m, VM_PAUSED); }
    else if (strstr(l, "\"event\": \"RESUME\"")) { m->note[0] = 0; set_state(m, VM_RUNNING); }
    else if (strstr(l, "\"event\": \"POWERDOWN\"")) { if (m->state == VM_RUNNING) set_state(m, VM_STOPPING); }
    else if (strstr(l, "\"event\": \"SHUTDOWN\"")) { if (m->state != VM_STOPPING) { m->plug = 1; set_state(m, VM_STOPPING); } }
    else if (strstr(l, "\"event\": \"GUEST_PANICKED\"")) { strlcpy(m->note, "The system in it has crashed.", sizeof m->note); refresh(); }
}
static void on_qmp(int fd, int re, void *arg)
{
    struct vm *m = arg;
    char b[2048];
    (void)re;
    long n = dv_read(fd, b, sizeof b);
    if (n == -EINTR || n == -EAGAIN) return;
    if (n <= 0) { ended(m); return; }
    for (long i = 0; i < n; i++) {
        if (b[i] != '\n') { if (m->nin < sizeof m->in - 1) m->in[m->nin++] = b[i]; continue; }
        m->in[m->nin] = 0;
        m->nin = 0;
        heard(m, m->in);
        if (m->fd != fd) return;
    }
}
static int find(struct vm *m)                                     /* its monitor answers: 1 */
{
    int fd = vm_connect(m->name, "qmp");
    if (fd < 0) return 0;
    dv_fcntl(fd, DV_F_SETFL, dv_fcntl(fd, DV_F_GETFL, 0) | DV_O_NONBLOCK);
    m->fd = fd;
    m->nin = 0;
    ui_watch_fd(fd, DV_POLLIN, on_qmp, m);
    return 1;
}

/* ------------------------------------------------------------ start and stop */
static void start(struct vm *m, int fresh)
{
    char why[260];
    static const char *const yn[] = { "Cancel", "Start fresh from the image" };
    if (m->state != VM_OFF || m->old) return;
    m->note[0] = 0;
    int r = vm_start(m, fresh, why, sizeof why);
    if (r == VM_CHANGED) {
        ask_i = (int)(m - vms);
        ui_message_box(win, m->name, "The image was changed by something else since this machine last ran, for example by another system on this computer. "
                       "What the machine had written fits the older image only and cannot be used any more.\n\nStart fresh throws that away. The image itself stays as it is.",
                       UI_ICON_WARNING, yn, 2, C_STAMP_R);
        return;
    }
    if (r) { say(m->name, why); return; }
    m->plug = 0;
    set_state(m, VM_STARTING);
}
static void stop(struct vm *m)
{
    if (m->fd < 0 || m->state == VM_OFF || m->state == VM_STARTING) return;
    vm_button(m->name, m->fd);
    if (m->state != VM_STOPPING) set_state(m, VM_STOPPING);
}
static void pull_plug(struct vm *m)
{
    int again = m->plug;
    m->plug = 1;
    tell(m, "quit");
    if (again || m->fd < 0) vm_kill(m->name);                     /* the second time: whatever it does */
    set_state(m, VM_STOPPING);
}
static void tick(void)
{
    static int n, was = -1;
    int busy = 0, slow = n++ % 6 == 0;                            /* every two or three seconds: what the command dv-vm did */
    if (slow && load_all()) refresh();
    for (int i = 0; i < nvm; i++) {
        struct vm *m = &vms[i];
        int st;
        if (m->old > 0 && dv_syscall(NR_wait4, m->old, (long)&st, 1, 0, 0, 0) != 0) m->old = 0;
        if (m->state == VM_OFF && !m->old && slow && find(m)) { m->note[0] = 0; m->plug = 0; set_state(m, VM_STARTING); }
        if (m->state == VM_OFF) continue;
        busy = 1;
        if (m->pid > 0 && dv_syscall(NR_wait4, m->pid, (long)&st, 1, 0, 0, 0) == m->pid) { m->pid = 0; if (m->fd < 0) { ended(m); continue; } }
        if (m->state == VM_STARTING && m->fd < 0) find(m);
        if (m->state == VM_STOPPING && !m->plug && !m->note[0] && clock_ms() - m->t0 > 60000) {
            strlcpy(m->note, "It has not reacted to its power button for a minute. Shut it down in its own window, or pull the plug under More.", sizeof m->note);
            refresh();
        }
    }
    if (busy != was) { was = busy; ui_window_set_title(win, busy ? "*Virtual Machines" : MACHINES); }   /* the star: an update waits with its restart */
}

/* ------------------------------------------------------------ the window */
static const char *state_text(const struct vm *m)
{
    switch (m->state) {
    case VM_STARTING: return "Starting";
    case VM_RUNNING:  return "Running";
    case VM_STOPPING: return m->plug ? "Going off" : "Shutting down";
    case VM_PAUSED:   return "Waiting";
    default:          return "Off";
    }
}
static void refresh(void)
{
    char b[700], v[512], os[60], w[80];
    if (!win || !ui_window_alive(win)) return;
    int keep = cur;
    ui_list_clear(list);
    for (int i = 0; i < nvm; i++) {
        struct vm *m = &vms[i];
        if (!kv_get(m->conf, "OS", os, sizeof os)) os[0] = 0;
        ksnprintf(b, sizeof b, "%s\t%s\t%s", m->name, state_text(m), os);
        ui_list_add(list, b, m->state == VM_OFF ? UI_ICON_DISK : UI_ICON_PROGRAM);
    }
    cur = keep < nvm ? keep : nvm - 1;
    if (cur >= 0) ui_list_select(list, cur);
    struct vm *m = cur >= 0 ? &vms[cur] : 0;
    ui_widget_show(b_get, !have_qemu);
    ui_widget_enable(b_get, !getting);
    ui_widget_enable(b_new, have_qemu);
    ui_widget_enable(b_start, have_qemu && m && (m->state == VM_OFF || m->state == VM_PAUSED));
    ui_widget_set_text(b_start, m && m->state == VM_PAUSED ? "Go on" : "Start");
    ui_widget_enable(b_stop, m && (m->state == VM_RUNNING || m->state == VM_PAUSED));
    ui_widget_enable(b_change, m && m->state == VM_OFF);
    ui_widget_enable(b_more, m != 0);
    if (!have_qemu) {
        ui_widget_set_text(l_name, "One part is missing");
        ui_widget_set_text(l_what, "Machines are run by QEMU, a free program from the Alpine catalog: 45 to 120 MB, once.");
        ui_widget_set_text(l_image, getting ? get_line : "");
        ui_widget_set_text(l_note, "");
        return;
    }
    if (!m) {
        ui_widget_set_text(l_name, "No machine yet");
        ui_widget_set_text(l_what, "Press New and pick a drive's image (qcow2, raw, vdi, vmdk) or an installer disc (iso).");
        ui_widget_set_text(l_image, "");
        ui_widget_set_text(l_note, "");
        return;
    }
    ui_widget_set_text(l_name, m->name);
    int mem = kv_num(m->conf, "RAM_MB", 128, 1 << 20, 2048), cpus = kv_num(m->conf, "CPUS", 1, 255, 2);
    if (mem % 1024) ksnprintf(w, sizeof w, "%d MB", mem); else ksnprintf(w, sizeof w, "%d GB", mem / 1024);
    int slow = !have_kvm;
    ksnprintf(b, sizeof b, "%d processor%s, %s of memory%s", cpus, cpus == 1 ? "" : "s", w, slow ? ". This computer has to imitate the processor: it will be slow." : "");
    ui_widget_set_text(l_what, b);
    kv_get(m->conf, "DISK", v, sizeof v);
    int leave = kv_get(m->conf, "CHANGES", w, sizeof w);
    ksnprintf(b, sizeof b, leave ? "%s stays as it is; changes go into a file of their own." : "Writes into %s.", v);
    ui_widget_set_text(l_image, b);
    ui_widget_set_text(l_note, m->note[0] ? m->note : m->state == VM_RUNNING ? "It has a window of its own (Ctrl+Alt+F: full screen). Stop shuts it down; closing its window does nothing." : "");
}

/* ------------------------------------------------------------ new, and change */
static const int mems[] = { 512, 1024, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576 };
static struct {
    ui_window *w; ui_widget *image, *name, *mem, *cpu, *boot, *net, *keep, *info, *b_image;
    int edit, iso, nmem, memv[12], pmem; char path[512], conf[CONF_MAX], ml[12][12], cl[33][4];
} N;
static void size_of(const char *path, char *out, size_t cap)
{
    struct vfs_stat st;
    out[0] = 0;
    if (vfs_stat(path, &st) < 0) return;
    if (st.size >> 30) ksnprintf(out, cap, "%u.%u GB", (unsigned)(st.size >> 30), (unsigned)((st.size & ((1u << 30) - 1)) * 10 >> 30));
    else ksnprintf(out, cap, "%u MB", (unsigned)((st.size + (1u << 20) - 1) >> 20));
}
/* An image whose first sector has no program in it starts with UEFI only. */
static int only_uefi(const char *path, const char *fmt)
{
    char in[540], out[200];
    void *data = 0;
    size_t len = 0;
    int code = 0;
    ksnprintf(in, sizeof in, "if=%s", path);
    ksnprintf(out, sizeof out, "of=%s/vm-first", vm_rt);
    char *av[] = { QEMU_IMG, "dd", "-U", "-f", (char *)fmt, "-O", "raw", "bs=512", "count=1", in, out, 0 };
    if (run_wait(av, -1) || vfs_read_all(out + 3, &data, &len, 4096) < 0) return 0;
    dv_unlink(out + 3);
    for (size_t i = 0; i < 440 && i < len; i++) if (((char *)data)[i]) code++;
    if (len < 512) code = 9;
    kmfree(data);
    return code < 9;
}
static void n_image(const char *path)
{
    char name[40], b[300], sz[24];
    const char *f = image_format(path), *s = strrchr(path, '/');
    size_t n = strlen(path);
    if (!f || !s) { ui_message_box(N.w, "New machine", "That file cannot be read.", UI_ICON_WARNING, 0, 0, 0); return; }
    if (n >= sizeof N.path - 4) return;
    strlcpy(N.path, path, sizeof N.path);
    ui_widget_set_text(N.image, path);
    N.iso = n > 4 && !strcasecmp(path + n - 4, ".iso");
    N.conf[0] = 0;
    N.pmem = 0;
    {                                                             /* a name from the file's */
        size_t k = 0;
        for (s++; *s && k < 28; s++) { char c = *s; if (c == '.' && !strchr(s + 1, '.')) break; if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (k && (c == '.' || c == '-' || c == '_'))) name[k++] = c; else if (k) name[k++] = '-'; }
        name[k] = 0;
        if (!k) strlcpy(name, "machine", sizeof name);
    }
    int taken = 0;
    for (int i = 0; i < nvm; i++) if (!strcmp(vms[i].name, name)) taken = 1;
    if (taken && strlen(name) < 30) strlcat(name, "-2", sizeof name);
    ui_widget_set_text(N.name, name);
    size_of(path, sz, sizeof sz);
    if (N.iso) ksnprintf(b, sizeof b, "An installer disc (%s). The machine gets a new, empty drive of 64 GB; it takes only the room that is used.", sz);
    else ksnprintf(b, sizeof b, "%s, %s.", f, sz);
    ui_widget_set_text(N.info, b);
    ui_widget_enable(N.keep, !N.iso);
    if (!N.iso) ui_widget_set_value(N.boot, only_uefi(path, f));
}
static int n_make(void)
{
    char name[80], b[600], mac[24];
    uint8_t r[3] = { 1, 2, 3 };
    struct vm *m;
    ui_widget_text(N.name, name, sizeof name);
    if (!N.path[0]) { ui_message_box(N.w, "New machine", "Choose an image first.", UI_ICON_INFO, 0, 0, 0); return 0; }
    if (!N.edit) {
        if (!name_ok(name)) { ui_message_box(N.w, "New machine", "The name can have letters, digits, dots, dashes and underscores, at most 32, and starts with a letter or a digit.", UI_ICON_INFO, 0, 0, 0); return 0; }
        for (int i = 0; i < nvm; i++) if (!strcmp(vms[i].name, name)) { ui_message_box(N.w, "New machine", "There is a machine with this name already.", UI_ICON_INFO, 0, 0, 0); return 0; }
        path_of(b, sizeof b, name, ".conf");
        if (exists(b) || nvm >= MAXVM) { ui_message_box(N.w, "New machine", "There are too many machines.", UI_ICON_INFO, 0, 0, 0); return 0; }
    }
    int keep = N.iso ? 0 : ui_widget_value(N.keep), efi = ui_widget_value(N.boot);
    if (!keep && !N.iso && !image_writable(N.path)) {
        ui_message_box(N.w, "New machine", "The drive with this image can only be read here, so the image has to stay as it is.", UI_ICON_INFO, 0, 0, 0);
        ui_widget_set_value(N.keep, 1);
        return 0;
    }
    if (N.edit) { m = &vms[cur]; }
    else {
        const char *f = image_format(N.path);
        if (!(m = vm_add(name, N.conf))) return 0;
        if (N.iso) {                                              /* a new drive beside its file */
            path_of(b, sizeof b, name, ".qcow2");
            char *av[] = { QEMU_IMG, "create", "-q", "-f", "qcow2", b, "64G", 0 };
            if (exists(b) || run_wait(av, -1)) { nvm--; ui_message_box(N.w, "New machine", "The new drive could not be made. Is there a file of that name, or no room?", UI_ICON_WARNING, 0, 0, 0); return 0; }
            kv_set(m->conf, sizeof m->conf, "CDROM", N.path);
            kv_set(m->conf, sizeof m->conf, "DISK", b);
            kv_set(m->conf, sizeof m->conf, "FORMAT", "qcow2");
        } else {
            kv_set(m->conf, sizeof m->conf, "DISK", N.path);
            kv_set(m->conf, sizeof m->conf, "FORMAT", f ? f : "raw");
        }
        if (!N.conf[0]) {                                         /* one of ours: a screen that takes the window's size */
            kv_set(m->conf, sizeof m->conf, "VGA", "virtio");
            kv_set(m->conf, sizeof m->conf, "RNG", "yes");
        }
    }
    if (!kv_get(m->conf, "MAC", b, sizeof b)) {
        dv_syscall(NR_getrandom, (long)r, 3, 0, 0, 0, 0);
        ksnprintf(mac, sizeof mac, "52:54:00:%02x:%02x:%02x", r[0], r[1], r[2]);
        kv_set(m->conf, sizeof m->conf, "MAC", mac);
    }
    int mem = N.memv[ui_widget_value(N.mem)], had_mem = kv_num(m->conf, "RAM_MB", 128, 1 << 20, 0);
    if (!N.edit && N.pmem == ui_widget_value(N.mem) + 1 && had_mem > mem && had_mem <= (int)mem_total_mb() - 700) mem = had_mem;     /* known from the other system and not changed here: exactly what it had there */
    ksnprintf(b, sizeof b, "%d", mem);
    kv_set(m->conf, sizeof m->conf, "RAM_MB", b);
    ksnprintf(b, sizeof b, "%d", ui_widget_value(N.cpu) + 1);
    kv_set(m->conf, sizeof m->conf, "CPUS", b);
    kv_set(m->conf, sizeof m->conf, "FIRMWARE", efi ? "efi" : "bios");
    kv_set(m->conf, sizeof m->conf, "NET", ui_widget_value(N.net) ? "lan" : 0);
    int had = kv_get(m->conf, "CHANGES", b, sizeof b);
    if (keep && !had) { ksnprintf(b, sizeof b, "%s.changes.qcow2", m->name); kv_set(m->conf, sizeof m->conf, "CHANGES", b); }     /* made at the first start */
    if (!keep) { kv_set(m->conf, sizeof m->conf, "CHANGES", 0); kv_set(m->conf, sizeof m->conf, "STAMP", 0); }
    if (save(m) < 0 && !N.edit) { nvm--; return 0; }
    klog(KLOG_INFO, "vm: a machine was %s", N.edit ? "changed" : "made");
    if (!N.edit) cur = nvm - 1;
    refresh();
    return 1;
}
/* where the chooser opens: beside the last image, else at the other drives when there are any (an image of a whole computer mostly lies there) */
static const char *image_folder(void)
{
    static char dir[512];
    static struct vfs_dirent de;
    char *s;
    for (int i = nvm - 1; i >= 0; i--)
        if (kv_get(vms[i].conf, "DISK", dir, sizeof dir) && dir[0] == '/' && (s = strrchr(dir, '/')) && s != dir) {
            *s = 0;
            if (exists(dir)) return dir;
        }
    vfs_file *d = vfs_open("/media", O_RDONLY, 0, 0);
    int n = 0;
    while (d && vfs_readdir(d, &de) > 0) if (de.name[0] != '.') n++;
    if (d) vfs_close(d);
    strlcpy(dir, n ? "/media" : "/home/user", sizeof dir);
    return dir;
}
static int new_event(const struct ui_event *ev)
{
    static const char *const yn[] = { "Leave it as it is", "Write into the image" };
    if (ev->type == UI_EV_DESTROY) { N.w = 0; return 0; }
    if (ev->type == UI_EV_KEY && ev->key.down && ev->key.code == KEY_ESC) { ui_window_close(N.w); return 1; }
    if (ev->type != UI_EV_COMMAND && ev->type != UI_EV_CHANGED) return 0;
    switch (ev->command.id) {
    case N_IMAGE:
        if (ev->type == UI_EV_COMMAND) ui_file_dialog(N.w, UI_FD_OPEN, "Choose an image", image_folder(), "*.qcow2;*.img;*.raw;*.vdi;*.vmdk;*.vhd;*.vhdx;*.iso", N_IMAGE_R);
        return 1;
    case N_IMAGE_R: if (ev->command.value >= 0 && ev->command.text) n_image(ev->command.text); return 1;
    case N_KEEP:
        if (!ui_widget_value(N.keep)) ui_message_box(N.w, "The image", "Without this the machine writes into the image itself, and there is no way back to how it was.", UI_ICON_WARNING, yn, 2, N_KEEP_R);
        return 1;
    case N_KEEP_R: if (ev->command.value != 1) ui_widget_set_value(N.keep, 1); return 1;
    case N_CANCEL: ui_window_close(N.w); return 1;
    case N_OK: if (ev->type == UI_EV_COMMAND && n_make()) ui_window_close(N.w); return 1;
    }
    return 0;
}
static void new_open(int edit)
{
    static const char *mi[12], *ci[32], *const bi[] = { "the older way (BIOS)", "UEFI" }, *const ni[] = { "behind this computer", "its own address on your network" };
    if (N.w) { ui_window_focus(N.w); return; }
    memset(&N, 0, sizeof N);
    N.edit = edit;
    struct vm *m = edit ? &vms[cur] : 0;
    int total = (int)mem_total_mb(), ncpu = smp_cpus(), mem = m ? kv_num(m->conf, "RAM_MB", 128, 1 << 20, 2048) : total >= 7000 ? 4096 : 1024, sel = 0, own = 1;
    if (ncpu > 32) ncpu = 32;
    if (ncpu < 1) ncpu = 1;
    for (int i = 0; i < 10; i++) if (mems[i] <= total - 700 || !i) { N.memv[N.nmem++] = mems[i]; if (mems[i] == mem) own = 0; }
    if (own && m && mem <= total - 700) N.memv[N.nmem++] = mem;
    for (int i = 0; i < N.nmem; i++) {
        if (N.memv[i] % 1024) ksnprintf(N.ml[i], 12, "%d MB", N.memv[i]); else ksnprintf(N.ml[i], 12, "%d GB", N.memv[i] / 1024);
        mi[i] = N.ml[i];
        if (N.memv[i] <= mem) sel = i;
    }
    for (int i = 0; i < ncpu; i++) { ksnprintf(N.cl[i], 4, "%d", i + 1); ci[i] = N.cl[i]; }
    int cpus = m ? kv_num(m->conf, "CPUS", 1, 255, 2) : ncpu >= 8 ? 4 : ncpu >= 4 ? 2 : 1;
    if (cpus > ncpu) cpus = ncpu;
    struct ui_window_desc d = { edit ? "Change the machine" : "New machine", UI_POS_CENTER, 0, 560, 472, 0, 0, UI_WIN_DIALOG | UI_WIN_MODAL, UI_ICON_DISK, win, new_event, 0, 0 };
    ui_window *w = N.w = ui_window_open(&d);
    if (!w) return;
    ui_label(w, 20, 26, 110, 24, "Image", 0);
    N.image = ui_textfield(w, 130, 20, 290, 32, "", 0);
    ui_textfield_set_flags(N.image, UI_TF_READONLY);
    ui_widget_set_private(N.image, 1);
    N.b_image = ui_button(w, 430, 20, 110, 32, "Choose...", N_IMAGE);
    ui_label(w, 20, 70, 110, 24, "Name", 0);
    N.name = ui_textfield(w, 130, 64, 290, 32, m ? m->name : "", 0);
    ui_widget_set_private(N.name, 1);
    ui_label(w, 20, 114, 110, 24, "Memory", 0);
    N.mem = ui_dropdown(w, 130, 108, 140, 32, mi, N.nmem, sel, N_MEM);
    ui_label(w, 20, 158, 110, 24, "Processors", 0);
    N.cpu = ui_dropdown(w, 130, 152, 140, 32, ci, ncpu, cpus - 1, N_CPU);
    ui_label(w, 20, 202, 110, 24, "It starts", 0);
    char v[512];
    int efi = m && kv_get(m->conf, "FIRMWARE", v, sizeof v) && !strcmp(v, "efi"), keep = !m || kv_get(m->conf, "CHANGES", v, sizeof v);
    N.boot = ui_dropdown(w, 130, 196, 220, 32, bi, 2, efi, N_BOOT);
    ui_label(w, 20, 246, 110, 24, "Network", 0);
    N.net = ui_dropdown(w, 130, 240, 290, 32, ni, 2, m && kv_get(m->conf, "NET", v, sizeof v) && !strcmp(v, "lan"), N_NET);
    N.keep = ui_checkbox(w, 20, 288, 520, 28, "Leave the image as it is: changes go into a file of their own", keep, N_KEEP);
    N.info = ui_label(w, 20, 328, 520, 72, "", UI_TEXT_WRAP);
    if (m) {
        kv_get(m->conf, "DISK", N.path, sizeof N.path);
        ui_widget_set_text(N.image, N.path);
        ui_widget_enable(N.b_image, 0);
        ui_widget_enable(N.name, 0);
        if (keep) ui_widget_set_text(N.info, "If you take the tick away, the machine goes on from the image; what it had changed until now is not in it.");
    } else ui_widget_set_text(N.info, "An image of a drive (qcow2, raw, vdi, vmdk) or an installer disc (iso).");
    ui_button(w, 320, 420, 100, 34, "Cancel", N_CANCEL);
    ui_button_set_style(ui_button(w, 430, 420, 110, 34, edit ? "Keep" : "Make it", N_OK), UI_BUTTON_DEFAULT);
}

/* ------------------------------------------------------------ QEMU from the catalog */
static void got_line(void *a) { (void)a; refresh(); }
static void got_all(void *a)
{
    getting = 0;
    have_qemu = exists(QEMU) && exists(QEMU_IMG) && exists("/usr/lib/qemu/ui-gtk.so");
    klog(KLOG_INFO, "vm: QEMU from the catalog: %s", have_qemu ? "there" : "failed");
    if (have_qemu) look_kvm();
    refresh();
    if (!have_qemu) say(MACHINES, a ? "QEMU could not be fetched. Is the network on? Press the button to try again." : "QEMU is not complete. Press the button to try again.");
}
static void get_task(void *a)
{
    static char *const av[] = { "/usr/bin/apk", "add", "qemu-system-x86_64", "qemu-img", "qemu-ui-gtk", "qemu-audio-alsa", "qemu-hw-display-virtio-vga", 0 };
    static char *const up[] = { "/usr/bin/apk", "update", 0 };
    int p[2], st = 0;
    char b[256], line[160];
    size_t n = 0;
    (void)a;
    run_wait(up, -1);
    if (dv_pipe2(p, DV_O_CLOEXEC) < 0) { ui_post(got_all, (void *)1); return; }
    long pid = launch(av, p[1], 0), k;
    dv_close(p[1]);
    while (pid > 0 && ((k = dv_read(p[0], b, sizeof b)) > 0 || k == -EINTR))
        for (long i = 0; i < k; i++) {
            if (b[i] != '\n' && b[i] != '\r') { if (n < sizeof line - 1) line[n++] = b[i]; continue; }
            line[n] = 0;
            n = 0;
            if (!strncmp(line, "Installing ", 11) || !strncmp(line, "Fetching ", 9)) { ui_lock(); strlcpy(get_line, line, sizeof get_line); ui_unlock(); ui_post(got_line, 0); }
        }
    dv_close(p[0]);
    if (pid > 0) dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0);
    ui_post(got_all, (void *)(long)(pid <= 0 || st));
}

/* ------------------------------------------------------------ the main window's events */
static void more(void)
{
    struct vm *m = &vms[cur];
    static struct ui_menu_item it[6];
    char v[60];
    int on = m->state != VM_OFF, own = kv_get(m->conf, "CHANGES", v, sizeof v);
    const struct ui_menu_item a[] = {
        { "Pause", C_PAUSE, 0, 0, m->state == VM_RUNNING ? 0 : UI_MI_DISABLED, 0, 0 },
        { "Pull the plug...", C_PLUG, 0, 0, on ? 0 : UI_MI_DISABLED, 0, 0 },
        { 0, 0, 0, 0, 0, 0, 0 },
        { "Go back to the image as it was...", C_FRESH, 0, 0, !on && own ? 0 : UI_MI_DISABLED, 0, 0 },
        { "Show its files", C_FOLDER, 0, 0, 0, 0, 0 },
        { "Take it off the list...", C_FORGET, 0, 0, on ? UI_MI_DISABLED : 0, 0, 0 } };
    memcpy(it, a, sizeof a);
    struct ui_rect r = ui_widget_rect(b_more);
    ui_popup_menu(win, r.x, r.y + r.h, it, 6);
}
static int on_event(const struct ui_event *ev)
{
    static const char *const plug[] = { "Cancel", "Pull the plug" }, *const fresh[] = { "Cancel", "Throw them away" }, *const forget[] = { "Cancel", "Take it off" };
    struct vm *m = cur >= 0 && cur < nvm ? &vms[cur] : 0, *am = ask_i >= 0 && ask_i < nvm ? &vms[ask_i] : 0;
    char p[400], v[80];
    if (ev->type == UI_EV_TIMER) { tick(); return 1; }
    if (ev->type == UI_EV_CHANGED && ev->widget == list) { int s = ui_list_selected(list); if (s >= 0 && s != cur) { cur = s; refresh(); } return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    switch (ev->command.id) {
    case C_NEW: new_open(0); return 1;
    case C_GET:
        getting = 1;
        strlcpy(get_line, "Looking into the catalog...", sizeof get_line);
        refresh();
        ui_task_spawn(get_task, 0);
        return 1;
    case C_LIST: case C_START: if (m && m->state == VM_PAUSED) tell(m, "cont"); else if (m && have_qemu) start(m, 0); return 1;
    case C_STAMP_R: if (ev->command.value == 1 && am) start(am, 1); return 1;
    case C_STOP: if (m) stop(m); return 1;
    case C_PAUSE: if (m) tell(m, "stop"); return 1;
    case C_CHANGE: if (m && m->state == VM_OFF) new_open(1); return 1;
    case C_MORE: if (m) more(); return 1;
    case C_FOLDER: ui_open_path(vm_dir); return 1;
    case C_PLUG:
        ask_i = cur;
        ui_message_box(win, "Pull the plug", "The machine goes off at once, like a computer whose plug is pulled. What it has not saved is lost.", UI_ICON_WARNING, plug, 2, C_PLUG_R);
        return 1;
    case C_PLUG_R: if (ev->command.value == 1 && am && am->state != VM_OFF) pull_plug(am); return 1;
    case C_FRESH:
        ask_i = cur;
        ui_message_box(win, "Go back to the image", "Everything this machine has written since it was made is thrown away: files, settings, programs. It starts again from the image as it is.", UI_ICON_WARNING, fresh, 2, C_FRESH_R);
        return 1;
    case C_FRESH_R:
        if (ev->command.value == 1 && am && am->state == VM_OFF && kv_get(am->conf, "CHANGES", v, sizeof v)) {
            path_of(p, sizeof p, v, "");
            dv_unlink(p);
            kv_set(am->conf, sizeof am->conf, "STAMP", 0);
            save(am);
            strlcpy(am->note, "It starts from the image again.", sizeof am->note);
            refresh();
        }
        return 1;
    case C_FORGET:
        ask_i = cur;
        ui_message_box(win, "Take it off the list", "The machine leaves the list. Its image stays where it is, and so does the file with its changes (More, Show its files).", UI_ICON_QUESTION, forget, 2, C_FORGET_R);
        return 1;
    case C_FORGET_R:
        if (ev->command.value == 1 && am && am->state == VM_OFF) {
            path_of(p, sizeof p, am->name, ".conf");
            dv_unlink(p);
            for (int i = ask_i; i + 1 < nvm; i++) vms[i] = vms[i + 1];
            nvm--;                                                /* only machines that are off move: see below */
            for (int i = ask_i; i < nvm; i++) if (vms[i].fd >= 0) { ui_unwatch_fd(vms[i].fd); ui_watch_fd(vms[i].fd, DV_POLLIN, on_qmp, &vms[i]); }
            refresh();
        }
        return 1;
    }
    return 0;
}
int main(int argc, char **argv)
{
    int r = vm_command(argc, argv);                               /* list, start, shutdown, poweroff: no window */
    if (r >= 0) return r;
    if (ui_init(argc, argv, "virtual-machines")) return 1;
    vm_paths();
    vfs_mkdir_p(vm_dir, 0755);
    have_qemu = exists(QEMU) && exists(QEMU_IMG) && exists("/usr/lib/qemu/ui-gtk.so");
    load_all();
    look_kvm();
    struct ui_window_desc d = { MACHINES, UI_POS_CENTER, 0, 720, 452, 620, 380, UI_WIN_RESIZABLE, ui_app_theme_icon("virtual-machines"), 0, on_event, 0, 0 };
    if (!d.icon) d.icon = UI_ICON_PROGRAM;
    if (!(win = ui_window_open(&d))) return 1;
    int x = 16;
    b_new = ui_button(win, x, 14, 92, 34, "New...", C_NEW);
    b_start = ui_button(win, x += 104, 14, 92, 34, "Start", C_START);
    ui_button_set_style(b_start, UI_BUTTON_DEFAULT);
    b_stop = ui_button(win, x += 104, 14, 92, 34, "Stop", C_STOP);
    b_change = ui_button(win, x += 104, 14, 92, 34, "Change...", C_CHANGE);
    b_more = ui_button(win, x + 104, 14, 92, 34, "More", C_MORE);
    static const int cols[] = { 250, 140, 280 };
    list = ui_list(win, 16, 62, 688, 228, C_LIST);
    ui_widget_set_private(list, 1);
    ui_list_set_columns(list, cols, 3);
    ui_widget_set_anchor(list, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    ui_widget **ls[] = { &l_name, &l_what, &l_image, &l_note };
    static const short ly[] = { 302, 328, 354, 396 }, lh[] = { 24, 24, 40, 44 };
    for (int i = 0; i < 4; i++) {
        *ls[i] = ui_label(win, 16, ly[i], 688, lh[i], "", UI_TEXT_WRAP);
        ui_widget_set_anchor(*ls[i], UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    }
    b_get = ui_button(win, 16, 400, 160, 36, "Get QEMU", C_GET);
    ui_widget_set_anchor(b_get, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    for (int i = 0; i < nvm; i++) if (find(&vms[i])) { vms[i].state = VM_STARTING; vms[i].t0 = clock_ms(); }     /* it ran before this window */
    cur = nvm ? 0 : -1;
    ui_timer_start(win, 1, 400, 1);
    refresh();
    klog(KLOG_INFO, "vm: up, %d machines, qemu %s, kvm %s", nvm, have_qemu ? "yes" : "no", have_kvm ? "yes" : "no");
    return ui_run();
}
