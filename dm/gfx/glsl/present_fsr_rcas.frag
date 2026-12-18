#version 450

// AMD FidelityFX Super Resolution 1 RCAS pass: sharpens the EASU intermediate
// image into the destination rectangle of the swapchain. The drawing viewport
// is the destination rectangle, so gl_FragCoord minus its origin is the output
// pixel in the intermediate image.
precision highp float;
precision highp int;

layout(push_constant) uniform RcasPC {
    uvec4 con0;      // FsrRcasCon: word 0 is exp2(-sharpness_stops)
    vec4 dst_rect;   // destination rectangle in swapchain pixels (x, y, w, h)
    vec4 flags;      // x: encoded source output into an sRGB attachment (linearize now)
    vec4 pad;
} pc;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) {
    return texelFetch(tex, clamp(p, ASU2(0), textureSize(tex, 0) - 1), 0);
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "ffx_fsr1.h"

vec3 srgb_decode(vec3 c) {
    c = clamp(c, vec3(0.0), vec3(1.0));
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), c));
}

void main() {
    ivec2 q = ivec2(gl_FragCoord.xy - pc.dst_rect.xy);
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(q), pc.con0);
    vec3 rgb = vec3(c);
    if (pc.flags.x != 0.0) rgb = srgb_decode(rgb);
    color = vec4(rgb, 1.0);
}
