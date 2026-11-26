/// @ref Wright 2015 "Dynamic Occlusion with Signed Distance Fields"
/// @ref Majercik 2019 "Dynamic Diffuse Global Illumination with Ray-Traced Irradiance Fields"
#ifndef UZ_SDF_REFLECTIONS_HLSLI
#define UZ_SDF_REFLECTIONS_HLSLI

#include "../common/sampling.hlsli"
#include "../lighting/ibl.hlsli"
#include "rc_probe_guard.hlsli"   // cache probes kept near a surface do not reach behind it (followup-01)
#include "surface_cache.hlsli"    // Phase D stage 3: the surface radiance cache at an SDF hit (SurfaceCacheQuerySdf)
#include "surface_cache_light_select.hlsli"   // GI-01: the frame's local lights at an SDF hit (no ray-query code)
#ifdef UZ_GI_HIT_SPECULAR
#include "gi_hit_specular.hlsli"  // r.GI.FinalGather.HitSpecular: the sun's GGX lobe at the hit (doc 06)
#endif

#ifndef UZ_SDF_REFLECTION_SAMPLER
SamplerState sdfReflectionSampler : register(s2);
#define UZ_SDF_REFLECTION_SAMPLER sdfReflectionSampler
#endif
#ifndef UZ_SDF_REFLECTION_WRAP_SAMPLER
SamplerState sdfReflectionWrapSampler : register(s3);   // linear WRAP: toroidal clipmap storage (block B.2)
#define UZ_SDF_REFLECTION_WRAP_SAMPLER sdfReflectionWrapSampler
#endif

/// Toroidal clipmap addressing (block B.2): world voxel k lives in texel k mod resolution, the
/// voxel grid sits at multiples of the voxel size, so the texel coordinate is frac(p / (2 extent)).
/// A point within one voxel of the window edge is treated as outside (a trilinear tap there
/// would wrap to the far side); the next cascade covers it.
bool SdfClipmapContains(float4 clipmap, float3 position, uint resolution) {
    float3 local = (position - clipmap.xyz) / clipmap.w;
    return all(abs(local) <= 1.0 - 2.0 / float(resolution));
}
float3 SdfClipmapUvw(float4 clipmap, float3 position) {
    return frac(position / (2.0 * clipmap.w));
}

struct SdfReflectionScene {
    float4 clipmaps[4];
    uint4 clipmapSrv;
    uint4 rawClipmapSrv;
    uint skySrv;
    uint probeSrv;
    uint probesPerAxis;
    uint traceSteps;
    float3 probeOrigin;
    float probeExtent;
    float voxelSize;
    float traceDistance;
    float3 sunDirection;
    float3 sunColor;
    float3 skyMultiplier;
    /// 0 = Karis HDR weight (production default), 1 = plain mean. The plain mean is
    /// the unbiased Monte-Carlo estimator; the Karis weight trades energy for
    /// firefly suppression. `scripts/rendering/test_sdf_reflection_energy.ps1` measures the
    /// ratio between the two on the GPU (`r.GI.Reflections.HdrWeight` in production).
    uint plainMean;
    /// Phase D stage 3: the surface radiance cache's binding record (StructuredBuffer<SurfaceCacheParams>,
    /// one element); 0xffffffff = no cache, every hit shades inline as before. Set by the caller
    /// from its own binding (LightingCB::surfaceCacheParamsSrv, the SSGI root DWORD).
    uint surfaceCacheParamsSrv;
#ifdef UZ_GI_HIT_SPECULAR
    /// r.GI.FinalGather.HitSpecular (doc 06 section 5.2): the scene-constant roughness of the sun lobe at
    /// the hit and the IBL BRDF LUT for its D7 diffuse weight (0xffffffff before the IBL bake = identity).
    /// Set by the gather shaders only; the deferred PS never compiles this permutation.
    float hitSpecularRoughness;
    uint hitSpecularLutSrv;
#ifdef UZ_GI_HIT_PERMESH
    /// r.GI.HitMaterial.PerMesh (doc 08 section 7.3): the per-mesh roughness / metallic sibling table
    /// (StructuredBuffer<GIMeshMaterialExt> SRV, 0xffffffff = none: every hit keeps the scene constant)
    /// and the floor on a hit's authored roughness. Set by the DXR gather permutations only.
    uint hitMaterialExtSrv;
    float hitMinRoughness;
#endif
#endif
};

