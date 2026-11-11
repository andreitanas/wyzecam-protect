// Talkback's decoding (src/talkdec.c) on the host: the resampler, RTP
// reordering, and both of Protect's formats end to end, from an encoder
// here (vo-aacenc with ADTS headers, libopus in RTP packets) through lost,
// swapped and re-cut datagrams to 16 kHz samples.
//   build/test_talkback                 the tests, and each decoder's CPU time
//       (build/test_talkback-mipsel gives the camera's)
//   build/test_talkback listen aac|opus out.raw [seconds]
//       takes the place of the camera for tools/talkback_send.py: listens on
//       talkback's UDP port and writes what it decodes (16-bit mono 16 kHz)

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include "cmnMemory.h"
#include "opus.h"
#include "talkback.h"
#include "talkdec.h"
#include "util.h"
#include "voAAC.h"

static int failures;
#define CHECK(cond, ...) \
    do { \
        if (!(cond)) { \
            printf("FAIL: " __VA_ARGS__); \
            printf("\n"); \
            failures++; \
        } \
    } while (0)

static double cpu_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); // CPU time: uvcd may be running too
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void tone(int16_t *out, int n, int rate, double hz, double amplitude) {
    for (int i = 0; i < n; i++)
        out[i] = (int16_t)lrint(amplitude * sin(2 * M_PI * hz * i / rate));
}

// The amplitude of the hz component of pcm, and of everything else (RMS x sqrt 2)
static void measure(const int16_t *pcm, int n, int rate, double hz, double *amp, double *rest) {
    double s = 0, c = 0, total = 0;
    for (int i = 0; i < n; i++) {
        double w = 2 * M_PI * hz * i / rate;
        s += pcm[i] * sin(w);
        c += pcm[i] * cos(w);
        total += (double)pcm[i] * pcm[i];
    }
    *amp = 2 * sqrt(s * s + c * c) / n;
    double r = 2 * total / n - *amp * *amp;
    *rest = r > 0 ? sqrt(r) : 0;
}

// With packets lost the tone's phase steps at each hole, which the measure
// over the whole takes for noise: the share of 50 ms pieces that hold the
// tone at amplitude, clean
static double clean_share(const int16_t *pcm, int n, double hz, double amplitude) {
    int pieces = 0, clean = 0;
    for (int at = 0; at + 800 <= n; at += 800, pieces++) {
        double amp, rest;
        measure(pcm + at, 800, TALK_RATE, hz, &amp, &rest);
        clean += fabs(amp - amplitude) < amplitude / 5 && rest < amplitude / 5;
    }
    return pieces ? (double)clean / pieces : 0;
}

// --- collecting the decoder's output ---------------------------------------

static int16_t got[TALK_RATE * 12];
static int ngot;

static void collect(void *ctx, const int16_t *pcm, int n) {
    if (ngot + n > (int)(sizeof(got) / sizeof(got[0])))
        n = sizeof(got) / sizeof(got[0]) - ngot;
    memcpy(got + ngot, pcm, n * sizeof(pcm[0]));
    ngot += n;
}

// --- the resampler ----------------------------------------------------------

