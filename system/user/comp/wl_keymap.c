/* wl_keymap.c -- the keyboard description DeviOS's Wayland server gives its
 * clients (GTK 3, Firefox, the demo client).
 *
 *   wl_keymap_us[]      the XKB keymap text sent with wl_keyboard.keymap,
 *                       format WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 (1);
 *   wl_keymap_us_len    its size including the NUL (Wayland sends the NUL);
 *   wl_hid_to_evdev()   the OS's KEY_* code (input.h: USB HID page 7, plus
 *                       the media keys >= 0x100) -> Linux evdev KEY_* code,
 *                       the number wl_keyboard.key carries.  0 = no key.
 *
 * THE KEYMAP is a complete US layout on a pc105 keyboard, written for DeviOS
 * as one self-contained xkb_keymap (no includes).  Keycodes are evdev + 8, as
 * every Wayland compositor's are.  Checked with libxkbcommon's
 * `xkbcli compile-keymap --format 1 --keymap`.
 *
 * MODIFIER MASKS.  The modifier_map is a stock US keymap's, so the masks in
 * wl_keyboard.modifiers are the standard ones (group is always 0):
 *
 *   bit   real mod  keys            virtual mods   input.h state
 *   0x01  Shift     <LFSH> <RTSH>                  MOD_SHIFT  -> depressed
 *   0x02  Lock      <CAPS>                         MOD_CAPS   -> locked
 *   0x04  Control   <LCTL> <RCTL>                  MOD_CTRL   -> depressed
 *   0x08  Mod1      <LALT>          Alt, Meta      MOD_LALT   -> depressed
 *   0x10  Mod2      <NMLK>          NumLock        MOD_NUM    -> locked
 *   0x20  Mod3      (none)
 *   0x40  Mod4      <LWIN> <RWIN>   Super          MOD_GUI    -> depressed
 *   0x80  Mod5      <RALT>          LevelThree     MOD_RALT   -> depressed
 *
 * Right Alt is AltGr (ISO_Level3_Shift, Mod5), as input.h's MOD_RALT says;
 * on this US layout it only reaches the ISO key's third and fourth levels.
 * Caps Lock and Num Lock are LockMods keys: the server reports them in
 * mods_locked, never in mods_depressed.  mods_latched is always 0.
 *
 * Caps Lock and Num Lock also drive the keymap's "Caps Lock" / "Num Lock"
 * indicators (GTK reads the Caps Lock one for its password-field warning).
 */
#include <stdint.h>
#include "input.h"

extern const char wl_keymap_us[];
extern const unsigned wl_keymap_us_len;
int wl_hid_to_evdev(uint16_t hid);