/// @constants Four clipmaps; 0xffffffff invalid SRV; 65504 is the largest finite half.
/// Normalized coordinates [-1,1] map to [0,1]; mip zero stores the distance field.
float4 SampleSdfReflectionSurface(SdfReflectionScene scene, float3 position) {
    [unroll] for (uint cascade = 0; cascade < 4; ++cascade) {
        float4 clipmap = scene.clipmaps[cascade];
        if (scene.clipmapSrv[cascade] == 0xffffffffu || clipmap.w <= 0.0) continue;
        Texture3D<float4> volume = ResourceDescriptorHeap[scene.clipmapSrv[cascade]];
        uint resX, resY, resZ;
        volume.GetDimensions(resX, resY, resZ);
        if (!SdfClipmapContains(clipmap, position, resX)) continue;
        return volume.SampleLevel(UZ_SDF_REFLECTION_WRAP_SAMPLER, SdfClipmapUvw(clipmap, position), 0);
    }
    return float4(65504.0, 0.0, 0.0, 0.0);
}

/// @ref Hart 1996 "Sphere Tracing: A Geometric Method for the Antialiased Ray Tracing of Implicit Surfaces"
/// @constants 2 cm minimum tolerance, 5% voxel tolerance, half-tolerance minimum step.
/// Negative returns distinguish an escaped ray (-1) from exhausted work (-2).
float SdfReflectionEpsilon(SdfReflectionScene scene) {
    return max(2.0, scene.voxelSize * 0.05);
}

/// @ref Hart 1996 "Sphere Tracing: A Geometric Method for the Antialiased Ray Tracing of Implicit Surfaces"
/// @ref Wright et al. 2022 "Lumen", SDF Tracing Surface Bias.
/// Raster receivers remain at their geometric surface; expansion belongs to the ray trace.
bool ResolveSdfRayOrigin(SdfReflectionScene scene, float3 position, float3 normal, out float3 origin) {
    origin = position;
    return all(isfinite(position)) && all(isfinite(normal)) && dot(normal, normal) > 0.0;
}

/// @constants x=unexpanded distance, y=expanded distance; missing raw coverage is unknown.
float2 SampleSdfRayDistances(SdfReflectionScene scene, float3 position) {
    [unroll] for (uint cascade = 0; cascade < 4; ++cascade) {
        float4 clipmap = scene.clipmaps[cascade];
        if (scene.clipmapSrv[cascade] == 0xffffffffu || clipmap.w <= 0.0) continue;
        Texture3D<float4> expandedVolume = ResourceDescriptorHeap[scene.clipmapSrv[cascade]];
        uint resX, resY, resZ;
        expandedVolume.GetDimensions(resX, resY, resZ);
        if (!SdfClipmapContains(clipmap, position, resX)) continue;
        if (scene.rawClipmapSrv[cascade] == 0xffffffffu) return float2(-65504.0,-65504.0);
        Texture3D<float> rawVolume = ResourceDescriptorHeap[scene.rawClipmapSrv[cascade]];
        float3 uvw = SdfClipmapUvw(clipmap, position);
        return float2(rawVolume.SampleLevel(UZ_SDF_REFLECTION_WRAP_SAMPLER, uvw, 0),
            expandedVolume.SampleLevel(UZ_SDF_REFLECTION_WRAP_SAMPLER, uvw, 0).r);
    }
    return float2(65504.0,65504.0);
}

