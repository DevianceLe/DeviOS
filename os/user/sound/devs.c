/* devs.c -- sounddevs: dv-sound's devices, the way a desktop has them (docs/sound-control.md, "Devices and defaults").
 *
 * KEYS.  Every output and every input is a device with a key that stays the same over a replug and a restart: the card's
 * outputs are "speaker", "headphones", "line", its inputs "in<pin>" ("in19"); a USB one is "usb." and the name the device
 * gives itself, letters and digits only ("usb.Logitech_A50_Game"; a second one of the same name "...#2").  The friendly
 * name is the device's own.  Devices that are not connected stay remembered (DS_N of each direction), with their volume,
 * mute, balance or boost, and their place in the order.
 *
 * WHICH ONE IS USED.  Each direction has an ORDER of preference; the first in it is THE DEFAULT.  The first connected one
 * is used: when the default goes the next one plays, when it comes back it plays again.  One marked "never by itself" is
 * passed over while another is connected (the default never is).  "Use now" (ds_use) takes a connected one for the moment,
 * until the next device comes or goes.  A device seen for the very first time goes to the top of the order (it becomes the
 * default) while "switch to new devices" is on, as it is at first, else to the end; the card's own are there from the
 * start and always go to the end.  Once seen, its place is remembered.
 *
 * ctl.c feeds the outputs' scans and does what ds_pick says, cap.c the inputs'; both keep the values here, mixer.conf
 * keeps all of it ("dev" and "switchnew" lines, written by ds_conf_put).  Nothing here touches a device: PC tests include
 * this file alone. */
#ifndef DS_TEST
#include "dvs.h"
#include "klib.h"
#endif

struct sdev ds_dev[2][DS_N];
int ds_switchnew = 1;
static int ds_now[2] = { -1, -1 };          /* "use now", -1: none */
static int ins[2];                          /* where this scan puts the next new device that becomes the default */
static struct { int known, volume, muted, balance, boost; } legacy_usb[2][3];  /* an old mixer.conf's "usb", "usb2", "usb3" values */
static int loading;                         /* mixer.conf is being read: ranks as written, put in order at its end */

/* ------------------------------------------------------------ the order */
static int used_n(int dir)
{
    int n = 0;
    for (int i = 0; i < DS_N; i++) n += ds_dev[dir][i].used;
    return n;
}

/* ranks 0..n-1 in the order they have (equal ones: the lower index first) */
static void renumber(int dir)
{
    if (loading) return;
    struct sdev *v = ds_dev[dir];
    int next = 0, n = used_n(dir);
    char done[DS_N];
    memset(done, 0, sizeof done);
    while (next < n) {
        int b = -1;
        for (int i = 0; i < DS_N; i++)
            if (v[i].used && !done[i] && (b < 0 || v[i].rank < v[b].rank)) b = i;
        if (b < 0) break;
        done[b] = 1;
        v[b].rank = next++;
    }
}

struct sdev *ds_find(int dir, const char *key)
{
    for (int i = 0; i < DS_N; i++) if (ds_dev[dir][i].used && !strcmp(ds_dev[dir][i].key, key)) return &ds_dev[dir][i];
    return 0;
}

struct sdev *ds_by_id(int dir, uint32_t id)
{
    for (int i = 0; i < DS_N; i++) if (ds_dev[dir][i].used && ds_dev[dir][i].id == id) return &ds_dev[dir][i];
    return 0;
}

int ds_index(int dir, const struct sdev *d) { return d ? (int)(d - ds_dev[dir]) : -1; }

/* the i-th in the order (0: the default), 0 past the end */
struct sdev *ds_nth(int dir, int i)
{
    for (int k = 0; k < DS_N; k++) if (ds_dev[dir][k].used && ds_dev[dir][k].rank == i) return &ds_dev[dir][k];
    return 0;
}

/* a new record at place at (-1: the end); a full table forgets the last one that is not connected */
static struct sdev *ds_new(int dir, const char *key, const char *name, int at)
{
    struct sdev *v = ds_dev[dir], *d = 0;
    for (int i = 0; i < DS_N && !d; i++) if (!v[i].used) d = &v[i];
    for (int i = 0; i < DS_N && !d; i++) {
        if (v[i].present) continue;
        struct sdev *l = 0;
        for (int k = 0; k < DS_N; k++) if (v[k].used && !v[k].present && (!l || v[k].rank > l->rank)) l = &v[k];
        d = l;
    }
    if (!d) return 0;
    memset(d, 0, sizeof *d);
    d->used = 1;
    d->volume = 100;
    strlcpy(d->key, key, sizeof d->key);
    strlcpy(d->name, name ? name : "", sizeof d->name);
    d->id = ds_id(dir, d->key);
    int n = used_n(dir) - 1;
    if (at < 0 || at > n) d->rank = loading ? 1000 + n : n;        /* an old line's: after every "dev" line */
    else {
        for (int i = 0; i < DS_N; i++) if (v[i].used && &v[i] != d && v[i].rank >= at) v[i].rank++;
        d->rank = at;
    }
    renumber(dir);
    for (int j = 0; j < 3 && !d->known && !strncmp(key, "usb.", 4); j++)  /* the first USB devices after an old mixer.conf, in its order */
        if (legacy_usb[dir][j].known) {
            d->known = 1;
            d->volume = legacy_usb[dir][j].volume;
            d->muted = legacy_usb[dir][j].muted;
            d->balance = legacy_usb[dir][j].balance;
            d->boost = legacy_usb[dir][j].boost;
            legacy_usb[dir][j].known = 0;
        }
    return d;
}

