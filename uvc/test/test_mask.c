// Privacy zones: spans against the polygons, the text form, the limits.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mask.h"

static int failures;

static void expect(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

#define W 1920
#define H 1080
static uint8_t frame[W * H * 3 / 2];

static void paint(const struct mask_set *m, int w, int h, struct mask_plan *p) {
    memset(frame, 77, sizeof(frame));
    mask_plan(p, m, w, h);
    mask_paint(p, frame, w, w, h);
}

static int inside(const struct mask_zone *z, double px, double py) {
    int in = 0;
    for (int i = 0, j = z->npts - 1; i < z->npts; j = i++)
        if ((z->y[i] > py) != (z->y[j] > py) &&
            px < (double)(z->x[j] - z->x[i]) * (py - z->y[i]) / (z->y[j] - z->y[i]) + z->x[i])
            in = !in;
    return in;
}

// Every pixel inside a zone is black in luma and chroma, none more than
// 4 pixels outside is
static int check(const struct mask_set *m, int w, int h) {
    int bad = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int luma = frame[y * w + x], chroma = frame[w * h + y / 2 * w + x];
            int black = luma == 0 && chroma == 128, in = 0, near = 0;
            for (int i = 0; i < m->n; i++)
                in |= inside(&m->zones[i], (x + .5) * 1000 / w, (y + .5) * 1000 / h);
            if (in == black)
                continue;
            for (int d = 0; !in && !near && d < 81; d++)
                for (int i = 0; i < m->n; i++)
                    near |= inside(&m->zones[i], (x + .5 + d % 9 - 4) * 1000 / w,
                                   (y + .5 + d / 9 - 4) * 1000 / h);
            bad += in || !near;
        }
    return bad;
}

int main(void) {
    struct mask_set m = {0}, back;
    struct mask_plan p;
    static char text[MASK_TEXT + 1], again[MASK_TEXT + 1];

    paint(&m, W, H, &p);
    expect("no zones: nothing painted", !p.full && !p.n && frame[0] == 77);
    mask_plan_free(&p);
    mask_format(&m, text, sizeof(text));
    mask_parse(&back, text);
    expect("  as text", !*text && !back.n);

    // Home Assistant's privacy mode
    mask_add(&m, (double[]){0, 0, 1000, 0, 1000, 1000, 0, 1000}, 4);
    static const int sizes[2][2] = {{W, H}, {640, 360}};
    for (int i = 0; i < 2; i++) {
        int w = sizes[i][0], h = sizes[i][1], left = 0;
        paint(&m, w, h, &p);
        for (int k = 0; k < w * h * 3 / 2; k++)
            left += frame[k] != (k < w * h ? 0 : 128);
        expect("whole picture: full, nothing left", p.full && !left);
        mask_plan_free(&p);
    }

    // A triangle, a concave zone over it, one at the edge
    m.n = 0;
    mask_add(&m, (double[]){100.4, 100, 480, 220, 210, 640}, 3);
    mask_add(&m, (double[]){300, 300, 700, 300, 700, 800, 500, 450, 300, 800}, 5);
    mask_add(&m, (double[]){900, 0, 1000, 0, 1000, 333, 950, 333}, 4);
    for (int i = 0; i < 2; i++) {
        paint(&m, sizes[i][0], sizes[i][1], &p);
        expect("polygons: covered, and no more", !p.full && p.n && !check(&m, sizes[i][0], sizes[i][1]));
        mask_plan_free(&p);
    }
    mask_format(&m, text, sizeof(text));
    mask_parse(&back, text);
    mask_format(&back, again, sizeof(again));
    expect("  as text and back", back.n == 3 && !strcmp(text, again));

    // Two halves make a whole
    m.n = 0;
    mask_add(&m, (double[]){0, 0, 500, 0, 500, 1000, 0, 1000}, 4);
    mask_add(&m, (double[]){500, 0, 1000, 0, 1000, 1000, 500, 1000}, 4);
    paint(&m, W, H, &p);
    expect("two halves: full", p.full);
    mask_plan_free(&p);

    // More than fits is covered, not dropped
    m.n = 0;
    double xy[2 * (MASK_POINTS + 1)];
    for (int i = 0; i <= MASK_POINTS; i++) {
        xy[2 * i] = 200 + 10 * i;
        xy[2 * i + 1] = i % 2 ? 400 : 700;
    }
    mask_add(&m, xy, MASK_POINTS + 1);
    expect("too many corners: the rectangle around them",
           m.zones[0].npts == 4 && m.zones[0].x[0] == 200 && m.zones[0].x[1] == 520 &&
               m.zones[0].y[0] == 400 && m.zones[0].y[2] == 700);
    m.n = 0;
    for (int i = 0; i < MASK_ZONES; i++)
        mask_add(&m, xy, MASK_POINTS);
    mask_format(&m, text, sizeof(text));
    mask_parse(&back, text);
    expect("the most zones and corners, as text and back",
           back.n == MASK_ZONES && back.zones[MASK_ZONES - 1].npts == MASK_POINTS);
    mask_add(&m, xy, 4);
    paint(&m, W, H, &p);
    expect("too many zones: the whole picture", p.full);
    mask_plan_free(&p);
    static const char *const bad[] = {"1,2,3", "1,2,3,4,5,x", "garbage", "0,0,9,9,5", "1,1,2,2,"};
    for (int i = 0; i < 5; i++) {
        mask_parse(&back, bad[i]);
        paint(&back, W, H, &p);
        expect("text that does not parse: the whole picture", p.full);
        mask_plan_free(&p);
    }
    return failures != 0;
}
