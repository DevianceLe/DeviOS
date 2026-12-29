/* sh_arrive.c -- machine-color: the desktop arrives after the boot intro ("love the boot animation want it to
 * animate into the desktop").
 *
 * The intro (intro.ko) ends on the desktop's own picture and hands over with a wave of the sun's light; the screen
 * under it is already dv-compositor's, with the same picture (comp_wallgen.c).  Into that scene the desktop then
 * arrives, here: the taskbar slides up from the bottom edge and fades in, the icons fall in one after another like
 * drops and land with a small ripple, the tray and the clock fade in last.  About a second (ARRIVE_END), every frame
 * on the CPU (16 ms rounds while it plays).  Any key or click finishes it at once.  animations=0: none (the wave is
 * the plain fade).  The Simple desktop: the taskbar only.
 *
 * WHEN: /proc/intro (intro_mod.c) says where the hand-over is: at rest (the intro still plays) it waits; once the wave
 * has run ARRIVE_AT of its way, or is done, it starts.  A wave done more than 4 s ago means this is not a start of the
 * machine (dv-shell started again): nothing.  Without the file (an older intro.ko, none) it starts at once within the
 * first 90 s of the machine.  The sign-in screen at the start (LA_WAIT): it waits for the first sign-in and plays as
 * the sign-in screen goes.  Waiting, the taskbar is hidden and the desktop shows no icons.
 *
 * THE STARTUP SOUND (startup-sound) starts with the arrival: dv-sound has it ready and waits for this cue
 * (dv_sound.c, chime_*); boot.wav's drops are timed on the icons' landings.  dv-sound may come up a moment after the
 * arrival began: the cue is tried each round for CUE_TRY_MS and tells how late it is, so dv-sound skips that much of
 * the swell.  animations=0 at a start: the cue at once.  dv-sound plays it once a start, whoever asks again. */
#include "sh.h"
#include "devsnd.h"                     /* SND_EV_LATE */
#include "../login/login_auth.h"        /* LA_WAIT */

#define ARRIVE_AT   40                  /* % of the intro's wave: it has reached the icons by the time they fall */
#define REST_MAX_MS 6000                /* the intro "at rest" longer than this: go anyway */

enum { A_NONE, A_WAIT, A_PLAY, A_DONE };
static int st = A_NONE;
static uint64_t a0, w0;

#define CUE_TRY_MS 2000
static int cue;                         /* 0 none, 1 to send, 2 sent or given up */
static uint64_t cue_t0;

static void cue_try(void)
{
    if (cue != 1) return;
    uint64_t late = arrive_clock() - cue_t0;
    if (late > CUE_TRY_MS) { cue = 2; ui_mk("shell: startup sound: no dv-sound to cue"); return; }
    if (!sound_ready()) return;
    sound_play_event(SND_EV_LATE(SOUND_EV_BOOT, late));
    cue = 2;
    ui_mk("shell: startup sound cued (%u ms late)", (unsigned)late);
}

static void cue_arm(void)
{
    if (cue) return;
    cue = 1;
    cue_t0 = arrive_clock();
    cue_try();
}

uint64_t (*arrive_clock)(void) = wm_now;

/* /proc/intro: 0 rest, 1 wave, 2 done, -1 no file; its since and fade */
static int intro_state(int *since, int *fade)
{
    void *d = 0;
    size_t n = 0;
    int s = -1;
    *since = 0;
    *fade = 800;
    if (vfs_read_all("/proc/intro", &d, &n, 512) || !d) return -1;
    for (char *l = d; l && *l; ) {
        if (!strncmp(l, "state ", 6)) s = !strncmp(l + 6, "rest", 4) ? 0 : !strncmp(l + 6, "wave", 4) ? 1 : 2;
        else if (!strncmp(l, "since ", 6)) *since = (int)kstrtol(l + 6, 0, 10);
        else if (!strncmp(l, "fade ", 5)) *fade = (int)kstrtol(l + 5, 0, 10);
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    return s;
}

void arrive_decide(void)
{
    int since, fade, s = intro_state(&since, &fade);
    int start = !(s == 2 && since > fade + 4000) && !(s < 0 && clock_ms() > 90000);   /* else not a start of the machine */
    struct vfs_stat lw;
    if (!ui_cur_theme.animations) st = A_DONE;
    else if (!start) st = A_DONE;
    else st = A_WAIT;
    w0 = arrive_clock();
    ui_mk("shell: arrive %s", st == A_WAIT ? "waits for the hand-over" : "off");
    if (start && st == A_DONE && vfs_lstat(LA_WAIT, &lw)) cue_arm();   /* no arrival to start on (the sign-in screen cues itself) */
}

int arrive_waiting(void) { return st == A_WAIT; }
int arrive_ms(void) { return st == A_PLAY ? (int)(arrive_clock() - a0) : -1; }

static void finish(void)
{
    st = A_DONE;
    tb_arrive(-1);
    desk_repaint();
}

void arrive_skip(void)
{
    if (st != A_WAIT && st != A_PLAY) return;
    ui_mk("shell: arrive skipped");
    finish();
}

void arrive_tick(void)
{
    cue_try();
    if (st == A_WAIT) {
        struct vfs_stat lw;
        uint64_t now = arrive_clock();
        if (!vfs_lstat(LA_WAIT, &lw)) return;                     /* the sign-in screen: after the first sign-in */
        int since, fade, s = intro_state(&since, &fade);
        int go = s < 0 || s == 2 || (s == 1 && since * 100 >= fade * ARRIVE_AT) || (s == 0 && now - w0 > REST_MAX_MS);
        if (!go || !desk_ready()) return;
        st = A_PLAY;
        a0 = now;
        ui_mk("shell: arrive starts (%s)", s == 1 ? "in the wave" : s == 2 ? "after the wave" : "no intro");
        cue_arm();
    }
    if (st != A_PLAY) return;
    int t = arrive_ms();
    if (t >= ARRIVE_END) { finish(); ui_mk("shell: arrive done"); return; }
    tb_arrive(t);
    desk_repaint();
}

int arrive_timeout(int t) { return st == A_PLAY || cue == 1 ? 16 : st == A_WAIT && t > 30 ? 30 : t; }
