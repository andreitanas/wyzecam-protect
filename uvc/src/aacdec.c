#include "aacdec.h"

#include <stdlib.h>
#include <string.h>

#include "pvmp4audiodecoder_api.h"

static tPVMP4AudioDecoderExternal ext;
static void *mem;
// The decoder writes two channels whatever the stream has
static int16_t stereo[AACDEC_FRAME * 2];
// It reads a little past a frame's end while parsing: a zeroed tail
static uint8_t in[PVMP4AUDIODECODER_INBUFSIZE + 8];

int aacdec_open(int rate_index, int channels) {
    aacdec_close();
    if (rate_index < 0 || rate_index > 11 || channels < 1 || channels > 2)
        return -1;
    if (!(mem = calloc(1, PVMP4AudioDecoderGetMemRequirements())))
        return -1;
    memset(&ext, 0, sizeof(ext));
    ext.outputFormat = OUTPUTFORMAT_16PCM_INTERLEAVED;
    ext.desiredChannels = 2;
    // AudioSpecificConfig: object type 2 (AAC-LC), the rate, the channels
    uint8_t asc[2] = {2 << 3 | rate_index >> 1, (rate_index & 1) << 7 | channels << 3};
    ext.pInputBuffer = asc;
    ext.inputBufferCurrentLength = sizeof(asc);
    if (PVMP4AudioDecoderInitLibrary(&ext, mem) != MP4AUDEC_SUCCESS ||
        PVMP4AudioDecoderConfig(&ext, mem) != MP4AUDEC_SUCCESS) {
        aacdec_close();
        return -1;
    }
    return 0;
}

void aacdec_close(void) {
    free(mem);
    mem = NULL;
}

int aacdec_decode(const uint8_t *frame, size_t len, int16_t *out) {
    if (!mem || !len || len > PVMP4AUDIODECODER_INBUFSIZE)
        return -1;
    memcpy(in, frame, len);
    memset(in + len, 0, 8);
    ext.pInputBuffer = in;
    ext.inputBufferCurrentLength = len;
    ext.inputBufferMaxLength = 0;
    ext.inputBufferUsedLength = 0;
    ext.remainderBits = 0;
    ext.repositionFlag = 0;
    ext.pOutputBuffer = stereo;
    if (PVMP4AudioDecodeFrame(&ext, mem) != MP4AUDEC_SUCCESS || ext.frameLength != AACDEC_FRAME)
        return -1;
    for (int i = 0; i < AACDEC_FRAME; i++)
        out[i] = (stereo[2 * i] + stereo[2 * i + 1]) / 2;
    return AACDEC_FRAME;
}
