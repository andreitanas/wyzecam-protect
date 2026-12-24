#include "isp.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "capture.h"
#include "daynight.h"
#include "util.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static cJSON *state; // guarded by lock

// What a G5 Pro reports; Protect overwrites most of it on every connection.
static cJSON *defaults(void) {
    static const struct {
        const char *k;
        double v;
    } nums[] = {
        {"aeTargetPercent", 50}, {"aggressiveAntiFlicker", 0}, {"brightness", 50},
        {"contrast", 50}, {"criticalTmpOfProtect", 40}, {"dZoomCenterX", 50},
        {"dZoomCenterY", 50}, {"dZoomScale", 0}, {"dZoomStreamId", 4},
        {"darkAreaCompensateLevel", 0}, {"denoise", 50}, {"enable3dnr", 1},
        {"enableExternalIr", 0}, {"enableMicroTmpProtect", 1}, {"enablePauseMotion", 0},
        {"flip", 0}, {"focusPosition", 0}, {"forceFilterIrSwitchEvents", 0}, {"hue", 50},
        {"icrCustomValue", 2}, {"icrLightSensorNightThd", 0}, {"icrSensitivity", 0},
        {"irLedLevel", 215},
        {"irOnStsBrightness", 0}, {"irOnStsContrast", 0}, {"irOnStsDenoise", 0},
        {"irOnStsHue", 0}, {"irOnStsSaturation", 0}, {"irOnStsSharpness", 0},
        {"irOnStsWdr", 0}, {"irOnValBrightness", 50}, {"irOnValContrast", 50},
        {"irOnValDenoise", 50}, {"irOnValHue", 50}, {"irOnValSaturation", 50},
        {"irOnValSharpness", 50}, {"irOnValWdr", 1}, {"lensDistortionCorrection", 1},
        {"mirror", 0}, {"queryIrLedStatus", 0}, {"saturation", 50}, {"sharpness", 50},
        {"touchFocusX", 1001}, {"touchFocusY", 1001}, {"wdr", 1}, {"zoomPosition", 0},
    };
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "aeMode", "auto");
    cJSON_AddStringToObject(p, "focusMode", "ztrig");
    cJSON_AddStringToObject(p, "icrSwitchMode", "sensitivity");
    cJSON_AddStringToObject(p, "irLedMode", "auto");
    cJSON_AddNullToObject(p, "masks");
    for (size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); i++)
        cJSON_AddNumberToObject(p, nums[i].k, nums[i].v);
    return p;
}

static int hdr = 1, shutter; // guarded by lock
static struct mask_set masks; // guarded by lock

// {"0": null} without zones, else {"color": [0, 128, 128], "<id>":
// {"update": bool, "coord": [x, y, ...]}, ...}: always all of the zones.
static void read_masks(const cJSON *v, struct mask_set *m) {
    const cJSON *z, *c;
    m->n = 0;
    cJSON_ArrayForEach(z, v) {
        const cJSON *coord = cJSON_GetObjectItemCaseSensitive(z, "coord");
        int n = cJSON_GetArraySize(coord), i = 0;
        double *xy = n ? malloc(n * sizeof(*xy)) : NULL;
        if (!xy)
            continue;
        cJSON_ArrayForEach(c, coord) xy[i++] = c->valuedouble;
        mask_add(m, xy, n / 2);
        free(xy);
    }
}

void isp_masks(char *out, size_t cap) {
    pthread_mutex_lock(&lock);
    mask_format(&masks, out, cap);
    pthread_mutex_unlock(&lock);
}

void isp_init(int hdr_on, int shutter_mode, const char *mask_text) {
    pthread_mutex_lock(&lock);
    hdr = !!hdr_on;
    shutter = shutter_mode;
    state = defaults();
    mask_parse(&masks, mask_text);
    if (masks.n)
        capture_mask(&masks);
    pthread_mutex_unlock(&lock);
}

static int num(const char *k) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(state, k);
    return cJSON_IsNumber(v) ? (int)v->valuedouble : 50;
}

static const char *str(const char *k) {
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(state, k));
    return v ? v : "";
}

int isp_hdr(void) {
    pthread_mutex_lock(&lock);
    int on = hdr;
    pthread_mutex_unlock(&lock);
    return on;
}

void isp_set_hdr(int on) {
    pthread_mutex_lock(&lock);
    int changed = hdr != !!on;
    hdr = !!on;
    pthread_mutex_unlock(&lock);
    if (changed) {
        cJSON *res = isp_change(NULL, 0); // applies it with the other settings
        cJSON_Delete(res);
    }
}

int isp_shutter(void) {
    pthread_mutex_lock(&lock);
    int mode = shutter;
    pthread_mutex_unlock(&lock);
    return mode;
}

void isp_set_shutter(int mode) {
    pthread_mutex_lock(&lock);
    int changed = shutter != mode;
    shutter = mode;
    pthread_mutex_unlock(&lock);
    if (changed)
        cJSON_Delete(isp_change(NULL, 0));
}

cJSON *isp_change(const cJSON *payload, int reset) {
    pthread_mutex_lock(&lock);
    if (reset) {
        cJSON_Delete(state);
        state = defaults();
    }
    const cJSON *item;
    cJSON_ArrayForEach(item, payload) {
        if (!item->string)
            continue;
        cJSON_DeleteItemFromObjectCaseSensitive(state, item->string);
        cJSON_AddItemToObject(state, item->string, cJSON_Duplicate(item, 1));
    }
    const cJSON *zones = cJSON_GetObjectItemCaseSensitive(payload, "masks");
    if (zones) {
        static struct mask_set now;
        memset(&now, 0, sizeof(now));
        read_masks(zones, &now);
        if (memcmp(&now, &masks, sizeof(now))) {
            masks = now;
            capture_mask(&masks);
        }
    }
    struct isp_params p = {
        .brightness = num("brightness"),
        .contrast = num("contrast"),
        .saturation = num("saturation"),
        .sharpness = num("sharpness"),
        .denoise = num("denoise"),
        .flip = num("flip") == 1,
        .mirror = num("mirror") == 1,
        // Not Protect's "wdr", which it always sends as 1 and shows no
        // setting for: its HDR setting, Off, Medium (video hdrMode on) or
        // High (and this hdrMode "superHdr")
        .wdr = !hdr ? 0 : !strcmp(str("hdrMode"), "superHdr") ? 2 : 1,
        .shutter = shutter,
    };
    // Protect's night mode setting, camera side: "manual" is always day
    // (irLedLevel 0) or always night, "auto" switches; irLedLevel 0 keeps the
    // IR LEDs off; "lux" uses the custom level.
    int manual = !strcmp(str("irLedMode"), "manual"), leds = num("irLedLevel") > 0;
    int lux = !strcmp(str("icrSwitchMode"), "lux"), custom = num("icrCustomValue");
    cJSON *res = cJSON_Duplicate(state, 1);
    pthread_mutex_unlock(&lock);
    capture_isp(&p);
    daynight_settings(manual, leds, lux, custom);
    return res;
}
