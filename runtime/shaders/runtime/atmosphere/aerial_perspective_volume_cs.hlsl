/// UzEngine Aerial Perspective Volume — compute shader.
///
/// Fills a 32x32x16 RGBA16F 3D texture with the camera-to-slice aerial
/// perspective: RGB = inscattered luminance integrated from the camera to the
/// slice depth, A = mean transmittance over that same path. Each texel is
/// therefore the full integral the consumer applies in one sample
/// (`color = color * ap.a + ap.rgb`), not a per-slice segment.
///
/// One thread per screen column (XY); the thread walks the depth slices in
/// order and carries the running (inscatter, throughput) forward, so slice k
/// holds exactly the prefix integral over [camera, depth(k)] with the same
/// quadrature positions a per-slice march would use. This is the Z-prefix form
/// of Hillaire's RenderCameraAerialPerspectiveVolumeCS, which marches
/// camera->slice depth per slice.
///
/// @ref Hillaire 2020 "A Scalable and Production Ready Sky and Atmosphere
///      Rendering Technique" — Section 5.3 Aerial Perspective
/// @ref Bruneton & Neyret 2017 "Precomputed Atmospheric Scattering"
///
/// Dispatch: [4, 4, 1] thread groups of [8, 8, 1] = 32x32 columns; the Z
/// loop is inside the shader (depthSlices iterations).

#include "../common/constants.hlsli"

// ─── Root constants at b0 — atmosphere parameters (8 DWORDs) ───────────────
cbuffer AtmosphereParams : register(b0) {
    float rayleighBetaX;     ///< Rayleigh scattering R (km^-1).
    float rayleighBetaY;     ///< Rayleigh scattering G (km^-1).
    float rayleighBetaZ;     ///< Rayleigh scattering B (km^-1).
    float rayleighScaleH;    ///< Rayleigh scale height (km).
    float mieBeta;           ///< Mie scattering coefficient (km^-1).
    float mieScaleH;         ///< Mie scale height (km).
    float bottomRadiusKm;    ///< Planet surface radius (km).
    float topRadiusKm;       ///< Top of atmosphere radius (km).
};

// ─── APVolumeCB at b2 — per-dispatch parameters (256 bytes) ────────────────
cbuffer APVolumeCB : register(b2) {
    row_major float4x4 invViewProj;
    float4 cameraPosWorld;   ///< Camera world position (cm), w unused.
    float4 sunDirIntensity;  ///< Sun direction (xyz), legacy scalar intensity (w, unused — see sunColorRgb).
    float  mieAnisotropy;
    float  rayleighScale;    ///< Artistic Rayleigh multiplier.
    float  mieScale;         ///< Artistic Mie multiplier.
    uint   transmittanceLutIdx;
    uint   outputUavIdx;
    uint   depthSlices;
    float  totalDepthKm;
    uint   multiScatterLutIdx;   ///< Unused: no pass writes a multi-scatter LUT (ATM-05). Kept for layout.
    uint   scatteringLut3DIdx;
    float  muSMin;
    float2 _apPad0;
    float4 sunColorRgb;      ///< Sun illuminance RGB — the same `skySunColor` the sky pass integrates
                             ///< with (ATM-06), so haze and sky share one sun. w unused.
};

SamplerState linearSampler : register(s0);

// ─── Constants ─────────────────────────────────────────────────────────────

/// @ref Bruneton 2017 — Mie extinction/scattering ratio (1.11 for Earth)
/// @constants MieExtinctionScale = 1.11
static const float kMieExtinctionScale = 1.11f;

/// Number of ray-march steps per depth-slice span. The prefix accumulation
/// means slice k has integrated (k+1)*NUM_AP_STEPS samples from the camera.
/// @constants NUM_AP_STEPS = 8
static const int NUM_AP_STEPS = 8;

/// Volume XY resolution (matches the 32x32x16 texture and the [4,4,1] dispatch).
static const uint kVolumeXY = 32;

// ─── Atmosphere helpers (shared with sky_atmosphere_ps.hlsl) ───────────────