/* ------------------------------------------------------------ scans */
void ds_scan_begin(int dir)
{
    for (int i = 0; i < DS_N; i++) { struct sdev *d = &ds_dev[dir][i]; d->was = d->present; d->present = 0; }
    ins[dir] = 0;
}

struct sdev *ds_seen(int dir, const char *key, const char *name, int hw, int builtin)
{
    char k[DS_KEY];
    struct sdev *d = ds_find(dir, key);
    strlcpy(k, key, sizeof k);
    for (int n = 2; d && d->present && n < 10; n++) {         /* two of the same name at once */
        ksnprintf(k, sizeof k, "%.44s#%d", key, n);
        d = ds_find(dir, k);
    }
    if (d && d->present) return 0;
    if (!d) {
        int top = !builtin && ds_switchnew;
        d = ds_new(dir, k, name, top ? ins[dir] : -1);
        if (!d) return 0;
        d->fresh = 1;
        if (top) ins[dir]++;
    }
    if (name && *name && strcmp(d->name, name)) strlcpy(d->name, name, sizeof d->name);
    d->present = 1;
    d->hw = hw;
    return d;
}

/* 1: something came or went (the moment's choice ends then) */
int ds_scan_end(int dir)
{
    int ch = 0;
    for (int i = 0; i < DS_N; i++) {
        struct sdev *d = &ds_dev[dir][i];
        if (d->used && d->present != d->was) ch = 1;
        if (!d->present) d->hw = -1;
    }
    if (ch) ds_now[dir] = -1;
    return ch;
}

/* ------------------------------------------------------------ the choice */
int ds_pick(int dir)
{
    struct sdev *v = ds_dev[dir];
    int n = ds_now[dir];
    if (n >= 0 && v[n].used && v[n].present) return n;
    int best = -1, never = -1;
    for (int i = 0; i < DS_N; i++) {
        if (!v[i].used || !v[i].present) continue;
        if (v[i].noauto && v[i].rank) { if (never < 0 || v[i].rank < v[never].rank) never = i; continue; }
        if (best < 0 || v[i].rank < v[best].rank) best = i;
    }
    return best >= 0 ? best : never;                         /* "never by itself": only when nothing else is there */
}

/* for a stream that asked for want (its key, "" none) of a program set to pin: the device it gets */
int ds_resolve(int dir, const char *want, const char *pin)
{
    struct sdev *d;
    if (want && *want && (d = ds_find(dir, want)) && d->present) return ds_index(dir, d);
    if (pin && *pin && (d = ds_find(dir, pin)) && d->present) return ds_index(dir, d);
    return ds_pick(dir);
}

int ds_temp(int dir) { return ds_now[dir]; }

void ds_set_default(int dir, int i)
{
    if (i < 0 || i >= DS_N || !ds_dev[dir][i].used) return;
    ds_dev[dir][i].rank = -1;
    renumber(dir);
    ds_now[dir] = -1;
}

int ds_use(int dir, int i)
{
    if (i < 0) { ds_now[dir] = -1; return 0; }
    if (i >= DS_N || !ds_dev[dir][i].used || !ds_dev[dir][i].present) return -1;
    ds_now[dir] = i;
    return 0;
}

int ds_move(int dir, int i, int delta)
{
    if (i < 0 || i >= DS_N || !ds_dev[dir][i].used || !delta) return -1;
    struct sdev *d = &ds_dev[dir][i], *o = ds_nth(dir, d->rank + (delta < 0 ? -1 : 1));
    if (!o) return -1;
    int r = d->rank;
    d->rank = o->rank;
    o->rank = r;
    return 0;
}

int ds_forget(int dir, int i)
{
    if (i < 0 || i >= DS_N || !ds_dev[dir][i].used || ds_dev[dir][i].present) return -1;
    ds_dev[dir][i].used = 0;
    if (ds_now[dir] == i) ds_now[dir] = -1;
    renumber(dir);
    return 0;
}

