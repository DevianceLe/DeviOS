#!/usr/bin/env python3
"""mksounds.py -- synthesize DeviOS's sounds.

Every sound is made here from scratch: band-limited oscillators (additive
wavetables), two-operator FM bells, envelopes, a stereo echo.  No samples
from anywhere.  The set is a retro synth palette in the desktop's purple
mood: warm detuned pads, glassy FM bells, soft blips.

Output: 48 kHz, 16-bit, stereo RIFF/WAVE files in
data/usr/share/sounds/devios/ (the OS loads them at boot, sound.c):

  boot.wav      ~3.3 s  "deep sweep": a low C drone whose harmonics open up one
                        by one, resolving to a wide C chord (the boot chime)
  click.wav     soft tick                 open.wav    rising two-note blip
  close.wav     falling two-note blip     notify.wav  soft synth two-note chime
  error.wav     low falling minor second  bell.wav    the terminal's BEL
  shutdown.wav  the boot chime's mirror: the chord fades while the drone's
                harmonics close from the top down into the low hum

Deterministic: the same script always writes the same bytes.
Usage: python3 tools/mksounds.py [outdir]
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


def boot():
    """the deep sweep: the drone's upper harmonics open one by one (k-th at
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


SOUNDS = (("boot", boot, -3.0), ("click", click, -9.0), ("open", lambda: blip(True), -6.0),
          ("close", lambda: blip(False), -6.0), ("notify", notify, -7.0), ("error", error, -4.0),
          ("bell", bell, -4.0), ("shutdown", shutdown, -3.0))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "data", "usr", "share", "sounds", "devios")
    os.makedirs(out, exist_ok=True)
    total = 0
    for name, fn, peak in SOUNDS:
        size = write(fn(), os.path.join(out, name + ".wav"), peak)
        total += size
        print("%-13s %7d bytes" % (name + ".wav", size))
    print("total         %7d bytes" % total)


if __name__ == "__main__":
    main()