static void test_resampler(void) {
    static const int rates[] = {8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000};
    static int16_t in[48000], out[TALK_RATE + 64];
    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        int rate = rates[r];
        struct resampler rs = {0};
        CHECK(resampler_init(&rs, rate) == 0, "resampler_init(%d)", rate);
        // One second of a 1 kHz tone, in blocks of odd sizes
        tone(in, rate, rate, 1000, 10000);
        int n = 0;
        for (int at = 0, block = 1; at < rate; at += block, block = block * 7 % 1021 + 1) {
            if (block > rate - at)
                block = rate - at;
            n += resample(&rs, in + at, block, out + n);
        }
        double amp, rest;
        measure(out + 100, n - 200, TALK_RATE, 1000, &amp, &rest);
        printf("resample %5d -> %d: %d samples, 1 kHz at %.0f of 10000, the rest %.1f\n", rate,
               TALK_RATE, n, amp, rest);
        CHECK(abs(n - TALK_RATE) <= RESAMPLE_TAPS, "%d Hz: %d samples from a second", rate, n);
        CHECK(fabs(amp - 10000) < 100 && rest < 30, "%d Hz: tone %.0f, rest %.1f", rate, amp, rest);
        // What 16 kHz cannot carry must not come back as an alias
        if (rate > 20000) {
            resampler_free(&rs);
            resampler_init(&rs, rate);
            tone(in, rate, rate, 9500, 10000);
            n = 0;
            for (int at = 0; at < rate; at += 1000)
                n += resample(&rs, in + at, rate - at < 1000 ? rate - at : 1000, out + n);
            measure(out + 100, n - 200, TALK_RATE, 6500, &amp, &rest);
            double all = sqrt(amp * amp + rest * rest);
            printf("resample %5d -> %d: a 9.5 kHz tone leaves %.0f of 10000\n", rate, TALK_RATE, all);
            CHECK(all < 150, "%d Hz: 9.5 kHz aliases at %.0f", rate, all);
        }
        resampler_free(&rs);
    }
    struct resampler rs = {0};
    CHECK(resampler_init(&rs, 96000) < 0, "96 kHz accepted");
}

// --- RTP order ---------------------------------------------------------------

static char trace[256];

// Payloads are one byte, a letter; lost packets are traced as their number
static void trace_emit(void *ctx, const uint8_t *data, size_t len, const uint8_t *after,
                       size_t after_len) {
    char *t = trace + strlen(trace);
    if (data)
        sprintf(t, "%c", data[0]);
    else
        sprintf(t, "(%d lost before %c)", (int)len, after ? after[0] : '?');
}

// seqs: the sequence numbers as they arrive; packet n carries 'a' + n % 26
static void order_case(const char *name, const int *seqs, int n, const char *want) {
    struct rtp_order o = {0};
    trace[0] = 0;
    for (int i = 0; i < n; i++) {
        uint8_t payload = 'a' + seqs[i] % 26;
        rtp_order_push(&o, (uint16_t)seqs[i], &payload, 1, trace_emit, NULL);
    }
    printf("rtp order, %s: %s\n", name, trace);
    CHECK(!strcmp(trace, want), "%s: got %s, want %s", name, trace, want);
}

static void test_rtp_order(void) {
#define CASE(name, want, ...) \
    do { \
        static const int s[] = {__VA_ARGS__}; \
        order_case(name, s, sizeof(s) / sizeof(s[0]), want); \
    } while (0)
    CASE("in order", "abcde", 26, 27, 28, 29, 30);
    CASE("two swapped", "abcde", 26, 28, 27, 29, 30);
    CASE("one late by two", "abcde", 26, 28, 29, 27, 30);
    CASE("a copy", "abcd", 26, 27, 27, 28, 26, 29);
    // Given up when three wait behind the gap
    CASE("one lost", "a(1 lost before c)cdef", 26, 28, 29, 30, 31);
    CASE("two lost", "a(2 lost before d)defg", 26, 29, 30, 31, 32);
    CASE("lost and swapped", "a(1 lost before c)cdef", 26, 29, 28, 30, 31);
    CASE("late after given up", "a(1 lost before c)cdef", 26, 28, 29, 30, 27, 31);
    // 65534, 65535, 0, 1: letters by seq % 26
    CASE("wraps", "opab", 65534, 0, 65535, 1);
    CASE("a new stream", "abmn", 26, 27, 1000, 1001);
#undef CASE
}

// --- Opus in RTP ----------------------------------------------------------------

static size_t rtp_packet(uint8_t *out, int seq, uint32_t ts, const uint8_t *payload, size_t len,
                         int extension) {
    size_t n = 0;
    out[n++] = 0x80 | (extension ? 0x10 : 0);
    out[n++] = 111; // what browsers call Opus
    out[n++] = seq >> 8;
    out[n++] = seq;
    put_u32(out + n, ts);
    put_u32(out + n + 4, 0x1234abcd);
    n += 8;
    if (extension) { // one word, as WebRTC's audio level
        static const uint8_t ext[] = {0xbe, 0xde, 0, 1, 0x10, 0x55, 0, 0};
        memcpy(out + n, ext, sizeof(ext));
        n += sizeof(ext);
    }
    memcpy(out + n, payload, len);
    return n + len;
}

