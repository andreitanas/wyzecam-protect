# The stream to Protect, as UniFi's cameras send it

What uvcd's stream to Protect has to look like for Protect's mobile apps, found
on the Wyze Cam v2 with the modern kernel between 2026-10-28 and 2026-11-10 by
comparing it with a UniFi G5's own stream. The browser player was never
affected: it places frames by wall-clock time. The mobile apps get the
camera's clocks, forwarded by Protect, and were unusable: audio played for a
second or two and stopped (later only clicks), and going from the camera grid
to one camera showed "synchronizing" for several seconds.

Since 2026-11-10 both apps switch without the wait and play audio (user, on an
iPhone and an Android tablet).

## The causes, most important first

1. **The trailer's tick count is 64 bits, and uvcd wrote 32.** After every FLV
   tag comes a 16-byte trailer: a zero byte, the 3-byte clock rate, 4 zero
   bytes and an 8-byte tick count. uvcd wrote 8 zero bytes and 4 bytes of
   ticks. From 13 hours of uptime the 90 kHz video ticks had wrapped and
   Protect dated the video whole wraps in the past, and the 16 kHz audio (a
   wrap every 75 hours) another number of them. Its media server logged, 300
   times a minute, `InNetLiveFLVStream::FeedData FAILED! ... Video frame
   wc=..., now=..., diff=1002159148 ms` and `last audio frame wc=... exeeds
   threshold 1000 ms`: 21 wraps of video, 3 of audio. This is why audio
   worked just after October's fixes and not days later. The errors stopped
   with the first build that wrote the full count.
2. **Latency probes went unanswered.** Protect forwards each app's probe to
   the camera on the stream connection and the camera answers with an
   `onRtt` script tag ([below](#feedback-from-protect)). uvcd ignored them,
   and the apps waited. Answering them ended the "synchronizing" wait.
3. **No Opus track.** UniFi cameras send Opus next to AAC. The iOS app asks
   Protect for Opus from a camera that lists it and plays AAC otherwise, a
   path no UniFi camera puts it on (audio still died there once in several
   tries). The Android app played AAC from both a G5 and ours.
4. Smaller differences, changed to match: tag timestamps and the clock base,
   a clock sync every second instead of every 5, the metadata's fields.

Not causes, tried in October: the audio's delay behind the video (300 ms to
100 ms), 32 kHz AAC, and the H.264 SPS's frame rate (kernel patch 0016, kept:
it ends Protect's `GetFPS invalid` warnings).

## The stream

FLV over plain TCP to Protect's port 7550, one connection a channel, with
`extendedFormat`: the 16-byte trailer after every tag's PreviousTagSize.
`uvc/src/flv.c` writes it; `uvc/tools/flvdump.py --unifi` checks it, and a
G5's captured stream passes the same checks.

- **Tags.** 18 script, 9 video, 8 AAC (`af 00` + AudioSpecificConfig, then
  `af 01` + a raw frame), and **10: Opus**, one raw packet a tag with no
  header byte, after one setup tag `cf 00 03 02`. Protect reads the setup's
  last two bytes as 5 bits it skips and a 3-bit index each: the packet
  duration (3: 20 ms) and the sample rate (2: 16 kHz); it also takes a
  19-byte `OpusHead` (its `AudioCodecInfoOpus`). Without the setup it lists
  the track as `PT` (pass-through); with it as `OPUS 16.000KHz`, as a G5's.
- **Clocks.** Tag timestamps count from the connection's first frame. The
  trailer's ticks count from one clock that all of the camera's connections
  share: ticks = (streamClockBase + tag timestamp) x rate / 1000, with rate
  90000 for video and script tags, the sample rate (16000) for AAC and 48000
  for Opus. A G5's two connections carried the same ticks for the same
  frames while their tag timestamps were 25 minutes and 45 hours.
- **onClockSync**, every 1 or 2 s on a G5, every second from uvcd:
  `streamClock` (the tag's timestamp), `streamClockBase` (the shared clock at
  timestamp 0, ms) and `wallClock` (ms). A client that joins cannot place
  frames in time before one arrives. A G5's wallClock is the time of sending;
  uvcd's is the frame's capture, 100 ms earlier.
- **onMetaData**, an object: `audioBandwidth`, `audioChannels`,
  `audioFrequency`, `channelId` (0 high, 1 medium, 2 low), `extendedFormat:
  true`, `hasAudio`, `hasVideo`, `streamId` (1, 2, 4), `streamName`,
  `videoBandwidth`, `videoFps`, `videoHeight`, `videoWidth`.
- **onMpma** (bit rate statistics) with each clock sync, as before.
- **Audio.** AAC-LC, 16 kHz mono, 1024 samples a frame, as a G5's (which
  spends 64 kbit/s on each track; uvcd 32). Opus: CELT only, wideband, 20 ms
  packets, TOC byte 0xb8, the same as a G5's.

