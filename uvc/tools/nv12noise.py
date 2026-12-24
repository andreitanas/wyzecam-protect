#!/usr/bin/env python3
"""Noise of a still scene from consecutive NV12 frames (v4l2grab's KEEP=n).

  nv12noise.py frames.nv12 [width height]

Luma only, in 16x16 blocks. Temporal: the standard deviation of the
difference of two consecutive frames over a block, by root 2, for every
pair; the median over the blocks and the 10th percentile (the quietest
blocks: where nothing moves). Spatial: the standard deviation inside a
block of the last frame, 10th percentile (the flattest blocks). One line:
frames, mean luma, the three figures.
"""
import sys

B = 16


def blocks(y, w, h, other=None):
    """std of each block of y, or of y - other"""
    out = []
    for by in range(0, h - B + 1, B):
        rows = [y[(by + r) * w:(by + r + 1) * w] for r in range(B)]
        orows = [other[(by + r) * w:(by + r + 1) * w] for r in range(B)] if other else None
        for bx in range(0, w - B + 1, B):
            s = s2 = 0
            for r in range(B):
                a = rows[r][bx:bx + B]
                if orows:
                    o = orows[r][bx:bx + B]
                    for i in range(B):
                        d = a[i] - o[i]
                        s += d
                        s2 += d * d
                else:
                    s += sum(a)
                    s2 += sum(v * v for v in a)
            n = B * B
            out.append(max(s2 / n - (s / n) ** 2, 0) ** 0.5)
    return out


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p))]


def main():
    path = sys.argv[1]
    w, h = (int(sys.argv[2]), int(sys.argv[3])) if len(sys.argv) > 3 else (1920, 1080)
    size = w * ((h + 15) // 16 * 16) * 3 // 2    # the driver's frame: whole macroblock rows
    data = open(path, "rb").read()
    n = len(data) // size
    ys = [data[i * size:i * size + w * h] for i in range(n)]
    temporal = []
    for i in range(1, n):
        temporal += [d / 2 ** 0.5 for d in blocks(ys[i], w, h, ys[i - 1])]
    spatial = blocks(ys[-1], w, h)
    print("%d frames, mean luma %.1f, temporal median %.2f, quietest tenth %.2f, spatial flattest tenth %.2f"
          % (n, sum(ys[-1]) / (w * h), pct(temporal, 0.5), pct(temporal, 0.1), pct(spatial, 0.1)))


if __name__ == "__main__":
    main()
