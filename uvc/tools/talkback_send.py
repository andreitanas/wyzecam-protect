#!/usr/bin/env python3
"""Send talkback audio to a camera as Protect does, without Protect.

  python3 tools/talkback_send.py CAMERA                 a 440 Hz tone, 5 s, as ADTS AAC
  python3 tools/talkback_send.py CAMERA --opus          the same as Opus in RTP
  python3 tools/talkback_send.py CAMERA --file say.wav  any file ffmpeg reads
  python3 tools/talkback_send.py CAMERA --mic           this Mac's microphone, until ^C
  ... --loss 5 --swap 5                         lose / swap that share of datagrams (%)

Protect's two formats (docs/protect-streaming.md, Talkback), both to UDP port
7004:
  aac   AAC-LC, 22050 Hz mono, an ADTS stream, one frame a datagram, as
        Protect's /ws/talkback hands on what its clients send it
  opus  RTP packets of Opus, 48 kHz clock, 20 ms each, as a browser's WebRTC
        track reaches the camera through UniFi OS
uvcd takes a talk's first datagram for what it is, so no ChangeTalkbackSettings
is needed before either. Needs ffmpeg (with libopus for --opus).

To test without a camera: build/test_talkback listen aac|opus out.raw, then
this with 127.0.0.1, then  ffplay -f s16le -ar 16000 -ch_layout mono out.raw
"""
import argparse
import random
import shutil
import socket
import subprocess
import sys
import time

PORT = 7004


def ffmpeg_input(args):
    if args.mic:
        return ["-f", "avfoundation", "-i", ":default"]  # macOS
    if args.file:
        return ["-re", "-i", args.file]
    return ["-re", "-f", "lavfi", "-i",
            f"sine=frequency={args.tone}:sample_rate=48000:duration={args.seconds}",
            "-af", "volume=6dB"]  # lavfi's sine is at 1/8 of full scale


class Sender:
    """Datagrams to the camera, some of them lost or held back one place."""

    def __init__(self, host, loss, swap):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.to = (host, PORT)
        self.loss, self.swap = loss / 100, swap / 100
        self.held = None
        self.sent = self.lost = self.swapped = 0

    def send(self, data):
        if random.random() < self.loss:
            self.lost += 1
            return
        if self.held is None and random.random() < self.swap:
            self.held = data
            self.swapped += 1
            return
        self.sock.sendto(data, self.to)
        self.sent += 1
        if self.held is not None:
            self.sock.sendto(self.held, self.to)
            self.sent += 1
            self.held = None


def adts_frames(stream):
    """The frames of an ADTS byte stream, each with its header."""
    buf = b""
    while True:
        chunk = stream.read1(4096)  # what there is: read() would wait for all 4096
        if not chunk:
            return
        buf += chunk
        while len(buf) >= 7:
            if buf[0] != 0xFF or buf[1] & 0xF6 != 0xF0:
                buf = buf[1:]
                continue
            n = (buf[3] & 3) << 11 | buf[4] << 3 | buf[5] >> 5
            if n < 7:
                buf = buf[1:]
                continue
            if len(buf) < n:
                break
            yield buf[:n]
            buf = buf[n:]


def send_aac(args, out):
    rate = args.rate
    ff = subprocess.Popen(
        ["ffmpeg", "-loglevel", "error", *ffmpeg_input(args), "-ac", "1", "-ar", str(rate),
         "-c:a", "aac", "-profile:a", "aac_low", "-b:a", "32k", "-f", "adts", "-flush_packets", "1", "-"],
        stdout=subprocess.PIPE)
    start, n = time.monotonic(), 0
    try:
        for frame in adts_frames(ff.stdout):
            # ffmpeg's -re paces a file, but its encoder hands frames on in
            # bursts: one every 1024 samples, as a talking client sends them
            due = start + n * 1024 / rate
            if not args.mic and due > time.monotonic():
                time.sleep(due - time.monotonic())
            out.send(frame)
            n += 1
    finally:
        ff.terminate()
    return n


def send_opus(args, out):
    # ffmpeg packs the RTP; it comes here first so that packets can be lost
    relay = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    relay.bind(("127.0.0.1", 0))
    relay.settimeout(1.0)
    ff = subprocess.Popen(
        ["ffmpeg", "-loglevel", "error", *ffmpeg_input(args), "-ac", "1", "-ar", "48000",
         "-c:a", "libopus", "-b:a", "32k", "-application", "voip", "-frame_duration", "20",
         "-fec:a", "1", "-packet_loss", "10",
         "-f", "rtp", f"rtp://127.0.0.1:{relay.getsockname()[1]}"],
        stdout=subprocess.DEVNULL)
    n = 0
    try:
        while True:
            try:
                data = relay.recv(2048)
            except socket.timeout:
                if ff.poll() is not None:
                    break
                continue
            if 192 <= data[1] <= 223:
                continue  # ffmpeg's RTCP sender reports
            out.send(data)
            n += 1
    finally:
        ff.terminate()
    return n


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("camera", help="the camera's address")
    p.add_argument("--opus", action="store_true", help="Opus in RTP instead of ADTS AAC")
    p.add_argument("--file", help="an audio file instead of the tone")
    p.add_argument("--mic", action="store_true", help="this Mac's microphone instead of the tone")
    p.add_argument("--tone", type=int, default=440, help="the tone's frequency, Hz")
    p.add_argument("--seconds", type=float, default=5, help="the tone's length")
    p.add_argument("--rate", type=int, default=22050, help="AAC sampling rate (Protect asks for 22050)")
    p.add_argument("--loss", type=float, default=0, help="datagrams to lose, %%")
    p.add_argument("--swap", type=float, default=0, help="datagrams to send one place late, %%")
    args = p.parse_args()
    if not shutil.which("ffmpeg"):
        sys.exit("ffmpeg is needed to encode the audio")
    out = Sender(args.camera, args.loss, args.swap)
    try:
        n = (send_opus if args.opus else send_aac)(args, out)
    except KeyboardInterrupt:
        n = out.sent + out.lost
    print(f"{n} {'RTP packets' if args.opus else 'ADTS frames'} to {args.camera}:{PORT}: "
          f"{out.sent} sent, {out.lost} lost, {out.swapped} swapped")


if __name__ == "__main__":
    main()
