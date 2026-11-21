// Lightmap bake raygen (phase2_baked-lightmap-gi Phase D, decision D3).
//
// One ray generation per atlas texel of the UV1 chart G-buffer (lightmap_raster_cs.hlsl). The
// texel's surface point is the "camera": a cosine-weighted direction over its hemisphere starts
// a path that the path tracer's own closest-hit and miss shaders carry on (hit shading, next-
// event estimation through the directional lights or the light BVH, emissive MIS, Russian
// roulette, sky on escape - the same libraries, linked into this state object). The path's
// radiance is the incident radiance L_i(w) for that direction, and with the cosine-weighted
// density cos(theta)/pi the Monte Carlo mean of L_i over the samples is exactly E/pi: the
// irradiance divided by pi, the unit the UZ_LIGHTMAP GBuffer permutation writes to RT4 and the
// deferred pass multiplies by albedo * (1 - metallic) * dielectric energy (Phase C).
//
// Indirect only: the texel itself performs no light sampling, so analytic direct lighting
// (sun, point, spot, rect) that the deferred pass renders with shadow maps is never baked. What
// the first hit sees - its own direct light, its emission, or the sky - is light that reaches
// the texel after a bounce or from the environment, exactly the term the real-time indirect
// sources (sky SH, DDGI, radiance cache, SSGI) deliver and the lightmap replaces.
//
// Accumulation mirrors the camera path tracer: Kahan-compensated running mean, one sample per
// DispatchRays, `sampleIndex` / `accumulatedFrames` counting the samples so far.

#include "pathtracer_shared.hlsli"

cbuffer LightmapBakeRoot : register(b5) {
    uint positionSrv;      // RGBA32F: world position, w = chart coverage
    uint normalSrv;        // RGBA32F: shading normal
    uint atlasWidth;
    uint atlasHeight;
    float rayOffset;       // origin offset along the normal, world units
    uint sampleCount;      // samples this dispatch adds per texel (1)
    uint bakePadding0;
    uint bakePadding1;
};

[shader("raygeneration")]
void main() {
    uint2 texel = DispatchRaysIndex().xy;
    if (texel.x >= atlasWidth || texel.y >= atlasHeight) return;
    Texture2D<float4> positions = ResourceDescriptorHeap[positionSrv];
    Texture2D<float4> normals = ResourceDescriptorHeap[normalSrv];
    float4 surface = positions.Load(int3(texel, 0));
    if (surface.w <= 0.0) return;
    float3 N = normalize(normals.Load(int3(texel, 0)).xyz);
    if (!all(isfinite(N)) || dot(N, N) < 0.5) return;

    // Per-texel scrambled Halton sample (PathSample rotates by DispatchRaysIndex), scrambled by
    // the sample index like every other dimension of the path tracer.
    uint dimension = HashPCG(16u ^ HashPCG(sampleIndex));
    float2 u = PathSample(dimension);
    float3 T, B;
    PathBasis(N, T, B);
    float pdf;
    float3 local = SampleCosineHemisphere(u, pdf);
    float3 direction = normalize(T * local.x + B * local.y + N * local.z);

    RayDesc ray;
    ray.Origin = surface.xyz + N * rayOffset;
    ray.Direction = direction;
    ray.TMin = 0.01;
    ray.TMax = 1e7;
    PathPayload payload;
    payload.radiance = 0.0;
    payload.throughput = 1.0;
    payload.bounceCount = 0u;
    payload.hairBounces = 0u;
    payload.terminated = false;
    payload.previousPosition = 0.0;
    payload.previousNormal = 0.0;
    payload.previousBsdfPdf = 0.0;
    if (hasGeometry != 0u) {
        // Iterative like pathtracer_raygen.hlsl: the DXR stack stays at primary + nested shadow.
        for (uint bounce = 0u; bounce < maxBounces; ++bounce) {
            TraceRay(tScene, RAY_FLAG_FORCE_OPAQUE, 0xff, 0, 0, 0, ray, payload);
            if (payload.terminated) break;
            ray.Origin = payload.nextOrigin;
            ray.Direction = payload.nextDirection;
        }
    } else {
        payload.radiance = PathEnvironment(ray.Direction);
    }
    // The cosine-weighted density cancels cos(theta)/pi: the path radiance is one sample of E/pi.
    float3 radianceSample = payload.radiance;
    if (!all(isfinite(radianceSample))) radianceSample = 0.0;
    radianceSample = max(radianceSample, 0.0);

    RWTexture2D<float4> accumulated = ResourceDescriptorHeap[accumulationUav];
    RWTexture2D<float4> compensation = ResourceDescriptorHeap[compensationUav];
    precise float3 mean = radianceSample;
    float3 correction = 0.0;
    if (accumulatedFrames != 0u) {
        float3 previous = accumulated[texel].rgb;
        correction = compensation[texel].rgb;
        mean.x = PathAccumulate(radianceSample.x, previous.x, correction.x, accumulatedFrames);
        mean.y = PathAccumulate(radianceSample.y, previous.y, correction.y, accumulatedFrames);
        mean.z = PathAccumulate(radianceSample.z, previous.z, correction.z, accumulatedFrames);
    }
    accumulated[texel] = float4(mean, float(accumulatedFrames + sampleCount));
    compensation[texel] = float4(correction, 0.0);
}