/// @ref Wright et al. 2022 "Lumen", SDF Tracing Surface Bias and Surface Bias For Reflections.
/// @constants Ray kinds: 0=diffuse, 1=reflection, 2=shadow. Engine diffuse ramp is 0.5 cm/cm,
/// not a published default. Prior maximum raw clearance caps expansion to avoid self-intersection.
/// Numerical tolerance is max(0.001 cm, 0.01% voxel); two tolerances separate hit and clearance.
/// Raw distance advances the ray; detected threshold crossings are refined in their last interval.
/// @constants Sixteen bisections bound positional error to 1/65536 of that interval.
float TraceSdfRay(SdfReflectionScene scene, float3 origin, float3 direction, float maxDistance,
                  uint rayKind, float3 geometricNormal) {
    float epsilon = max(0.001, scene.voxelSize * 0.0001);
    float normalCosine = dot(geometricNormal, direction);
    bool surfaceRay = dot(geometricNormal, geometricNormal) > 0.0;
    if (surfaceRay && normalCosine <= 0.0) return -2.0;
    float t = epsilon;
    float previousT = 0.0;
    float maximumClearance = 0.0;
    [loop] for (uint step = 0; step < scene.traceSteps; ++step) {
        float2 distances = SampleSdfRayDistances(scene, origin + direction * t);
        if (distances.x <= -65504.0 || !all(isfinite(distances))) return -2.0;
        float expansion = min(max(distances.x - distances.y, 0.0), maximumClearance);
        if (rayKind != 1u) expansion = min(expansion, 0.5 * t);
        float hitTolerance = surfaceRay ? min(epsilon, 0.25 * t * normalCosine) : epsilon;
        if (distances.x - expansion <= hitTolerance) {
            float lower = previousT;
            float upper = t;
            [loop] for (uint refine = 0; refine < 16 && upper - lower > epsilon; ++refine) {
                float middle = 0.5 * (lower + upper);
                float2 candidate = SampleSdfRayDistances(scene, origin + direction * middle);
                if (candidate.x <= -65504.0 || !all(isfinite(candidate))) return -2.0;
                float candidateExpansion = min(max(candidate.x - candidate.y, 0.0), maximumClearance);
                if (rayKind != 1u) candidateExpansion = min(candidateExpansion, 0.5 * middle);
                float candidateTolerance = surfaceRay ? min(epsilon, 0.25 * middle * normalCosine) : epsilon;
                if (candidate.x - candidateExpansion <= candidateTolerance) upper = middle;
                else lower = middle;
            }
            return upper;
        }
        maximumClearance = max(maximumClearance, distances.x - 2.0 * epsilon);
        previousT = t;
        t += max(distances.x, epsilon);
        if (t >= maxDistance) return -1.0;
    }
    return -2.0;
}

float TraceSdfReflection(SdfReflectionScene scene, float3 origin, float3 direction, float maxDistance) {
    return TraceSdfRay(scene, origin, direction, maxDistance, 1u, 0.0);
}

float3 SdfReflectionNormal(SdfReflectionScene scene, float3 position) {
    float e = SdfReflectionEpsilon(scene);
    float3 gradient = float3(
        SampleSdfRayDistances(scene, position + float3(e,0,0)).x - SampleSdfRayDistances(scene, position - float3(e,0,0)).x,
        SampleSdfRayDistances(scene, position + float3(0,e,0)).x - SampleSdfRayDistances(scene, position - float3(0,e,0)).x,
        SampleSdfRayDistances(scene, position + float3(0,0,e)).x - SampleSdfRayDistances(scene, position - float3(0,0,e)).x);
    float magnitude = length(gradient);
    return magnitude > 0.0 ? gradient / magnitude : 0.0;
}

