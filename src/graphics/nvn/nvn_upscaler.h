// Device-free parts of the NVN replay's DM_UPSCALER support: the player's
// choice of a cheap GPU scaler in place of a game's own tensor/NDSR upscaler
// network. nvn_upscaler.inc does the Vulkan work at a compute dispatch.
//
//   game    run the game's own network (default)
//   linear  replace a matched network stage (one sampled texture in, one
//           storage image out, push-constant input/output rectangles) with a
//           bilinear scale in the sqrt(linear) RGB9E5 input space, squared
//           into the linear B10G11R11 output image
//   fsr1    the same replacement with AMD FidelityFX FSR 1 (EASU + RCAS,
//           dm/third_party/fidelityfx-fsr1); both rectangles must start at 0,0
//   probe   log the first such stages and keep running the game's network
//
// DM_UPSCALER_SHARPNESS is RCAS's reduction in stops: 0 strongest, 0.25 the
// default, up to 8. Nothing here depends on Vulkan or the game profile.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { NVN_UP_GAME = 0, NVN_UP_LINEAR = 1, NVN_UP_FSR1 = 2, NVN_UP_PROBE = 3 };

static inline int nvn_up_parse(const char *e, int *bad) {
    *bad = 0;
    if (!e || !*e || !strcmp(e, "game")) return NVN_UP_GAME;
    if (!strcmp(e, "linear") || !strcmp(e, "bilinear")) return NVN_UP_LINEAR;
    if (!strcmp(e, "fsr1") || !strcmp(e, "fsr") || !strcmp(e, "amd-fsr1")) return NVN_UP_FSR1;
    if (!strcmp(e, "probe")) return NVN_UP_PROBE;
    *bad = 1;
    return NVN_UP_GAME;
}

static inline int nvn_up_named(const char *list, const char *key) {
    if (!list || !key) return 0;
    for (const char *p = list; p && *p;) {
        if (!strncmp(p, key, 16) && (p[16] == ',' || !p[16])) return 1;
        p = strchr(p, ',');
        if (p) p++;
    }
    return 0;
}

// The number of keys in a comma-separated list of 16 lowercase hex digits, or
// 0 when the list is empty or malformed (including an empty or short token).
static inline int nvn_up_keylist_count(const char *list) {
    if (!list || !*list) return 0;
    int n = 0;
    const char *p = list;
    while (*p) {
        for (int i = 0; i < 16; i++) {
            char c = p[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
        }
        p += 16;
        if (*p == ',') {
            p++;
            if (!*p) return 0;
        } else if (*p) {
            return 0;
        }
        n++;
    }
    return n;
}

typedef struct { uint32_t x, y, w, h; } nvn_up_rect;

// Push-constant rectangles: origin x, y, then the last texel relative to the
// origin (inclusive), inside a w x h texture.
static inline int nvn_up_rect_parse(const uint32_t v[4], uint32_t w, uint32_t h, nvn_up_rect *r) {
    uint64_t rw = (uint64_t)v[2] + 1, rh = (uint64_t)v[3] + 1;
    if (!w || !h || (uint64_t)v[0] + rw > w || (uint64_t)v[1] + rh > h) return 0;
    *r = (nvn_up_rect){v[0], v[1], (uint32_t)rw, (uint32_t)rh};
    return 1;
}

// An enlargement (not a copy or reduction).
static inline int nvn_up_accept(nvn_up_rect in, nvn_up_rect out) {
    return out.w >= in.w && out.h >= in.h && (out.w > in.w || out.h > in.h);
}

// FSR 1's EASU takes an input viewport and output aligned to the top-left
// corner: both rectangles must start at the texture origin.
static inline int nvn_up_fsr_rects(nvn_up_rect in, nvn_up_rect out) {
    return !in.x && !in.y && !out.x && !out.y && nvn_up_accept(in, out);
}

// RCAS sharpness reduction in stops, 0..8; unset/empty is 0.25; *bad is set
// for a partial parse, non-finite value or out of range.
static inline float nvn_up_sharpness(const char *e, int *bad) {
    *bad = 0;
    if (!e || !*e) return 0.25f;
    char *end = NULL;
    float v = strtof(e, &end);
    if (end == e || *end || !(v >= 0.0f && v <= 8.0f)) {
        *bad = 1;
        return 0.25f;
    }
    return v;
}
