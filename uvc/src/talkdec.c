#include "talkdec.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "aacdec.h"
#include "opus.h"
#include "util.h"

#define ADTS_BUF 4096
#define ADTS_FRAME_MAX 1536  // what the decoder takes; a mono frame is at most 768 bytes
#define OPUS_SAMPLES_MAX (TALK_RATE * 120 / 1000)  // an Opus packet is at most 120 ms
#define RTP_JUMP 100  // packets: a step in sequence numbers beyond this is a new stream
#define PLC_MAX 3     // lost packets in a row that are concealed; the rest is a gap

struct talkdec {
    talk_sink sink;
    void *ctx;
    // ADTS: the bytes not yet made into frames, and the stream the decoder
    // and the resampler are set up for
    uint8_t adts[ADTS_BUF];
    size_t adts_len;
    int aac_rate_index, aac_channels; // -1: no decoder yet
    struct resampler rs;
    // RTP and Opus
    struct rtp_order order;
    uint32_t ssrc;
    OpusDecoder *opus;
    int opus_frame; // samples in the last packet decoded
    int frames, bad, lost;
};

// --- sample rate ----------------------------------------------------------

static int gcd(int a, int b) {
    while (b) {
        int t = a % b;
        a = b;
        b = t;
    }
    return a;
}

int resampler_init(struct resampler *r, int in_rate) {
    resampler_free(r);
    if (in_rate < 8000 || in_rate > 48000)
        return -1;
    int g = gcd(in_rate, TALK_RATE);
    r->l = TALK_RATE / g;
    r->m = in_rate / g;
    r->in_rate = in_rate;
    if (r->l == 1 && r->m == 1)
        return 0; // nothing to convert
    if (r->l > 640 || !(r->coef = malloc(r->l * RESAMPLE_TAPS * sizeof(r->coef[0])))) {
        r->in_rate = 0;
        return -1;
    }
    // A low-pass below the lower of the two Nyquist frequencies (cutoff in
    // cycles an input sample), Hann-windowed: 44 dB down a kHz above it
    float fc = 0.45f * (in_rate < TALK_RATE ? in_rate : TALK_RATE) / in_rate;
    for (int p = 0; p < r->l; p++) {
        float h[RESAMPLE_TAPS], sum = 0;
        for (int k = 0; k < RESAMPLE_TAPS; k++) {
            // The tap's distance from the output sample, in input samples
            float x = k - (RESAMPLE_TAPS / 2 - 1) - (float)p / r->l;
            float a = 2 * (float)M_PI * fc * x;
            float sinc = fabsf(a) < 1e-6f ? 1 : sinf(a) / a;
            h[k] = sinc * (0.5f + 0.5f * cosf((float)M_PI * x / (RESAMPLE_TAPS / 2)));
            sum += h[k];
        }
        // Every position passes a constant unchanged
        for (int k = 0; k < RESAMPLE_TAPS; k++) {
            long c = lrintf(h[k] / sum * 32768);
            r->coef[p * RESAMPLE_TAPS + k] = c > 32767 ? 32767 : c;
        }
    }
    return 0;
}

void resampler_free(struct resampler *r) {
    free(r->coef);
    memset(r, 0, sizeof(*r));
}

int resample(struct resampler *r, const int16_t *in, int n, int16_t *out) {
    if (n > RESAMPLE_IN || !r->in_rate)
        return 0;
    if (!r->coef) {
        memcpy(out, in, n * sizeof(in[0]));
        return n;
    }
    // The last call's tail, then this input; r->phase counts from the
    // start of that: whole input samples to the next output's first tap
    // (phase / l) and the position between two samples (phase % l)
    int16_t buf[RESAMPLE_TAPS - 1 + RESAMPLE_IN];
    int have = RESAMPLE_TAPS - 1 + n, made = 0;
    memcpy(buf, r->hist, sizeof(r->hist));
    memcpy(buf + RESAMPLE_TAPS - 1, in, n * sizeof(in[0]));
    for (;;) {
        int start = r->phase / r->l;
        if (start + RESAMPLE_TAPS > have)
            break;
        const int16_t *c = &r->coef[(r->phase % r->l) * RESAMPLE_TAPS], *x = &buf[start];
        int32_t acc = 1 << 14;
        for (int k = 0; k < RESAMPLE_TAPS; k++)
            acc += c[k] * x[k];
        acc >>= 15;
        out[made++] = acc > 32767 ? 32767 : acc < -32768 ? -32768 : acc;
        r->phase += r->m;
    }
    memcpy(r->hist, buf + n, sizeof(r->hist));
    r->phase -= n * r->l;
    return made;
}

// --- ADTS AAC -------------------------------------------------------------

