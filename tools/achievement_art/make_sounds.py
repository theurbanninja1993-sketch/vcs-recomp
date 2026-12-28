#!/usr/bin/env python3
"""Draws original achievement sounds from nothing but maths: no samples, no recordings.
make_sounds.py [folder]   -> <folder>/{lcs,vcs}/claude-*.wav, 48 kHz stereo 16 bit
In use: lcs/claude-block and vcs/claude-drums, as games/<game>/achievements/unlock.wav; classic/ as classic.wav."""
import sys, wave, pathlib
import numpy as np
SR = 48000
rng = np.random.default_rng(1984)
NOTE = {n: i for i, n in enumerate("C C# D D# E F F# G G# A A# B".split())}
def hz(name): return 440.0 * 2 ** ((NOTE[name[:-1]] + 12 * (int(name[-1]) + 1) - 69) / 12)
def t(sec): return np.arange(int(sec * SR)) / SR
def env(x, a=.004, d=.5, p=1.0): return np.minimum(x / a, 1) * np.exp(-np.maximum(x - a, 0) / d) ** p
def low(x, f, order=2):  # smooth low pass in the frequency domain
    n = 2 * len(x); F = np.fft.rfftfreq(n, 1 / SR); return np.fft.irfft(np.fft.rfft(x, n) / (1 + (F / f) ** (2 * order)) ** .5, n)[:len(x)]
def high(x, f, order=2): 
    n = 2 * len(x); F = np.fft.rfftfreq(n, 1 / SR) + 1e-9; return np.fft.irfft(np.fft.rfft(x, n) / (1 + (f / F) ** (2 * order)) ** .5, n)[:len(x)]
class Mix:
    def __init__(s, sec): s.b = np.zeros((2, int(sec * SR)))
    def add(s, x, at=0., gain=1., pan=0.):
        i = int(at * SR); x = np.atleast_2d(x); n = min(x.shape[1], s.b.shape[1] - i)
        if n <= 0: return
        l, r = np.cos((pan + 1) * np.pi / 4), np.sin((pan + 1) * np.pi / 4)
        s.b[0, i:i + n] += x[0, :n] * gain * l * 1.414; s.b[1, i:i + n] += x[-1, :n] * gain * r * 1.414
    def reverb(s, sec=1.2, wet=.25, tone=5000, gate=None, pre=.012):
        x = t(sec if gate is None else gate + .03); out = []
        for c in s.b:
            ir = rng.standard_normal(len(x)) * (np.exp(-6.9 * x / sec) if gate is None else np.clip((gate + .03 - x) / .03, 0, 1) * np.exp(-1.2 * x / gate))
            ir = high(low(ir, tone), 180); ir /= np.sqrt((ir ** 2).sum()); ir = np.concatenate([np.zeros(int(pre * SR)), ir])
            n = len(c) + len(ir); out.append(np.fft.irfft(np.fft.rfft(c, n) * np.fft.rfft(ir, n), n)[:len(c)])
        s.b = s.b + wet * np.array(out)
    def delay(s, sec, fb=.35, wet=.3, n=4):
        d = s.b.copy()
        for k in range(1, n + 1):
            i = int(sec * k * SR)
            if i < d.shape[1]: s.b[:, i:] += (d if k % 2 else d[::-1])[:, :-i] * wet * fb ** (k - 1)
    def chorus(s, depth=.0025, rate=.7):
        x = np.arange(s.b.shape[1]); out = []
        for c, ph in zip(s.b, (0, np.pi / 2)): out.append(np.interp(x - SR * (.009 + depth * np.sin(2 * np.pi * rate * x / SR + ph)), x, c, left=0))
        s.b = .72 * s.b + .55 * np.array(out)
    def shape(s, bass, treble):  # quieter below 150 Hz, louder above 500 Hz: small speakers play no deep bass
        n = s.b.shape[1]; F = np.fft.rfftfreq(2 * n, 1 / SR) + 1e-9
        g = (bass + (1 - bass) / (1 + (150 / F) ** 4)) * (1 + (treble - 1) / (1 + (500 / F) ** 3)) / (1 + (35 / F) ** 6)
        s.b = np.array([np.fft.irfft(np.fft.rfft(c, 2 * n) * g, 2 * n)[:n] for c in s.b])
    def save(s, path):
        s.shape(*((.45, 4.5) if '/lcs/' in str(path) else (.5, 1.5)))
        b = s.b.copy(); n = b.shape[1]; f = int(.12 * SR); b[:, -f:] *= np.linspace(1, 0, f) ** 2
        b = np.tanh(b / np.abs(b).max() * 1.35); loud = max(np.sqrt(np.convolve((b ** 2).mean(0), np.ones(9600) / 9600, 'valid').max()), 1e-9)
        b *= min(.16 / loud, .89 / np.abs(b).max())  # all about equally loud
        pathlib.Path(path).parent.mkdir(parents=True, exist_ok=True)
        with wave.open(str(path), 'wb') as w: w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR); w.writeframes((b.T * 32767).astype('<i2').tobytes())
