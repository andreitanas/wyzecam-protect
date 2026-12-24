#ifndef UVC_CAPTURE_H
#define UVC_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "mask.h"
#include "source.h"

// The camera pipeline: sensor and ISP, a full-resolution H.264 encoder
// feeding hi, a low-resolution one feeding lo, an on-demand JPEG encoder,
// and raw low-resolution frames for motion detection, through our kernel's
// V4L2 drivers (capture_v4l2.c), which have a single owner process.
int capture_start(const struct config *c, struct source *hi, struct source *lo);
void capture_stop(void);

// A full-resolution JPEG at most ~0.5 s old, malloc'd. 0 on success.
int capture_jpeg(uint8_t **data, size_t *len);

// Copy the newest low-resolution frame: the luma plane, plus the interleaved
// chroma plane after it (NV12) if chroma is set. Returns bytes copied or -1.
int capture_raw(uint8_t *buf, size_t cap, int *w, int *h, int chroma);

// Image settings from Protect, 0-100 with 50 neutral, applied to the ISP.
// flip/mirror add to the config's FLIP_V/FLIP_H (mounting); wdr is Protect's
// HDR setting, 0 (off), 1 or 2; shutter is its shutter exposure setting: 0
// auto (up to a frame's time), 1 short (a quarter of it, for less motion
// blur), 2 long (up to four frames' time, the frame rate falling with it).
struct isp_params {
    int brightness, contrast, saturation, sharpness, denoise;
    int flip, mirror;
    int wdr;
    int shutter;
};
void capture_isp(const struct isp_params *p);

// Privacy zones: black from the next frame on in both streams, JPEGs and raw
// frames. Before capture_start they are there from the first frame.
void capture_mask(const struct mask_set *m);

// The ISP's night mode (black and white, night tuning) or day mode.
void capture_night(int night);

// The IR LEDs are on or off: at night without them the exposure is read
// for the day, and the picture settings stay out of that reading.
void capture_leds(int on);

// The exposure the scene needs, as the vendor ISP's "exposure log2 id"
// (log2(integration lines x gain) x 65536; daynight.h), or -1 when the
// pipeline is not running.
int capture_exposure(void);

#endif