static const int aac_rates[12] = {96000, 88200, 64000, 48000, 44100, 32000,
                                  24000, 22050, 16000, 12000, 11025, 8000};

// An ADTS header of an AAC-LC stream we can play at p (7 bytes there): the
// frame's length with its header, or 0
static size_t adts_header(const uint8_t *p, int *rate_index, int *channels, size_t *header) {
    if (p[0] != 0xff || (p[1] & 0xf6) != 0xf0) // the sync word, layer 0
        return 0;
    *rate_index = p[2] >> 2 & 15;
    *channels = (p[2] & 1) << 2 | p[3] >> 6;
    *header = p[1] & 1 ? 7 : 9; // 9 with a CRC
    size_t len = (p[3] & 3) << 11 | p[4] << 3 | p[5] >> 5;
    int profile = p[2] >> 6; // 1: AAC-LC
    if (profile != 1 || *rate_index < 3 || *rate_index > 11 || *channels < 1 || *channels > 2 ||
        len <= *header || len > *header + ADTS_FRAME_MAX)
        return 0;
    return len;
}

static void aac_frame(struct talkdec *d, const uint8_t *frame, size_t len, int rate_index,
                      int channels) {
    if (rate_index != d->aac_rate_index || channels != d->aac_channels) {
        d->aac_rate_index = d->aac_channels = -1;
        if (aacdec_open(rate_index, channels) < 0 || resampler_init(&d->rs, aac_rates[rate_index]) < 0) {
            log_warn("talkback: no AAC decoder for %d Hz, %d channels", aac_rates[rate_index], channels);
            return;
        }
        d->aac_rate_index = rate_index;
        d->aac_channels = channels;
        log_info("talkback: AAC-LC %d Hz, %d channel%s", aac_rates[rate_index], channels,
                 channels > 1 ? "s" : "");
    }
    int16_t pcm[AACDEC_FRAME], out[AACDEC_FRAME * 2 + 2];
    if (aacdec_decode(frame, len, pcm) != AACDEC_FRAME) {
        d->bad++;
        return;
    }
    d->frames++;
    int n = resample(&d->rs, pcm, AACDEC_FRAME, out);
    if (n)
        d->sink(d->ctx, out, n);
}

void talkdec_adts(struct talkdec *d, const uint8_t *data, size_t len) {
    int rate_index, channels;
    size_t header;
    // A datagram that begins with a header begins a frame: what is left of
    // the last one lost its end with a datagram that did not arrive
    if (len >= 7 && d->adts_len && adts_header(data, &rate_index, &channels, &header)) {
        d->adts_len = 0;
        d->bad++;
    }
    if (len > sizeof(d->adts) - d->adts_len) {
        d->adts_len = 0; // not an ADTS stream
        if (len > sizeof(d->adts))
            return;
    }
    memcpy(d->adts + d->adts_len, data, len);
    d->adts_len += len;
    size_t at = 0;
    while (d->adts_len - at >= 7) {
        size_t flen = adts_header(d->adts + at, &rate_index, &channels, &header);
        if (!flen) {
            at++; // look for the next header
            continue;
        }
        if (flen > d->adts_len - at)
            break; // the rest comes with the next datagram
        aac_frame(d, d->adts + at + header, flen - header, rate_index, channels);
        at += flen;
    }
    memmove(d->adts, d->adts + at, d->adts_len - at);
    d->adts_len -= at;
}

// --- RTP Opus -------------------------------------------------------------

void rtp_order_push(struct rtp_order *o, uint16_t seq, const uint8_t *data, size_t len,
                    rtp_emit emit, void *ctx) {
    if (len > RTP_MAX)
        return;
    int ahead = (int16_t)(seq - o->next);
    if (!o->started || ahead > RTP_JUMP || ahead < -RTP_JUMP) {
        memset(o, 0, sizeof(*o));
        o->started = 1;
        o->next = seq;
        ahead = 0;
    }
    if (ahead < 0)
        return; // late, or a second copy
    if (ahead == 0) {
        emit(ctx, data, len, NULL, 0);
        o->next++;
    } else {
        // Early: it waits. A place is free, as a full house is emptied below.
        int place = -1;
        for (int i = 0; i < RTP_HOLD; i++) {
            if (o->held[i].used && o->held[i].seq == seq)
                return;
            if (!o->held[i].used)
                place = i;
        }
        if (place < 0)
            return;
        o->held[place].used = 1;
        o->held[place].seq = seq;
        o->held[place].len = len;
        memcpy(o->held[place].data, data, len);
    }
    for (;;) {
        int waiting = 0, first = -1;
        for (int i = 0; i < RTP_HOLD; i++) {
            if (!o->held[i].used)
                continue;
            waiting++;
            if (first < 0 || (int16_t)(o->held[i].seq - o->held[first].seq) < 0)
                first = i;
        }
        if (first < 0)
            break;
        if (o->held[first].seq != o->next) {
            if (waiting < RTP_HOLD)
                break;
            // Enough came after it: the expected one is not coming
            emit(ctx, NULL, (uint16_t)(o->held[first].seq - o->next), o->held[first].data,
                 o->held[first].len);
            o->next = o->held[first].seq;
        }
        emit(ctx, o->held[first].data, o->held[first].len, NULL, 0);
        o->held[first].used = 0;
        o->next++;
    }
}

