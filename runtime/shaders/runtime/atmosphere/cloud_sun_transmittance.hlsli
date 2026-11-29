/// Atmospheric transmittance from a cloud sample toward the atmospheric light.
///
/// @ref Hillaire 2020 "A Scalable and Production Ready Sky and Atmosphere Rendering Technique"
/// @ref UE5 VolumetricCloud.usf — bUsePerSampleAtmosphericLightTransmittance
///
/// Requires the CloudCB globals (g_transmittanceLutSrv, g_atmosphereBottomKm, g_atmosphereTopKm),
/// EXT_EPS and `linearSampler` to be declared before inclusion (cloud_raymarch_cs.hlsl and its
/// temporal-upscale twin). Same Bruneton parameterisation as transmittance_lut_cs.hlsl and
/// cloud_composite_ps.hlsl (CloudAtmosphereToBoundary).
#ifndef UZ_CLOUD_SUN_TRANSMITTANCE
#define UZ_CLOUD_SUN_TRANSMITTANCE

/// Transmittance of the atmosphere between `posKm` (planet-centred sky space, km) and the top of the
/// atmosphere toward `sunDir`; zero when the planet eclipses the sun at that point (the LUT only
/// encodes rays that reach space, so without the test a sun below the local horizon would keep the
/// horizon transmittance). One when no LUT is bound (HDRI sky, no SkyAtmosphere, or the CVar is off).
float3 CloudTransmittanceToSun(float3 posKm, float3 sunDir) {
#ifdef UZ_BINDLESS
    if (g_transmittanceLutSrv == 0xFFFFFFFF) return 1.0f;
    float r = length(posKm);
    float mu = dot(posKm, sunDir) / max(r, EXT_EPS);
    float bottom = g_atmosphereBottomKm;
    float top = g_atmosphereTopKm;
    // Planet shadow: the ray toward the sun intersects the ground sphere in front of the sample.
    if (mu < 0.0f && r * r * (mu * mu - 1.0f) + bottom * bottom >= 0.0f) return 0.0f;
    r = clamp(r, bottom, top);
    float H = sqrt(max(0.0f, top * top - bottom * bottom));
    float rho = sqrt(max(0.0f, r * r - bottom * bottom));
    float d = max(0.0f, -r * mu + sqrt(max(0.0f, r * r * (mu * mu - 1.0f) + top * top)));
    float2 uv = saturate(float2((d - (top - r)) / (rho + H - (top - r) + 1e-6f), rho / (H + 1e-6f)));
    Texture2D<float4> lut = ResourceDescriptorHeap[g_transmittanceLutSrv];
    // `linearSampler` (s3) is a WRAP sampler shared with the 3D cloud noise, so a bilinear
    // tap at uv.x->1 blends in texel 0 (the zenith transmittance) and paints a bright band
    // where the sun grazes the horizon. Clamp to texel centres so the filter never wraps --
    // this reproduces cloud_composite_ps.hlsl's clamp-sampler (s2) lookup on the same LUT.
    float2 lutSize;
    lut.GetDimensions(lutSize.x, lutSize.y);
    uv = clamp(uv, 0.5f / lutSize, 1.0f - 0.5f / lutSize);
    return lut.SampleLevel(linearSampler, uv, 0).rgb;
#else
    return 1.0f;
#endif
}
#endif
