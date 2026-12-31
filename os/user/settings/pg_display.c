/* pg_display.c -- Display (`dv-settings display`: the brightness popup links here): brightness, when the
 * screen dims and goes off (dv-power keeps it per plan in power.conf), who draws 3D: the graphics card (gpu-unified: every card
 * that registered /proc/gpu/N, and the system's switch through `gpu use`; with an amdgpu.ko from before, gpuinfo gl). */
#include "set.h"
#include "gpuuse.h"
#define GPUCMD  "/bin/gpu"
int backlight_get(void);
int backlight_set(int percent);
#define GPUINFO "/bin/gpuinfo"
#define PCONF   "/etc/devios/power.conf"

enum { ID_BRIGHT = 1, ID_DIM, ID_OFF, ID_GL, ID_RES, ID_GPU, ID_CARD };
static const int secs[] = { 60, 120, 180, 300, 600, 900, 1800, 3600, 0 };
static const char *const sec_name[] = { "1 minute", "2 minutes", "3 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", "1 hour", "Never" };
#define NSEC ((int)KARRAY_SIZE(secs))
enum { GL_NONE, GL_OFF, GL_ON, GL_FROZE, GL_GIVEN_UP };
static int gl, gl_busy;
static char plan[24];
static struct gpu_card cards[4];                /* gpu-unified: the cards, as /proc/gpu says them */
static int ncards, gpu_on;

static void cards_read(void)
{
    char drv[24];
    ncards = gpu_cards(cards, 4);
    gpu_conf(drv, sizeof drv, 0, 0);
    gpu_on = strcmp(drv, "software") != 0;
}
static int cards_say(const char *what)          /* one of the cards' own lines says it */
{
    for (int i = 0; i < ncards; i++) for (int k = 0; k < cards[i].nsay; k++) if (strstr(cards[i].say[k], what)) return 1;
    return 0;
}
static int cards_offer(void) { for (int i = 0; i < ncards; i++) if (strcmp(cards[i].nodes, "none")) return 1; return 0; }
static void gpu_done(struct job *j)
{
    gl_busy = 0;
    cards_read();
    if (j->arg == 2 && !cards_offer())
        ui_message_box(set_win, "Settings", "The graphics card could not be switched on. Programs still draw with the processor.", UI_ICON_WARNING, 0, 0, 0);
}

static void gl_done(struct job *j)
{
    const char *t = j->out ? j->out : "";
    int was = j->arg;
    gl_busy = 0;
    gl = strstr(t, "the engine is given up") ? GL_GIVEN_UP : strstr(t, "no Radeon here") || !strstr(t, "OpenGL: driver") ? GL_NONE :
         strstr(t, "did not survive") ? GL_FROZE : strstr(t, "/dev/dri is there") ? GL_ON : GL_OFF;
    if (was == 2 && gl != GL_ON) ui_message_box(set_win, "Settings", "The Radeon could not be switched on. Programs still draw with the processor.", UI_ICON_WARNING, 0, 0, 0);
}
static void enter(int on)
{
    if (on) cards_read();
    if (on && !ncards && exists(GPUINFO) && !gl_busy) gl_busy = job_run(gl_done, 0, GPUINFO, "gl", 0, 0, 0) == 0;
}
static int which(int s) { for (int i = 0; i < NSEC; i++) if (secs[i] == s) return i; return -1; }
static void build(void)
{
    char b[96], k[40], v[64];
    int bl = backlight_get(), w = 0, h = 0, dim = -1, off = -1;
    char *t = rd("/proc/powerplan", 4096);
    field(t, "plan", plan, sizeof plan);
    ksnprintf(k, sizeof k, "screen.%s", plan);
    if (field(t, k, v, sizeof v)) { char *e; dim = (int)kstrtol(v, &e, 10); off = (int)kstrtol(e, 0, 10); }
    kmfree(t);
    f_head("Screen");
    if (bl >= 0) f_slider(ID_BRIGHT, 0, "Brightness", "The power plan in use keeps it.", 5, 100, bl, " %");
    else f_state(ID_BRIGHT, "Brightness", "This screen's brightness is not controlled by DeviOS.");
    ui_screen_size(&w, &h);
    ksnprintf(b, sizeof b, "%d x %d (chosen when the computer starts)", w, h);
    f_state(ID_RES, "Resolution", b);
    if (bl >= 0 && dim >= 0) {
        f_head("When nobody uses the computer");
        f_choice(ID_DIM, 0, "Dim the screen after", 0, sec_name, NSEC, which(dim));
        f_choice(ID_OFF, 0, "Switch the screen off after", 0, sec_name, NSEC, which(off));
        ksnprintf(b, sizeof b, "These count for the power plan \"%s\". Each plan has its own.",
                  !strcmp(plan, "saver") ? "Power saver" : !strcmp(plan, "performance") ? "Performance" : "Balanced");
        f_note(b);
    }
    if (ncards) {                               /* gpu-unified: every card alike */
        f_head("Graphics card");
        for (int i = 0; i < ncards; i++) {
            ksnprintf(b, sizeof b, "%s", !strcmp(cards[i].nodes, "none") ? "Not used for drawing now" : "Programs draw with it");
            f_state(ID_CARD + i, cards[i].name[0] ? cards[i].name : cards[i].driver, b);
        }
        int froze = cards_say("did not survive"), gone = cards_say("given up");
        f_switch(ID_GPU, 0, "Draw with the graphics card",
                 gpu_on && froze ? "The computer froze when the card drew last time, so the processor draws. Switch it off and on to try again."
                 : gpu_on && gone ? "The card stopped answering. It can be tried again after a restart of the computer."
                 : "For 3D programs, games, Firefox and the apps that can use it, opened from now on. Off: the processor draws, which is slower.",
                 gpu_on && !froze);
        f_busy(gl_busy);
    } else if (gl != GL_NONE) {
        f_head("3D graphics");
        f_switch(ID_GL, 0, "Use the Radeon for 3D programs",
                 gl == GL_FROZE ? "The computer froze when the Radeon drew last time, so the processor draws. Switch it on to try again."
                 : gl == GL_GIVEN_UP ? "The Radeon stopped answering. It can be tried again after a restart of the computer."
                 : "Counts for programs opened from now on. Off: the processor draws, which is slower.", gl == GL_ON);
        f_busy(gl_busy);
        f_off(gl == GL_GIVEN_UP);
    }
}
static void event(int id, int arg, int v)
{
    char k[40], n[16];
    (void)arg;
    switch (id) {
    case ID_BRIGHT: backlight_set(v); break;
    case ID_DIM: case ID_OFF:
        ksnprintf(k, sizeof k, "%s.%s", id == ID_DIM ? "dim" : "off", plan);
        ksnprintf(n, sizeof n, "%d", secs[v]);
        cmd_say(id == ID_DIM ? "dim time" : "screen off time", conf_set(PCONF, k, n));
        break;
    case ID_GL:
        klog(KLOG_INFO, "settings: 3D %s", v ? "radeon" : "software");
        gl_busy = job_run(gl_done, v ? 2 : 1, GPUINFO, "gl", v ? "auto" : "software", 0, 0) == 0;
        break;
    case ID_GPU:
        klog(KLOG_INFO, "settings: drawing on the graphics card %s", v ? "on" : "off");
        gl_busy = job_run(gpu_done, v ? 2 : 1, GPUCMD, "use", v ? "auto" : "software", 0, 0) == 0;
        break;
    }
}
const struct page pg_display = { "display", "Display", G_SCREEN, "screen brightness dim monitor resolution 3d graphics card gpu radeon nvidia intel opengl vulkan", build, event, enter };
