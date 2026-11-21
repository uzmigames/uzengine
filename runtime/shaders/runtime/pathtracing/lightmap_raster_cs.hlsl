// UV1 chart rasterizer for the lightmap bake (phase2_baked-lightmap-gi Phase D).
//
// One thread per triangle of one lightmapped instance. The triangle's Phase A UV1 corners are
// mapped into the instance's atlas rect exactly as the UZ_LIGHTMAP GBuffer permutation maps a
// pixel (atlasUV = uv1 * scale + bias, mesh_vs.hlsl), so the texel the bake lights is the texel
// the deferred pass later samples. Every atlas texel whose centre the triangle covers receives
// the interpolated world position (w = 1, the coverage flag) and shading normal; mode 1 then
// claims still-empty texels within `expandTexels` of an edge with clamped barycentrics, so a
// bilinear tap at a chart border never averages in an unlit texel. Mode 2 clears both targets.
//
// Compute instead of a graphics pass: the bake is offline, the per-triangle bounding-box walk is
// exact at texel centres, and no render target / depth / PSO plumbing is needed.

struct LightmapRasterInstance {
    row_major float4x4 world;
    row_major float4x4 normalMatrix;
    uint vbSrv;
    uint ibSrv;
    uint uv1Srv;
    uint vertexStride;
    uint normalOffset;
    uint normalFormat;
    uint indexFormat;
    uint triangleCount;
    float4 scaleBias;
    float2 rectMin;
    float2 rectMax;
};

cbuffer LightmapRasterRoot : register(b0) {
    uint instanceSrv;
    uint instanceIndex;
    uint positionUav;
    uint normalUav;
    uint atlasWidth;
    uint atlasHeight;
    uint mode;           // 0 = texel centres inside; 1 = conservative border fill; 2 = clear
    float expandTexels;
};

uint LoadIndex(LightmapRasterInstance instance, uint index) {
    if (instance.ibSrv == 0xffffffffu) return index;
    ByteAddressBuffer indices = ResourceDescriptorHeap[NonUniformResourceIndex(instance.ibSrv)];
    uint address = index * instance.indexFormat;
    uint value = indices.Load(address & ~3u);
    if (instance.indexFormat == 2u) value = (value >> ((address & 2u) * 8u)) & 65535u;
    return value;
}

float3 LoadNormal(ByteAddressBuffer vertices, LightmapRasterInstance instance, uint vertex) {
    if (instance.normalFormat == 1u) {
        uint packed = vertices.Load(vertex + instance.normalOffset);
        return float3(asint(packed << 24u) >> 24, asint(packed << 16u) >> 24, asint(packed << 8u) >> 24) / 127.0;
    }
    return asfloat(vertices.Load3(vertex + instance.normalOffset));
}

// Signed distance (texels) from `p` to the edge a->b, positive on the side of `inside`.
float EdgeDistance(float2 a, float2 b, float2 p, float orientation) {
    float2 e = b - a;
    float len = max(length(e), 1e-6);
    return orientation * (e.x * (p.y - a.y) - e.y * (p.x - a.x)) / len;
}

