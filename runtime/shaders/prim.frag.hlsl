Texture2D<uint> vram_raw : register(t0, space2);
SamplerState vram_raw_samp : register(s0, space2);
Texture2D<float4> hd_tex : register(t1, space2);
SamplerState hd_tex_samp : register(s1, space2);

cbuffer PrimUniforms : register(b0, space3) {
    uint res_scale;
    uint filter_mode;
    uint dither_mode;
    uint hd_enabled;
    float4 hd_rect;   /* x0, y0, inv_w, inv_h in page-local [0..256] texel units */
};

struct PSIn {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
    float4 col      : TEXCOORD1;
    noperspective float2 vram : TEXCOORD2;
    nointerpolation uint4 attr : TEXCOORD3;
};

static const int dither_table[16] = {
    -4,  0, -3,  1,
     2, -2,  3, -1,
    -3,  1, -4,  0,
     3, -1,  2, -2
};

uint fetch_vram_hw(uint x, uint y, uint ymask) {
    return vram_raw.Load(int3(int(x & 1023u), int(y & ymask), 0));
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

float3 expand5_8(uint texel) {
    uint r = texel & 31u;
    uint g = (texel >> 5u) & 31u;
    uint b = (texel >> 10u) & 31u;
    return float3(
        float((r << 3u) | (r >> 2u)),
        float((g << 3u) | (g >> 2u)),
        float((b << 3u) | (b >> 2u))
    );
}

/* A texel before it is multiplied with the colour. With the console's colours it has only its five bits, as there. */
float3 texel_rgb(uint texel) {
    if (dither_mode == 0u) return expand5_8(texel);
    return float3(float((texel & 31u) << 3u), float((texel >> 2u) & 248u), float((texel >> 7u) & 248u));
}

float4 main(PSIn inp) : SV_Target0 {
    uint tpage = inp.attr.x;
    uint clut = inp.attr.y;
    uint texwin = inp.attr.z;
    uint flags = inp.attr.w;
    uint ymask = ((flags & 64u) != 0u) ? 1023u : 511u;

    /* Special mode: LoadImage RGB555 upload -> HD vram_color blit */
    if ((flags & 8u) != 0u) {
        uint hw = fetch_vram_hw(uint(int(floor(inp.uv.x))), uint(int(floor(inp.uv.y))), ymask);
        float3 rgb = expand5_8(hw) / 255.0;
        return float4(rgb, ((hw >> 15u) != 0u) ? 1.0 : 0.0);
    }

    float3 rgb8 = floor(inp.col.rgb * 255.0 + 0.5);
    uint tex15 = 0u;

    if ((flags & 1u) != 0u) {
        float3 tcol;
        uint pass_mode = (flags >> 8u) & 3u;
        if (hd_enabled != 0u) {
            float2 fuv = inp.uv;
            if (texwin != 0u) {
                uint mx = texwin & 31u;
                uint my = (texwin >> 5u) & 31u;
                uint ox = (texwin >> 10u) & 31u;
                uint oy = (texwin >> 15u) & 31u;
                float2 fl = floor(inp.uv);
                float2 fr = inp.uv - fl;
                uint uu = ((uint(int(fl.x)) & 255u) & ~(mx * 8u)) | ((ox & mx) * 8u);
                uint vv = ((uint(int(fl.y)) & 255u) & ~(my * 8u)) | ((oy & my) * 8u);
                fuv = float2(float(uu), float(vv)) + fr;
            }
            float2 hd_uv = saturate((fuv - hd_rect.xy) * hd_rect.zw);
            float4 hd = hd_tex.Sample(hd_tex_samp, hd_uv);
            if (hd.a < 0.5) discard;
            int iu = int(floor(inp.uv.x));
            int iv = int(floor(inp.uv.y));
            uint center = fetch_psx_texel(iu, iv, tpage, clut, texwin, ymask);
            if (center == 0u && pass_mode != 0u) {
                uint n0 = fetch_psx_texel(iu - 1, iv, tpage, clut, texwin, ymask);
                uint n1 = fetch_psx_texel(iu + 1, iv, tpage, clut, texwin, ymask);
                uint n2 = fetch_psx_texel(iu, iv - 1, tpage, clut, texwin, ymask);
                uint n3 = fetch_psx_texel(iu, iv + 1, tpage, clut, texwin, ymask);
                center = n0 | n1 | n2 | n3;
            }
            tex15 = (center >> 15u) & 1u;
            if (pass_mode == 1u && tex15 != 0u) discard;
            if (pass_mode == 2u && tex15 == 0u) discard;
            tcol = hd.rgb * (dither_mode == 0u ? 255.0 : 248.0);
        } else {
            int iu = int(floor(inp.uv.x));
            int iv = int(floor(inp.uv.y));
            uint center = fetch_psx_texel(iu, iv, tpage, clut, texwin, ymask);
            if (center == 0u) discard;
            tex15 = (center >> 15u) & 1u;
            if (pass_mode == 1u && tex15 != 0u) discard;
            if (pass_mode == 2u && tex15 == 0u) discard;

            tcol = texel_rgb(center);
            if (filter_mode != 0u && (flags & 32u) == 0u) {
                float2 p = inp.uv - float2(0.5, 0.5);
                int2 base = int2(floor(p));
                float2 f = frac(p);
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

    if (dither_mode != 0u) {
        if ((flags & 4u) != 0u) {
            int dx = int(floor(inp.vram.x)) & 3;
            int dy = int(floor(inp.vram.y)) & 3;
            rgb8 = clamp(rgb8 + float(dither_table[dy * 4 + dx]), 0.0, 255.0);
        }
        uint3 q5 = uint3(clamp(floor(rgb8 / 8.0), 0.0, 31.0));
        rgb8 = float3((q5 << 3u) | (q5 >> 2u));
    }

    float mask_a = (((flags & 16u) != 0u) || (tex15 != 0u)) ? 1.0 : 0.0;
    return float4(rgb8 / 255.0, mask_a);
}