/// @ref Bruneton 2017 — transmittance LUT UV parameterization
void TransmittanceLutParamsToUv(float viewHeight, float viewZenithCos,
    float bR, float tR, out float2 uv)
{
    float H   = sqrt(max(0.0, tR * tR - bR * bR));
    float rho = sqrt(max(0.0, viewHeight * viewHeight - bR * bR));
    float disc = viewHeight * viewHeight * (viewZenithCos * viewZenithCos - 1.0)
               + tR * tR;
    float d = max(0.0, -viewHeight * viewZenithCos + sqrt(max(0.0, disc)));
    uv = float2(
        (d - (tR - viewHeight)) / (rho + H - (tR - viewHeight) + 1e-6),
        rho / (H + 1e-6)
    );
    uv = saturate(uv);
}

/// Sample the precomputed transmittance LUT for sun → sample point.
float3 SampleTransmittanceLut(float3 samplePos, float3 queryDir,
    float bR, float tR)
{
    float h = length(samplePos);
    float cosZ = dot(normalize(samplePos), queryDir);
    float2 uv;
    TransmittanceLutParamsToUv(h, cosZ, bR, tR, uv);
    if (transmittanceLutIdx != kSentinelSrvIndex) {
        Texture2D<float4> tLut = ResourceDescriptorHeap[transmittanceLutIdx];
        return tLut.SampleLevel(linearSampler, uv, 0).rgb;
    }
    return float3(1, 1, 1);
}

/// @ref Cornette-Shanks 1992 — Rayleigh phase function
/// @constants Rayleigh coefficient = 3 / (16 * PI)
float RayleighPhase(float cosTheta)
{
    return (3.0 / (16.0 * PI)) * (1.0 + cosTheta * cosTheta);
}

/// @ref Henyey-Greenstein 1941 — Mie phase function
/// @constants HG normalization = 1 / (4 * PI)
float MiePhaseHG(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = 1.0 + g2 - 2.0 * g * cosTheta;
    return (1.0 / (4.0 * PI)) * (1.0 - g2) / (denom * sqrt(denom));
}

/// Ray-sphere intersection (centered at origin).
/// Returns (tNear, tFar). Both negative = no hit.
float2 RaySphereIntersect(float3 origin, float3 dir, float radius)
{
    float b = dot(origin, dir);
    float c = dot(origin, origin) - radius * radius;
    float disc = b * b - c;
    if (disc < 0.0) return float2(-1, -1);
    float sq = sqrt(disc);
    return float2(-b - sq, -b + sq);
}

// ─── Depth slicing — quadratic distribution ────────────────────────────────

/// @ref Hillaire 2020 — non-linear depth distribution for the AP volume:
/// more slices near the camera where AP changes fastest. The consumer
/// (deferred_lighting_ps) inverts this with w = sqrt(depth / totalDepth).
/// @constants depthExponent = 2.0 (quadratic bias toward near)
float SliceToDepthKm(uint slice, uint totalSlices, float totalDepth)
{
    float t = float(slice + 0.5) / float(totalSlices);
    return totalDepth * t * t;
}

/// Luminance-weighted mean transmittance for the single alpha channel.
/// @ref Hillaire 2020 — grey transmittance is sufficient for AP compositing.
float MeanTransmittance(float3 T)
{
    return dot(T, float3(0.2126, 0.7152, 0.0722));
}

// ─── Main compute ──────────────────────────────────────────────────────────

