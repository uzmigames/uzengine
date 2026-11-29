/// UzEngine Scene Renderer — Deferred lighting pass registration.
///
/// Selects between full deferred lighting, debug view mode, and GBuffer debug
/// visualization depending on the active debug flags.
///
/// Extracted from frame_lighting.cpp. All functions are private methods of
/// SceneRenderer, called by RegisterLightingPasses().

#include "scene_renderer.h"

// Umbrella headers
#include "renderer_core.h"
#include "passes.h"
#include "subsystems.h"
#include "components.h"

#include "render_graph_builder.h"
#include "render_graph_states.h"
#include "render_graph_resources.h"
#include "profiler.h"
#include "rhi.h"
#include "cvar.h"
#include "shader_manager.h"   // the UZ_RECT_LIGHTS lighting permutation (rect area lights)
#include "engine_shaders.h"
#include "raytracing/rt_manager.h"

#include <cstring>
#include <string>

/// Lighting decomposition debug view, read by deferred_lighting_ps.hlsl
/// through the lighting pass root constants (GBufferIndices).
static auto* cv_LightingDebug = UZ_CVAR_INT("r.Lighting.DebugMode", 0,
    "Lighting decomposition debug: 0=off 1=direct 2=indirect 3=GI irradiance 4=SSGI/SDF gather 5=AO 6=GI source map",
    0, 6);

