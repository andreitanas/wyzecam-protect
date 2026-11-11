#ifndef UVC_TALKDEC_H
#define UVC_TALKDEC_H

#include <stddef.h>
#include <stdint.h>

// Talkback's datagrams to samples (docs/protect-streaming.md, Talkback):
// either pieces of an ADTS AAC-LC byte stream, or RTP packets of Opus. Out
// come 16-bit mono samples at TALK_RATE, the microphone's rate, which the
// codec's one sample clock makes the speaker's too. No threads, no devices:
// talkback.c drives it, test/test_talkback.c tests it.
#define TALK_RATE 16000

typedef void (*talk_sink)(void *ctx, const int16_t *pcm, int samples);

struct talkdec;
struct talkdec *talkdec_new(talk_sink sink, void *ctx);
void talkdec_free(struct talkdec *d);
// A new stream follows (a session after a pause, the other format): what
// is left of the old one is dropped
void talkdec_reset(struct talkdec *d);
// One datagram of the ADTS stream. Protect's senders put one frame in
// each, but any cut is taken: frames are found by their headers.
void talkdec_adts(struct talkdec *d, const uint8_t *data, size_t len);
// One RTP packet with an Opus packet in it
void talkdec_rtp(struct talkdec *d, const uint8_t *data, size_t len);
// Which of the two a datagram is by its first bytes: 0 an ADTS frame, 1 an
// RTP packet, -1 neither (the middle of an ADTS frame can look like RTP, so
// this is for a talk's first datagram)
int talkdec_format(const uint8_t *data, size_t len);

// --- parts, exposed for the tests ---

// RTP packets back in order. A packet ahead of the expected one waits for
// it; once RTP_HOLD are waiting the missing ones are given up as lost.
#define RTP_HOLD 3
#define RTP_MAX 1500
struct rtp_order {
    int started;
    uint16_t next; // the sequence number expected
    struct {
        int used;
        uint16_t seq;
        size_t len;
        uint8_t data[RTP_MAX];
    } held[RTP_HOLD];
};
// Called in sequence order: a payload, or lost packets before one that
// follows (data NULL, len their number). after is the payload that comes
// next, for its copy of the lost packet (Opus's in-band FEC).
typedef void (*rtp_emit)(void *ctx, const uint8_t *data, size_t len, const uint8_t *after,
                         size_t after_len);
void rtp_order_push(struct rtp_order *o, uint16_t seq, const uint8_t *data, size_t len,
                    rtp_emit emit, void *ctx);

// Sample rate conversion to TALK_RATE by a polyphase windowed-sinc filter:
// for in_rate/TALK_RATE = M/L in lowest terms, L sets of RESAMPLE_TAPS
// coefficients, one for each position an output sample can take between
// two input samples.
#define RESAMPLE_TAPS 32
struct resampler {
    int in_rate, l, m;
    int phase; // of the next output sample, in 1/l input samples
    int16_t *coef; // l * RESAMPLE_TAPS, Q15
    int16_t hist[RESAMPLE_TAPS - 1]; // the input's last samples
};
// 0, or -1 for a rate it has no filter for
int resampler_init(struct resampler *r, int in_rate);
void resampler_free(struct resampler *r);
// n input samples (at most RESAMPLE_IN) to out: the number written, at
// most n * TALK_RATE / in_rate + 1
#define RESAMPLE_IN 1024
int resample(struct resampler *r, const int16_t *in, int n, int16_t *out);

#endif
