/* eqctl.c -- equalizer: what the equalizer is set to, its presets, SCTLIO_EQ (sndctl.h) and its lines in
 * /etc/devios/mixer.conf.  dv_sound.c makes the filters of a setting (mx_eq, eq.c); ctl.c reads and writes mixer.conf and
 * passes on the lines and the requests that are the equalizer's.
 *
 * KEPT in mixer.conf, with the volumes (ctl.c saves it 1.5 s after the last change):
 *   eq ON PREAMP G31 G62 G125 G250 G500 G1k G2k G4k G8k G16k        tenths of a dB; only when not off and flat
 *   eqpreset PREAMP G31 .. G16k NAME                               each own preset, NAME last (it may have spaces)
 * An older dv-sound skips those lines (and leaves them out when it saves).  A damaged "eq" line: the equalizer starts off
 * and flat; a damaged "eqpreset" line is left out; either says so in the log in one line, without what was in it.
 * The log never gets a preset's name (the owner typed it). */
#include "eq.h"
#include "sndctl.h"
#include "dvs.h"
#include "klib.h"
#include "debug.h"

struct preset { char name[SCTL_EQ_NAME]; int preamp; int gain[EQ_BANDS]; };

/* The built-in ones (tenths of a dB, 31 Hz .. 16 kHz).  The preamp leaves the loudest point of the whole curve (the bands
 * overlap: one octave each) at most 1.5 dB above the music, so the limiter seldom has to act. */
static const struct preset builtin[] = {
    { "Flat",            0, {   0,   0,   0,   0,   0,   0,   0,   0,   0,   0 } },
    { "Bass boost",    -60, {  60,  55,  40,  20,   0,   0,   0,   0,   0,   0 } },
    { "Bass reduce",     0, { -60, -55, -40, -20,   0,   0,   0,   0,   0,   0 } },
    { "Treble boost",  -55, {   0,   0,   0,   0,   0,   0,  20,  40,  55,  60 } },
    { "Treble reduce",   0, {   0,   0,   0,   0,   0,   0, -20, -40, -55, -60 } },
    { "Vocal",         -40, { -30, -30, -10,  10,  35,  40,  35,  20,   0, -20 } },
    { "Rock",          -40, {  45,  35,  20, -10, -20, -10,  15,  30,  40,  45 } },
    { "Pop",           -40, { -10,   0,  20,  35,  40,  30,  10,   0, -10, -15 } },
    { "Jazz",          -25, {  30,  25,  10,  15, -10, -10,   0,  10,  25,  30 } },
    { "Classical",     -15, {  25,  20,  10,   0,   0,   0,  -5,   0,  15,  25 } },
    { "Electronic",    -50, {  55,  45,  15,   0, -15,  -5,  10,  20,  35,  40 } },
    { "Loudness",      -55, {  60,  45,  20,   0, -10, -10,   0,  15,  35,  45 } },
    { "Small speakers", -35, { -40, -20,  20,  40,  30,  10,   0,  10,  20,  10 } },
    { "Headphones",    -10, {  20,  15,   0, -10, -10,   0,  10,  20,  10, -10 } },
};
#define NBUILTIN ((int)(sizeof builtin / sizeof builtin[0]))
#define CUSTOM "Custom"

static struct preset own[SCTL_EQ_OWN];
static int nown;
static struct eq_setting now;          /* off and flat until mixer.conf says more */
static int bad_eq, bad_presets;        /* damaged lines of mixer.conf */

static const struct preset *preset_at(int i)
{
    if (i >= 0 && i < NBUILTIN) return &builtin[i];
    if (i >= NBUILTIN && i < NBUILTIN + nown) return &own[i - NBUILTIN];
    return 0;
}
static int preset_find(const char *name)
{
    for (int i = 0; i < NBUILTIN + nown; i++) if (!strcasecmp(preset_at(i)->name, name)) return i;
    return -1;
}
/* the preset the setting is (its values, exactly), -1 none */
static int preset_now(void)
{
    for (int i = 0; i < NBUILTIN + nown; i++) {
        const struct preset *p = preset_at(i);
        int same = p->preamp == now.preamp;
        for (int k = 0; k < EQ_BANDS && same; k++) same = p->gain[k] == now.gain[k];
        if (same) return i;
    }
    return -1;
}

static int ok_db(int v) { return v >= EQ_DB_MIN && v <= EQ_DB_MAX; }

/* a name as given: no spaces at either end, 1..31 bytes, no control characters; 0: it cannot be a preset's */
static int clean_name(const char *in, char out[SCTL_EQ_NAME])
{
    size_t n = 0;
    while (*in == ' ') in++;
    for (; in[n]; n++) if ((unsigned char)in[n] < 0x20 || in[n] == 0x7f || n >= SCTL_EQ_NAME - 1) return 0;
    while (n && in[n - 1] == ' ') n--;
    if (!n) return 0;
    memcpy(out, in, n);
    out[n] = 0;
    return 1;
}
/* a name an own preset may have: not a built-in's, not "Custom" */
static int own_name_ok(const char *name)
{
    if (!strcasecmp(name, CUSTOM)) return 0;
    for (int i = 0; i < NBUILTIN; i++) if (!strcasecmp(builtin[i].name, name)) return 0;
    return 1;
}

