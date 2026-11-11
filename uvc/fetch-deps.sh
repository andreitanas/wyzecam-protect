#!/bin/sh
# Download pinned third-party sources into third_party/ (gitignored).
set -e
cd "$(dirname "$0")"
mkdir -p third_party
cd third_party

MBEDTLS=3.6.4
CJSON=1.7.18
NCNN=20260526
STB=003501f6d7a8668ce8b6d875e34dd97ad0d5d5b5
DROPBEAR=2026.94
BUSYBOX=1.37.0
VOAAC=0.1.3
OPUS=1.5.2
PVAAC=android-2.2.3_r2
WPA=2.11
LIBNL_TINY=40493a655d8caa2ccf5206dde1e733abe2920432
WPA_SHA256=912ea06f74e30a8e36fbb68064d6cdff218d8d591db0fc5d75dee6c81ac7fc0a
LIBNL_TINY_SHA256=a3f0456006b72352f0ccc9a653eb2428a03bc3ff3c6987a858b0c060ac19b181
DLMALLOC_SHA256=be7be56b40b4b31417e74e77687f9b96127ea6cae534cf236aee40a4c739508d
OPUS_SHA256=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
PVAAC_SHA256=2fbf0561aa449df8492c9ede77a3b3aa4ae9a30745ea7725a46ab7ad7d58efaa
VOAAC_SHA256=ae38610405f862237f6c70360c406297cc4222abf82e86722c505ba74b53a97d
# Signed by the Dropbear release key F734 7EF2 EE2E 07A2 6762 8CA9 4493 1494 F29C 6773
DROPBEAR_SHA256=e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81
BUSYBOX_SHA256=3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4

if [ ! -d mbedtls ]; then
    curl -fsSL "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$MBEDTLS/mbedtls-$MBEDTLS.tar.bz2" | tar xj
    mv "mbedtls-$MBEDTLS" mbedtls
fi

if [ ! -d cjson ]; then
    curl -fsSL "https://github.com/DaveGamble/cJSON/archive/refs/tags/v$CJSON.tar.gz" | tar xz
    mv "cJSON-$CJSON" cjson
fi

# Neural network inference for the object detector (built by the Makefile).
if [ ! -d ncnn ]; then
    curl -fsSL "https://github.com/Tencent/ncnn/archive/refs/tags/$NCNN.tar.gz" | tar xz
    mv "ncnn-$NCNN" ncnn
fi

# AAC-LC encoder for the microphone (Android's, Apache-2.0)
if [ ! -d vo-aacenc ]; then
    curl -fsSL "https://github.com/mstorsjo/vo-aacenc/archive/refs/tags/v$VOAAC.tar.gz" -o vo-aacenc.tar.gz
    echo "$VOAAC_SHA256  vo-aacenc.tar.gz" | shasum -a 256 -c - >/dev/null
    tar xzf vo-aacenc.tar.gz
    rm vo-aacenc.tar.gz
    mv "vo-aacenc-$VOAAC" vo-aacenc
fi

# Opus encoder for the microphone's second track (BSD-3-Clause): Protect's
# mobile apps play the Opus track, the browser the AAC one (docs/protect-streaming.md)
if [ ! -d opus ]; then
    curl -fsSL "https://downloads.xiph.org/releases/opus/opus-$OPUS.tar.gz" -o opus.tar.gz
    echo "$OPUS_SHA256  opus.tar.gz" | shasum -a 256 -c - >/dev/null
    tar xzf opus.tar.gz
    rm opus.tar.gz
    mv "opus-$OPUS" opus
fi

# AAC-LC decoder for talkback (PacketVideo's, from Android 2.2's OpenCORE,
# Apache-2.0, fixed point): Protect's older talk path sends ADTS AAC
# (docs/protect-streaming.md). Only the decoder's directory is kept of the
# 60 MB archive; decoder_aac.cpp is its OpenCORE wrapper, not built.
if [ ! -d pv-aacdec ]; then
    curl -fsSL "https://github.com/aosp-mirror/platform_external_opencore/archive/refs/tags/$PVAAC.tar.gz" -o opencore.tar.gz
    echo "$PVAAC_SHA256  opencore.tar.gz" | shasum -a 256 -c - >/dev/null
    mkdir pv-aacdec.tmp
    tar xzf opencore.tar.gz -C pv-aacdec.tmp --strip-components=1 \
        "platform_external_opencore-$PVAAC/codecs_v2/audio/aac/dec/src" \
        "platform_external_opencore-$PVAAC/codecs_v2/audio/aac/dec/include" \
        "platform_external_opencore-$PVAAC/NOTICE"
    rm opencore.tar.gz
    mkdir pv-aacdec
    mv pv-aacdec.tmp/codecs_v2/audio/aac/dec/src pv-aacdec.tmp/codecs_v2/audio/aac/dec/include \
        pv-aacdec.tmp/NOTICE pv-aacdec/
    rm -r pv-aacdec.tmp pv-aacdec/src/decoder_aac.cpp pv-aacdec/include/decoder_aac.h
