// The planes' shaders, as planes.rs has them (SOURCE), byte for byte.
R"hlsl(
Texture2D<float4> plane : register(t0);
SamplerState stretch : register(s0);
cbuffer Params : register(b0) {
    float exposure_mul;
    float paper_white_nits;
    uint flags;
};
struct Corner {
    float4 at : SV_Position;
    float2 uv : TEXCOORD0;
};
Corner corner(uint i : SV_VertexID) {
    Corner c;
    c.uv = float2(float(i & 1), float(i >> 1)) * 2.0;
    c.at = float4(c.uv.x * 2.0 - 1.0, 1.0 - c.uv.y * 2.0, 0.0, 1.0);
    return c;
}
float3 pq_to_linear(float3 pq) {
    float3 p = pow(max(pq, 0.0), 1.0 / 78.84375);
    float3 num = max(p - 0.8359375, 0.0);
    float3 den = max(18.8515625 - 18.6875 * p, 1e-6);
    return pow(num / den, 1.0 / 0.1593017578125) * 10000.0;
}
float3 linear_to_pq(float3 nits) {
    float3 y = saturate(nits / 10000.0);
    float3 p = pow(y, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
}
float4 texel(Corner c) : SV_Target {
    float4 col = plane.Sample(stretch, c.uv);
    // flags & 2: premultiplied SDR UI plane over HDR10 PQ back buffer
    if ((flags & 2u) != 0u) {
        float a = saturate(col.a);
        float max_rgb = max(col.r, max(col.g, col.b));
        if (a <= 1e-4 && max_rgb <= 1e-4) {
            return float4(0.0, 0.0, 0.0, 0.0);
        }
        float3 straight = (a > 1e-4) ? saturate(col.rgb / a) : saturate(col.rgb);
        float3 lin709 = pow(straight, 2.2);
        float3 lin2020 = float3(
            0.6274039 * lin709.r + 0.3292830 * lin709.g + 0.0433131 * lin709.b,
            0.0690973 * lin709.r + 0.9195404 * lin709.g + 0.0113623 * lin709.b,
            0.0163914 * lin709.r + 0.0880133 * lin709.g + 0.8955953 * lin709.b
        );
        float3 pq = linear_to_pq(lin2020 * paper_white_nits);
        col.rgb = (a > 1e-4) ? (pq * a) : pq;
        col.a = ((flags & 4u) != 0u) ? ((a > 1e-4) ? a : saturate(max_rgb)) : a;
        return col;
    }
    // flags & 4: Streamline kBufferUiColorAndAlpha capture on SDR targets; keep coverage alpha for additive strokes.
    if ((flags & 4u) != 0u) {
        float a = saturate(col.a);
        float max_rgb = max(col.r, max(col.g, col.b));
        col.a = (a > 1e-4) ? a : saturate(max_rgb);
    }
    if (exposure_mul != 1.0) {
        if ((flags & 1u) != 0u) {
            col.rgb = linear_to_pq(pq_to_linear(col.rgb) * exposure_mul);
        } else {
            float3 lin = pow(max(col.rgb, 0.0), 2.2) * exposure_mul;
            col.rgb = pow(saturate(lin), 1.0 / 2.2);
        }
    }
    return col;
}
)hlsl"
