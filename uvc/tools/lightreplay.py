#!/usr/bin/env python3
"""What uvcd did at each level of a light replay (tools/lightsteps.sh).

    lightreplay.py STEPS UVCD_LOG [CTRLS]

STEPS is lightsteps.sh's output, UVCD_LOG the camera's log over the same
time with an exposure line every few seconds, CTRLS the output of
`isptool ctrls` (every write of a control, with its epoch time). The
camera's clock is UTC, as the log's times are.

For each level: the range of every figure in the log over the level's
second half (settled), how many times the exposure x gain changed
direction in the whole level (a hunt changes it again and again; a
settling changes it once or not at all), and the writes of each control.
"""
import math
import re
import sys
import time

steps = []
for line in open(sys.argv[1]):
    m = re.match(r'light (\S+) at (\d+)', line)
    if m:
        steps.append((m.group(1), int(m.group(2))))
day = time.gmtime(steps[0][1])
midnight = steps[0][1] - day.tm_hour * 3600 - day.tm_min * 60 - day.tm_sec

rows = []
pat = re.compile(r'(\d+):(\d+):(\d+)\.(\d+) I capture: exposure (\d+) lines, gain code (\d+), digital (\d+), '
                 r'mean luma (\d+), target -(\d+)/16 stop, black (\d+), figure (\d+), scene (-?\d+) .*Iridix (\d+)')
for line in open(sys.argv[2], errors='replace'):
    m = pat.search(line)
    if m:
        v = [int(x) for x in m.groups()]
        t = midnight + v[0] * 3600 + v[1] * 60 + v[2] + v[3] / 1000
        if t < steps[0][1] - 3600:  # the log runs past midnight
            t += 86400
        rows.append((t, v[4:]))

writes = []
if len(sys.argv) > 3:
    for line in open(sys.argv[3]):
        m = re.match(r'(\d+\.\d+) (.+) (-?\d+) (-?\d+)$', line.strip())
        if m:
            writes.append((float(m.group(1)), m.group(2)))

names = ['lines', 'gain', 'dig', 'mean', 'comp', 'black', 'figure', 'scene', 'Iridix']
print('level  ' + '  '.join(f'{n:>15}' for n in names) + '  turns  writes')
for i, (level, t0) in enumerate(steps):
    t1 = steps[i + 1][1] if i + 1 < len(steps) else t0 + (t0 - steps[i - 1][1] if i else 60)
    whole = [v for t, v in rows if t0 <= t < t1]
    late = [v for t, v in rows if (t0 + t1) / 2 <= t < t1]
    if not late:
        print(f'{level:>5}  no lines')
        continue
    cols = []
    for k in range(len(names)):
        lo, hi = min(v[k] for v in late), max(v[k] for v in late)
        cols.append(f'{lo:>15}' if lo == hi else f'{f"{lo}-{hi}":>15}')
    # Exposure in sixteenths of a stop: turns of its direction
    total = [math.log2(v[0]) * 16 + v[1] + v[2] for v in whole]
    turns, way = 0, 0
    for a, b in zip(total, total[1:]):
        d = (b > a + 0.5) - (b < a - 0.5)
        if d and way and d != way:
            turns += 1
        way = d or way
    w = {}
    for t, n in writes:
        if t0 <= t < t1:
            w[n] = w.get(n, 0) + 1
    ws = ', '.join(f'{n} {c}' for n, c in sorted(w.items()))
    print(f'{level:>5}  ' + '  '.join(cols) + f'  {turns:>5}  {ws}')