static void test_opus(void) {
    // As a browser sends it: 48 kHz stereo, 20 ms packets, in-band FEC
    enum { RATE = 48000, FRAME = 960, PACKETS = 150 };
    static int16_t pcm[FRAME * 2];
    static uint8_t packets[PACKETS][400];
    static size_t lens[PACKETS];
    int err;
    OpusEncoder *enc = opus_encoder_create(RATE, 2, OPUS_APPLICATION_VOIP, &err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(20));
    for (int p = 0; p < PACKETS; p++) {
        for (int i = 0; i < FRAME; i++)
            pcm[2 * i] = pcm[2 * i + 1] =
                (int16_t)lrint(8000 * sin(2 * M_PI * 440 * (p * FRAME + i) / RATE));
        uint8_t payload[300];
        int len = opus_encode(enc, pcm, FRAME, payload, sizeof(payload));
        lens[p] = rtp_packet(packets[p], 65500 + p, p * FRAME, payload, len, p & 1);
    }
    opus_encoder_destroy(enc);

    struct talkdec *d = talkdec_new(collect, NULL);
    double amp, rest;

    ngot = 0;
    double t0 = cpu_ms();
    for (int p = 0; p < PACKETS; p++)
        talkdec_rtp(d, packets[p], lens[p]);
    double cpu = (cpu_ms() - t0) / (PACKETS * 0.02);
    measure(got + 1600, ngot - 3200, TALK_RATE, 440, &amp, &rest);
    printf("opus, all packets: %d samples, 440 Hz at %.0f of 8000, the rest %.0f; %.1f ms of CPU a second\n",
           ngot, amp, rest, cpu);
    CHECK(ngot == PACKETS * 320, "opus: %d samples from %d packets", ngot, PACKETS);
    CHECK(fabs(amp - 8000) < 800 && rest < 800, "opus: tone %.0f, rest %.0f", amp, rest);

    // Every tenth packet lost: as many samples, the lost ones concealed
    talkdec_reset(d);
    ngot = 0;
    for (int p = 0; p < PACKETS; p++)
        if (p % 10 != 9)
            talkdec_rtp(d, packets[p], lens[p]);
    static int16_t in_order[PACKETS * 320];
    int nin_order = ngot;
    memcpy(in_order, got, ngot * sizeof(got[0]));
    // And with that every seventh swapped with the one after it, a few
    // sent twice, some garbage between: the same samples
    talkdec_reset(d);
    ngot = 0;
    for (int p = 0; p < PACKETS; p++) {
        int q = p % 7 == 3 && p + 1 < PACKETS ? p + 1 : p % 7 == 4 ? p - 1 : p;
        if (q % 10 == 9)
            continue;
        talkdec_rtp(d, packets[q], lens[q]);
        if (q % 13 == 0)
            talkdec_rtp(d, packets[q], lens[q]);
        if (q % 17 == 0)
            talkdec_rtp(d, (const uint8_t *)"\xff\xf1 not RTP at all", 18);
    }
    double clean = clean_share(got, ngot, 440, 8000);
    printf("opus, lost and swapped: %d samples, %.0f%% of them the clean tone\n", ngot, clean * 100);
    CHECK(ngot == nin_order && !memcmp(got, in_order, ngot * sizeof(got[0])),
          "opus: swapped packets decode differently (%d samples, %d in order)", ngot, nin_order);
    // The last packets wait for one that was lost: at most RTP_HOLD short
    CHECK(ngot <= PACKETS * 320 && ngot >= (PACKETS - RTP_HOLD) * 320, "opus with loss: %d samples",
          ngot);
    // 15 concealed packets in 3 s, each off the tone's phase in its piece
    CHECK(clean > 0.5, "opus with loss: %.0f%% clean", clean * 100);
    talkdec_free(d);
}

