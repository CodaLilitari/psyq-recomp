struct VSIn {
    float2 pos  : TEXCOORD0;
    float2 uv   : TEXCOORD1;
    float4 col  : TEXCOORD2;
    uint4  attr : TEXCOORD3;
};

struct VSOut {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
    float4 col      : TEXCOORD1;
    float2 vram     : TEXCOORD2;
    nointerpolation uint4 attr : TEXCOORD3;
};

VSOut main(VSIn inp) {
    VSOut o;
    float half_h = ((inp.attr.w & 64u) != 0u) ? 512.0 : 256.0;
    o.position = float4(inp.pos.x / 512.0 - 1.0, 1.0 - inp.pos.y / half_h, 0.0, 1.0);
    o.uv = inp.uv;
    o.col = inp.col;
    o.vram = inp.pos;
    o.attr = inp.attr;
    return o;
}
