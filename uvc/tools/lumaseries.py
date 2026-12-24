#!/usr/bin/env python3
"""The picture's mean luma, frame by frame, from a camera's recording.

  lumaseries.py 20261125-110000 [seconds] [--frames]

For seeing auto exposure hunt or jump: the mean of each frame of the low
stream (nvrframe.py's clip, on the NVR), for 20 seconds from the local
time given. Prints the least, the most and the mean, and the means of
every 5 frames (0.2 s); with --frames every frame with its time (seconds
of the epoch, modulo 1000, to set beside `isptool ctrls` on the camera).
"""
import datetime, os, subprocess, sys, threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import shiftscan


def main():
    args = [a for a in sys.argv[1:] if a != "--frames"]
    t0 = int(datetime.datetime.strptime(args[0], "%Y%m%d-%H%M%S").timestamp() * 1000)
    t1 = t0 + 1000 * (int(args[1]) if len(args) > 1 else 20)
    ff = subprocess.Popen(["ffmpeg", "-v", "error", "-f", "h264", "-i", "-", "-vf",
                           "scale=16:9:flags=area,format=gray", "-f", "rawvideo", "-"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    times = []

    def feed():
        # (From before the time: the clip starts at a keyframe)
        for ms, key, data in shiftscan.clip("192.168.1.78", "192.168.1.1", t0 - 2500, t1, 2):
            times.append(ms)
            ff.stdin.write(data)
        ff.stdin.close()

    threading.Thread(target=feed, daemon=True).start()
    v, i = [], 0
    while True:
        d = ff.stdout.read(144)
        if len(d) < 144:
            break
        if times[i] >= t0:
            v.append(sum(d) / 144)
            if "--frames" in sys.argv:
                print("%.3f %.1f" % (times[i] / 1000 % 1000, v[-1]))
        i += 1
    if not v:
        sys.exit("no frames")
    print("%s: %d frames, mean %.1f, least %.1f, most %.1f" % (args[0], len(v), sum(v) / len(v), min(v), max(v)))
    print("every 0.2 s:", " ".join("%.0f" % (sum(v[k:k + 5]) / 5) for k in range(0, len(v) - 4, 5)))


if __name__ == "__main__":
    main()