// --- ADTS AAC ----------------------------------------------------------------------

static VO_MEM_OPERATOR mem = {.Alloc = cmnMemAlloc, .Free = cmnMemFree, .Set = cmnMemSet,
                              .Copy = cmnMemCopy, .Check = cmnMemCheck};

// seconds of a 440 Hz tone at rate as an ADTS stream: its length; ends[i]
// is where frame i ends
static size_t encode_adts(int rate, int channels, int seconds, uint8_t *out, size_t cap, size_t *ends,
                          int *nframes) {
    VO_AUDIO_CODECAPI api;
    VO_HANDLE enc;
    VO_CODEC_INIT_USERDATA user = {.memflag = VO_IMF_USERMEMOPERATOR, .memData = &mem};
    AACENC_PARAM p = {.sampleRate = rate, .bitRate = 32000 * channels, .nChannels = channels,
                      .adtsUsed = 1};
    voGetAACEncAPI(&api);
    api.Init(&enc, VO_AUDIO_CodingAAC, &user);
    if (api.SetParam(enc, VO_PID_AAC_ENCPARAM, &p) != VO_ERR_NONE) {
        printf("FAIL: no AAC encoder for %d Hz\n", rate);
        failures++;
        return 0;
    }
    static int16_t pcm[1024 * 2];
    size_t len = 0;
    *nframes = 0;
    for (int f = 0; f < seconds * rate / 1024; f++) {
        for (int i = 0; i < 1024; i++)
            for (int c = 0; c < channels; c++)
                pcm[i * channels + c] = (int16_t)lrint(8000 * sin(2 * M_PI * 440 * (f * 1024 + i) / rate));
        VO_CODECBUFFER in = {.Buffer = (uint8_t *)pcm, .Length = 1024 * 2 * channels};
        VO_CODECBUFFER o = {.Buffer = out + len, .Length = cap - len};
        VO_AUDIO_OUTPUTINFO info = {0};
        api.SetInputData(enc, &in);
        if (api.GetOutputData(enc, &o, &info) != VO_ERR_NONE)
            continue;
        len += o.Length;
        ends[(*nframes)++] = len;
    }
    api.Uninit(enc);
    return len;
}