static void opus_packet(void *ctx, const uint8_t *data, size_t len, const uint8_t *after,
                        size_t after_len) {
    struct talkdec *d = ctx;
    int16_t pcm[OPUS_SAMPLES_MAX];
    if (data) {
        // The decoder converts to its own rate and to mono: no resampler
        int n = opus_decode(d->opus, data, len, pcm, OPUS_SAMPLES_MAX, 0);
        if (n <= 0) {
            d->bad++;
            return;
        }
        d->frames++;
        d->opus_frame = n;
        d->sink(d->ctx, pcm, n);
        return;
    }
    // Lost packets (len of them): the last from the copy the next packet
    // may carry of it, the ones before by the decoder's concealment
    d->lost += len;
    int conceal = len > PLC_MAX ? PLC_MAX : (int)len;
    for (int i = 0; i < conceal && d->opus_frame; i++) {
        int fec = after && i == conceal - 1;
        int n = opus_decode(d->opus, fec ? after : NULL, fec ? after_len : 0, pcm, d->opus_frame, fec);
        if (n > 0)
            d->sink(d->ctx, pcm, n);
    }
}

void talkdec_rtp(struct talkdec *d, const uint8_t *p, size_t len) {
    // RFC 3550: version 2; RTCP on the same port (types 192-223) is not audio
    if (len < 12 || p[0] >> 6 != 2 || (p[1] >= 192 && p[1] <= 223))
        return;
    size_t header = 12 + 4 * (p[0] & 15);
    if (p[0] & 0x10) { // a header extension: its length in 32-bit words
        if (len < header + 4)
            return;
        header += 4 + 4 * (p[header + 2] << 8 | p[header + 3]);
    }
    if (p[0] & 0x20) { // padding: its length in the last byte
        if (p[len - 1] > len)
            return;
        len -= p[len - 1];
    }
    if (len <= header)
        return;
    if (!d->opus) {
        int err;
        if (!(d->opus = opus_decoder_create(TALK_RATE, 1, &err))) {
            log_warn("talkback: no Opus decoder (%d)", err);
            return;
        }
    }
    uint32_t ssrc = (uint32_t)p[8] << 24 | p[9] << 16 | p[10] << 8 | p[11];
    if (ssrc != d->ssrc || !d->order.started) {
        // Another sender: its sequence numbers and its signal start anew
        d->ssrc = ssrc;
        d->order.started = 0;
        d->opus_frame = 0;
        opus_decoder_ctl(d->opus, OPUS_RESET_STATE);
        log_info("talkback: Opus over RTP, payload type %d", p[1] & 127);
    }
    rtp_order_push(&d->order, p[2] << 8 | p[3], p + header, len - header, opus_packet, d);
}

// --- the decoder ----------------------------------------------------------

int talkdec_format(const uint8_t *data, size_t len) {
    int rate_index, channels;
    size_t header;
    if (len >= 7 && adts_header(data, &rate_index, &channels, &header))
        return 0;
    return len >= 12 && data[0] >> 6 == 2 ? 1 : -1;
}

struct talkdec *talkdec_new(talk_sink sink, void *ctx) {
    struct talkdec *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->sink = sink;
    d->ctx = ctx;
    d->aac_rate_index = d->aac_channels = -1;
    return d;
}

void talkdec_reset(struct talkdec *d) {
    if (d->frames || d->bad || d->lost)
        log_info("talkback: %d frames decoded, %d bad, %d lost", d->frames, d->bad, d->lost);
    d->frames = d->bad = d->lost = 0;
    d->adts_len = 0;
    d->order.started = 0;
    // The decoders' memory goes too (AAC's 49 KB, Opus's 18 KB): only a
    // talk needs it
    if (d->aac_rate_index >= 0)
        aacdec_close();
    d->aac_rate_index = d->aac_channels = -1;
    resampler_free(&d->rs);
    if (d->opus)
        opus_decoder_destroy(d->opus);
    d->opus = NULL;
}

void talkdec_free(struct talkdec *d) {
    talkdec_reset(d);
    free(d);
}