### Feedback from Protect

On the same connection, toward the camera: a big-endian u16 type, u16 length,
then the body (`uvc/src/stream_reply.c`).

| Type | Body | Meaning |
|---|---|---|
| 1 | empty | Send an IDR. Protect asks when a client joins or resumes. |
| 4 | 16 bytes | A client's latency probe: a 4-character id (`andd`, `iosd`: the Android and iOS apps), a clock rate (1000) and the time of a video frame the client received, on the camera's shared clock. |
| 0 | 12 bytes | Receiver statistics, once a second. Not used. |
| 2, 5 | 3, 2 bytes | Not known. |

A G5 answers a probe within 20 ms with a script tag `onRtt`: `{encDelay: 50,
id: 'andd', rttMillis: 94}`. rttMillis is the shared clock's time now minus
the probe's time, encDelay the camera's delay from capture to sending.

## Talkback

Two-way audio: the app's talk button, played on the camera's speaker. Read
on 2026-11-10 from Protect 7.3.74's code on the NVR
(`/usr/share/unifi-protect/app/service.js`, minified; its message strings
find the places) and its web UI's
(`node_modules/@ubnt/unifi-protect-ui-internal/dist/vantage.js`), and from
the `cameras` table. uvcd's side (`uvc/src/talkback.c`, `talkdec.c`) plays
the web UI's talk on the second camera's speaker (2026-11-10, Opus in RTP,
payload type 111, about 3% of the packets lost). The iOS app's talk did
not at first: it opened `/ws/talkback` (Protect logs "Talkback using
UDP/AAC" and "Talkback channel opened"), Protect sent the camera one
11-byte ADTS datagram, and nothing followed for as long as the channel was
open. To a G4 Instant the same app's talk comes as Opus in RTP, like the
web UI's (captured on the NVR, 2026-11-11: payload type 111, a packet
every 20 ms). What differed in the two cameras' `featureFlags` was
`hasAec`, made from the hello's `features.aec`: with uvcd reporting `aec`
the iOS app's talk arrives as Opus and plays (two talks, 186 and 84
frames, 3 packets lost; the user heard it on the speaker later that day).
Which side reads the flag, the app or Protect,
was not looked for.

- **Having a speaker.** Protect makes a camera's `featureFlags` from the
  hello's `features` at every connection (`ubntAvclientHello`, then
  `deserializeFromCamera`), under its own names: `hasSpeaker` is
  `features.speaker`, `canAdjustSpeakerVolume` is
  `features.adjustableSpeakerVolume`. A `hasSpeaker` key in `features` is
  not read. The web UI shows Talk for `featureFlags.hasSpeaker` with a
  microphone, and a speaker volume slider for `canAdjustSpeakerVolume`.