static void test_aac(int rate, int channels) {
    static uint8_t stream[200000];
    static size_t ends[400];
    int nframes;
    enum { SECONDS = 4 };
    size_t len = encode_adts(rate, channels, SECONDS, stream, sizeof(stream), ends, &nframes);
    if (!len)
        return;
    struct talkdec *d = talkdec_new(collect, NULL);
    double amp, rest;
    int whole = (int)((int64_t)nframes * 1024 * TALK_RATE / rate);

    // A frame a datagram, as Protect's senders cut it
    ngot = 0;
    double t0 = cpu_ms();
    for (int f = 0; f < nframes; f++)
        talkdec_adts(d, stream + (f ? ends[f - 1] : 0), ends[f] - (f ? ends[f - 1] : 0));
    double cpu = (cpu_ms() - t0) / (nframes * 1024.0 / rate);
    measure(got + 1600, ngot - 3200, TALK_RATE, 440, &amp, &rest);
    printf("aac %d Hz x%d, a frame a datagram: %d frames, %d samples, 440 Hz at %.0f of 8000, the rest %.0f; "
           "%.1f ms of CPU a second\n",
           rate, channels, nframes, ngot, amp, rest, cpu);
    CHECK(abs(ngot - whole) <= RESAMPLE_TAPS, "aac %d: %d samples, expected %d", rate, ngot, whole);
    CHECK(fabs(amp - 8000) < 800 && rest < 800, "aac %d: tone %.0f, rest %.0f", rate, amp, rest);

    // The same bytes cut every 100: the same samples
    static int16_t first[sizeof(got) / sizeof(got[0])];
    int nfirst = ngot;
    memcpy(first, got, ngot * sizeof(got[0]));
    talkdec_reset(d);
    ngot = 0;
    for (size_t at = 0; at < len; at += 100)
        talkdec_adts(d, stream + at, len - at < 100 ? len - at : 100);
    CHECK(ngot == nfirst && !memcmp(first, got, ngot * sizeof(got[0])),
          "aac %d: cut every 100 bytes it decodes differently (%d samples, %d)", rate, ngot, nfirst);

    // Datagrams lost, of both cuts: the frames around the hole are found
    // again, and the tone is there for the rest
    talkdec_reset(d);
    ngot = 0;
    int sent = 0;
    for (int f = 0; f < nframes; f++) {
        size_t start = f ? ends[f - 1] : 0, flen = ends[f] - start;
        if (f % 20 == 7)
            continue; // a whole frame
        if (f % 20 == 14) { // the frame in two datagrams, the second lost
            talkdec_adts(d, stream + start, flen / 2);
            continue;
        }
        if (f % 20 == 17) { // in two, the first lost
            talkdec_adts(d, stream + start + flen / 2, flen - flen / 2);
            continue;
        }
        talkdec_adts(d, stream + start, flen);
        sent++;
    }
    double clean = clean_share(got, ngot, 440, 8000);
    int expect = (int)((int64_t)sent * 1024 * TALK_RATE / rate);
    printf("aac %d Hz x%d, datagrams lost: %d of %d frames, %d samples, %.0f%% of them the clean tone\n",
           rate, channels, sent, nframes, ngot, clean * 100);
    CHECK(abs(ngot - expect) <= RESAMPLE_TAPS, "aac %d with loss: %d samples, expected %d", rate, ngot,
          expect);
    // 12 holes in 4 s, each spoiling the piece it is in and maybe the next
    CHECK(clean > 0.65, "aac %d with loss: %.0f%% clean", rate, clean * 100);

    // Not ADTS: nothing, and no harm
    talkdec_reset(d);
    ngot = 0;
    static uint8_t junk[5000];
    for (size_t i = 0; i < sizeof(junk); i++)
        junk[i] = i % 3 ? 0xff : 0xf1 + i % 7;
    for (int i = 0; i < 20; i++)
        talkdec_adts(d, junk + i * 37, 1200 + i * 100);
    printf("aac, junk: %d samples\n", ngot);
    talkdec_free(d);
}

// --- in the camera's place ----------------------------------------------------------

static void collect_file(void *ctx, const int16_t *pcm, int n) { fwrite(pcm, sizeof(pcm[0]), n, ctx); }

static int listen_main(int opus, const char *path, int seconds) {
    FILE *out = fopen(path, "wb");
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(TALKBACK_PORT)};
    if (!out || sock < 0 || bind(sock, (void *)&addr, sizeof(addr)) < 0) {
        perror("listen");
        return 1;
    }
    struct talkdec *d = talkdec_new(collect_file, out);
    printf("UDP port %d, %s, %d s\n", TALKBACK_PORT, opus ? "Opus in RTP" : "ADTS AAC", seconds);
    int packets = 0;
    for (int64_t end = mono_ms() + seconds * 1000; mono_ms() < end;) {
        static uint8_t packet[2048];
        struct pollfd p = {.fd = sock, .events = POLLIN};
        if (poll(&p, 1, 100) <= 0)
            continue;
        ssize_t n = recv(sock, packet, sizeof(packet), 0);
        if (n <= 0)
            continue;
        packets++;
        if (opus)
            talkdec_rtp(d, packet, n);
        else
            talkdec_adts(d, packet, n);
    }
    talkdec_free(d);
    printf("%d datagrams, %ld samples in %s\n", packets, ftell(out) / 2, path);
    fclose(out);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 4 && !strcmp(argv[1], "listen"))
        return listen_main(!strcmp(argv[2], "opus"), argv[3], argc > 4 ? atoi(argv[4]) : 10);
    log_level = LOG_WARN;
    test_resampler();
    test_rtp_order();
    test_opus();
    test_aac(22050, 1); // what Protect asks its clients for
    test_aac(16000, 1); // no resampling
    test_aac(44100, 2);
    if (failures)
        printf("%d FAILED\n", failures);
    else
        printf("OK\n");
    return failures != 0;
}
