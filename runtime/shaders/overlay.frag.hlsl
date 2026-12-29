struct PSIn {
    float4 position : SV_Position;
    float4 col      : TEXCOORD0;
};

float4 main(PSIn inp) : SV_Target0 {
    return inp.col;
}