static void apply(int save)
{
    mx_eq(&now);
    if (save) ctl_save();
    else ctl_changed();
}

/* ================================================================ mixer.conf */
void eqc_conf_begin(void)
{
    memset(&now, 0, sizeof now);
    nown = 0;
    bad_eq = bad_presets = 0;
}

/* n numbers after the word, each a whole number; the rest (after one space), 0: not so */
static const char *conf_nums(const char *s, int *v, int n)
{
    for (int i = 0; i < n; i++) {
        char *e;
        if (*s != ' ') return 0;
        s++;
        long x = kstrtol(s, &e, 10);
        if (e == s || (*e && *e != ' ') || x < -1000 || x > 1000) return 0;
        v[i] = (int)x;
        s = e;
    }
    return s;
}

/* 1: the line was the equalizer's */
int eqc_conf_line(const char *l)
{
    int v[2 + EQ_BANDS];
    if (!strncmp(l, "eq ", 3)) {
        const char *r = conf_nums(l + 2, v, 2 + EQ_BANDS);
        int ok = r && !*r && (v[0] == 0 || v[0] == 1);
        for (int k = 1; ok && k < 2 + EQ_BANDS; k++) ok = ok_db(v[k]);
        if (!ok) { bad_eq = 1; memset(&now, 0, sizeof now); return 1; }
        now.on = v[0];
        now.preamp = v[1];
        for (int k = 0; k < EQ_BANDS; k++) now.gain[k] = v[2 + k];
        return 1;
    }
    if (!strncmp(l, "eqpreset ", 9)) {
        const char *r = conf_nums(l + 8, v, 1 + EQ_BANDS);
        int ok = r && *r == ' ';
        for (int k = 0; ok && k < 1 + EQ_BANDS; k++) ok = ok_db(v[k]);
        struct preset p;
        memset(&p, 0, sizeof p);
        ok = ok && clean_name(r + 1, p.name) && own_name_ok(p.name) && nown < SCTL_EQ_OWN;
        for (int i = 0; ok && i < nown; i++) ok = strcasecmp(own[i].name, p.name) != 0;
        if (!ok) { bad_presets++; return 1; }
        p.preamp = v[0];
        for (int k = 0; k < EQ_BANDS; k++) p.gain[k] = v[1 + k];
        own[nown++] = p;
        return 1;
    }
    return 0;
}

void eqc_conf_done(void)
{
    if (bad_eq) klog(KLOG_WARN, "dv-sound: mixer.conf: the equalizer's line is damaged: the equalizer starts off and flat");
    if (bad_presets) klog(KLOG_WARN, "dv-sound: mixer.conf: %d equalizer preset line%s damaged: left out", bad_presets, bad_presets == 1 ? " is" : "s are");
    mx_eq(&now);
}

int eqc_conf_put(char *b, int cap)
{
    int n = 0;
    if (cap <= 0) return 0;
    int kept = now.on || now.preamp;
    for (int k = 0; k < EQ_BANDS; k++) kept |= now.gain[k] != 0;
    if (kept) {
        n += ksnprintf(b + n, (size_t)(cap - n), "eq %d %d", now.on, now.preamp);
        for (int k = 0; k < EQ_BANDS && n < cap; k++) n += ksnprintf(b + n, (size_t)(cap - n), " %d", now.gain[k]);
        if (n < cap) n += ksnprintf(b + n, (size_t)(cap - n), "\n");
    }
    for (int i = 0; i < nown && n < cap; i++) {
        n += ksnprintf(b + n, (size_t)(cap - n), "eqpreset %d", own[i].preamp);
        for (int k = 0; k < EQ_BANDS && n < cap; k++) n += ksnprintf(b + n, (size_t)(cap - n), " %d", own[i].gain[k]);
        if (n < cap) n += ksnprintf(b + n, (size_t)(cap - n), " %s\n", own[i].name);
    }
    return n < cap ? n : cap - 1;
}

/* ================================================================ SCTLIO_EQ */
static void put_now(struct sctl_eq *x)
{
    x->flags = (now.on ? SCTLEQF_ON : 0) | (!eq_setting_flat(&now) ? SCTLEQF_ACTIVE : 0);
    x->preamp = now.preamp;
    for (int k = 0; k < EQ_BANDS; k++) { x->gain[k] = now.gain[k]; x->freq[k] = eq_freq_mhz[k]; }
    x->npresets = NBUILTIN + nown;
    x->nbuiltin = NBUILTIN;
    x->preset = preset_now();
    x->rate = mx_rate();
    strlcpy(x->name, x->preset >= 0 ? preset_at(x->preset)->name : CUSTOM, sizeof x->name);
    memset(x->name2, 0, sizeof x->name2);
}