const char wl_keymap_us[] =
"xkb_keymap {\n"
"xkb_keycodes \"devios\" {\n"
" minimum = 8; maximum = 255;\n"
" <ESC> = 9;\n"
" <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14; <AE06> = 15;\n"
" <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19; <AE11> = 20; <AE12> = 21;\n"
" <BKSP> = 22; <TAB> = 23;\n"
" <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28; <AD06> = 29;\n"
" <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33; <AD11> = 34; <AD12> = 35;\n"
" <RTRN> = 36; <LCTL> = 37;\n"
" <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42; <AC06> = 43;\n"
" <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47; <AC11> = 48; <TLDE> = 49;\n"
" <LFSH> = 50; <BKSL> = 51;\n"
" <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56; <AB06> = 57;\n"
" <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
" <RTSH> = 62; <KPMU> = 63; <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
" <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71; <FK06> = 72;\n"
" <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76; <FK11> = 95; <FK12> = 96;\n"
" <NMLK> = 77; <SCLK> = 78;\n"
" <KP7> = 79; <KP8> = 80; <KP9> = 81; <KPSU> = 82; <KP4> = 83; <KP5> = 84;\n"
" <KP6> = 85; <KPAD> = 86; <KP1> = 87; <KP2> = 88; <KP3> = 89; <KP0> = 90;\n"
" <KPDL> = 91; <LSGT> = 94; <KPEN> = 104; <RCTL> = 105; <KPDV> = 106;\n"
" <PRSC> = 107; <RALT> = 108;\n"
" <HOME> = 110; <UP> = 111; <PGUP> = 112; <LEFT> = 113; <RGHT> = 114;\n"
" <END> = 115; <DOWN> = 116; <PGDN> = 117; <INS> = 118; <DELE> = 119;\n"
" <MUTE> = 121; <VOL-> = 122; <VOL+> = 123; <POWR> = 124; <PAUS> = 127;\n"
" <LWIN> = 133; <RWIN> = 134; <COMP> = 135;\n"
" <I171> = 171; <I172> = 172; <I173> = 173; <I232> = 232; <I233> = 233;\n"
" indicator 1 = \"Caps Lock\"; indicator 2 = \"Num Lock\";\n"
" alias <MENU> = <COMP>; alias <ALGR> = <RALT>; alias <LMTA> = <LWIN>;\n"
" alias <RMTA> = <RWIN>; alias <SYRQ> = <PRSC>; alias <BRK> = <PAUS>;\n"
" alias <AC12> = <BKSL>; alias <HZTG> = <TLDE>;\n"
"};\n"
"xkb_types \"devios\" {\n"
" virtual_modifiers NumLock,Alt,LevelThree,Super,Meta;\n"
" type \"ONE_LEVEL\" { modifiers = none; level_name[Level1] = \"Any\"; };\n"
" type \"TWO_LEVEL\" { modifiers = Shift; map[Shift] = Level2;\n"
"  level_name[Level1] = \"Base\"; level_name[Level2] = \"Shift\"; };\n"
" type \"ALPHABETIC\" { modifiers = Shift+Lock; map[Shift] = Level2; map[Lock] = Level2;\n"
"  level_name[Level1] = \"Base\"; level_name[Level2] = \"Caps\"; };\n"
" type \"KEYPAD\" { modifiers = Shift+NumLock; map[Shift] = Level2; map[NumLock] = Level2;\n"
"  level_name[Level1] = \"Base\"; level_name[Level2] = \"Number\"; };\n"
" type \"FOUR_LEVEL\" { modifiers = Shift+LevelThree; map[Shift] = Level2;\n"
"  map[LevelThree] = Level3; map[Shift+LevelThree] = Level4;\n"
"  level_name[Level1] = \"Base\"; level_name[Level2] = \"Shift\";\n"
"  level_name[Level3] = \"Alt Base\"; level_name[Level4] = \"Shift Alt\"; };\n"
" type \"PC_ALT_LEVEL2\" { modifiers = Alt; map[Alt] = Level2;\n"
"  level_name[Level1] = \"Base\"; level_name[Level2] = \"Alt\"; };\n"
" type \"PC_CONTROL_LEVEL2\" { modifiers = Control; map[Control] = Level2;\n"
"  level_name[Level1] = \"Base\"; level_name[Level2] = \"Control\"; };\n"
"};\n"
"xkb_compatibility \"devios\" {\n"
" virtual_modifiers NumLock,Alt,LevelThree,Super,Meta;\n"
" interpret.useModMapMods = AnyLevel; interpret.repeat = False;\n"
" interpret Caps_Lock+AnyOfOrNone(all) { action = LockMods(modifiers=Lock); };\n"
" interpret Num_Lock+AnyOf(all) { virtualModifier = NumLock;\n"
"  action = LockMods(modifiers=NumLock); };\n"
" interpret ISO_Level3_Shift+AnyOf(all) { virtualModifier = LevelThree;\n"
"  useModMapMods = level1; action = SetMods(modifiers=LevelThree,clearLocks); };\n"
" interpret Alt_L+AnyOf(all) { virtualModifier = Alt;\n"
"  action = SetMods(modifiers=modMapMods,clearLocks); };\n"
" interpret Meta_L+AnyOf(all) { virtualModifier = Meta;\n"
"  action = SetMods(modifiers=modMapMods,clearLocks); };\n"
" interpret Super_L+AnyOf(all) { virtualModifier = Super;\n"
"  action = SetMods(modifiers=modMapMods,clearLocks); };\n"
" interpret Super_R+AnyOf(all) { virtualModifier = Super;\n"
"  action = SetMods(modifiers=modMapMods,clearLocks); };\n"
" interpret Any+AnyOf(all) { action = SetMods(modifiers=modMapMods,clearLocks); };\n"
" indicator \"Caps Lock\" { whichModState = locked; modifiers = Lock; };\n"
" indicator \"Num Lock\" { whichModState = locked; modifiers = NumLock; };\n"
"};\n"
"xkb_symbols \"devios\" {\n"
" name[Group1] = \"English (US)\";\n"
" key <ESC> { [ Escape ] };\n"
" key <TLDE> { [ grave, asciitilde ] };\n"
" key <AE01> { [ 1, exclam ] }; key <AE02> { [ 2, at ] };\n"
" key <AE03> { [ 3, numbersign ] }; key <AE04> { [ 4, dollar ] };\n"
" key <AE05> { [ 5, percent ] }; key <AE06> { [ 6, asciicircum ] };\n"
" key <AE07> { [ 7, ampersand ] }; key <AE08> { [ 8, asterisk ] };\n"
" key <AE09> { [ 9, parenleft ] }; key <AE10> { [ 0, parenright ] };\n"
" key <AE11> { [ minus, underscore ] }; key <AE12> { [ equal, plus ] };\n"
" key <BKSP> { [ BackSpace ] };\n"
" key <TAB> { [ Tab, ISO_Left_Tab ] };\n"
" key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] };\n"
" key <AD04> { [ r, R ] }; key <AD05> { [ t, T ] }; key <AD06> { [ y, Y ] };\n"
" key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] }; key <AD09> { [ o, O ] };\n"
" key <AD10> { [ p, P ] };\n"
" key <AD11> { [ bracketleft, braceleft ] }; key <AD12> { [ bracketright, braceright ] };\n"
" key <BKSL> { [ backslash, bar ] };\n"
" key <RTRN> { [ Return ] };\n"
" key <CAPS> { [ Caps_Lock ] };\n"
" key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] };\n"
" key <AC04> { [ f, F ] }; key <AC05> { [ g, G ] }; key <AC06> { [ h, H ] };\n"
" key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] }; key <AC09> { [ l, L ] };\n"
" key <AC10> { [ semicolon, colon ] }; key <AC11> { [ apostrophe, quotedbl ] };\n"
" key <LFSH> { [ Shift_L ] };\n"
" key <LSGT> { type = \"FOUR_LEVEL\", [ less, greater, bar, brokenbar ] };\n"
" key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] };\n"
" key <AB04> { [ v, V ] }; key <AB05> { [ b, B ] }; key <AB06> { [ n, N ] };\n"
" key <AB07> { [ m, M ] };\n"
" key <AB08> { [ comma, less ] }; key <AB09> { [ period, greater ] };\n"
" key <AB10> { [ slash, question ] };\n"
" key <RTSH> { [ Shift_R ] };\n"
" key <LCTL> { [ Control_L ] }; key <RCTL> { [ Control_R ] };\n"
" key <LWIN> { [ Super_L ] }; key <RWIN> { [ Super_R ] };\n"
" key <LALT> { [ Alt_L, Meta_L ] }; key <RALT> { [ ISO_Level3_Shift ] };\n"
" key <SPCE> { [ space ] }; key <COMP> { [ Menu ] };\n"
" key <FK01> { [ F1 ] }; key <FK02> { [ F2 ] }; key <FK03> { [ F3 ] };\n"
" key <FK04> { [ F4 ] }; key <FK05> { [ F5 ] }; key <FK06> { [ F6 ] };\n"
" key <FK07> { [ F7 ] }; key <FK08> { [ F8 ] }; key <FK09> { [ F9 ] };\n"
" key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };\n"
" key <PRSC> { type = \"PC_ALT_LEVEL2\", [ Print, Sys_Req ] };\n"
" key <SCLK> { [ Scroll_Lock ] };\n"
" key <PAUS> { type = \"PC_CONTROL_LEVEL2\", [ Pause, Break ] };\n"
" key <INS> { [ Insert ] }; key <HOME> { [ Home ] }; key <PGUP> { [ Prior ] };\n"
" key <DELE> { [ Delete ] }; key <END> { [ End ] }; key <PGDN> { [ Next ] };\n"
" key <UP> { [ Up ] }; key <LEFT> { [ Left ] }; key <DOWN> { [ Down ] };\n"
" key <RGHT> { [ Right ] };\n"
" key <NMLK> { [ Num_Lock ] };\n"
" key <KPDV> { [ KP_Divide ] }; key <KPMU> { [ KP_Multiply ] };\n"
" key <KPSU> { [ KP_Subtract ] }; key <KPAD> { [ KP_Add ] };\n"
" key <KPEN> { [ KP_Enter ] };\n"
" key <KP7> { [ KP_Home, KP_7 ] }; key <KP8> { [ KP_Up, KP_8 ] };\n"
" key <KP9> { [ KP_Prior, KP_9 ] }; key <KP4> { [ KP_Left, KP_4 ] };\n"
" key <KP5> { [ KP_Begin, KP_5 ] }; key <KP6> { [ KP_Right, KP_6 ] };\n"
" key <KP1> { [ KP_End, KP_1 ] }; key <KP2> { [ KP_Down, KP_2 ] };\n"
" key <KP3> { [ KP_Next, KP_3 ] }; key <KP0> { [ KP_Insert, KP_0 ] };\n"
" key <KPDL> { [ KP_Delete, KP_Decimal ] };\n"
" key <MUTE> { [ XF86AudioMute ] }; key <VOL-> { [ XF86AudioLowerVolume ] };\n"
" key <VOL+> { [ XF86AudioRaiseVolume ] }; key <POWR> { [ XF86PowerOff ] };\n"
" key <I172> { [ XF86AudioPlay ] }; key <I171> { [ XF86AudioNext ] };\n"
" key <I173> { [ XF86AudioPrev ] };\n"
" key <I232> { [ XF86MonBrightnessDown ] }; key <I233> { [ XF86MonBrightnessUp ] };\n"
" modifier_map Shift { <LFSH>, <RTSH> };\n"
" modifier_map Lock { <CAPS> };\n"
" modifier_map Control { <LCTL>, <RCTL> };\n"
" modifier_map Mod1 { <LALT> };\n"
" modifier_map Mod2 { <NMLK> };\n"
" modifier_map Mod4 { <LWIN>, <RWIN> };\n"
" modifier_map Mod5 { <RALT> };\n"
"};\n"
"};\n";

