/* pg_sound.c -- Sound, on dv-sound's /dev/snd/dvctl (sndctl.h, docs/sound-control.md): the outputs, the
 * inputs and the programs with sound; the start-up sound and the event sounds through /dev/snd/dvhw.  dv-sound keeps it
 * all.
 * sounddevs: Output and Input list every device dv-sound knows, also those not connected (remembered), in their order of
 * preference: the first is the default, "Default" makes one the first, "More" has use now, up, down, forget.  Under the
 * list the settings of one device (the one in use, or the one picked with "Settings"): volume, mute, balance or boost,
 * Test (an output plays a short sound on it; an input shows its level: levels are asked for only while that test runs),
 * never by itself.  Programs: each one's volume, and the output and input it is set to.
 * equalizer: with a dv-sound that has one (abi 3), its switch with the preset in use, and "Open" for
 * dv-mixer's Equalizer window (through the session: a running dv-mixer opens it). */
#include "set.h"
#include "sndctl.h"
#include "devsnd.h"

enum { ID_DEV = 1, ID_VOL, ID_MUTE, ID_BAL, ID_BOOST, ID_EVENTS, ID_START, ID_MIXER, ID_RESET, ID_NONE, ID_SWITCH, ID_TEST, ID_NOAUTO,
       ID_FORGET, ID_APPOUT, ID_APPIN, ID_AUTO, ID_EQ_ON, ID_EQ };
#define MAXI 96
#define T_LEVEL 4207                    /* a timer of this page: the level test's meter, 10 a second */
static struct sctl_item it[MAXI];
static struct sctl_state st;
static int n, fd = -1, abi2;
static uint32_t sel[2];                 /* the device whose settings show, per kind (0: the one in use) */
static uint32_t testing;                /* the input whose level test runs, 0 none */
static uint64_t test_until;             /* dv-sound ends it after 30 s too */
static int level_pm;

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
static void test_stop(void)
{
    if (!testing) return;
    if (fd >= 0) sctl_io(fd, SCTLIO_INLEVEL, 0);
    testing = 0;
    if (set_win) ui_timer_stop(set_win, T_LEVEL);
}
static void look(void)
{
    if (fd < 0) fd = sctl_open();
    if (fd < 0) { fd = -1; n = 0; return; }
    if (sctl_get_state(fd, &st) < 0) goto gone;
    abi2 = st.abi >= 2;
    if ((n = abi2 ? sctl_get_all(fd, it, MAXI) : sctl_get_items(fd, it, MAXI)) < 0) goto gone;
    if (testing && clock_ms() >= test_until) test_stop();
    if (testing) {                      /* the meter */
        struct sctl_levels lv;
        level_pm = 0;
        if (sctl_io(fd, SCTLIO_LEVELS, &lv) >= 0)
            for (uint32_t k = 0; k < lv.n; k++) if (lv.lv[k].id == testing) level_pm = sctl_meter(KMAX(lv.lv[k].l, lv.lv[k].r)) * 10;
    }
    return;
gone:
    dv_close(fd);                       /* dv-sound went: again in a second */
    fd = -1;
    n = 0;
    testing = 0;
}
static void enter(int on) { if (!on) { test_stop(); if (fd >= 0) { dv_close(fd); fd = -1; } } }

static struct sctl_item *by_id(uint32_t id) { for (int i = 0; i < n; i++) if (it[i].id == id) return &it[i]; return 0; }
static struct sctl_item *shown(int kind)
{
    struct sctl_item *t = sel[kind == SCTL_INPUT] ? by_id(sel[kind == SCTL_INPUT]) : 0;
    if (t && t->kind != kind) t = 0;
    for (int i = 0; i < n && !t; i++) if (it[i].kind == kind && (it[i].flags & SCTLF_IN_USE)) t = &it[i];
    for (int i = 0; i < n && !t; i++) if (it[i].kind == kind && !(it[i].flags & SCTLF_GONE)) t = &it[i];
    return t;
}

