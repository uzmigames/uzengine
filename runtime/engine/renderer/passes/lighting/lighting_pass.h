/// UzEngine Deferred Lighting Pass
///
/// Registers a fullscreen lighting pass in the render graph that reads the
/// G-Buffer textures (albedo+AO, packed normal+metallic+roughness, depth) and
/// composites the final lit result into the backbuffer using a fullscreen
/// triangle (3 vertices from SV_VertexID, no vertex/index buffer).
///
/// # Render Graph Integration
/// The pass declares:
/// - Backbuffer as Write (RenderTarget state)
/// - Albedo G-Buffer as Read (ShaderResource state)
/// - Normal G-Buffer as Read (ShaderResource state)
/// - Depth G-Buffer as Read (ShaderResource state)
///
/// Barriers are scheduled automatically by the render graph compiler.
///
/// # Binding Model
/// - Per-frame CB (with invViewProj) bound at root param 1.
/// - Lighting CB (point light array) bound at root param 3.
/// - SM6.6 bindless: G-Buffer SRV indices pushed via root constants at slot 0.
/// - SM5 fallback: G-Buffer textures bound via SetFragmentTexture at t0-t2.

#pragma once

#include "constant_buffers.h"
#include "per_frame_params.h"
#include "shadow_data_params.h"
#include "render_graph_types.h"
#include "engine/rhi/rhi_types.h"

#include <cstdint>

namespace uz::rg {
class RgBuilder;
} // namespace uz::rg