const unsigned wl_keymap_us_len = sizeof wl_keymap_us;

/* OS key code (USB HID usage, input.h) -> Linux evdev code
 * (linux/input-event-codes.h).  Every non-zero entry has a keycode
 * (evdev + 8) in the keymap above.  HID's non-US # key (0x32) is evdev's
 * KEY_BACKSLASH, as Linux's own HID driver maps it. */
static const uint8_t hid_evdev[KEY_RIGHTMETA + 1] = {
    [KEY_A] = 30, [KEY_B] = 48, [KEY_C] = 46, [KEY_D] = 32, [KEY_E] = 18,
    [KEY_F] = 33, [KEY_G] = 34, [KEY_H] = 35, [KEY_I] = 23, [KEY_J] = 36,
    [KEY_K] = 37, [KEY_L] = 38, [KEY_M] = 50, [KEY_N] = 49, [KEY_O] = 24,
    [KEY_P] = 25, [KEY_Q] = 16, [KEY_R] = 19, [KEY_S] = 31, [KEY_T] = 20,
    [KEY_U] = 22, [KEY_V] = 47, [KEY_W] = 17, [KEY_X] = 45, [KEY_Y] = 21,
    [KEY_Z] = 44,
    [KEY_1] = 2, [KEY_2] = 3, [KEY_3] = 4, [KEY_4] = 5, [KEY_5] = 6,
    [KEY_6] = 7, [KEY_7] = 8, [KEY_8] = 9, [KEY_9] = 10, [KEY_0] = 11,
    [KEY_ENTER] = 28, [KEY_ESC] = 1, [KEY_BACKSPACE] = 14, [KEY_TAB] = 15,
    [KEY_SPACE] = 57, [KEY_MINUS] = 12, [KEY_EQUAL] = 13,
    [KEY_LEFTBRACE] = 26, [KEY_RIGHTBRACE] = 27, [KEY_BACKSLASH] = 43,
    [KEY_NONUS_HASH] = 43, [KEY_SEMICOLON] = 39, [KEY_APOSTROPHE] = 40,
    [KEY_GRAVE] = 41, [KEY_COMMA] = 51, [KEY_DOT] = 52, [KEY_SLASH] = 53,
    [KEY_CAPSLOCK] = 58,
    [KEY_F1] = 59, [KEY_F2] = 60, [KEY_F3] = 61, [KEY_F4] = 62,
    [KEY_F5] = 63, [KEY_F6] = 64, [KEY_F7] = 65, [KEY_F8] = 66,
    [KEY_F9] = 67, [KEY_F10] = 68, [KEY_F11] = 87, [KEY_F12] = 88,
    [KEY_SYSRQ] = 99, [KEY_SCROLLLOCK] = 70, [KEY_PAUSE] = 119,
    [KEY_INSERT] = 110, [KEY_HOME] = 102, [KEY_PAGEUP] = 104,
    [KEY_DELETE] = 111, [KEY_END] = 107, [KEY_PAGEDOWN] = 109,
    [KEY_RIGHT] = 106, [KEY_LEFT] = 105, [KEY_DOWN] = 108, [KEY_UP] = 103,
    [KEY_NUMLOCK] = 69, [KEY_KPSLASH] = 98, [KEY_KPASTERISK] = 55,
    [KEY_KPMINUS] = 74, [KEY_KPPLUS] = 78, [KEY_KPENTER] = 96,
    [KEY_KP1] = 79, [KEY_KP2] = 80, [KEY_KP3] = 81, [KEY_KP4] = 75,
    [KEY_KP5] = 76, [KEY_KP6] = 77, [KEY_KP7] = 71, [KEY_KP8] = 72,
    [KEY_KP9] = 73, [KEY_KP0] = 82, [KEY_KPDOT] = 83,
    [KEY_102ND] = 86, [KEY_COMPOSE] = 127, [KEY_POWER] = 116,
    [KEY_MUTE] = 113, [KEY_VOLUMEUP] = 115, [KEY_VOLUMEDOWN] = 114,
    [KEY_LEFTCTRL] = 29, [KEY_LEFTSHIFT] = 42, [KEY_LEFTALT] = 56,
    [KEY_LEFTMETA] = 125, [KEY_RIGHTCTRL] = 97, [KEY_RIGHTSHIFT] = 54,
    [KEY_RIGHTALT] = 100, [KEY_RIGHTMETA] = 126,
};

/* the media keys outside HID page 7, from KEY_PLAYPAUSE (0x100) on */
static const uint8_t ext_evdev[KEY_BRIGHTNESSUP - KEY_PLAYPAUSE + 1] = {
    [KEY_PLAYPAUSE - KEY_PLAYPAUSE] = 164,
    [KEY_NEXTSONG - KEY_PLAYPAUSE] = 163,
    [KEY_PREVSONG - KEY_PLAYPAUSE] = 165,       /* KEY_PREVIOUSSONG */
    [KEY_BRIGHTNESSDOWN - KEY_PLAYPAUSE] = 224,
    [KEY_BRIGHTNESSUP - KEY_PLAYPAUSE] = 225,
};

int wl_hid_to_evdev(uint16_t hid)
{
    if (hid < sizeof hid_evdev)
        return hid_evdev[hid];
    if (hid >= KEY_PLAYPAUSE && hid <= KEY_BRIGHTNESSUP)
        return ext_evdev[hid - KEY_PLAYPAUSE];
    return 0;
}
