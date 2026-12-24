// The camera pipeline on our kernel (docs/kernel-modern.md), over its V4L2
// drivers. The ISP's two
// outputs (t20-isp-main at the sensor's size, t20-isp-sub scaled) go as
// dma-bufs to one H.264 encoder context each (t20-h264), the main one also
// to the JPEG encoder (t20-jpeg) on demand. Auto exposure runs here, on the
// low-resolution frames, through the sensor's exposure and gain controls.

#include "capture_v4l2.h"

#include "util.h"

#if defined(__linux__)

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define ISP_BUFS 3  // per ISP output, shared with the encoders as dma-bufs
#define ENC_BUFS 2  // encoded frames in flight per encoder
#define COVER ISP_BUFS  // the encoders' index for a stream's cover, after the ISP's buffers
#define JPEG_QUALITY 85
#define AE_TARGET 115  // mean luma auto exposure aims for (full range)
// A change of exposure shows in the frames measured 3 to 5 frames on (every
// other frame of the low stream is measured): stepping again before that
// stepped two and three times for one, and back again
#define AE_HOLD 3

struct stream {
    const char *isp_name;
    struct source *src;
    int width, height, kbps, gop;
    int isp, enc;
    int dmabuf[ISP_BUFS + 1];  // the ISP's buffers and the cover
    uint8_t *map[ISP_BUFS + 1];  // (uncached, but the low stream's ISP buffers)
    size_t map_len, bpl;
    void *bs[ENC_BUFS];
    size_t bs_len[ENC_BUFS];
    // Privacy zones (cover_frame): the zones in this stream's pixels, and a
    // frame of our own for the encoders in place of the ISP's
    struct mask_plan plan;    // mask_lock
    unsigned plan_gen, seen;  // of the plan; of the frame at hand (mask_gen)
    int cover_fd;             // the encoder context it is allocated from
    size_t cover_len;
    int cover_black, cover_failed;
    pthread_t thread;
};

// Sensor exposure (lines) and analog gain (codes), stepped by ae_step;
// luma: the last mean luma measured
// expo_max: the longest exposure at the sensor's own frame length;
// vblank: that frame length's vertical blanking, which grows with a longer
// exposure (the shutter setting's long mode);
// dgain: the ISP's digital gain, in the analog gain's codes (16 an octave),
// for when the sensor is at its most; dgain_max 0 without the control;
// comp: sixteenths of a stop the target luma is lowered by for the sake
// of the highlights (highlight_step);
struct ae {
    int fd, expo, expo_min, expo_max, gain, gain_min, gain_max, vblank;
    int dgain, dgain_max, comp;
    int steady;  // steps in a row with the luma at the target
    int hold;    // steps until the last change shows in the frames measured
    int moving;  // on the way to the target
    unsigned luma;
    double scene;  // the exposure the scene needs, in stops (scene_step)
};

// The mean luma auto exposure aims for now
static double ae_target(void);
// The exposure up or down by this factor
static void ae_move(double ratio);
static void scene_step(void);
static uint8_t scene_levels[4];  // the exposure histogram's thresholds in the ISP (scene_level)

static const struct config *cfg;
static volatile int running;
static struct stream hi_st, lo_st;
static int sensor = -1;  // the sensor's subdevice: exposure, gain, flips
static struct ae ae;
static struct isp_params params = {50, 50, 50, 50, 50, 0, 0, 0, 0};
static int night;
static int leds;  // the IR LEDs are on

// Requests from other threads, served by the stream threads between frames
static pthread_mutex_t req_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t req_cond = PTHREAD_COND_INITIALIZER;
static int jpeg_fd = -1;
static void *jpeg_map;
static size_t jpeg_map_len;
static int jpeg_want;
static uint8_t *jpeg;
static size_t jpeg_len;
static int64_t jpeg_ms;
static uint8_t *raw_buf;
static size_t raw_cap;
static int raw_want, raw_chroma, raw_len, raw_w, raw_h;

// Protect's privacy zones; mask_gen counts their changes
static pthread_mutex_t mask_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mask_set masks;
static volatile unsigned mask_gen = 1;

// Serialises start, stop and restarts (a flip needs one)
static pthread_mutex_t life_lock = PTHREAD_MUTEX_INITIALIZER;

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

// The device node (/dev/videoN or /dev/v4l-subdevN) whose name starts with prefix
static int open_named(const char *prefix) {
    DIR *d = opendir("/sys/class/video4linux");
    struct dirent *e;
    int fd = -1;
    if (!d)
        return -1;
    while (fd < 0 && (e = readdir(d))) {
        char path[300], name[64] = {0};
        snprintf(path, sizeof(path), "/sys/class/video4linux/%s/name", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(name, sizeof(name), f) && !strncmp(name, prefix, strlen(prefix))) {
            snprintf(path, sizeof(path), "/dev/%s", e->d_name);
            fd = open(path, O_RDWR | O_CLOEXEC);
        }
        fclose(f);
    }
    closedir(d);
    return fd;
}

static int ctrl_set(int fd, unsigned id, int v) {
    struct v4l2_control c = {.id = id, .value = v};
    return xioctl(fd, VIDIOC_S_CTRL, &c);
}

static int ctrl_get(int fd, unsigned id, int *v) {
    struct v4l2_control c = {.id = id};
    if (xioctl(fd, VIDIOC_G_CTRL, &c) < 0)
        return -1;
    *v = c.value;
    return 0;
}

static int ctrl_range(int fd, unsigned id, int *min, int *max) {
    struct v4l2_queryctrl q = {.id = id};
    if (xioctl(fd, VIDIOC_QUERYCTRL, &q) < 0)
        return -1;
    *min = q.minimum;
    *max = q.maximum;
    return 0;
}

// A control by name (the ISP's noise reductions have no standard id),
// arrays among them
static unsigned ctrl_by_name(int fd, const char *name) {
    struct v4l2_query_ext_ctrl q = {.id = V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND};
    while (xioctl(fd, VIDIOC_QUERY_EXT_CTRL, &q) == 0) {
        if (!strcmp(q.name, name))
            return q.id;
        q.id |= V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND;
    }
    return 0;
}

// An array control, read or written whole
static int ctrl_array(int fd, unsigned id, void *v, size_t size, int set) {
    struct v4l2_ext_control c = {.id = id, .size = size, .ptr = v};
    struct v4l2_ext_controls cs = {.which = V4L2_CTRL_WHICH_CUR_VAL, .count = 1, .controls = &c};
    return xioctl(fd, set ? VIDIOC_S_EXT_CTRLS : VIDIOC_G_EXT_CTRLS, &cs);
}

