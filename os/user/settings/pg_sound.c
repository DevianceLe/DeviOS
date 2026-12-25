/* pg_sound.c -- Sound, on dv-sound's /dev/snd/dvctl (sndctl.h, docs/sound-control.md): the outputs, the
 * inputs and the programs with sound; the start-up sound and the event sounds through /dev/snd/dvhw.  dv-sound keeps it
 * all.  The page shows no meters (dv-mixer does), so it never asks for levels. */
#include "set.h"
#include "sndctl.h"
#include "devsnd.h"

enum { ID_OUT = 1, ID_IN, ID_VOL, ID_MUTE, ID_BAL, ID_BOOST, ID_EVENTS, ID_START, ID_MIXER, ID_RESET, ID_NONE };
#define MAXI 64
static struct sctl_item it[MAXI];
static struct sctl_state st;
static int n, fd = -1, auto_out, auto_in;
static const char *out_name[18], *in_name[18];
static uint32_t out_id[18], in_id[18];

static int hw(struct sndhw_info *in)
{
    int h = dv_open("/dev/snd/dvhw", 2 | DV_O_CLOEXEC, 0);
    if (h < 0) return h;
    long r = dv_syscall(16, h, HWIO_INFO, (long)in, 0, 0, 0);
    dv_close(h);
    return r < 0 ? (int)r : 0;
}
static int hw_set(int what, int value)
{
    struct snd_set s = { what, value };
    int h = dv_open("/dev/snd/dvhw", 2 | DV_O_CLOEXEC, 0);
    if (h < 0) return h;
    long r = dv_syscall(16, h, HWIO_SET, (long)&s, 0, 0, 0);
    dv_close(h);
    return r < 0 ? (int)r : 0;
}
static void look(void)
{
    if (fd < 0) fd = sctl_open();
    if (fd < 0) { fd = -1; n = 0; return; }
    if (sctl_get_state(fd, &st) < 0 || (n = sctl_get_items(fd, it, MAXI)) < 0) { dv_close(fd); fd = -1; n = 0; }    /* dv-sound went: again in a second */
}
static void enter(int on) { if (!on && fd >= 0) { dv_close(fd); fd = -1; } }

/* "By itself (Speaker)", then each one */
static void devices(int kind, const char *head, int id, const char **name, uint32_t *ids, int *automatic)
{
    static char self[2][64];
    char b[80];
    int k = 1, sel = 0, use = -1;
    *automatic = 1;
    for (int i = 0; i < n; i++) {
        if (it[i].kind != kind || k >= 18) continue;
        if (it[i].flags & SCTLF_IN_USE) { use = i; if (it[i].flags & SCTLF_CHOSEN) { *automatic = 0; sel = k; } }
        name[k] = it[i].name;
        ids[k++] = it[i].id;
    }
    if (k == 1) return;
    char *s = self[kind == SCTL_INPUT];
    ksnprintf(s, sizeof self[0], use >= 0 ? "By itself (%s)" : "By itself", use >= 0 ? it[use].name : "");
    name[0] = s;
    ids[0] = 0;
    f_head(head);
    f_choice(id, 0, kind == SCTL_INPUT ? "Microphone" : "Play through", "By itself: what is plugged in is used.", name, k, sel);
    for (int i = 0; i < n; i++) {
        if (it[i].kind != kind || !(it[i].flags & SCTLF_IN_USE)) continue;
        f_slider(ID_VOL, i, kind == SCTL_INPUT ? "Loudness" : "Volume", 0, 0, 100, it[i].volume, " %");
        f_switch(ID_MUTE, i, "Mute", 0, it[i].muted);
        if (it[i].flags & SCTLF_BALANCE) f_slider(ID_BAL, i, "Balance", "Left is below 0, right above.", -100, 100, it[i].balance, "");
        if (it[i].flags & SCTLF_BOOST) f_slider(ID_BOOST, i, "Boost", "Makes a quiet microphone louder, and its noise too.", 0, 100, it[i].boost, " %");
    }
    if (kind == SCTL_INPUT) {
        ksnprintf(b, sizeof b, st.recording == 1 ? "1 program records now." : st.recording ? "%d programs record now." : "No program records now.", st.recording);
        f_note(b);
    }
}
static void build(void)
{
    struct sndhw_info in;
    look();
    if (fd < 0 || !st.ready) {
        f_head("Sound");
        f_state(ID_NONE, "No sound", fd < 0 ? "The sound service is not running. This page looks again every second." : "DeviOS drives no sound chip in this computer.");
    } else {
        devices(SCTL_OUTPUT, "Output", ID_OUT, out_name, out_id, &auto_out);
        devices(SCTL_INPUT, "Microphone", ID_IN, in_name, in_id, &auto_in);
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (it[i].kind != SCTL_APP) continue;
            if (!k++) f_head("Programs");
            f_slider(ID_VOL, i, it[i].name, it[i].muted ? "Muted" : it[i].flags & SCTLF_RECORDS ? "Records now" : it[i].flags & SCTLF_PLAYS ? "Plays now" : 0,
                     0, 100, it[i].volume, " %");
        }
        f_head("All volumes");
        f_button(ID_MIXER, 0, "Mixer", "Every program with its own volume and level, in a window that can stay open.", "Open");
        f_off(!exists("/usr/bin/dv-mixer"));
        f_button(ID_RESET, 0, "Every program to 100 %", "None muted, the balance in the middle.", "Reset");
    }
    if (!hw(&in)) {
        f_head("DeviOS's own sounds");
        f_switch(ID_EVENTS, 0, "Sounds for events", "Messages, errors, a stick plugged in.", in.events);
        for (int i = 0; i < n; i++) if (it[i].kind == SCTL_EVENTS) { f_slider(ID_VOL, i, "Their volume", 0, 0, 100, it[i].volume, " %"); f_off(!in.events); }
        f_switch(ID_START, 0, "Sound when the desktop appears", 0, in.startup);
        f_off(!in.events);
    }
}
static void put(uint32_t id, int what, int v)
{
    long r = fd < 0 ? -ENODEV : sctl_put(fd, id, what, v);
    if (r < 0 && r != -ENOENT) klog(KLOG_WARN, "settings: sound: %s", kstrerror((int)r));
}
static void event(int id, int arg, int v)
{
    uint32_t item = arg >= 0 && arg < n ? it[arg].id : 0;
    switch (id) {
    case ID_OUT: put(out_id[v], SCTL_SELECT, SCTL_OUTPUT); klog(KLOG_INFO, "settings: sound output %d", v); break;
    case ID_IN: put(in_id[v], SCTL_SELECT, SCTL_INPUT); klog(KLOG_INFO, "settings: sound input %d", v); break;
    case ID_VOL: if (item) put(item, SCTL_VOLUME, v); break;
    case ID_MUTE: if (item) put(item, SCTL_MUTE, v); break;
    case ID_BAL: if (item) put(item, SCTL_BALANCE, v); break;
    case ID_BOOST: if (item) put(item, SCTL_BOOST, v); break;
    case ID_RESET: put(0, SCTL_RESET, 0); klog(KLOG_INFO, "settings: sound reset"); break;
    case ID_MIXER: { static const char *const av[] = { "/usr/bin/dv-mixer", 0 }; start_program(av); break; }
    case ID_EVENTS: cmd_say("event sounds", hw_set(SNDS_EVENTS, v)); break;
    case ID_START: cmd_say("start-up sound", hw_set(SNDS_STARTUP, v)); break;
    }
}
const struct page pg_sound = { "sound", "Sound", G_SOUND, "sound volume mute speaker headphones microphone audio loud balance boost mixer chime events", build, event, enter };
