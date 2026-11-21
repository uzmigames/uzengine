// Texture-space edge-aware a-trous for the baked lightmap (phase2_baked-lightmap-gi Phase D).
//
// Runs in atlas space on the accumulated E/pi, one iteration per dispatch with the tap spacing
// doubling (1, 2, 4 ...). Edge-stopping weights come from the chart G-buffer the bake traced
// from - shading normal and world position - and from the signal's relative luminance, so a
// tap on another chart (a different surface packed next to this one in the atlas), across a
// crease, or across a hard shadow/colour edge gets no weight. Only covered texels (position.w
// > 0) read or write; empty atlas texels stay empty for the dilation pass.
//
// @ref Dammertz et al. 2010 "Edge-Avoiding A-Trous Wavelet Transform for fast Global
// Illumination Filtering" - the 5x5 B3-spline kernel and the per-iteration step.
// NRD (screen-space, motion-reprojected) does not apply to a static atlas.

cbuffer LightmapDenoiseRoot : register(b0) {
    uint inputSrv;
    uint positionSrv;
    uint normalSrv;
    uint outputUav;
    uint atlasWidth;
    uint atlasHeight;
    uint stepWidth;
    uint denoisePadding0;
    float sigmaLuminance;   // relative luminance tolerance (fraction of the centre luminance)
    float normalPower;      // exponent of saturate(dot(Nc, Nq))
    float sigmaPosition;    // position tolerance in local texel footprints (per step)
    float denoisePadding1;
};

static const float kKernel[3] = {3.0 / 8.0, 1.0 / 4.0, 1.0 / 16.0};
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

[numthreads(8, 8, 1)]
void main(uint3 threadId : SV_DispatchThreadID) {
    if (threadId.x >= atlasWidth || threadId.y >= atlasHeight) return;
    Texture2D<float4> input = ResourceDescriptorHeap[inputSrv];
    Texture2D<float4> positions = ResourceDescriptorHeap[positionSrv];
    Texture2D<float4> normals = ResourceDescriptorHeap[normalSrv];
    RWTexture2D<float4> output = ResourceDescriptorHeap[outputUav];
    int2 c = int2(threadId.xy);
    float4 Pc = positions.Load(int3(c, 0));
    if (Pc.w <= 0.0) {
        output[threadId.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    float3 Nc = normalize(normals.Load(int3(c, 0)).xyz);
    float3 Lc = input.Load(int3(c, 0)).rgb;
    float lumaC = dot(Lc, kLuma);

    // Local texel footprint in world units from the covered 4-neighbours; a chart border texel
    // with no covered neighbour keeps a footprint of one world unit.
    float footprint = 0.0;
    float footprintCount = 0.0;
    const int2 offsets[4] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1)};
    [unroll]
    for (uint i = 0u; i < 4u; ++i) {
        int2 q = c + offsets[i];
        if (any(q < 0) || q.x >= int(atlasWidth) || q.y >= int(atlasHeight)) continue;
        float4 Pq = positions.Load(int3(q, 0));
        if (Pq.w <= 0.0) continue;
        footprint += length(Pq.xyz - Pc.xyz);
        footprintCount += 1.0;
    }
    footprint = footprintCount > 0.0 ? footprint / footprintCount : 1.0;
    float sigmaP = max(footprint * float(stepWidth) * sigmaPosition, 1e-4);

    float3 sum = 0.0;
    float weightSum = 0.0;
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int2 q = c + int2(dx, dy) * int(stepWidth);
            if (any(q < 0) || q.x >= int(atlasWidth) || q.y >= int(atlasHeight)) continue;
            float4 Pq = positions.Load(int3(q, 0));
            if (Pq.w <= 0.0) continue;
            float3 Nq = normalize(normals.Load(int3(q, 0)).xyz);
            float3 Lq = input.Load(int3(q, 0)).rgb;
            float wNormal = pow(saturate(dot(Nc, Nq)), normalPower);
            float dP = length(Pq.xyz - Pc.xyz);
            float wPosition = exp(-(dP * dP) / (2.0 * sigmaP * sigmaP));
            float lumaQ = dot(Lq, kLuma);
            float wLuma = exp(-abs(lumaQ - lumaC) / (sigmaLuminance * max(lumaC, 1e-3) + 1e-4));
            float w = kKernel[abs(dx)] * kKernel[abs(dy)] * wNormal * wPosition * wLuma;
            sum += Lq * w;
            weightSum += w;
        }
    }
    float3 filtered = weightSum > 0.0 ? sum / weightSum : Lc;
    output[threadId.xy] = float4(filtered, 1.0);
}