namespace uz {

class CBRingAllocator;

// ─────────────────────────────────────────────────────────────────────────────
// LightingPassDesc — configuration for the deferred lighting pass
// ─────────────────────────────────────────────────────────────────────────────

/// Configuration for the deferred lighting pass.
///
/// All fields must be set before calling `AddLightingPass`. The pass does
/// not take ownership of any pointed-to objects — the caller must ensure
/// they remain valid until `RgBuilder::Execute()` completes.
///
/// # Thread Safety
/// NOT thread-safe. Must be populated from the render thread only.
struct LightingPassDesc {
    rg::RgResourceId backbuffer;        ///< Final lit output (write, RenderTarget state).
    rg::RgResourceId albedoGBuffer;     ///< Albedo G-Buffer input (read, ShaderResource state).
    rg::RgResourceId normalGBuffer;     ///< Normal G-Buffer input (read, ShaderResource state).
    rg::RgResourceId depthGBuffer;      ///< Depth G-Buffer input (read as SRV, not DSV).
    rg::RgResourceId positionGBuffer;   ///< World-space position G-Buffer input (read, ShaderResource state).
    rg::RgResourceId emissiveGBuffer;  ///< Emissive G-Buffer input (read, ShaderResource state, RGBA16Float).
    rg::RgResourceId brixDiffuseResource;
    rg::RgResourceId brixSpecularResource;
    rg::RgResourceId clusterListResource; ///< LightCull UAV producer -> lighting SRV consumer.
    rg::RgResourceId reflectionResource; ///< Opt-in reconstructed standalone RT signal.
    CBAllocation      perFrameAlloc;    ///< Per-frame CB with invViewProj filled (bound at b1).
    CBAllocation      lightingAlloc;    ///< LightingCB with point light data (bound at b2).
    RHIPipelineHandle pipeline;         ///< Lighting PSO (fullscreen triangle, no depth).
    uint32_t          albedoSrvIndex;    ///< SRV descriptor index for albedo G-Buffer (SM6.6 bindless).
    uint32_t          normalSrvIndex;    ///< SRV descriptor index for normal G-Buffer (SM6.6 bindless).
    uint32_t          depthSrvIndex;     ///< SRV descriptor index for depth G-Buffer (SM6.6 bindless).
    uint32_t          positionSrvIndex;  ///< SRV descriptor index for world-space position G-Buffer (SM6.6 bindless).
    uint32_t          emissiveSrvIndex;  ///< SRV descriptor index for emissive G-Buffer (SM6.6 bindless).
    uint32_t          envMisSrvIndex = UINT32_MAX; ///< SRV for env MIS accumulated specular (UINT32_MAX = disabled).
    uint32_t          iblPrefilteredSrvIndex = UINT32_MAX; ///< IBL prefiltered specular cubemap SRV (via root constants — immune to CB ring staleness).
    uint32_t          iblIrradianceSrvIndex  = UINT32_MAX; ///< IBL irradiance cubemap SRV (via root constants — immune to CB ring staleness).
    /// CVar r.Lighting.DebugMode — lighting decomposition view (0 = off; see
    /// deferred_lighting_ps.hlsl for the modes). A root constant because the
    /// PerFrameCB has no free bytes left; SM6.6 bindless path only.
    uint32_t          lightingDebugMode = 0;
    uint32_t          cloudShadowBufferSrv = UINT32_MAX;
    uint32_t          cloudShadowCascadeCount = 0;
    /// r.Shadows.SoftPCSS.Denoise: SRV of this frame's denoised sun visibility, read by the UZ_SHADOW_DENOISE
    /// permutation in `pipeline` (UINT32_MAX = the stock lighting, which estimates the visibility itself).
    uint32_t          sunShadowSrvIndex = UINT32_MAX;
    uint32_t          lightmapSrvIndex = UINT32_MAX;
    uint32_t          lightmapMode = 0;
    rg::RgResourceId  lightmapResource;
    rg::RgResourceId  cloudShadowResources[3]{};
    RHITextureHandle  albedoTexture;    ///< Physical albedo texture handle (SM5 fallback binding).
    RHITextureHandle  normalTexture;     ///< Physical normal texture handle (SM5 fallback binding).
    RHITextureHandle  depthTextureForSrv;///< Physical depth texture handle (SM5 fallback binding, read as SRV).
    RHITextureHandle  positionTexture;   ///< Physical world-space position texture handle (SM5 fallback, bound at t4).
    RHITextureHandle  emissiveTexture;  ///< Physical emissive texture handle (SM5 fallback, bound at t10).
    CBAllocation      shadowAlloc;      ///< ShadowDataCB allocation (bound at b4 via root param 3). Zero-init if no shadows.
    rg::RgResourceId  shadowAtlasResource; ///< Render graph shadow atlas (read, ShaderResource state for barrier scheduling).
    rg::RgResourceId  localShadowAtlasResource; ///< Local shadow atlas (read, ShaderResource). Invalid = not imported.
    RHITextureHandle  shadowAtlasTexture; ///< Physical shadow atlas texture handle (SM5 fallback, bound at t3).
    RHITextureHandle  iblIrradiance;    ///< IBL irradiance cubemap (SM5 fallback, bound at t5).
    RHITextureHandle  iblPrefiltered;   ///< IBL prefiltered specular cubemap (SM5 fallback, bound at t6).
    RHITextureHandle  iblBrdfLut;       ///< BRDF integration LUT (SM5 fallback, bound at t7).
    RHITextureHandle  transmittanceLutTexture; ///< Atmosphere transmittance LUT (SM5 fallback, bound at t8).
    RHITextureHandle  gtaoTexture;     ///< GTAO filtered AO texture (SM5 fallback, bound at t9).
    RHITextureHandle  ssrTexture;      ///< SSR temporal output (SM5 fallback, bound at t11).
    RHITextureHandle  ssgiTexture;     ///< SSGI upsampled indirect diffuse (SM5 fallback, bound at t12).
    rg::RgResourceId  apVolumeResource;///< Aerial perspective volume (read, SRV). Invalid = no AP dependency.

