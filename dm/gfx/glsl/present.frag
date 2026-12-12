#version 450

layout(push_constant) uniform Present {
    vec4 source_rect;
    vec4 destination_rect;
    float exposure;
    float encode_srgb;
} present;
layout(binding = 0) uniform sampler2D source_image;
layout(location = 0) in vec2 position;
layout(location = 0) out vec4 color;

vec3 linear_to_srgb(vec3 rgb) {
    rgb = clamp(rgb, vec3(0.0), vec3(1.0));
    return mix(1.055 * pow(rgb, vec3(1.0 / 2.4)) - 0.055,
               12.92 * rgb, lessThanEqual(rgb, vec3(0.0031308)));
}

void main() {
    if (any(lessThan(position, present.destination_rect.xy)) ||
        any(greaterThanEqual(position, present.destination_rect.zw))) discard;
    vec2 uv = (position - present.destination_rect.xy) /
              (present.destination_rect.zw - present.destination_rect.xy);
    vec3 rgb = texture(source_image, mix(present.source_rect.xy, present.source_rect.zw, uv)).rgb * present.exposure;
    if (present.encode_srgb != 0.0) rgb = linear_to_srgb(rgb);
    color = vec4(rgb, 1.0);
}
