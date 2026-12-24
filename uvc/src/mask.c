#include "mask.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int thousandth(double v) { return !(v > 0) ? 0 : v > 1000 ? 1000 : (int)lround(v); }

static void rectangle(struct mask_zone *z, int x0, int y0, int x1, int y1) {
    *z = (struct mask_zone){.npts = 4, .x = {x0, x1, x1, x0}, .y = {y0, y0, y1, y1}};
}

static void whole(struct mask_set *m) {
    m->n = 1;
    rectangle(&m->zones[0], 0, 0, 1000, 1000);
}

void mask_add(struct mask_set *m, const double *xy, int n) {
    if (n < 3)
        return; // no area
    if (m->n >= MASK_ZONES) {
        whole(m);
        return;
    }
    struct mask_zone *z = &m->zones[m->n++];
    if (n <= MASK_POINTS) {
        z->npts = n;
        for (int i = 0; i < n; i++) {
            z->x[i] = thousandth(xy[2 * i]);
            z->y[i] = thousandth(xy[2 * i + 1]);
        }
        return;
    }
    int x0 = 1000, y0 = 1000, x1 = 0, y1 = 0;
    for (int i = 0; i < n; i++) {
        int x = thousandth(xy[2 * i]), y = thousandth(xy[2 * i + 1]);
        x0 = x < x0 ? x : x0;
        x1 = x > x1 ? x : x1;
        y0 = y < y0 ? y : y0;
        y1 = y > y1 ? y : y1;
    }
    rectangle(z, x0, y0, x1, y1);
}

void mask_format(const struct mask_set *m, char *out, size_t cap) {
    size_t at = 0;
    *out = 0;
    for (int i = 0; i < m->n; i++)
        for (int j = 0; j < m->zones[i].npts && at < cap; j++)
            at += snprintf(out + at, cap - at, "%s%d,%d", j ? "," : i ? ";" : "",
                           m->zones[i].x[j], m->zones[i].y[j]);
}

void mask_parse(struct mask_set *m, const char *text) {
    m->n = 0;
    for (const char *p = text; *p;) {
        double xy[2 * MASK_POINTS];
        int n = 0;
        for (;;) {
            char *end;
            double v = strtol(p, &end, 10);
            if (end == p || n == 2 * MASK_POINTS || (*end && *end != ',' && *end != ';')) {
                whole(m);
                return;
            }
            xy[n++] = v;
            p = end;
            if (*p != ',')
                break;
            p++;
        }
        if (n % 2 || n < 6) {
            whole(m);
            return;
        }
        mask_add(m, xy, n / 2);
        if (*p == ';')
            p++;
    }
}

struct run {
    int x0, x1;
};

static int by_start(const void *a, const void *b) {
    return ((const struct run *)a)->x0 - ((const struct run *)b)->x0;
}

static int by_value(const void *a, const void *b) {
    double d = *(const double *)a - *(const double *)b;
    return d < 0 ? -1 : d > 0;
}

// The zone's runs of pixels in the row through y (thousandths), widened to even pixels
static int zone_runs(const struct mask_zone *z, double y, int w, struct run *out) {
    double at[MASK_POINTS];
    int n = 0, runs = 0;
    for (int i = 0, j = z->npts - 1; i < z->npts; j = i++)
        if ((z->y[i] > y) != (z->y[j] > y))
            at[n++] = z->x[i] + (z->x[j] - z->x[i]) * (y - z->y[i]) / (z->y[j] - z->y[i]);
    qsort(at, n, sizeof(*at), by_value);
    for (int i = 0; i + 1 < n; i += 2) {
        int x0 = (int)floor(at[i] * w / 1000) & ~1, x1 = ((int)ceil(at[i + 1] * w / 1000) + 1) & ~1;
        x1 = x1 > w ? w : x1;
        if (x1 > x0)
            out[runs++] = (struct run){x0, x1};
    }
    return runs;
}

int mask_plan(struct mask_plan *p, const struct mask_set *m, int w, int h) {
    static const double lines[] = {0.02, 0.5, 1, 1.5, 1.98}; // of a pair of rows
    int cap = 0, whole_rows = 0;
    *p = (struct mask_plan){0};
    if (!m->n)
        return 0;
    for (int y = 0; y < h; y += 2) {
        struct run runs[5 * MASK_ZONES * MASK_POINTS / 2];
        int n = 0, k = 0;
        for (int i = 0; i < m->n; i++)
            for (int l = 0; l < 5; l++)
                n += zone_runs(&m->zones[i], (y + lines[l]) * 1000 / h, w, runs + n);
        if (!n)
            continue;
        qsort(runs, n, sizeof(*runs), by_start);
        for (int i = 1; i < n; i++) {
            if (runs[i].x0 > runs[k].x1)
                runs[++k] = runs[i];
            else if (runs[i].x1 > runs[k].x1)
                runs[k].x1 = runs[i].x1;
        }
        n = k + 1;
        whole_rows += runs[0].x0 == 0 && runs[0].x1 == w;
        if (p->n + n > cap) {
            cap = cap * 2 + n + 256;
            struct mask_span *s = realloc(p->spans, cap * sizeof(*s));
            if (!s) {
                mask_plan_free(p);
                p->full = 1;
                return -1;
            }
            p->spans = s;
        }
        for (int i = 0; i < n; i++)
            p->spans[p->n++] = (struct mask_span){y, runs[i].x0, runs[i].x1};
    }
    p->full = whole_rows == (h + 1) / 2;
    return 0;
}

void mask_plan_free(struct mask_plan *p) {
    free(p->spans);
    *p = (struct mask_plan){0};
}

void mask_paint(const struct mask_plan *p, uint8_t *frame, size_t bpl, int w, int h) {
    uint8_t *uv = frame + bpl * h;
    if (p->full) {
        memset(frame, 0, bpl * h);
        memset(uv, 128, bpl * h / 2);
        return;
    }
    for (int i = 0; i < p->n; i++) {
        const struct mask_span *s = &p->spans[i];
        size_t len = s->x1 - s->x0;
        memset(frame + s->y * bpl + s->x0, 0, len);
        if (s->y + 1 < h)
            memset(frame + (s->y + 1) * bpl + s->x0, 0, len);
        memset(uv + s->y / 2 * bpl + s->x0, 128, len);
    }
}
