# A modern kernel for the Wyze Cam v2 (2026-10-27)

Linux 6.18 LTS for the Ingenic T20, built from source by `uvc/kernel/build.sh`,
with a root filesystem on flash instead of OpenMiko's initramfs. It boots on a
Wyze Cam v2 from flash, with WiFi, SSH and the SD card (2026-10-27, with a
serial console; see [Bring-up on hardware](#bring-up-on-hardware)). Our sensor
and ISP drivers deliver 1080p colour frames at 25 fps, the VPU drivers encode
them to H.264 and JPEG, and uvcd streams them to Protect (2026-10-28). Read
[Hardware test plan](#hardware-test-plan) before flashing anything.

## Status

| Piece | Source | Status |
|---|---|---|
| Kernel, MIPS32r1, T20 machine | Linux v6.18.59 + patches 0001-0006 | runs |
| Clocks (CGU) | ours, `t20-cgu.c` (patch 0007) | runs |
| Interrupts (INTC) | mainline `irq-ingenic` (jz4780) | runs |
| Timers | mainline `ingenic-sysost` (OST) and `ingenic-timer` (TCU) | runs: OST is the clocksource (24 MHz, BogoMIPS 858), TCU registered too |
| UART console (ttyS1) | mainline `8250_ingenic` | runs |
| Pins, GPIO, LEDs, `/sys/class/gpio` | mainline `pinctrl-ingenic` + T20 (patch 0008) | runs: IR cut filter (GPIO 25/26) and IR LEDs (GPIO 49) checked from frames; the status LEDs by eye on the second camera (2026-11-10) |
| SPI NOR flash, partitions | gtxaspec's `spi-ingenic-sfc` (0005, 0009), mainline spi-nor + 32 KiB erase (0010) | runs: reads, `flashcp` writes, JFFS2 config |
| SD card (MSC0) | mainline `jz4740_mmc`, DMA through the PDMA (`dma-jz4780`, built in) | runs: 16 MB/s reads (one 8 GB card read only zeros; see below) |
| Watchdog | mainline `jz4740_wdt` | runs: `/dev/watchdog`, an unfed watchdog resets the SoC |
| I2C (sensor bus) | mainline `i2c-jz4780` | runs |
| WiFi, RTL8189FS on MSC1 | jwrdegoede/rtl8189ES_linux (out of tree), cfg80211 module; SDIO transfers by DMA | runs: WPA, DHCP, SSH; with both streams going out, the kernel's share of the CPU went from 31% (PIO) to 11% (DMA) |
| Squashfs root on mtdblock2 | `image/build.sh`, `image/flash.sh` | runs; installed over SSH |
| Sensor JX-F22/JX-F23 | ours, `jxf2x` (patch 0011; register tables from Ingenic's GPL sensor drivers) | runs (JX-F22): 1080p, exposure, gain, mirror and flip controls |
| ISP | ours, `t20-isp` (patch 0012), from [`t20-isp-hardware.md`](t20-isp-hardware.md) | runs: 1920x1080 NV12 at 24.6 fps in colour: black level, auto white balance, colour matrix, tone curve, noise reduction, sharpening, brightness/contrast/saturation |
| JPEG encoder (VPU) | ours, `t20-vpu` (patch 0013; the VPU sequence and Huffman table from Ingenic's GPL X1000/T31 drivers) | runs: 1080p NV12 to JPEG in 10.7 ms, from a file or an ISP frame as a dma-buf |
| H.264 encoder (VPU) | ours, `t20-vpu` (patch 0013; register names from Ingenic's GPL Helix encoder, the T20's values in [`t20-isp-hardware.md`](t20-isp-hardware.md)) | runs: 1080p Main profile, CABAC, I and P frames, 16 ms a frame in the VPU, constant QP or bit rate; streams pass strict ffmpeg decoding |
| Audio | mainline `jz4740-i2s` (T20 variant) and `dma-jz4780`, our `t20-codec` (patches 0014, 0015; sequences from Ingenic's GPL OSS driver) | runs: the microphone at 8-96 kHz through `/dev/dsp` (OSS emulation) or ALSA; `audiorec` records it; uvcd high-passes and amplifies it in software. Written, builds, not run (2026-11-10): the speaker (the DAC, the amplifier's GPIO; `audioplay`) |
| uvcd | `src/capture_v4l2.c` (the libimp backend for the 3.10 kernel went on 2026-11-10) | runs: both H.264 streams to Protect, snapshots, object detection, auto exposure, the exposure figure for day/night; `test/test_capture_v4l2.c` (on the camera, uvcd stopped) checks streams, snapshots, raw frames, flip and mirror restarts and start/stop cycles |

**Decision (2026-11-10): this kernel is the only one the repo builds for.**
uvcd's libimp backend, the shims that linked Ingenic's closed library, the
vendor-kernel image scripts (the JFFS2 root with OpenMiko's kernel) and
the 3.10 branches of the init scripts are gone; uvcd is 523 KB smaller. Everything ran on this kernel for two weeks,
and nothing tested the other path any more. The tag `vendor-kernel` is the
last commit run on OpenMiko's kernel; a `demo.bin` built there (kept as
`deploy/recovery-vendor-kernel-demo.bin`, ignored, and on the test camera's
SD card) is the proven recovery image. This kernel's `demo.bin` installs
with the setup button too (2026-11-10, and again in December 2026).
`image/flash.sh` still works from a camera running the vendor-kernel image.
The scripts lost their `-modern` suffix the same day: `image/build.sh` and
`image/flash.sh` are this kernel's, and the image is in `build/image/`.

**Decision (2026-11-10): the root filesystem is built from source, all of
it.** Until then busybox (1.24, 2016), uClibc, wpa_supplicant 2.5 with
OpenSSL 1.0 and libnl, and the `/etc` skeleton came out of OpenMiko's
`demo.bin`, 6.5 MB of binaries from 2023 nobody here could rebuild, and
with them an `/etc/shadow` holding OpenMiko's root password hash, which
dropbear reads before `/etc/passwd`. Now: busybox 1.37.0 and wpa_supplicant
2.11 with libnl-tiny, static against musl like dropbear and uvcd
(`tools/build-busybox.sh`, `tools/build-wpa-supplicant.sh`), 2.5 MB; our
own `/etc` files and DHCP script in `image/rootfs`; `demo-bin.py` writes
the bootloader's header itself. The build needs no OpenMiko download, and
the root image went from 5.06 to 3.96 MB (121 of 274 blocks).

- wpa_supplicant uses its internal crypto: WPA and WPA2 personal. WPA3
  (SAE) needs an external crypto library and is out; a mixed WPA2/WPA3
  network connects as WPA2. It logs to the system log (`-s`).
- busybox is its defconfig, static, less servers, less what needs SysV IPC
  (`logread`: the log is `/tmp/messages`), plus the flash tools. Its
  syslogd is built without remote logging: with it, 1.37.0 logs nothing
  locally (`syslogd_init` sets the flag in `option_mask32` and returns the
  copy made before).
- `/etc/passwd` has root locked until the settings bring a password
  (`deploy.sh passwd`); there is no shadow file. `mdev` is not run: the
  kernel's devtmpfs makes the nodes. The clock is UTC (musl does not read
  `/etc/TZ`).
- Checked before flashing by unpacking the new root into RAM on the camera
  and switching the running WiFi to the new wpa_supplicant and DHCP script
  from a chroot, with a fallback: that caught a build without passphrase
  support.

## Where this stopped

On branch `main` (`kernel-modern` until 2026-11-10), with one camera on the
new kernel and a serial console attached:

- Runs on the camera: hardware test steps 1, 2, 4, 5, 6 and 7 (boot, flash and
  config, SD card, WiFi and SSH, the watchdog, the camera with `v4l2grab`,
  the microphone; listening in Protect still to do),
  and `flash.sh` from both kernels. S50camera loads the camera drivers
  at boot.
- Open from bring-up: the 8 GB card that read only zeros; of step 3, only the
  status LEDs (the IR cut filter and IR LEDs were checked from frames on
  2026-10-28: at fixed exposure the filter out raised the mean luma from 104
  to 133 with the magenta cast of IR, the IR LEDs to 208, and the filter back
  in returned it to 110).
- Done since (2026-10-28): colour (white balance with AWB, colour matrix,
  gamma, noise reduction), the DS2 stream, mirror and flip, and the VPU's JPEG
  and H.264 encoders (`t20-vpu`, one driver, a video node each; tests
  `v4l2jpeg` and `v4l2h264`, which also feed ISP frames as dma-bufs).
- Temporal noise reduction (Temper) runs since 2026-10-28, from the camera
  memory, which is now a CMA area (below). Iridix (local tone mapping) runs
  since 2026-10-28 as Protect's WDR (below). Not started: ISP shading, which
  needs a flat-field calibration of the lens (a white target in front of
  the camera).
  **Decision (2026-10-28): Temper's frame buffer stays GEN32 (8.3 MB), not
  RAW16 (4.1 MB):** RAW16 removed only 30-75% of the noise GEN32 removes at
  full gain ([`t20-isp-hardware.md`](t20-isp-hardware.md)), night pictures
  are where that matters, and the memory is not short (about 45 MB free
  with uvcd streaming). Turned round on 2026-11-25: GEN32 gave the
  [frames shifted sideways](#frames-shifted-sideways).
- uvcd streams on this kernel (2026-10-28) through `src/capture_v4l2.c`
  (below), not through a libimp of our own as first planned.
- Audio (2026-10-28): the microphone in the kernel (patches 0014, 0015) and in
  uvcd's streams (AAC-LC); the speaker is not driven yet. The first version
  was silent in Protect: the audio clock ran 1.2x fast (the CGU read the
  I2SCDR PLL select as the X1000's) and the signal was 30 dB too low (the
  codec's gain controls do nothing). Both fixed; see Audio gain below.
- Speaker (2026-11-10): playback in `t20-codec` (patch 0014), the amplifier's
  GPIO in the device tree, `audioplay` to test it; heard on the second
  camera, whose speaker is connected ([Speaker](#speaker)). Talkback from
  Protect's web app plays ([Talkback](#talkback)); from the iOS app no audio
  reaches the camera yet.
- A second camera (2026-11-10, `wyze-D5FE`, on stock firmware until then)
  was installed with `demo.bin` and the setup button, set up from the card
  (`make-sdcard.sh`) and adopted. Found on it and fixed: busybox's small
  `modprobe` loads a module before what it needs and fills the kernel log
  with "Unknown symbol" (the full one is built now); dropbear with `-R`
  made an ED25519 host key in RAM at every boot beside the saved ECDSA one
  (now only the saved one). It boots and streams without an SD card. After
  a power cut Protect refuses the high and low streams for about 90 s
  ("already published; rejecting duplicate inbound publisher"), until it
  drops the connections from before; uvcd retries every 8 s. The status
  LEDs are right by eye: blue connected, yellow not, and off with
  Protect's status light switch, which shows since uvcd reports
  `ledStatus`.
- Snapshots (2026-10-28) take 40-60 ms, from 86-116 ms: the JPEG buffer is
  now cached (Snapshot buffers, below).
- Left on the test camera (2026-10-28): `/sdcard/nightlog.sh` appends the
  exposure figure, gain and day/night state to `/sdcard/nightlog.txt` every
  minute, for the night test below; stop it and delete both when done. It
  was restarted by hand after the 23:21 reboot (a `---` line in the log
  marks it); a reboot stops it. The image flashed then (the trimmed kernel,
  [Kernel size](#kernel-size)) has the audio limiter. It was started again
  after the flash of 2026-11-10.
- Flashed 2026-11-10 17:29 UTC and kept: the image with kernel patch 0016
  and the uvcd of that day (the stream Protect's mobile apps play,
  [`protect-streaming.md`](protect-streaming.md), and the detector's own
  layers). uvcd runs from flash again (`/rom/uvc/uvcd`); the test builds
  and benchmarks on the SD card are deleted. Checked before keeping: WiFi
  and SSH, the SD card, a write to /config, the video nodes, `/dev/dsp`,
  the watchdog, all three streams to Protect, detections at 0.68 s a pass,
  and no `GetFPS invalid` or `FeedData` lines in Protect's media server
  log. Flashed again at 19:39 UTC with uvcd's own malloc
  ([Memory allocator](#memory-allocator)) and temporal noise reduction on:
  in the 7 minutes after, with a movie in view and 79 snapshot uploads,
  every minute 1500 or 1501 frames on each stream and no warnings, but the
  picture broke ([Temporal noise reduction](#temporal-noise-reduction)).
  Flashed a third time with it off, and a fourth time at 23:47 UTC (kernel
  build #31) with the cause fixed in the sensor and ISP drivers and it on.
- Protect's mobile apps (2026-11-10): they played clicks for audio and
  waited seconds after a switch to the camera; uvcd's stream now follows a
  UniFi camera's (64-bit clock ticks, an Opus track, answers to latency
  probes), in [`protect-streaming.md`](protect-streaming.md).
- The object detector is back on on the test camera (2026-11-10) and takes
  0.7 s a pass instead of 1.4 s, with convolution layers of uvcd's own
  ([Object detector](#object-detector)); Protect's app shows its
  detections.
- The streams stalled for 0.3 to 5 s whenever the detector was preempted
  inside malloc (2026-11-10): zig's libc malloc spins. uvcd has its own now
  ([Memory allocator](#memory-allocator)).
- Night mode met a dark room on the second camera (2026-11-10) and did
  not switch; see [Night mode](#night-mode). It does now. Not yet watched
  over a whole night.
- Next: shading (needs a flat field), and in talkback: the iOS app
  (it works once the camera reports `aec`, 2026-11-11), a click when a talk starts, and 0.2 to 0.4 s
  skipped at the start of the test sender's tones. The picture: flat and
  weak in colour in lamp light (the user set brightness 45, contrast 60),
  hot pixels in the dark ([Night mode](#night-mode)).
- Needs someone at the camera or in Protect: the 8 GB card, the way back
  to OpenMiko with `demo.bin`, and the white target for shading.

## Sources

All pinned in `uvc/kernel/build.sh`:

- **Linux v6.18.59** (latest 6.18 LTS on 2026-10-27), from the GitHub mirror of
  the stable tree (`gregkh/linux`), checked against commit
  `1253a6aa5d104312bf0992afacc15220ae35bdf9`. kernel.org itself is not reachable from
  the build environment used here.
- **Toolchain**: gcc 13.3 and binutils 2.42 for `mipsel-linux-gnu`, Ubuntu 24.04's
  cross packages, by URL and sha256. They run on any x86_64 glibc host that has
  libmpc/libmpfr/libisl (Ubuntu and Debian do with gcc installed).
- **Patches** `uvc/kernel/patches/`, applied with `git apply`:
  - 0001-0005 from gtxaspec's `thingino-linux` branch `ingenic-7.1-rc1`
    (T31 on mainline): pinctrl and machine plumbing, the SFC (SPI flash
    controller) driver from Zhou Yanjie's series ported to spi-mem, an MMC clock
    fix. They apply to 6.18 unchanged. The T31 clock driver, Ethernet, USB and
    the T31 device tree are not taken.
  - 0006-0010 ours: T20 machine and the `T20_WYZE_CAM_V2` board option; the T20
    CGU driver; T20 pinctrl; the SFC's T20 compatible; a spi-nor option to erase
    in 32 KiB blocks.
- **Device tree** `uvc/kernel/dts/t20.dtsi`, `wyze-cam-v2.dts`, copied into the
  tree and linked into the kernel.
- **RTL8189FS**: `jwrdegoede/rtl8189ES_linux` branch `rtl8189fs`, commit
  `13bbdbc` (2026-09-11; it follows kernels up to 7.3). Built without its
  debug messages, `/proc` files and bridge MAC cloning; the kernel symbols it
  imports are listed in `uvc/kernel/8189fs.syms` ([Kernel size](#kernel-size)).
- **Hardware reference**: Ingenic's 3.10.14 tree as shipped in OpenMiko
  (`openmiko/openmiko`, `kernel_sources/kernel-3.10.14.tar.xz`, with its
  `patches/kernel/`), which is the tree the camera runs today. The board is the
  vendor "bull" board (`soc-t20/chip-t20/isvp/bull/board.h`), the same name the
  camera reports as its system type. Also Thingino's `gtxaspec/thingino-linux`
  branch `T20-3.12.0`.

## What was ported, and from where

**Clocks** (`drivers/clk/ingenic/t20-cgu.c`). Register layout from the vendor
`soc-t20/common/clk/`: CPCCR dividers and muxes (same bit positions as the T31),
the CGU dividers (`ce_busy_stop` 27 gives CE/busy/stop bits 29/28/27; MSC dividers
count in 2s), the source selectors (MSC and SSI muxes are 1 bit at 31, DDR/VPU/ISP/CIM
2 bits at 30), and the gates in CLKGR0/CLKGR1. The PLLs are read only, with both
output dividers and the fractional part as the vendor `pll_get_rate` reads them;
nothing changes a PLL. Every clock is also registered under its vendor name
(`isp`, `cgu_isp`, `csi`, `cgu_vpu`, ...), so drivers ported from the vendor tree
that call `clk_get(dev, "isp")` work unchanged.

**Pins** (`pinctrl-ingenic.c`). Four ports 0x100 apart with the JZ4770-style
INT/MSK/PAT1/PAT0 registers, written directly (the vendor driver does not use
the shadow registers). The pull register is at 0x60 and setting a bit enables
the pull (vendor `gpio.c`: `PXPENS` on release, `PXPENC` "disable pull as
default"); the device tree sets no pulls, so this path is unused for now. Groups
from the vendor `platform.h`: UART0/1, I2C0/1, MSC0 (PB0-5), MSC1 (PC2-7), SFC
(PA23, 24, 27, 28; quad adds PA25/26), SSI0, CIM MCLK (PA15), DMIC, PWM0-3. GPIO
numbers stay as today (port × 32 + pin): `/sys/class/gpio` users (uvcd's IR cut
25/26, IR LEDs 49, S50camera's USB power 47) are unchanged.

**Timers**. The T20's system OST at 0x12000000 has the X1000's registers (vendor
`timer_sys_ost.c`), so mainline `ingenic-sysost` drives it; its interrupt is CPU
IP4 (vendor `irq.c` dispatches IP4 to the OST). The TCU (watchdog, PWM, a second
clock event) uses the mainline X1000 TCU code.

**Flash**. The SFC registers match the X1000's (vendor `jz_sfc.h` against the
driver), so the T20 uses the X1000 data. Single-bit SPI as OpenMiko's kernel
(no `CONFIG_SPI_QUAD` there), clock as U-Boot left it. Partitions are in the
device tree with the same layout and names as today (`boot` read-only, `kernel`,
`root`, `config`, `para`, `flag`), so `/dev/mtdblock2` is still the root partition.
Erase blocks are 32 KiB as with the vendor kernel (patch 0010); mainline would
pick the largest erase size (64 KiB), and the config partition's JFFS2 image,
made with 32 KiB blocks, would not read cleanly.

**SD card and WiFi**. Both MSC controllers with the mainline JZ4740 driver,
in PIO mode: the PDMA controller is not described yet. SD card detect is polled
(`broken-cd`); the vendor board file has PB27, not confirmed on this camera.
WiFi power is PB30 (GPIO 62), high for on, as an `mmc-pwrseq-simple` reset
line. This camera's U-Boot names it `wifi_enable_gpio` in its boot log. The
vendor `board.h` has WL_REG_EN on PC16 (GPIO 80), which is not this board's.

**LEDs**. `led_blue` GPIO 39 and `led_yellow` GPIO 38, active low, from OpenMiko's
`linux-led.patch`, so `/sys/class/leds/led_blue` and `led_yellow` exist as uvcd and
S01system expect.

**Memory**. 0x6000000 to 0x8000000 (today's `ispmem` and `rmem`) is a CMA
area for the camera's frame buffers (`reusable` in the device tree), used
by the ISP and VPU drivers through the DMA API. A plain reserved pool
(`no-map`, the first version) rounds every allocation up to a power of two
(4 MB for a 3 MB 1080p frame) and filled up with the streams alone; CMA
allocates to the page, so Temper's 8.3 MB frame buffer fits too (uvcd
running: 30.6 of 32 MB used; the buffer is 4.1 MB since 2026-11-25), and
Linux uses the free part for movable
pages. CMA costs 37 KB of kernel.

## Boot with the vendor U-Boot

- `bootcmd` is `sf probe; sf read 0x80600000 0x40000 0x280000; bootm 0x80600000`.
  `build.sh` makes a legacy uImage, LZMA, load address 0x80100000 and entry at
  `kernel_entry`, as mainline's own `uImage.lzma` target does. OpenMiko's kernel
  is booted the same way (`uImage.lzma`), so this U-Boot has LZMA; gzip would not
  fit (2.3 MB).
- The unpacked kernel must end below 0x80600000, where U-Boot put the uImage:
  5 MiB at most. `build.sh` fails above that. This is why cfg80211 and the
  media and sound drivers are modules, the log buffer is 16 KB and exported
  symbols no module uses are dropped ([Kernel size](#kernel-size)).
- The device tree is linked into the kernel (`CONFIG_BUILTIN_DTB`): this U-Boot
  passes argc/argv, not a DTB, so mainline's generic MIPS code takes the built-in
  one. The kernel command line comes from the device tree
  (`CONFIG_MIPS_CMDLINE_FROM_DTB`) and U-Boot's arguments (`mem=`, `ispmem=`,
  `rmem=`, `mtdparts=`) are ignored, as with OpenMiko's kernel, which has its
  command line built in with `CMDLINE_OVERRIDE`:
  `console=ttyS1,115200n8 earlycon root=/dev/mtdblock2 rootfstype=squashfs ro panic=10`.

## Sizes

| | Today (OpenMiko 3.10.14) | Linux 6.18 |
|---|---|---|
| uImage | (in a 2048 KiB partition, with the initramfs) | 1,517,584 bytes of 2,097,152 (72 %) |
| Unpacked image | | 4,451,564 bytes of 5,242,880 (791 KB left; 2026-10-28, trimmed, with the encoders, audio, CMA) |
| Kernel code | 3877k | 3291k |
| Data | 1205k | 191k rwdata, 688k rodata, 68k bss |
| Init, freed after boot | | 172k |
| Modules loaded for WiFi | 8189fs (cfg80211 built in) | cfg80211 328k, 8189fs 992k (a 1.47 MB file, stripped), firmware_class |
| Root filesystem | `rootfs.tar.xz` unpacked into RAM (zram) on every boot | squashfs read from flash, page cache only (5,111,808 bytes, 156 of 274 blocks) |
| Free at boot | | 91,620K of 131,072K with the camera memory a reserved pool; with it a CMA area, 125,612K total and 73 MB available while uvcd streams |

Kernel figures as the kernel prints them at boot on the camera ("Memory: ...
kernel code, rwdata, rodata, init, bss"), with the media core built in and the
camera drivers as modules; module sizes as `lsmod` shows them. The resident
kernel is smaller than today's even with cfg80211 a module, and there is no
IPv6. The large saving is the root filesystem, which no longer sits in RAM.

### Kernel size

**Decision (2026-10-28): exported symbols no module uses are dropped, and
the WiFi driver is built without its debug code; KALLSYMS and the debugging
interfaces stay.** Before this the unpacked kernel was 27 KB below U-Boot's
5 MiB limit. Measured on the camera's build:

| Change | Saved |
|---|---|
| `TRIM_UNUSED_KSYMS`, with `kernel/8189fs.syms` | about 550 KB of kernel: 934 symbols stay exported of about 3,500 |
| Small options: `ETHTOOL_NETLINK`, `CFG80211_WEXT`, `LEGACY_PTYS`, `SYSVIPC`, `IKCONFIG`, the XZ branch converters, `SQUASHFS_ZLIB`, `JFFS2_FS_WRITEBUFFER`, the 8250's DMA and variants, the heartbeat LED trigger | about 210 KB of kernel together |
| 8189fs without `RTW_DEBUG`, `PROC_DEBUG`, `BR_EXT` | 454 KB of resident module code (1,290,895 to 836,475 bytes of text), 815 KB of flash |
| No IPv6 | the 368 KB module (555 KB with its allocations), 568 KB of flash |

All together: vmlinux.bin 5,215,064 to 4,451,564 bytes, the uImage 1,771,480
to 1,517,584, and 744 KB more MemTotal. Booted on the camera with WiFi,
SSH, the SD card and a write to `/config`; uvcd connected to Protect and
started both streams and the microphone's.

- The trim keeps what in-tree modules import, so only the out-of-tree
  8189fs needs a list. It is the driver's imports with its debug code on
  (177 symbols, 16 more than the build uses), so a debug build loads on the
  same kernel. A symbol missing from it fails `build.sh` (modpost: undefined),
  not the camera. Another out-of-tree module needs its imports added and a
  new kernel.
- IPv6 went because nothing uses it: uvcd connects to Protect and joins
  the discovery multicast over IPv4 only (`util.c`, `discovery.c`), and
  udhcpc and ntpd are IPv4.
- SysV IPC went: only the closed libimp used it, on 3.10. syslogd runs
  without `-C`, and musl's `sem_open` maps a file in `/dev/shm`.
- Kept: `KALLSYMS` (about 390 KB). Without it MIPS does not unwind a call
  trace: `show_backtrace()` always takes the raw path
  (`arch/mips/include/asm/stacktrace.h`, `raw_show_trace` is 1), which
  prints every text address found on the stack, and System.map cannot
  name module addresses. Worth dropping once the camera drivers settle.
  Also kept, for debugging: `DEVMEM` (`devmem` on ISP registers),
  `I2C_CHARDEV`, `SERIAL_EARLYCON` and the 16 KB log.
- Not done: AP mode and Wi-Fi Direct in 8189fs (`rtw_ap.o` and
  `rtw_p2p.o`, about 80 KB of code), which `include/autoconf.h` defines,
  so a patch to the driver; and `EPOLL`, `FILE_LOCKING` and similar (40 KB),
  which need every binary we did not build checked first.
- 8189fs stays a module. Built in it would not save RAM (it is always
  loaded), would need cfg80211 built in too (about 1.2 MB with it, more than
  the room left), and every driver change would need a new kernel.

## Root filesystem without the initramfs

Proposal, implemented in the image scripts:

- **Root**: a read-only squashfs (xz, 128 KiB blocks) on mtdblock2, mounted by the
  kernel as `/`: busybox, dropbear, wpa_supplicant, our `/etc` and init
  scripts, the kernel's modules under `/lib/modules/6.18.59` and uvcd with
  its model under `/rom/uvc`, where `uvcd-run` looks
  (`image/build-rootfs.py`). For `demo.bin` the image must fit the 274
  blocks that file format carries (8.6 MiB).
- **Writable storage**: settings stay where they are, the JFFS2 config partition
  (mtdblock3) on `/config`, read by S10config as today, so an existing camera keeps
  its WiFi settings, hostname and keys. `/etc`, `/root` and `/var` (if it is a
  directory) get a writable layer in RAM (`S00rootfs`, overlayfs on tmpfs),
  because S10config installs `/config/overlay` over them (`/etc/dropbear`,
  `/root/.ssh/authorized_keys`) and S20wifi edits `wpa_supplicant.conf`. The SD card stays optional (`/sdcard/config` imports, a
  development uvcd). Nothing else writes to flash.
- **Install**: `image/build.sh` builds `uImage`, `root.sqfs` and a
  `demo.bin` carrying both (`demo-bin.py` takes our uImage as a fourth argument).
  `image/flash.sh` writes both partitions over ssh: it saves both first,
  writes root then kernel with `flashcp`, reads both back, and writes the saved
  copies back if anything does not match. It works from OpenMiko's kernel (root
  in RAM) and from ours (it then runs from busybox copied to `/tmp` and reboots
  through sysrq at once, since it rewrote the filesystem it runs from).
- The init scripts are for this kernel only since 2026-11-10 (they told the
  two apart by `uname -r` before): S20wifi and S50camera load the drivers
  with `modprobe`.

`build-rootfs.py` drops the base image's 3.10 modules, `driver/` and the
vendor ISP's sensor files (`etc/sensor`). Empty directories from the
overlays are kept: `/config` and `/sdcard` are mount points on a read-only
root.

## Camera stack

**Decision (owner, 2026-10-27): mainline-style kernel drivers, clean-room code.**
The camera hardware gets V4L2 drivers in the kernel, like other SoCs' camera
pipelines in mainline (the closest model is ARM's Mali-C55, a later ISP of the
same Apical family). No code is taken from open-tx-isp (GPLv3), OpenIMP (mostly
unlicensed) or the unlicensed parts of Ingenic's SDK; they serve as
documentation, and what is used from them is recorded as hardware facts in
[`t20-isp-hardware.md`](t20-isp-hardware.md). Ingenic's GPL-2.0+ sources (the
sensor drivers, the 3.10 kernel) can be used directly. On top, uvcd's
capture backend is `src/capture_v4l2.c`, over these V4L2 drivers. A libimp
of our own (the plan below) was not needed: uvcd's interface to the camera
is six functions, libimp's is 44 with the vendor's structure layouts. The
closed libimp and its shims went on 2026-11-10 with the 3.10 kernel's image.

| Piece | Kernel | Userspace (our libimp) | Status |
|---|---|---|---|
| Sensor JX-F22/JX-F23 | `jxf2x` (patch 0011): V4L2 subdevice, exposure, analog gain, frame length; both sensors, told apart by chip ID | `IMP_ISP_AddSensor`, `EnableSensor`; exposure and gain from our AE | runs (JX-F22) |
| ISP | `t20-isp` (patch 0012): VIC + ISP core, NV12 out of DS1 at sensor size, one video node | FrameSource channels | runs: 25 fps |
| Auto exposure, white balance | AWB in the driver (grey world from the ISP's global R/G, B/G statistics, every frame); white balance, brightness, contrast, saturation and noise reduction as V4L2 controls | our AE from the frames | runs: AWB in `t20-isp`, AE on frame luma in uvcd (`src/capture_v4l2.c`) and `capture/v4l2grab.c` |
| Image tuning (gamma, noise reduction, shading, sharpness) | fixed in the driver: sRGB gamma, a generic colour matrix, Sinter with a flat noise profile | `IMP_ISP_Tuning_*` | gamma, colour, Sinter, sharpening, Temper, Iridix run; shading not started |
| Second stream | DS2 path: a second video node (`t20-isp-sub`, `/dev/video1`) scaled to any even size, 640x360 by default | detector channel | runs, alone or with the main stream |
| H.264 encoder | `t20-vpu` (patch 0013), node `t20-h264`: V4L2 stateful encoder, NV12 in (MMAP or dma-buf), Annex B out (SPS and PPS before every IDR frame); controls GOP size, force key frame, frame rate control with bit rate and min/max QP (or I/P QP), frame rate by `S_PARM`. The VPU does motion search, mode decision, transform and CABAC; the driver writes the headers and runs the rate control | `IMP_Encoder_*` | runs (`v4l2h264`): 1080p at the ISP's 25 fps, 16 ms a frame in the VPU; PSNR 43 dB on a synthetic pan; 1-8 Mbit/s held within 2% |
| JPEG | `t20-vpu` (patch 0013), node `t20-jpeg`: V4L2 mem2mem, NV12 in (MMAP or dma-buf), JFIF out, `V4L2_CID_JPEG_COMPRESSION_QUALITY` | snapshot channel | runs (`v4l2jpeg`), also while H.264 encodes (the jobs take turns); uvcd's snapshots take 40-60 ms (below) |
| Audio | ALSA: the AIC (mainline `jz4740-i2s`, a T20 variant), PDMA (`dma-jz4780` as the X1830's), our internal codec driver `t20-codec` (patch 0014), `simple-audio-card`; the codec is the I2S master on the AIC's 256 fs system clock; its one ADC is the right channel | uvcd's `src/audio.c`: `/dev/dsp` at 16 kHz, AAC-LC 32 kbit/s (vo-aacenc), into the streams' audio track in place of silence | microphone runs (`audiorec`, `test/test_audio.c`; uvcd streams it, gain from Protect's microphone volume); speaker written, not run: mono playback through the DAC, `simple-audio-amplifier` on PB31 (`audioplay`); talkback in uvcd written, not run ([Talkback](#talkback)) |

What `t20-isp` does today: VIC set up for the 10-bit parallel bus, the ISP core's
geometry and Bayer order, every block that needs a memory table bypassed (white
balance, demosaic, colour matrix and the DS1 colour space converter at their reset
values: gains 1.0, identity matrix, BT.601), the DS1 Y and UV writers in NV12 from
32 MB of reserved memory, frames completed on the DS1 output-end interrupt
(source 50, the one source number the SDK shows). No crop, scaling, mirroring,
statistics or tuning. Unknowns are listed in `t20-isp-hardware.md`.

### Audio gain

**Decision (2026-10-28): the microphone's gain is applied in software, in
uvcd, not in the codec.** The internal codec's PGA (CACR2) and the AGC-like
registers at 0x100-0x130 change nothing on the T20 (measured,
[`t20-isp-hardware.md`](t20-isp-hardware.md)); only the +20 dB boost and the
ALC bits do, and the kernel sets both. That leaves the ADC's output about 30
dB below a usable level, with a DC offset and room rumble below 100 Hz far
above the rest. The vendor's stack does the same in libimp (`IMP_AI_SetVol`).
So `t20-codec` keeps the vendor's fixed settings (its "Mic Capture Volume"
control stays, as the vendor's register, but changes nothing measurable), and
`src/audio.c` filters and amplifies:

- a 4th-order Butterworth high-pass at 120 Hz (two biquads, float), against
  the DC offset and the rumble, which the gain would otherwise bring near
  full scale;
- then a gain linear in dB from Protect's microphone volume
  (`ChangeVideoSettings` `audio.volume`, 0-100, default 100): 0 is silence,
  100 is +30 dB;
- then a peak limiter at -3 dBFS (instant attack, 100 ms release), so a
  loud sound near the camera is turned down instead of clipping (added
  2026-10-28: a -20 dBFS burst at +30 dB came out at -3 dBFS peak with no
  clipped samples, and quiet sound after it at its level again).

At volume 100 a quiet room comes out at -46 dBFS RMS (peaks -21 dBFS), so
background sound is audible and a loud sound has about 20 dB before it
reaches the limiter. An automatic gain control in software, if needed,
would go in the same place.

### Speaker

Playback in `t20-codec` (2026-11-10; heard on the second camera, a tone
from `audioplay` at the right pitch and length while uvcd held the
microphone). The
DAC's sequence is the vendor's `codec_set_speaker`
([`t20-isp-hardware.md`](t20-isp-hardware.md)). The stream is 16-bit mono:
the AIC sends each sample in both I2S channels (its mono-to-stereo bit, as
the vendor plays), so it does not matter which channel the one DAC takes.
The AIC's output channel count (AICCR bits 26:24) must say one as well: it
is two after reset and mainline's driver leaves it, and the AIC then took
two samples a frame, so a tone played an octave up in half the time and a
stream fed at its own pace ran dry every other block. `jz4740-i2s` sets
the field for the T20 (patch 0014).

- The DAC is a DAPM widget and the amplifier is the board's: a
  `simple-audio-amplifier` in the device tree (`enable-gpios` PB31, high =
  on), an auxiliary device of the `simple-audio-card`, routed codec `HPOUT`
  to `Amplifier INL`, `Amplifier OUTL` to `Speaker`. DAPM then orders the
  two against the pop: DAC and output driver up (about 110 ms), amplifier
  on; amplifier off, DAC down. Both go down when the stream closes (no
  component asks for the 5 s power-down delay), before the codec's clock
  stops.
- Controls: "Master Playback Volume" (0-31, CHCR bits 4:0, the vendor's
  default 24; the vendor gives no dB scale) and "Master Playback Switch"
  (on by default). No mute bit is known in the codec, so the switch is a
  DAPM switch between the DAC and the output: off powers the DAC and the
  amplifier down while the stream runs on.
- Modules: `snd-soc-simple-amplifier` joins the list in
  `/etc/init.d/S50camera`. The card waits for it, so without it there is no
  microphone either.

**Decision (2026-11-10): playback and capture run at one sample rate, the
first stream's.** The codec has one rate register (CSRR) and one system
clock (256 fs) for the ADC and the DAC, and it makes the frame clock for
both directions. The codec driver keeps each stream's rate: the second
stream to open is offered only the rate of the one already set up, and
neither stream's rate changes under it. It does this itself and not with
the DAI's `symmetric_rate`: with that the ASoC core refuses to set a
stream's parameters a second time at another rate, which the OSS emulation
does at every ioctl (8 kHz at the first, uvcd's 16 kHz after), and the first
boot with it had no microphone. uvcd holds the microphone at 16
kHz, so talkback plays at 16 kHz: through ALSA only 16000 is accepted
while the microphone is open; through `/dev/dsp` any rate can be asked for
and the OSS emulation resamples in the kernel (crudely), so talkback should
ask for 16000 and resample itself if its source is not 16 kHz. The
alternative, stopping the microphone to change the rate, would cut the
stream's audio every time someone talks.

### Talkback

uvcd plays what a Protect user says into the app (`uvc/src/talkback.c`,
`talkdec.c`, `aacdec.c`; the protocol is in
[`protect-streaming.md`](protect-streaming.md#talkback)). Written
2026-11-10 and tested on the host (`make -C uvc test`) and on the second
camera: tones from `uvc/tools/talkback_send.py` in both formats, recorded
with a microphone next to the camera, and speech from Protect's web app
(Opus). `TALKBACK=0` in
uvcd.conf turns it off, and then no speaker is reported to Protect.

A listener thread turns the datagrams into 16 kHz mono samples and puts
them, scaled by Protect's speaker volume (its square), in a ring; a player
thread writes the ring to `/dev/dsp` in 20 ms pieces. The player opens the
device when 80 ms are waiting and closes it after 2 s without audio, so the
DAC and the amplifier are up for a talk and down otherwise. The device
plays whole blocks only (64 ms: the OSS layer hands the driver a block
when it is full), so the player starts with two and a half blocks of
silence and the samples, coming at the pace they play, stay that far
ahead. When the ring is empty and less than a block and two pieces are
left by the clock, it writes silence; what then arrives late plays late,
and more than 300 ms waiting is cut back to 100.
The device is a second open of `/dev/dsp`, write-only, next to the
microphone's read-only one, set to 16-bit mono at 16000 Hz as `audioplay`
does (stereo is written if the device insists); `pcm_open`, `pcm_write` and
`pcm_close` in `talkback.c` are all that know it.

**Decision (2026-11-10): talkback decodes both of Protect's formats, Opus
with the libopus already there and AAC with PacketVideo's decoder.** Which
format arrives is the client's choice, not the camera's: the web UI sends
Opus in RTP, the older WebSocket and TCP-bridge paths ADTS AAC, and what
the mobile apps use is not known. Opus costs no new dependency (its
decoder and the listener add 64 KB to uvcd). For AAC the choice was among
decoders that are fixed point and may be linked into anything: the AAC-LC
decoder of Android 2.2's OpenCORE (PacketVideo, Apache-2.0, as vo-aacenc),
built without its SBR and parametric stereo, adds 79 KB and about 49 KB
of heap during a talk. FAAD2 is GPL, Helix is under RealNetworks' licences,
FDK-AAC is larger and under Fraunhofer's own licence. It is
fetched from the AOSP mirror's tag `android-2.2.3_r2` (a 60 MB archive for
3 MB of decoder); `uvc/src/pvaac/` has the two OpenCORE headers it asks
for. It is old code that reads datagrams from the network: uvcd finds the
ADTS frames itself and hands the decoder whole frames of a checked length,
never the stream. uvcd went from 3.12 to 3.27 MB. On the Mac the decoders
take 0.9 ms (Opus) and 0.2 ms (AAC with resampling) of CPU a second of
audio; `uvc/build/test_talkback-mipsel` prints the camera's.

**Decision (2026-11-10): talkback is resampled in uvcd to the microphone's
16 kHz.** One rate for both directions (above). Opus needs no resampler:
its decoder puts out 16 kHz mono whatever was sent. AAC comes at 22050 Hz
(or what its ADTS header says, 8 to 48 kHz) and goes through a polyphase
filter: for 22050 Hz, 320 sets of 32 taps, a Hann-windowed sinc with its
cutoff at 7.2 kHz, made when the talk starts. A 9.5 kHz tone comes out
60 dB down, a 1 kHz tone unchanged (`test_talkback`).

**Decision (2026-11-10): the microphone is silent while the speaker
plays.** The speaker sits next to the microphone, and without an echo
canceller the talker would hear themselves from the camera's stream a
second later, at the microphone's full gain. `audio_duck` takes the gain to
zero over one 64 ms frame while talkback plays and for 300 ms after its
last sample, and back the same way: half duplex, as a walkie-talkie. The
stream's audio track goes on, silent. Lowering the gain by a fixed amount
instead would leave the echo audible; an echo canceller is the real
answer and a larger piece of work.

**Decision (2026-11-11): uvcd reports echo cancelling (`aec`) with its
speaker.** Without the flag the iOS app's talk never reached the camera;
with it the app talks in Opus, as it does to a UniFi camera
([`protect-streaming.md`](protect-streaming.md#talkback)). What uvcd has
for it is the muting above, which does what the flag promises the
listener: no echo of their own voice.

### Object detector

uvcd runs Yolo-Fastest 1.1 (COCO, ncnn) on the 640x360 raw frames while
there is motion, in a thread at nice 19 (`uvc/src/objects.c`,
`detector.cpp`). On a frame that moves all over, a pass took 1.4 s with
uvcd streaming (0.93 s of CPU): ncnn has no SIMD to use on this CPU and its
plain loops suit the FPU badly
([measurements](t20-isp-hardware.md#cpu-fpu-and-memory-timing-measured-2026-11-10)).

**Decision (2026-11-10): the model's convolutions run in uvcd's own layers**
(`uvc/src/fastconv.cpp`), registered with ncnn in place of its `Convolution`
and `ConvolutionDepthWise`; everything else stays ncnn's. A pass takes 0.7 s
(0.47 s of CPU), the raw outputs agree with ncnn's to 2e-5
(`uvc/test/test_fastconv.cpp`, in `make test`, also under the address
sanitizer), and the camera's streams keep their frames (1501 a minute, largest
timestamp step 41 ms).

- The layers keep many sums going at once, each in a register: 1x1
  convolutions 16 (4 pixels of 4 output channels), depthwise ones 8 pixels.
  1x1 convolutions first copy a stretch of pixels of all input channels to an
  8 KB buffer; depthwise ones pad by copying the rows in use to row buffers.
- Per multiply-add, wall time with uvcd running: 1x1 from 9-21 ns to 4.4-7,
  depthwise 3x3 from 33-39 ns to 10-12, the first 3x3 from 21 ns to 6.
- An empty assembly statement after each depthwise multiply-add (`KEEP`)
  holds the compiler to the written order, and the file is built without
  `-ffast-math`. `uvc/tools/maddgap.py` reads the generated assembly for
  sums that follow each other too closely; `uvc/bench/fast.sh` runs it.
  Sixteen sums in the depthwise kernel made the compiler spill them to the
  stack (4 times slower than ncnn), hence 8.
- Rejected: **FastestDet** (the other small model in `uvc/bench`). With these
  layers it takes 0.64 s at 352x192 against 0.71 s, and on the test scene it
  adds two boxes the width of the picture. **8-bit models**: integer
  multiply-adds are slower than float ones here.
- Depthwise 3x3 at stride 1 loads each row's inputs once for the three taps
  that use them: 10 ms less a pass. The depthwise layers remain at about
  9 ns a multiply-add against 4.4 to 7 for 1x1: what is left there is per
  pixel (the activation, the store, the row copy), not the sums.
- Rejected: **leaving out the classes Protect has no type for** in the last
  1x1 convolutions (255 channels, 80 classes for each of 3 anchors; about
  30 ms of a pass). ncnn's detection layer gives a box its best class, so a
  couch seen as a couch today would come out as its next best guess, a
  person perhaps.
- Left: a pass spends about 27 ms turning the whole NV12 frame into RGB and
  about 30 ms scaling and normalizing it (logged with each pass at debug
  level), 8% of it. Going from NV12 to the model's input in one step would
  save most of that, but the RGB frame also feeds the snapshots, and the
  result would no longer be the bilinear scaling the detections were
  looked at with.
- `uvc/bench/prof.sh` prints a model's per-layer times on the camera (the
  fastest of 8 runs, since uvcd keeps running).

### Detection events

**Decision (2026-11-10): a reported object stays in its event through a weak
sighting** (`uvc/src/smart.c`). An object counts in a zone when its score is
above the zone's threshold (45 at the default sensitivity) and its centre is
inside. That was decided anew on every sighting, so one pass with a score
just under the threshold took the object out, ended the event at once and
the next pass began another. Protect's database had 779 events from this
camera in six hours with a film in view, 460 of them beginning within 5 s
of the one before. Now such a sighting leaves the object in for as long as
a missed one would (4.5 s). Counted on the camera for six minutes each, with
the film: 18 events of which 7 began within 2 s of the last one's end
before, 11 and none after. `test/test_smart.c` has the case.

### Memory allocator

uvcd on the camera uses Doug Lea's malloc (`uvc/src/camera_malloc.c`,
`third_party/dlmalloc`), not the one in zig's libc.

**Decision (2026-11-10): uvcd brings its own malloc, with a lock that
sleeps.** zig 0.17's libc gives musl targets Zig's `SmpAllocator` in place of
musl's malloc. It keeps one lock per CPU and, when a thread finds its lock
taken, tries the next CPU's in a loop without sleeping. The T20 has one CPU,
so one lock. When the detector thread (nice 19) was preempted holding it,
every other thread that called malloc spun at normal priority, and the
detector got no time to release it. Both capture threads stood in `malloc`
for 0.3 to 5 s and the streams lost that many frames (uvcd's `video timestamp
step` warnings). It needs other threads busy at that moment: seen once a
minute or two with a movie in view (Protect asks for three or four
snapshot uploads an event), not at all in three hours of an empty scene.

- Found with: the time of each step of the capture loop; `/proc/<pid>/task/*`
  CPU times across a stall (six threads with equal user time, the detector
  with none); the program counters of all threads, taken in a signal handler
  (`heap.SmpAllocator.alloc`).
- Under the same load (a 0.6 s burst of CPU every second): 3 stalls of 0.56
  to 1.0 s in 3 minutes before, one of 0.28 s in 6 minutes after. What is
  left is the ordinary priority inversion: waiters sleep until the detector
  runs again. Linux does not pass nice levels through priority-inheriting
  locks, so the detector's time under the lock was cut instead: its input
  picture (0.7 MB, a memory mapping made and dropped each pass) and the
  scaled copy are kept between passes (`detector.cpp`). With both, 10 minutes
  of the movie and 80 uploads: every minute 1501 frames, largest step 41 ms.
- Not the cause, measured on the way: a TLS handshake to Protect is 90 ms of
  CPU (TLS 1.3, `test/test_tls.c`), a whole snapshot upload 0.1 to 0.24 s.
  Protect's upload ports (7444, 6666) refuse plain HTTP.
- zig's libc exports its allocator weakly, so the definitions in
  `camera_malloc.c` replace it for libc's own callers too. Check after a zig
  upgrade: `nm` of an unstripped link must show no `SmpAllocator`.
- Temporal noise reduction was tried again with this malloc and broke the
  picture: another fault, found the same day
  ([below](#temporal-noise-reduction)).

### Temporal noise reduction

**Decision (2026-11-10): Temper is on again and follows Protect's noise
reduction setting** (`apply_isp`; at 50 the driver's default threshold, 64).
It was off from 2026-10-28 for "breaking the 1080p frames": the whole picture
shifted sideways by a third (650 or 760 pixels) and wrapped, with wrong
colours on both sides of the seam, on all streams, while frame counts and
timestamps stayed perfect. Temper did not cause that. It made it happen on
every boot:

- The kernel has no `CONFIG_PM`, so the sensor is powered once, at its
  probe, and stays powered. Out of reset the JX-F22 sends frames in its
  default mode, and it did so from boot until the first stream start.
- `t20-isp` started the VIC first and the sensor last. With the default
  mode's frames arriving in between, the VIC reports errors (interrupt bit
  19, 60000 a second) and is out of step with the sensor when the real
  frames come: every line begins with the end of another.
- That time was a few milliseconds, too short to meet a frame, except on
  the first start with Temper on: its 8.3 MB buffer is allocated there.
  Five boots of five came up shifted, from the first frame, and every later
  start was right, because the sensor sleeps after its first stop. A 500 ms
  sleep in that place did the same with Temper off.

Three changes, each of which alone prevents it (tested without reboots:
reloading the sensor module leaves the sensor as after boot):

- `jxf2x` puts the sensor to sleep right after its reset (patch 0011).
- `t20-isp` starts the VIC last, after the core's input and just before
  the sensor (patch 0012).
- `t20-isp` resets the VIC on its error interrupts, as the vendor's driver
  does, and logs `input error` (patch 0012). With the old sensor module
  and the 500 ms sleep, the picture was right after 30 of them.

How to look at it again:

- `isptool input` on the camera (in the image, `uvc/capture/isptool.c`)
  prints what the ISP core measures of its input for a second and says
  whether the VIC is in step. In step: 1042-1043 ISP clocks of blanking
  between lines, 801043 between frames. Out of step, the 270 blank lines
  come split, 13 between frames and 257 after one line inside the frame.
  uvcd's log and frame counts show nothing.
- Out of step, `isptool w 0x13300000 0x11` (the VIC's reset bit) puts the
  picture right while streaming. Setting Temper to 0 does not.
- `uvc/tools/streamsnap.sh out.jpg` takes a picture of what the camera is
  sending right now, from a capture on the NVR.
- Flashed 2026-11-10 23:47 UTC: in step after four boots of four with
  Temper on, no input errors, the picture right in snapshots of the stream,
  and in step every minute of 12 with a movie in view.
- The registers are in [`t20-isp-hardware.md`](t20-isp-hardware.md);
  pictures, register dumps and logs in
  `uvc/build/av-debug/2026-11-10-tnr-broken/` and
  `2026-11-10-tnr-investigation/` (ignored).

### WDR

**Decision (2026-10-28): Protect's WDR setting drives the ISP's Iridix, and
level 1, Protect's default, turns it on at a quarter of its reset strength.**
`t20-isp` has a "Dynamic Range Compression" control, Iridix's strength, 0
(the default) bypassing it; uvcd sets it from Protect's `wdr` (0 off, 1 to 3
strength 32, 64, 128) and reports `hasWdr`, so that Protect can offer the
setting. Iridix lifts the shadows and auto exposure, aiming at the same
mean, takes the exposure down, which keeps highlights (a window, a
screen) from clipping; the cost is a flatter, hazier picture, already
plain at 128 ([`t20-isp-hardware.md`](t20-isp-hardware.md)). Protect sends
`wdr: 1` to this camera even without `hasWdr`; at 32 the change is small
(clipped pixels 7.8% to 6.5% in the test scene). If Protect keeps its
cached feature flags until the camera is adopted again, the slider is not
shown and level 1 stays.

**Decision (2026-11-10): Protect's HDR setting drives Iridix, not its
`wdr`: Off, Medium at 64, High at 128.** Protect 7 shows a WDR setting only
in its high frame rate video mode and always sends `wdr: 1`, so the levels
could not be chosen. Stepped through by hand with the live view open, 32
looked almost the same as off, and 128 was the one preferred. For a camera
that reports `hdr` Protect shows HDR with Off, Medium and High: the switch
is `video.hdrMode` in ChangeVideoSettings, and High is `hdrMode:
"superHdr"` in the ISP settings (Medium: `"normal"`). Two things a UniFi
camera does had to be followed
([`protect-streaming.md`](protect-streaming.md)): uvcd restarts its streams
when the switch changes, or Protect keeps the camera's image settings
locked; and it keeps the switch in its state file (`HDR=`), because
Protect sends it only when it changes.

Since 2026-11-11 Medium is 32 and High 64, with a tone curve that has more
contrast ([Night mode](#night-mode), the notes on the picture): 64 and 128
left a grey haze over a dim room with a window.

### Night mode

uvcd switches to night when its exposure figure (log2 of exposure lines x
gain, plus what the frames still miss of the target luma, x 65536) stays
above `NIGHT_EXPOSURE`, and back by `DAY_EXPOSURE` with the IR LEDs off
(`src/daynight.c`). In a dark room on 2026-11-10 it stayed in day mode with
a grey picture. Four causes, each measured on the camera:

- The figure cannot reach the old threshold. The sensor's most is 1346
  lines at gain code 79, 1,006,000; a dark room read 1,070,000 with HDR on
  and 1,190,000 to 1,198,000 with it off. 1,200,000 came from the vendor
  ISP's scale, whose figure goes on rising with its digital gain.
- Iridix lifts the noise of a dark picture to grey: mean luma 56 with it at
  64 and 16 without, at full gain with the IR LEDs off. The figure is made
  from that luma, so it read less dark than it was.
- Protect's brightness and contrast are an offset and a gain on the same
  luma. With brightness lowered auto exposure raised the gain to make up
  for it, and the figure passed the threshold with the room light on.
- Auto exposure skipped an all-black frame and kept the last figure: a
  covered lens could not read as dark. Five such frames in a row now count
  as dark.

**Decision (2026-11-10): `NIGHT_EXPOSURE` is 1,070,000**, one stop above the
sensor's most: night when full exposure and gain reach less than half of
the target luma. `DAY_EXPOSURE` stays 800,000. A room with one lamp read
975,000 in day mode, at gain code 69.

**Decision (2026-11-10): Iridix fades with the analog gain**, all of the
chosen strength up to 2x (gain code 16), none from 16x (code 64), set by
auto exposure at every step. Dark pictures stay dark, and the HDR setting
keeps its effect where there is light for it.

**Decision (2026-11-10): auto exposure and day/night go by the scene's luma,
before Protect's brightness and contrast.** uvcd reads the two controls back
and undoes them on the measured mean (`scene_luma`). The sliders now change
the picture and not the exposure.

With `LOG_LEVEL=3` uvcd logs the figure every 10 s and the exposure, the
gain and the mean luma every 5 s.

**Decision (2026-11-10): Protect's Shutter Exposure setting sets the longest
exposure.** It is Protect's video mode (`video.videoMode` in
ChangeVideoSettings, [`protect-streaming.md`](protect-streaming.md)): Auto
`default`, up to a frame's time (1346 lines, 40 ms) before the gain goes
up; Frame Clarity `sport`, a quarter of that; Best Low Light `slowShutter`,
as Auto and then, with the gain at its most, up to four frames' time, the
sensor's frames growing with the exposure (its vertical blanking) and the
frame rate falling to 6 a second. The picture stayed in step through the
change (`isptool input`). The exposure figure is put on Auto's scale (less
two stops in the long mode, plus two in the short), so night comes when
the mode in use runs out of light. Seen on the second camera in a room
with one lamp: Auto at its limit with half the target luma, Best Low Light
at the target in colour, Frame Clarity dark and then night.

- Auto exposure trades gain back for exposure when a longer exposure is
  allowed again, and uvcd sets the sensor's own frame length when it
  starts: one started on long frames took them for the sensor's and
  exposed for over half a second.
- Protect's Frequency Setting (`aeMode` `flick50`, `flick60`) is not
  followed.
- Hot pixels show at long exposures and full gain: the ISP's defect pixel
  block is bypassed.
- **Decision (2026-11-11): every white balance gain is multiplied by 1.34
  (`T20_ISP_WHITE_GAIN`), and the AWB leaves clipped pixels out.** Facing a
  window, the blown-out sky was pink: the JX-F22's pixels saturate at about
  three quarters of the ISP's full scale
  ([`t20-isp-hardware.md`](t20-isp-hardware.md)), so green, with a gain of
  1, stopped there while red and blue, with gains of 1.5 and 1.3, went on
  to the top. With the gain the sky is white. The grey-world statistics now
  stop at 960 of 1023, so a blown-out area no longer counts as grey; in
  that scene this moved the gains by 2 to 4%. Tried live on the second
  camera with the module loaded from /tmp
  (`uvc/build/av-debug/2026-11-11-picture-calibration/`).
- The same scene next to a G4 Instant: ours is hazy (the darkest tenth of
  the picture at 42 of 255 against 17 to 30) and flat. The haze is
  Iridix's: bypassed, the darkest tenth is at 1.
- **Decision (2026-11-11): the tone curve is sRGB followed by v - sin(2 pi
  v) / (4 pi), and HDR Medium and High are Iridix at 32 and 64** (they were
  64 and 128, [WDR](#wdr)). The curve has half of sRGB's slope at black and
  white and one and a half times in the middle; with it and Iridix at 32
  the same scene at Protect's middle brightness and contrast has its
  darkest tenth at 37 and reads much as the user's brightness 45 and
  contrast 60 to 70 did before, which were making up for the haze. The
  user looked at it live and called it the right direction. Still unlike
  the G4 Instant: its blacks are deeper, and it keeps more of the sky,
  where our exposure aims at the mean of a mostly dark room.
- Tried and ruled out for the flat, weakly coloured picture in lamp light:
  the black level. With the lens covered, at full gain and four frames'
  exposure, the picture is black with the sensor offset anywhere from 40
  to 200. Suspected instead: the placeholder colour matrix (one saturation
  of 1.6 for every light) and the plain sRGB curve; to be compared with a
  UniFi camera on one scene in daylight.
- **Decision (2026-11-11): uvcd stretches the black of the picture.** A
  veil of stray light lifts the whole picture, most of all the IR LEDs'
  own light at night, where the darkest part of the scene came out at 78
  of 255. The level that 1% of the scene is below, less 6, is taken to
  black with white staying where it is, at most 80, through the same
  offset and gain as Protect's brightness and contrast. Over the night of
  2026-11-11 the darkest 1% of the picture was at 9 and the median at 63,
  next to the G4 Instant's 40 and 66.
- **A day next to the G4 Instant (2026-11-12)**, pairs cut from both
  cameras' recordings on the NVR every 5 to 30 minutes
  (`tools/campair.py --at`, `uvc/build/av-debug/2026-11-12-day-pairs/`).
  By day ours had 14.5 to 17.5% of the picture clipped and a median of 45
  to 65, the G4 Instant 5 to 12% and 67 to 91: ours exposes for the dim
  room, the sky and half the garden are white, and the room is darker all
  the same. Ours went to day at 07:28, 26 minutes after the G4 Instant,
  with the window blown out in black and white meanwhile, and to night at
  16:52, a few minutes before it. Outdoors ours is green where the other is
  neutral (a roof 168, 182, 167 against 178, 161, 168; concrete 165, 182,
  150 against 221, 212, 202), and the maroon window frames are teal: the
  colour matrix keeps grey grey, so this is the white balance, whose grey
  world is half woodwork here. Not yet changed: it needs daylight.
- **Decision (2026-11-12): auto exposure lowers its target where the
  picture is clipped, if that helps.** With more than 5% of the picture
  clipped the target luma comes down a sixteenth of a stop four times a
  second, by at most a stop with HDR Medium (half a stop with HDR off,
  one and a half with High; only with High since 2026-11-25, below), and
  goes back with less than 2% clipped.
  Half a stop down, at a settled exposure, the clipped part must be a
  sixth smaller than it was, or the target goes back up and stays until
  the scene changes: a white thing near the IR LEDs is stops over, and a
  whole stop took it from 9.9% to 9.5% and only darkened the room. For
  the shadows the tone curve gives up half of its added contrast for a
  stop (below), and by day Iridix rises by half its Medium strength.
  Seen at night only so far; the day is to be read from the recordings.
- **Decision (2026-11-25): each step of the target is judged on a picture
  that shows the one before, and auto exposure glides.** By day the above
  hunted: the exposure went from 108 to 156 lines and back every two
  seconds, the picture's mean from 79 to 92 (the owner saw it; the NVR's
  recording of 11:00 shows it, that of noon the day before, with the
  target never lowered, is steady at 106). Three things together, in
  `capture_v4l2.c`:
  - A change of exposure shows in the frames measured 3 to 5 frames on.
    Auto exposure stepped every 2 frames, so two and three times for one
    error, and back. It now waits 3 measurements (240 ms) after any change.
  - The target went down a sixteenth of a stop four times a second
    whatever auto exposure did, and auto exposure leaves the luma alone
    within a tenth of the target: the steps added up unseen, then the
    exposure jumped. Now a step is taken only with the luma at its target,
    and after one the exposure goes on to within 3% of the new target. The
    first version of this, which moved the exposure by the same factor as
    the target, was not enough: the luma follows the exposure by a third
    to a half of it here (the tone curve, the clipped sky), so it still
    ran out of the tenth every few steps.
  - Out of the tenth, auto exposure moved by the whole error at once, a
    visible jump each time. Within a quarter of a stop it now goes in
    steps of a sixteenth or two until within 3%.
  And two faults this uncovered:
  - The verdict "it does not help" was given half a stop down with the
    luma still far over its target (the steps had kept auto exposure from
    its turn), so by day the target went straight back and the sky stayed
    white, as on 2026-11-24. Judged with the luma at its target, half a
    stop took the clipped part from 15% to nothing here.
  - Back up with less than 2% clipped: a sky right at the limit is 15% at
    one step and nothing at the next, so the target went up and down
    between the two. It goes back up now with less than 2% of the picture
    at 225 or over, which leaves room for the step, and not within 10 s
    of a step down. The tone curve follows every step of the target
    instead of every fourth: at each fourth the picture changed enough for
    auto exposure to move.
  After it, by day: the target 7 sixteenths down within 10 s of the
  start, then no change of exposure in seven minutes, the mean 80 to 84,
  nothing clipped where it was 15%
  (`uvc/build/av-debug/2026-11-25-ae-hunting/`). Not seen yet: the night.
- **Decision (2026-11-25): the target is lowered for the highlights only
  with HDR High** (by up to a stop and a half, as before; not at all with
  Off and Medium, where it was half a stop and a stop). The owner, with
  the two side by side (view-three-looks.jpg there: sky white and the
  mean at 97; sky and clouds kept and the mean at 81, the tone curve and
  Iridix flatter for the shadows), took the first: brighter and crisper.
  It is also what Medium gave by day until now, the verdict above having
  always sent the target back. With Medium after it: one exposure for
  three minutes, the mean 97 to 101. Flashed 2026-11-25 20:58 UTC.
- **Decision (2026-11-26): Iridix and the tone curve go by the light of
  the scene, read from the ISP's exposure histogram, not by the gain in
  use; and where the exposure is read for the day, Iridix is what those
  readings were tuned with.** The first time HDR High was set (04:25, IR
  night, a white sill lit by the LEDs in front) Iridix went to 64, auto
  exposure lowered the gain for the lifted mean, and the lower gain
  undid more of Iridix's fade with the gain: from gain code 40 to 0 in
  80 s, the picture a sawtooth of 72 > 82 > 64 as each step of 8 of
  Iridix came and auto exposure answered it. The exposure figure fell
  with the gain from 853,118 to 689,177, under the day level, so the
  LEDs went off for a look, and with Iridix full the dark room read
  737,475: day for 8 s. It is the item below again, by Protect's setting
  this time.
  - The histogram is of what the sensor gives, before Iridix
    (t20-isp-hardware.md), so nothing done to the picture comes back
    through it. The driver has it as two controls; uvcd takes the middle
    of the scene from it (below), with the exposure that made the frame
    known (not while a change is on its way). As the exposure the scene
    needs, in stops, set so that with Medium in that IR night it is the
    old figure (853,000 for 853,118 to 866,077; in colour under the lamp
    1,045,635 for 1,068,988). The fade is on that, as a gain code at the
    longest exposure of a frame, moved by a code and a half or more, and
    looked at with every histogram, not only when the exposure moves. The
    figure is followed over 3 s (a stop off, at once): one reading is a
    code either way of the last, and Iridix went a step up and down every
    few seconds where its fade begins.
    Without the controls (an older driver) it is the gain in use and High
    is Medium's 32.
  - The middle of the scene is the geometric mean of the levels that 40,
    50, 60 and 70% of the frame are below, and the histogram's four
    thresholds are kept at those levels, each found between its
    neighbours. The first version had the thresholds fixed at 8, 16, 32
    and 64 and took the median between them, and failed the first
    morning: a dim room with a window in it had 55% of the frame under
    8, the median found inside that bin was 6 to 8 at any exposure, so
    the figure was the exposure in use plus two stops and a half, Iridix
    went by the exposure in use, and High (Iridix 64, and 9 or 10 more
    with the target lowered for the sky) wandered from 410 lines with
    Iridix 74 to gain code 22 with Iridix 6 and back in half an hour, the
    mean luma held all the while (view-day-high-0745-0808-0814.jpg).
    Measured on that scene later in the morning, uvcd stopped: at a
    fixed strength the mean answers to the exposure well enough, 28% a
    stop without Iridix and 17% at 64 (mean-luma-day.txt), so auto
    exposure stays on the picture's mean and only the figure had to be
    made the scene's. With the levels followed, and the target luma
    moved by hand to push the exposure a stop down and 2.8 stops up
    under one light, the figure moves a tenth of that
    (scene-bias-test.txt); with the figure shifted by hand to put Iridix
    at 16 to 40 by day, one overshoot of the exposure at each shift and
    then nothing but single steps as the clouds came (the same test
    showed the figure following the light: 100 lines to 375 at full
    strength in ten minutes). Shares over 70% are the sky's in that scene
    (from 75%) and the white near the LEDs' at night (from 87%); under
    40% the frame is at 2 and 3 of 255 with High, not to be told from
    black, which is 2 by day at gain code 0 (hist-black.txt), taken as 2
    everywhere.
  - At night with the LEDs off (a look, or the LEDs off by Protect's
    setting) Iridix is 32 fading with the gain in use, in steps of 8, and
    the tone curve by that gain too, for Medium and High alike: the day
    level and the short-day rule were tuned on those readings. In day
    mode both are off before the figure reaches the night level.
  - The target is not lowered for the highlights at night, with High
    either.
  - With it (uvcd aca061a0, t20-isp.ko 4143f38c, flashed 2026-11-26
    13:17 UTC): High in that night gain code 38 for Medium's 45, Iridix
    29 for 8, nothing written in 75 s. The office light (Home Assistant,
    tools/officelight.sh) at full, then 120, 50, 15 of 255 and off, 100 s
    each: a look at 4 s (804,551, still dark, Iridix 45 > 16 > 45 around
    it), day at 38 s (782,794), in day mode gain code 79 and digital 15
    at 1,068,988, night 1 s after the light went to 120 (1,190,905, "a
    day of 66 s"), and nothing more written down to off: at 120 and under
    the light adds nothing to the LEDs'. Every change one way, no step
    taken back.
  - High at night is then a little more than Medium, not another
    picture, and that is as far as Iridix's strength goes: 44, 48 and 54
    set by hand moved the gain by nothing in 25 s each, and 64 set it
    falling a code every 0.3 s for as long as it stood (38 to 30 in 2.3
    s), towards the picture of 04:30 with the gain at 0
    (view-night-medium-high-runaway.jpg). Under 64 the mean hardly
    answers to the exposure: what goes darker Iridix lifts back. A night
    picture of its own for High would be auto exposure by the highlights
    of the histogram with Iridix for the rest; not done, the owner taking
    "barely different" at night for this camera.
  - High by day had the wall left of a window pink and noisy, the one
    right of it black and a pink band in the last rows
    (view-high-tracked-1035.jpg). Not Iridix's: 48 for 64 had the same
    (view-high-64-48-1348.jpg). The sensor's: see the next decision.
  build/av-debug/2026-11-26-hdr-high/.
- **Decision (2026-11-26): the analog gain is never under code 16 (2x)**
  (uvcd's AE_GAIN_LEAST). With the JX-F22's codes 0 to 15 the black level
  is not one over the frame: over the ISP's 40 at the left and in the
  last rows, under it at the right. The white balance's gains make the
  surplus pink and the deficit cuts the shadows off; Iridix shows both,
  and the auto white balance and the histogram had it in their figures.
  The same light at half the exposure and code 16, at a quarter and 32
  or an eighth and 48 has the walls grey on both sides and one histogram
  (t20-isp-hardware.md; black-gain/, view-gain0-gain16-1447.jpg,
  view-high-gain0-gain16-1458.jpg in build/av-debug/2026-11-26-hdr-high/).
  - It costs a stop of exposure time by day, and the sensor's white level
    is then the converter's and no longer the pixels': the ISP's gain of
    1.34 for it (T20_ISP_WHITE_GAIN) cuts off 0.4 stop of highlights that
    the sensor would now give. Left as it is: every level by the
    histogram is after that gain.
  - In uvcd and not in the sensor's driver: the driver gives the
    register's whole range, and v4l2grab and the measurements use it.
  - The scene's figure, moved over six stops of exposure under one light
    at code 16, stays within 9,000 (scene-bias-gain16.txt): the histogram's
    black of 2 holds there. At code 0 the same light read 0.86 stop
    lighter (551,000 for 607,000), by the surplus at the left.
  - A line of exposure is a larger step with it: under about 5 lines
    (full sun on a white wall) a line is more than auto exposure's band.
    Not seen; the gain's codes 16 to 31 would be the fine steps there.
  - With it (uvcd b55126c5, flashed 2026-11-27 01:56 UTC; the kernel and
    t20-isp.ko 4143f38c as before): High steady through the afternoon
    (Iridix 67, the target 3/16 down, the scene from 600,000 to 729,000
    as the light went). The dusk was Medium's (Protect left on it): one
    switch to night, none back. The night's scene within 6,000 of
    Medium's figure in a dark room (869,483 for 875,384) and within
    3,000 with the room's lamp on.
  - High in fading light, not seen by daylight, was replayed after dark:
    a test build that holds the day and High, the IR filter moved out by
    hand, the office light from full to off and back, a minute a level
    (tools/lightsteps.sh, tools/lightreplay.py). The scene from 780,000
    to 899,000, Iridix 58 to 15, the target up to 9/16 down: every level
    settled within 5 s, nothing written after, the exposure never turned
    back. Not seen with High: the scene from 729,000 to 780,000 and from
    899,000 to the fade's end at 938,600. At the night level (the filter
    in, 1,052,000) High is Medium: Iridix 0, the target not lowered.
- Tried with it and dropped: Iridix rising by as much again for a stop.
  At night the lower gain it brought undid more of Iridix's fade with the
  gain, and the gain fell from 8x to 1x with a picture all artefacts, on
  which the probes with the IR LEDs off read 787,000 and switched to day
  three times in a dark room. And aiming the exposure at the mean of the
  black-stretched picture: the gain went from 8x to 19x and the veil with
  it, past the 80 the stretch takes away.
- **Decision (2026-11-12): the ISP's digital gain, up to 4x, once the
  sensor's exposure and gain are at their most** (after the long exposure
  of Best Low Light), and back down first. It is the driver's `Digital
  Gain` control, on the white balance gains
  ([`t20-isp-hardware.md`](t20-isp-hardware.md)). A room with one lamp
  reached half the target at the sensor's most; a G4 Instant's picture of
  it was bright. The exposure figure counts it as gain, so a scene reads
  the same with it: a dark room held in day mode read 1,206,700 at full
  gain and 4x, as it does without, and `NIGHT_EXPOSURE` stays, which now
  means night when the picture would need more than 2x of it. Hot pixels
  show more.
- **Decision (2026-11-12): the tone curve gives up its added contrast as
  the gain goes up**, all of it up to 4x (gain code 32) and none from 16x
  (plain sRGB), and half of it for a stop off the exposure target: the
  driver's `Tone Curve Contrast` control, 0 to 128, mixes the two tables.
  The added contrast halves the slope of the shadows, and a picture short
  of light is mostly shadows. In IR light at 8x the picture is the same
  with it to the eye, at a gain 6 codes lower.
- uvcd logs the exposure, gain, digital gain, mean luma, lowered target,
  black level, exposure figure and white balance gains every five minutes
  and within a minute of a change of a stop, so that a recording can be
  read against them later (`campair.py --at` does).
- In the test setup the G4 Instant's IR LEDs light the same scene: a probe
  with ours off reads 916,000 there and not the dark room's 1,200,000.
- Tried and dropped (2026-11-24): `NIGHT_EXPOSURE` at 1,010,000, just above
  the sensor's most, so that night comes before the digital gain. It put a
  room with a lamp on (1,066,000 in colour, at full gain and 1.76x digital
  gain) into IR. A lit room belongs in colour; the olive of that picture
  is the room's own, and what is wrong with it is that it is dark and
  grainy. 1,070,000 stays, which leaves that room 4,000 under it.
- **Decision (2026-11-24): after a day of under two minutes, the next one
  needs a reading a stop lighter than the one that gave it.** A probe reads
  with the filter out, and the lamp's room read 706,000 to 750,000 so,
  under `DAY_EXPOSURE`, against 1,066,000 in the day picture: more than
  the gap between the two thresholds. Once the figure passes
  `NIGHT_EXPOSURE` each probe gives a day that the figure ends, with two
  clicks of the filter: three days in ten minutes with the room 4,000
  under the threshold. The bar is dropped when the night readings stay
  100,000 darker than that reading for a minute, or a probe reads so: the
  lamp is off, and dawn has the usual threshold. With the lamp on and the
  threshold at 1,010,000: one day of 8 s after the restart, then probes of
  712,000 to 725,000 that left it in night. Not tried: the lamp going off,
  and a dawn with it on.

### Frames shifted sideways

The owner saw parts of the picture jump sideways now and then. In the
NVR's recording of 2026-11-24 (the build of 2026-11-12) 1,524 frames have
everything below some row moved left by 32 to 90 pixels, for one frame
each, about 76 an hour by day and by night (`uvc/tools/shiftscan.py`
finds them). Two causes, measured on the camera
([`t20-isp-hardware.md`](t20-isp-hardware.md), notes and scans in
`uvc/build/av-debug/2026-11-24-shift/`):

- Temporal noise reduction's frame buffer, nearly all of them. As GEN32 it
  moves 415 MB/s, and when the CPU keeps the memory bus busy it falls
  behind and the frame loses pixels: a minute of `dd` on the camera gave
  412 shifted frames, none with Temper off, and none with the frame buffer
  as RAW16 (half the traffic).
- A block switched in or out of the pipeline while a frame passes: one
  frame each time. uvcd does that to Iridix when the gain crosses code
  52/53 (Medium) or 58/59 (High), and to Sinter, Temper and the sharpening
  when Protect's setting goes to 0 or back.

**Decision (2026-11-25): Temper's frame buffer is RAW16 (4.1 MB), in the
driver, and its threshold stays 64.** The night of 2026-11-24 on RAW16 (by
register writes) had no shifted frame in 871,000, where the night before
had 693 from midnight to 08:00; the driver with it had none in a minute
of `dd`. The cost is noise at high gain: at gain code 79 on a still scene
the frame-to-frame noise is 5.1 without Temper, 2.5 with GEN32 and 3.3
with RAW16 (Iridix at 38; 1.11 and 0.83 without Iridix), so two thirds of
what the filter did. A higher threshold does not make it up: RAW16 then
darkens the shadows, by a third at 128. Not looked at: whether GEN32 can
be made to keep up (the ISP's place on the memory bus, the clocks).

**Decision (2026-11-25): the driver writes the bypass registers at the end
of a frame.** With frames passing, a control that switches a block in or
out only notes it, and the interrupt of the main path's output end (the
second path's when the main one is off) writes both registers, in the
vertical blanking; the start and stop of the second stream go the same
way. Sinter, the sharpening and Iridix switched about 80 times a second
for 20 s each, and Iridix again under `dd`: no shifted frame in either
stream, where the driver before gave 93, 57 and 72.

Flashed 2026-11-25 19:48 UTC (without the rollback: this camera has no SD
card in it now; the partitions before are saved by `flash.sh`): streaming
28 s after boot, the VIC in step, and no shifted frame in a minute of `dd`
and 40 s of switching. To watch: a night and a day of recording.

Also found there, open:

- In IR light with a lamp on, auto exposure hunted, the exposure going
  down and up again every three seconds, with the lowered target for
  highlights going between 4 and 5 sixteenths. The same loop as by day
  ([Night mode](#night-mode), the decision of 2026-11-25); to be seen
  again at night.
- A green bar a macroblock or two wide in the last rows of a stream for a
  few frames, gone at the next keyframe: five times in the high stream in
  the night of 2026-11-24, and in the low stream while Sinter was
  switched on and off (the frames noisy then). The kernel logged no
  "frame too large" for them. `shiftscan.py` lists these too, in the last
  rows only.
- With something light close in front at night (gain code 1 to 2, the
  target lowered by 7 to 11 sixteenths) the dark parts show isolated
  light pixels, 25 to 60 in a 640 x 360 corner, and faint vertical
  streaks; none at gain code 37 with the target at 0. The same with
  either frame buffer.
- `nvrframe.py clip` stops before the end of some recordings and exits 0
  (twice in ten hours): the last line of a scan says how far it got.

### Snapshot buffers

**Decision (2026-10-28): the JPEG encoder's capture buffer is cached, with the
driver keeping it coherent, rather than a bounce buffer.** A snapshot took
86-116 ms: about 14 ms in the VPU, up to a frame's wait for the next ISP
frame, and 40-57 ms for uvcd to copy the 250-450 KB JPEG out of the
encoder's buffer, which `vb2_dma_contig` maps uncached (reads run at about
7 MB/s). The H.264 node avoids this with a vmalloc capture buffer that the
driver fills from its own buffer, read through the cached KSEG0 alias; the
same for JPEG would cost another 2 MB (the capture buffer is sized for the
raw frame). Instead `t20-vpu` lets its dma-contig capture queue take
`V4L2_MEMORY_FLAG_NON_COHERENT` (`allow_cache_hints`), and uvcd asks for it.
The JPEG codec then writes back what the CPU writes into that buffer, the
header before the job and the EOI marker after it (with that line
invalidated first): the XBurst core is one of those that get a post-DMA
invalidate (`cpu_needs_post_dma_flush`), which would otherwise drop them. The
copy now takes 2-3 ms, a snapshot 40-60 ms in `test_capture_v4l2` (which asks
just after a frame, so it waits most of one; about 35 ms on average
otherwise). Without the flag the buffer stays uncached and correct, as
`v4l2jpeg` uses it.

### uvcd's libimp calls

uvcd called 44 libimp functions on the vendor's kernel (in `src/capture.c`
up to the tag `vendor-kernel`). The first plan was to implement them over the
drivers as below; `src/capture_v4l2.c` does the same work directly instead
(one thread per ISP output: ISP buffer as a dma-buf into its H.264 context,
the encoded frame to the source; JPEG from the main output on demand; raw
low-resolution frames copied on demand; auto exposure on the low-resolution
luma through the sensor's exposure and gain; flips restart the pipeline, as
they change the Bayer order):

| Calls | Over |
|---|---|
| `IMP_System_Init`, `Exit`, `Bind`, `UnBind`, `RebaseTimeStamp` | opening the media device and video nodes; binding is the fixed ISP → encoder path |
| `IMP_ISP_Open`, `Close`, `AddSensor`, `DelSensor`, `EnableSensor`, `DisableSensor`, `EnableTuning`, `DisableTuning` | the sensor subdevice and the ISP |
| `IMP_ISP_Tuning_SetISPRunningMode` | day/night: AE target and colour (with the IR cut filter, which uvcd drives itself) |
| `IMP_ISP_Tuning_SetISPHflip`, `SetISPVflip` | ISP mirror and sensor flip (to do in the drivers) |
| `IMP_ISP_Tuning_SetBrightness`, `SetContrast`, `SetSaturation`, `SetSharpness`, `SetTemperStrength`, `SetSceneMode`, `SetColorfxMode`, `SetWDRAttr` | ISP parameters (to do) |
| `IMP_FrameSource_CreateChn`, `DestroyChn`, `SetChnAttr`, `EnableChn`, `DisableChn`, `SetFrameDepth`, `GetFrame`, `ReleaseFrame` | the DS1 and DS2 video nodes |
| `IMP_Encoder_CreateGroup`, `DestroyGroup`, `CreateChn`, `DestroyChn`, `RegisterChn`, `UnRegisterChn`, `StartRecvPic`, `StopRecvPic`, `PollingStream`, `GetStream`, `ReleaseStream` | the encoder's V4L2 node, frames passed as dma-bufs from the ISP |

Done in that order, audio included (2026-10-28).

## Bring-up on hardware

First boots on 2026-10-27, one Wyze Cam v2, serial console on ttyS1 (115200
8N1) through a USB serial adapter.

**U-Boot over serial**. The vendor U-Boot 2013.07 (`isvp_t20#` prompt) waits 1 s
before autoboot. Enter pressed repeatedly during power-on stops it. Its
environment is compiled in ("bad CRC, using default environment"), so `bootcmd`
cannot be changed, but at the prompt it has what testing needs: `loady`
(YMODEM), `sf`, `crc32`, `mw`, `bootm`.

- Kernel from RAM, nothing written: `loady 0x80600000`, send the uImage,
  `bootm 0x80600000`. The root filesystem is still the one on flash.
- Flash from U-Boot: `loady` the image to 0x80600000, compare `crc32` with
  the file's, `sf probe`, `sf update 0x80600000 <offset> <length>`, then
  `sf read` it back elsewhere and compare `crc32` again. `sf update` here
  erases only whole 64 KiB blocks and fails on a partial last block ("len
  align as 10000", "sfc erase error"). Pad the image in RAM with 0xff to a
  multiple of 0x10000 first (`mw.b`). Offsets: kernel 0x40000, root 0x240000.
- YMODEM at 115200 moves about 11 KB/s: the kernel takes 3 minutes, the root
  8 minutes.

**Board GPIOs**. This U-Boot logs the board GPIOs it sets (`misc_init_r`). They
are this camera's, where the vendor `board.h` has another board's.

| GPIO | U-Boot's name | U-Boot leaves it |
|---|---|---|
| 62 (PB30) | `wifi_enable_gpio` | 0, then 1 (WiFi power) |
| 38, 39 | `yellow_gpio`, `blue_gpio` | LEDs |
| 81, 25, 49 | `night_gpio` | 0 |
| 47 | `USB_able_gpio` | 0 |
| 43 | `TF_able_gpio` | 1 |
| 63 | `SPK_able_gpio` | 0 |
| 48 | `SD_able_gpio` | 0 |
| 46 | (SD update button) | input |

**What the first boots found**, each fixed in this branch:

- The kernel hung before the console came up. The CGU registers clocks in
  index order, and `rtc_ercs` came before its parent `exclk_div512`. The
  binding indices are swapped (`T20_CLK_EXCLK_DIV512` 34, `T20_CLK_RTC` 40),
  so the OST and its clock event come up.
- No WiFi: the power line was PC16 from the vendor `board.h`. It is PB30, as
  U-Boot shows.
- Init died with SIGILL (exit code 4): OpenMiko's userspace is hard-float, so
  `CONFIG_MIPS_FP_SUPPORT`.
- `sleep` and udhcpc failed ("clock_gettime(MONOTONIC) failed"), and uvcd-run
  restarted uvcd in a tight loop: uClibc 1.0.12 uses the 32-bit `time_t`
  system calls, so `CONFIG_COMPAT_32BIT_TIME`.
- The config partition gave "compression type 0x07 not available": the vendor
  kernel writes it with zlib, rtime and lzo, so all three JFFS2 compressors.
- `/etc/dropbear` gave EIO: overlayfs needs xattrs on its tmpfs upper layer to
  make an opaque directory over the base image's symlink, so
  `CONFIG_TMPFS_XATTR`.
- No `/config` or `/sdcard` mount points on the read-only root, and an empty
  `lib/modules/3.10.14` made the init scripts take the 3.10 paths
  (`build-rootfs.py`, `build.sh`, S20wifi, S50camera).
- No SSH keys: S10config installs `/config/overlay` before S40sshd replaced
  the base image's dangling `/etc/dropbear` link, and `/root` was read-only.
  S10config now replaces the link, and S00rootfs gives `/root` a RAM layer.

**The camera** (step 6, 2026-10-28):

- The sensor did not answer on I2C ("no sensor on I2C", reading the chip ID
  gave -EIO). Its MCLK pin (PA15) was in the ISP's pin group, set up only
  when the ISP driver probes, after the sensor. The sensor node now has the
  `cim-mclk` group itself.
- Streaming started but no frame came, and every VIC and ISP register read 0:
  the ISP clock gate (CLKGR0 bit 23) was closed. The kernel has no
  `CONFIG_PM`, so `pm_runtime_resume_and_get()` succeeds without calling the
  driver's resume, which enables the clocks. `t20-isp` now enables them in
  probe, like `jxf2x` powers the sensor.
- Then: JX-F22 found, 1920x1080 NV12 at 24.6 fps, the DS1 output-end
  interrupt (source 50 on line 13) once per frame. `v4l2grab`'s auto exposure
  settles at mean Y 105 indoors (exposure 1346 lines, the maximum at 25 fps,
  analog gain code 71). The picture is right side up, nearly colourless (a sepia cast: white balance gains 1.0, no
  saturation) and noisy, with no gamma, as expected.
- The TCU failed with -ENODEV ("Unable to start CPU timers: -19"), so the
  watchdog, a TCU child, was never probed. Its interrupt domain is
  `CONFIG_INGENIC_TCU_IRQ`, on by default for Ingenic but off in tinyconfig.
  With it, `/dev/watchdog` resets the camera when not fed (tested by closing
  it without the magic character).

**U-Boot's SD update on every boot**: with a `demo.bin` on the SD card, U-Boot
runs its update check at each boot, whether or not the setup button is held.
On this camera it logs "FWGRADEUP not find", "gradeup check fail", then
"addr align as 10000 / sfc erase error", and boots normally: nothing is
erased. Keep only a demo.bin meant for recovery on the card.

**Open**:

- An 8 GB SDHC card (SMI-S) enumerated as "high speed" and read only zeros,
  from sector 0 on, without errors. A 128 GB SDXC card reads correctly in
  the same camera. Small reads at default speed (SCR, CMD6) worked on both
  cards. The difference only shows on 512-byte block reads at 48 MHz, so
  test that card at 24 MHz before suspecting the PIO code.

## Hardware test plan

**Before anything**: an SD card with a known-good `demo.bin` (the
vendor-kernel image, built at the tag `vendor-kernel`, OpenMiko's kernel) and
the setup-button procedure tested on this camera. A serial console (UART on ttyS1, 115200 8N1) is strongly recommended:
without it a kernel that does not reach WiFi is a black box. With it, a test
kernel boots from RAM through U-Boot ([Bring-up on hardware](#bring-up-on-hardware)).

**Rollback** (automatic, needs the SD card in the camera): `image/flash.sh`
saves the image the camera runs (kernel partition and the root partition's
first 274 blocks, as a demo.bin) to `/sdcard/rollback/image.bin` before it
writes anything. Every boot of the new kernel is then a trial: unless `rollback
keep` runs on the camera within 10 minutes of boot, or by the third boot, it
writes the saved image back and reboots into it (`/usr/sbin/rollback`,
`S15rollback`). During a trial, `/sdcard/rollback/trial.txt` gets dmesg, the
syslog, `ip addr` and `lsmod` every minute, and `/sdcard/rollback/log` says what
happened, so a kernel that boots without WiFi leaves its log on the card.
`rollback status` shows the time left, `rollback now` rolls back at once. It
cannot help a kernel that hangs before userspace or cannot read the SD card:
that still needs the recovery below.

**Recovery**: power off, put the known-good `demo.bin` on the SD card, hold the
setup button, power on (README, "Install"). The bootloader rewrites the kernel
partition and the first 274 blocks of the root partition and the camera boots
OpenMiko's kernel again. The config partition is not touched by either path,
but see the JFFS2 risk below.

1. **Serial first boot** (`image/flash.sh` from a running camera, which
   arms the rollback; `demo.bin` from `image/build.sh` and the setup
   button do not). Expected on ttyS1: U-Boot
   `## Booting kernel ... LZMA ... OK`, then earlycon output from the first line
   of the kernel. Check: `Linux version 6.18.59`, `T20` as system type, the CPU line
   (`Ingenic XBurst`), the clock rates (`cat /sys/kernel/debug/clk/clk_summary` is not
   built; compare `cpu` 860 MHz with `/proc/cpuinfo` BogoMIPS), timer interrupts
   (`grep -i ost /proc/interrupts` growing), `cat /proc/mtd` (six partitions, erase
   size 00008000), squashfs mounted as `/`.
2. **Flash and config**: `mount | grep config` (JFFS2 on mtdblock3 without errors in
   `dmesg`), `ls /config/overlay/etc`. Do not write `/config` until this is clean.
3. **GPIOs and LEDs**: `echo 1 > /sys/class/leds/led_blue/brightness`, the IR cut
   filter through uvcd's day/night switch or by hand (GPIO 25/26 pulses), IR LEDs
   (GPIO 49). Without anyone at the camera: stop uvcd and grab frames with
   `v4l2grab` at a fixed exposure, gain and white balance (`EXPOSURE`, `GAIN`,
   `CTRLS="whitebalanceautomatic=0 ..."`) with the filter in, out, and out
   with the LEDs on; the mean luma and colour show each one move.
4. **SD card**: insert, `dmesg` for `mmc0: new ... card`, `mount /dev/mmcblk0p1`,
   read and write a file.
5. **WiFi**: `modprobe 8189fs`, `ip link` shows wlan0 with the camera's MAC, S20wifi
   associates, DHCP, `ssh` in. Then the watchdog: uvcd arms it; `killall -STOP uvcd`
   must reboot the camera.
6. **Camera** (with SSH up, since a mistake here can hang the SoC): S50camera
   loads `t20-isp` and `jxf2x` at boot; `dmesg` shows `jxf22` or `jxf23`, and
   `/dev/video0` and two `/dev/v4l-subdev*` exist. `v4l2grab
   /sdcard/f.nv12 100` streams 100 frames: it should report about 25 fps and a
   mean Y that settles near 110 as its auto exposure works. Convert the saved
   frame with `ffmpeg -f rawvideo -pix_fmt nv12 -s 1920x1080 -i f.nv12 f.png`:
   expect a dark, flat, unbalanced picture (no gamma, white balance or noise
   reduction yet). Failures to report: no frame in 2 s (interrupt routing or
   the input port), DMA alarms, a green or striped picture (writer format or
   Bayer order), a hang (register access with a clock off).
7. **Microphone**: `audiorec /tmp/a.wav 10 16000 2` with uvcd stopped
   (`killall uvcd`; it restarts in 5 s): 10 s of samples must take about 10
   s (a fast or slow clock shows here; it was 8.5 s with the wrong PLL), and
   a 1 kHz tone played near the camera must come out at 1 kHz in the right
   channel. Then `test_audio` (uvcd's path: high-pass, gain, AAC) and
   `ffmpeg -i /tmp/audio.aac`: a quiet room near -46 dBFS, no DC. Finally
   listen in Protect: room sound audible, voices clear, not slowed.
8. **Speaker** (needs a camera with its speaker connected, or a scope on
   the codec's output and a meter on PB31): `cat /proc/asound/pcm` must
   show "playback 1 : capture 1". With uvcd running (the microphone open at
   16 kHz) `audioplay tone 1000 3 0.25`: a 1 kHz tone for 3 s, no loud pop
   at either end, uvcd's audio uninterrupted; GPIO 63 high while it plays
   and low after (`/sys/kernel/debug/gpio`). `audioplay tone 1000 3 0.25
   48000` must sound the same (the OSS layer resamples to 16 kHz). With
   uvcd stopped, `audioplay tone 440 2 0.25 8000` and `48000`: the pitch
   must not change with the rate. Failures to report: silence with GPIO 63
   high (the DAC sequence or the channel), with it low (the DAPM route),
   half or double pitch (the AIC's mono-to-stereo), no card at all (the
   amplifier module or the routing names; then the microphone is gone
   too).
9. **Back to OpenMiko's kernel** once, with the vendor-kernel `demo.bin` and
   the setup button, to prove the way back; and this kernel's `demo.bin` the
   same way, which a new camera's install needs (`make-sdcard.sh`).

**Risks on another camera** (the first one boots, so these are about board
differences):

- **No output at all**: a fault before the console. Earlycon is on; U-Boot's
  own messages show whether it accepted the image. Recovery: demo.bin, or
  U-Boot over serial.
- **Another flash chip**: one without a 32 KiB erase in its SFDP table falls
  back to 64 KiB, and JFFS2 may then treat the config partition's blocks as
  dirty and erase them: WiFi settings lost, no SSH. Keep
  `wpa_supplicant.conf` under `/sdcard/config/overlay/etc/` on the SD card;
  S10config imports it at boot. `cat /proc/mtd` must show erase size 00008000.
- **WiFi not coming up**, which loses SSH: another board revision may power the
  WiFi from another GPIO. Its U-Boot log names it (`wifi_enable_gpio`). With
  serial, `dmesg | grep mmc1` shows whether the card enumerates.
- **No camera in uvcd**: expected. uvcd starts, finds no `/proc/jz/sinfo/info`,
  logs it and keeps restarting every 5 s; WiFi, SSH and the LEDs work. It
  fails before it arms the watchdog. Our camera drivers are loaded at boot
  for `v4l2grab`.

## Building

```sh
uvc/kernel/build.sh          # third_party/kernel/ (sources), build/kernel/out/
uvc/image/build.sh           # build/image/{uImage,root.sqfs,demo.bin}
uvc/image/flash.sh 192.168.1.9
```

Host: Linux x86_64 with make, gcc, flex, bison, bc, python3, xz-utils, git, curl,
kmod (depmod) and squashfs-tools (sqfstar). A clean kernel build takes about 15
minutes on 4 cores. Only `kernel/build.sh` needs Linux: it can run in an
`ubuntu:24.04` container with those packages on any x86_64 Docker host, with
`build/kernel/out/` copied back; `image/build.sh` runs on macOS too (zig,
`brew install squashfs`), busybox, dropbear and wpa_supplicant included.
