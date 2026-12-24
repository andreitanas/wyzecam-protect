#!/usr/bin/env python3
"""Find frames whose lower part is shifted sideways in a camera's recording.

  shiftscan.py --from 20261124-0900 --to 20261124-1000 [--stream 2]
  shiftscan.py --png 1795552201592 [--before 2 --after 2] --dir <dir>

A frame that lost pixels on the way in from the sensor has everything
after them moved left, the left edge wrapped round to the right. The
scan decodes the recording (nvrframe.py's clip, on the NVR) and compares
the strip at the right edge of each frame, row by row, with the frame
before: a frame is listed when the rows that changed reach down to the
bottom. A line for each: local time, epoch ms, K for a keyframe, the
first changed row and how many changed (of 1080), "on"/"off" guessed
from which of the two frames has the lighter strip. --png writes the
frames around a time as PNGs.
"""
import argparse, datetime, os, subprocess, sys, threading

HERE = os.path.dirname(os.path.abspath(__file__))
ROWS = 270      # the strip is averaged to one pixel a 4 rows
STRIP = 32


def clip(ip, nvr, t0, t1, stream):
    """(epoch ms, keyframe, H.264) of every frame"""
    p = subprocess.Popen(["ssh", "root@" + nvr, "python3", "-", ip, "clip", str(t0), str(t1), str(stream)],
                         stdin=open(os.path.join(HERE, "nvrframe.py"), "rb"), stdout=subprocess.PIPE)
    while True:
        head = p.stdout.readline()
        if not head:
            break
        ms, key, n = map(int, head.split())
        yield ms, key, p.stdout.read(n)
    p.wait()


def stamp(ms):
    return datetime.datetime.fromtimestamp(ms / 1000).strftime("%Y%m%d-%H%M%S.%f")[:-3]


def scan(a, t0, t1):
    width = 1920 if a.stream == 0 else 640
    strip = STRIP * width // 1920
    ff = subprocess.Popen(["ffmpeg", "-v", "error", "-f", "h264", "-i", "-", "-vf",
                           "crop=%d:ih:iw-%d:0,scale=1:%d:flags=area,format=yuv444p" % (strip, strip, ROWS),
                           "-f", "rawvideo", "-"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    frames = []

    def feed():
        for ms, key, data in clip(a.ip, a.nvr, t0, t1, a.stream):
            frames.append((ms, key))
            ff.stdin.write(data)
        ff.stdin.close()

    threading.Thread(target=feed, daemon=True).start()
    prev, i, found = None, 0, 0
    while True:
        d = ff.stdout.read(3 * ROWS)
        if len(d) < 3 * ROWS:
            break
        if prev:
            rows = [r for r in range(ROWS)
                    if abs(d[r] - prev[r]) > 30
                    or abs(d[ROWS + r] - prev[ROWS + r]) + abs(d[2 * ROWS + r] - prev[2 * ROWS + r]) > 24]
            # Down to the bottom, with few holes, and not the whole strip (a change of light)
            if len(rows) >= 12 and rows[-1] >= ROWS - 6 and len(rows) >= (ROWS - rows[0]) * 0.6 and rows[0] > 2:
                ms, key = frames[i]
                lighter = sum(d[r] for r in rows) > sum(prev[r] for r in rows)
                print("%s %d %s row %4d, %4d rows %s" % (stamp(ms), ms, "K" if key else " ", rows[0] * 1080 // ROWS,
                                                         len(rows) * 1080 // ROWS, "on" if lighter else "off"), flush=True)
                found += 1
        prev = d
        i += 1
        if i % 22500 == 0:
            print("# %s, %d frames, %d listed" % (stamp(frames[i - 1][0]), i, found), file=sys.stderr, flush=True)
    print("# %d frames from %s to %s, %d listed" % (i, stamp(frames[0][0]) if frames else "-",
                                                    stamp(frames[i - 1][0]) if i else "-", found), flush=True)


def png(a):
    t = a.png
    frames = list(clip(a.ip, a.nvr, t - 2200, t + 40 * a.after + 20, a.stream))
    # From the last keyframe at or before the time
    keys = [n for n, f in enumerate(frames) if f[1] and f[0] <= t]
    frames = frames[keys[-1]:] if keys else frames
    os.makedirs(a.dir, exist_ok=True)
    pattern = os.path.join(a.dir, "tmp-%04d.png")
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "h264", "-i", "-", "-start_number", "0", pattern],
                   input=b"".join(f[2] for f in frames), check=True)
    at = min(range(len(frames)), key=lambda n: abs(frames[n][0] - t))
    for n in range(len(frames)):
        path = pattern % n
        if not os.path.exists(path):
            continue
        if at - a.before <= n <= at + a.after:
            name = os.path.join(a.dir, "%s-s%d%s.png" % (stamp(frames[n][0]), a.stream, "-K" if frames[n][1] else ""))
            os.replace(path, name)
            print(name)
        else:
            os.remove(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ip", default="192.168.1.78")
    ap.add_argument("--nvr", default="192.168.1.1")
    ap.add_argument("--stream", type=int, default=0)
    ap.add_argument("--from", dest="t0", metavar="YYYYMMDD-HHMM")
    ap.add_argument("--to", dest="t1", metavar="YYYYMMDD-HHMM")
    ap.add_argument("--png", type=int, metavar="EPOCH_MS")
    ap.add_argument("--before", type=int, default=1)
    ap.add_argument("--after", type=int, default=1)
    ap.add_argument("--dir", default=".")
    a = ap.parse_args()
    if a.png:
        return png(a)
    ms = lambda s: int(datetime.datetime.strptime(s, "%Y%m%d-%H%M").timestamp() * 1000)
    scan(a, ms(a.t0), ms(a.t1))


if __name__ == "__main__":
    main()
