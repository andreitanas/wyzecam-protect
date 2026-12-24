#!/usr/bin/env python3
"""Our camera and a reference camera at the same moment, for tuning.

    campair.py [--label text] [--dir build/av-debug/compare]
               [--ours 192.168.1.78] [--ref 192.168.1.69] [--nvr root@192.168.1.1]
    campair.py --at YYYYMMDD-HHMM [...] [--label text] [--dir ...]
    campair.py stat a.jpg [b.jpg ...]

Captures both cameras' streams on the NVR for 12 s, decodes a frame of
each, and writes <time>-ours.jpg, <time>-ref.jpg, <time>-pair.jpg (ours on
the left) and a row of figures for each in log.tsv:

  p1 p5 p50 p95 p99   luma percentiles (black point, median, white point)
  clip                % of the picture over 250
  dark_rgb, lite_rgb  mean colour of the darkest and brightest tenths (a
                      tint shows as unequal channels)
  chroma              mean of (max - min) of R, G, B: colourfulness
  noise               mean absolute luma difference of horizontal neighbours
                      in the flattest tenth of 8x8 blocks

and for ours the camera's state: sensor exposure and gain, the driver's
brightness, contrast, tone mapping strength, white balance gains, digital
gain and tone curve contrast, and from uvcd's log how far the exposure
target is lowered for the highlights (comp, sixteenths of a stop), the
black stretch's level and the day/night exposure figure.

--at takes the pairs from the NVR's recordings instead (tools/nvrframe.py):
the first keyframe of each camera at or after each local time, named by
the time of ours, with what uvcd's log says of the exposure then (a line
every five minutes; the log is in RAM and holds about a day).

A UniFi camera's stream has no parameter sets after its start, so they are
taken once from the start of its newest recording on the NVR and kept in
<dir>/paramsets-<ip>.h264.
"""
import argparse, datetime, os, re, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, check=True, **kw).stdout