- **The audio** comes as UDP datagrams to the camera's port 7004
  (`talkbackSettings.bindPort`), in one of two formats. No control message
  says that a talk starts or ends.
  - **AAC**, `typeIn: "serverudp"`, the default: AAC-LC, 22050 Hz mono, as an
    ADTS stream. `GET /api/ws/talkback?camera=<id>` gives a client a
    WebSocket, and Protect sends each message the client writes to it as one
    datagram (`websocket.talkback.handleConnection`; it warns when a send
    takes over 46 ms, one 1024-sample frame). `GET /api/tcp/talkback` without
    `source=ucore` is the same over a WebRTC data channel and Protect's TCP
    bridge (`init.talkback`), and also names `udp://<camera>:7004` for a
    client on the camera's network to send to itself.
  - **Opus**, `typeIn: "serverudp-rtp"`: RTP packets. `GET
    /api/tcp/talkback?source=ucore&camera=<id>&msId=<id>` answers with
    `audioRemoteTrackUrl: rtp://<camera>:7004` for UniFi OS, which hands the
    browser's WebRTC audio track on to it. The web UI (7.3.31) talks only
    this way (`getTalkback`). HomeKit and the integration API's
    `create-talkback-session` use it too.
- **ChangeTalkbackSettings** tells the camera which format comes
  (`updateTalkbackSettings`): at every connection, and before a talk in the
  other format. `{typeFmt: "aac", typeIn: "serverudp", bindAddr: "0.0.0.0",
  bindPort: 7004, filterAddr: null, filterPort: null, channels: 1,
  samplingRate: 22050, bitsPerSample: 16, quality: 100}`, or with `typeFmt:
  "opus"`, `typeIn: "serverudp-rtp"` and `samplingRate: 24000` (16000 for
  the G6 "edge" models). Protect waits for the reply and stores it as the
  camera's `talkbackSettings`; a G4 Instant's has `filterAddr: ""` and
  `filterPort: 0`. Protect sent it to uvcd all along, speaker or not, and
  took uvcd's echo.
- **ChangeSoundLedSettings** carries the speaker's switch and volume with
  the status light: `speakerEnabled` (0 or 1), `speakerVolume` (0-100),
  `systemSoundsEnabled`, `ringVolume` (`updateSoundLedSettings`). No reply
  is waited for.
- **uvcd** reports `speaker` and `adjustableSpeakerVolume`, listens on 7004
  whenever it runs, and takes a talk's first datagram for what it is (an
  ADTS header, or RTP version 2), falling back on ChangeTalkbackSettings.
  ADTS frames are found by their headers, so any cut of the stream into
  datagrams plays, and a datagram that starts with a header drops what a
  lost one left unfinished. RTP packets are put back in order by sequence
  number; a packet is given up as lost once three later ones wait, and
  Opus's concealment (and the next packet's copy, if it has one) fills in.
  The talk is over after 2 s without a datagram.
- **To test without Protect**: `python3 uvc/tools/talkback_send.py <camera>`
  (a tone, a file or the Mac's microphone, in either format, with loss and
  reordering); `uvc/build/test_talkback listen aac out.raw` takes the
  camera's place on the Mac. `make -C uvc test` runs both formats through
  lost, swapped and re-cut datagrams.
- **Not known**: why the iOS app's AAC talk carries no audio (above; it is
  what a camera without `aec` gets); whether
  UniFi OS's RTP is ever stereo or uses DTX (uvcd's decoder takes these).

## Feature flags and the HDR setting

Protect makes a camera's `featureFlags` from the hello's `features` at
every connection, under its own names (`deserializeFromCamera` in
`service.js`). The keys uvcd sent as Protect's API names them
(`hasInfrared`, `hasMic`, `hasWdr`, `hasHdr`, `hasMotionZones`,
`hasPrivacyMask`, `isPtz`, `hasSpeaker`) were never read. Read are:
`speaker`, `adjustableSpeakerVolume`, `ledStatus` (the status light
switch), `truedaynight` (`hasInfrared`), `ledIR`, `adjustableIR`,
`externalIR`, `hdr`, `mic`, `aec`, `ptz`, `privacyMask`, `excludeZone`.
`hasWdr`, `hasMotionZones` and `canAdjustIspSettings` are always true.
uvcd sends `hdr`, `ledStatus`, `truedaynight`, `ledIR`, `speaker` and
`adjustableSpeakerVolume` since 2026-11-10, and Protect's database then
had the matching flags true.

