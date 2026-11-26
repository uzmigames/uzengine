/// UzEngine Surface Radiance Cache — local lights at a shaded TLAS hit (Phase D stage 2, lighting
/// completeness at the hit; GI-01 / GI-10 selection). The frame's point / spot / rect lights reach the
/// cache's cell lighting — and, since GI-01, every GI writer that binds the record without the cache
/// (`r.GI.LocalLights`) — through one `StructuredBuffer<SurfaceCacheLight>` named by the binding record
/// (`SurfaceCacheParams::lightsSrv`, `lightCount`, `localLights` = K): a shaded hit scans the records,
/// keeps K of them (`surface_cache_light_select.hlsli`: every relevant light when at most K are
/// relevant, K weighted reservoirs otherwise - or the K strongest under the `kSurfaceCacheFlagLightsTopK`
/// A/B), traces one shadow ray per kept light on the scene TLAS and sums the visible ones with their
/// selection weights. The result is the Lambert radiance the deferred lighting would give the same
/// surface from the same lights (`LocalLightAttenuation`, the spot cone, the rect's clamped-cosine form
/// factor with the identity LTC matrix and its range window; `diffuseScale` folded into the record's
/// colour on the CPU), so a cell holds what the raster path shows on screen — with the shadows the
/// raster's unshadowed rect lights lack.
///
/// A rect light's shadow ray goes to a point of the rectangle drawn from the caller's 2D sample
/// (one per hit and frame), so the cell's average over its samples converges to the area light's
/// partial visibility (soft shadows) instead of a hard centre-point shadow.
///
/// Stage 2 and the path tracer: the reference carries no point / spot lights (its light BVH holds
/// emissive triangles and the sun); a rect light is validated against the coincident emissive quad
/// the reference sees (scripts/rendering/surface-cache-locallight.uzscene, the area-light precedent).
///
/// @ref docs/specs/rendering/surface-radiance-cache.md section 2.5 (stage 2), 3.1
/// @ref docs/specs/rendering/gi-local-light-coverage.md (GI-01 / GI-10)
/// @ref Heitz, Dupuy, Hill, Neubelt 2016 "Real-Time Polygonal-Light Shading with Linearly Transformed Cosines"
/// @ref Karis 2013 "Real Shading in Unreal Engine 4" — windowed inverse-square attenuation
#ifndef UZ_SURFACE_CACHE_LIGHTS_HLSLI
#define UZ_SURFACE_CACHE_LIGHTS_HLSLI

#include "surface_cache_light_select.hlsli"   // SurfaceCacheLightIrradianceOverPi, the K-slot selection, the shadow target

// Lambert radiance (albedo x E / pi) of the `k` lights the selection keeps at a hit, each with a
// shadow ray from `origin` (the hit point already lifted off the surface by the caller's bias) to the
// light: the centre of a point / spot light, a point of a rect light drawn from `areaSample`. A
// shadow ray stops `bias` short of the target so an emitter mesh coincident with its rect light
// (the raster / path-tracer pairing) does not occlude it. Nothing is traced when the record names
// no lights or `k` is 0. The kept lights are summed in slot order (ties and the sum's rounding
// order are not part of the contract); with at most `k` relevant lights that is the stage-2 sum.
// (Measured on the Sponza tour with the cache on: the unrolled fixed-capacity form, the sorted
// dynamically indexed form and a capacity of 4 all cost the same; the pass's +0.1 ms over stage 1
// there is the code this header adds to the reflection shader as a whole, paid on frames without a
// local light too.)
float3 SurfaceCacheLocalLightRadianceK(SurfaceCacheParams p, uint k, float3 origin, float3 n, float3 albedo,
                                       RaytracingAccelerationStructure tlas, float tmin, float bias,
                                       float2 areaSample) {
    if (p.lightsSrv == kSurfaceCacheSentinel || p.lightCount == 0u || k == 0u) return 0.0;
    StructuredBuffer<SurfaceCacheLight> lights = ResourceDescriptorHeap[p.lightsSrv];
    const uint slots = min(k, kSurfaceCacheMaxLocalLights);
    const uint count = min(p.lightCount, kSurfaceCacheMaxLights);
    const SurfaceCacheLightSelection sel = SurfaceCacheSelectLights(lights, count, slots,
                                                                    (p.flags & kSurfaceCacheFlagLightsTopK) != 0u,
                                                                    origin, n, SurfaceCacheLightSeedFromSample(areaSample));
    float3 sum = 0.0;
    [loop]
    for (uint s = 0u; s < sel.kept; ++s) {
        uint  lightIndex;
        float weight;
        SurfaceCacheSelectedLight(sel, s, lightIndex, weight);
        if (!(weight > 0.0)) continue;                   // merged into an earlier slot: traced there
        const SurfaceCacheLight l = lights[lightIndex];
        const float3 toTarget = SurfaceCacheLightShadowTarget(l, areaSample) - origin;
        const float  dist     = length(toTarget);
        if (dist <= tmin + bias) continue;
        RayDesc shadowRay;
        shadowRay.Origin    = origin;
        shadowRay.Direction = toTarget / dist;
        shadowRay.TMin      = tmin;
        shadowRay.TMax      = dist - bias;
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> sq;
        sq.TraceRayInline(tlas, RAY_FLAG_NONE, 0xFF, shadowRay);
        sq.Proceed();
        if (sq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) continue;
        sum += SurfaceCacheLightIrradianceOverPi(l, origin, n) * weight;
    }
    return albedo * sum;
}

// The cache writers' term: K = the record's `localLights` (r.GI.SurfaceCache.LocalLights).
float3 SurfaceCacheLocalLightRadiance(SurfaceCacheParams p, float3 origin, float3 n, float3 albedo,
                                      RaytracingAccelerationStructure tlas, float tmin, float bias,
                                      float2 areaSample) {
    return SurfaceCacheLocalLightRadianceK(p, p.localLights, origin, n, albedo, tlas, tmin, bias, areaSample);
}

#endif