static const char *state_of(const struct sctl_item *t, char *b, size_t cap)
{
    const char *s = t->flags & SCTLF_GONE ? "Not connected (remembered)" : t->flags & SCTLF_IN_USE ? (t->flags & SCTLF_NOW ? "In use for now" : "In use") :
                    t->flags & SCTLF_RECORDS ? "Records" : "Connected";
    ksnprintf(b, cap, "%s%s%s%s", t->flags & SCTLF_DEFAULT ? "Default. " : "", s,
              t->flags & SCTLF_JACK ? (t->flags & SCTLF_PLUGGED ? ", plugged in" : ", nothing in the jack") : "",
              t->flags & SCTLF_NOAUTO ? ", never by itself" : "");
    return b;
}

/* one kind's devices in their order, then the settings of one of them */
static void devices(int kind, const char *head)
{
    char b[120];
    int k = 0, in = kind == SCTL_INPUT;
    f_head(head);
    for (int i = 0; i < n; i++) {
        struct sctl_item *t = &it[i];
        if (t->kind != kind) continue;
        k++;
        int dflt = (t->flags & SCTLF_DEFAULT) != 0, usb = !strncmp(t->key, "usb.", 4);
        const char *b1 = !abi2 ? (t->flags & SCTLF_IN_USE ? 0 : "Use") : dflt ? "Settings" : "Default";
        f_item(ID_DEV, i, usb ? UI_ICON_USB : in ? UI_ICON_AUDIO : UI_ICON_VOLUME, t->name, state_of(t, b, sizeof b), t->muted ? "Muted" : 0, b1,
               abi2 ? "More" : 0, 0);
    }
    if (!k) { f_note(in ? "No microphone or other input is connected." : "No output is connected."); return; }
    if (!abi2) f_note("The sound service is older than this page: only what is connected shows.");
    struct sctl_item *t = shown(kind);
    if (!t) return;
    f_head(t->name);
    int i = (int)(t - it);
    f_slider(ID_VOL, i, in ? "Loudness" : "Volume", t->flags & SCTLF_GONE ? "Used when it is connected again." : 0, 0, 100, t->volume, " %");
    f_switch(ID_MUTE, i, "Mute", 0, t->muted);
    if (t->flags & SCTLF_BALANCE) f_slider(ID_BAL, i, "Balance", "Left is below 0, right above.", -100, 100, t->balance, "");
    if (t->flags & SCTLF_BOOST) f_slider(ID_BOOST, i, "Boost", "Makes a quiet microphone louder, and its noise too.", 0, 100, t->boost, " %");
    if (abi2 && !(t->flags & SCTLF_GONE)) {
        if (!in) f_button(ID_TEST, i, "Test", "A short sound on this output. It plays everything for those two seconds.", "Play");
        else {
            f_button(ID_TEST, i, "Test", testing == t->id ? "Speak: the bar shows how loud it hears you. Nothing is kept." :
                     "Shows how loud this input hears you, for 30 seconds. The tray shows the microphone in use meanwhile.", testing == t->id ? "Stop" : "Start");
            if (testing == t->id) f_bar("Level", 0, level_pm);
        }
    }
    if (abi2) {
        f_switch(ID_NOAUTO, i, "Never use it by itself", "Only as the default, or when nothing else is connected.", (t->flags & SCTLF_NOAUTO) != 0);
        if (t->flags & SCTLF_GONE) f_button(ID_FORGET, i, "Forget it", "It is not connected. Plugged in again, it counts as new.", "Forget");
    }
    if (in) {
        ksnprintf(b, sizeof b, st.recording == 1 ? "1 program records now." : st.recording ? "%d programs record now." : "No program records now.", st.recording);
        f_note(b);
    }
}

static const char *dev_names[2][40];
static uint32_t dev_ids[2][40];
static int dev_n[2];
/* "Default", then each device of the kind: for a program's choice */
static void dev_list(int kind)
{
    int j = kind == SCTL_INPUT, c = 1;
    dev_names[j][0] = "Default";
    dev_ids[j][0] = 0;
    for (int i = 0; i < n && c < 40; i++) if (it[i].kind == kind) { dev_names[j][c] = it[i].name; dev_ids[j][c++] = it[i].id; }
    dev_n[j] = c;
}
static int dev_at(int kind, uint32_t id)
{
    int j = kind == SCTL_INPUT;
    for (int c = 1; c < dev_n[j]; c++) if (dev_ids[j][c] == id) return c;
    return 0;
}

