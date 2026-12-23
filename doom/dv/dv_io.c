/* dv_io.c -- Doom's system calls (I_*) for DeviOS: picture, time, input, WAD file, no sound.
 * GPL version 2 or later, like the rest of Doom; it takes the place of doomgeneric's i_video.c, i_timer.c,
 * i_input.c, i_sound.c, i_joystick.c, w_file.c, w_file_stdc.c, doomgeneric.c and dummy.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "config.h"
#include "doomtype.h"
#include "doomkeys.h"
#include "doomstat.h"
#include "d_event.h"
#include "d_loop.h"
#include "i_joystick.h"
#include "i_sound.h"
#include "i_system.h"
#include "i_timer.h"
#include "i_video.h"
#include "m_argv.h"
#include "m_config.h"
#include "m_controls.h"
#include "m_menu.h"
#include "s_sound.h"
#include "v_video.h"
#include "w_file.h"
#include "z_zone.h"
#include "dv.h"

/* ---- the network game that is not there (doomgeneric's dummy.c) */
boolean net_client_connected = false;
boolean drone = false;

/* ---- the picture */
byte *I_VideoBuffer = NULL;
boolean screensaver_mode = false;
boolean screenvisible;
int usegamma = 0;
static uint32_t pal[256];
static int newpal;

void I_InitGraphics(void)
{
    I_VideoBuffer = (byte *)Z_Malloc(SCREENWIDTH * SCREENHEIGHT, PU_STATIC, NULL);
    memset(I_VideoBuffer, 0, SCREENWIDTH * SCREENHEIGHT);
    screenvisible = true;
}
void I_ShutdownGraphics(void) { }
void I_StartFrame(void) { }
void I_UpdateNoBlit(void) { }
void I_FinishUpdate(void) { dv_show(I_VideoBuffer, pal, newpal); newpal = 0; }
void I_ReadScreen(byte *scr) { memcpy(scr, I_VideoBuffer, SCREENWIDTH * SCREENHEIGHT); }

void I_SetPalette(byte *p)
{
    int i;
    for (i = 0; i < 256; i++, p += 3) {
        uint32_t c = (uint32_t)gammatable[usegamma][p[0]] << 16 | (uint32_t)gammatable[usegamma][p[1]] << 8 | gammatable[usegamma][p[2]];
        if (c != pal[i]) { pal[i] = c; newpal = 1; }
    }
}