    // ── Debug MRT targets (lighting split visualization) ─────────────
    rg::RgResourceId  debugDirectResource;   ///< RT1 as a graph resource (write). Invalid = not imported.
    rg::RgResourceId  debugIndirectResource; ///< RT2 as a graph resource (write).
    rg::RgResourceId  debugShadowResource;   ///< RT3 as a graph resource (write).
    RHITextureHandle  debugDirectLight;  ///< RT1: direct lighting (Lo). Invalid = skip.
    RHITextureHandle  debugIndirectLight;///< RT2: indirect lighting (ambient). Invalid = skip.
    RHITextureHandle  debugShadowMask;   ///< RT3: shadow mask (R=shadow, G=AO). Invalid = skip.

    bool              bindless;         ///< True if SM6.6 bindless path is active.
    float             viewportWidth;    ///< Viewport width in pixels.
    float             viewportHeight;   ///< Viewport height in pixels.

    // ── Binder path (optional — set perFrameParams to enable) ─────────
    // When perFrameParams is non-null, the pass uses ShaderParameterBinder
    // to upload the CB and bind IBL textures automatically from metadata.
    // The manual perFrameAlloc and ibl* texture handles are ignored.

    const PerFrameParams*  perFrameParams   = nullptr; ///< If set, binder uploads this instead of perFrameAlloc.
    CBRingAllocator*       cbRingAllocator   = nullptr; ///< Required when perFrameParams is set.
    const ShadowDataParams* shadowDataParams = nullptr; ///< If set, binder uploads this instead of shadowAlloc.

};

/// Registers a deferred lighting pass in the render graph.
///
/// The pass reads the G-Buffer textures, binds per-frame and lighting
/// constant buffers, and draws a fullscreen triangle to composite the
/// final lit result into the backbuffer.
///
/// # Arguments
/// * `builder` — Render graph builder to register the pass with.
/// * `desc` — Pass configuration (resources, CB allocations, pipeline, etc.).
///   All referenced resources must have been created or imported in `builder`
///   before calling this function.
///
/// # Pass Execution
/// During execution the pass:
/// 1. Clears the backbuffer.
/// 2. Begins a render pass with one color attachment (no depth).
/// 3. Binds the pipeline, per-frame CB at b1, lighting CB at b3.
/// 4. For SM6.6: pushes G-Buffer SRV indices via root constants.
///    For SM5: binds G-Buffer textures at t0-t2 via SetFragmentTexture.
/// 5. Issues Draw(3) for the fullscreen triangle.
/// 6. Ends the render pass.
///
/// # Thread Safety
/// Must be called from the render thread during frame preparation (before `RgBuilder::Execute()`).
/// The callback captures state at call time and does not access `builder` after registration.
///
/// # Examples
/// ```cpp
/// LightingPassDesc desc{};
/// desc.backbuffer            = builder.ImportRenderTarget(backbufferTex);
/// desc.albedoGBuffer         = builder.ImportRenderTarget(albedoGBufTex);
/// desc.normalGBuffer         = builder.ImportRenderTarget(normalGBufTex);
/// desc.depthGBuffer          = builder.ImportDepthBuffer(depthGBufTex);
/// desc.perFrameAlloc         = perFrameCBAlloc;
/// desc.lightingAlloc         = lightingCBAlloc;
/// desc.pipeline              = lightingPSO;
/// desc.albedoSrvIndex        = 100;
/// desc.normalSrvIndex        = 101;
/// desc.depthSrvIndex         = 102;
/// desc.albedoTexture         = albedoGBufHandle;
/// desc.normalTexture         = normalGBufHandle;
/// desc.depthTextureForSrv    = depthGBufHandle;
/// desc.shadowAlloc           = shadowCBAlloc;
/// desc.bindless              = true;
/// desc.viewportWidth         = 1920.0f;
/// desc.viewportHeight        = 1080.0f;
/// AddLightingPass(builder, desc);
/// ```
void AddLightingPass(rg::RgBuilder& builder, const LightingPassDesc& desc);

} // namespace uz
