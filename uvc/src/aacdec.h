#ifndef UVC_AACDEC_H
#define UVC_AACDEC_H

#include <stddef.h>
#include <stdint.h>

// AAC-LC decoder for talkback: PacketVideo's fixed-point decoder from
// Android's OpenCORE (Apache-2.0, third_party/pv-aacdec), fed raw frames
// (ADTS payloads). One decoder at a time.

// For the stream an ADTS header describes: its sampling frequency index
// (0-11) and channel configuration (1 or 2). 0, or -1.
int aacdec_open(int rate_index, int channels);
void aacdec_close(void);
// One raw frame to mono samples (stereo is averaged): their number, 1024
// for AAC-LC, or -1 if the frame does not decode. out holds
// AACDEC_FRAME samples.
#define AACDEC_FRAME 1024
int aacdec_decode(const uint8_t *frame, size_t len, int16_t *out);

#endif
