// Talkback: a listener thread that turns datagrams into samples (talkdec.c)
// and a player thread that writes them to the speaker, with a ring of
// samples between them as the jitter buffer.

#include "talkback.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio.h"
#include "talkdec.h"
#include "util.h"

#define SPEAKER "/dev/dsp"
#define RING 8192                          // samples, a power of two: 512 ms
#define CHUNK (TALK_RATE * 20 / 1000)      // samples a write
#define PREFILL (TALK_RATE * 80 / 1000)    // waiting before a talk starts playing
#define FILL_MAX (TALK_RATE * 300 / 1000)  // more than this waiting is latency: the oldest go,
#define FILL_BACK (TALK_RATE * 100 / 1000) // down to this
#define IDLE_MS 2000     // without audio the talk is over: the speaker is closed
#define MIC_TAIL_MS 300  // the microphone stays muted this long after the last sample

// --- the speaker ----------------------------------------------------------
//
// The one place that knows the device: our kernel's ALSA playback through
// its OSS emulation, as the microphone (audio.c). The microphone's thread
// holds /dev/dsp open for reading; this is a second open, for writing,
// which ALSA's OSS layer allows as the two directions are separate
// streams. The codec has one sample clock for both, so the rate asked for
// is the microphone's (docs/kernel-modern.md, Speaker). Opening powers the
// DAC and the amplifier up (about 110 ms) and closing powers them down, so
// the device is held for a talk, not for a packet.

#if defined(__linux__)

#include <sys/soundcard.h>

// The fd, or -1. *channels: what the device takes, 1 or 2.
static int pcm_open(const char *path, int rate, int *channels) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    // Four 1 KiB fragments: a write blocks with 128 ms of mono samples
    // queued, should the samples ever come faster than they play
    int frag = 4 << 16 | 10, fmt = AFMT_S16_LE, ch = 1, r = rate;
    ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &frag);
    if (ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) < 0 || fmt != AFMT_S16_LE ||
        ioctl(fd, SNDCTL_DSP_CHANNELS, &ch) < 0 || ch < 1 || ch > 2 ||
        ioctl(fd, SNDCTL_DSP_SPEED, &r) < 0 || r != rate) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    *channels = ch;
    return fd;
}

// Blocks while the device's queue is full
static int pcm_write(int fd, const int16_t *mono, int n, int channels) {
    int16_t stereo[CHUNK * 2];
    if (channels == 2) {
        for (int i = 0; i < n; i++)
            stereo[2 * i] = stereo[2 * i + 1] = mono[i];
        mono = stereo;
    }
    // Not util.c's write_all, which is send(): for sockets
    const char *p = (const char *)mono;
    size_t len = n * channels * sizeof(mono[0]);
    while (len) {
        ssize_t w = write(fd, p, len);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        p += w;
        len -= w;
    }
    return 0;
}

// The device's block in samples: it plays whole blocks only (the OSS layer
// hands the driver a block when it is full; 64 ms here), and stops with a
// gap of a tenth of a second (the DAC powers down and up) when the next
// one is not full in time
static int pcm_block(int fd, int channels) {
    int bytes = 0;
    if (ioctl(fd, SNDCTL_DSP_GETBLKSIZE, &bytes) < 0 || bytes <= 0)
        return CHUNK;
    return bytes / (2 * channels);
}

// Plays out what is queued, then powers the speaker down
static void pcm_close(int fd) { close(fd); }

#else // no OSS on this host

static int pcm_open(const char *path, int rate, int *channels) {
    errno = ENODEV;
    return -1;
}
static int pcm_write(int fd, const int16_t *mono, int n, int channels) { return -1; }
static int pcm_block(int fd, int channels) { return CHUNK; }
static void pcm_close(int fd) {}

#endif

// --- the ring -------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int16_t ring[RING];
static unsigned rd, wr, dropped; // sample counts, guarded by lock; wr - rd are waiting
static volatile int running;
static volatile int format_opus;
static volatile int gain = 32768; // Q15; 0: the speaker is switched off
static pthread_t rx_thread, play_thread;
static int sock = -1;

// Decoded samples, from the listener
static void sink(void *ctx, const int16_t *pcm, int n) {
    int g = gain;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++)
        ring[wr++ % RING] = pcm[i] * g >> 15;
    if (wr - rd > FILL_MAX) {
        // They came faster than the speaker plays (a burst after a stall,
        // or the sender's clock): skip ahead rather than fall behind
        dropped += wr - rd - FILL_BACK;
        rd = wr - FILL_BACK;
    }
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
}

