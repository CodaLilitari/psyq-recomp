struct VSIn {
    float2 pos : TEXCOORD0;
    float4 col : TEXCOORD1;
};

struct VSOut {
    float4 position : SV_Position;
    float4 col      : TEXCOORD0;
};

VSOut main(VSIn inp) {
    VSOut o;
    o.position = float4(inp.pos, 0.0, 1.0);
    o.col = inp.col;
    return o;
}
