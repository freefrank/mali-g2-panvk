struct Vertex {
    float4 position : SV_Position;
    nointerpolation uint layer : TEXCOORD0;
};

Vertex vs_main(uint id : SV_VertexID)
{
    Vertex v;
#ifdef BENCH_GRID
    uint cell = id / 6;
    uint n = id % 6;
    uint2 xy = uint2(cell % 64, (cell / 64) % 36);
    xy += uint2(n == 1 || n == 3 || n == 5, n == 2 || n == 4 || n == 5);
    v.position = float4(float2(xy) / float2(32, -18) + float2(-1, 1), 0.5, 1);
    v.layer = 1 + cell / (64 * 36);
#else
    uint i = id % 3;
    v.position = float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.5, 1);
    v.layer = 1 + id / 3;
#endif
    return v;
}

#ifdef BENCH_MRT
struct Colors {
    float4 c0 : SV_Target0;
    float4 c1 : SV_Target1;
    float4 c2 : SV_Target2;
    float4 c3 : SV_Target3;
    float4 c4 : SV_Target4;
    float4 c5 : SV_Target5;
};

float4 shade(Vertex v, uint target)
{
    uint2 xy = (uint2(v.position.xy) + uint2(17, 31) * target) & 255u;
    return float4(float3(xy, v.layer + 7 * target) / 255.0, 1.0);
}

Colors ps_main(Vertex v)
{
    Colors c;
    c.c0 = shade(v, 0);
    c.c1 = shade(v, 1);
    c.c2 = shade(v, 2);
    c.c3 = shade(v, 3);
    c.c4 = shade(v, 4);
    c.c5 = shade(v, 5);
    return c;
}
#else
float4 ps_main(Vertex v) : SV_Target
{
    uint2 xy = uint2(v.position.xy) & 255u;
    return float4(float3(xy, v.layer) / 255.0, 1.0);
}
#endif