int I_GetPaletteIndex(int r, int g, int b)
{
    int i, best = 0, bestd = 1 << 30;
    for (i = 0; i < 256; i++) {
        int dr = r - (int)(pal[i] >> 16), dg = g - (int)(pal[i] >> 8 & 255), db = b - (int)(pal[i] & 255);
        int d = dr * dr + dg * dg + db * db;
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

void I_SetWindowTitle(char *title) { (void)title; }
void I_GraphicsCheckCommandLine(void) { }
void I_SetGrabMouseCallback(grabmouse_callback_t func) { (void)func; }
void I_EnableLoadingDisk(void) { }
void I_BindVideoVariables(void) { }
void I_DisplayFPSDots(boolean on) { (void)on; }
void I_CheckIsScreensaver(void) { }
void I_BeginRead(void) { }
void I_Endoom(byte *data) { (void)data; }        /* the DOS farewell screen: there is no text console */
void I_EndRead(void) { }

/* ---- time */
static uint32_t t0;
static int started;
int I_GetTimeMS(void)
{
    uint32_t t = dv_ms();
    if (!started) { t0 = t; started = 1; }
    return (int)(t - t0);
}
int I_GetTicks(void) { return (int)dv_ms(); }
int I_GetTime(void) { return (int)((int64_t)I_GetTimeMS() * TICRATE / 1000); }
void I_InitTimer(void) { }
void I_WaitVBL(int count) { (void)count; }

/* The game waits by calling this with 1 ms until the next tic is due: sleep until then at once. */
void I_Sleep(int ms)
{
    int now = I_GetTimeMS(), next = I_GetTime() + 1;
    int due = (int)(((int64_t)next * 1000 + TICRATE - 1) / TICRATE);
    dv_wait(ms > due - now ? ms : due - now);
}

/* ---- keyboard: evdev codes are the PC's scan codes, with the grey keys from 96 on */
static const unsigned char plain[128] = {
    0, KEY_ESCAPE, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', KEY_BACKSPACE, KEY_TAB,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', KEY_ENTER, KEY_RCTRL, 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', KEY_RSHIFT, '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', KEY_RSHIFT, '*', KEY_RALT, ' ', KEY_CAPSLOCK, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5,
    KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, 0, 0, KEY_HOME, KEY_UPARROW, KEY_PGUP, '-', KEY_LEFTARROW, '5', KEY_RIGHTARROW, '+', KEY_END,
    KEY_DOWNARROW, KEY_PGDN, KEY_INS, KEY_DEL, 0, 0, 0, KEY_F11, KEY_F12,
    [96] = KEY_ENTER, [97] = KEY_RCTRL, [98] = '/', [100] = KEY_RALT, [102] = KEY_HOME, [103] = KEY_UPARROW, [104] = KEY_PGUP,
    [105] = KEY_LEFTARROW, [106] = KEY_RIGHTARROW, [107] = KEY_END, [108] = KEY_DOWNARROW, [109] = KEY_PGDN, [110] = KEY_INS, [111] = KEY_DEL,
    [119] = KEY_PAUSE,
};
static unsigned char held[128];         /* what the key was posted as when it went down */
static int shifts;
int vanilla_keyboard_mapping = 0;       /* names of saved games: the character typed, not the key */

static int shifted(int c)
{
    static const char from[] = "1234567890-=[]\\;'`,./", to[] = "!@#$%^&*()_+{}|:\"~<>?";
    int i;
    if (c >= 'a' && c <= 'z') return c - 32;
    for (i = 0; from[i]; i++) if (from[i] == c) return to[i];
    return c;
}

static void post(evtype_t type, int d1, int d2)
{
    event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.type = type; ev.data1 = d1; ev.data2 = d2;
    D_PostEvent(&ev);
}

int dv_in_play(void) { return gamestate == GS_LEVEL && usergame && !menuactive && !demoplayback && !paused; }
int dv_standing_still(void) { return paused || (menuactive && gamestate == GS_LEVEL && !demoplayback && !netgame); }

void dv_key(int code, int down)
{
    int k, ch;
    if (code <= 0 || code >= 128 || !(k = plain[code])) return;
    if (!down) {
        if (k == KEY_RSHIFT && shifts > 0) shifts--;
        if (held[code]) { int h = held[code]; held[code] = 0; post(ev_keyup, h, 0); }
        return;
    }
    if (held[code]) return;
    ch = shifts ? shifted(k) : k;
    if (k == KEY_RSHIFT) shifts++;
    if (dv_in_play())                   /* W A S D and E beside the arrows; menus and typed codes see the letters */
        k = k == 'w' ? key_up : k == 's' ? key_down : k == 'a' ? key_strafeleft : k == 'd' ? key_straferight : k == 'e' ? key_use : k;
    held[code] = (unsigned char)k;
    post(ev_keydown, k, ch);
}

/* ---- the mouse.  In play: sideways turns, left fires, right opens.  In the menus it points: M_Pointer.  A button that
 * went down over a menu is not the game's until it goes down again, and one that was down only for a moment still counts
 * for one whole tic. */
extern int messageToPrint, saveStringEnter;
extern boolean messageNeedsInput;
extern int maketic;
void M_Pointer(int x, int y, int what);

static int play, latch, sent, sent_tic, turn;           /* buttons: down, not seen by a tic yet, as the game knows them */
static int point_x, point_y, moved, drag;               /* the pointer in the picture */
static struct { int x, y, b; } clicks[16];              /* for the menus, one a tic */
static int nclicks;

static int menu_has_mouse(void)
{
    return menuactive || messageToPrint || demoplayback || gamestate == GS_DEMOSCREEN;
}
static void tap(int key) { post(ev_keydown, key, 0); post(ev_keyup, key, 0); }

void dv_point(int x, int y) { point_x = x; point_y = y; moved = 1; }
void dv_motion(int dx) { turn += dx; }

void dv_button(int b, int down)
{
    if (b < 0 || b > 2) return;
    if (!down) {
        play &= ~(1 << b);
        if (!b) drag = 0;
    } else if (!menu_has_mouse()) {
        play |= 1 << b;
        latch |= 1 << b;
    } else if (nclicks < 16) {
        clicks[nclicks].x = point_x; clicks[nclicks].y = point_y; clicks[nclicks++].b = b;
        if (!b) drag = 1;
    }
}

void dv_release_all(void)
{
    int i;
    for (i = 0; i < 128; i++) if (held[i]) { int h = held[i]; held[i] = 0; post(ev_keyup, h, 0); }
    shifts = turn = play = latch = nclicks = drag = 0;
}

static void menu_click(int x, int y, int b)
{
    if (b > 1) return;
    if (messageToPrint) {                       /* a question wants its key; the right button says no */
        if (!messageNeedsInput) tap(KEY_ENTER);
        else if (b) tap(key_menu_abort);
    } else if (!menuactive) M_StartControlPanel();
    else if (saveStringEnter) tap(b ? KEY_ESCAPE : KEY_ENTER);
    else M_Pointer(x, y, b ? 3 : 1);
}

void I_StartTic(void)
{
    int want;
    if (nclicks && !menu_has_mouse()) nclicks = 0;
    if (nclicks) {
        int x = clicks[0].x, y = clicks[0].y, b = clicks[0].b;
        nclicks--;
        memmove(clicks, clicks + 1, sizeof clicks[0] * (size_t)nclicks);
        menu_click(x, y, b);
    } else if (moved && menuactive && !messageToPrint && !saveStringEnter) M_Pointer(point_x, point_y, drag ? 2 : 0);
    moved = 0;
    if (maketic != sent_tic) latch &= ~sent;    /* a tic was made with it */
    want = menu_has_mouse() ? 0 : play | latch;
    if (!dv_in_play()) turn = 0;
    if (want != sent || turn) {
        post(ev_mouse, want, turn * 6);
        if (want != sent) sent_tic = maketic;
        sent = want;
    }
    turn = 0;
}

/* ---- the WAD: all of it in memory, lumps are used where they lie */
static wad_file_class_t mem_wad;
wad_file_t *W_OpenFile(char *path)
{
    size_t len = 0;
    void *p = dv_map_file(path, &len);
    wad_file_t *w;
    if (!p) return NULL;
    w = Z_Malloc(sizeof *w, PU_STATIC, 0);
    w->file_class = &mem_wad;
    w->mapped = p;
    w->length = (unsigned)len;
    return w;
}
void W_CloseFile(wad_file_t *w) { Z_Free(w); }
size_t W_Read(wad_file_t *w, unsigned int offset, void *buffer, size_t n)
{
    if (offset >= w->length) return 0;
    if (n > w->length - offset) n = w->length - offset;
    memcpy(buffer, w->mapped + offset, n);
    return n;
}

/* ---- no joystick, no sound */
void I_InitJoystick(void) { }
void I_BindJoystickVariables(void) { }
int snd_sfxdevice = SNDDEVICE_NONE, snd_musicdevice = SNDDEVICE_NONE;
int snd_samplerate = 11025, snd_cachesize = 0, snd_maxslicetime_ms = 28;
char *snd_musiccmd = "";
void I_InitSound(boolean prefix) { (void)prefix; }
void I_ShutdownSound(void) { }
int  I_GetSfxLumpNum(sfxinfo_t *s) { (void)s; return 0; }
void I_UpdateSound(void) { }
void I_UpdateSoundParams(int ch, int vol, int sep) { (void)ch; (void)vol; (void)sep; }
int  I_StartSound(sfxinfo_t *s, int ch, int vol, int sep) { (void)s; (void)ch; (void)vol; (void)sep; return -1; }
void I_StopSound(int ch) { (void)ch; }
boolean I_SoundIsPlaying(int ch) { (void)ch; return false; }
void I_PrecacheSounds(sfxinfo_t *s, int n) { (void)s; (void)n; }
void I_InitMusic(void) { }
void I_ShutdownMusic(void) { }
void I_SetMusicVolume(int v) { (void)v; }
void I_PauseSong(void) { }
void I_ResumeSong(void) { }
void *I_RegisterSong(void *data, int len) { (void)data; (void)len; return NULL; }
void I_UnRegisterSong(void *h) { (void)h; }
void I_PlaySong(void *h, boolean loop) { (void)h; (void)loop; }
void I_StopSong(void) { }
boolean I_MusicIsPlaying(void) { return false; }
void I_BindSoundVariables(void) { }