#define TRY(call)                                                  \
    do {                                                           \
        if ((call) < 0) {                                          \
            log_error("capture: %s: %s", #call, strerror(errno)); \
            return -1;                                             \
        }                                                          \
    } while (0)

// Auto exposure

// Mean of every 4th luma sample of every 4th line, the values that 1% and
// 5% of them are below, and how many in a thousand are at `high` or above
// and at `room` or above
static unsigned mean_luma(const uint8_t *y, int w, int h, size_t stride, int *p1, int *p5,
                          int high, int *over, int room, int *near) {
    unsigned long sum = 0, n = 0, hist[256] = {0};
    for (int r = 0; r < h; r += 4)
        for (int c = 0; c < w; c += 4, n++) {
            sum += y[r * stride + c];
            hist[y[r * stride + c]]++;
        }
    unsigned long below = 0;
    *p1 = *p5 = -1;
    for (int v = 0; v < 256 && *p5 < 0; v++) {
        below += hist[v];
        if (*p1 < 0 && below * 100 > n)
            *p1 = v;
        if (below * 20 > n)
            *p5 = v;
    }
    unsigned long above = 0;
    for (int v = 255; v >= 0 && v >= room; v--) {
        above += hist[v];
        if (v == high)
            *over = n ? above * 1000 / n : 0;
    }
    *near = n ? above * 1000 / n : 0;
    return n ? sum / n : 0;
}

static void apply_drc(void);
static void apply_tone(void);

// Protect's brightness and contrast settings are an offset and a gain on
// the luma the ISP puts out (t20-isp: y x contrast / 128 + 128 - contrast +
// brightness, full range). Auto exposure and day/night switching go by the
// luma before them: a darker picture asked for is not a darker scene.
static int adj_brightness, adj_contrast = 128;

static unsigned scene_luma(unsigned luma) {
    int c = adj_contrast > 0 ? adj_contrast : 128;
    int y = ((int)luma - adj_brightness - (128 - c)) * 128 / c;
    return y < 0 ? 0 : y > 255 ? 255 : y;
}

// The other way: where a scene luma comes out
static int output_luma(int y) {
    int c = adj_contrast > 0 ? adj_contrast : 128;
    return y * c / 128 + 128 - c + adj_brightness;
}

// Highlights. Auto exposure aims at the mean, and in a dim room with a
// window the mean is the room's: the sky and whatever is lit by it came out
// white, 15% of the picture all day next to a G4 Instant's 5 to 12%
// (2026-11-12). With HDR High, and more than HIGH_MOST of the picture
// clipped (the halo around a clipped area does not count), the target comes
// down, a sixteenth of a stop at a time, by at most a stop and a half. For
// the shadows the tone curve gives up its added contrast as the target
// comes down (apply_tone) and Iridix rises a little (apply_drc).
//
// Only with High: it keeps the sky and the clouds, and the picture is
// darker and flatter for it. Side by side the owner took the brighter,
// crisper one with the sky white (2026-11-25), which Off and Medium give.
// And only by day: a white thing near the IR LEDs is stops over (below).
//
// It goes back up with less than HIGH_LEAST of the picture at HIGH_ROOM or
// over: with room for the step. By the clipped share alone there is none:
// a sky right at the limit is over it at one step and gone at the next, and
// the target went down and up between the two (2026-11-25).
//
// Each step is judged on frames that show the one before, with the luma at
// its target (ae_step). Free of that, steps of a sixteenth of a stop four
// times a second ran ahead of auto exposure, which let them add up to a
// tenth before it moved, and then moved again before its last move showed:
// the exposure went up and down by a third every two seconds (2026-11-25).
//
// Not where it does not help: a white thing near the IR LEDs is stops over,
// and a stop less only darkened the room behind it (9.9% clipped before,
// 9.5% after). Half a stop that has taken less than a sixth off the clipped
// part is given back, until the scene changes.
#define HIGH_LUMA 250
#define HIGH_ROOM 225
#define HIGH_MOST 50  // per mille
#define HIGH_LEAST 20
#define HIGH_TRIAL 8     // sixteenths of a stop
#define HIGH_WAIT 10000  // ms after a step down before one up

// ae.comp for the shares of the picture (per mille) at HIGH_LUMA or over
// and at HIGH_ROOM or over
static void highlight_step(int over, int near) {
    static int from, futile;
    static int64_t down;
    int most = params.wdr >= 2 && !night ? 24 : 0;
    if (futile) {
        if (ae.comp > 0)
            ae.comp--;
        else if (over < HIGH_LEAST || abs(over - futile) * 3 > futile)
            futile = 0;
    } else if (over > HIGH_MOST && ae.comp <= most) {
        // With the luma at its target, and for a second before the first
        // step and the verdict: a stream that starts, or the IR LEDs coming
        // on, clips half the picture
        if (!ae.steady || ((!ae.comp || ae.comp == HIGH_TRIAL) && ae.steady < 12))
            return;
        if (!ae.comp)
            from = over;
        if (ae.comp == HIGH_TRIAL && over * 6 > from * 5) {
            futile = from;
        } else if (ae.comp < most) {
            ae.comp++;
            down = mono_ms();
        }
    } else if (ae.comp > most) {
        ae.comp--;
    } else if (near < HIGH_LEAST && ae.comp > 0 && mono_ms() - down >= HIGH_WAIT) {
        ae.comp--;
    }
}

static double ae_target(void) {
    return AE_TARGET * pow(2, -ae.comp / 16.0);
}

// Black stretch. A veil of stray light lifts the whole picture: a window in
// a dim room, and most of all the IR LEDs' own light at night, where the
// darkest part of the scene came out at 78 of 255. The level that 1% of the
// scene is below, less a margin for noise, is taken to black, white staying
// where it is: `black` is that level, at most BLACK_MAX, following the
// scene by a quarter of the difference a second. It goes into the same
// offset and gain as Protect's brightness and contrast, which apply to the
// stretched picture.
#define BLACK_MAX 80
#define BLACK_MARGIN 6
static int black;

static void apply_levels(void);

// p1, p5: the levels 1% and 5% of the picture as put out are below
static void black_step(int p1, int p5) {
    static int64_t stepped;
    int64_t now = mono_ms();
    if (now - stepped < 1000)
        return;
    stepped = now;
    int want = black;
    if (p1 > 0)
        want = (int)scene_luma(p1) - BLACK_MARGIN;
    else if (p5 == 0) // crushed: the scene's black is somewhere below
        want = black - 4;
    want = want < 0 ? 0 : want > BLACK_MAX ? BLACK_MAX : want;
    if (want == black)
        return;
    int step = (want - black) / 4;
    black += step ? step : want > black ? 1 : -1;
    apply_levels();
}

// The longest exposure of a shutter setting (capture.h), in lines
static int expo_limit(int shutter) {
    return shutter == 1 ? ae.expo_max / 4 : shutter == 2 ? ae.expo_max * 4 : ae.expo_max;
}

// The state of the exposure in the log, for reading a recording against
// later (tools/campair.py): every five minutes, and within a minute of a
// change of a stop
static void ae_log(unsigned luma) {
    static int64_t logged;
    static int last = -1000, lines;
    int64_t now = mono_ms();
    int total = (int)(log2(ae.expo) * 16) + ae.gain + ae.dgain;
    if (logged && now - logged < 60000)
        return;
    // (The first line is of a stream that has just started: the second a minute on)
    if (lines != 1 && now - logged < 300000 && abs(total - last) < 16)
        return;
    lines++;
    logged = now;
    last = total;
    int red = 0, blue = 0;
    ctrl_get(hi_st.isp, V4L2_CID_RED_BALANCE, &red);
    ctrl_get(hi_st.isp, V4L2_CID_BLUE_BALANCE, &blue);
    int iridix = 0;
    ctrl_get(hi_st.isp, ctrl_by_name(hi_st.isp, "Dynamic Range Compression"), &iridix);
    log_info("capture: exposure %d lines, gain code %d, digital %d, mean luma %u, target -%d/16 stop, "
             "black %d, figure %d, scene %d (levels %d %d %d %d), Iridix %d, white balance %d %d",
             ae.expo, ae.gain, ae.dgain, luma, ae.comp, black, capture_v4l2_exposure(),
             ae.scene < 0 ? -1 : (int)(ae.scene * 65536), scene_levels[0], scene_levels[1], scene_levels[2],
             scene_levels[3], iridix, red, blue);
}

// Proportional step on exposure first, analog gain once the exposure is at
// its maximum, the ISP's digital gain once that is too, back down the same
// way (as capture/v4l2grab.c). A gain code is ~0.07 EV (jxf2x_again_log2);
// half the error a step, against overshoot.
//
// The luma is left alone within a tenth of the target. Out of that, or
// with the target moved for the highlights, the exposure goes to within 3%
// of it, and the last quarter of a stop in steps of a sixteenth or two: all
// of it at once was a jump of a tenth in the picture each time (2026-11-25).
static void ae_step(unsigned luma, int over, int near) {
    if (ae.fd < 0)
        return;
    // All black: a frame or two when the stream starts, or no light at all,
    // which must count as dark (day/night switching reads ae.luma)
    static int dark_frames;
    if (luma)
        dark_frames = 0;
    else if (++dark_frames < 5)
        return;
    else
        luma = 1;
    ae.luma = luma;
    static int64_t logged;
    if (mono_ms() - logged >= 5000) {
        logged = mono_ms();
        log_debug("capture: exposure %d of %d lines, gain code %d of %d, digital %d, mean luma %u, "
                  "target -%d/16 stop, black %d",
                  ae.expo, ae.expo_max, ae.gain, ae.gain_max, ae.dgain, luma, ae.comp, black);
    }
    ae_log(luma);
    // These frames were exposed before the last change
    if (ae.hold > 0) {
        ae.hold--;
        return;
    }
    // (The scene's light can change with the mean where it was)
    scene_step();
    apply_drc();
    apply_tone();
    double ratio = ae_target() / luma;
    // The shutter setting: the longest exposure before the gain goes up,
    // and the longest at all (frames get longer for it once the gain is at
    // its maximum)
    int frame = expo_limit(0), most = expo_limit(params.shutter);
    int first = most < frame ? most : frame;
    if (ae.expo < first && ae.gain > ae.gain_min && ratio > 0.7) {
        // Gain where exposure would do (the shutter setting grew longer, or
        // the gain went up while it was short): trade a part at a time, up
        // to a stop, 16 gain codes
        int e2 = ae.expo * 2 > first ? first : ae.expo * 2;
        int codes = (int)(log2((double)e2 / ae.expo) * 16);
        if (codes > ae.gain - ae.gain_min) {
            codes = ae.gain - ae.gain_min;
            e2 = ae.expo * pow(2, codes / 16.0);
        }
        if (codes > 0) {
            ae.expo = e2;
            ae.gain -= codes;
            ctrl_set(ae.fd, V4L2_CID_EXPOSURE, ae.expo);
            ctrl_set(ae.fd, V4L2_CID_ANALOGUE_GAIN, ae.gain);
            ae.hold = AE_HOLD;
            apply_drc();
            apply_tone();
            return;
        }
    }
    double band = ae.moving ? 0.03 : 0.1;
    ae.steady = ae.expo <= most && fabs(ratio - 1) < band ? ae.steady + 1 : 0;
    int comp = ae.comp;
    highlight_step(over, near);
    if (ae.comp != comp) {
        ratio = ae_target() / luma;
        band = 0.03;
    }
    ae.moving = ae.expo > most || fabs(ratio - 1) >= band;
    if (!ae.moving)
        return;
    if (ratio > 0.8 && ratio < 1.25) {
        int steps = (int)(fabs(log2(ratio)) * 16 / 2 + 0.5);
        ratio = pow(2, (ratio > 1 ? 1 : -1) * (steps > 1 ? steps : 1) / 16.0);
    }
    ae_move(ratio);
}

static void ae_move(double ratio) {
    int frame = expo_limit(0), most = expo_limit(params.shutter);
    int first = most < frame ? most : frame;
    int codes = (int)(fabs(log2(ratio)) / 0.07 / 2);
    codes = codes < 1 ? 1 : codes > 10 ? 10 : codes;
    int e = ae.expo * (ratio > 2 ? 2 : ratio < 0.5 ? 0.5 : ratio);
    // (A line at least: a few lines of exposure do not take a sixteenth of a stop)
    e = ratio > 1 && e == ae.expo ? e + 1 : e;
    int was = ae.expo;
    int dgain = ae.dgain;
    if (ae.expo > most)
        ae.expo = most; // the setting changed
    else if (ratio > 1 && ae.expo >= first && ae.gain < ae.gain_max)
        ae.gain = ae.gain + codes > ae.gain_max ? ae.gain_max : ae.gain + codes;
    else if (ratio > 1 && ae.expo >= first && ae.expo < most)
        ae.expo = e > most ? most : e;
    else if (ratio > 1 && ae.expo >= first)
        // The sensor is at its most: the ISP's gain, which adds no light
        ae.dgain = ae.dgain + codes > ae.dgain_max ? ae.dgain_max : ae.dgain + codes;
    else if (ratio < 1 && ae.dgain > 0)
        ae.dgain = ae.dgain - codes < 0 ? 0 : ae.dgain - codes;
    else if (ratio < 1 && ae.expo > first)
        ae.expo = e < first ? first : e;
    else if (ratio < 1 && ae.gain > ae.gain_min)
        ae.gain = ae.gain - codes < ae.gain_min ? ae.gain_min : ae.gain - codes;
    else
        ae.expo = e < ae.expo_min ? ae.expo_min : e > first ? first : e;
    // A frame as long as its exposure needs: the blanking before a longer
    // exposure, after a shorter one (the driver limits one by the other)
    int vblank = ae.vblank + (ae.expo > ae.expo_max ? ae.expo - ae.expo_max : 0);
    if (ae.expo > was)
        ctrl_set(ae.fd, V4L2_CID_VBLANK, vblank);
    ctrl_set(ae.fd, V4L2_CID_EXPOSURE, ae.expo);
    if (ae.expo < was)
        ctrl_set(ae.fd, V4L2_CID_VBLANK, vblank);
    ctrl_set(ae.fd, V4L2_CID_ANALOGUE_GAIN, ae.gain);
    if (ae.dgain != dgain)
        ctrl_set(hi_st.isp, V4L2_CID_DIGITAL_GAIN, (int)(256 * pow(2, ae.dgain / 16.0) + 0.5));
    ae.hold = AE_HOLD;
    apply_drc();
    apply_tone();
}

// A gain code's EV: jxf2x's codes step 1/16 within each octave
static double gain_ev(int code) {
    return code / 16 + log2(1 + (code % 16) / 16.0);
}

// The least analog gain. With the JX-F22's codes under 16 (gains under 2)
// the black level is not one over the frame: over it at the left, which the
// white balance's gains make pink, and under it at the right, where the
// shadows are cut off, and the last rows pink too. From 16 up it is one.
// Seen where Iridix lifts the shadows: the wall left of a window pink and
// the one right of it black at code 0, both grey with the same light at
// half the exposure and code 16, 32 or 48 (2026-11-26,
// build/av-debug/2026-11-26-hdr-high/black-gain/). It costs a stop of
// exposure by day.
#define AE_GAIN_LEAST 16

// The light of the scene, by the ISP's exposure histogram: of what the
// sensor gives, before Iridix and the tone curve, so it is the scene's and
// no picture setting's. Its levels (of 255, linear, about SCENE_BLACK of it
// there without light) go with the exposure and the gain: (1346 lines, gain
// code 24), (673, 40) and (336, 56) gave one histogram (2026-11-26,
// build/av-debug/2026-11-26-hdr-high/hist-gain.txt).
//
// The measure is the middle of the scene: the levels that 40, 50, 60 and
// 70% of the frame are below, their geometric mean. The histogram's four
// thresholds are kept at those levels, each found between its neighbours.
// With the thresholds fixed at 8, 16, 32 and 64 and the median taken
// between them, a dim room with a window had more than half the frame under
// the lowest, and the median found there was the same at any exposure: the
// figure went with the exposure in use, Iridix with the figure, and auto
// exposure with Iridix, 3 stops up and down in a morning. Now, with the
// target luma moved to push the exposure a stop down and 2.8 stops up under
// one light, the figure moves a tenth of that (scene-bias-test.txt).
//
// Not higher shares: the sky begins at 75% in that scene, the white near
// the IR LEDs at 87% at night, and a level in the gap before them is
// anywhere. Not lower: with HDR High holding the exposure down for the
// sky, a quarter of that frame is at 2 and 3, where a level cannot be told
// from black (a third of a change of exposure in the figure with 25% as
// the lowest share).
//
// As the exposure the scene needs, in stops: log2(lines x gain) with the
// measure at SCENE_LEVEL, which is where it is with HDR Medium at night, so
// the figure there is that of capture_v4l2_exposure(). -1 without the
// histogram (a driver before 2026-11-26).
#define SCENE_LEVEL 4.96  // log2 of the level over SCENE_BLACK
#define SCENE_BLACK 2.0
#define SCENE_SETTLE 240  // ms from new thresholds to a histogram by them (160 measured)
static const double scene_shares[4] = {0.40, 0.50, 0.60, 0.70};
static unsigned scene_ctrl, scene_levels_ctrl;
static int64_t scene_levels_ms;

static int scene_levels_set(const uint8_t *levels) {
    uint8_t set[4];  // (written back by the call)
    memcpy(set, levels, sizeof(set));
    if (ctrl_array(hi_st.isp, scene_levels_ctrl, set, sizeof(set), 1) < 0)
        return -1;
    memcpy(scene_levels, levels, sizeof(scene_levels));
    scene_levels_ms = mono_ms();
    return 0;
}

// log2 of the scene's middle level over black, and the thresholds moved to
// where the histogram puts the four levels; -1 with no histogram to go by
static double scene_level(void) {
    uint32_t bin[5];
    if (!scene_ctrl || mono_ms() - scene_levels_ms < SCENE_SETTLE)
        return -1;
    if (ctrl_array(hi_st.isp, scene_ctrl, bin, sizeof(bin), 0) < 0) {
        log_warn("capture: exposure histogram: %s", strerror(errno));
        scene_ctrl = 0;
        return -1;
    }
    // Level and share below it, from black to white; between two of them
    // the share goes with the log of the level over black
    double level[6] = {SCENE_BLACK, scene_levels[0], scene_levels[1], scene_levels[2], scene_levels[3], 255};
    double below[6] = {0, 0, 0, 0, 0, 65536};
    for (int i = 0; i < 4; i++)
        below[i + 1] = below[i] + bin[i];
    double sum = 0;
    uint8_t next[4];
    for (int k = 0; k < 4; k++) {
        double want = scene_shares[k] * 65536, v;
        int i = 1;
        while (i < 5 && below[i] < want)
            i++;
        // (Over the last threshold: on along the line of the two last, to
        // twice it at most. Between it and white, where the clipped ones
        // are, the level found was far over, and under at the next turn)
        int j = i < 5 ? i : 4;
        double a = log(level[j - 1] - SCENE_BLACK + 0.25), b = log(level[j] - SCENE_BLACK + 0.25);
        double part = below[j] - below[j - 1] >= 1 ? (want - below[j - 1]) / (below[j] - below[j - 1])
                      : i < 5 ? 1 : 1e9;
        double l = a + (b - a) * part;
        v = SCENE_BLACK - 0.25 + exp(l > b + M_LN2 ? b + M_LN2 : l);
        v = v < SCENE_BLACK + 0.5 ? SCENE_BLACK + 0.5 : v > 254 ? 254 : v;
        sum += log2(v - SCENE_BLACK);
        // (In order and apart, 2 to 254)
        int t = (int)(v + 0.5), least = k ? next[k - 1] + 1 : 2;
        t = t < least ? least : t > 251 + k ? 251 + k : t;
        next[k] = t;
    }
    if (memcmp(next, scene_levels, sizeof(next)) && scene_levels_set(next) < 0) {
        log_warn("capture: exposure histogram thresholds: %s", strerror(errno));
        scene_ctrl = 0;
    }
    return sum / 4;
}

// Taken with the exposure that made the frame known (ae_step), and
// followed over SCENE_FOLLOW unless it is a stop off: one reading is a
// code either way of the last (the thresholds are whole levels, 5 to 15 of
// them in a dim room), and with the mean of four Iridix went a step up and
// down every few seconds where its fade begins (2026-11-26)
#define SCENE_FOLLOW 3000  // ms
static void scene_step(void) {
    static int64_t stepped;
    double m = scene_level();
    if (m < 0)
        return;
    double ev = log2(ae.expo) + gain_ev(ae.gain) + ae.dgain / 16.0 - (m - SCENE_LEVEL);
    int64_t now = mono_ms();
    double part = now - stepped >= SCENE_FOLLOW ? 1 : (double)(now - stepped) / SCENE_FOLLOW;
    stepped = now;
    ae.scene = ae.scene < 0 || fabs(ev - ae.scene) > 1 ? ev : ae.scene + (ev - ae.scene) * part;
}

// What Iridix and the tone curve go by: the gain code the scene needs at
// the longest exposure of a frame, 16 a stop. By the histogram, so that
// what they do to the picture does not come back to them: by the gain in
// use, more Iridix was a lighter picture, a lower gain and more Iridix yet
// (2026-11-26). It moves when the scene has, by a code and a half. Without
// the histogram, or with `gain` set, the gain in use.
static int light_code(int gain) {
    static int code;
    if (ae.fd < 0)
        return 0;
    if (gain || ae.scene < 0)
        return ae.gain + ae.dgain;
    int frame = expo_limit(0), most = expo_limit(params.shutter);
    double c = (ae.scene - log2(most < frame ? most : frame)) * 16;
    if (fabs(c - code) >= 1.5)
        code = (int)floor(c + 0.5);
    return code < 0 ? 0 : code;
}

static void ae_init(int fd) {
    ae.fd = -1;
    ae.luma = 0;
    ae.scene = -1;
    scene_ctrl = ctrl_by_name(hi_st.isp, "Exposure Histogram");
    scene_levels_ctrl = ctrl_by_name(hi_st.isp, "Exposure Histogram Thresholds");
    static const uint8_t first[4] = {8, 16, 32, 64};
    if (!scene_levels_ctrl || scene_levels_set(first) < 0) {
        log_warn("capture: no exposure histogram (%u %u: %s), HDR by the gain in use", scene_ctrl,
                 scene_levels_ctrl, strerror(errno));
        scene_ctrl = 0;
    }
    ae.dgain = ae.dgain_max = ae.comp = ae.steady = ae.hold = ae.moving = 0;
    int one, most;
    if (ctrl_range(hi_st.isp, V4L2_CID_DIGITAL_GAIN, &one, &most) == 0 && one > 0) {
        ae.dgain_max = (int)(log2((double)most / one) * 16);
        ctrl_set(hi_st.isp, V4L2_CID_DIGITAL_GAIN, one);
    }
    // The sensor's own frame length first: a uvcd before this one may have
    // left frames long (the long shutter setting), and the exposure's range
    // follows the blanking
    struct v4l2_queryctrl q = {.id = V4L2_CID_VBLANK};
    ae.vblank = 0;
    if (fd >= 0 && xioctl(fd, VIDIOC_QUERYCTRL, &q) == 0) {
        ae.vblank = q.default_value;
        ctrl_set(fd, V4L2_CID_VBLANK, ae.vblank);
    }
    if (fd < 0 || ctrl_get(fd, V4L2_CID_EXPOSURE, &ae.expo) < 0 ||
        ctrl_get(fd, V4L2_CID_ANALOGUE_GAIN, &ae.gain) < 0 ||
        ctrl_range(fd, V4L2_CID_EXPOSURE, &ae.expo_min, &ae.expo_max) < 0 ||
        ctrl_range(fd, V4L2_CID_ANALOGUE_GAIN, &ae.gain_min, &ae.gain_max) < 0) {
        log_warn("capture: no exposure controls, auto exposure off");
        return;
    }
    if (ae.gain_min < AE_GAIN_LEAST && ae.gain_max > AE_GAIN_LEAST)
        ae.gain_min = AE_GAIN_LEAST;
    if (ae.gain < ae.gain_min) {
        // (The same light with it: the exposure shorter by as much)
        int e = (int)(ae.expo / pow(2, gain_ev(ae.gain_min) - gain_ev(ae.gain)));
        ae.expo = e < ae.expo_min ? ae.expo_min : e;
        ae.gain = ae.gain_min;
        ctrl_set(fd, V4L2_CID_EXPOSURE, ae.expo);
        ctrl_set(fd, V4L2_CID_ANALOGUE_GAIN, ae.gain);
    }
    // (Without the blanking control the long shutter setting only fails to
    // lengthen the frames)
    ae.fd = fd;
}

// ISP settings

// Protect's HDR setting, Off, Medium, High (isp.c): Iridix off, at 32 and at
// 64 (more makes a haze: black at 60 of 255 for 64), and less of it as the
// scene needs more gain (light_code), none from 16x: in the dark it lifts
// the noise to a grey picture (mean luma 56 for 16 without it, at full
// gain).
//
// Iridix lifts the mean, and auto exposure lowers the gain for it: the
// exposure figure reads a lighter scene, by 2.5 stops for 64 in an IR
// night. Where the figure is read for the day, at night with the LEDs off,
// Iridix is what those readings have been tuned with whatever the setting:
// 32, less with the gain in use. With High set at night it went by that
// gain to 64, the figure under the day level, and the look without the
// LEDs read day by the lift alone: day for 8 s (2026-11-26). In day mode
// it is off before the figure gets to the night level.
static void apply_drc(void) {
    static int ctrl = -1, last = -1;
    int fd = hi_st.isp;
    if (ctrl < 0)
        ctrl = ctrl_by_name(fd, "Dynamic Range Compression");
    if (!ctrl)
        return;
    int look = night && !leds;
    int full = params.wdr <= 0 ? 0 : params.wdr == 1 || look || ae.scene < 0 ? 32 : 64;
    // More of it where the target is lowered for the highlights, half as
    // much again for a stop
    if (full && ae.fd >= 0 && !night)
        full += ae.comp;
    // Gain codes are 16 an octave: all of it up to 2x, down to none at 16x
    int g = light_code(look);
    int v = g <= 16 ? full : g >= 64 ? 0 : full * (64 - g) / 48;
    if (look || ae.scene < 0)
        v = v / 8 * 8;
    if (v != last)
        ctrl_set(fd, ctrl, v);
    last = v;
}

// The tone curve's added contrast halves the slope of the shadows and of
// the highlights. A picture short of light is mostly shadows: all of it up
// to where the scene needs a gain of 4x (code 32, light_code), down to
// plain sRGB at 16x, in eight steps (each rewrites the ISP's table). A
// scene with more range than the sensor needs both ends.
static void apply_tone(void) {
    static int ctrl = -1, last = -1;
    int fd = hi_st.isp;
    if (ctrl < 0)
        ctrl = ctrl_by_name(fd, "Tone Curve Contrast");
    if (!ctrl)
        return;
    // (By the gain in use where the exposure is read for the day, as Iridix)
    int g = light_code(night && !leds);
    int v = g <= 32 ? 128 : g >= 64 ? 0 : (64 - g) / 4 * 16;
    // And half of it for a stop off the target for the highlights, with
    // every step of that: in steps of a quarter stop the picture changed
    // enough at each for auto exposure to move and the step to be taken back
    int c = ae.fd < 0 ? 128 : 128 - ae.comp * 4;
    v = v < c ? v : c;
    v = v < 0 ? 0 : v;
    if (v != last)
        ctrl_set(fd, ctrl, v);
    last = v;
}

// Protect's 0-100 (50 neutral) onto a control's range around its default
static int level(int fd, unsigned id, int v) {
    struct v4l2_queryctrl q = {.id = id};
    if (!id || xioctl(fd, VIDIOC_QUERYCTRL, &q) < 0)
        return -1;
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    int x = v <= 50 ? q.minimum + (q.default_value - q.minimum) * v / 50
                    : q.default_value + (q.maximum - q.default_value) * (v - 50) / 50;
    return ctrl_set(fd, id, x);
}

// Protect's brightness and contrast (0-100, 50 the driver's default) on the
// black-stretched picture, as one offset and gain: the driver puts out
// y * c / 128 + 128 - c + b, and (y - black) * 255 / (255 - black) is to go
// through that with Protect's two settings.
static void apply_levels(void) {
    int fd = hi_st.isp;
    struct v4l2_queryctrl qb = {.id = V4L2_CID_BRIGHTNESS}, qc = {.id = V4L2_CID_CONTRAST};
    if (xioctl(fd, VIDIOC_QUERYCTRL, &qb) < 0 || xioctl(fd, VIDIOC_QUERYCTRL, &qc) < 0)
        return;
    int v = params.brightness < 0 ? 0 : params.brightness > 100 ? 100 : params.brightness;
    int bu = v <= 50 ? qb.minimum + (qb.default_value - qb.minimum) * v / 50
                     : qb.default_value + (qb.maximum - qb.default_value) * (v - 50) / 50;
    v = params.contrast < 0 ? 0 : params.contrast > 100 ? 100 : params.contrast;
    int cu = v <= 50 ? qc.minimum + (qc.default_value - qc.minimum) * v / 50
                     : qc.default_value + (qc.maximum - qc.default_value) * (v - 50) / 50;
    int c = cu * 255 / (255 - black);
    c = c > qc.maximum ? qc.maximum : c;
    int b = bu + (c - cu) - black * c / 128;
    b = b < qb.minimum ? qb.minimum : b > qb.maximum ? qb.maximum : b;
    ctrl_set(fd, V4L2_CID_BRIGHTNESS, b);
    ctrl_set(fd, V4L2_CID_CONTRAST, c);
    if (ctrl_get(fd, V4L2_CID_BRIGHTNESS, &b) == 0 && ctrl_get(fd, V4L2_CID_CONTRAST, &c) == 0) {
        adj_brightness = b;
        adj_contrast = c;
    }
}

static void apply_isp(void) {
    int fd = hi_st.isp;
    apply_levels();
    // Black and white at night (the IR cut filter is out)
    level(fd, V4L2_CID_SATURATION, night ? 0 : params.saturation);
    level(fd, V4L2_CID_SHARPNESS, params.sharpness);
    level(fd, ctrl_by_name(fd, "Noise Reduction"), params.denoise);
    // Temporal noise reduction follows the same setting (50: the driver's default)
    level(fd, ctrl_by_name(fd, "Temporal Noise Reduction"), params.denoise);
    apply_drc();
    apply_tone();
}

// Streams

static int encoder_open(struct stream *s) {
    if ((s->enc = open_named("t20-h264")) < 0) {
        log_error("capture: no H.264 encoder (t20-vpu not loaded?)");
        return -1;
    }
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
    f.fmt.pix.width = s->width;
    f.fmt.pix.height = s->height;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
    f.fmt.pix.quantization = V4L2_QUANTIZATION_FULL_RANGE;
    TRY(xioctl(s->enc, VIDIOC_S_FMT, &f));
    struct v4l2_streamparm parm = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
    parm.parm.output.timeperframe = (struct v4l2_fract){1, cfg->fps};
    TRY(xioctl(s->enc, VIDIOC_S_PARM, &parm));
    TRY(ctrl_set(s->enc, V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 1));
    TRY(ctrl_set(s->enc, V4L2_CID_MPEG_VIDEO_BITRATE, s->kbps * 1000));
    TRY(ctrl_set(s->enc, V4L2_CID_MPEG_VIDEO_GOP_SIZE, s->gop));
    ctrl_set(s->enc, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 15);
    ctrl_set(s->enc, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 40);

    struct v4l2_requestbuffers req = {
        .count = ISP_BUFS + 1, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_DMABUF};
    TRY(xioctl(s->enc, VIDIOC_REQBUFS, &req));
    req = (struct v4l2_requestbuffers){
        .count = ENC_BUFS, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    TRY(xioctl(s->enc, VIDIOC_REQBUFS, &req));
    for (unsigned i = 0; i < ENC_BUFS; i++) {
        struct v4l2_buffer b = {.type = req.type, .memory = req.memory, .index = i};
        TRY(xioctl(s->enc, VIDIOC_QUERYBUF, &b));
        s->bs[i] = mmap(NULL, b.length, PROT_READ, MAP_SHARED, s->enc, b.m.offset);
        if (s->bs[i] == MAP_FAILED) {
            s->bs[i] = NULL;
            TRY(-1);
        }
        s->bs_len[i] = b.length;
        TRY(xioctl(s->enc, VIDIOC_QBUF, &b));
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    TRY(xioctl(s->enc, VIDIOC_STREAMON, &t));
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    TRY(xioctl(s->enc, VIDIOC_STREAMON, &t));
    return 0;
}

static int isp_open(struct stream *s) {
    if ((s->isp = open_named(s->isp_name)) < 0) {
        log_error("capture: no %s (t20-isp not loaded?)", s->isp_name);
        return -1;
    }
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    f.fmt.pix.width = s->width;
    f.fmt.pix.height = s->height;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
    TRY(xioctl(s->isp, VIDIOC_S_FMT, &f));
    if ((int)f.fmt.pix.width != s->width || (int)f.fmt.pix.height != s->height) {
        log_error("capture: %s gives %ux%u, not %dx%d", s->isp_name, f.fmt.pix.width,
                  f.fmt.pix.height, s->width, s->height);
        return -1;
    }
    s->bpl = f.fmt.pix.bytesperline;
    // The low-resolution frames are read (auto exposure, raw frames): cached
    // buffers if the driver gives them (uncached reads run at a few MB/s)
    struct v4l2_requestbuffers req = {
        .count = ISP_BUFS, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
        .flags = s == &lo_st ? V4L2_MEMORY_FLAG_NON_COHERENT : 0};
    TRY(xioctl(s->isp, VIDIOC_REQBUFS, &req));
    if (req.count != ISP_BUFS) {
        log_error("capture: %s: %u buffers", s->isp_name, req.count);
        return -1;
    }
    for (unsigned i = 0; i < ISP_BUFS; i++) {
        struct v4l2_buffer b = {.type = req.type, .memory = req.memory, .index = i};
        TRY(xioctl(s->isp, VIDIOC_QUERYBUF, &b));
        void *m = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s->isp, b.m.offset);
        if (m == MAP_FAILED)
            TRY(-1);
        s->map[i] = m;
        s->map_len = b.length;
        struct v4l2_exportbuffer e = {.type = req.type, .index = i, .flags = O_RDONLY | O_CLOEXEC};
        TRY(xioctl(s->isp, VIDIOC_EXPBUF, &e));
        s->dmabuf[i] = e.fd;
        TRY(xioctl(s->isp, VIDIOC_QBUF, &b));
    }
    return 0;
}

static void cover_close(struct stream *s) {
    if (s->map[COVER])
        munmap(s->map[COVER], s->cover_len);
    if (s->dmabuf[COVER] >= 0)
        close(s->dmabuf[COVER]);
    if (s->cover_fd >= 0)
        close(s->cover_fd);
    s->map[COVER] = NULL;
    s->dmabuf[COVER] = s->cover_fd = -1;
    s->cover_black = 0;
}

// A frame of our own that the encoders take as a dma-buf: the input buffer
// of an encoder context that never runs
static int cover_open(struct stream *s) {
    if (s->map[COVER])
        return 0;
    if ((s->cover_fd = open_named("t20-h264")) < 0)
        return -1;
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
    f.fmt.pix.width = s->width;
    f.fmt.pix.height = s->height;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
    TRY(xioctl(s->cover_fd, VIDIOC_S_FMT, &f));
    struct v4l2_requestbuffers req = {
        .count = 1, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP};
    TRY(xioctl(s->cover_fd, VIDIOC_REQBUFS, &req));
    struct v4l2_buffer b = {.type = req.type, .memory = req.memory, .index = 0};
    TRY(xioctl(s->cover_fd, VIDIOC_QUERYBUF, &b));
    if (b.length < s->bpl * s->height * 3 / 2)
        return -1;
    void *m = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s->cover_fd, b.m.offset);
    if (m == MAP_FAILED)
        TRY(-1);
    s->map[COVER] = m;
    s->cover_len = b.length;
    struct v4l2_exportbuffer e = {.type = req.type, .index = 0, .flags = O_RDONLY | O_CLOEXEC};
    TRY(xioctl(s->cover_fd, VIDIOC_EXPBUF, &e));
    s->dmabuf[COVER] = e.fd;
    return 0;
}

// The privacy zones over the frame in ISP buffer i, before anything but
// auto exposure sees it. Returns the buffer to encode, -1 for none (never
// an uncovered frame).
//
// With the whole picture masked (Home Assistant's privacy mode) both streams
// encode a cover painted black once: painting 3 MB of uncached memory 25
// times a second would take much of the CPU. Else the main stream's zones
// are painted in the ISP's buffer. The low stream's ISP buffers are cached,
// and nothing writes the cache back for the encoder (videobuf2's dma-bufs
// do not sync), so its painted frames are copied to the uncached cover.
static int cover_frame(struct stream *s, unsigned i) {
    int use = i;
    pthread_mutex_lock(&mask_lock);
    if (s->plan_gen != mask_gen) {
        mask_plan_free(&s->plan);
        if (mask_plan(&s->plan, &masks, s->width, s->height) < 0)
            log_warn("capture: no memory for the privacy zones: all of %s masked", s->isp_name);
        s->plan_gen = mask_gen;
        s->cover_failed = 0;
    }
    s->seen = s->plan_gen;
    pthread_mutex_unlock(&mask_lock);

    // (Only this thread touches the plan from here)
    const struct mask_plan *p = &s->plan;
    int lo = s == &lo_st;
    if (!p->full && !p->n) {
        cover_close(s);
        return use;
    }
    if (lo)
        mask_paint(p, s->map[i], s->bpl, s->width, s->height); // for raw frames
    if (!p->full && !lo) {
        cover_close(s);
        mask_paint(p, s->map[i], s->bpl, s->width, s->height);
        __sync_synchronize(); // write-combined: out before the encoder reads
        return use;
    }
    if (!s->cover_failed && cover_open(s) < 0) {
        log_warn("capture: %s: no buffer for the privacy zones", s->isp_name);
        cover_close(s);
        s->cover_failed = 1;
    }
    if (s->cover_failed) {
        if (lo)
            return -1;
        mask_paint(p, s->map[i], s->bpl, s->width, s->height);
        __sync_synchronize(); // write-combined: out before the encoder reads
        return use;
    }
    if (!p->full)
        memcpy(s->map[COVER], s->map[i], s->bpl * s->height * 3 / 2);
    else if (!s->cover_black)
        mask_paint(p, s->map[COVER], s->bpl, s->width, s->height);
    s->cover_black = p->full;
    __sync_synchronize();
    return COVER;
}

static void stream_close(struct stream *s) {
    enum v4l2_buf_type t;
    cover_close(s);
    mask_plan_free(&s->plan);
    s->plan_gen = 0;
    if (s->isp >= 0) {
        t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(s->isp, VIDIOC_STREAMOFF, &t);
    }
    if (s->enc >= 0) {
        for (unsigned i = 0; i < ENC_BUFS; i++)
            if (s->bs[i])
                munmap(s->bs[i], s->bs_len[i]);
        close(s->enc);
    }
    for (unsigned i = 0; i < ISP_BUFS; i++) {
        if (s->dmabuf[i] >= 0)
            close(s->dmabuf[i]);
        if (s->map[i])
            munmap(s->map[i], s->map_len);
    }
    if (s->isp >= 0)
        close(s->isp);
    s->isp = s->enc = -1;
    memset(s->map, 0, sizeof(s->map));
    memset(s->bs, 0, sizeof(s->bs));
    for (unsigned i = 0; i < ISP_BUFS; i++)
        s->dmabuf[i] = -1;
}

// The JPEG encoder: the main ISP buffers as dma-bufs in, one JFIF out
static int jpeg_open(void) {
    if ((jpeg_fd = open_named("t20-jpeg")) < 0) {
        log_warn("capture: no JPEG encoder, no snapshots");
        return -1;
    }
    ctrl_set(jpeg_fd, V4L2_CID_JPEG_COMPRESSION_QUALITY, JPEG_QUALITY);
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
    f.fmt.pix.width = hi_st.width;
    f.fmt.pix.height = hi_st.height;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
    TRY(xioctl(jpeg_fd, VIDIOC_S_FMT, &f));
    struct v4l2_requestbuffers req = {
        .count = ISP_BUFS + 1, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_DMABUF};
    TRY(xioctl(jpeg_fd, VIDIOC_REQBUFS, &req));
    // A cached JPEG buffer if the driver gives one: copied out uncached, a
    // snapshot took 40-60 ms more
    req = (struct v4l2_requestbuffers){.count = 1,
                                       .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                       .memory = V4L2_MEMORY_MMAP,
                                       .flags = V4L2_MEMORY_FLAG_NON_COHERENT};
    TRY(xioctl(jpeg_fd, VIDIOC_REQBUFS, &req));
    struct v4l2_buffer b = {.type = req.type, .memory = req.memory, .index = 0};
    TRY(xioctl(jpeg_fd, VIDIOC_QUERYBUF, &b));
    jpeg_map = mmap(NULL, b.length, PROT_READ, MAP_SHARED, jpeg_fd, b.m.offset);
    if (jpeg_map == MAP_FAILED) {
        jpeg_map = NULL;
        TRY(-1);
    }
    jpeg_map_len = b.length;
    TRY(xioctl(jpeg_fd, VIDIOC_QBUF, &b));
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    TRY(xioctl(jpeg_fd, VIDIOC_STREAMON, &t));
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    TRY(xioctl(jpeg_fd, VIDIOC_STREAMON, &t));
    return 0;
}

static void jpeg_close(void) {
    if (jpeg_map)
        munmap(jpeg_map, jpeg_map_len);
    if (jpeg_fd >= 0)
        close(jpeg_fd);
    jpeg_map = NULL;
    jpeg_fd = -1;
}

// One JPEG of ISP buffer i into jpeg; req_lock held
static void jpeg_encode(unsigned i, const struct v4l2_buffer *ib) {
    struct v4l2_buffer ob = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_DMABUF,
                             .index = i, .bytesused = hi_st.bpl * hi_st.height * 3 / 2};
    struct v4l2_buffer cb = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    ob.m.fd = hi_st.dmabuf[i];
    ob.timestamp = ib->timestamp;
    if (xioctl(jpeg_fd, VIDIOC_QBUF, &ob) < 0 || xioctl(jpeg_fd, VIDIOC_DQBUF, &cb) < 0) {
        log_warn("capture: JPEG: %s", strerror(errno));
        return;
    }
    xioctl(jpeg_fd, VIDIOC_DQBUF, &ob);
    if (!(cb.flags & V4L2_BUF_FLAG_ERROR)) {
        uint8_t *p = realloc(jpeg, cb.bytesused);
        if (p) {
            memcpy(p, jpeg_map, cb.bytesused);
            jpeg = p;
            jpeg_len = cb.bytesused;
            jpeg_ms = mono_ms();
        }
    }
    cb.flags = 0;
    xioctl(jpeg_fd, VIDIOC_QBUF, &cb);
}