[numthreads(64, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID, uint3 groupId : SV_GroupID) {
    RWTexture2D<float4> positions = ResourceDescriptorHeap[positionUav];
    RWTexture2D<float4> normals = ResourceDescriptorHeap[normalUav];
    if (mode == 2u) {
        // Dispatch((width + 63) / 64, height, 1): x = texel column, group y = row.
        uint2 texel = uint2(threadId.x, groupId.y);
        if (texel.x >= atlasWidth || texel.y >= atlasHeight) return;
        positions[texel] = float4(0.0, 0.0, 0.0, 0.0);
        normals[texel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    StructuredBuffer<LightmapRasterInstance> instances = ResourceDescriptorHeap[instanceSrv];
    LightmapRasterInstance instance = instances[instanceIndex];
    uint tri = threadId.x;
    if (tri >= instance.triangleCount) return;

    ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vbSrv)];
    StructuredBuffer<float2> lightmapUVs = ResourceDescriptorHeap[NonUniformResourceIndex(instance.uv1Srv)];
    float3 P[3];
    float3 N[3];
    float2 T[3];
    const float2 atlasSize = float2(atlasWidth, atlasHeight);
    [unroll]
    for (uint corner = 0u; corner < 3u; ++corner) {
        uint index = LoadIndex(instance, tri * 3u + corner);
        uint vertex = index * instance.vertexStride;
        float3 position = asfloat(vertices.Load3(vertex));
        P[corner] = mul(float4(position, 1.0), instance.world).xyz;
        N[corner] = normalize(mul(float4(LoadNormal(vertices, instance, vertex), 0.0), instance.normalMatrix).xyz);
        // Texel space: UV (0,0) is the atlas corner, texel centres sit at integer + 0.5.
        T[corner] = (lightmapUVs[index] * instance.scaleBias.xy + instance.scaleBias.zw) * atlasSize;
    }
    // Barycentric solve in texel space; a UV-degenerate triangle has no texels.
    float2 v0 = T[1] - T[0], v1 = T[2] - T[0];
    float signedArea = v0.x * v1.y - v0.y * v1.x;
    if (abs(signedArea) < 1e-8) return;
    float orientation = signedArea > 0.0 ? 1.0 : -1.0;
    float d00 = dot(v0, v0), d01 = dot(v0, v1), d11 = dot(v1, v1);
    float denominator = d00 * d11 - d01 * d01;

    float expand = mode == 1u ? max(expandTexels, 0.0) : 0.0;
    float2 lo = min(T[0], min(T[1], T[2])) - expand;
    float2 hi = max(T[0], max(T[1], T[2])) + expand;
    lo = max(lo, instance.rectMin);
    hi = min(hi, instance.rectMax);
    int2 first = int2(floor(lo));
    int2 last = int2(ceil(hi));
    first = max(first, int2(0, 0));
    last = min(last, int2(atlasWidth, atlasHeight) - 1);
    if (any(last < first)) return;
    // Centre-inclusive tolerance: a centre on a shared edge belongs to both triangles.
    const float epsilon = mode == 1u ? -expand : -1e-3;

    for (int y = first.y; y <= last.y; ++y) {
        for (int x = first.x; x <= last.x; ++x) {
            float2 c = float2(x, y) + 0.5;
            if (any(c < instance.rectMin) || any(c >= instance.rectMax)) continue;
            // Edge distances decide coverage (texel units); barycentrics interpolate.
            float e0 = EdgeDistance(T[0], T[1], c, orientation);
            float e1 = EdgeDistance(T[1], T[2], c, orientation);
            float e2 = EdgeDistance(T[2], T[0], c, orientation);
            if (e0 < epsilon || e1 < epsilon || e2 < epsilon) continue;
            uint2 texel = uint2(x, y);
            if (mode == 1u && positions[texel].w > 0.0) continue; // interior texels win
            float2 v2 = c - T[0];
            float d20 = dot(v2, v0), d21 = dot(v2, v1);
            float b1 = (d11 * d20 - d01 * d21) / denominator;
            float b2 = (d00 * d21 - d01 * d20) / denominator;
            float3 b = float3(1.0 - b1 - b2, b1, b2);
            // Border texels extrapolate outside the triangle: clamp onto it so the ray origin
            // stays on the surface.
            b = max(b, 0.0);
            b /= max(b.x + b.y + b.z, 1e-6);
            float3 position = P[0] * b.x + P[1] * b.y + P[2] * b.z;
            float3 normal = normalize(N[0] * b.x + N[1] * b.y + N[2] * b.z);
            positions[texel] = float4(position, 1.0);
            normals[texel] = float4(normal, 1.0);
        }
    }
}
