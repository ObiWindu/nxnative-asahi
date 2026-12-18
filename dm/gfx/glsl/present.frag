#version 450

layout(push_constant) uniform Present {
    vec4 source_rect;
    vec4 destination_rect;
    float exposure;
    float encode_srgb;
    float nearest;
    float pad;
} present;
layout(binding = 0) uniform sampler2D source_image;
layout(location = 0) in vec2 position;
layout(location = 0) out vec4 color;

vec3 linear_to_srgb(vec3 rgb) {
    rgb = clamp(rgb, vec3(0.0), vec3(1.0));
    return mix(1.055 * pow(rgb, vec3(1.0 / 2.4)) - 0.055,
               12.92 * rgb, lessThanEqual(rgb, vec3(0.0031308)));
}

vec3 source_sample(vec2 uv) {
    vec2 coord = mix(present.source_rect.xy, present.source_rect.zw, uv);
    if (present.nearest != 0.0) {
        vec2 size = vec2(textureSize(source_image, 0));
        vec2 texel = clamp(floor(coord * size), vec2(0.0), size - 1.0);
        coord = (texel + 0.5) / size;
    }
    return texture(source_image, coord).rgb;
}

void main() {
    if (any(lessThan(position, present.destination_rect.xy)) ||
        any(greaterThanEqual(position, present.destination_rect.zw))) discard;
    vec2 uv = (position - present.destination_rect.xy) /
              (present.destination_rect.zw - present.destination_rect.xy);
    vec3 rgb = source_sample(uv) * present.exposure;
    if (present.encode_srgb != 0.0) rgb = linear_to_srgb(rgb);
    color = vec4(rgb, 1.0);
}