// Auto exposure from this ISP frame, as the ISP wrote it (privacy zones and all)
static void expose(struct stream *s, unsigned i, unsigned seq) {
    if (s == &lo_st && seq % 2 == 0) {
        // (The levels as put out; at most 254, 255 being the clipped ones)
        int p1, p5, over = 0, near, high = output_luma(HIGH_LUMA), room = output_luma(HIGH_ROOM);
        high = high > 254 ? 254 : high < 1 ? 1 : high;
        room = room > high ? high : room < 0 ? 0 : room;
        unsigned luma = mean_luma(s->map[i], s->width, s->height, s->bpl, &p1, &p5, high, &over,
                                  room, &near);
        // (Aiming at the mean of the black-stretched picture instead: at
        // night the gain went from 8x to 19x and the veil with it, past
        // what the stretch takes away, 2026-11-12)
        ae_step(scene_luma(luma), over, near);
        black_step(p1, p5);
    }
}

// Serve the requests that need this ISP frame (before it goes back); use:
// the buffer to encode for it (cover_frame)
static void serve(struct stream *s, unsigned i, int use, const struct v4l2_buffer *ib) {
    if (!jpeg_want && !raw_want)
        return;
    pthread_mutex_lock(&req_lock);
    if (s->seen != mask_gen) { // the zones changed since: the next frame has them
        pthread_mutex_unlock(&req_lock);
        return;
    }
    if (s == &hi_st && jpeg_want && jpeg_fd >= 0) {
        jpeg_encode(use, ib);
        jpeg_want = 0;
        pthread_cond_broadcast(&req_cond);
    }
    if (s == &lo_st && raw_want) {
        size_t y = (size_t)s->width * s->height, len = raw_chroma ? y * 3 / 2 : y;
        raw_len = -1;
        if (len <= raw_cap) {
            const uint8_t *p = s->map[i];
            for (int r = 0; r < s->height; r++)
                memcpy(raw_buf + (size_t)r * s->width, p + r * s->bpl, s->width);
            if (raw_chroma)
                for (int r = 0; r < s->height / 2; r++)
                    memcpy(raw_buf + y + (size_t)r * s->width,
                           p + s->bpl * s->height + r * s->bpl, s->width);
            raw_len = len;
            raw_w = s->width;
            raw_h = s->height;
        }
        raw_want = 0;
        pthread_cond_broadcast(&req_cond);
    }
    pthread_mutex_unlock(&req_lock);
}