def bell(f, sec=2., d=.7, ratio=(1, 2.0, 2.76, 5.4, 8.93), amp=(1, .5, .45, .2, .09)):
    x = t(sec); return sum(a * np.sin(2 * np.pi * f * r * x + i) * env(x, .002, d / (1 + .7 * i)) for i, (r, a) in enumerate(zip(ratio, amp)))
def fm(f, sec=1.5, ratio=3.5, index=3., d=.5, di=.18):
    x = t(sec); return np.sin(2 * np.pi * f * x + index * np.exp(-x / di) * np.sin(2 * np.pi * f * ratio * x)) * env(x, .003, d)
def piano(f, sec=2., d=.8):
    x = t(sec); o = 0
    for k in range(1, 13):
        fk = f * k * (1 + .0004 * k * k) ** .5
        if fk < 9000: o = o + np.sin(2 * np.pi * fk * x + k) * env(x, .002, d / k ** .75) / k ** 1.25
    return o + low(rng.standard_normal(len(x)), 1800) * env(x, .001, .012) * .5
def saw(f, sec, det=(-.08, 0, .07), a=.01, d=.4, cut=(5200, 900), dcut=.18, hold=0.):
    x = t(sec); o = 0
    for c in det:
        ff = f * 2 ** (c / 12)
        for k in range(1, int(min(60, 15000 / ff)) + 1):  # the filter falls with time: each part by itself
            fc = cut[1] + (cut[0] - cut[1]) * np.exp(-np.maximum(x - hold, 0) / dcut)
            o = o + np.sin(2 * np.pi * ff * k * x + k * c * 40) / k / (1 + (ff * k / fc) ** 4) ** .5
    return o * np.minimum(x / a, 1) * np.exp(-np.maximum(x - hold, 0) / d)
def square(f, sec, d=.12):
    x = t(sec); return sum(np.sin(2 * np.pi * f * k * x) / k for k in range(1, 24, 2) if f * k < 14000) * env(x, .002, d)
def kick(f0=130, f1=46, sec=.6, d=.16):
    x = t(sec); return np.sin(2 * np.pi * np.cumsum(f1 + (f0 - f1) * np.exp(-x / .035)) / SR) * env(x, .001, d) + low(rng.standard_normal(len(x)), 3500) * env(x, .0005, .005) * .4
def snare(sec=.4, d=.09):
    x = t(sec); return high(rng.standard_normal(len(x)), 1400) * env(x, .001, d) * .5 + np.sin(2 * np.pi * 190 * x) * env(x, .001, .05)
def tom(f, sec=.5):
    x = t(sec); return np.sin(2 * np.pi * np.cumsum(f * (1 + .7 * np.exp(-x / .04))) / SR) * env(x, .001, .15) + rng.standard_normal(len(x)) * env(x, .0005, .02) * .18

def lcs_vault():      # a heavy door, and a dark piano chord
    m = Mix(2.4); m.add(kick(110, 38, .9, .3), 0, 1.1)
    m.add(bell(hz('D3') * 1.01, 1.2, .16, (1, 1.51, 2.33, 3.9, 6.7), (.6, .6, .5, .5, .3)), 0, .28)
    for i, n in enumerate(('D2', 'A2', 'D3', 'F3', 'A3', 'E4')): m.add(piano(hz(n), 2.2, .9), .10 + .008 * i, .30, -.4 + .16 * i)
    m.add(piano(hz('A4'), 1.9, .7), .42, .30, .3); m.add(piano(hz('D5'), 1.8, .8), .58, .34, .1); m.reverb(1.6, .32, 3200); return m