/// @constants Eight trilinear corners; seven float4s encode L2 SH; squared normal weights.
/// `hitT` is the distance from the ray origin to `position` (the hit this irradiance lights): the
/// stage-2 near-field exclusion (rc_probe_visibility.hlsli, `r.GI.RadianceCache.NearFieldExclude`)
/// fades the probe term out below it; the stage-2 Chebyshev visibility (`r.GI.RadianceCache.Visibility`)
/// weights each probe by the cache's depth atlas. Both are the identity unless their CVars are on.
float3 SdfReflectionIrradiance(SdfReflectionScene scene, float3 position, float3 normal, float hitT) {
    if (scene.probeSrv == 0xffffffffu || scene.probesPerAxis < 2 || scene.probeExtent <= 0.0) return 0.0;
    float spacing = 2.0 * scene.probeExtent / float(scene.probesPerAxis - 1);
    float3 cell = (position - scene.probeOrigin) / spacing;
    if (any(cell < 0.0) || any(cell > float(scene.probesPerAxis - 1))) return 0.0;
    uint3 lower = uint3(floor(cell));
    uint3 upper = min(lower + 1, scene.probesPerAxis - 1);
    float3 fraction = frac(cell);
    StructuredBuffer<float4> probes = ResourceDescriptorHeap[scene.probeSrv];
    const float4 rcParams = probes[ProbeParamsIndex(scene.probesPerAxis)];
    const float nearWeight = RcNearFieldWeight(hitT, rcParams);
    if (nearWeight <= 0.0) return 0.0;
    float3 irradiance = 0.0;
    float totalWeight = 0.0;
    [unroll] for (uint corner = 0; corner < 8; ++corner) {
        uint3 index = uint3((corner & 1) ? upper.x : lower.x,
                           (corner & 2) ? upper.y : lower.y,
                           (corner & 4) ? upper.z : lower.z);
        float weight = ((corner & 1) ? fraction.x : 1.0 - fraction.x)
                     * ((corner & 2) ? fraction.y : 1.0 - fraction.y)
                     * ((corner & 4) ? fraction.z : 1.0 - fraction.z);
        uint probeLinear = index.x + index.y * scene.probesPerAxis + index.z * scene.probesPerAxis * scene.probesPerAxis;
        const float3 gridPosition = scene.probeOrigin + float3(index) * spacing;
        const float4 guard = probes[ProbeGuardIndex(scene.probesPerAxis, probeLinear)];
        const float3 probePosition = ProbeEffectivePosition(guard, gridPosition);
        float3 toProbe = probePosition - position;
        float distance = length(toProbe);
        float normalWeight = distance > 0.0 ? saturate(dot(normal, toProbe / distance)) : 1.0;
        weight *= normalWeight * normalWeight;
        weight *= RcProbeVisibilityWeight(rcParams, UZ_SDF_REFLECTION_SAMPLER, probeLinear, scene.probesPerAxis,
                                          spacing, probePosition, position, normal);
        uint base = probeLinear * 7;
        if (probes[base + 6].w <= 0.0) continue;
        if (ProbeGuardRejects(guard, gridPosition, position)) continue;
        float4 sh[7];
        [unroll] for (uint k = 0; k < 7; ++k) sh[k] = probes[base + k];
        irradiance += weight * EvalSH_L2(normal, sh);
        totalWeight += weight;
    }
    return totalWeight > 0.0 ? irradiance / totalWeight * nearWeight : 0.0;
}

/// The probe irradiance at a point that is not a ray's hit (no near field to exclude).
float3 SdfReflectionIrradiance(SdfReflectionScene scene, float3 position, float3 normal) {
    return SdfReflectionIrradiance(scene, position, normal, 1e30);
}

