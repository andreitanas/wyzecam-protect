#ifndef UVC_MASK_H
#define UVC_MASK_H

#include <stddef.h>
#include <stdint.h>

// Protect's privacy zones: polygons painted black in every frame before
// anything sees it (capture_v4l2.c).

#define MASK_ZONES 16
#define MASK_POINTS 32
#define MASK_TEXT (MASK_ZONES * MASK_POINTS * 10) // of mask_format, at most

// Corners in thousandths of the picture's width and height, as Protect sends them
struct mask_zone {
    int npts;
    int x[MASK_POINTS], y[MASK_POINTS];
};

struct mask_set {
    int n;
    struct mask_zone zones[MASK_ZONES];
};

// Adds the zone with these n corners (x, y, x, y, ...). One that does not
// fit is covered by more than it asks for, never less: too many corners by
// the rectangle around them, too many zones by the whole picture.
void mask_add(struct mask_set *m, const double *xy, int n);

// As text for the state file, "x,y,x,y,x,y;x,y,..." ("" for none), and back.
// Text that does not parse masks the whole picture.
void mask_format(const struct mask_set *m, char *out, size_t cap);
void mask_parse(struct mask_set *m, const char *text);

// What to paint in a w x h NV12 frame: spans [x0, x1) of the rows y and
// y + 1, on even pixels, so that the chroma is covered with the luma.
struct mask_span {
    uint16_t y, x0, x1;
};
struct mask_plan {
    int full; // all of the picture
    int n;
    struct mask_span *spans; // malloc'd
};

// 0 on success; -1 without memory, and then the plan is the whole picture
int mask_plan(struct mask_plan *p, const struct mask_set *m, int w, int h);
void mask_plan_free(struct mask_plan *p);
// Paints the plan black. The chroma follows bpl * h bytes of luma.
void mask_paint(const struct mask_plan *p, uint8_t *frame, size_t bpl, int w, int h);

#endif
