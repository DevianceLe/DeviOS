/* pg_recovery.c -- Recovery: the next start is Recovery or a safe one (kernel/recovery.c reads the file). */
#include "set.h"
#include "devupd.h"
#define DIR "/var/lib/devios/recovery"
enum { ID_REC = 1, ID_SAFE, ID_LAST, ID_BACK, ID_UNDO, ID_UNDO_BACK };
static void build(void)
{
    char m[24] = "", b[120];
    char *t = rd("/proc/recovery", 512);
    field(t, "mode", m, sizeof m);
    kmfree(t);
    int here = exists("/etc/devios-release");
    f_head("When something is wrong");
    f_button(ID_BACK, 0, "Go back to the build before", "When an update made something worse. Software asks first.", "History");
    f_button(ID_SAFE, 0, "Start safely once", "Without the graphics, sound and Wi-Fi add-ons and without programs that start by themselves.", "Restart");
    f_off(!here);
    f_button(ID_REC, 0, "Start Recovery", "Its own screen, before the desktop: go back, repair, reset settings.", "Restart");
    f_off(!here);
    ksnprintf(b, sizeof b, "%s", !strcmp(m, "safe") ? "A safe start" : !strcmp(m, "recovery") ? "Recovery" : "A normal start");
    f_state(ID_LAST, "This start", b);
    f_head("DeviBuilder's changes");
    f_button(ID_UNDO, 0, "Undo all DeviBuilder changes to DeviOS", "Programs, add-ons, the kernel and the settings files DeviBuilder's changes wrote go back to DeviOS's own. "
             "It lists them and asks first. Apps you made with DeviBuilder stay.", "Undo");
    f_button(ID_UNDO_BACK, 0, "Take the last undo back", "What the last undo put back goes in again, as a change you are asked to keep.", "Take back");
    f_note(here ? "F8 while the computer starts opens Recovery too." : "This DeviOS runs from the network or a stick: there is nothing on a drive to recover.");
}
static void go(int id)
{
    const char *w = id == ID_REC ? "recovery" : "safe";
    int32_t req[3] = { DVU_POWER, 4, 1 };
    int fd = -1, r = vfs_mkdir_p(DIR, 0755);
    if (r == -EEXIST) r = 0;
    if (!r) r = vfs_write_all(DIR "/want", w, strlen(w));
    if (!r && (fd = dv_open(DVUPD_PATH, 2 | DV_O_CLOEXEC, 0)) < 0)      /* no update.ko in this start: reboot(2) is the same request */
        r = (int)dv_syscall(169, (long)0xfee1deadu, 672274793, 0x01234567, 0, 0, 0);
    klog(KLOG_INFO, "settings: restart: %s%s", w, r ? " failed" : "");
    if (r) { dv_unlink(DIR "/want"); say_error("The restart could not be asked for.", r); return; }
    if (fd < 0) return;
    dv_write(fd, req, sizeof req);
    dv_close(fd);
}
static void event(int id, int arg, int v)
{
    (void)arg; (void)v;
    if (id == ID_BACK) { ui_app_launch("update", "history"); return; }
    /* DeviBuilder's keeper asks, on its own card: Settings can be changed by DeviBuilder, the keeper cannot (docs/keeper.md) */
    if (id == ID_UNDO || id == ID_UNDO_BACK) { cmd_say(id == ID_UNDO ? "undo all DeviBuilder changes" : "take the undo back", ui_app_launch("devibuilder", id == ID_UNDO ? "--undo-all" : "--undo-back")); return; }
    ask(id == ID_REC ? "Start Recovery" : "Start safely", id == ID_REC ? "The computer restarts now and shows the Recovery screen. Programs that are open are closed: save your work first."
        : "The computer restarts now, once without most add-ons. Programs that are open are closed: save your work first.", "Restart", go, id);
}
const struct page pg_recovery = { "recovery", "Recovery", G_RECOVER, "recovery repair reset safe mode restart broken problem devibuilder undo changes own", build, event, 0 };