/// GI-01: the unshadowed-over-pi irradiance of the local lights an SDF hit traces, summed with their
/// selection weights (`surface_cache_light_select.hlsli`: every relevant light when at most K are
/// relevant, K weighted reservoirs otherwise; K = the record's `sdfLocalLights`,
/// `r.GI.LocalLights.SdfLights`). Each kept light gets one field shadow trace of the sun's kind
/// (rayKind 2 from `origin` under the hit normal) that stops kSurfaceCacheSdfShadowClearance short of
/// the light; a trace that hits or exhausts its budget shadows the light, as the sun's does. Multiply
/// by the albedo for the Lambert radiance. Zero without a light list or with K = 0 - the record bound
/// by the cache alone (`r.GI.LocalLights` off) carries K = 0 and this returns before touching the list.
float3 SdfReflectionLocalLightIrradianceOverPi(SdfReflectionScene scene, SurfaceCacheParams cache, float3 origin,
                                               float3 normal, float3 hitPosition) {
    if (cache.lightsSrv == kSurfaceCacheSentinel || cache.lightCount == 0u || cache.sdfLocalLights == 0u) return 0.0;
    StructuredBuffer<SurfaceCacheLight> lights = ResourceDescriptorHeap[cache.lightsSrv];
    const uint   k          = min(cache.sdfLocalLights, kSurfaceCacheMaxLocalLights);
    const uint   count      = min(cache.lightCount, kSurfaceCacheMaxLights);
    const uint   seed       = SurfaceCacheLightSeed(hitPosition);
    const float2 areaSample = SurfaceCacheLightAreaSample(seed);
    const SurfaceCacheLightSelection sel = SurfaceCacheSelectLights(lights, count, k,
                                                                    (cache.flags & kSurfaceCacheFlagLightsTopK) != 0u,
                                                                    origin, normal, seed);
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
        if (dist <= kSurfaceCacheSdfShadowClearance) continue;
        const float t = TraceSdfRay(scene, origin, toTarget / dist, dist - kSurfaceCacheSdfShadowClearance, 2u, normal);
        if (t != -1.0) continue;                         // a hit (>= 0) or an exhausted trace (-2): shadowed
        sum += SurfaceCacheLightIrradianceOverPi(l, origin, normal) * weight;
    }
    return sum;
}

/// GI-04: the far bound of the sun (directional) shadow march from `origin` along `direction` - the
/// distance at which the ray leaves the coarsest valid clipmap. The field holds no occluder beyond
/// that, so a longer march could only spend steps (outside every clipmap SampleSdfRayDistances
/// returns 65504 per step, and a march bounded by the TLAS writers' 1e7 would exhaust `traceSteps`
/// and read as shadowed); the GI trace distance, the bound before this, ignored every occluder
/// between the two - a building, a cliff - and sun-lit the GI under it. Never below
/// `scene.traceDistance`, so no march is shorter than it was. Slab exit of each clipmap box; a zero
/// direction component never leaves its slab.
float SdfSunShadowDistance(SdfReflectionScene scene, float3 origin, float3 direction) {
    float farthest = scene.traceDistance;
    const float3 safeDirection = float3(abs(direction.x) > 1e-6 ? direction.x : 1e-6,
                                        abs(direction.y) > 1e-6 ? direction.y : 1e-6,
                                        abs(direction.z) > 1e-6 ? direction.z : 1e-6);
    [unroll] for (uint cascade = 0; cascade < 4; ++cascade) {
        const float4 clipmap = scene.clipmaps[cascade];
        if (scene.clipmapSrv[cascade] == 0xffffffffu || clipmap.w <= 0.0) continue;
        const float3 tLower = (clipmap.xyz - clipmap.w - origin) / safeDirection;
        const float3 tUpper = (clipmap.xyz + clipmap.w - origin) / safeDirection;
        const float3 tFar = max(tLower, tUpper);
        farthest = max(farthest, min(tFar.x, min(tFar.y, tFar.z)));
    }
    return farthest;
}