/* "usb." and the name: letters and digits, others one '_' */
void ds_usb_key(char *out, size_t cap, const char *name)
{
    size_t n = strlcpy(out, "usb.", cap);
    int us = 1;
    for (; name && *name && n + 1 < cap && n < 44; name++) {
        char c = *name;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!ok && us) continue;
        out[n++] = ok ? c : '_';
        us = !ok;
    }
    while (n > 4 && out[n - 1] == '_') n--;
    if (n == 4 && n + 6 < cap) { memcpy(out + 4, "device", 6); n = 10; }
    out[n] = 0;
}

/* ------------------------------------------------------------ mixer.conf */
static const char *word(const char *s, char *w, size_t cap)
{
    size_t n = 0;
    while (*s == ' ') s++;
    while (*s && *s != ' ') { if (n + 1 < cap) w[n++] = *s; s++; }
    w[n] = 0;
    while (*s == ' ') s++;
    return s;
}

/* "dev out|in RANK NOAUTO KNOWN VOLUME MUTED BALANCE BOOST KEY NAME..." and "switchnew 0|1": 1 when it was one */
int ds_conf_line(const char *l)
{
    if (!strncmp(l, "switchnew ", 10)) { ds_switchnew = kstrtol(l + 10, 0, 10) != 0; return 1; }
    if (strncmp(l, "dev ", 4)) return 0;
    char w[DS_KEY];
    const char *s = word(l + 4, w, sizeof w);
    int dir = !strcmp(w, "out") ? DS_OUT : !strcmp(w, "in") ? DS_IN : -1;
    long v[7];
    if (dir < 0) return 1;
    for (int i = 0; i < 7; i++) {
        char *e;
        v[i] = kstrtol(s, &e, 10);
        if (e == s) return 1;
        s = e;
    }
    s = word(s, w, sizeof w);
    if (!w[0] || v[3] < 0 || v[3] > 100 || v[6] < 0 || v[6] > 100 || v[5] < -100 || v[5] > 100) return 1;
    struct sdev *d = ds_find(dir, w);
    if (!d && !(d = ds_new(dir, w, s, -1))) return 1;
    if (*s) strlcpy(d->name, s, sizeof d->name);
    d->rank = (int)KMAX(0L, KMIN(v[0], 999L));
    d->noauto = v[1] != 0;
    d->known = v[2] != 0;
    d->volume = (int)v[3];
    d->muted = v[4] != 0;
    d->balance = (int)v[5];
    d->boost = (int)v[6];
    return 1;
}

/* around reading mixer.conf */
void ds_conf_begin(void) { loading = 1; }
void ds_conf_done(void) { loading = 0; renumber(DS_OUT); renumber(DS_IN); }

/* an old line ("out KEY V M B", cap.c's "in NID V M BOOST"): the values of key, if no "dev" line had them */
void ds_legacy(int dir, const char *key, int volume, int muted, int balance, int boost)
{
    if (volume < 0 || volume > 100) return;
    int j = !strcmp(key, "usb") ? 0 : !strcmp(key, "usb2") ? 1 : !strcmp(key, "usb3") ? 2 : -1;    /* usbaudio2's several USB outputs */
    if (j >= 0) {
        legacy_usb[dir][j].known = 1;
        legacy_usb[dir][j].volume = volume;
        legacy_usb[dir][j].muted = muted != 0;
        legacy_usb[dir][j].balance = balance >= -100 && balance <= 100 ? balance : 0;
        legacy_usb[dir][j].boost = boost >= 0 && boost <= 100 ? boost : 0;
        return;
    }
    struct sdev *d = ds_find(dir, key);
    if (d && d->known) return;
    if (!d && !(d = ds_new(dir, key, "", -1))) return;
    d->known = 1;
    d->volume = volume;
    d->muted = muted != 0;
    d->balance = balance >= -100 && balance <= 100 ? balance : 0;
    d->boost = boost >= 0 && boost <= 100 ? boost : 0;
}

int ds_conf_put(char *b, int cap)
{
    static const char *const dn[2] = { "out", "in" };
    int n = ksnprintf(b, (size_t)cap, "switchnew %d\n", ds_switchnew);
    for (int dir = 0; dir < 2; dir++)
        for (int r = 0; n < cap; r++) {
            struct sdev *d = ds_nth(dir, r);
            if (!d) break;
            n += ksnprintf(b + n, (size_t)(cap - n), "dev %s %d %d %d %d %d %d %d %s %s\n", dn[dir], d->rank, d->noauto, d->known, d->volume,
                           d->muted, d->balance, d->boost, d->key, d->name);
        }
    return n < cap ? n : cap;
}

/* never 0; the same as ctl.c's ids (an item's id is made of kind and key) */
uint32_t ds_id(int dir, const char *key)
{
    uint32_t h = 2166136261u ^ (uint32_t)(dir == DS_OUT ? 1 : 2);   /* SCTL_OUTPUT, SCTL_INPUT */
    for (; *key; key++) h = (h ^ (uint8_t)*key) * 16777619u;
    return h ? h : 1;
}