def stat(path):
    w, h = 480, 270
    raw = run(["ffmpeg", "-v", "error", "-i", path, "-vf", "scale=%d:%d" % (w, h),
               "-f", "rawvideo", "-pix_fmt", "rgb24", "-"])
    px = [(raw[i], raw[i + 1], raw[i + 2]) for i in range(0, len(raw), 3)]
    luma = [(54 * r + 183 * g + 19 * b) >> 8 for r, g, b in px]
    order = sorted(range(len(px)), key=luma.__getitem__)
    n = len(px)
    pct = lambda q: luma[order[min(n - 1, n * q // 100)]]
    mean = lambda idx: "%d,%d,%d" % tuple(round(sum(px[i][c] for i in idx) / len(idx)) for c in range(3))
    blocks = []
    for by in range(0, h - 7, 8):
        for bx in range(0, w - 7, 8):
            d = [abs(luma[(by + y) * w + bx + x] - luma[(by + y) * w + bx + x + 1])
                 for y in range(8) for x in range(7)]
            blocks.append(sum(d) / len(d))
    blocks.sort()
    flat = blocks[:len(blocks) // 10]
    return {
        "p1": pct(1), "p5": pct(5), "p50": pct(50), "p95": pct(95), "p99": pct(99),
        "clip": "%.1f" % (100 * sum(v > 250 for v in luma) / n),
        "dark_rgb": mean(order[:n // 10]), "lite_rgb": mean(order[-(n // 10):]),
        "chroma": "%.1f" % (sum(max(p) - min(p) for p in px) / n),
        "noise": "%.2f" % (sum(flat) / len(flat)),
    }


STAT_COLS = ["p1", "p5", "p50", "p95", "p99", "clip", "dark_rgb", "lite_rgb", "chroma", "noise"]
STATE_COLS = ["expo", "gain", "brightness", "contrast", "drc", "wb_red", "wb_blue", "dgain", "tone",
              "comp", "black", "figure"]


def camera_state(ip):
    script = ('for c in Exposure "Analogue Gain" Brightness Contrast "Dynamic Range Compression" '
              '"Red Balance" "Blue Balance" "Digital Gain" "Tone Curve Contrast"; '
              'do isptool ctrl "$c" 2>/dev/null | head -1; done')
    try:
        out = run(["ssh", "-o", "ConnectTimeout=5", "root@" + ip, script], stderr=None).decode()
    except subprocess.CalledProcessError:
        return {}
    vals = dict(re.findall(r": ([^=\n]+?) = (-?\d+)", out))
    names = ["Exposure", "Analogue Gain", "Brightness", "Contrast", "Dynamic Range Compression",
             "Red Balance", "Blue Balance", "Digital Gain", "Tone Curve Contrast"]
    state = {k: vals.get(n, "") for k, n in zip(STATE_COLS, names)}
    log = logged_states(ip)
    if log:
        state.update({k: log[-1][1][k] for k in ("comp", "black", "figure")})
    return state


def logged_states(ip):
    """[(epoch ms, state)] from uvcd's exposure lines in the camera's log (in RAM, about a day)"""
    try:
        out = run(["ssh", "-o", "ConnectTimeout=5", "root@" + ip,
                   "cat /tmp/uvcd.log.1 /tmp/uvcd.log 2>/dev/null | grep 'capture: exposure .* figure'; date -u +%s"],
                  stderr=None).decode().splitlines()
    except subprocess.CalledProcessError:
        return []
    rows = []
    # The lines have the time of day (UTC) and no date: dated backwards from now
    day = datetime.datetime.fromtimestamp(int(out[-1]), datetime.timezone.utc)
    after = day
    for l in reversed(out[:-1]):
        m = re.match(r"(\d+):(\d+):(\d+)\.\d+ . capture: exposure (\d+) lines, gain code (\d+), digital (\d+), "
                     r"mean luma \d+, target -(\d+)/16 stop, black (\d+), figure (-?\d+)(?:, white balance (\d+) (\d+))?", l)
        if not m:
            continue
        t = day.replace(hour=int(m[1]), minute=int(m[2]), second=int(m[3]), microsecond=0)
        while t > after:
            t -= datetime.timedelta(days=1)
        after = t
        rows.append((int(t.timestamp() * 1000), {
            "expo": m[4], "gain": m[5], "dgain": round(256 * 2 ** (int(m[6]) / 16)), "comp": m[7],
            "black": m[8], "figure": m[9], "wb_red": m[10] or "", "wb_blue": m[11] or ""}))
    return rows[::-1]


def paramsets(ip, nvr, path):
    if os.path.exists(path):
        return
    remote = r'''
import glob, os, subprocess, sys
mac = subprocess.run(["psql", "-U", "postgres", "-p", "5433", "-d", "unifi-protect", "-At", "-c",
                      "select mac from cameras where host='%s'" % sys.argv[1]],
                     capture_output=True, text=True).stdout.strip()
f = max(glob.glob("/srv/unifi-protect/video/*/*/*/%s_0_rotating_*.ubv" % mac), key=os.path.getmtime)
sys.stdout.buffer.write(open(f, "rb").read(1 << 20))
'''
    d = subprocess.run(["ssh", nvr, "python3", "-", ip], input=remote.encode(),
                       capture_output=True, check=True).stdout
    # The first frame: NAL units with 4-byte lengths, parameter sets first
    for m in re.finditer(rb"\0\0\0[\x04-\xff][\x67\x27\x47]", d):
        p, out, kinds = m.start(), b"", []
        while p + 5 <= len(d):
            n, k = int.from_bytes(d[p:p + 4], "big"), d[p + 4] & 31
            if not 0 < n < 2000000 or k not in (1, 5, 6, 7, 8, 9):
                break
            if k in (7, 8):
                out += b"\0\0\0\1" + d[p + 4:p + 4 + n]
            kinds.append(k)
            p += 4 + n
        if 7 in kinds and 8 in kinds and 5 in kinds:
            open(path, "wb").write(out)
            return
    sys.exit("no parameter sets found in %s's recording" % ip)


def frame(pcap, ip, out, tmp, ps=None):
    rows = [l.split() for l in run(["python3", HERE + "/tcpstreams.py", pcap]).decode().splitlines()
            if l.startswith(ip + ":")]
    conn = max(rows, key=lambda r: int(r[10]))[0]       # the most data: the high stream
    base = os.path.join(tmp, ip)
    run(["python3", HERE + "/tcpstreams.py", pcap, "extract", conn, base])
    run(["python3", HERE + "/flv2h264.py", base + ".c2s", base + ".h264"])
    if ps:
        open(base + ".ps.h264", "wb").write(open(ps, "rb").read() + open(base + ".h264", "rb").read())
        base += ".ps"
    subprocess.run(["ffmpeg", "-v", "quiet", "-y", "-i", base + ".h264", "-frames:v", "1", out], check=True)


def history(ip, nvr, times):
    """[(epoch ms, H.264 keyframe)] of a camera's recording on the NVR at the times"""
    d = subprocess.run(["ssh", nvr, "python3", "-", ip] + [str(t) for t in times],
                       stdin=open(HERE + "/nvrframe.py"), capture_output=True, check=True).stdout
    out, p = [], 0
    for _ in times:
        q = d.index(b"\n", p)
        w, n = map(int, d[p:q].split())
        out.append((w, d[q + 1:q + 1 + n]))
        p = q + 1 + n
    return out


def record(d, stamp, label, names, state):
    subprocess.run(["ffmpeg", "-v", "quiet", "-y", "-i", names["ours"], "-i", names["ref"], "-filter_complex",
                    "[0]scale=960:540[a];[1]scale=960:540[b];[a][b]hstack",
                    os.path.join(d, stamp + "-pair.jpg")], check=True)
    log = os.path.join(d, "log.tsv")
    cols = ["time", "camera", "label"] + STAT_COLS + STATE_COLS
    new = not os.path.exists(log)
    with open(log, "a") as f:
        if new:
            f.write("\t".join(cols) + "\n")
        for who in ("ours", "ref"):
            row = {"time": stamp, "camera": who, "label": label, **stat(names[who])}
            if who == "ours":
                row.update(state)
            f.write("\t".join(str(row.get(c, "")) for c in cols) + "\n")
            print(who, " ".join("%s=%s" % (c, row.get(c, "")) for c in cols[3:] if row.get(c, "") != ""))
    print(os.path.join(d, stamp + "-pair.jpg"))


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "stat":
        for f in sys.argv[2:]:
            s = stat(f)
            print(f + "\n  " + "  ".join("%s %s" % (k, s[k]) for k in STAT_COLS))
        return
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", default="")
    ap.add_argument("--dir", default=os.path.join(HERE, "..", "build", "av-debug", "compare"))
    ap.add_argument("--ours", default="192.168.1.78")
    ap.add_argument("--ref", default="192.168.1.69")
    ap.add_argument("--nvr", default="root@192.168.1.1")
    ap.add_argument("--at", nargs="+", metavar="YYYYMMDD-HHMM")
    a = ap.parse_args()
    os.makedirs(a.dir, exist_ok=True)
    if a.at:
        fmt = "%Y%m%d-%H%M%S"
        times = [int(datetime.datetime.strptime(t, fmt[:len(fmt) - 2]).timestamp() * 1000) for t in a.at]
        got = {who: history(ip, a.nvr, times) for who, ip in (("ours", a.ours), ("ref", a.ref))}
        log = logged_states(a.ours)
        for i, t in enumerate(times):
            if not got["ours"][i][1] or not got["ref"][i][1]:
                print("no recording of both at", a.at[i])
                continue
            stamp = datetime.datetime.fromtimestamp(got["ours"][i][0] / 1000).strftime(fmt)
            names = {}
            for who in got:
                names[who] = os.path.join(a.dir, "%s-%s.jpg" % (stamp, who))
                subprocess.run(["ffmpeg", "-v", "quiet", "-y", "-f", "h264", "-i", "-", "-frames:v", "1",
                                names[who]], input=got[who][i][1], check=True)
            # The camera's state from its log line nearest the frame, within six minutes
            w = got["ours"][i][0]
            near = min(log, key=lambda r: abs(r[0] - w), default=None)
            record(a.dir, stamp, a.label, names, near[1] if near and abs(near[0] - w) < 360000 else {})
        return
    ps = os.path.join(a.dir, "paramsets-%s.h264" % a.ref)
    paramsets(a.ref, a.nvr, ps)
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    state = camera_state(a.ours)
    with tempfile.TemporaryDirectory() as tmp:
        pcap = os.path.join(tmp, "c.pcap")
        cap = ("f=/tmp/campair-$$.pcap; timeout 12 tcpdump -i br0 -s0 -w $f "
               "'(host %s or host %s) and tcp port 7550' >/dev/null 2>&1; cat $f; rm $f" % (a.ours, a.ref))
        open(pcap, "wb").write(run(["ssh", a.nvr, cap]))
        names = {}
        for who, ip, p in (("ours", a.ours, None), ("ref", a.ref, ps)):
            names[who] = os.path.join(a.dir, "%s-%s.jpg" % (stamp, who))
            frame(pcap, ip, names[who], tmp, p)
    record(a.dir, stamp, a.label, names, state)


if __name__ == "__main__":
    main()
