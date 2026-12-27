/* fanpolicy.h -- dv-power's fan levels for a mode (dv_power.c).
 * Levels: -1 the BIOS's (or the board's), 0 off, 1 low, 2 high.  Modes: 0 auto, 1 quiet, 2 normal, 3 max, 4 manual (man: its
 * level).  t: the CPU in m degC, -1 none.  prev: the level before.
 *   - auto, and every mode without a temperature reading: the BIOS's (nothing set from a saved choice before a reading);
 *   - every other mode: high from hot_mc (90 C; `sensors hot N`) until 10 degrees lower (*hot);
 *   - quiet: off below 55 C, on (low) again from 60; normal: low, high from 75, back below 70; max: high;
 *     (off is the machine's level: the sensors add-on keeps a CPU fan at low, it never stops one)
 *   - manual: its level; off and low are lifted by the temperature, to low from 60 C and to high from 70 C, each until 10
 *     degrees lower (*lift: 0, 1 low, 2 high). */
#ifndef FANPOLICY_H
#define FANPOLICY_H
static inline int fan_policy(int mode, int man, int prev, int t, int hot_mc, int *hot, int *lift)
{
    if (!mode || t < 0) { *hot = 0; *lift = 0; return -1; }
    if (!*hot && t >= hot_mc) *hot = 1;
    else if (*hot && t < hot_mc - 10000) *hot = 0;
    int l = *lift;                         /* the manual lift, kept up to date in every mode */
    if (t >= 70000) l = 2;
    else if (l == 2 && t < 60000) l = t >= 50000 ? 1 : 0;
    if (l < 1 && t >= 60000) l = 1;
    else if (l == 1 && t < 50000) l = 0;
    *lift = mode == 4 && man < 2 ? l : 0;
    if (*hot) return 2;
    if (mode == 1) return prev == 0 ? (t >= 60000 ? 1 : 0) : (t < 55000 ? 0 : 1);
    if (mode == 2) return prev == 2 ? (t < 70000 ? 1 : 2) : (t >= 75000 ? 2 : 1);
    if (mode == 3) return 2;
    if (man < 0) man = 1;
    return man > l ? man : l;
}
#endif
