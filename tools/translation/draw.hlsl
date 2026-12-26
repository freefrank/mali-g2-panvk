struct Vertex {
    float4 position : SV_Position;
    nointerpolation uint layer : TEXCOORD0;
};

Vertex vs_main(uint id : SV_VertexID)
{
    Vertex v;
    uint i = id % 3;
    v.position = float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.5, 1);
    v.layer = 1 + id / 3;
    return v;
}

float4 ps_main(Vertex v) : SV_Target
{
    uint2 xy = uint2(v.position.xy) & 255u;
    return float4(float3(xy, v.layer) / 255.0, 1.0);
}
