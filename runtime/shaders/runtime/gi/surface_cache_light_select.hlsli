/// UzEngine Surface Radiance Cache — which of the frame's local lights a shaded GI hit traces, and
/// what each selected light is worth (GI-01 / GI-10, .rulebook/tasks/gi-local-light-emissive-coverage).
///
/// The frame's point / spot / rect lights reach every GI writer through one
/// `StructuredBuffer<SurfaceCacheLight>` named by the GI binding record (`SurfaceCacheParams::lightsSrv`,
/// `lightCount`; `localLights` = K for the TLAS writers, `sdfLocalLights` = K for the SDF consumers). A hit
/// scans the records once for their unshadowed Lambert relevance and keeps K of them:
///   - at most K relevant lights: all of them, weight 1 each (the exact sum);
///   - more than K: K weighted reservoirs (`surface_cache_contract.hlsli`, the GI-10 section), each
///     holding one light with probability proportional to its relevance and weighted W / (K w_i), so
///     the K shadow traces give an unbiased estimate of the sum over ALL lights (the stage-2 top-K
///     dropped the K+1-th light and beyond; `kSurfaceCacheFlagLightsTopK` keeps that rule for A/B).
/// The caller then traces one shadow ray / field trace per kept slot and sums the visible lights'
/// `SurfaceCacheLightIrradianceOverPi` x weight: `surface_cache_lights.hlsli` for the TLAS writers
/// (RayQuery), `sdf_reflections.hlsli` and `radiance_cache_trace_cs.hlsl` for the SDF consumers (the
/// field's sphere trace). This header holds no ray-query code, so the SDF shaders stay usable without DXR.
///
/// Every array access below has a compile-time index (the [unroll] loops run over the fixed capacity,
/// predicated on the live slot), so the selection compiles to selects and never needs indexable
/// temporaries - the stage-2 form, measured equal to a capacity of 4 (surface_cache_lights.hlsli).
///
/// @ref docs/specs/rendering/gi-local-light-coverage.md
/// @ref Heitz, Dupuy, Hill, Neubelt 2016 "Real-Time Polygonal-Light Shading with Linearly Transformed Cosines"
/// @ref Karis 2013 "Real Shading in Unreal Engine 4" - windowed inverse-square attenuation
#ifndef UZ_SURFACE_CACHE_LIGHT_SELECT_HLSLI
#define UZ_SURFACE_CACHE_LIGHT_SELECT_HLSLI

#include "surface_cache_contract.hlsli"
#include "../lighting/ltc.hlsli"          // LtcEvaluate (the clamped-cosine form factor of a quad)

// Unshadowed irradiance over pi of light `l` at (pos, n) — multiply by the albedo for the Lambert
// radiance. Zero outside the light's range, cone or emitting side, or below the horizon.
float3 SurfaceCacheLightIrradianceOverPi(SurfaceCacheLight l, float3 pos, float3 n) {
    const uint type = l.type & kSurfaceCacheLightTypeMask;
    if (type == kSurfaceCacheLightTypeRect) {
        const float3 toCenter = l.position - pos;
        const float  window   = SurfaceCacheRectWindow(dot(toCenter, toCenter), l.radius);
        if (window <= 0.0) return 0.0;
        const bool twoSided = (l.type & kSurfaceCacheLightTwoSided) != 0u;
        // One-sided: a receiver behind the emitting face gets nothing (ShadeRectLight's test).
        if (!twoSided && dot(l.direction, -toCenter) <= 0.0) return 0.0;
        const float3 p0 = l.position - l.right - l.up;
        const float3 p1 = l.position + l.right - l.up;
        const float3 p2 = l.position + l.right + l.up;
        const float3 p3 = l.position - l.right + l.up;
        const float3x3 identity = float3x3(1.0, 0.0, 0.0,  0.0, 1.0, 0.0,  0.0, 0.0, 1.0);
        // The clamped cosine is view-independent: any tangent frame (V = n takes the fallback).
        const float form = LtcEvaluate(n, n, pos, identity, p0, p1, p2, p3, twoSided);
        return l.color * (form * window);
    }
    const float3 toLight = l.position - pos;
    const float  distSq  = dot(toLight, toLight);
    const float  atten   = SurfaceCacheLightAttenuation(distSq, l.radius, l.falloffExponent,
                                                        (l.type & kSurfaceCacheLightInverseSquared) != 0u);
    if (atten <= 0.0) return 0.0;
    const float3 L   = toLight * rsqrt(max(distSq, 1e-8));
    const float  NoL = dot(n, L);
    if (NoL <= 0.0) return 0.0;
    float cone = 1.0;
    if (type == kSurfaceCacheLightTypeSpot) {
        cone = SurfaceCacheSpotCone(dot(L, -l.direction), l.cosOuterAngle, l.invCosConeDifference);
        if (cone <= 0.0) return 0.0;
    }
    return l.color * (NoL * atten * cone / kSurfaceCachePi);
}

