#!/usr/bin/env python3
"""Keyframes of a camera's recording on the Protect NVR at given times,
or every frame of a stretch of it.

Runs on the NVR:  ssh root@nvr python3 - <camera ip> <epoch ms>... < nvrframe.py
                  ssh root@nvr python3 - <camera ip> clip <from ms> <to ms> [stream] < nvrframe.py

For each time, in order: a line "<epoch ms of the frame> <bytes>\n" and
that many bytes of H.264 (start codes), the first keyframe of the high
stream at or after the time; "0 0\n" where the recording has none. With
"clip": every frame from the first keyframe at or after the first time to
the second, each after a line "<epoch ms> <1 for a keyframe> <bytes>\n";
stream 0 is the high one (tools/shiftscan.py reads this). A
recording file is a row of records (header layout as in petergeneric's
unifi-protect-remux, ubv/src/format.rs), written in order of time, with
the wall clock in its own records: the place for a time is found by
halving. The files are used again, so the one being written has records
older than its own start after the new ones.
"""
import glob, os, re, subprocess, sys

RATES = [0, 0, 1000, 8000, 11025, 12000, 16000, 22050,
         24000, 32000, 44100, 48000, 90000, 1000000, 1000000000, 0]
CLOCK, H264 = 0xda7e, 7


def record(d, p):
    """(track, keyframe, ms, payload offset, payload size, next record) or None"""
    if p + 8 > len(d) or d[p] != 0xa0 or d[p] ^ d[p + 1] ^ d[p + 2] != d[p + 3]:
        return None
    track, flags, index = int.from_bytes(d[p + 1:p + 3], "big"), d[p + 4], d[p + 5] & 15
    q, ms = p + 8, None
    if d[p + 4:p + 6] != b"\xf1\x00":
        if not 1 <= index <= 14:
            return None
        rate = RATES[index]
        if index == 1:
            rate, q = int.from_bytes(d[q:q + 4], "big"), q + 4
        n = 8 if flags & 4 else 4
        dts, q = int.from_bytes(d[q:q + n], "big"), q + n
        q += (4 if flags & 2 else 0) + (0 if flags & 64 else 4)
        ms = dts * 1000 // rate if rate else None
    size = int.from_bytes(d[q:q + 4], "big")
    q += 4
    end = (q + size + 3) // 4 * 4
    if end + 4 > len(d) or int.from_bytes(d[end:end + 4], "big") != end - p:
        return None
    return track, bool(flags & 32), ms, q, size, end + 4


def records(d):
    """The records of a piece that starts anywhere: from the first three in a row"""
    p = 0
    while p < len(d):
        p = d.find(b"\xa0", p)
        if p < 0:
            return
        q, n = p, 0
        while n < 3:
            r = record(d, q)
            if not r:
                break
            q, n = r[5], n + 1
        if n == 3:
            break
        p += 1
    while True:
        r = record(d, p)
        if not r:
            return
        yield r
        p = r[5]


def walls(d):
    """Records with their wall clock time in ms (None before the first clock record)"""
    base = None
    for track, key, ms, q, size, _ in records(d):
        if track == CLOCK and size >= 8 and ms is not None:
            base = int.from_bytes(d[q:q + 4], "big") * 1000 + int.from_bytes(d[q + 4:q + 8], "big") // 1000000 - ms
        yield track, key, base + ms if base is not None and ms is not None else None, q, size


def piece(f, off, n):
    f.seek(off)
    return f.read(n)


def first_wall(f, off):
    for n in (2 << 20, 8 << 20):
        for r in walls(piece(f, off, n)):
            if r[2] is not None:
                return r[2]
    return None     # past the end of what is written


def place(f, path, t, start):
    """An offset within 1 MB before the records of time t"""
    lo, hi = 0, os.path.getsize(path)
    while hi - lo > 1 << 20:
        mid = (lo + hi) // 2
        w = first_wall(f, mid)
        # (The file being written is a used one: older records after the new)
        if w is None or w > t or w < start - 60000:
            hi = mid
        else:
            lo = mid
    return lo


def annexb(d, q, size):
    out, p = b"", q
    while p + 4 <= q + size:
        n = int.from_bytes(d[p:p + 4], "big")
        out += b"\0\0\0\1" + d[p + 4:p + 4 + n]
        p += 4 + n
    return out


WINDOW = 32 << 20


def clip(files, start, t0, t1, out):
    began = False
    for path in [p for p in files if start(p) <= t0][-1:] + [p for p in files if t0 < start(p) <= t1]:
        with open(path, "rb") as f:
            off = 0 if began else place(f, path, t0, start(path))
            base = None
            while True:
                d = piece(f, off, WINDOW)
                last = None
                for track, key, ms, q, size, nxt in records(d):
                    last = nxt
                    if ms is None:
                        continue
                    if track == CLOCK and size >= 8:
                        base = (int.from_bytes(d[q:q + 4], "big") * 1000
                                + int.from_bytes(d[q + 4:q + 8], "big") // 1000000 - ms)
                    if track != H264 or base is None:
                        continue
                    w = base + ms
                    if w > t1:
                        return
                    if w < start(path) - 60000:     # the file's older records
                        last = None
                        break
                    began = began or (key and w >= t0)
                    if began:
                        data = annexb(d, q, size)
                        out.write(b"%d %d %d\n" % (w, key, len(data)) + data)
                # Out of step before the end of what was read: no more of this file
                if last is None or len(d) < WINDOW or len(d) - last > WINDOW // 4:
                    break
                off += last


def keyframe(path, t, start):
    with open(path, "rb") as f:
        d = piece(f, place(f, path, t, start), 24 << 20)
    for track, key, w, q, size in walls(d):
        if track == H264 and key and w is not None and w >= t:
            return w, annexb(d, q, size)
    return 0, b""


def main():
    mac = subprocess.run(["psql", "-U", "postgres", "-p", "5433", "-d", "unifi-protect", "-At", "-c",
                          "select mac from cameras where host='%s'" % sys.argv[1]],
                         capture_output=True, text=True).stdout.strip()
    start = lambda p: int(re.search(r"_(\d+)\.ubv$", p).group(1))
    stream = sys.argv[5] if sys.argv[2:3] == ["clip"] and len(sys.argv) > 5 else "0"
    files = sorted(glob.glob("/srv/unifi-protect/video/*/*/*/%s_%s_rotating_*.ubv" % (mac, stream)), key=start)
    if sys.argv[2:3] == ["clip"]:
        clip(files, start, int(sys.argv[3]), int(sys.argv[4]), sys.stdout.buffer)
        sys.stdout.buffer.flush()
        return
    for t in map(int, sys.argv[2:]):
        w, data = 0, b""
        before = [p for p in files if start(p) <= t]
        # The name's time is a few seconds off the first record's: the file after, too
        for p in before[-1:] + [p for p in files if start(p) > t][:1]:
            w, data = keyframe(p, t, start(p))
            if data:
                break
        sys.stdout.buffer.write(b"%d %d\n" % (w, len(data)) + data)
    sys.stdout.buffer.flush()


if __name__ == "__main__":
    main()
