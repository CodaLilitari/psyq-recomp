#version 450

layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_col;
layout(location = 3) in uvec4 in_attr;
layout(location = 4) in float in_w;

layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_col;
layout(location = 2) noperspective out vec2 out_vram;
layout(location = 3) flat out uvec4 out_attr;

void main() {
    float half_h = ((in_attr.w & 64u) != 0u) ? 512.0 : 256.0;
    /* w is 1 unless a port gave the corner a depth. The position stays; texture and colour follow the depth. */
    gl_Position = vec4((in_pos.x / 512.0 - 1.0) * in_w, (1.0 - in_pos.y / half_h) * in_w, 0.0, in_w);
    out_uv = in_uv;
    out_col = in_col;
    out_vram = in_pos;
    out_attr = in_attr;
}