// ISP frame -> encoder -> source, one frame at a time
static void *stream_main(void *arg) {
    struct stream *s = arg;
    unsigned seq = 0;
    while (running) {
        struct pollfd pfd = {.fd = s->isp, .events = POLLIN};
        if (poll(&pfd, 1, 1000) <= 0) {
            log_warn("capture: no frame from %s", s->isp_name);
            continue;
        }
        struct v4l2_buffer ib = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        if (xioctl(s->isp, VIDIOC_DQBUF, &ib) < 0)
            continue;
        expose(s, ib.index, seq++);
        int use = cover_frame(s, ib.index);
        if (use < 0) {
            xioctl(s->isp, VIDIOC_QBUF, &ib);
            continue;
        }
        serve(s, ib.index, use, &ib);

        struct v4l2_buffer ob = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_DMABUF,
                                 .index = use, .bytesused = s->bpl * s->height * 3 / 2};
        struct v4l2_buffer cb = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        ob.m.fd = s->dmabuf[use];
        ob.timestamp = ib.timestamp;
        if (xioctl(s->enc, VIDIOC_QBUF, &ob) == 0 && xioctl(s->enc, VIDIOC_DQBUF, &cb) == 0) {
            xioctl(s->enc, VIDIOC_DQBUF, &ob);
            if (!(cb.flags & V4L2_BUF_FLAG_ERROR) && cb.bytesused) {
                struct frame *f = frame_new(cb.bytesused);
                if (f) {
                    memcpy(f->data, s->bs[cb.index], cb.bytesused);
                    f->ts_ms = (int64_t)cb.timestamp.tv_sec * 1000 + cb.timestamp.tv_usec / 1000;
                    source_push(s->src, f);
                    frame_unref(f);
                }
            }
            cb.flags = 0;
            xioctl(s->enc, VIDIOC_QBUF, &cb);
        } else {
            log_warn("capture: %s encoder: %s", s->isp_name, strerror(errno));
        }
        xioctl(s->isp, VIDIOC_QBUF, &ib);
    }
    return NULL;
}