static long eq_op(struct sctl_eq *x)
{
    char name[SCTL_EQ_NAME], name2[SCTL_EQ_NAME];
    x->name[sizeof x->name - 1] = x->name2[sizeof x->name2 - 1] = 0;
    switch (x->op) {
    case SCTLEQ_GET: return 0;
    case SCTLEQ_ON: {
        int on = x->value < 0 ? !now.on : x->value != 0;
        if (x->value > 1) return -EINVAL;
        if (on != now.on) {
            now.on = on;
            klog(KLOG_INFO, "dv-sound: the equalizer is %s", on ? "on" : "off");
            apply(1);
        }
        return 0; }
    case SCTLEQ_BAND:
        if (x->index < 0 || x->index >= EQ_BANDS || !ok_db(x->value)) return -EINVAL;
        if (now.gain[x->index] != x->value) { now.gain[x->index] = x->value; apply(1); }
        return 0;
    case SCTLEQ_PREAMP:
        if (!ok_db(x->value)) return -EINVAL;
        if (now.preamp != x->value) { now.preamp = x->value; apply(1); }
        return 0;
    case SCTLEQ_SET: {
        int same = now.preamp == x->preamp;
        if (!ok_db(x->preamp)) return -EINVAL;
        for (int k = 0; k < EQ_BANDS; k++) { if (!ok_db(x->gain[k])) return -EINVAL; same &= now.gain[k] == x->gain[k]; }
        if (!same) {
            now.preamp = x->preamp;
            for (int k = 0; k < EQ_BANDS; k++) now.gain[k] = x->gain[k];
            apply(1);
        }
        return 0; }
    case SCTLEQ_LOAD: {
        int i = x->name[0] ? (clean_name(x->name, name) ? preset_find(name) : -1) : x->index;
        const struct preset *p = preset_at(i);
        if (!p) return x->name[0] ? -ENOENT : -EINVAL;
        if (x->value != 0 && x->value != 1) return -EINVAL;
        now.preamp = p->preamp;
        for (int k = 0; k < EQ_BANDS; k++) now.gain[k] = p->gain[k];
        if (x->value) now.on = 1;
        klog(KLOG_INFO, "dv-sound: the equalizer: %s preset%s", i < NBUILTIN ? p->name : "an own", now.on ? "" : " (off)");
        apply(1);
        return 0; }
    case SCTLEQ_SAVE: {
        if (!clean_name(x->name, name)) return -EINVAL;
        int i = preset_find(name);
        if (i >= 0 && i < NBUILTIN) return -EPERM;           /* a built-in one's name */
        if (!own_name_ok(name)) return -EINVAL;              /* "Custom" */
        struct preset *p;
        if (i >= NBUILTIN) p = &own[i - NBUILTIN];
        else if (nown >= SCTL_EQ_OWN) return -ENOSPC;
        else p = &own[nown++];
        strlcpy(p->name, name, sizeof p->name);
        p->preamp = now.preamp;
        for (int k = 0; k < EQ_BANDS; k++) p->gain[k] = now.gain[k];
        klog(KLOG_INFO, "dv-sound: the equalizer: an own preset saved (%d now)", nown);
        ctl_save();
        return 0; }
    case SCTLEQ_DELETE: {
        int i = clean_name(x->name, name) ? preset_find(name) : -1;
        if (i < 0) return -ENOENT;
        if (i < NBUILTIN) return -EPERM;
        i -= NBUILTIN;
        memmove(&own[i], &own[i + 1], (size_t)(nown - i - 1) * sizeof own[0]);
        nown--;
        klog(KLOG_INFO, "dv-sound: the equalizer: an own preset deleted (%d now)", nown);
        ctl_save();
        return 0; }
    case SCTLEQ_RENAME: {
        int i = clean_name(x->name, name) ? preset_find(name) : -1;
        if (i < 0) return -ENOENT;
        if (i < NBUILTIN) return -EPERM;
        if (!clean_name(x->name2, name2) || !own_name_ok(name2)) return -EINVAL;
        int j = preset_find(name2);
        if (j >= 0 && j != i) return -EEXIST;
        strlcpy(own[i - NBUILTIN].name, name2, sizeof own[0].name);
        ctl_save();
        return 0; }
    }
    return -EINVAL;
}

long eqc_ioctl(struct dvs_req *r)
{
    struct sctl_eq x;
    memcpy(&x, r->in, sizeof x);
    long rc;
    if (x.op == SCTLEQ_PRESET) {
        const struct preset *p = preset_at(x.index);
        if (!p) return -EINVAL;
        put_now(&x);
        x.flags = x.index < NBUILTIN ? SCTLEQF_BUILTIN : 0;
        x.preamp = p->preamp;
        for (int k = 0; k < EQ_BANDS; k++) x.gain[k] = p->gain[k];
        strlcpy(x.name, p->name, sizeof x.name);
        rc = 0;
    } else {
        rc = eq_op(&x);
        if (rc < 0) return rc;
        memset(&x, 0, sizeof x);
        put_now(&x);
    }
    memcpy(r->out, &x, sizeof x);
    r->outlen = sizeof x;
    return rc;
}

/* for tests: the setting now */
const struct eq_setting *eqc_now(void) { return &now; }
