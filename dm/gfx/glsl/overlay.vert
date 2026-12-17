#version 450
layout(push_constant) uniform Overlay {
    vec2 uv_scale;
    float srgb_target;
    float pad;
} pc;
layout(location = 0) out vec2 uv;

void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    uv = p * pc.uv_scale;
}
