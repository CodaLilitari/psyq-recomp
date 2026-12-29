#version 450

layout(set = 2, binding = 0) uniform usampler2D vram_raw;
layout(set = 2, binding = 1) uniform sampler2D hd_tex;

layout(set = 3, binding = 0) uniform PrimUniforms {
    uint res_scale;
    uint filter_mode;
    uint dither_mode;
    uint hd_enabled;
    vec4 hd_rect;   /* x0, y0, inv_w, inv_h in page-local [0..256] texel units */
} u;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_col;
layout(location = 2) noperspective in vec2 in_vram;
layout(location = 3) flat in uvec4 in_attr;

layout(location = 0) out vec4 out_color;

const int dither_table[16] = int[16](
    -4,  0, -3,  1,
     2, -2,  3, -1,
    -3,  1, -4,  0,
     3, -1,  2, -2
);

uint fetch_vram_hw(uint x, uint y, uint ymask) {
    return texelFetch(vram_raw, ivec2(int(x & 1023u), int(y & ymask)), 0).r;
}

uint fetch_psx_texel(int iu, int iv, uint tpage, uint clut, uint texwin, uint ymask) {
    uint mx = texwin & 31u;
    uint my = (texwin >> 5u) & 31u;
    uint ox = (texwin >> 10u) & 31u;
    uint oy = (texwin >> 15u) & 31u;
    uint uu = ((uint(iu) & 255u) & ~(mx * 8u)) | ((ox & mx) * 8u);
    uint vv = ((uint(iv) & 255u) & ~(my * 8u)) | ((oy & my) * 8u);
    uint base_x = (tpage & 15u) * 64u;
    uint base_y = ((tpage >> 4u) & 1u) * 256u + ((ymask > 511u) ? (((tpage >> 11u) & 1u) * 512u) : 0u);
    uint depth = (tpage >> 7u) & 3u;
    if (depth >= 2u) {
        return fetch_vram_hw(base_x + uu, base_y + vv, ymask);
    } else if (depth == 1u) {
        uint hw = fetch_vram_hw(base_x + (uu >> 1u), base_y + vv, ymask);
        uint idx = (hw >> ((uu & 1u) * 8u)) & 255u;
        return fetch_vram_hw((clut & 63u) * 16u + idx, (clut >> 6u) & ymask, ymask);
    } else {
        uint hw = fetch_vram_hw(base_x + (uu >> 2u), base_y + vv, ymask);
        uint idx = (hw >> ((uu & 3u) * 4u)) & 15u;
        return fetch_vram_hw((clut & 63u) * 16u + idx, (clut >> 6u) & ymask, ymask);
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

/* A texel before it is multiplied with the colour. With the console's colours it has only its five bits, as there. */
vec3 texel_rgb(uint texel) {
    if (u.dither_mode == 0u) return expand5_8(texel);
    return vec3(float((texel & 31u) << 3u), float((texel >> 2u) & 248u), float((texel >> 7u) & 248u));
}

void main() {
    uint tpage = in_attr.x;
    uint clut = in_attr.y;
    uint texwin = in_attr.z;
    uint flags = in_attr.w;
    uint ymask = ((flags & 64u) != 0u) ? 1023u : 511u;

    /* Special mode: LoadImage RGB555 upload -> HD vram_color blit */
    if ((flags & 8u) != 0u) {
        uint hw = fetch_vram_hw(uint(int(floor(in_uv.x))), uint(int(floor(in_uv.y))), ymask);
        vec3 rgb = expand5_8(hw) / 255.0;
        out_color = vec4(rgb, ((hw >> 15u) != 0u) ? 1.0 : 0.0);
        return;
    }

    vec3 rgb8 = floor(in_col.rgb * 255.0 + 0.5);
    uint tex15 = 0u;

    if ((flags & 1u) != 0u) {
        vec3 tcol;
        uint pass_mode = (flags >> 8u) & 3u;
        if (u.hd_enabled != 0u) {
            vec2 fuv = in_uv;
            if (texwin != 0u) {
                uint mx = texwin & 31u;
                uint my = (texwin >> 5u) & 31u;
                uint ox = (texwin >> 10u) & 31u;
                uint oy = (texwin >> 15u) & 31u;
                vec2 fl = floor(in_uv);
                vec2 fr = in_uv - fl;
                uint uu = ((uint(int(fl.x)) & 255u) & ~(mx * 8u)) | ((ox & mx) * 8u);
                uint vv = ((uint(int(fl.y)) & 255u) & ~(my * 8u)) | ((oy & my) * 8u);
                fuv = vec2(float(uu), float(vv)) + fr;
            }
            vec2 hd_uv = clamp((fuv - u.hd_rect.xy) * u.hd_rect.zw, 0.0, 1.0);
            vec4 hd = texture(hd_tex, hd_uv);
            if (hd.a < 0.5) discard;
            int iu = int(floor(in_uv.x));
            int iv = int(floor(in_uv.y));
            uint center = fetch_psx_texel(iu, iv, tpage, clut, texwin, ymask);
            if (center == 0u && pass_mode != 0u) {
                /* Edge pixel inside crisp HD cutout: inherit STP bit from nearest non-zero PS1 texel. */
                uint n0 = fetch_psx_texel(iu - 1, iv, tpage, clut, texwin, ymask);
                uint n1 = fetch_psx_texel(iu + 1, iv, tpage, clut, texwin, ymask);
                uint n2 = fetch_psx_texel(iu, iv - 1, tpage, clut, texwin, ymask);
                uint n3 = fetch_psx_texel(iu, iv + 1, tpage, clut, texwin, ymask);
                center = n0 | n1 | n2 | n3;
            }
            tex15 = (center >> 15u) & 1u;
            if (pass_mode == 1u && tex15 != 0u) discard;
            if (pass_mode == 2u && tex15 == 0u) discard;
            tcol = hd.rgb * (u.dither_mode == 0u ? 255.0 : 248.0);
        } else {
            int iu = int(floor(in_uv.x));
            int iv = int(floor(in_uv.y));
            uint center = fetch_psx_texel(iu, iv, tpage, clut, texwin, ymask);
            if (center == 0u) discard;
            tex15 = (center >> 15u) & 1u;
            if (pass_mode == 1u && tex15 != 0u) discard;
            if (pass_mode == 2u && tex15 == 0u) discard;

            tcol = texel_rgb(center);
            if (u.filter_mode != 0u && (flags & 32u) == 0u) {
                vec2 p = in_uv - vec2(0.5);
                ivec2 base = ivec2(floor(p));
                vec2 f = fract(p);
                uint t00 = fetch_psx_texel(base.x,     base.y,     tpage, clut, texwin, ymask);
                uint t10 = fetch_psx_texel(base.x + 1, base.y,     tpage, clut, texwin, ymask);
                uint t01 = fetch_psx_texel(base.x,     base.y + 1, tpage, clut, texwin, ymask);
                uint t11 = fetch_psx_texel(base.x + 1, base.y + 1, tpage, clut, texwin, ymask);
                float w00 = (t00 != 0u) ? (1.0 - f.x) * (1.0 - f.y) : 0.0;
                float w10 = (t10 != 0u) ? f.x         * (1.0 - f.y) : 0.0;
                float w01 = (t01 != 0u) ? (1.0 - f.x) * f.y         : 0.0;
                float w11 = (t11 != 0u) ? f.x         * f.y         : 0.0;
                float wsum = w00 + w10 + w01 + w11;
                if (wsum > 0.0001) {
                    tcol = (texel_rgb(t00) * w00 + texel_rgb(t10) * w10 +
                            texel_rgb(t01) * w01 + texel_rgb(t11) * w11) / wsum;
                }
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