namespace uz {

/// Classifies the current debug view mode as one of three dispatch strategies:
/// - kGBufferOnly: replace the lighting pass entirely (needs only GBuffer + PerFrame).
/// - kPostLighting: run lighting first, then overlay the debug view on top of HDR.
/// - kWireframeOverlay: run lighting normally, add wireframe overlay in the overlay pass.
/// - kNone: no debug mode active — run normal deferred lighting.
static bool IsGBufferOnlyMode(DebugViewMode m) {
    switch (m) {
        case DebugViewMode::Albedo:
        case DebugViewMode::WorldNormal:
        case DebugViewMode::Metallic:
        case DebugViewMode::Roughness:
        case DebugViewMode::AO:
        case DebugViewMode::Depth:
        case DebugViewMode::WorldPosition:
        case DebugViewMode::Unlit:
        case DebugViewMode::Tangent:
        case DebugViewMode::Faceted:
        case DebugViewMode::DetailLighting:
            return true;
        default:
            return false;
    }
}
static bool IsPostLightingMode(DebugViewMode m) {
    return m == DebugViewMode::Lighting
        || m == DebugViewMode::Shadows
        || m == DebugViewMode::LightingOnly
        || m == DebugViewMode::Reflections;
}

// ─────────────────────────────────────────────────────────────────────────────
// Light cull (block B.7)
// ─────────────────────────────────────────────────────────────────────────────
//
// One compute dispatch per frame (`cluster_assign_cs.hlsl`, one thread per cluster) writes, for every
// cluster of the view frustum, the indices of the point and spot lights whose range sphere touches
// it. The deferred lighting then evaluates those lights only (`r.Lights.Clustered`, default 1); the
// per-pixel loop over every light of the frame stays as the A/B control and as the fallback of a
// cluster that overflowed its slots. The list buffer is sized for the render resolution and grows
// with it. Its bindless indices travel in LightingCB, which the lighting pass binds already.

void SceneRenderer::RegisterLightCullPass(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    auto* lightingCB = reinterpret_cast<LightingCB*>(ctx.lightingAlloc.cpuPtr);
    if (!lightingCB || !ctx.bindless) return;
    if ((lightingCB->clusterFlags & kClusterFlag_Enabled) == 0u) return;   // per-pixel loop (r.Lights.Clustered 0)
    if (lightingCB->pointLightCount == 0 && lightingCB->spotLightCount == 0) return;   // nothing to cull: the loops are empty

    const uint32_t clusters = lightingCB->clusterTilesX * lightingCB->clusterTilesY * lightingCB->clusterSlices;
    const uint64_t neededBytes = static_cast<uint64_t>(clusters) * kClusterRecordUints * sizeof(uint32_t);
    if (clusters == 0) return;
    if (!m_clusterListBuffer.IsValid() || m_clusterListBytes < neededBytes) {
        if (m_clusterListBuffer.IsValid()) {
            m_device->DestroyBuffer(m_clusterListBuffer);
            m_clusterListBuffer = {};
        }
        RHIBufferDesc desc{};
        desc.sizeBytes = neededBytes;
        desc.stride    = sizeof(uint32_t);
        desc.usage     = RHIBufferUsage::StructuredBuffer | RHIBufferUsage::UnorderedAccess;
        desc.debugName = "LightClusterList";
        m_clusterListBuffer = m_device->CreateBuffer(desc);
        m_clusterListBytes  = m_clusterListBuffer.IsValid() ? neededBytes : 0;
        m_clusterListSrv    = m_clusterListBuffer.IsValid() ? m_device->GetBufferSRVIndex(m_clusterListBuffer) : UINT32_MAX;
        m_clusterListUav    = m_clusterListBuffer.IsValid() ? m_device->GetBufferUAVIndex(m_clusterListBuffer) : UINT32_MAX;
        UZ_LOG(Renderer, Info, "LightCull: cluster list {} clusters ({}x{}x{}) x {} uints = {} bytes (SRV={}, UAV={})",
               clusters, lightingCB->clusterTilesX, lightingCB->clusterTilesY, lightingCB->clusterSlices,
               kClusterRecordUints, neededBytes, m_clusterListSrv, m_clusterListUav);
    }
    const RHIPipelineHandle pipeline = ctx.pipelines->GetLightCull();
    if (!m_clusterListBuffer.IsValid() || !pipeline.IsValid()) return;   // the lighting keeps its per-pixel loop

    lightingCB->clusterListSrv = m_clusterListSrv;
    lightingCB->clusterListUav = m_clusterListUav;

    const CBAllocation perFrame = ctx.perFrameAlloc;
    const CBAllocation lighting = ctx.lightingAlloc;
    const auto clusterRes = rgBuilder.ImportTrackedBuffer("LightClusterList", m_clusterListBuffer);
    const uint32_t groups = (clusters + 63u) / 64u;
    rgBuilder.AddPass("LightCull", [=, this](rg::RgPassBuilder& pb) {
        pb.Write(clusterRes, RHIResourceState::UnorderedAccess);
        pb.SetExecutionCallback([=, this](IRHICommandList* cmd, const rg::RgPassResources& /*res*/) {
            cmd->SetPipeline(pipeline);
            cmd->SetRootCBV(kSlotPerFrame, perFrame.bufferHandle, perFrame.offsetBytes, perFrame.cpuPtr, sizeof(PerFrameCB));
            cmd->SetRootCBV(kSlotPerObject, lighting.bufferHandle, lighting.offsetBytes, lighting.cpuPtr, sizeof(LightingCB));
            cmd->Dispatch(groups, 1, 1);
        });
    });
}

RHIPipelineHandle SceneRenderer::EnsureRectLightLightingPipeline(bool cloudGroundShadows, bool shapedLights, bool areaShadows) {
    const int slot = (cloudGroundShadows ? 1 : 0) + (shapedLights ? 2 : 0) + (areaShadows ? 4 : 0);
    if (m_rectLightLightingPipeline[slot].IsValid()) return m_rectLightLightingPipeline[slot];
    if (m_rectLightPipelineFailed[slot]) return RHIPipelineHandle::Invalid();

    if (!m_rectLightFullscreenVS.IsValid()) {
        m_rectLightFullscreenVS = m_shaderMgr->CreateShader(EngineShader::FullscreenVS, RHIShaderStage::Vertex);
    }
    std::string defines = shapedLights
        ? (cloudGroundShadows ? "UZ_CLOUD_GROUND_SHADOWS=1;UZ_RECT_LIGHTS=1;UZ_SHAPED_LIGHTS=1"
                              : "UZ_RECT_LIGHTS=1;UZ_SHAPED_LIGHTS=1")
        : (cloudGroundShadows ? "UZ_CLOUD_GROUND_SHADOWS=1;UZ_RECT_LIGHTS=1" : "UZ_RECT_LIGHTS=1");
    if (areaShadows) defines += ";UZ_AREA_LIGHT_SHADOWS=1";
    m_rectLightLightingPS[slot] = m_shaderMgr->CreateShaderWithDefines(EngineShader::DeferredLightingPS,
        RHIShaderStage::Pixel, defines.c_str());
    if (!m_rectLightFullscreenVS.IsValid() || !m_rectLightLightingPS[slot].IsValid()) {
        UZ_LOG(Renderer, Error, "SceneRenderer: rect area light lighting permutation (cloud shadows={}) failed to compile; "
               "rect lights are skipped", cloudGroundShadows);
        m_rectLightPipelineFailed[slot] = true;
        return RHIPipelineHandle::Invalid();
    }
    // Same state as PipelineLibrary::GetLighting (and the cloud-shadow variant).
    RHIGraphicsPipelineDesc desc{};
    desc.vertexShader = m_rectLightFullscreenVS;
    desc.pixelShader  = m_rectLightLightingPS[slot];
    desc.topology     = RHIPrimitiveTopology::TriangleList;
    desc.rasterizer.cullMode      = RHICullMode::None;
    desc.depthStencil.depthEnable = false;
    desc.depthStencil.depthWrite  = false;
    desc.renderTargetCount        = 4;
    for (uint32_t i = 0; i < 4; ++i) desc.renderTargetFormats[i] = RHIFormat::RGBA16Float;
    desc.debugName = cloudGroundShadows ? "DeferredLighting_RectLights_CloudShadows" : "DeferredLighting_RectLights";
    m_rectLightLightingPipeline[slot] = m_device->CreateGraphicsPipeline(desc);
    if (!m_rectLightLightingPipeline[slot].IsValid()) {
        UZ_LOG(Renderer, Error, "SceneRenderer: failed to create the rect area light lighting pipeline (cloud shadows={})",
               cloudGroundShadows);
        m_rectLightPipelineFailed[slot] = true;
    } else {
        UZ_LOG(Renderer, Info, "SceneRenderer: created the rect area light lighting pipeline (cloud shadows={})",
               cloudGroundShadows);
    }
    return m_rectLightLightingPipeline[slot];
}

// r.Shadows.SoftPCSS.Denoise: the UZ_SHADOW_DENOISE permutation of whichever lighting shader the frame uses (stock,
// cloud ground shadows, rect lights with their shaped / area-shadow variants), built on first use; it reads the sun
// visibility the denoiser wrote (frame_lighting.cpp) instead of estimating it. The stock pipelines and their DXIL are
// untouched, so the CVar off renders what it rendered before.
RHIPipelineHandle SceneRenderer::EnsureSunShadowDenoiseLightingPipeline(bool cloudGroundShadows, bool rectLights,
                                                                        bool shapedLights, bool areaShadows,
                                                                        bool denoise, bool lightmap) {
    const int slot = (cloudGroundShadows ? 1 : 0) + (rectLights ? 2 : 0) + (shapedLights ? 4 : 0)
                   + (areaShadows ? 8 : 0) + (denoise ? 16 : 0) + (lightmap ? 32 : 0);
    if (m_sunShadowDenoiseLightingPipeline[slot].IsValid()) return m_sunShadowDenoiseLightingPipeline[slot];
    if (m_sunShadowDenoisePipelineFailed[slot]) return RHIPipelineHandle::Invalid();

    if (!m_rectLightFullscreenVS.IsValid()) {
        m_rectLightFullscreenVS = m_shaderMgr->CreateShader(EngineShader::FullscreenVS, RHIShaderStage::Vertex);
    }
    std::string defines;
    if (cloudGroundShadows) defines += "UZ_CLOUD_GROUND_SHADOWS=1;";
    if (rectLights) {
        defines += "UZ_RECT_LIGHTS=1;";
        if (shapedLights) defines += "UZ_SHAPED_LIGHTS=1;";
        if (areaShadows) defines += "UZ_AREA_LIGHT_SHADOWS=1;";
    }
    if (denoise) defines += "UZ_SHADOW_DENOISE=1;";
    if (lightmap) defines += "UZ_LIGHTMAP=1;";
    m_sunShadowDenoiseLightingPS[slot] = m_shaderMgr->CreateShaderWithDefines(
        lightmap ? EngineShader::LightmapDeferredLightingPS : EngineShader::DeferredLightingPS,
        RHIShaderStage::Pixel, defines.c_str());
    if (!m_rectLightFullscreenVS.IsValid() || !m_sunShadowDenoiseLightingPS[slot].IsValid()) {
        UZ_LOG(Renderer, Error, "SceneRenderer: lighting permutation '{}' failed to compile; r.Shadows.SoftPCSS.Denoise "
               "keeps the stock lighting", defines);
        m_sunShadowDenoisePipelineFailed[slot] = true;
        return RHIPipelineHandle::Invalid();
    }
    // Same state as PipelineLibrary::GetLighting (and EnsureRectLightLightingPipeline above).
    RHIGraphicsPipelineDesc desc{};
    desc.vertexShader = m_rectLightFullscreenVS;
    desc.pixelShader  = m_sunShadowDenoiseLightingPS[slot];
    desc.topology     = RHIPrimitiveTopology::TriangleList;
    desc.rasterizer.cullMode      = RHICullMode::None;
    desc.depthStencil.depthEnable = false;
    desc.depthStencil.depthWrite  = false;
    desc.renderTargetCount        = 4;
    for (uint32_t i = 0; i < 4; ++i) desc.renderTargetFormats[i] = RHIFormat::RGBA16Float;
    desc.debugName = "DeferredLighting_SunShadowDenoise";
    m_sunShadowDenoiseLightingPipeline[slot] = m_device->CreateGraphicsPipeline(desc);
    if (!m_sunShadowDenoiseLightingPipeline[slot].IsValid()) {
        UZ_LOG(Renderer, Error, "SceneRenderer: failed to create the lighting pipeline '{}'", defines);
        m_sunShadowDenoisePipelineFailed[slot] = true;
    } else {
        UZ_LOG(Renderer, Info, "SceneRenderer: created the lighting pipeline '{}'", defines);
    }
    return m_sunShadowDenoiseLightingPipeline[slot];
}

void SceneRenderer::RegisterDeferredLightingPass(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    // ── Deferred Lighting / Debug View / GBuffer Debug ──────────────────
    const bool debugActive = false; // Legacy GBufferDebug force-off — kept for safety

    const DebugViewMode dvm = m_debugViewMode;
    const bool debugViewActive = (dvm != DebugViewMode::Lit && dvm != DebugViewMode::LitWireframe);
    const bool gbufferOnly = debugViewActive && IsGBufferOnlyMode(dvm);
    const bool postLighting = debugViewActive && IsPostLightingMode(dvm);
    const bool needsLightingFirst = postLighting;

    // Helper to fill the common DebugViewPassDesc fields.
    auto makeDebugViewDesc = [&]() {
        DebugViewPassDesc dvDesc{};
        dvDesc.backbuffer        = ctx.hdrRes;
        dvDesc.albedoGBuffer     = ctx.albedoRes;
        dvDesc.normalGBuffer     = ctx.normalRes;
        dvDesc.depthGBuffer      = ctx.depthRes;
        dvDesc.positionGBuffer   = ctx.positionRes;
        dvDesc.perFrameAlloc     = ctx.perFrameAlloc;
        dvDesc.pipeline          = ctx.pipelines->GetDebugView();
        dvDesc.mode              = dvm;
        dvDesc.albedoSrvIndex    = m_gbuffer.albedoSRV;
        dvDesc.normalSrvIndex    = m_gbuffer.normalSRV;
        dvDesc.depthSrvIndex     = m_gbuffer.depthSRV;
        dvDesc.positionSrvIndex  = m_gbuffer.positionWSSRV;
        dvDesc.albedoTexture     = m_gbuffer.albedo;
        dvDesc.normalTexture     = m_gbuffer.normal;
        dvDesc.depthTexture      = m_gbuffer.depth;
        dvDesc.positionTexture   = m_gbuffer.positionWS;
        dvDesc.hdrSrvIndex       = m_hdrSceneColorSrv;
        dvDesc.ssrSrvIndex       = ctx.ssrActive ? m_ssrResolvedOutputSrv : UINT32_MAX;   // block B.5: never a stale SSR
        // Lighting split targets — what `lighting`, `shadows` and `lightingonly` show.
        dvDesc.directGBuffer     = ctx.debugDirectRes;
        dvDesc.indirectGBuffer   = ctx.debugIndirectRes;
        dvDesc.shadowGBuffer     = ctx.debugShadowRes;
        dvDesc.directSrvIndex    = m_debugDirectLightSrv;
        dvDesc.indirectSrvIndex  = m_debugIndirectLightSrv;
        dvDesc.shadowSrvIndex    = m_debugShadowMaskSrv;
        // GTAO for the `ao` view; UINT32_MAX falls back to the G-buffer alpha.
        dvDesc.gtaoSrvIndex      = (m_gtaoPass && m_gtaoPass->IsInitialized() && m_gtaoPass->IsEnabledCVar())
                                 ? m_gtaoPass->GetFilteredAOSrvIndex() : UINT32_MAX;
        dvDesc.bindless          = ctx.bindless;
        dvDesc.viewportWidth     = ctx.renderWidth;
        dvDesc.viewportHeight    = ctx.renderHeight;
        return dvDesc;
    };

    if (gbufferOnly) {
        // ── GBuffer-only debug view — replaces the lighting pass entirely ──
        auto dvDesc = makeDebugViewDesc();
        AddDebugViewPass(rgBuilder, dvDesc);
        return;
    }

    // ── Light cull (block B.7): the frame's local lights assigned to the clusters of the view ──
    // Registered before the lighting pass, which reads the list through LightingCB.
    RegisterLightCullPass(rgBuilder, ctx);

    if (!debugActive) {
        LightingPassDesc lightDesc{};
        auto* lightingCB = reinterpret_cast<LightingCB*>(ctx.lightingAlloc.cpuPtr);
        if (lightingCB && lightingCB->clusterListSrv != UINT32_MAX && m_clusterListBuffer.IsValid()) {
            lightDesc.clusterListResource = rgBuilder.ImportTrackedBuffer("LightClusterList", m_clusterListBuffer);
        }
        lightDesc.backbuffer          = ctx.hdrRes;
        lightDesc.albedoGBuffer       = ctx.albedoRes;
        lightDesc.normalGBuffer       = ctx.normalRes;
        lightDesc.depthGBuffer        = ctx.depthRes;
        lightDesc.positionGBuffer     = ctx.positionRes;
        lightDesc.emissiveGBuffer     = ctx.emissiveRes;
        lightDesc.brixDiffuseResource = ctx.brixDiffuseRes;
        lightDesc.brixSpecularResource = ctx.brixSpecularRes;
        lightDesc.perFrameAlloc       = ctx.perFrameAlloc;
        lightDesc.lightingAlloc       = ctx.lightingAlloc;
        lightDesc.pipeline            = ctx.pipelines->GetLighting();
        if (ctx.bindless && m_cloudPass && m_cloudPass->GetShadowCascadeCount() != 0) {
            lightDesc.pipeline = m_cloudPass->GetShadowLightingPipeline();
            lightDesc.cloudShadowBufferSrv = m_cloudPass->GetShadowBufferSrv();
            lightDesc.cloudShadowCascadeCount = m_cloudPass->GetShadowCascadeCount();
            for (uint32_t i = 0; i < lightDesc.cloudShadowCascadeCount; ++i)
                lightDesc.cloudShadowResources[i] = m_cloudPass->GetShadowResource(i);
        }
        // Rect area lights (phase3a 3.33.0): the UZ_RECT_LIGHTS permutation, only for frames that
        // carry one, so the stock pipeline (and its output) is untouched for every other scene.
        bool rectPermutation = false, rectShaped = false, rectAreaShadows = false;
        if (ctx.bindless && lightingCB && lightingCB->rectLightCount > 0
            && lightingCB->rectLightsSrv != UINT32_MAX && m_ltcLut.IsReady()) {
            const bool areaShadows = m_rtManager && m_rtManager->AreaLightShadowsAvailable();
            lightingCB->areaShadowTlasSrv = areaShadows ? m_rtManager->GetTLASSRVIndex() : UINT32_MAX;
            const RHIPipelineHandle rectPso =
                EnsureRectLightLightingPipeline(lightDesc.cloudShadowCascadeCount != 0,
                                                ctx.lightData.shapedLightCount > 0, areaShadows);
            if (rectPso.IsValid()) {
                lightDesc.pipeline = rectPso;
                rectPermutation = true;
                rectShaped = ctx.lightData.shapedLightCount > 0;
                rectAreaShadows = areaShadows;
            }
        }
        // r.Shadows.SoftPCSS.Denoise: the same permutation with UZ_SHADOW_DENOISE when the denoiser registered its
        // output for this frame (RegisterSunShadowDenoisePass); a failed build keeps the pipeline chosen above.
        if (ctx.bindless && (m_sunShadowDenoiseSrv != UINT32_MAX || ctx.lightmapMode != 0)) {
            const bool denoise = m_sunShadowDenoiseSrv != UINT32_MAX;
            const RHIPipelineHandle denoisePso = EnsureSunShadowDenoiseLightingPipeline(
                lightDesc.cloudShadowCascadeCount != 0, rectPermutation, rectShaped, rectAreaShadows,
                denoise, ctx.lightmapMode != 0);
            if (denoisePso.IsValid()) {
                lightDesc.pipeline          = denoisePso;
                lightDesc.sunShadowSrvIndex = m_sunShadowDenoiseSrv;
                if (ctx.lightmapMode != 0) {
                    lightDesc.lightmapResource = ctx.lightmapRes;
                    lightDesc.lightmapSrvIndex = m_gbuffer.lightmapSRV;
                    lightDesc.lightmapMode = ctx.lightmapMode;
                }
            }
        }
        lightDesc.albedoSrvIndex      = m_gbuffer.albedoSRV;
        lightDesc.normalSrvIndex      = m_gbuffer.normalSRV;
        lightDesc.depthSrvIndex       = m_gbuffer.depthSRV;
        lightDesc.positionSrvIndex    = m_gbuffer.positionWSSRV;
        lightDesc.emissiveSrvIndex    = m_gbuffer.emissiveSRV;
        // The env-MIS accumulation is the prefiltered-cubemap reflection path;
        // when the SDF trace supplies reflections it must stay out, or the
        // deferred pass adds a second specular term on top of the traced one.
        lightDesc.envMisSrvIndex      = (ctx.perFrame.sdfReflectionsEnabled == 0 && m_envMisEnabled
                                        && m_envMISPass && m_envMISPass->IsInitialized())
                                        ? m_envMISPass->GetAccumulatedSrv() : UINT32_MAX;
        lightDesc.iblPrefilteredSrvIndex = m_iblResult.prefilteredSrvIndex;
        lightDesc.iblIrradianceSrvIndex  = m_iblResult.irradianceSrvIndex;
        lightDesc.lightingDebugMode      = static_cast<uint32_t>(cv_LightingDebug->value);
        lightDesc.albedoTexture       = m_gbuffer.albedo;
        lightDesc.normalTexture       = m_gbuffer.normal;
        lightDesc.depthTextureForSrv  = m_gbuffer.depth;
        lightDesc.positionTexture     = m_gbuffer.positionWS;
        lightDesc.emissiveTexture     = m_gbuffer.emissive;
        lightDesc.shadowAlloc         = ctx.shadowAlloc;
        lightDesc.shadowAtlasResource = ctx.shadowAtlasRes;
        if (ctx.localShadowAtlasRes.IsValid()) {
            lightDesc.localShadowAtlasResource = ctx.localShadowAtlasRes;
        }
        lightDesc.shadowAtlasTexture  = m_shadowAtlas.GetTexture();
        // IBL texture handles for SM5 fallback path (t5-t7) — kept for
        // backward compat; the binder path reads from perFrameParams instead.
        if (m_iblBaker) {
            lightDesc.iblIrradiance   = m_iblBaker->GetIrradianceTexture();
            lightDesc.iblPrefiltered  = m_iblBaker->GetPrefilteredTexture();
            lightDesc.iblBrdfLut      = m_iblBaker->GetBRDFLutTexture();
        }
        // Transmittance LUT for SM5 fallback (t8) — aerial perspective
        if (m_transmittanceLut.IsValid() && m_transmittanceLutFilled) {
            lightDesc.transmittanceLutTexture = m_transmittanceLut;
        }
        // GTAO filtered AO texture for SM5 fallback (t9). See
        // frame_constants.cpp:555 — must gate on IsEnabledCVar().
        if (m_gtaoPass && m_gtaoPass->IsInitialized() && m_gtaoPass->IsEnabledCVar()) {
            lightDesc.gtaoTexture = m_gtaoPass->GetFilteredAOTexture();
        }
        // SSR temporal output for SM5 fallback (t11)
        if (ctx.ssrActive) {
            const uint32_t ssrWriteIdx = m_ssrHistoryIndex;
            if (m_ssrHistory[ssrWriteIdx].IsValid()) {
                lightDesc.ssrTexture = m_ssrHistory[ssrWriteIdx];
            } else if (m_ssrResolvedOutput.IsValid()) {
                lightDesc.ssrTexture = m_ssrResolvedOutput;
            }
        }
        // SSGI upsampled indirect diffuse for SM5 fallback (t12)
        if (m_ssgiRenderer.IsReady()) {
            lightDesc.ssgiTexture = m_ssgiRenderer.GetResultTexture();
        }
        lightDesc.apVolumeResource    = ctx.apVolumeRes;  // AP volume (read prev frame's data)
        // Debug MRT targets — lighting split visualization for --pass-dump
        lightDesc.debugDirectResource   = ctx.debugDirectRes;
        lightDesc.debugIndirectResource = ctx.debugIndirectRes;
        lightDesc.debugShadowResource   = ctx.debugShadowRes;
        lightDesc.debugDirectLight    = m_debugDirectLight;
        lightDesc.debugIndirectLight  = m_debugIndirectLight;
        lightDesc.debugShadowMask     = m_debugShadowMask;
        lightDesc.bindless            = ctx.bindless;
        lightDesc.viewportWidth       = ctx.renderWidth;
        lightDesc.viewportHeight      = ctx.renderHeight;
        // Binder path — ShaderParameterBinder uploads per-frame CB and
        // binds IBL textures via metadata. On SM5, BindResources calls
        // SetFragmentTexture for each texture member automatically.
        lightDesc.perFrameParams    = &ctx.perFrame;
        lightDesc.shadowDataParams  = &ctx.shadowDataParams;
        lightDesc.cbRingAllocator   = m_cbRing.get();

        lightDesc.reflectionResource = ctx.unifiedReflectionRes;
        AddLightingPass(rgBuilder, lightDesc);

        // ── Post-lighting debug view — overlays debug visualization on top of HDR ──
        // LightingOnly and Reflections need the filled HDR buffer, so they run AFTER
        // the lighting pass has written hdrRes, then overwrite it with the debug view.
        if (needsLightingFirst) {
            auto dvDesc = makeDebugViewDesc();
            // The debug view WRITES this same HDR resource, and clears it first, so it must not
            // also read it: `lightingonly` rendered black that way. The post-lighting modes now
            // read the lighting split targets (Lighting, Shadows, LightingOnly) or the SSR result
            // (Reflections), never their own output.
            // After debug view writes the HDR resource, the rest of the pipeline
            // (tonemap, TAA) reads it as before.  No extra transitions needed.
            AddDebugViewPass(rgBuilder, dvDesc);
        }
    } else {
        GBufferDebugPassDesc dbgDesc{};
        dbgDesc.backbuffer         = ctx.hdrRes;
        dbgDesc.albedoGBuffer      = ctx.albedoRes;
        dbgDesc.normalGBuffer      = ctx.normalRes;
        dbgDesc.depthGBuffer       = ctx.depthRes;
        dbgDesc.perFrameAlloc      = ctx.perFrameAlloc;

        struct DebugCBData { uint32_t mode; uint32_t pad[3]; };
        CBAllocation debugAlloc = m_cbRing->Allocate(sizeof(DebugCBData));
        DebugCBData debugCBData{static_cast<uint32_t>(m_debugMode), {0, 0, 0}};
        std::memcpy(debugAlloc.cpuPtr, &debugCBData, sizeof(DebugCBData));
        dbgDesc.debugAlloc         = debugAlloc;

        dbgDesc.pipeline           = ctx.pipelines->GetGBufferDebug();
        dbgDesc.mode               = m_debugMode;
        dbgDesc.albedoSrvIndex     = m_gbuffer.albedoSRV;
        dbgDesc.normalSrvIndex     = m_gbuffer.normalSRV;
        dbgDesc.depthSrvIndex      = m_gbuffer.depthSRV;
        dbgDesc.albedoTexture      = m_gbuffer.albedo;
        dbgDesc.normalTexture      = m_gbuffer.normal;
        dbgDesc.depthTextureForSrv = m_gbuffer.depth;
        dbgDesc.bindless           = ctx.bindless;
        dbgDesc.viewportWidth      = ctx.renderWidth;
        dbgDesc.viewportHeight     = ctx.renderHeight;
        AddGBufferDebugPass(rgBuilder, dbgDesc);
    }
}

} // namespace uz