// Start and stop

static int sensor_flips(void) {
    if (sensor < 0)
        return 0;
    TRY(ctrl_set(sensor, V4L2_CID_VFLIP, cfg->flip_v ^ !!params.flip));
    TRY(ctrl_set(sensor, V4L2_CID_HFLIP, cfg->flip_h ^ !!params.mirror));
    return 0;
}

static int start(void) {
    struct stream *ss[2] = {&hi_st, &lo_st};
    for (int i = 0; i < 2; i++) {
        ss[i]->isp = ss[i]->enc = ss[i]->cover_fd = -1;
        for (unsigned j = 0; j <= ISP_BUFS; j++)
            ss[i]->dmabuf[j] = -1;
    }
    if (sensor < 0 && (sensor = open_named("jxf2x")) < 0)
        log_warn("capture: no sensor subdevice: no exposure control, no flips");
    if (sensor_flips() < 0)
        return -1;
    for (int i = 0; i < 2; i++)
        if (isp_open(ss[i]) < 0 || encoder_open(ss[i]) < 0)
            return -1;
    jpeg_open();
    ae_init(sensor);
    apply_isp();
    // Both ISP outputs before either starts the sensor's stream
    for (int i = 0; i < 2; i++) {
        enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        TRY(xioctl(ss[i]->isp, VIDIOC_STREAMON, &t));
    }
    running = 1;
    for (int i = 0; i < 2; i++)
        pthread_create(&ss[i]->thread, NULL, stream_main, ss[i]);
    return 0;
}

