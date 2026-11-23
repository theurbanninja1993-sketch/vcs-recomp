#!/usr/bin/env python3
"""Measure presented-frame motion from a PS2X_HOST_RING capture.

    python3 tools/host_ring_analyze.py <ring.bin> [--from N] [--to N] [--csv out.csv]

For every pair of consecutive presented frames: the host time between them and
the horizontal/vertical shift of the picture (phase correlation, sub-pixel).
During a steady camera turn, smooth output has an even step every frame;
judder is uneven steps; a zero step is a repeated picture; a negative step
against the turn is the picture going backwards. Tearing inside a frame shows
as a low correlation peak (two different shifts in one band).
"""
import struct
import sys

import numpy as np


def load(path):
    data = open(path, 'rb').read()
    magic, w, h, n = struct.unpack_from('<IIII', data, 0)
    assert magic == 0x474E5248, 'not a host ring file'
    off = 16
    times, flags, frames = [], [], []
    img = np.empty((n, h, w), np.uint8)
    for i in range(n):
        t, fl, fr = struct.unpack_from('<dII', data, off)
        off += 16
        img[i] = np.frombuffer(data, np.uint8, w * h, off).reshape(h, w)
        off += w * h
        times.append(t)
        flags.append(fl)
        frames.append(fr)
    # glReadPixels rows run bottom-up; flip so +dy means down on screen.
    return np.array(times), np.array(flags), np.array(frames), img[:, ::-1, :]


def shift(a, b, window):
    """Shift of b relative to a (pixels), and the correlation peak height."""
    fa = np.fft.fft2((a - a.mean()) * window)
    fb = np.fft.fft2((b - b.mean()) * window)
    r = fa * np.conj(fb)
    r /= np.abs(r) + 1e-9
    c = np.fft.ifft2(r).real
    h, w = c.shape
    py, px = np.unravel_index(np.argmax(c), c.shape)

    def sub(cm, c0, cp):
        d = cm - 2 * c0 + cp
        return 0.0 if d == 0 else 0.5 * (cm - cp) / d

    dx = px + sub(c[py, (px - 1) % w], c[py, px], c[py, (px + 1) % w])
    dy = py + sub(c[(py - 1) % h, px], c[py, px], c[(py + 1) % h, px])
    if dx > w / 2:
        dx -= w
    if dy > h / 2:
        dy -= h
    return -dx, -dy, float(c[py, px])


def main():
    args = sys.argv[1:]
    path = args[0]
    lo = int(args[args.index('--from') + 1]) if '--from' in args else 0
    hi = int(args[args.index('--to') + 1]) if '--to' in args else None
    csv = args[args.index('--csv') + 1] if '--csv' in args else None
    # --x0/--x1: the columns to measure (default: the left 40%, away from the
    # player, whom the camera keeps in the centre).
    x0 = int(args[args.index('--x0') + 1]) if '--x0' in args else None
    x1 = int(args[args.index('--x1') + 1]) if '--x1' in args else None
    times, flags, frames, img = load(path)
    if x0 is None and x1 is None:
        x0, x1 = 0, int(img.shape[2] * 0.4)
    img = img[lo:hi, :, x0:x1].astype(np.float32)
    times, flags, frames = times[lo:hi], flags[lo:hi], frames[lo:hi]
    n, h, w = img.shape
    window = np.outer(np.hanning(h), np.hanning(w)).astype(np.float32)
    rows = []
    for i in range(1, n):
        dx, dy, peak = shift(img[i - 1], img[i], window)
        rows.append(((times[i] - times[i - 1]) * 1000.0, dx, dy, peak, int(flags[i])))
    a = np.array(rows)
    if csv:
        with open(csv, 'w') as f:
            f.write('i,dt_ms,dx,dy,peak,synth\n')
            for i, r in enumerate(rows):
                f.write('%d,%.3f,%.3f,%.3f,%.4f,%d\n' % (i + 1 + lo, *r))
    dt, dx, peak = a[:, 0], a[:, 1], a[:, 3]
    moving = np.abs(dx) > 0.05
    print('frames %d  band %dx%d  synthesized %d' % (n, w, h, int(flags.sum())))
    print('frame time ms: mean %.2f  sd %.2f  p1 %.2f  p99 %.2f  max %.2f' %
          (dt.mean(), dt.std(), np.percentile(dt, 1), np.percentile(dt, 99), dt.max()))
    print('step px: mean %.2f  sd %.2f  (cv %.2f)' % (dx.mean(), dx.std(), dx.std() / max(abs(dx.mean()), 1e-6)))
    print('repeats (|step| <= 0.05 px): %d of %d' % (int((~moving).sum()), len(dx)))
    sign = np.sign(dx.mean()) if dx.mean() != 0 else 1.0
    print('backward steps (against the turn, > 0.5 px): %d' % int(((dx * sign) < -0.5).sum()))
    print('low-correlation frames (peak < 0.2, possible tear or cut): %d' % int((peak < 0.2).sum()))
    # The step pattern, rounded, so a cadence (e.g. 0,0,6,0,0,6) is readable.
    print('first 60 steps:', ' '.join('%.1f' % v for v in dx[:60]))


if __name__ == '__main__':
    main()
