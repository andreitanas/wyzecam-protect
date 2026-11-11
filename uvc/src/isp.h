#ifndef UVC_ISP_H
#define UVC_ISP_H

#include "cJSON.h"

// Protect's ISP settings (ChangeIspSettings): kept as Protect sent them,
// applied to the image (capture_isp) and day/night switching (daynight), and
// reported back.

// hdr: the HDR switch as last set (below)
void isp_init(int hdr);
// Merge payload into the settings (reset: back to defaults first), apply
// them, and return them for the response.
cJSON *isp_change(const cJSON *payload, int reset);
// Protect's HDR setting is this switch (ChangeVideoSettings' video.hdrMode)
// and the ISP settings' hdrMode ("superHdr": High): the camera's dynamic
// range compression off or at one of two strengths (capture_v4l2.c).
void isp_set_hdr(int on);
int isp_hdr(void);

#endif