static void stop(void) {
    if (running) {
        running = 0;
        pthread_join(hi_st.thread, NULL);
        pthread_join(lo_st.thread, NULL);
    }
    pthread_mutex_lock(&req_lock);
    jpeg_want = raw_want = 0;
    pthread_cond_broadcast(&req_cond);
    pthread_mutex_unlock(&req_lock);
    jpeg_close();
    stream_close(&lo_st);
    stream_close(&hi_st);
}

int capture_v4l2_available(void) {
    int fd = open_named("t20-isp-main");
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

// A new stream connection waits for an IDR before it can send video.
// Request one now rather than waiting for the encoder's normal GOP boundary.
static void request_keyframe(struct source *src) {
    pthread_mutex_lock(&life_lock);
    struct stream *s = src == hi_st.src ? &hi_st : src == lo_st.src ? &lo_st : NULL;
    if (running && s && s->enc >= 0 &&
        ctrl_set(s->enc, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0) < 0)
        log_warn("capture: %s keyframe request: %s", s->isp_name, strerror(errno));
    pthread_mutex_unlock(&life_lock);
}

int capture_v4l2_start(const struct config *c, struct source *hi, struct source *lo) {
    cfg = c;
    // The sensor's native size; the T20's sensors here are all 1080p.
    hi_st = (struct stream){.isp_name = "t20-isp-main", .src = hi, .width = 1920, .height = 1080,
                            .kbps = c->hi_kbps, .gop = c->hi_gop};
    lo_st = (struct stream){.isp_name = "t20-isp-sub", .src = lo, .width = c->lo_width,
                            .height = c->lo_height, .kbps = c->lo_kbps, .gop = c->lo_gop};
    pthread_mutex_lock(&life_lock);
    int rc = start();
    if (rc < 0)
        stop();
    else {
        pthread_mutex_lock(&hi->lock);
        hi->request_keyframe = request_keyframe;
        pthread_mutex_unlock(&hi->lock);
        pthread_mutex_lock(&lo->lock);
        lo->request_keyframe = request_keyframe;
        pthread_mutex_unlock(&lo->lock);
    }
    pthread_mutex_unlock(&life_lock);
    if (rc == 0)
        log_info("capture: V4L2, 1920x1080 @ %d kbit/s, %dx%d @ %d kbit/s, %d fps", c->hi_kbps,
                 c->lo_width, c->lo_height, c->lo_kbps, c->fps);
    return rc;
}

void capture_v4l2_stop(void) {
    pthread_mutex_lock(&life_lock);
    stop();
    if (sensor >= 0)
        close(sensor);
    sensor = -1;
    pthread_mutex_unlock(&life_lock);
    log_info("capture: stopped");
}

// Wait for a stream thread to serve a request; req_lock held
static int wait_served(volatile int *want) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += 2;
    while (*want && running)
        if (pthread_cond_timedwait(&req_cond, &req_lock, &t) == ETIMEDOUT)
            break;
    int ok = !*want;
    *want = 0;
    return ok ? 0 : -1;
}

