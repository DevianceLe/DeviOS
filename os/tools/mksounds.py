#!/usr/bin/env python3
"""mksounds.py -- synthesize DeviOS's sounds.

Every sound is made here from scratch: band-limited oscillators (additive
wavetables), two-operator FM bells, envelopes, a stereo echo.  No samples
from anywhere.  The set is a retro synth palette in the desktop's purple
mood: warm detuned pads, glassy FM bells, soft blips.

Output: 48 kHz, 16-bit, stereo RIFF/WAVE files in
data/usr/share/sounds/devios/ (the OS loads them at boot, sound.c):

  boot.wav      3.85 s  the startup sound, timed on the desktop's arrival after
                        the boot screen: `--candidates DIR` writes
                        startup-A/B/C.wav to listen to).  Before it: "deep sweep"
                        (deep_sweep(), the owner's pick of)
  click.wav     soft tick                 open.wav    rising two-note blip
  close.wav     falling two-note blip     notify.wav  soft synth two-note chime
  error.wav     low falling minor second  bell.wav    the terminal's BEL
  shutdown.wav  the boot chime's mirror: the chord fades while the drone's
                harmonics close from the top down into the low hum

Deterministic: the same script always writes the same bytes.
Usage: python3 tools/mksounds.py [outdir]
       python3 tools/mksounds.py --candidates DIR
"""
import math
import os
import struct
import sys

RATE = 48000
TAU = 2 * math.pi


def note(name):
    """'Eb4' -> Hz (equal temperament, A4 = 440)"""
    steps = {"C": -9, "D": -7, "E": -5, "F": -4, "G": -2, "A": 0, "B": 2}
    n = steps[name[0]]
    i = 1
    while name[i] in "b#":
        n += -1 if name[i] == "b" else 1
        i += 1
    return 440.0 * 2 ** ((n + 12 * (int(name[i:]) - 4)) / 12)


def table(harmonics, size=2048):
    """one cycle of sum(a * sin(k x)) normalised to peak 1"""
    t = [0.0] * size
    for k, a in harmonics:
        for i in range(size):
            t[i] += a * math.sin(TAU * k * i / size)
    peak = max(abs(v) for v in t) or 1.0
    return [v / peak for v in t]