[numthreads(8, 8, 1)]
void main(uint3 DTid : SV_DispatchThreadID)
{
    if (any(DTid.xy >= uint2(kVolumeXY, kVolumeXY))) return;

    RWTexture3D<float4> outTex = ResourceDescriptorHeap[outputUavIdx];

    // ── Screen UV from voxel XY ───────────────────────────────────────────
    float2 uv = (float2(DTid.xy) + 0.5) / float2(kVolumeXY, kVolumeXY);

    // ── Reconstruct view ray from UV (2-point unproject for stability) ────
    float2 ndc = uv * 2.0 - 1.0;
    ndc.y = -ndc.y;
    float4 pt0 = mul(float4(ndc, 0.25, 1.0), invViewProj);
    float4 pt1 = mul(float4(ndc, 0.75, 1.0), invViewProj);
    float3 rayDir = normalize(pt0.xyz / pt0.w - pt1.xyz / pt1.w);

    // ── Camera in atmosphere space (km, planet center at origin) ──────────
    float3 cameraSkyKm = cameraPosWorld.xyz * kKmPerCm
                       + float3(0, 0, bottomRadiusKm);

    // Snap camera above surface (5m minimum altitude)
    float distToCenter = length(cameraSkyKm);
    float minSafe = bottomRadiusKm + 0.005;
    if (distToCenter < minSafe)
        cameraSkyKm = cameraSkyKm * (minSafe / distToCenter);

    // ── Intersect atmosphere shell ────────────────────────────────────────
    float2 atmoHit = RaySphereIntersect(cameraSkyKm, rayDir, topRadiusKm);
    if (atmoHit.y < 0.0) {
        // Ray misses atmosphere entirely — no AP along the whole column.
        for (uint zMiss = 0; zMiss < depthSlices; ++zMiss)
            outTex[uint3(DTid.xy, zMiss)] = float4(0, 0, 0, 1);
        return;
    }

    // Camera-relative origin of the slice depths: the atmosphere entry point
    // when the camera is in space, the camera itself otherwise.
    float tAtmo  = max(atmoHit.x, 0.0);
    float tLimit = atmoHit.y;

    // Clip at planet surface: nothing scatters past the ground, the running
    // integral is held constant for the slices behind it.
    float2 groundHit = RaySphereIntersect(cameraSkyKm, rayDir, bottomRadiusKm);
    if (groundHit.x > 0.0) {
        tLimit = min(tLimit, groundHit.x);
    }

    // ── Scattering parameters ─────────────────────────────────────────────
    float3 sunDir   = normalize(sunDirIntensity.xyz);
    float3 sunRgb   = sunColorRgb.rgb;
    float  cosTheta = dot(rayDir, sunDir);
    float  phaseR   = RayleighPhase(cosTheta);
    float  phaseM   = MiePhaseHG(cosTheta, mieAnisotropy);

    float3 betaR = float3(rayleighBetaX, rayleighBetaY, rayleighBetaZ)
                 * rayleighScale;
    float  betaM = mieBeta * mieScale;

    // ── Prefix march — camera → each slice depth ──────────────────────────
    /// @ref Hillaire 2015 "Physically Based & Unified Volumetric Rendering
    ///      in Frostbite" — analytical integration within each step
    float3 inscattering = float3(0, 0, 0);
    float3 throughput   = float3(1, 1, 1);
    float  tPrev        = tAtmo;

    for (uint z = 0; z < depthSlices; ++z) {
        float tSlice = tAtmo + SliceToDepthKm(z, depthSlices, totalDepthKm);
        float tEnd   = min(tSlice, tLimit);

        if (tEnd > tPrev) {
            float stepLen = (tEnd - tPrev) / float(NUM_AP_STEPS);

            for (int i = 0; i < NUM_AP_STEPS; ++i) {
                float t = tPrev + (float(i) + 0.5) * stepLen;
                float3 sampleKm = cameraSkyKm + rayDir * t;
                float altKm = max(0.0, length(sampleKm) - bottomRadiusKm);

                // Density at sample point
                float densR = exp(-altKm / rayleighScaleH);
                float densM = exp(-altKm / mieScaleH);

                // Extinction
                float3 extR = float3(rayleighBetaX, rayleighBetaY, rayleighBetaZ) * densR;
                float3 extM = mieBeta * kMieExtinctionScale * densM;
                float3 ext  = extR + extM;

                // Step transmittance
                float3 T_step = exp(-ext * stepLen);

                // Sun transmittance from precomputed LUT
                float3 sunT = SampleTransmittanceLut(sampleKm, sunDir,
                                                      bottomRadiusKm, topRadiusKm);

                // In-scattering (Rayleigh + Mie, phase-weighted)
                float3 scatterR = betaR * densR * phaseR;
                float3 scatterM = betaM * densM * phaseM;
                float3 scatter = sunT * (scatterR + scatterM);

                // Frostbite analytical integration within each step
                // @ref Hillaire 2015 — S_int = (S - S * T_step) / ext
                float3 Sint = (scatter - scatter * T_step) / max(ext, 1e-6);
                inscattering += throughput * Sint * sunRgb;
                throughput *= T_step;
            }
            tPrev = tEnd;
        }

        // Slice z = integral over [camera, depth(z)].
        outTex[uint3(DTid.xy, z)] = float4(max(inscattering, 0.0),
                                           saturate(MeanTransmittance(throughput)));
    }
}
