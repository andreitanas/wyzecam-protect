#ifndef UVC_ISP_H
#define UVC_ISP_H

#include "cJSON.h"

// Protect's ISP settings (ChangeIspSettings): kept as Protect sent them,
// applied to the image (capture_isp) and day/night switching (daynight), and
// reported back.

// hdr, shutter: the HDR switch and the shutter mode as last set (below)
void isp_init(int hdr, int shutter);
// Merge payload into the settings (reset: back to defaults first), apply
// them, and return them for the response.
cJSON *isp_change(const cJSON *payload, int reset);
// Protect's HDR setting is this switch (ChangeVideoSettings' video.hdrMode)
// and the ISP settings' hdrMode ("superHdr": High): the camera's dynamic
// range compression off or at one of two strengths (capture_v4l2.c).
void isp_set_hdr(int on);
int isp_hdr(void);
// Protect's shutter exposure setting, which is its video mode
// (ChangeVideoSettings' video.videoMode): Auto "default", Frame Clarity
// "sport", Best Low Light "slowShutter"; capture.h's shutter 0, 1, 2
void isp_set_shutter(int mode);
int isp_shutter(void);

#endif