static void build(void)
{
    struct sndhw_info in;
    look();
    if (fd < 0 || !st.ready) {
        f_head("Sound");
        f_state(ID_NONE, "No sound", fd < 0 ? "The sound service is not running. This page looks again every second." : "DeviOS drives no sound chip in this computer.");
    } else {
        devices(SCTL_OUTPUT, "Output");
        if (abi2) {
            f_head("Devices");
            f_switch(ID_SWITCH, 0, "Switch to a new device when it is plugged in", "A device seen for the first time becomes the default. Once seen, it keeps its place.",
                     (st.flags & SCTLS_SWITCHNEW) != 0);
            f_button(ID_AUTO, 0, "Back to the order", "Ends a \"use now\": the first connected device in the order is used.", "Reset");
        }
        devices(SCTL_INPUT, "Input");
        dev_list(SCTL_OUTPUT);
        dev_list(SCTL_INPUT);
        int k = 0;
        for (int i = 0; i < n; i++) {
            struct sctl_item *t = &it[i];
            if (t->kind != SCTL_APP) continue;
            if (!k++) f_head("Programs");
            if (!(t->flags & SCTLF_ONLYREC))
                f_slider(ID_VOL, i, t->name, t->muted ? "Muted" : t->flags & SCTLF_RECORDS ? "Records now" : t->flags & SCTLF_PLAYS ? "Plays now" : 0, 0, 100, t->volume, " %");
            else f_state(0, t->name, t->flags & SCTLF_RECORDS ? "Records now" : "Records");
            if (!abi2) continue;
            if (!(t->flags & SCTLF_ONLYREC))
                f_choice(ID_APPOUT, i, "Plays on", t->flags & SCTLF_ELSEWHERE ? "That output cannot play apart now: it is heard on the one in use meanwhile." : 0,
                         dev_names[0], dev_n[0], dev_at(SCTL_OUTPUT, sctl_app_out(t)));
            if ((t->flags & (SCTLF_RECORDS | SCTLF_ONLYREC)) || sctl_app_in(t))
                f_choice(ID_APPIN, i, "Records from", 0, dev_names[1], dev_n[1], dev_at(SCTL_INPUT, sctl_app_in(t)));
        }
        if (k && abi2) f_note("A program set to another output of a USB device (the A50's Voice beside its Game) is heard there, apart from the rest. "
                              "The card plays one of its outputs at a time: a program set to another of them is heard on the one in use until that one is. "
                              "Each program records from its own input.");
        struct sctl_eq eq;
        if (st.abi >= 3 && sctl_eq(fd, SCTLEQ_GET, 0, 0, 0, 0, &eq) >= 0) {      /* equalizer */
            f_head("Equalizer");
            f_switch(ID_EQ_ON, 0, "Equalizer", eq.flags & SCTLEQF_ON ? eq.name : "Off: the sound passes unchanged.", (eq.flags & SCTLEQF_ON) != 0);
            f_button(ID_EQ, 0, "Ten bands and presets", "31 Hz to 16 kHz, the preamp, presets of your own, heard at once.", "Open");
            f_off(!exists("/usr/bin/dv-mixer"));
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

/* "More": what else can be done with a device */
static uint32_t more_id;
static int more_kind, more_n, more_what[6];
static const char *more_items[6];
static void more_done(int which, int arg)
{
    (void)arg;
    if (which < 0 || which >= more_n) return;
    int w = more_what[which];
    if (w == 100) { sel[more_kind == SCTL_INPUT] = more_id; form_refresh(); return; }
    put(more_id, w == 101 || w == 102 ? SCTL_ORDER : w, w == 101 ? -1 : w == 102 ? 1 : 0);
    if (w == SCTL_FORGET) sel[more_kind == SCTL_INPUT] = 0;
    klog(KLOG_INFO, "settings: sound device %d", w);
}
static void more(const struct sctl_item *t)
{
    int k = 0;
    more_id = t->id;
    more_kind = t->kind;
    more_items[k] = "Its settings"; more_what[k++] = 100;
    if (!(t->flags & SCTLF_GONE) && !(t->flags & SCTLF_IN_USE)) { more_items[k] = "Use it now, until a device comes or goes"; more_what[k++] = SCTL_USE; }
    if (!(t->flags & SCTLF_DEFAULT)) { more_items[k] = "Move up in the order"; more_what[k++] = 101; }
    more_items[k] = "Move down in the order"; more_what[k++] = 102;
    if (t->flags & SCTLF_GONE) { more_items[k] = "Forget it"; more_what[k++] = SCTL_FORGET; }
    more_n = k;
    pick(t->name, more_items, k, -1, more_done, 0);
}

static void event(int id, int arg, int v)
{
    struct sctl_item *t = arg >= 0 && arg < n ? &it[arg] : 0;
    uint32_t item = t ? t->id : 0;
    switch (id) {
    case ID_DEV:
        if (!t) break;
        if (v == 1) { more(t); break; }
        if (!abi2) { put(item, SCTL_SELECT, 0); break; }
        if (t->flags & SCTLF_DEFAULT) { sel[t->kind == SCTL_INPUT] = item; form_refresh(); break; }
        put(item, SCTL_SELECT, 0);
        sel[t->kind == SCTL_INPUT] = 0;
        klog(KLOG_INFO, "settings: sound default %s", t->kind == SCTL_INPUT ? "input" : "output");
        break;
    case ID_VOL: if (item) put(item, SCTL_VOLUME, v); break;
    case ID_MUTE: if (item) put(item, SCTL_MUTE, v); break;
    case ID_BAL: if (item) put(item, SCTL_BALANCE, v); break;
    case ID_BOOST: if (item) put(item, SCTL_BOOST, v); break;
    case ID_NOAUTO: if (item) put(item, SCTL_NOAUTO, v); break;
    case ID_FORGET: if (item) { put(item, SCTL_FORGET, 0); sel[t->kind == SCTL_INPUT] = 0; } break;
    case ID_SWITCH: put(0, SCTL_SWITCHNEW, v); klog(KLOG_INFO, "settings: sound switch to new devices %d", v); break;
    case ID_AUTO: put(0, SCTL_SELECT, SCTL_OUTPUT); put(0, SCTL_SELECT, SCTL_INPUT); break;
    case ID_TEST:
        if (!t) break;
        if (t->kind == SCTL_OUTPUT) { put(item, SCTL_TEST, 0); klog(KLOG_INFO, "settings: sound test output"); break; }
        if (testing == item) { test_stop(); break; }
        test_stop();
        if (fd >= 0 && dv_syscall(16, fd, SCTLIO_INLEVEL, (long)item, 0, 0, 0) >= 0) { testing = item; test_until = clock_ms() + 30000; level_pm = 0; ui_timer_start(set_win, T_LEVEL, 100, 1); }
        klog(KLOG_INFO, "settings: sound test input");
        break;
    case ID_APPOUT: if (item && v >= 0 && v < dev_n[0]) put(item, SCTL_APP_OUT, (int)dev_ids[0][v]); break;
    case ID_APPIN: if (item && v >= 0 && v < dev_n[1]) put(item, SCTL_APP_IN, (int)dev_ids[1][v]); break;
    case ID_RESET: put(0, SCTL_RESET, 0); klog(KLOG_INFO, "settings: sound reset"); break;
    case ID_MIXER: { static const char *const av[] = { "/usr/bin/dv-mixer", 0 }; start_program(av); break; }
    case ID_EQ_ON: {
        long r = fd < 0 ? -ENODEV : sctl_eq(fd, SCTLEQ_ON, 0, v ? 1 : 0, 0, 0, 0);
        klog(KLOG_INFO, "settings: sound equalizer %d: %ld", v, r);
        form_refresh();
        break; }
    case ID_EQ: cmd_say("the equalizer", ui_app_launch("dvmixer", "--equalizer")); break;
    case ID_EVENTS: cmd_say("event sounds", hw_set(SNDS_EVENTS, v)); break;
    case ID_START: cmd_say("start-up sound", hw_set(SNDS_STARTUP, v)); break;
    }
}
const struct page pg_sound = { "sound", "Sound", G_SOUND, "sound volume mute speaker headphones microphone audio loud balance boost mixer chime events "
                               "output input default device headset usb test order equalizer eq bass treble preset", build, event, enter };