The web UI offers WDR only in the high frame rate video mode
(`hasWdr && videoMode === "highFps"`) and HDR otherwise (`hasHdr`): Off,
Medium, High. Protect's names for the three are off, auto and on
(`hdrTypeToMode`): `hdrMode` false; `hdrMode` true with the ISP settings'
`hdrMode: "normal"`; true with `"superHdr"`.

- Medium to High and back is a ChangeIspSettings. Off to on and back is
  `toggleHdrMode`: Protect sets the camera's
  `videoReconfigurationInProgress`, asks for the video settings (an empty
  ChangeVideoSettings; the reply's `video.hdrMode` is the camera's state),
  and if they differ sends `{"video": {"hdrMode": 0 | 1}}`. It clears the
  flag when a stream of the camera is provisioned anew (`onProvisionEnd`),
  not on the reply: a UniFi camera restarts its video for this. While the
  flag is set the web UI disables all of the camera's image settings. uvcd
  did not restart anything at first and the settings stayed disabled after
  a switch to Off; it now stops and starts its three streams, and they
  stay usable.
- Protect sends `hdrMode` only when the user changes it, not at a
  connection, so the camera has to remember it (uvcd's state file).

The web UI's Shutter Exposure (Auto, Frame Clarity, Best Low Light) is the
video mode: `{"video": {"videoMode": "default" | "sport" | "slowShutter"}}`
in ChangeVideoSettings, offered for the modes in the hello's
`features.videoMode`. Protect then asks for the video settings and takes
the reply's `video.videoMode` as the camera's; uvcd answered `default` and
the choice fell back to Auto. Like `hdrMode` it is sent only when changed.
Its Frequency Setting is the ISP settings' `aeMode` (`auto`, `flick50`,
`flick60`; the model also allows `manual` and `shutter`).

## Privacy zones

Protect offers privacy zones, and Home Assistant its privacy mode switch,
for a camera with `hasPrivacyMask`: the hello's `features.privacyMask`, with
`features.privacyMasks` `{maxZones, rectangleOnly}` for the limits (a G4
Instant has 16, any polygon). It is read at every connection, no adoption
needed; Home Assistant makes its switch when its integration loads.

- Home Assistant's privacy mode is a zone over the whole picture named
  `pyufp_privacy_zone`, the microphone's volume at 0 and recording off.
  Protect sends the camera volume 1 for 0 (its `MIN_MIC_VOLUME`, which it
  counts as muted), so uvcd takes 1 as silence.
- The zones are `masks` in ChangeIspSettings, always all of them:
  `{"0": null}` for none, else `{"color": [0, 128, 128], "<id>": {"update":
  bool, "coord": [x, y, ...]}}`, in thousandths of the picture (a zone sent
  with id 0 is given another first). For a flipped picture Protect flips
  the zones itself.
- **Decision (2026-12-24): uvcd paints them (`mask.c`, `cover_frame` in
  `capture_v4l2.c`) before the encoders, snapshots and detection see a
  frame**; only auto exposure sees the scene, so the picture is right when
  they go. The zones are kept in the state file (`MASKS`) and are there from
  the first frame after a restart. What cannot be done exactly hides more:
  a frame that cannot be covered is dropped, zones that do not parse or fit
  mask the whole picture. The whole picture masked, both streams encode a
  buffer painted once.
- Cost on the camera (2026-12-24, `test/test_capture_v4l2.c`, share of the
  CPU for capture alone): 5% without zones, 9% with all of the picture
  masked, 30% with a third of it. That third took 95% and brought the main
  stream to 8 fps while the frame buffers were mapped uncached (10 MB/s):
  the ISP's main queue and the encoders' input queues are write-combined
  since (`DMA_ATTR_WRITE_COMBINE`, kernel patches 0012 and 0013). The low
  stream's cached ISP buffers are painted for raw frames and copied to an
  uncached one for the encoder: videobuf2's dma-bufs do not write the cache
  back.

## Decisions

