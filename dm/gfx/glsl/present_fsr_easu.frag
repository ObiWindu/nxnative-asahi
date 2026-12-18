#version 450

// AMD FidelityFX Super Resolution 1 EASU pass: the source crop scale-up to the
// destination-sized intermediate image. The drawing viewport is the whole
// intermediate image, so gl_FragCoord is the output pixel coordinate. AMD's
// constants (FsrEasuConOffset) are computed on the CPU in nx_vk.c.
precision highp float;
precision highp int;

layout(push_constant) uniform EasuPC {
    uvec4 con0;
    uvec4 con1;
    uvec4 con2;
    uvec4 con3;
    vec4 crop;       // source crop in texels (x, y, w, h), top-left storage rows
} pc;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"

// EASU's callbacks in ffx_fsr1.h call textureGather; do the same 2x2 gather
// with texelFetch clamped to the source crop so a picture cropped inside a
// larger window texture does not pull in texels outside the picture.
// Gather order for sampler2D (v down): x=(i0,j1), y=(i1,j1), z=(i1,j0), w=(i0,j0).
AF4 FsrEasuGatherF(AF2 p, int comp) {
    vec2 size = vec2(textureSize(tex, 0));
    vec2 q = p * size - 0.5;
    ivec2 i0 = ivec2(floor(q));
    ivec2 i1 = i0 + ivec2(1);
    ivec2 lo = ivec2(pc.crop.xy);
    ivec2 hi = lo + ivec2(pc.crop.zw) - 1;
    vec4 t0 = texelFetch(tex, clamp(ivec2(i0.x, i1.y), lo, hi), 0);
    vec4 t1 = texelFetch(tex, clamp(ivec2(i1.x, i1.y), lo, hi), 0);
    vec4 t2 = texelFetch(tex, clamp(ivec2(i1.x, i0.y), lo, hi), 0);
    vec4 t3 = texelFetch(tex, clamp(ivec2(i0.x, i0.y), lo, hi), 0);
    if (comp == 0) return AF4(t0.r, t1.r, t2.r, t3.r);
    if (comp == 1) return AF4(t0.g, t1.g, t2.g, t3.g);
    return AF4(t0.b, t1.b, t2.b, t3.b);
}

#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return FsrEasuGatherF(p, 0); }
AF4 FsrEasuGF(AF2 p) { return FsrEasuGatherF(p, 1); }
AF4 FsrEasuBF(AF2 p) { return FsrEasuGatherF(p, 2); }
#include "ffx_fsr1.h"

void main() {
    AF3 c;
    FsrEasuF(c, AU2(gl_FragCoord.xy), pc.con0, pc.con1, pc.con2, pc.con3);
    color = vec4(c, 1.0);
}
