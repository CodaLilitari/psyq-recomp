Texture2D<uint> vram_raw : register(t0, space2);
SamplerState vram_raw_samp : register(s0, space2);
Texture2D<float4> vram_color : register(t1, space2);
SamplerState vram_color_samp : register(s1, space2);

cbuffer PresentUniforms : register(b0, space3) {
    uint disp_x;
    uint disp_y;
    uint disp_w;
    uint disp_h;
    uint res_scale;
    uint rgb24;
    uint disabled;
    uint pad;
};

struct PSIn {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

uint fetch_vram_byte(uint byte_idx) {
    uint wrapped = byte_idx & 1048575u;
    uint hw_idx = wrapped >> 1u;
    uint hw = vram_raw.Load(int3(int(hw_idx & 1023u), int((hw_idx >> 10u) & 511u), 0));
    return (hw >> ((wrapped & 1u) * 8u)) & 255u;
}

float4 main(PSIn inp) : SV_Target0 {
    if (disabled != 0u || disp_w == 0u || disp_h == 0u) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    if (rgb24 != 0u) {
        uint px = min(uint(floor(inp.uv.x * float(disp_w))), disp_w - 1u);
        uint py = min(uint(floor(inp.uv.y * float(disp_h))), disp_h - 1u);
        uint base = (((disp_y + py) & 511u) * 1024u + disp_x) * 2u + px * 3u;
        float r = float(fetch_vram_byte(base)) / 255.0;
        float g = float(fetch_vram_byte(base + 1u)) / 255.0;
        float b = float(fetch_vram_byte(base + 2u)) / 255.0;
        return float4(r, g, b, 1.0);
    }
    float2 vram_uv = (float2(float(disp_x), float(disp_y)) +
                      inp.uv * float2(float(disp_w), float(disp_h))) / float2(1024.0, 512.0);
    float3 rgb = vram_color.Sample(vram_color_samp, vram_uv).rgb;
    return float4(rgb, 1.0);
}