/// The single hit-shading point of every SDF consumer (the final gather, ReSTIR GI, the deferred
/// SDF reflections): the field's gradient normal, the sun with a field shadow trace, the clipmap's
/// per-mesh-average reflectance and the radiance-cache probe irradiance.
///
/// Phase D stage 3 (`scene.surfaceCacheParamsSrv` bound, `r.GI.SurfaceCache.SdfReads`): the surface
/// radiance cache is read first. The expanded-surface tracer registers a hit in front of the raw
/// surface by the field's expansion, so the hit is snapped back along the normal by the raw
/// (unexpanded) distance, lifted by the writers' 2 cm bias, and looked up `sdfLodBias` levels
/// coarser than a TLAS hit would be (D8). A readable cell replaces the whole hit radiance (D7:
/// its `sun` + `other` layers, or the inline sun with the cell's `other`); a miss shades inline
/// exactly as before and, only with `SdfWrites` (diagnostic, default off), feeds the two terms into
/// the cell — the per-mesh-average albedo must not average into the exact-material cells.
/// `hitT`: the hit's distance from the ray origin, for the stage-2 near-field exclusion of the probe term.
float3 ShadeSdfReflectionHit(SdfReflectionScene scene, float3 position, float3 rayDirection, float hitT) {
    float3 normal = SdfReflectionNormal(scene, position);
    if (dot(normal, -rayDirection) <= 0.0) return 0.0;
    float3 origin;
    if (!ResolveSdfRayOrigin(scene, position, normal, origin)) return 0.0;
    SurfaceCacheParams cache = (SurfaceCacheParams)0;
    float3 cachePos = position;
    float3 cellSun = 0.0, cellOther = 0.0;
    bool cellRead = false, cellWrite = false;
    if (scene.surfaceCacheParamsSrv != 0xffffffffu) {
        StructuredBuffer<SurfaceCacheParams> cacheParams = ResourceDescriptorHeap[scene.surfaceCacheParamsSrv];
        cache = cacheParams[0];
        const bool reads  = (cache.flags & kSurfaceCacheFlagSdfReads) != 0u;
        const bool writes = (cache.flags & kSurfaceCacheFlagSdfWrites) != 0u;
        if (reads || writes) {
            cachePos  = SurfaceCacheSdfReadPosition(position, normal, SampleSdfRayDistances(scene, position).x);
            cellRead  = reads && SurfaceCacheQuerySdf(cache, cachePos, normal, cellSun, cellOther);
            cellWrite = writes && !cellRead;
        }
    }
    if (cellRead && (cache.flags & kSurfaceCacheFlagDirectInline) == 0u) return cellSun + cellOther;
    float ndl = saturate(dot(normal, scene.sunDirection));
    float visibility = 0.0;
    if (ndl > 0.0 && any(scene.sunColor > 0.0)) {
        // GI-04: the shadow march runs to the edge of the field (SdfSunShadowDistance), not to the
        // GI trace distance.
        visibility = TraceSdfRay(scene, origin, scene.sunDirection,
                                 SdfSunShadowDistance(scene, origin, scene.sunDirection), 2u, normal) == -1.0 ? 1.0 : 0.0;
    }
    float3 albedo = saturate(SampleSdfReflectionSurface(scene, position).gba);
    // GI-01: the frame's local lights wherever the sun is shaded inline (a cache miss, DirectMode 1; a
    // readable cell under DirectMode 0 returned above with the TLAS writers' local lights in its sun
    // layer). Zero when the record is unbound or bound by the cache alone (`sdfLocalLights` 0).
    const float3 localLambert = albedo * SdfReflectionLocalLightIrradianceOverPi(scene, cache, origin, normal, position);
#ifdef UZ_GI_HIT_SPECULAR
    // r.GI.FinalGather.HitSpecular (doc 06 sections 4, 5.2): the sun Lambert weighted by the LUT's
    // (1 - E_spec) and the sun's GGX lobe toward the ray origin (V = -rayDirection), both gated by the
    // same visibility. The probe-irradiance Lambert and the cell's `other` layer are unchanged. The
    // local lights' Lambert takes the same LUT weight (the lobe stays the sun's).
    const float3 sunLambert = albedo * (scene.sunColor * (ndl * visibility * M_1_PI));
    const GiHitSunSpecular hs = EvalGiHitSunSpecular(normal, -rayDirection, scene.sunDirection, ndl,
                                                     scene.hitSpecularRoughness, kGiHitSpecularF0,
                                                     scene.hitSpecularLutSrv, UZ_SDF_REFLECTION_SAMPLER);
    const float3 sunShaded = sunLambert * hs.diffuseWeight + scene.sunColor * (visibility * hs.specularCos)
                           + localLambert * hs.diffuseWeight;
    if (cellRead) {
        // DirectMode 1: the inline sun (the field's shadow trace) with the cell's `other` layer.
        return sunShaded + cellOther;
    }
    if (cellWrite) {
        // The cell's `sun` layer is view-independent: it receives the unweighted Lambert, never the
        // lobe or its view-dependent weight.
        const float3 otherTerm = albedo * SdfReflectionIrradiance(scene, origin, normal, hitT);
        SurfaceCacheUpdate(cache, cachePos, normal, SurfaceCacheCameraPos(cache), cache.sdfLodBias,
                           sunLambert + localLambert, otherTerm, kSurfaceCacheWriterSdf);
        return sunShaded + otherTerm;
    }
    return sunShaded + albedo * SdfReflectionIrradiance(scene, origin, normal, hitT);
#else
    // The stage-3 expressions, with the local lights added last: `x + 0` leaves them bit for bit when the
    // term is absent (the record unbound, or `sdfLocalLights` 0).
    if (cellRead) {
        // DirectMode 1: the inline sun (the field's shadow trace) with the cell's `other` layer.
        return albedo * (scene.sunColor * (ndl * visibility * M_1_PI)) + cellOther + localLambert;
    }
    if (cellWrite) {
        const float3 sunTerm   = albedo * (scene.sunColor * (ndl * visibility * M_1_PI)) + localLambert;
        const float3 otherTerm = albedo * SdfReflectionIrradiance(scene, origin, normal, hitT);
        SurfaceCacheUpdate(cache, cachePos, normal, SurfaceCacheCameraPos(cache), cache.sdfLodBias,
                           sunTerm, otherTerm, kSurfaceCacheWriterSdf);
        return sunTerm + otherTerm;
    }
    return albedo * (scene.sunColor * (ndl * visibility * M_1_PI)
                   + SdfReflectionIrradiance(scene, origin, normal, hitT)) + localLambert;
#endif
}