static void *play_main(void *arg) {
    int16_t chunk[CHUNK];
    int warned = 0;
    for (;;) {
        pthread_mutex_lock(&lock);
        while (running && wr - rd < PREFILL)
            pthread_cond_wait(&cond, &lock);
        pthread_mutex_unlock(&lock);
        if (!running)
            break;
        int channels, fd = pcm_open(SPEAKER, TALK_RATE, &channels);
        if (fd < 0) {
            // No speaker (yet): say so once, let the audio go, try again
            if (!warned)
                log_warn("talkback: cannot play on %s at %d Hz: %s", SPEAKER, TALK_RATE, strerror(errno));
            warned = 1;
            sleep_ms(1000);
            pthread_mutex_lock(&lock);
            rd = wr;
            pthread_mutex_unlock(&lock);
            continue;
        }
        warned = 0;
        log_info("talkback: playing (%d channel%s)", channels, channels > 1 ? "s" : "");
        // Half duplex: the microphone would hear the speaker next to it,
        // and the talker their own voice a second later
        int muted = 1, in_gap = 0;
        unsigned played = 0, gaps = 0;
        audio_duck(1);
        pthread_mutex_lock(&lock);
        dropped = 0;
        pthread_mutex_unlock(&lock);
        // The device is kept two and a half blocks ahead: samples come at
        // the pace they play, so a start of silence that long stays queued
        // in front of them, and the next block is full before the one
        // playing ends, packets half a block late included. What is queued
        // is reckoned from the clock: the device's own count moves a block
        // at a time.
        int block = pcm_block(fd, channels), err = 0;
        int64_t written = 0;
        memset(chunk, 0, sizeof(chunk));
        for (int lead = block * 5 / 2; lead > 0 && !err; lead -= CHUNK) {
            int n = lead < CHUNK ? lead : CHUNK;
            err = pcm_write(fd, chunk, n, channels);
            written += n;
        }
        int64_t start = mono_ms(), last = start; // it plays from the first block on
        while (running && !err) {
            pthread_mutex_lock(&lock);
            int n = wr - rd > CHUNK ? CHUNK : (int)(wr - rd);
            for (int i = 0; i < n; i++)
                chunk[i] = ring[rd++ % RING];
            pthread_mutex_unlock(&lock);
            int64_t now = mono_ms();
            if (n) {
                last = now;
                played += n;
                in_gap = 0;
                if (!muted)
                    audio_duck(muted = 1);
            } else {
                if (now - last > IDLE_MS)
                    break; // the talk is over
                if (muted && now - last > MIC_TAIL_MS)
                    audio_duck(muted = 0);
                if (written - (now - start) * (TALK_RATE / 1000) > block + 2 * CHUNK) {
                    sleep_ms(5); // the block after the one playing will be full
                    continue;
                }
                // It is about to run dry (late packets, a pause in speech):
                // silence keeps it running, and what comes late plays late
                gaps += !in_gap;
                in_gap = 1;
                memset(chunk, 0, sizeof(chunk));
                n = CHUNK;
            }
            err = pcm_write(fd, chunk, n, channels);
            written += n;
        }
        if (err)
            log_warn("talkback: writing to %s: %s", SPEAKER, strerror(errno));
        pcm_close(fd);
        audio_duck(0);
        pthread_mutex_lock(&lock);
        unsigned d = dropped;
        pthread_mutex_unlock(&lock);
        log_info("talkback: stopped: %u ms played, %u gaps, %u ms skipped", played / (TALK_RATE / 1000),
                 gaps, d / (TALK_RATE / 1000));
    }
    return NULL;
}

static void *rx_main(void *arg) {
    static uint8_t packet[2048];
    struct talkdec *dec = arg;
    int active = 0, setting = 0, opus = 0;
    int64_t last = 0;
    while (running) {
        struct pollfd p = {.fd = sock, .events = POLLIN};
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = poll(&p, 1, 500) > 0 ? recvfrom(sock, packet, sizeof(packet), 0, (void *)&from, &flen) : 0;
        int64_t now = mono_ms();
        if (n <= 0) {
            if (active && now - last > IDLE_MS) {
                // The talk is over; less than a prefill may be left waiting
                talkdec_reset(dec);
                active = 0;
                pthread_mutex_lock(&lock);
                rd = wr;
                pthread_mutex_unlock(&lock);
            }
            continue;
        }
        if (!active || setting != format_opus) {
            // A talk starts. Protect has said which format it sends; a first
            // datagram that is plainly the other is believed over that.
            if (active)
                talkdec_reset(dec);
            active = 1;
            setting = format_opus;
            int is = talkdec_format(packet, n);
            opus = is < 0 ? setting : is;
            log_info("talkback: audio from %s, %s%s", inet_ntoa(from.sin_addr),
                     opus ? "Opus in RTP" : "ADTS AAC", opus == setting ? "" : " (not the format Protect set)");
        }
        last = now;
        if (!gain)
            continue;
        if (opus)
            talkdec_rtp(dec, packet, n);
        else
            talkdec_adts(dec, packet, n);
    }
    talkdec_free(dec);
    return NULL;
}

int talkback_start(void) {
    if (running)
        return 0;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(TALKBACK_PORT)};
    struct talkdec *dec = talkdec_new(sink, NULL);
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (!dec || sock < 0 || bind(sock, (void *)&addr, sizeof(addr)) < 0) {
        log_warn("talkback: UDP port %d: %s", TALKBACK_PORT, strerror(errno));
        if (sock >= 0)
            close(sock);
        sock = -1;
        if (dec)
            talkdec_free(dec);
        return -1;
    }
    running = 1;
    pthread_create(&rx_thread, NULL, rx_main, dec);
    pthread_create(&play_thread, NULL, play_main, NULL);
    log_info("talkback: listening on UDP port %d", TALKBACK_PORT);
    return 0;
}

void talkback_stop(void) {
    if (!running)
        return;
    pthread_mutex_lock(&lock);
    running = 0;
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(rx_thread, NULL);
    pthread_join(play_thread, NULL);
    close(sock);
    sock = -1;
}

void talkback_format(int opus) {
    if (opus != format_opus)
        log_info("talkback: Protect's next talk is %s", opus ? "Opus in RTP" : "ADTS AAC");
    format_opus = opus;
}

void talkback_volume(int enabled, int volume) {
    int v = !enabled || volume < 0 ? 0 : volume > 100 ? 100 : volume;
    // The square: nearer to how loud a setting sounds than the plain ratio
    gain = v * v * 32768 / 10000;
}
