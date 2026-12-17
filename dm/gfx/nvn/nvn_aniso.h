// Surface-sampler filtering floors for the Vulkan host (and the DM_NVN_ANISO choice): a game's sampler state is a
// console choice, and these adjustments are desktop quality improvements over the console picture, off unless the
// profile asks for them.
#pragma once
#include <stdlib.h>

// A sampler that filters linear surface textures across mips: linear magnification (not a nearest lookup), linear
// minification with mips (LINEAR_MIPMAP_NEAREST / LINEAR_MIPMAP_LINEAR), no depth comparison, no min/max reduction,
// and more than one LOD available (not clamped to a single level, the screen-space reads that need no help).
static inline int nvn_surface_sampler(int minf, int magf, int cmp_mode, int reduction, float lod_min, float lod_max) {
    float lo = lod_min < 0.0f ? 0.0f : lod_min;
    return magf == 1 && (minf == 3 || minf == 5) && !cmp_mode && !reduction && lod_max > lo;
}

// minf: NVN minification filter (0 nearest, 1 linear, 2 / 3 nearest / linear with nearest mip, 4 / 5 with linear mips); magf: 0 nearest, 1 linear
static inline float nvn_aniso_floor(int minf, int magf, int cmp_mode, int reduction, float lod_min, float lod_max, float aniso, float floor_) {
    if (floor_ <= 1.0f || !nvn_surface_sampler(minf, magf, cmp_mode, reduction, lod_min, lod_max)) return aniso;
    return aniso > floor_ ? aniso : floor_;
}

// Whether a raised sampler keeps its floor for the texture view it reads: only with more than one mip level. levels 0 = unknown (no texture), the floor stays
static inline int nvn_aniso_tex(unsigned levels) { return levels != 1; }

// A mipmap LOD bias offset on surface samplers: negative samples lower (sharper) mips, positive blurs. It is
// added to the guest sampler's own bias; a sampler that does not take it keeps the guest's value.
static inline float nvn_lod_bias_add(float guest_bias, float offset, int minf, int magf, int cmp_mode, int reduction, float lod_min, float lod_max) {
    if (offset == 0.0f || !nvn_surface_sampler(minf, magf, cmp_mode, reduction, lod_min, lod_max)) return guest_bias;
    return guest_bias + offset;
}

// The switch's value: 0 (off) unless it is an exact integer in 2..16; read once
static inline int nvn_aniso_env(const char *e) {
    if (!e || !*e) return 0;
    char *end = NULL;
    long v = strtol(e, &end, 10);
    if (!end || *end != '\0' || v < 2 || v > 16) return 0;
    return (int)v;
}