# a soft "analog" saw: 1/k harmonics with a gentle roll-off (no aliasing:
# 12 harmonics of the pad's highest note stay below 6 kHz)
SAW = table([(k, (1.0 / k) * math.exp(-k / 7.0)) for k in range(1, 13)])
# a mellow synth voice: a few soft harmonics only (the notification chime,
# made soft on the owner's request, no glassy FM strike)
MELLOW = table([(1, 1.0), (2, 0.22), (3, 0.07), (4, 0.025)])
SINE = table([(1, 1.0)])
# a hollow triangle-ish tone for the error sound
TRI = table([(k, (1.0 / (k * k)) * (1 if (k // 2) % 2 == 0 else -1)) for k in range(1, 12, 2)])


class Buf:
    def __init__(self, seconds):
        self.n = int(seconds * RATE)
        self.l = [0.0] * self.n
        self.r = [0.0] * self.n

    def add(self, i, v, pan):
        """pan -1 (left) .. 1 (right), equal power"""
        if 0 <= i < self.n:
            a = (pan + 1) * math.pi / 4
            self.l[i] += v * math.cos(a)
            self.r[i] += v * math.sin(a)


def env_adsr(t, dur, a, d, s, r):
    """attack/decay/sustain level/release (seconds), the note held for dur"""
    if t < a:
        return t / a
    if t < a + d:
        return 1 - (1 - s) * (t - a) / d
    if t < dur:
        return s
    if t < dur + r:
        return s * (1 - (t - dur) / r) ** 2
    return 0.0


def osc_table(buf, tab, f, start, dur, amp, pan, a, d, s, r, vib=0.0):
    """a wavetable oscillator note"""
    size = len(tab)
    ph = 0.0
    i0 = int(start * RATE)
    for k in range(int((dur + r) * RATE)):
        t = k / RATE
        e = env_adsr(t, dur, a, d, s, r)
        fi = f * (1 + vib * math.sin(TAU * 4.7 * t))
        x = ph * size
        j = int(x)
        fr = x - j
        v = tab[j % size] * (1 - fr) + tab[(j + 1) % size] * fr
        buf.add(i0 + k, amp * e * v, pan)
        ph = (ph + fi / RATE) % 1.0


def fm_bell(buf, f, start, dur, amp, pan, ratio=3.5, index=2.4, decay=3.0):
    """two-operator FM: a sine carrier at f, modulated at f*ratio with a
    decaying index -- glassy at the strike, pure as it rings out"""
    i0 = int(start * RATE)
    for k in range(int(dur * RATE)):
        t = k / RATE
        e = math.exp(-decay * t) * min(1.0, t / 0.002)
        m = index * math.exp(-decay * 1.6 * t) * math.sin(TAU * f * ratio * t)
        buf.add(i0 + k, amp * e * math.sin(TAU * f * t + m), pan)


def echo(buf, delay, fb, mix):
    """a ping-pong echo"""
    dn = int(delay * RATE)
    l, r = buf.l, buf.r
    el, er = [0.0] * buf.n, [0.0] * buf.n
    for i in range(dn, buf.n):
        el[i] = r[i - dn] * mix + er[i - dn] * fb
        er[i] = l[i - dn] * mix + el[i - dn] * fb
    for i in range(buf.n):
        l[i] += el[i]
        r[i] += er[i]


def fade_tail(buf, seconds):
    n = int(seconds * RATE)
    for k in range(n):
        g = (1 - k / n) ** 2
        buf.l[buf.n - n + k] *= g
        buf.r[buf.n - n + k] *= g


def write(buf, path, peak_db):
    peak = max(max(abs(v) for v in buf.l), max(abs(v) for v in buf.r)) or 1.0
    g = 10 ** (peak_db / 20) * 32767 / peak
    frames = bytearray()
    for a, b in zip(buf.l, buf.r):
        frames += struct.pack("<hh", int(round(a * g)), int(round(b * g)))
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(frames)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<IHHIIHH", 16, 1, 2, RATE, RATE * 4, 4, 16))
        f.write(b"data" + struct.pack("<I", len(frames)) + frames)
    return len(frames) + 44


def drone(buf, f, start, dur, amp, pan, opens, a, s_lvl, rel, hold):
    """a 1/k-harmonic drone; opens(k) gives each harmonic's gain over time
    (0..1), which makes the sweep: harmonics fading in (boot) or out (shutdown)"""
    ks = [k for k in range(1, 18) if k * f <= 12000]
    i0 = int(start * RATE)
    w = TAU * f / RATE
    for n in range(int(dur * RATE)):
        t = n / RATE
        e = env_adsr(t, hold, a, 0.5, s_lvl, rel)
        if e <= 0.0:
            continue
        v = 0.0
        for k in ks:
            g = opens(k, t)
            if g > 0.0:
                v += g / k * math.sin(k * w * n + 0.1 * k)
        buf.add(i0 + n, amp * e * v, pan)


DRONE = (("C2", 0.0), ("G2", -0.4), ("C3", 0.4))
SWEEP_CHORD = ("C4", "G4", "E5", "D5")


def deep_sweep():
    """the drone's upper harmonics open one by one (k-th at
    0.15 + 0.09 k s, over 0.5 s), then a wide soft chord resolves over it"""
    b = Buf(3.3)
    for n, pan in DRONE:
        drone(b, note(n), 0.0, 3.2, 0.16, pan, lambda k, t: min(1.0, max(0.0, (t - 0.15 - k * 0.09) / 0.5)),
              0.4, 0.85, 1.0, 2.2)
    for n in SWEEP_CHORD:
        for det, pan in ((-0.004, -0.8), (0.004, 0.8)):
            osc_table(b, MELLOW, note(n) * (1 + det), 1.4, 0.8, 0.07, pan, 0.25, 0.5, 0.75, 1.0)
    echo(b, 0.19, 0.25, 0.18)
    fade_tail(b, 0.4)
    return b


def click():
    b = Buf(0.035)
    seed = 0x2545F491
    for k in range(b.n):
        t = k / RATE
        seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
        noise = (seed / 0x3FFFFFFF - 1.0) * 0.25
        e = math.exp(-t * 160)
        v = e * (math.sin(TAU * 2350 * t) * 0.8 + noise)
        b.add(k, v, 0.0)
    return b


def blip(rise):
    b = Buf(0.26)
    n1, n2 = ("G5", "D6") if rise else ("D6", "G5")
    fm_bell(b, note(n1), 0.0, 0.2, 0.5, -0.25 if rise else 0.25, ratio=2.0, index=1.2, decay=14)
    fm_bell(b, note(n2), 0.07, 0.19, 0.55, 0.25 if rise else -0.25, ratio=2.0, index=1.2, decay=12)
    fade_tail(b, 0.03)
    return b


def notify():
    """a soft synth chime: E-flat then B-flat (the boot chime's key), two
    slightly detuned mellow voices per note with a gentle attack (no strike),
    a faint octave shimmer, and a wide soft echo"""
    b = Buf(1.15)
    for i, (n, pan) in enumerate((("Eb5", -0.2), ("Bb5", 0.2))):
        t0 = i * 0.14
        for det, spread in ((-0.0035, -0.3), (0.0035, 0.3)):
            osc_table(b, MELLOW, note(n) * (1 + det), t0, 0.1, 0.3, pan + spread, 0.02, 0.22, 0.4, 0.55,
                      vib=0.0015)
        osc_table(b, SINE, note(n) * 2, t0 + 0.01, 0.04, 0.045, -pan, 0.015, 0.12, 0.25, 0.35)
    echo(b, 0.17, 0.24, 0.22)
    fade_tail(b, 0.15)
    return b


def error():
    b = Buf(0.45)
    for i, n in enumerate(("F3", "E3")):
        for det, pan in ((-0.004, -0.3), (0.004, 0.3)):
            osc_table(b, TRI, note(n) * (1 + det), i * 0.17, 0.11, 0.45, pan, 0.006, 0.05, 0.7, 0.09)
    fade_tail(b, 0.04)
    return b


def bell():
    b = Buf(0.34)
    fm_bell(b, note("A5"), 0.0, 0.34, 0.6, 0.0, ratio=1.4, index=2.2, decay=11)
    fade_tail(b, 0.04)
    return b


def shutdown():
    """the boot sweep in reverse: the chord fades first while the drone's
    harmonics close from the top down, ending on the low hum (2.4 s: the
    power task waits at most 3 s for it)"""
    b = Buf(2.4)
    for n in SWEEP_CHORD:
        for det, pan in ((-0.004, -0.8), (0.004, 0.8)):
            osc_table(b, MELLOW, note(n) * (1 + det), 0.0, 0.35, 0.07, pan, 0.04, 0.3, 0.75, 0.8)
    for n, pan in DRONE:
        top = len([k for k in range(1, 18) if k * note(n) <= 12000])
        drone(b, note(n), 0.0, 2.4, 0.16, pan, lambda k, t, top=top: 1.0 if k == 1 else min(1.0, max(0.0, 1 - (t - 0.2 - (top - k) * 0.06) / 0.4)),
              0.12, 0.85, 0.8, 1.55)
    echo(b, 0.19, 0.25, 0.18)
    fade_tail(b, 0.3)
    return b


# ===================================================================== the startup sound (startup-sound)
# The owner: "I want a fancy startup sound with that awesome boot screen we did earlier."  It plays with the boot
# screen's last act, the desktop's ARRIVAL (docs/boot-intro.md): dv-shell asks for it in the round the taskbar starts
# to slide up (user/shell/sh_arrive.c; dv-login as its panel rises).  Earlier moments cannot carry it: on every
# machine the sound card and dv-sound come up after the intro's wave (docs/sound-control.md, "The startup sound").
# So each candidate follows the arrival's own clock, t = 0 when the taskbar starts to move:
#   0 - 0.44 s   a swell while the bar rises, cresting into the first drop
#   0.44 s ...   six water drops 75 ms apart, as the icons land (sh_desktop.c: icon k lands at 140 + 75 k + 300 ms)
#   0.815 s      the desktop is there (six icons down, the bar in place): a warm chord blooms and rings out
# A desktop with fewer icons hears the later drops as echoes; with more, the last ones land in the chord.
ARR_LAND = tuple(0.44 + 0.075 * k for k in range(6))
ARR_SETTLED = ARR_LAND[-1]
STARTUP_LEN = 3.85              # dv-sound's event ring holds 4 s: the clip is mixed whole at once
STARTUP_LUFS = -15.5            # the same loudness for each (the deep sweep was -13.3), peaks at most -3 dBFS


class Noise:
    """white noise in -1..1 from an LCG: the same numbers every run"""

    def __init__(self, seed):
        self.s = seed & 0x7FFFFFFF

    def __call__(self):
        self.s = (self.s * 1103515245 + 12345) & 0x7FFFFFFF
        return self.s / 0x3FFFFFFF - 1.0


def put(buf, start, x, pan, amp=1.0):
    """mono samples x into buf from start (seconds), equal-power pan"""
    a = (pan + 1) * math.pi / 4
    gl, gr = amp * math.cos(a), amp * math.sin(a)
    i0 = int(round(start * RATE))
    l, r = buf.l, buf.r
    for k in range(max(0, -i0), min(len(x), buf.n - i0)):
        v = x[k]
        l[i0 + k] += v * gl
        r[i0 + k] += v * gr


def smooth_env(t, a, hold, r, s=1.0, d=0.0, swell=0.0):
    """a soft attack to 1 (a quarter sine; swell > 0: (t/a)^swell, a crescendo), an exponential settle to s over d,
    held until hold, then a quadratic release over r"""
    if t < 0:
        return 0.0
    if t < a:
        return (t / a) ** swell if swell else math.sin(t / a * math.pi / 2)
    v = s + (1 - s) * math.exp(-(t - a) / d) if d > 0 else 1.0
    if t < hold:
        return v
    if t < hold + r:
        return v * (1 - (t - hold) / r) ** 2
    return 0.0


def tone(tab, f, dur, env, glide=None, phase=0.0):
    """dur seconds of a wavetable at f Hz (times glide(t)), shaped by env(t): mono samples"""
    size = len(tab)
    n = int(dur * RATE)
    out = [0.0] * n
    ph = phase
    inc = f / RATE
    for k in range(n):
        t = k / RATE
        e = env(t)
        if e != 0.0:
            x = ph * size
            j = int(x)
            fr = x - j
            out[k] = e * (tab[j % size] * (1 - fr) + tab[(j + 1) % size] * fr)
        ph = (ph + (inc * glide(t) if glide else inc)) % 1.0
    return out


def lowpass(x, fc, poles=2):
    """one-pole low-passes in series at fc Hz"""
    a = 1 - math.exp(-TAU * fc / RATE)
    for _ in range(poles):
        y = 0.0
        out = [0.0] * len(x)
        for k, v in enumerate(x):
            y += a * (v - y)
            out[k] = y
        x = out
    return x


def svf(x, fc, q, mode):
    """a state-variable filter whose cutoff follows fc(t) Hz (looked at every 16 samples): 'lp', 'bp' or 'hp'"""
    lp = bp = 0.0
    damp = 1.0 / q
    f = 0.0
    out = [0.0] * len(x)
    want = {"lp": 0, "bp": 1, "hp": 2}[mode]
    for k, v in enumerate(x):
        if not k & 15:
            f = 2 * math.sin(math.pi * min(fc(k / RATE), RATE / 7) / RATE)
        hp = v - lp - damp * bp
        bp += f * hp
        lp += f * bp
        out[k] = lp if want == 0 else bp if want == 1 else hp
    return out


def pad(buf, f, start, dur, amp, pan, a, hold, r, cutoff, s=0.7, d=0.8, spread=0.35, det=0.0035, glide=None, swell=0.0):
    """a warm pad note: two detuned soft saws a little apart, low-passed"""
    for dt, sp, ph in ((-det, -spread, 0.0), (det, spread, 0.37)):
        x = tone(SAW, f * (1 + dt), dur, lambda t: smooth_env(t, a, hold, r, s, d, swell), glide, ph)
        put(buf, start, lowpass(x, cutoff), max(-1.0, min(1.0, pan + sp)), amp)


def drop(buf, f0, start, amp, pan, decay=30.0, rise=0.35, tau=0.012, h2=2.0, h2amp=0.12, tick=0.18, seed=1):
    """a water drop: a sine whose pitch rises (by rise, over about tau) to f0 as the bubble rings (the sound of a
    drop in water is its bubble), decaying fast, a faint overtone, and a tiny tick of noise where it lands"""
    nz = Noise(seed)
    n = int(min(0.6, 7.0 / decay) * RATE)
    x = [0.0] * n
    ph = 0.0
    for k in range(n):
        t = k / RATE
        e = math.exp(-decay * t) * min(1.0, t / 0.0012)
        ph += f0 * (1 + rise * (1 - math.exp(-t / tau))) / (1 + rise) / RATE
        v = math.sin(TAU * ph) + h2amp * math.sin(TAU * h2 * ph) * math.exp(-decay * 1.5 * t)
        if t < 0.003:
            v += tick * nz() * (1 - t / 0.003)
        x[k] = e * v
    put(buf, start, x, pan, amp)


def twinkle(buf, f, start, amp, pan, decay=30.0, dur=0.25):
    """a star: a short soft sine with a faint fifth"""
    n = int(dur * RATE)
    x = [0.0] * n
    for k in range(n):
        t = k / RATE
        e = math.exp(-decay * t) * min(1.0, t / 0.004)
        x[k] = e * (math.sin(TAU * f * t) + 0.18 * math.sin(TAU * f * 1.5 * t))
    put(buf, start, x, pan, amp)


def shimmer(buf, notes, start, dur, amp, rise, rate=5.5):
    """high sines that breathe (each its own slow tremolo), spread across the field"""
    n = int(dur * RATE)
    for i, f in enumerate(notes):
        x = [0.0] * n
        lfo, ph0 = rate * (1 + 0.13 * i), 1.7 * i
        for k in range(n):
            t = k / RATE
            e = smooth_env(t, rise, 0.0, dur) * (0.6 + 0.4 * math.sin(TAU * lfo * t + ph0))
            x[k] = e * math.sin(TAU * f * t + ph0)
        put(buf, start, x, -0.7 + 1.4 * i / max(1, len(notes) - 1), amp)


def reverb(buf, room=0.84, damp=0.3, wet=0.3, pre=0.018):
    """a small Schroeder/Moorer room (eight damped combs into four all-passes per side, the right side's delays a
    little longer), its sound added to the dry one"""
    sc = RATE / 44100
    combs = [int(c * sc) for c in (1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617)]
    alls = [int(c * sc) for c in (556, 441, 341, 225)]
    pd = int(pre * RATE)
    src = [0.0] * pd + [(a + b) * 0.015 for a, b in zip(buf.l, buf.r)]
    src = src[:buf.n]
    outs = []
    for spread in (0, int(23 * sc)):
        acc = [0.0] * buf.n
        for c in combs:
            ln = c + spread
            line = [0.0] * ln
            idx = 0
            store = 0.0
            for k in range(buf.n):
                o = line[idx]
                store = o * (1 - damp) + store * damp
                line[idx] = src[k] + store * room
                acc[k] += o
                idx += 1
                if idx == ln:
                    idx = 0
        for c in alls:
            ln = c + spread
            line = [0.0] * ln
            idx = 0
            for k in range(buf.n):
                bo = line[idx]
                v = acc[k]
                acc[k] = bo - v
                line[idx] = v + bo * 0.5
                idx += 1
                if idx == ln:
                    idx = 0
        outs.append(acc)
    g = wet * 3.0
    for k in range(buf.n):
        buf.l[k] += g * outs[0][k]
        buf.r[k] += g * outs[1][k]


def centre(buf):
    """the same energy left and right: a room on long pure tones leans to one side (its combs ring with some notes)"""
    el = sum(v * v for v in buf.l) or 1.0
    er = sum(v * v for v in buf.r) or 1.0
    gl, gr = (er / el) ** 0.25, (el / er) ** 0.25
    buf.l = [v * gl for v in buf.l]
    buf.r = [v * gr for v in buf.r]


def _biquad(x, b0, b1, b2, a1, a2):
    y = [0.0] * len(x)
    x1 = x2 = y1 = y2 = 0.0
    for i, v in enumerate(x):
        o = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
        x2, x1, y2, y1 = x1, v, y1, o
        y[i] = o
    return y


def loudness(buf):
    """integrated loudness in LUFS (ITU-R BS.1770: K-weighting at 48 kHz, 400 ms blocks, the two gates)"""
    acc = [0.0] * (buf.n + 1)
    for ch in (buf.l, buf.r):
        y = _biquad(_biquad(ch, 1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241,
                            0.73248077421585), 1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621)
        s = 0.0
        for i, v in enumerate(y):
            s += v * v
            acc[i + 1] += s
    w, h = int(0.4 * RATE), int(0.1 * RATE)
    blocks = [(acc[i + w] - acc[i]) / w for i in range(0, buf.n - w + 1, h)]

    def lk(m):
        return -0.691 + 10 * math.log10(m) if m > 0 else -200.0
    g = [m for m in blocks if lk(m) > -70]
    if not g:
        return -200.0
    rel = lk(sum(g) / len(g)) - 10
    g = [m for m in g if lk(m) > rel]
    return lk(sum(g) / len(g))


def startup_a():
    """A, "tide of light": the sea breathes in as the bar rises (band-passed noise whose band climbs, a low D-A fifth
    swelling under it, a faint rising streak of light), six clear water drops as the icons land, then a warm D major 7
    pad with the lydian sharp eleventh on top blooms, shimmers and twinkles out"""
    b = Buf(STARTUP_LEN)
    sw = ARR_LAND[0]
    n = int(1.2 * RATE)
    for seed, pan in ((0x5EA1, -0.75), (0x5EA2, 0.75)):        # two noises: a wide breath
        nz = Noise(seed)
        x = svf([nz() for _ in range(n)], lambda t: 320 * (2800 / 320) ** min(1.0, t / sw), 2.2, "bp")
        for k in range(n):
            t = k / RATE
            x[k] *= (t / sw) ** 2.4 if t < sw else math.exp(-(t - sw) * 9.0)
        put(b, 0.0, x, pan, 0.3)
    for nn, pan in (("D2", -0.2), ("A2", 0.2)):                   # the bed: swells with the breath, stays under the chord
        pad(b, note(nn), 0.0, STARTUP_LEN, 0.05, pan, sw, 2.0, 1.5, 900, s=0.45, d=0.3, swell=2.0)
    lo, hi = note("A3"), note("A5")                               # the streak: a soft sine climbing two octaves
    put(b, 0.0, tone(SINE, lo, 0.6, lambda t: (t / sw) ** 2 if t < sw else math.exp(-(t - sw) * 30),
                     lambda t: (hi / lo) ** min(1.0, t / sw)), 0.0, 0.05)
    for i, (nn, pan) in enumerate((("E6", -0.45), ("B5", 0.35), ("C#6", -0.15), ("G#5", 0.5), ("A5", -0.35), ("E5", 0.15))):
        drop(b, note(nn), ARR_LAND[i], 0.34 * (1 - 0.07 * i), pan, decay=26, rise=0.32, seed=11 + i)
    for i, (nn, amp, pan) in enumerate((("D2", 0.1, 0.0), ("A2", 0.095, -0.3), ("F#3", 0.09, 0.3), ("C#4", 0.075, -0.45),
                                        ("E4", 0.075, 0.45), ("A4", 0.06, -0.1), ("G#5", 0.032, 0.2))):
        t0 = ARR_SETTLED + 0.02 * i                               # a slow strum upwards
        pad(b, note(nn), t0, STARTUP_LEN - t0, amp, pan, 0.22, 1.5, 1.4, 2400, s=0.72, d=0.9)
    put(b, ARR_SETTLED, tone(SINE, note("D2"), 2.9, lambda t: smooth_env(t, 0.12, 1.3, 1.4, 0.6, 0.6)), 0.0, 0.05)
    shimmer(b, [note(x) for x in ("A5", "C#6", "E6", "A6")], ARR_SETTLED + 0.25, 2.8, 0.014, 0.6)
    nz = Noise(0x7171)
    stars = ("A6", "B6", "C#7", "E7", "F#7", "G#6", "E6")
    t = ARR_SETTLED + 0.3
    k = 0
    while t < 3.3:                                                # the stars come out, fewer and fainter
        twinkle(b, note(stars[k % len(stars)]), t, 0.06 * (1 - (t - 1.1) / 2.6), 0.8 * nz(), decay=28)
        t += 0.13 + 0.12 * (nz() + 1)
        k += 3
    reverb(b, room=0.86, damp=0.35, wet=0.3)
    centre(b)
    fade_tail(b, 0.55)
    return b


def startup_b():
    """B, "starfall": a stream of tiny glass stars rushes upwards as the bar rises (an accelerating run of FM glints
    over the A major pentatonic, a hiss of light behind it), six glassy drops fall back down the same scale as the
    icons land, then a strummed A 6/9 chord of soft electric bells over a string pad rings out under a slow fall of
    stars (they and the drops with a ping-pong echo)"""
    b = Buf(STARTUP_LEN)
    sw = ARR_LAND[0]
    run = ("E5", "F#5", "A5", "B5", "C#6", "E6", "F#6", "A6", "B6", "C#7", "E7", "F#7")
    for i, nn in enumerate(run):
        t0 = sw * (i / len(run)) ** 0.62
        fm_bell(b, note(nn), t0, 0.35, 0.05 + 0.13 * (i / len(run)) ** 1.5, 0.65 * (1 if i % 2 else -1) * (1 - i / 14),
                ratio=3.0, index=1.4, decay=16)
    n = int(0.9 * RATE)
    for seed, pan in ((0xB0B1, -0.6), (0xB0B2, 0.6)):
        nz = Noise(seed)
        x = svf([nz() for _ in range(n)], lambda t: 1800 * 2.2 ** min(1.0, t / sw), 1.2, "bp")
        for k in range(n):
            t = k / RATE
            x[k] *= ((t / sw) ** 3 if t < sw else math.exp(-(t - sw) * 12)) * 0.6
        put(b, 0.0, x, pan, 0.1)
    for i, (nn, pan) in enumerate((("F#6", 0.4), ("E6", -0.35), ("C#6", 0.25), ("B5", -0.5), ("A5", 0.3), ("F#5", -0.1))):
        t0 = ARR_LAND[i]
        drop(b, note(nn), t0, 0.22 * (1 - 0.06 * i), pan, decay=34, rise=0.22, tau=0.008, h2=2.76, h2amp=0.3, tick=0.1,
             seed=31 + i)
        fm_bell(b, note(nn) * 2, t0 + 0.002, 0.3, 0.035, -pan, ratio=1.41, index=0.9, decay=22)   # the glass ring
    fall = ("A6", "F#6", "E6", "C#6", "B5", "A5", "F#5")
    for i, nn in enumerate(fall):
        twinkle(b, note(nn) * 2, 1.25 + 0.3 * i, 0.03 * (1 - i / 9), 0.7 * (1 if i % 2 else -1), decay=22)
    echo(b, 0.205, 0.28, 0.2)                                     # the stars and drops echo; the chord rings dry
    chord = (("A2", 0.0), ("E3", -0.3), ("B3", 0.3), ("C#4", -0.4), ("F#4", 0.4), ("A4", -0.2), ("E5", 0.2), ("B5", 0.0))
    for i, (nn, pan) in enumerate(chord):
        t0 = ARR_SETTLED + 0.022 * i
        fm_bell(b, note(nn), t0, STARTUP_LEN - t0, 0.15 * (1 - 0.06 * i), pan, ratio=1.0, index=1.1, decay=1.05)
        fm_bell(b, note(nn) * 1.0015, t0 + 0.004, STARTUP_LEN - t0, 0.06, -pan, ratio=4.0, index=0.5, decay=2.4)
    for nn, pan in (("A2", -0.3), ("E3", 0.3), ("C#4", -0.4), ("F#4", 0.4)):
        pad(b, note(nn), ARR_SETTLED, STARTUP_LEN - ARR_SETTLED, 0.04, pan, 0.4, 1.4, 1.5, 2000, s=0.8, d=0.6)
    reverb(b, room=0.82, damp=0.25, wet=0.14, pre=0.03)
    centre(b)
    fade_tail(b, 0.5)
    return b


def startup_c():
    """C, "deep current": a wave rises out of the deep as the bar rises (a low B-flat saw drone through a resonant
    filter that opens and closes like a crest, with a surge of dark noise), six round low drops plop in as the icons
    land, then a warm suspended chord whose fourth sinks to the third half a second later (B-flat sus4 to B-flat
    major 9), lit by three soft bells as it resolves"""
    b = Buf(STARTUP_LEN)
    sw = ARR_LAND[0]
    crest = lambda t: 110 * (2600 / 110) ** (t / sw) if t < sw else 600 + 2000 * math.exp(-(t - sw) * 9.0)
    for nn, pan, det in (("Bb1", 0.0, 0.0), ("F2", -0.4, 0.003), ("Bb2", 0.4, -0.003), ("Bb2", -0.1, 0.006)):
        x = tone(SAW, note(nn) * (1 + det), STARTUP_LEN, lambda t: smooth_env(t, sw, 2.6, 1.3, 0.4, 0.4, 1.6))
        put(b, 0.0, svf(x, crest, 3.2, "lp"), pan, 0.06 if nn == "Bb1" else 0.1)
    put(b, 0.0, tone(SINE, note("Bb1"), STARTUP_LEN, lambda t: smooth_env(t, sw, 2.4, 1.4, 0.55, 0.5, 2.0)), 0.0, 0.06)
    m = int(1.2 * RATE)
    for seed, pan in ((0xC0C1, -0.5), (0xC0C2, 0.5)):
        nz = Noise(seed)
        x = svf([nz() for _ in range(m)], lambda t: 180 * 8 ** min(1.0, t / sw), 1.8, "lp")
        for k in range(m):
            t = k / RATE
            x[k] *= (t / sw) ** 2.5 if t < sw else math.exp(-(t - sw) * 8)
        put(b, 0.0, x, pan, 0.25)
    for i, (nn, pan) in enumerate((("F5", -0.3), ("C5", 0.4), ("Eb5", -0.45), ("Bb4", 0.25), ("G5", -0.1), ("F4", 0.35))):
        drop(b, note(nn), ARR_LAND[i], 0.38 * (1 - 0.05 * i), pan, decay=15, rise=0.55, tau=0.022, h2amp=0.2, tick=0.12,
             seed=51 + i)
    res = ARR_SETTLED + 0.5                                       # the fourth sinks to the third
    eb_d = note("Eb3") / note("D3")
    sink = lambda t0: (lambda t: eb_d if t < res - t0 else 1 + (eb_d - 1) * max(0.0, 1 - (t - (res - t0)) / 0.09) ** 2)
    for i, (nn, amp, pan, g) in enumerate((("F2", 0.085, -0.25, 0), ("Bb2", 0.085, 0.25, 0), ("D3", 0.08, -0.4, 1),
                                           ("F3", 0.075, 0.4, 0), ("C4", 0.06, -0.2, 0), ("D4", 0.055, 0.3, 1),
                                           ("F4", 0.042, -0.35, 0))):
        t0 = ARR_SETTLED + 0.015 * i
        pad(b, note(nn), t0, STARTUP_LEN - t0, amp, pan, 0.2, 1.6, 1.3, 2200, s=0.75, d=0.9, glide=sink(t0) if g else None)
    for nn, pan in (("A4", -0.4), ("C5", 0.4), ("F5", 0.0)):
        fm_bell(b, note(nn), res + 0.02, STARTUP_LEN - res - 0.02, 0.09, pan, ratio=2.0, index=0.7, decay=1.4)
    nz = Noise(0xC7C7)
    for i, nn in enumerate(("F6", "C6", "D6", "A5", "F6")):
        twinkle(b, note(nn), res + 0.35 + 0.42 * i + 0.1 * nz(), 0.035 * (1 - i / 7), 0.6 * nz(), decay=18)
    reverb(b, room=0.86, damp=0.55, wet=0.3)
    centre(b)
    fade_tail(b, 0.55)
    return b


STARTUP = {"A": startup_a, "B": startup_b, "C": startup_c}
STARTUP_PICK = "C"              # which candidate is boot.wav: the owner picked C, "Deep current"


SOUNDS = (("boot", lambda: STARTUP[STARTUP_PICK](), "lufs"), ("click", click, -9.0), ("open", lambda: blip(True), -6.0),
          ("close", lambda: blip(False), -6.0), ("notify", notify, -7.0), ("error", error, -4.0),
          ("bell", bell, -4.0), ("shutdown", shutdown, -3.0))


def write_level(buf, path, peak):
    """write at a peak in dBFS, or "lufs": at STARTUP_LUFS, its peaks at most -3 dBFS"""
    if peak != "lufs":
        return write(buf, path, peak)
    top = max(max(abs(v) for v in buf.l), max(abs(v) for v in buf.r)) or 1.0
    by_peak = 20 * math.log10(10 ** (-3.0 / 20) / top)
    by_lufs = STARTUP_LUFS - loudness(buf)
    return write(buf, path, 20 * math.log10(top) + min(by_peak, by_lufs))


def main():
    args = sys.argv[1:]
    if args[:1] == ["--candidates"]:
        out = args[1] if len(args) > 1 else "."
        os.makedirs(out, exist_ok=True)
        for k, fn in sorted(STARTUP.items()):
            size = write_level(fn(), os.path.join(out, "startup-%s.wav" % k), "lufs")
            print("startup-%s.wav %7d bytes" % (k, size))
        return
    out = args[0] if args else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "data", "usr", "share", "sounds", "devios")
    os.makedirs(out, exist_ok=True)
    total = 0
    for name, fn, peak in SOUNDS:
        size = write_level(fn(), os.path.join(out, name + ".wav"), peak)
        total += size
        print("%-13s %7d bytes" % (name + ".wav", size))
    print("total         %7d bytes" % total)


if __name__ == "__main__":
    main()