// The selection seed of a hit. An SDF consumer has no sample sequence of its own at the hit, so it
// hashes the hit position: the gather's and the probes' rays rotate every frame, so successive hits
// of one receiver land on different positions and different seeds, while ReSTIR GI's replayed target
// (the same position again) stays deterministic. The TLAS writers hash the rect light's area sample
// they already draw per ray and frame.
uint SurfaceCacheLightSeed(float3 hitPosition) {
    uint2 bits;
    bits.x = asuint(hitPosition.x) ^ (asuint(hitPosition.z) * 2654435761u);
    bits.y = asuint(hitPosition.y);
    return SurfaceCacheHash(bits);
}
uint SurfaceCacheLightSeedFromSample(float2 areaSample) {
    uint2 bits;
    bits.x = asuint(areaSample.x);
    bits.y = asuint(areaSample.y) ^ 0x5bd1e995u;
    return SurfaceCacheHash(bits);
}

// The rect light's area sample of an SDF consumer: two more variates of the hit's seed.
float2 SurfaceCacheLightAreaSample(uint seed) {
    return float2(SurfaceCacheSelectionUniform(seed, 0xA5A5A5A5u), SurfaceCacheSelectionUniform(seed, 0x5A5A5A5Au));
}

// The point a selected light's shadow ray targets: the centre of a point / spot light, a point of a
// rect light drawn from `areaSample` (one per hit and frame, so a cell's or a probe's average over its
// samples converges to the area light's partial visibility instead of a hard centre-point shadow).
float3 SurfaceCacheLightShadowTarget(SurfaceCacheLight l, float2 areaSample) {
    float3 target = l.position;
    if ((l.type & kSurfaceCacheLightTypeMask) == kSurfaceCacheLightTypeRect) {
        target += l.right * (2.0 * areaSample.x - 1.0) + l.up * (2.0 * areaSample.y - 1.0);
    }
    return target;
}

// The lights a hit traces: `kept` slots, each a record index and the factor its shaded radiance is
// multiplied by (1 when the selection enumerated every relevant light or kept the K strongest; the
// reservoir weight W / (K w_i) otherwise, summed over the slots that drew the same light - a slot
// whose weight is 0 was merged into an earlier one and traces nothing).
struct SurfaceCacheLightSelection {
    uint  index[kSurfaceCacheMaxLocalLights];
    float weight[kSurfaceCacheMaxLocalLights];
    uint  kept;
};

// Slot `s` of a selection with a compile-time index (the caller's [loop] over `kept` slots).
void SurfaceCacheSelectedLight(SurfaceCacheLightSelection sel, uint s, out uint lightIndex, out float weight) {
    lightIndex = 0u;
    weight = 0.0;
    [unroll]
    for (uint c = 0u; c < kSurfaceCacheMaxLocalLights; ++c) {
        if (c == s) { lightIndex = sel.index[c]; weight = sel.weight[c]; }
    }
}