/// The surface trace with its hit distance exposed: `hitT` >= 0 on a hit, -1 when the ray escaped,
/// -2 when it exhausted the budget. `TraceSdfSurfaceRadiance` wraps this so there is one trace.
float3 TraceSdfSurfaceRadianceIdentified(SdfReflectionScene scene, float3 origin, float3 direction,
                                        uint rayKind, float3 geometricNormal, out float hitT) {
    float t = TraceSdfRay(scene, origin, direction, scene.traceDistance, rayKind, geometricNormal);
    hitT = t;
    if (t >= 0.0) return ShadeSdfReflectionHit(scene, origin + direction * t, direction, t);
    if (t == -1.0 && scene.skySrv != 0xffffffffu) {
        TextureCube<float4> sky = ResourceDescriptorHeap[scene.skySrv];
        return sky.SampleLevel(UZ_SDF_REFLECTION_SAMPLER, float3(direction.x, direction.z, direction.y), 0).rgb * scene.skyMultiplier;
    }
    return 0.0;
}

float3 TraceSdfSurfaceRadiance(SdfReflectionScene scene, float3 origin, float3 direction,
                              uint rayKind, float3 geometricNormal) {
    float t;
    return TraceSdfSurfaceRadianceIdentified(scene, origin, direction, rayKind, geometricNormal, t);
}

float3 TraceSdfReflectionRadiance(SdfReflectionScene scene, float3 origin, float3 direction) {
    return TraceSdfSurfaceRadiance(scene, origin, direction, 1u, 0.0);
}