fi

# stb_image_write: JPEG encoding of detection crops.
if [ ! -d stb ]; then
    mkdir stb
    curl -fsSL "https://raw.githubusercontent.com/nothings/stb/$STB/stb_image_write.h" -o stb/stb_image_write.h
fi

# The camera's SSH server (built by tools/build-dropbear.sh): the base
# image's is from 2015 and its libcrypt has no SHA-512 crypt.
if [ ! -d dropbear ]; then
    curl -fsSL "https://matt.ucc.asn.au/dropbear/releases/dropbear-$DROPBEAR.tar.bz2" -o dropbear.tar.bz2
    echo "$DROPBEAR_SHA256  dropbear.tar.bz2" | shasum -a 256 -c - >/dev/null
    tar xjf dropbear.tar.bz2
    rm dropbear.tar.bz2
    mv "dropbear-$DROPBEAR" dropbear
fi

# The camera's shell, init and tools (GPL-2.0), built by tools/build-busybox.sh
if [ ! -d busybox ]; then
    curl -fsSL "https://busybox.net/downloads/busybox-$BUSYBOX.tar.bz2" -o busybox.tar.bz2
    echo "$BUSYBOX_SHA256  busybox.tar.bz2" | shasum -a 256 -c - >/dev/null
    tar xjf busybox.tar.bz2
    rm busybox.tar.bz2
    mv "busybox-$BUSYBOX" busybox
fi

# The camera's WiFi supplicant (BSD-3-Clause, built by
# tools/build-wpa-supplicant.sh)
if [ ! -d wpa_supplicant ]; then
    curl -fsSL "https://w1.fi/releases/wpa_supplicant-$WPA.tar.gz" -o wpa_supplicant.tar.gz
    echo "$WPA_SHA256  wpa_supplicant.tar.gz" | shasum -a 256 -c - >/dev/null
    tar xzf wpa_supplicant.tar.gz
    rm wpa_supplicant.tar.gz
    mv "wpa_supplicant-$WPA" wpa_supplicant
fi

# OpenWrt's small netlink library (LGPL-2.1), which wpa_supplicant's nl80211
# driver links statically in place of libnl
if [ ! -d libnl-tiny ]; then
    curl -fsSL "https://github.com/openwrt/libnl-tiny/archive/$LIBNL_TINY.tar.gz" -o libnl-tiny.tar.gz
    echo "$LIBNL_TINY_SHA256  libnl-tiny.tar.gz" | shasum -a 256 -c - >/dev/null
    tar xzf libnl-tiny.tar.gz
    rm libnl-tiny.tar.gz
    mv "libnl-tiny-$LIBNL_TINY" libnl-tiny
fi

# Yolo-Fastest 1.1 (COCO, ncnn format). Its detection layer's built-in
# confidence cutoff is lowered from 0.55 to 0.30; uvcd applies its own
# thresholds and confirms detections over time.
if [ ! -d models ]; then
    mkdir models
    M=https://raw.githubusercontent.com/dog-qiuqiu/Yolo-Fastest/master/sample/ncnn/model
    curl -fsSL "$M/yolo-fastest-1.1.bin" -o models/yolo-fastest-1.1.bin
    curl -fsSL "$M/yolo-fastest-1.1.param" |
        sed 's/ 2=5.500000e-01 / 2=3.000000e-01 /' > models/yolo-fastest-1.1.param
fi

echo "Done."

# The camera's malloc, version 2.8.6 (MIT-0): zig's libc has one that spins
# (src/camera_malloc.c)
if [ ! -f dlmalloc/malloc.c ]; then
    mkdir -p dlmalloc
    curl -fsSL "https://gee.cs.oswego.edu/pub/misc/malloc.c" -o dlmalloc/malloc.c.tmp
    echo "$DLMALLOC_SHA256  dlmalloc/malloc.c.tmp" | shasum -a 256 -c - >/dev/null
    mv dlmalloc/malloc.c.tmp dlmalloc/malloc.c
fi