// Scans `count` records once (each costs one unshadowed evaluation, the LTC form factor for a rect)
// and keeps up to `k` (<= kSurfaceCacheMaxLocalLights) of the relevant ones (w > 0 at (pos, n)):
// every relevant light when they fit; otherwise the K strongest (`keepStrongest`, the stage-2
// truncation kept for A/B) or K weighted reservoirs seeded by `seed` (the GI-10 default).
SurfaceCacheLightSelection SurfaceCacheSelectLights(StructuredBuffer<SurfaceCacheLight> lights, uint count, uint k,
                                                    bool keepStrongest, float3 pos, float3 n, uint seed) {
    SurfaceCacheLightSelection sel;
    sel.kept = 0u;
    uint  slotIndex[kSurfaceCacheMaxLocalLights];    // strongest: the kept lights; reservoirs: the held light per slot
    float slotWeight[kSurfaceCacheMaxLocalLights];   // its relevance w
    uint  firstIndex[kSurfaceCacheMaxLocalLights];   // the first K relevant lights in scan order (the exact case)
    [unroll]
    for (uint c = 0u; c < kSurfaceCacheMaxLocalLights; ++c) {
        slotIndex[c] = 0u; slotWeight[c] = 0.0; firstIndex[c] = 0u; sel.index[c] = 0u; sel.weight[c] = 0.0;
    }
    uint  relevant      = 0u;    // lights with w > 0 so far
    float weightSum     = 0.0;   // W: the sum of their relevances
    uint  weakest       = 0u;    // strongest mode: the kept slot with the smallest w (valid once the slots are full)
    float weakestWeight = 0.0;
    [loop]
    for (uint i = 0u; i < count; ++i) {
        const float w = SurfaceCacheLuminance(SurfaceCacheLightIrradianceOverPi(lights[i], pos, n));
        if (!(w > 0.0)) continue;
        weightSum += w;
        if (relevant < k) {
            [unroll]
            for (uint s = 0u; s < kSurfaceCacheMaxLocalLights; ++s) {
                if (s == relevant) firstIndex[s] = i;
            }
        }
        if (keepStrongest) {
            // The stage-2 rule: fill the slots in scan order, then replace the weakest kept light by a
            // stronger candidate.
            uint slot = kSurfaceCacheMaxLocalLights;
            if (relevant < k) slot = relevant;
            else if (w > weakestWeight) slot = weakest;
            [unroll]
            for (uint s = 0u; s < kSurfaceCacheMaxLocalLights; ++s) {
                if (s == slot) { slotIndex[s] = i; slotWeight[s] = w; }
            }
            if (relevant + 1u >= k) {
                weakest = 0u;
                weakestWeight = slotWeight[0];
                [unroll]
                for (uint s = 1u; s < kSurfaceCacheMaxLocalLights; ++s) {
                    if (s < k && slotWeight[s] < weakestWeight) { weakest = s; weakestWeight = slotWeight[s]; }
                }
            }
        } else {
            // Reservoir s replaces its held light with probability w / W (the first relevant light is
            // always taken: W == w). Every slot streams every candidate, so each one is a valid sampler.
            const float u = SurfaceCacheSelectionUniform(seed, i);
            [unroll]
            for (uint s = 0u; s < kSurfaceCacheMaxLocalLights; ++s) {
                if (s < k && SurfaceCacheReservoirAccepts(SurfaceCacheReservoirUniform(u, s), w, weightSum)) {
                    slotIndex[s] = i; slotWeight[s] = w;
                }
            }
        }
        ++relevant;
    }
    if (relevant == 0u || k == 0u) return sel;

    if (SurfaceCacheSelectionEnumerates(relevant, k) || keepStrongest) {
        // Every relevant light in scan order (they fit), or the K strongest (truncated): weight 1 each,
        // the stage-2 sum.
        sel.kept = min(relevant, k);
        const bool exact = SurfaceCacheSelectionEnumerates(relevant, k);
        [unroll]
        for (uint c = 0u; c < kSurfaceCacheMaxLocalLights; ++c) {
            if (c < sel.kept) { sel.index[c] = exact ? firstIndex[c] : slotIndex[c]; sel.weight[c] = 1.0; }
        }
        return sel;
    }

    // The reservoir estimate: slot s is worth W / (K w_{i_s}); the slots that drew the same light are
    // merged into the first of them (one shadow trace for the light, the weights summed).
    sel.kept = k;
    [unroll]
    for (uint c = 0u; c < kSurfaceCacheMaxLocalLights; ++c) {
        if (c < k) { sel.index[c] = slotIndex[c]; sel.weight[c] = SurfaceCacheReservoirWeight(weightSum, slotWeight[c], k); }
    }
    [unroll]
    for (uint s = 1u; s < kSurfaceCacheMaxLocalLights; ++s) {
        bool merged = false;
        [unroll]
        for (uint t = 0u; t < s; ++t) {
            if (!merged && s < k && sel.index[t] == sel.index[s]) {
                sel.weight[t] += sel.weight[s];
                sel.weight[s] = 0.0;
                merged = true;
            }
        }
    }
    return sel;
}

#endif // UZ_SURFACE_CACHE_LIGHT_SELECT_HLSLI
