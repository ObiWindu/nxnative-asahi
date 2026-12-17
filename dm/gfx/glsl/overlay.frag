#version 450
layout(push_constant) uniform Overlay {
    vec2 uv_scale;
    float srgb_target;
    float pad;
} pc;
layout(binding = 0) uniform sampler2D overlay_tex;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

vec3 srgb_to_linear(vec3 c) {
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), c));
}

void main() {
    vec4 c = texture(overlay_tex, uv);
    if (pc.srgb_target != 0.0) c.rgb = srgb_to_linear(c.rgb);
    color = c;
}