// The exposure the scene needs to reach the target luma, as the vendor ISP's
// "exposure log2 id" (log2(lines x gain) x 65536, more than the sensor can
// give in the dark): the applied exposure plus what the frames still miss
int capture_v4l2_exposure(void) {
    if (!running || ae.fd < 0 || !ae.luma)
        return -1;
    double ev = log2(ae.expo) + gain_ev(ae.gain) + ae.dgain / 16.0 + log2(ae_target() / ae.luma);
    // On the scale of the auto shutter setting: with a shorter longest
    // exposure the camera runs out of light sooner and night comes sooner,
    // with a longer one later
    ev -= log2((double)expo_limit(params.shutter) / expo_limit(0));
    return ev < 0 ? 0 : (int)(ev * 65536);
}

int capture_v4l2_jpeg(uint8_t **data, size_t *len) {
    int rc = -1;
    pthread_mutex_lock(&req_lock);
    if (running && jpeg_fd >= 0 && (!jpeg || mono_ms() - jpeg_ms > 500)) {
        jpeg_want = 1;
        wait_served(&jpeg_want);
    }
    if (running && jpeg && mono_ms() - jpeg_ms <= 2500 && (*data = malloc(jpeg_len))) {
        memcpy(*data, jpeg, jpeg_len);
        *len = jpeg_len;
        rc = 0;
    }
    pthread_mutex_unlock(&req_lock);
    return rc;
}

