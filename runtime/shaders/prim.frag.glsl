#version 450

layout(set = 2, binding = 0) uniform usampler2D vram_raw;

layout(set = 3, binding = 0) uniform PrimUniforms {
    uint res_scale;
    uint filter_mode;
    uint dither_mode;
    uint pad;
} u;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_col;
layout(location = 2) in vec2 in_vram;
layout(location = 3) flat in uvec4 in_attr;

layout(location = 0) out vec4 out_color;

const int dither_table[16] = int[16](
    -4,  0, -3,  1,
     2, -2,  3, -1,
    -3,  1, -4,  0,
     3, -1,  2, -2
);

uint fetch_vram_hw(uint x, uint y) {
    return texelFetch(vram_raw, ivec2(int(x & 1023u), int(y & 511u)), 0).r;
}

uint fetch_psx_texel(int iu, int iv, uint tpage, uint clut, uint texwin) {
    uint mx = texwin & 31u;
    uint my = (texwin >> 5u) & 31u;
    uint ox = (texwin >> 10u) & 31u;
    uint oy = (texwin >> 15u) & 31u;
    uint uu = ((uint(iu) & 255u) & ~(mx * 8u)) | ((ox & mx) * 8u);
    uint vv = ((uint(iv) & 255u) & ~(my * 8u)) | ((oy & my) * 8u);
    uint base_x = (tpage & 15u) * 64u;
    uint base_y = ((tpage >> 4u) & 1u) * 256u + ((tpage >> 11u) & 1u) * 512u;
    uint depth = (tpage >> 7u) & 3u;
    if (depth >= 2u) {
        return fetch_vram_hw(base_x + uu, base_y + vv);
    } else if (depth == 1u) {
        uint hw = fetch_vram_hw(base_x + (uu >> 1u), base_y + vv);
        uint idx = (hw >> ((uu & 1u) * 8u)) & 255u;
        return fetch_vram_hw((clut & 63u) * 16u + idx, (clut >> 6u) & 511u);
    } else {
        uint hw = fetch_vram_hw(base_x + (uu >> 2u), base_y + vv);
        uint idx = (hw >> ((uu & 3u) * 4u)) & 15u;
        return fetch_vram_hw((clut & 63u) * 16u + idx, (clut >> 6u) & 511u);
    }
}

vec3 expand5_8(uint texel) {
    uint r = texel & 31u;
    uint g = (texel >> 5u) & 31u;
    uint b = (texel >> 10u) & 31u;
    return vec3(
        float((r << 3u) | (r >> 2u)),
        float((g << 3u) | (g >> 2u)),
        float((b << 3u) | (b >> 2u))
    );
}

void main() {
    uint tpage = in_attr.x;
    uint clut = in_attr.y;
    uint texwin = in_attr.z;
    uint flags = in_attr.w;

    /* Special mode: LoadImage RGB555 upload -> HD vram_color blit */
    if ((flags & 8u) != 0u) {
        uint hw = fetch_vram_hw(uint(int(floor(in_uv.x))), uint(int(floor(in_uv.y))));
        vec3 rgb = expand5_8(hw) / 255.0;
        out_color = vec4(rgb, ((hw >> 15u) != 0u) ? 1.0 : 0.0);
        return;
    }

    vec3 rgb8 = floor(in_col.rgb * 255.0 + 0.5);
    uint tex15 = 0u;

    if ((flags & 1u) != 0u) {
        int iu = int(floor(in_uv.x));
        int iv = int(floor(in_uv.y));
        uint center = fetch_psx_texel(iu, iv, tpage, clut, texwin);
        if (center == 0u) discard;
        tex15 = (center >> 15u) & 1u;
        uint pass_mode = (flags >> 8u) & 3u;
        if (pass_mode == 1u && tex15 != 0u) discard;
        if (pass_mode == 2u && tex15 == 0u) discard;

        vec3 tcol = expand5_8(center);
        if (u.filter_mode != 0u && (flags & 32u) == 0u) {
            vec2 p = in_uv - vec2(0.5);
            ivec2 base = ivec2(floor(p));
            vec2 f = fract(p);
            uint t00 = fetch_psx_texel(base.x,     base.y,     tpage, clut, texwin);
            uint t10 = fetch_psx_texel(base.x + 1, base.y,     tpage, clut, texwin);
            uint t01 = fetch_psx_texel(base.x,     base.y + 1, tpage, clut, texwin);
            uint t11 = fetch_psx_texel(base.x + 1, base.y + 1, tpage, clut, texwin);
            float w00 = (t00 != 0u) ? (1.0 - f.x) * (1.0 - f.y) : 0.0;
            float w10 = (t10 != 0u) ? f.x         * (1.0 - f.y) : 0.0;
            float w01 = (t01 != 0u) ? (1.0 - f.x) * f.y         : 0.0;
            float w11 = (t11 != 0u) ? f.x         * f.y         : 0.0;
            float wsum = w00 + w10 + w01 + w11;
            if (wsum > 0.0001) {
                tcol = (expand5_8(t00) * w00 + expand5_8(t10) * w10 +
                        expand5_8(t01) * w01 + expand5_8(t11) * w11) / wsum;
            }
        }

        if ((flags & 2u) != 0u) {
            rgb8 = tcol;
        } else {
            rgb8 = clamp(floor(tcol * rgb8 / 128.0), 0.0, 255.0);
        }
    }

    if (u.dither_mode != 0u) {
        if ((flags & 4u) != 0u) {
            int dx = int(floor(in_vram.x)) & 3;
            int dy = int(floor(in_vram.y)) & 3;
            rgb8 = clamp(rgb8 + float(dither_table[dy * 4 + dx]), 0.0, 255.0);
        }
        uvec3 q5 = uvec3(clamp(floor(rgb8 / 8.0), 0.0, 31.0));
        rgb8 = vec3((q5 << 3u) | (q5 >> 2u));
    }

    float mask_a = (((flags & 16u) != 0u) || (tex15 != 0u)) ? 1.0 : 0.0;
    out_color = vec4(rgb8 / 255.0, mask_a);
}