- **Decision (2026-11-09): tag timestamps count from each connection's first
  frame, and onClockSync carries `streamClockBase`,** as on the G5. October's
  shared timeline (frames dated by capture time since boot on every channel
  and across reconnects) stays, in the ticks.
- **Decision (2026-11-10): uvcd sends the Opus track by default** (`AUDIO=2`
  in uvcd.conf; `AUDIO=1` is AAC only, and then `audioCodecs` lists only
  `aac`: with `opus` listed and no usable track, clients asked for Opus and
  got no audio). libopus 1.5.2, fixed point, -O3, CELT only, complexity 0,
  32 kbit/s: 3.0% of the CPU (`uvc/test/test_opus.c` on the camera; 4.6% at
  -O2 and complexity 2; a lower bit rate saves little, 12 kbit/s a fifth;
  the float build is slower; with SILK allowed it is 18% at complexity 0 and
  47% at 2). uvcd as a whole went from about 19% to about 23%.
- **Keyframes on request** (2026-10-29): uvcd asks the encoder for an IDR on
  Protect's type-1 message and when a connection starts (55-73 ms, 28-45 ms).
- Video is held until 100 ms after its capture, so that the microphone's
  frames for that time are encoded and both tracks leave in timestamp order.

## How to look at it again

- **Protect's media server** logs to `/srv/ms/logs/ms.00.log` and
  `ms.err.00.log` on the NVR. It names streams `<MAC>_0` (high), `_1`, `_2`.
  Useful lines: `AudioStreamCapabilitiesChanged` (what it made of each audio
  track), `OutNetUBNTStream::GetInstance ... audioCodecType=` (what a mobile
  client asked for), `FeedData` errors (clocks).
- **A camera's stream**: `tcpdump -i br0 -s0 -w f.pcap "host <camera> and tcp
  port 7550"` on the NVR. `uvc/tools/tcpstreams.py` lists and extracts the
  connections, `uvc/tools/flvscan.py` reads one from mid-stream. A real
  camera's connections stay open; restart it from Protect to see a start.
- **The media server's code**: `/usr/bin/ms` (aarch64, stripped) in Ghidra;
  `uvc/tools/ghidra/DecompileByString.java` decompiles the functions that
  reference a message.
- **The Android app**: `adb logcat` (its decoders and AudioTrack; four
  underruns at the start of playback are normal, a G5 shows them too),
  `adb shell screenrecord` for a switch.
- Protect's database (`psql -p 5433 -d unifi-protect`, as postgres, on the
  NVR) has what it stored of a camera's `featureFlags`.
- `make -C uvc test` covers the tick rule, the Opus track, the probe parser,
  timeline joins and reconnects, and the video payloads against ffmpeg.
- The captures of 2026-11-09, the media server and its Ghidra project are in
  the ignored `uvc/build/av-debug/2026-11-09-mobile-audio/` (NOTES.md there).

## Open

- uvcd with all of this and kernel patch 0016 are in the image flashed on
  the test camera on 2026-11-10 (17:29 UTC and three times after; before
  that uvcd ran from `/sdcard/uvc/uvcd`, and the patch had been loaded once
  by hand).
- A longer run on the iPhone: its audio died once in several tries before the
  Opus track, and has not been watched for long since.
- Only `andd` probes were seen being answered on the wire; no `iosd` probe
  arrived in the 12 s looked at.
- The TCP flow between the camera (port 2058) and 64.6.119.138 seen in a
  capture on the NVR was not a connection (2026-11-10): one VLAN-tagged
  copy of a stream packet on the switch's own interface (`tcpdump -i any`),
  read four bytes off. The camera's connections are its three streams and
  the control channel to the NVR, and SSH.
- Protect showed "Last Motion: 11 Days Ago" for this camera on 2026-11-09:
  the detector was off (`DETECT_MODEL=`), and until that day Protect dated
  the camera's frames days in the past. The detector is on again since
  2026-11-10 and sends its events (`kernel-modern.md`, Object detector), and
  the app shows its detections (user, 2026-11-10).
