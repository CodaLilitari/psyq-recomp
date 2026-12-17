#version 450

layout(set = 2, binding = 0) uniform usampler2D vram_raw;
layout(set = 2, binding = 1) uniform sampler2D vram_color;

layout(set = 3, binding = 0) uniform PresentUniforms {
    uint disp_x;
    uint disp_y;
    uint disp_w;
    uint disp_h;
    uint res_scale;
    uint rgb24;
    uint disabled;
    uint pad;
} u;

layout(location = 0) in vec2 in_uv;
layout(location = 0) out vec4 out_color;

uint fetch_vram_byte(uint byte_idx) {
    uint wrapped = byte_idx & 1048575u; /* 1024 * 512 * 2 - 1 */
    uint hw_idx = wrapped >> 1u;
    uint hw = texelFetch(vram_raw, ivec2(int(hw_idx & 1023u), int((hw_idx >> 10u) & 511u)), 0).r;
    return (hw >> ((wrapped & 1u) * 8u)) & 255u;
}

void main() {
    if (u.disabled != 0u || u.disp_w == 0u || u.disp_h == 0u) {
        out_color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    if (u.rgb24 != 0u) {
        uint px = min(uint(floor(in_uv.x * float(u.disp_w))), u.disp_w - 1u);
        uint py = min(uint(floor(in_uv.y * float(u.disp_h))), u.disp_h - 1u);
        uint base = (((u.disp_y + py) & 511u) * 1024u + u.disp_x) * 2u + px * 3u;
        float r = float(fetch_vram_byte(base)) / 255.0;
        float g = float(fetch_vram_byte(base + 1u)) / 255.0;
        float b = float(fetch_vram_byte(base + 2u)) / 255.0;
        out_color = vec4(r, g, b, 1.0);
        return;
    }
    vec2 vram_uv = (vec2(float(u.disp_x), float(u.disp_y)) +
                    in_uv * vec2(float(u.disp_w), float(u.disp_h))) / vec2(1024.0, 512.0);
    vec3 rgb = texture(vram_color, vram_uv).rgb;
    out_color = vec4(rgb, 1.0);
}
