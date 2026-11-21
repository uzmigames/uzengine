// Seam dilation + final RGBA16F compose for the baked lightmap (phase2_baked-lightmap-gi Phase D).
//
// The UZ_LIGHTMAP GBuffer permutation samples the atlas bilinearly (gbuffer_ps.hlsl), so a
// pixel on a chart border averages the border texel with its empty neighbour and would darken
// toward black along every seam. Every empty texel within `radius` of a chart takes the mean of
// the covered texels on the nearest ring around it; farther texels stay (0, 0, 0, 0), which the
// deferred pass reads as "no baked lighting" (alpha 0). The atlas packer keeps instances more
// than 2 * radius apart, so a dilated border never reaches another instance's chart. Alpha is 1
// on covered and dilated texels: Phase C's coverage / blend weight.

cbuffer LightmapDilateRoot : register(b0) {
    uint inputSrv;
    uint positionSrv;
    uint outputUav;
    uint radius;
    uint atlasWidth;
    uint atlasHeight;
    uint dilatePadding0;
    uint dilatePadding1;
};

[numthreads(8, 8, 1)]
void main(uint3 threadId : SV_DispatchThreadID) {
    if (threadId.x >= atlasWidth || threadId.y >= atlasHeight) return;
    Texture2D<float4> input = ResourceDescriptorHeap[inputSrv];
    Texture2D<float4> positions = ResourceDescriptorHeap[positionSrv];
    RWTexture2D<float4> output = ResourceDescriptorHeap[outputUav];
    int2 c = int2(threadId.xy);
    if (positions.Load(int3(c, 0)).w > 0.0) {
        output[threadId.xy] = float4(max(input.Load(int3(c, 0)).rgb, 0.0), 1.0);
        return;
    }
    float3 sum = 0.0;
    float count = 0.0;
    for (int r = 1; r <= int(radius); ++r) {
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                if (max(abs(dx), abs(dy)) != r) continue; // ring r only
                int2 q = c + int2(dx, dy);
                if (any(q < 0) || q.x >= int(atlasWidth) || q.y >= int(atlasHeight)) continue;
                if (positions.Load(int3(q, 0)).w <= 0.0) continue;
                sum += max(input.Load(int3(q, 0)).rgb, 0.0);
                count += 1.0;
            }
        }
        if (count > 0.0) break; // nearest ring wins
    }
    output[threadId.xy] = count > 0.0 ? float4(sum / count, 1.0) : float4(0.0, 0.0, 0.0, 0.0);
}
