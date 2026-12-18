#version 450

// Catmull-Rom bicubic present scaling (B = 0, C = 0.5) in nine bilinear reads
// (Sigg & Hadwiger, GPU Gems 2 ch. 20). Every read stays inside the source crop
// and the result is clamped to the 2x2 texels around the sample, so hard edges
// stay steep without a halo. The swapchain draw is a full-screen triangle with
// the viewport set to the destination rectangle; the render pass clears the
// letterbox bars black.
layout(push_constant) uniform UpscalePC {
    vec4 src_rect;   // normalized source crop, already Y-flipped for a lower-left window texture
    vec4 dst_rect;   // destination rectangle in swapchain pixels (x, y, w, h)
    vec4 crop;       // source crop in texels (x, y, w, h), top-left storage rows
    vec4 flags;      // x: encoded source output into an sRGB attachment (linearize now)
} pc;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;

vec3 srgb_decode(vec3 c) {
    c = clamp(c, vec3(0.0), vec3(1.0));
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), c));
}

vec3 rd(vec2 p) {
    return textureLod(tex, p, 0.0).rgb;
}

void main() {
    vec2 t = (gl_FragCoord.xy - pc.dst_rect.xy) / pc.dst_rect.zw;
    vec2 uv = mix(pc.src_rect.xy, pc.src_rect.zw, t);
    vec2 size = vec2(textureSize(tex, 0));
    vec2 p = uv * size - 0.5;
    vec2 c = floor(p);
    vec2 f = p - c;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 lo = pc.crop.xy + 0.5;
    vec2 hi = pc.crop.xy + pc.crop.zw - 0.5;
    vec2 a = clamp(c - 0.5, lo, hi);
    vec2 m = clamp(c + 0.5 + w2 / w12, lo, hi);
    vec2 b = clamp(c + 2.5, lo, hi);
    a /= size;
    m /= size;
    b /= size;
    vec3 r = (rd(vec2(a.x, a.y)) * w0.x + rd(vec2(m.x, a.y)) * w12.x + rd(vec2(b.x, a.y)) * w3.x) * w0.y
           + (rd(vec2(a.x, m.y)) * w0.x + rd(vec2(m.x, m.y)) * w12.x + rd(vec2(b.x, m.y)) * w3.x) * w12.y
           + (rd(vec2(a.x, b.y)) * w0.x + rd(vec2(m.x, b.y)) * w12.x + rd(vec2(b.x, b.y)) * w3.x) * w3.y;
    ivec2 i = ivec2(c);
    ivec2 il = ivec2(pc.crop.xy);
    ivec2 ih = il + ivec2(pc.crop.zw) - 1;
    vec3 t00 = texelFetch(tex, clamp(i, il, ih), 0).rgb;
    vec3 t10 = texelFetch(tex, clamp(i + ivec2(1, 0), il, ih), 0).rgb;
    vec3 t01 = texelFetch(tex, clamp(i + ivec2(0, 1), il, ih), 0).rgb;
    vec3 t11 = texelFetch(tex, clamp(i + ivec2(1, 1), il, ih), 0).rgb;
    r = clamp(r, min(min(t00, t10), min(t01, t11)), max(max(t00, t10), max(t01, t11)));
    if (pc.flags.x != 0.0) r = srgb_decode(r);
    color = vec4(r, 1.0);
}