/// @ref Karis 2013 "Real Shading in Unreal Engine 4", prefiltered environment integral.
/// @constants Up to 16 GGX samples; 0.04 mirror cutoff; raster origin is preserved.
/// 0.999 switches the tangent basis away from its pole. Integer hash multipliers
/// 1664525, 1013904223, 747796405 and xor 0x9e3779b9 decorrelate pixel/frame rotations.
float3 GatherSdfReflections(SdfReflectionScene scene, float3 position, float3 normal,
                           float3 geometricNormal, float3 reflection, float roughness, uint2 pixel, uint frame, uint samples) {
    float3 origin;
    if (!ResolveSdfRayOrigin(scene, position, geometricNormal, origin)) return 0.0;
    if (roughness <= 0.04) return TraceSdfSurfaceRadiance(scene, origin, reflection, 1u, geometricNormal);
    float3 up = abs(reflection.z) < 0.999 ? float3(0,0,1) : float3(1,0,0);
    float3 tangent = normalize(cross(up, reflection));
    float3 bitangent = cross(reflection, tangent);
    uint count = clamp(samples, 1u, 16u);
    uint seed = pixel.x * 1664525u + pixel.y * 1013904223u + frame * 747796405u;
    float2 rotation = float2(RadicalInverseVdC(seed), RadicalInverseVdC(seed ^ 0x9e3779b9u));
    float3 radiance = 0.0;
    float totalWeight = 0.0;
    [loop] for (uint i = 0; i < count; ++i) {
        float3 halfTangent = ImportanceSampleGGX(frac(Hammersley(i, count) + rotation), roughness);
        float3 halfVector = tangent * halfTangent.x + bitangent * halfTangent.y + reflection * halfTangent.z;
        float3 direction = reflect(-reflection, halfVector);
        float weight = saturate(dot(reflection, direction));
        if (weight <= 0.0) continue;
        // A ray below the shading horizon reflects nothing, but its lobe weight
        // stays in the denominator. Dropping it (the previous behaviour)
        // renormalised the pixel over the surviving rays only: at grazing
        // angles on a normal-mapped wall three of four GGX rays fall below the
        // horizon, and the one survivor that lands on the sun-lit floor became
        // the pixel value with a 4x inflation — the white specks on Sponza's
        // shadowed walls. Immune to Karis weighting (one sample) and to more
        // rays (708 -> 600 isolated pixels at 16 rays); removed only with the
        // gather off. Counting the rejected weight is the energy-conserving
        // choice: the masked part of the lobe is dark, not "not there".
        if (dot(normal, direction) <= 0.0) { totalWeight += weight; continue; }
        float3 sample = TraceSdfSurfaceRadiance(scene, origin, direction, 1u, geometricNormal);
        // Karis HDR weight, the same estimator ssr_resolve_cs.hlsl uses. With
        // four GGX rays per pixel and no temporal pass on this path, one ray
        // that lands on a sun-lit surface dominated the plain mean and showed
        // as a white pixel; at grazing angles Fresnel turned whole walls into
        // sparkle. Dividing by the accumulated Karis weights keeps the result
        // in linear radiance (no inverse step), as documented in the SSR
        // resolve. A constant environment is unaffected (all weights equal).
        // @ref Karis 2014 "High Quality Temporal Supersampling" — 1/(1+luma)
        // This is a biased, variance-reducing estimator: it favours dark samples
        // and its strength depends on the absolute radiance scale (1 in
        // 1/(1+luma) is in scene-radiance units). It is a firefly mitigation,
        // not an energy-conserving mean: in the enclosed fixture room it keeps
        // 88 % of the plain mean's energy under a layered environment and agrees
        // within 1 % under a uniform one (scripts/rendering/test_sdf_reflection_energy.ps1,
        // followup-08 4.1). No exposure-relative or clamped weight was adopted:
        // the isolated pixels that reach the output are not reflection pixels
        // (flicker ledger H-68, also the re-test). r.GI.Reflections.HdrWeight=0
        // gives the plain mean.
        float karisW = scene.plainMean != 0u ? 1.0 : rcp(1.0 + dot(sample, float3(0.2126, 0.7152, 0.0722)));
        radiance += weight * karisW * sample;
        totalWeight += weight * karisW;
    }
    return totalWeight > 0.0 ? radiance / totalWeight : 0.0;
}

#endif