def lcs_bells():      # two church bells over a low drone
    m = Mix(2.6); part = ((.5, 1, 1.19, 1.5, 2, 2.6, 4.1), (.6, 1, .5, .35, .55, .2, .12))
    m.add(bell(hz('A3'), 2.4, 1.0, *part), 0, .5, -.25); m.add(bell(hz('D4'), 2.2, 1.1, *part), .30, .55, .25)
    x = t(2.2); m.add(low(np.sin(2 * np.pi * hz('D2') * x) + .5 * np.sin(2 * np.pi * hz('A2') * x), 400) * env(x, .15, .8), .1, .45); m.reverb(2.2, .38, 3600); return m
def lcs_block():      # late nineties: kick, snare, an electric piano chord, a little dust
    m = Mix(2.2); beat = .20
    m.add(kick(), 0, 1.); m.add(kick(), beat, .7); m.add(snare(), 2 * beat, .75); m.add(kick(), 3 * beat, 1.)
    for i, n in enumerate(('D3', 'F3', 'A3', 'C4', 'E4')):
        m.add(fm(hz(n), .3, 1, 1.6, .16), 0, .28, -.3 + .15 * i); m.add(fm(hz(n), 1.5, 1, 1.9, .55, .3), 3 * beat, .32, -.3 + .15 * i)
    m.add(fm(hz('A5'), 1.3, 14, .6, .3, .05), 3 * beat + .10, .16, .3); x = t(2.0)
    dust = (rng.random(len(x)) > .9996) * rng.standard_normal(len(x)); m.add(low(dust, 4000) * .5 + low(rng.standard_normal(len(x)), 2500) * .002, 0, 1.); m.b = np.array([low(c, 7500) for c in m.b]); m.reverb(.7, .16, 3500); return m
def lcs_family():     # low brass, three steps up, and a drum
    m = Mix(2.3)
    for at, sec, ns, g in ((0, .22, ('D3', 'A3'), .5), (.17, .22, ('D3', 'A3', 'D4'), .5), (.36, 1.7, ('D2', 'D3', 'A3', 'F4', 'A4'), .5)):
        for i, n in enumerate(ns): m.add(saw(hz(n), sec, (-.05, .05), .025, .09 if sec < 1 else .42, (2400, 420), .25, .06 if sec < 1 else .32), at, g * .5, -.3 + .15 * i)
    for at, g in ((0, .5), (.17, .5), (.36, 1.1)): m.add(tom(hz('D2'), .9) + kick(90, 50, .9, .2) * .6, at, g)
    m.reverb(1.5, .34, 3800); return m
def vcs_neon():       # a glass electric piano running up, echoing
    m = Mix(2.4)
    for i, n in enumerate(('A4', 'C#5', 'E5', 'G#5', 'B5', 'E6')): m.add(fm(hz(n), 1.6, 3.5 if i % 2 else 2, 2.6, .22 + .10 * i, .12), .065 * i, .34, -.5 + .2 * i)
    for n in ('A3', 'E4', 'G#4', 'C#5'): m.add(saw(hz(n), 1.9, a=.09, d=.5, cut=(2600, 700), dcut=.5, hold=.25), .36, .085)
    m.chorus(); m.delay(.195, .42, .26); m.reverb(1.5, .26, 8000); return m
def vcs_sunset():     # two big synthesizer chords
    m = Mix(2.3)
    for at, sec, ns in ((0, .32, ('G2', 'G3', 'B3', 'D4', 'G4')), (.21, 1.9, ('C2', 'C3', 'G3', 'C4', 'E4', 'G4', 'D5'))):
        for i, n in enumerate(ns): m.add(saw(hz(n), sec, a=.006, d=.07 if sec < 1 else .38, cut=(7500, 1100), dcut=.16 if sec < 1 else .4, hold=.09 if sec < 1 else .28), at, .17, -.45 + .15 * i)
    m.add(kick(), 0, .5); m.add(kick(), .21, .8); m.add(snare(.5, .12), .21, .45)
    for i, n in enumerate(('G5', 'C6', 'E6')): m.add(fm(hz(n), 1.2, 3.5, 2., .35, .08), .42 + .10 * i, .20, .3 - .3 * i)
    m.chorus(); m.reverb(.9, .30, 7000, gate=.24); return m