int capture_v4l2_raw(uint8_t *buf, size_t cap, int *w, int *h, int chroma) {
    int n = -1;
    pthread_mutex_lock(&req_lock);
    if (running) {
        raw_buf = buf;
        raw_cap = cap;
        raw_chroma = chroma;
        raw_want = 1;
        if (wait_served(&raw_want) == 0 && raw_len > 0) {
            n = raw_len;
            *w = raw_w;
            *h = raw_h;
        }
        raw_buf = NULL;
    }
    pthread_mutex_unlock(&req_lock);
    return n;
}

void capture_v4l2_isp(const struct isp_params *p) {
    pthread_mutex_lock(&life_lock);
    int flips = p->flip != params.flip || p->mirror != params.mirror;
    params = *p;
    if (running) {
        // A flip changes the sensor's Bayer order: the ISP restarts with it
        if (flips) {
            log_info("capture: restarting for %s%s", p->flip ? "flip " : "",
                     p->mirror ? "mirror" : "");
            stop();
            if (start() < 0) {
                log_error("capture: restart failed");
                stop();
            }
        } else {
            apply_isp();
        }
    }
    pthread_mutex_unlock(&life_lock);
    log_info("capture: image brightness %d contrast %d saturation %d sharpness %d denoise %d hdr %d "
             "shutter %s%s%s",
             p->brightness, p->contrast, p->saturation, p->sharpness, p->denoise, p->wdr,
             p->shutter == 1 ? "short" : p->shutter == 2 ? "long" : "auto", p->flip ? " flip" : "",
             p->mirror ? " mirror" : "");
}

void capture_v4l2_mask(const struct mask_set *m) {
    pthread_mutex_lock(&mask_lock);
    masks = *m;
    mask_gen++;
    pthread_mutex_unlock(&mask_lock);
    // The snapshot kept from before (one being made now has the old count)
    pthread_mutex_lock(&req_lock);
    free(jpeg);
    jpeg = NULL;
    jpeg_len = 0;
    pthread_mutex_unlock(&req_lock);
    log_info("capture: %d privacy zones", m->n);
}

void capture_v4l2_night(int on) {
    pthread_mutex_lock(&life_lock);
    night = on;
    if (running)
        apply_isp();
    pthread_mutex_unlock(&life_lock);
    log_info("capture: %s mode", on ? "night" : "day");
}

void capture_v4l2_leds(int on) {
    pthread_mutex_lock(&life_lock);
    leds = on;
    if (running)
        apply_isp();
    pthread_mutex_unlock(&life_lock);
}

#else  // no V4L2 on this host

int capture_v4l2_available(void) { return 0; }
int capture_v4l2_start(const struct config *c, struct source *hi, struct source *lo) { return -1; }
void capture_v4l2_stop(void) {}
int capture_v4l2_jpeg(uint8_t **data, size_t *len) { return -1; }
int capture_v4l2_raw(uint8_t *buf, size_t cap, int *w, int *h, int chroma) { return -1; }
int capture_v4l2_exposure(void) { return -1; }
void capture_v4l2_isp(const struct isp_params *p) {}
void capture_v4l2_mask(const struct mask_set *m) {}
void capture_v4l2_night(int on) {}
void capture_v4l2_leds(int on) {}

#endif