def vcs_arcade():     # a quick run on an arcade machine
    m = Mix(1.9)
    for i, n in enumerate(('E4', 'G#4', 'B4', 'E5', 'G#5', 'B5', 'E6')): m.add(square(hz(n), .3, .055), .052 * i, .28, .25 * (-1) ** i)
    m.add(square(hz('E6'), 1.2, .26) + .5 * square(hz('B5'), 1.2, .26), .052 * 7, .30); m.add(saw(hz('E2'), 1.2, d=.22, cut=(3000, 500)), .052 * 7, .28); m.add(kick(), .052 * 7, .7)
    m.delay(.156, .45, .28); m.reverb(.8, .16, 9000); return m
def vcs_drums():      # toms with a cut off echo, then a chord
    m = Mix(2.3)
    for i, f in enumerate((210, 165, 125, 92)): m.add(tom(f), .085 * i, .85, -.6 + .4 * i)
    m.add(snare(.5, .12), .34, .7); m.add(kick(), .34, .9); m.reverb(.5, .55, 6500, gate=.20)
    c = Mix(2.3)
    for i, n in enumerate(('F2', 'F3', 'C4', 'E4', 'G4', 'A4')): c.add(saw(hz(n), 1.8, a=.01, d=.42, cut=(6000, 900), dcut=.45, hold=.25), .34, .16, -.4 + .16 * i)
    for i, n in enumerate(('C6', 'E6')): c.add(fm(hz(n), 1.2, 3.5, 2.2, .4, .1), .50 + .12 * i, .22, .4 - .8 * i)
    c.chorus(); c.reverb(1.3, .22, 7000); m.b += c.b; return m
# The classic kind, for either game: short, clean, friendly. Melodies of our own.
def glass(f, sec=1.4, d=.45): return bell(f, sec, d, (1, 2.003, 3.01, 4.17, 6.8), (1, .35, .22, .12, .06))
def all_glass():      # a soft knock, then two glass notes close together
    m = Mix(1.6); m.add(kick(190, 95, .3, .05), 0, .5)
    m.add(glass(hz('F5')), .03, .5, -.2); m.add(glass(hz('A#5'), 1.4, .55), .15, .6, .2); m.add(glass(hz('F6'), 1.2, .3), .15, .13, .4); m.reverb(1.1, .22, 9000); return m
def all_rise():       # four quick mallet notes, and a shimmer
    m = Mix(1.7)
    for i, n in enumerate(('D5', 'A5', 'G5', 'E6')): m.add(bell(hz(n), 1.2, .13 + .11 * i, (1, 3.98, 9.2), (1, .28, .06)), .085 * i, .5, -.3 + .2 * i)
    for i, n in enumerate(('E7', 'B6', 'D7')): m.add(bell(hz(n), .9, .25, (1, 2.01), (1, .2)), .34 + .05 * i, .06, (-1) ** i * .6)
    m.reverb(1.2, .24, 10000); return m
def all_pop():        # a round pop, then a clear chord
    m = Mix(1.5); x = t(.16); m.add(np.sin(2 * np.pi * np.cumsum(260 + 520 * (x / .16) ** 1.6) / SR) * env(x, .006, .06), 0, .6)
    for i, (n, g) in enumerate((('G5', .42), ('B5', .34), ('F#6', .26))): m.add(fm(hz(n), 1.3, 2, .8, .42, .1), .13 + .012 * i, g, -.3 + .3 * i)
    m.reverb(.9, .2, 8000); return m
def all_warm():       # a warm swell with one bell on top
    m = Mix(1.9)
    for i, n in enumerate(('A#3', 'F4', 'C5', 'D5')): x = t(1.7); m.add(low(saw(hz(n), 1.7, a=.07, d=.4, cut=(2000, 700), dcut=.4, hold=.12), 2600), 0, .13, -.45 + .3 * i)
    m.add(glass(hz('D6'), 1.5, .6), .16, .42, .1); m.add(glass(hz('A6'), 1.2, .35), .27, .16, -.3); m.chorus(); m.reverb(1.3, .24, 8000); return m
if __name__ == '__main__':
    out = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).parent)
    for name, f in sorted(globals().copy().items(), key=lambda x: (x[0][:4] == 'all_', x[0])):  # one stream of noise: the order matters
        if name[:4] in ('lcs_', 'vcs_', 'all_'): f().save(out / name[:3].replace('all', 'classic') / f'claude-{name[4:]}.wav')
