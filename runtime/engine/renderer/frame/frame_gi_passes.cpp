/// UzEngine Scene Renderer — GI-related passes: SSGI, SDF GI (GDF composite +
/// radiance cache trace), SSR (trace + resolve + temporal), and SSGI prev-frame
/// color copy.
///
/// Extracted from frame_lighting.cpp. All functions are private methods of
/// SceneRenderer, called by RegisterLightingPasses().

// radiance cache readiness: see HasProducedResult() in radiance_cache.h
#include "scene_renderer.h"

// Umbrella headers
#include "renderer_core.h"
#include "passes.h"
#include "subsystems.h"
#include "components.h"

#include "camera.h"
#include "gi/ssgi_renderer.h"
#include "gi/mesh_sdf_baker.h"
#include "raytracing/rt_manager.h"
#include "passes/raytracing/rt_reflection_pass.h"
#include "../../../shaders/runtime/gi/surface_cache_contract.hlsli"
#include "gpu_mesh.h"
#include "world.h"
#include "render_graph_builder.h"
#include "render_graph_states.h"
#include "render_graph_resources.h"
#include "profiler.h"
#include "rhi.h"
#include "log.h"
#include "cvar.h"

// SSR per-pass CVars (idempotent registration — same CVar pointers as frame_lighting.cpp)
static auto* cv_SSRMaxRoughness    = UZ_CVAR_FLOAT("r.SSR.MaxRoughness", 0.35f, "SSR max roughness cutoff", 0.05f, 1.0f);
static auto* cv_SSRIntensity       = UZ_CVAR_FLOAT("r.SSR.Intensity", 1.0f, "SSR reflection intensity", 0.0f, 5.0f);
static auto* cv_GatherFreezeAfterFrame = UZ_CVAR_INT("r.GI.FinalGather.FreezeAfterFrame", -1,
    "Diagnostic (followup-12): from this absolute frame on, stop dispatching the final "
    "gather so its output texture holds its last converged contents while the deferred "
    "lighting pass keeps reading it. Unlike skipping UpdateProbes (which disables the GI "
    "path) or freezing the sampling seed (which reuses one noise pattern), this removes "
    "only the gather's per-frame variation. -1 = off.", -1, 100000);
static auto* cv_SSRTrace           = UZ_CVAR_FLOAT("r.SSR.Trace", 1.0f, "Enable SSR trace pass (0=skip)", 0.0f, 1.0f);
static auto* cv_SSRResolve         = UZ_CVAR_FLOAT("r.SSR.Resolve", 1.0f, "Enable SSR resolve pass (0=skip)", 0.0f, 1.0f);
static auto* cv_SSRTemporal        = UZ_CVAR_FLOAT("r.SSR.Temporal", 1.0f, "Enable SSR temporal pass (0=skip)", 0.0f, 1.0f);
static auto* cv_SSRSpatialDenoise  = UZ_CVAR_FLOAT("r.SSR.SpatialDenoise", 1.0f, "Enable SSR spatial denoise pass (0=skip)", 0.0f, 1.0f);
// r.SSR.Composite is registered where it is read (frame_postprocess.cpp); the copy that lived here was never
// read (block A.8 list, removed 2026-10-08).
static auto* cv_SSRNumSteps        = UZ_CVAR_INT("r.SSR.NumSteps", 16, "SSR ray march step count", 8, 64);
static auto* cv_SSRStartMip        = UZ_CVAR_FLOAT("r.SSR.StartMipLevel", 1.0f, "SSR initial HZB mip level", 0.f, 3.f);
static auto* cv_SSRSlopeTolerance  = UZ_CVAR_FLOAT("r.SSR.SlopeToleranceScale", 4.0f, "SSR slope tolerance scale", 1.f, 16.f);
// Hardware ray-traced reflections, stage 1. The on/off switch `r.RayTracing.Reflections` is
// registered in rt_manager.cpp (Phase B: default on where DXR is supported) and read through
// RTManager::ReflectionsAvailable(); the ray's reach is the pass's only parameter of its own.
static auto* cv_RTReflectionsMaxDistance = UZ_CVAR_FLOAT("r.RayTracing.Reflections.MaxDistance", 100000.0f,
    "Hardware ray-traced reflections (stage 1): mirror-ray TMax in cm", 100.0f, 1000000.0f);
// Stage 2, each opt-in; at the defaults the pass is the stage 1 pass (mirror rays, sun + sky at the
// hit, raw output after the SSR denoise).
static auto* cv_RTReflectionsMaxRoughness = UZ_CVAR_FLOAT("r.RayTracing.Reflections.MaxRoughness", 0.0f,
    "Hardware ray-traced reflections (stage 2): roughness cutoff of the ray-traced reflection and its "
    "blend-weight fade; 0 = the screen trace's r.SSR.MaxRoughness (the stage 1 range)", 0.0f, 1.0f);
static auto* cv_RTReflectionsGlossy = UZ_CVAR_BOOL("r.RayTracing.Reflections.Glossy", false,
    "Hardware ray-traced reflections (stage 2): GGX-VNDF sampled glossy ray for roughness above the "
    "mirror threshold (0.04) instead of the mirror vector");
// Phase B: on by default — the hit is then shaded as the SDF reflections shade theirs
// (ShadeSdfReflectionHit: sun + the probe irradiance), so the ray texels replacing them on the
// default render keep the probe term; without a radiance cache the term is zero either way.
static auto* cv_RTReflectionsIndirect = UZ_CVAR_BOOL("r.RayTracing.Reflections.Indirect", true,
    "Hardware ray-traced reflections (stage 2): add the radiance-cache probe irradiance at the hit "
    "(the diffuse bounce the reflected surface receives); default on since Phase B");
static auto* cv_RTReflectionsDenoise = UZ_CVAR_BOOL("r.RayTracing.Reflections.Denoise", false,
    "Hardware ray-traced reflections (stage 2): run the pass between SSR_Resolve and SSR_Temporal so "
    "the ray texels go through the SSR temporal accumulation + spatial denoise (0 = after them, raw)");
static auto* cv_RTReflectionsRough = UZ_CVAR_BOOL("r.RayTracing.Reflections.Rough", false,
    "Rough reflections stage 1: ray-traced glossy reflections at every roughness (cutoff 1, the "
    "glossy lobe, no roughness fade), each sample weighted by its VNDF throughput over the lighting's "
    "split-sum so rough surfaces receive the path tracer's specular energy; default off");
static auto* cv_UnifiedDenoiser = UZ_CVAR_BOOL("r.Denoiser.Unified", false,
    "Opt-in unified standalone RT reflection reconstruction (requires RT denoise; default off)");
static auto* cv_RoughReconstruct = UZ_CVAR_BOOL("r.RayTracing.Reflections.RoughReconstruct", true,
    "Reconstruct rough RT specular before scene-color TAA using lobe guides and estimator variance; default on");
// Motion-aware rough reconstruction (docs/analysis/lumen-radiance-cache-stability/09): the history is
// reprojected by the reflection's curvature-corrected virtual point instead of the surface motion vector,
// so the cap under camera motion follows the lobe's parallax instead of dropping to 4 frames (the white
// cloud on rough metals, the Sponza specular shimmer). A UZ_ROUGH_MOTION_AWARE=1 permutation; OFF is the
// prior pipeline. Default ON since the combined moving-camera validation with the SSR temporal fix below
// (docs/analysis/lumen-radiance-cache-stability/09 section 6 gates; evidence gi/reflection-flip).
static auto* cv_RoughMotionAware = UZ_CVAR_BOOL("r.RayTracing.Reflections.RoughReconstruct.MotionAware", true,
    "Rough reconstruction under camera motion: reproject the history by the curvature-corrected virtual "
    "reflected point, parallax-driven history cap, short-history firefly clamp, curvature-gated spatial "
    "support (0 = the prior surface reprojection with the 4-frame motion cap); default on");
static auto* cv_RoughMotionAwareFireflyK = UZ_CVAR_FLOAT("r.RayTracing.Reflections.RoughReconstruct.MotionAware.FireflyK", 8.f,
    "Motion-aware rough reconstruction: short-history firefly limit as a multiple of max(history luminance, "
    "3x3 median of the current neighbourhood); relaxes 2x per frame from half the short history", 1.f, 64.f);
static auto* cv_RoughMotionAwareShortHistory = UZ_CVAR_FLOAT("r.RayTracing.Reflections.RoughReconstruct.MotionAware.ShortHistory", 8.f,
    "Motion-aware rough reconstruction: history length (frames) below which the firefly limit is active", 0.f, 64.f);
static auto* cv_RoughMotionAwareParallaxPower = UZ_CVAR_FLOAT("r.RayTracing.Reflections.RoughReconstruct.MotionAware.ParallaxPower", 2.f,
    "Motion-aware rough reconstruction: exponent of the parallax-driven history cap, static cap x "
    "(1 - lobe rotation / lobe half angle)^power, floor 4", 0.5f, 8.f);
static auto* cv_RoughMotionAwareCurvatureGate = UZ_CVAR_BOOL("r.RayTracing.Reflections.RoughReconstruct.MotionAware.CurvatureGate", true,
    "Motion-aware rough reconstruction: keep the 25-tap spatial support inside the lobe's angular footprint "
    "on curved receivers (radius <= lobe half angle / (4 curvature world step))");
static auto* cv_RoughMotionAwareDebug = UZ_CVAR_INT("r.RayTracing.Reflections.RoughReconstruct.MotionAware.Debug", 0,
    "Diagnostic: the motion-aware reconstruction writes its decisions instead of the colour. 1 = (trusted "
    "virtual history, camera-only motion, accepted weight); 2 = (curvature x 100, lens image distance / 100 cm, "
    "lobe 1/t x 1000); 3 = (used - surface motion + 4 px, surface motion x + 8 px)", 0, 3);
// SSR temporal fix (the motion-aware lane's report section 7, doc 09 section 8.1): ssr_temporal_cs.hlsl read the
// pixel-space velocity as UV (no reprojection under motion), placed the virtual hit in front of the surface, drove
// its history cap by the blend weight instead of the roughness, and its 1.25-sigma 3x3 clip on 1-spp input held
// only 0.83-0.86x of the raw ray-texel energy once converged. A UZ_SSR_TEMPORAL_FIX=1 permutation corrects the
// four (the virtual hit is the thin-lens image of the motion-aware reconstruction, so a curved receiver's
// reflection reprojects too), plus a surface-distance disocclusion test, a sample count, a smoothed lens hit
// distance and a lighting-epoch reset, which a history that now reprojects needs; OFF is the prior pass.
// Default ON: validated against the raw ray texels static and under camera motion together with the
// motion-aware reconstruction above (evidence gi/reflection-flip); 0 restores the prior pass.
static auto* cv_SSRTemporalFix = UZ_CVAR_BOOL("r.RayTracing.Reflections.TemporalFix", true,
    "SSR / RT reflection temporal filter: velocity in pixels -> UV reprojection, thin-lens virtual hit behind the "
    "surface (receiver curvature from the g-buffer), g-buffer roughness history cap (4..32 frames, scaled by the "
    "lobe's parallax), variance clip widened by the texel's temporal variance so the converged energy matches the "
    "raw ray texels, surface-distance disocclusion, lighting-epoch reset (0 = the prior pass); default on");
static auto* cv_SSRTemporalFixClipFloor = UZ_CVAR_FLOAT("r.RayTracing.Reflections.TemporalFix.ClipFloor", 2.0f,
    "SSR temporal fix: the clip box grows by gamma x this x (temporal sigma / 3), the sampling noise of the 3x3 mean "
    "of the texel's own signal; 0 = today's box", 0.0f, 8.0f);
static auto* cv_SSRTemporalFixRoughnessFull = UZ_CVAR_FLOAT("r.RayTracing.Reflections.TemporalFix.RoughnessFull", 0.3f,
    "SSR temporal fix: roughness from which the history cap is the full 32 frames (4 at the mirror threshold)",
    0.04f, 1.0f);

/// Selects DXR ray-traced probe update over the SDF sphere-trace path.
/// Requires DXR 1.1 (`RayQuery<>`) and a built TLAS. When the device does not
/// support DXR or the TLAS is not yet ready, the runtime falls back to the
/// SDF radiance cache shader transparently. @ref Majercik 2019 "DDGI"
// r.RayTracing.GI is registered in rt_manager.cpp (read there); this file reads it through the registry
// (one registration per CVar, 2026-10-08).
static const uz::CVar* RayTracingGICVar() {
    static const uz::CVar* cvar = uz::CVarRegistry::Get().Find("r.RayTracing.GI");
    return cvar;
}

#include <algorithm>
#include <cfloat>
#include <cstring>

static auto* cv_RCFreezeAfter = UZ_CVAR_INT("r.GI.RadianceCache.FreezeAfterFrame", -1,
    "Diagnostic (followup-12/13): from this absolute frame index on, the radiance-cache probes "
    "stop updating and the last converged SH buffer is held. -1 (default) never freezes. The "
    "frame is a parameter because freezing from the first frame holds a state that never "
    "converged, which measures the warm-up instead of stale lighting.", -1, 100000);
// Block B.2 phase 4: how the radiance cache reacts to a regional field change. 1 = retrace every
// probe keeping the history except inside the change boxes; 0 = discard the whole history as a
// whole-window recompose does (A/B control).
static auto* cv_GdfRegionalRetrace = UZ_CVAR_BOOL("r.GI.GDF.RegionalRetrace", true, "Radiance cache on a regional distance-field change: 1 = retrace keeping the history outside the change boxes, 0 = discard the history (control)");
static auto* cv_GDFFreezeCentre = UZ_CVAR_BOOL("r.GI.GDF.FreezeCenter", false,
    "Diagnostic (followup-13): stops the global distance field clipmaps recentring. Valid only "
    "while the measured geometry stays inside the coverage the field already had.");
static auto* cv_GDFCentrePhase = UZ_CVAR_FLOAT("r.GI.GDF.CenterPhaseOffset", 0.f,
    "Diagnostic (followup-13): shifts the clipmap voxel snapping grid by this many centimetres, "
    "so the same camera path crosses clipmap boundaries at different frames. Separates a "
    "grid-boundary effect from a feature of the trajectory.", -1000.f, 1000.f);

namespace uz {

// Defined next to the lighting hash it extends (below RegisterSSRDenoisePasses, which reads it).
static uint64_t SsrTemporalFixEpoch(const FrameContext& ctx, const PerFrameCB& perFrame);

// r.GI.HitMaterial.WrapUv (docs/analysis/lumen-radiance-cache-stability/07-firstbounce-diffuse-decomposition): the pass's
// UZ_GI_HIT_UV_WRAP=1 permutation when the CVar is on and it compiled, else its default pipeline (the
// clamp-sampled hit albedo), logged once per variant. The gather selects its own variants (ssgi_renderer.cpp).
static RHIPipelineHandle GiHitUvWrapOrDefault(PipelineLibrary* pipelines, PipelineLibrary::GiHitUvWrapVariant variant,
                                              RHIPipelineHandle pipeline) {
    if (!pipeline.IsValid() || !SSGIRenderer::HitMaterialWrapUvEnabled()) return pipeline;
    const RHIPipelineHandle wrapped = pipelines->GetGiHitUvWrap(variant);
    if (wrapped.IsValid()) return wrapped;
    static bool logged[static_cast<size_t>(PipelineLibrary::GiHitUvWrapVariant::Count)] = {};
    if (!logged[static_cast<size_t>(variant)]) {
        logged[static_cast<size_t>(variant)] = true;
        UZ_LOG(Renderer, Warning, "r.GI.HitMaterial.WrapUv: the UZ_GI_HIT_UV_WRAP variant {} failed to compile; the pass runs its default pipeline (clamp-sampled hit albedo)",
               static_cast<int>(variant));
    }
    return pipeline;
}

// Shared diffuse gather follows GDF/RC updates and precedes lighting.
// World mode uses current surface rays; legacy SSGI also reduces previous HDR.
// Both reconstruct filtered E/pi for deferred lighting.

void SceneRenderer::RegisterSSGIPasses(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    if (!m_showFlags.Get(ShowFlag::SSGI) && ctx.perFrame.sdfDiffuseSamples == 0) return;
    // Diagnostic (followup-12): hold the gather's OUTPUT from this frame on. The dispatch is
    // skipped, so its texture keeps its last converged contents and the deferred lighting pass
    // goes on reading it — the lighting path stays active and only the gather's per-frame
    // variation is removed. This is the control that skipping UpdateProbes (which disabled the
    // path) and freezing the sampling seed (which reuses one noise pattern, H-19) both failed to
    // be. Costs nothing when off.
    if (cv_GatherFreezeAfterFrame->value >= 0
        && static_cast<int>(ctx.frameIndex) > cv_GatherFreezeAfterFrame->value) {
        return;
    }
    // Screen-space global illumination — traces against the depth buffer for indirect light.
    const bool ssgiActive = m_ssgiRenderer.IsReady()
                          && m_device->IsBindless()
                          && m_passInspector.IsPassEnabled("ssgi");
    if (!ssgiActive) return;

    const auto* dxrCvar = CVarRegistry::Get().Find("r.GI.FinalGather.DXR");
    const auto* restirCvar = CVarRegistry::Get().Find("r.GI.ReSTIR");
    const uint32_t requestedDxr = dxrCvar ? static_cast<uint32_t>(dxrCvar->value) : 0u;
    const bool dxrReady = m_rtManager && m_rtManager->IsReady();
    const uint32_t materialSrv = requestedDxr && dxrReady ? UpdateGIMaterialTable(ctx) : UINT32_MAX;
    // r.GI.HitMaterial.PerMesh (doc 08 section 4.3): the sibling roughness / metallic table built by the
    // same call; bound only by the UZ_GI_HIT_PERMESH gather permutations (SSGIRenderer decides).
    const uint32_t materialExtSrv = requestedDxr && dxrReady ? GetGIMaterialTableExtSrv() : UINT32_MAX;
    const uint32_t tlasSrv = dxrReady ? m_rtManager->GetTLASSRVIndex() : UINT32_MAX;
    const uint32_t dxrMode = SelectFinalGatherDxrMode(requestedDxr, ctx.perFrame.sdfDiffuseSamples != 0,
        restirCvar && restirCvar->value >= 1.0f, dxrReady,
        dxrReady ? m_rtManager->GetTLASInstanceCount() : 0u, tlasSrv, materialSrv);

    rgBuilder.AddPass("SSGI", [&, dxrMode, tlasSrv, materialSrv, materialExtSrv](rg::RgPassBuilder& pb) {
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.velocityRes, RHIResourceState::ShaderResource);

        pb.SetExecutionCallback([this, &ctx, dxrMode, tlasSrv, materialSrv, materialExtSrv](IRHICommandList* cmd, const rg::RgPassResources& /*res*/) {
            UZ_PROFILE_SCOPE("SSGI::Execute");

            SSGIRenderParams ssgiParams{};
            ssgiParams.cbRing          = m_cbRing.get();
            ssgiParams.pipelines       = ctx.pipelines;
            ssgiParams.depthSrvIndex   = m_gbuffer.depthSRV;
            ssgiParams.normalSrvIndex  = m_gbuffer.normalSRV;
            ssgiParams.velocitySrvIndex = m_gbuffer.velocitySRV;
            ssgiParams.depthTexture    = m_gbuffer.depth;
            ssgiParams.normalTexture   = m_gbuffer.normal;
            ssgiParams.velocityTexture = m_gbuffer.velocity;
            ssgiParams.hdrSceneColor   = m_hdrSceneColor;
            ssgiParams.hdrSceneColorSrv = m_hdrSceneColorSrv;
            ssgiParams.perFrameBuffer  = ctx.perFrameAlloc.bufferHandle;
            ssgiParams.perFrameOffset  = ctx.perFrameAlloc.offsetBytes;
            ssgiParams.perFrameCpuPtr  = ctx.perFrameAlloc.cpuPtr;
            ssgiParams.perFrameSize    = sizeof(PerFrameCB);
            // Diagnostic (followup-12): `r.GI.Reflections.FreezeSeed` also freezes the world
            // gather's sampling seed, otherwise "freeze the seed" would only cover the deferred
            // reflections and the gather would keep re-sampling every frame.
            ssgiParams.receiverFrameIndex = ctx.frameIndex;
            ssgiParams.frameIndex      = ctx.perFrame.timeParams.w >= 0.f
                                       ? static_cast<uint32_t>(ctx.perFrame.timeParams.w)
                                       : ctx.frameIndex;
            ssgiParams.worldGather = ctx.perFrame.sdfDiffuseSamples != 0;
            ssgiParams.gatherDxrMode = dxrMode;
            ssgiParams.gatherTlasSrv = tlasSrv;
            ssgiParams.gatherMaterialSrv = materialSrv;
            ssgiParams.gatherMaterialExtSrv = materialExtSrv;
            ssgiParams.resetHistory = !ctx.temporal.matrixValid;
            ssgiParams.sceneRevision = m_globalDistanceField.GetSceneRevision();
            ssgiParams.lightingGeneration = m_surfaceCache.GetLightingGeneration();
            ssgiParams.changedRegions = &m_globalDistanceField.GetChangedRegions();   // read at execution (block B.2)
            ssgiParams.renderWidth     = static_cast<uint32_t>(ctx.renderWidth);
            ssgiParams.renderHeight    = static_cast<uint32_t>(ctx.renderHeight);
            // Phase D stage 3: the surface radiance cache at the world gather's hits (the plain
            // gather and the ReSTIR GI passes alike), bound only when its resolve ran this frame and
            // an SDF consumer switch is on; the barriers order the resolve's and the feed's writes.
            ssgiParams.surfaceCacheParamsSrv = SurfaceRadianceCache::SdfConsumersUseRecord()
                ? m_surfaceCache.GetParamsSrv(ctx.frameIndex) : UINT32_MAX;
            if (ssgiParams.surfaceCacheParamsSrv != UINT32_MAX) m_surfaceCache.PrepareConsumer(cmd);

            m_ssgiRenderer.Render(cmd, ssgiParams);
        });
    });
}

// ── SDF GI: GDF Composite + Radiance Cache Trace ───────────────────────────
// Updates the global distance field from mesh SDFs, then traces radiance
// probes. The probe SH buffer SRV is written to PerFrameCB for the
// deferred lighting pass.

void SceneRenderer::RegisterSDFGIPasses(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    // GDF composite + radiance cache probe trace for software-raytraced GI.
    const bool sdfGiActive = m_sdfGiEnabled
                           && m_globalDistanceField.IsInitialized()
                           && m_radianceCache.IsInitialized()
                           && m_device->IsBindless()
                           && m_passInspector.IsPassEnabled("sdf_gi");
    if (ctx.frameIndex % 120 == 0) {
        UZ_LOG(Renderer, Debug, "SDF GI: frame={}, active={}, probesReady={}, probeSrv={}",
               ctx.frameIndex, sdfGiActive, m_radianceCache.HasProducedResult(),
               m_radianceCache.GetProbeSHBufferSrv());
    }
    if (!sdfGiActive) return;

    // ── Pass: GDF Composite ──────────────────────────────────────────
    // Composite distance and average diffuse reflectance from resolved scene draws.
    rgBuilder.AddPass("GDF_Composite", [&](rg::RgPassBuilder& pb) {
        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources& /*res*/) {
            UZ_PROFILE_SCOPE("GDF::Composite");

            auto gdfPipeline = ctx.pipelines->GetGdfComposite();
            if (!gdfPipeline.IsValid()) return;

            // Update clipmap centers to track camera
            Vec3 camPos = ctx.perFrame.cameraPos.xyz();
            m_globalDistanceField.SetDiagnosticCentreControls(cv_GDFFreezeCentre->value >= 0.5f,
                                                             cv_GDFCentrePhase->value);
            m_globalDistanceField.Update(camPos);
            {
                // Recentre events, logged with the frame index so temporal analyses can
                // align lighting steps with them (phase0 flicker sampling, 2026-09-09).
                // previousCenter = the clipmap centre seen on the previous frame (tracked every frame,
                // so the first logged event after loading reports the real previous centre).
                static Vec3 prevCenter[GlobalDistanceField::kNumClipmaps];
                static bool prevCenterValid = false;
                uint32_t dirtyMask = 0;
                for (uint32_t i = 0; i < GlobalDistanceField::kNumClipmaps; ++i)
                    if (m_globalDistanceField.GetClipmap(i).dirty) dirtyMask |= 1u << i;
                if (dirtyMask != 0 && m_globalDistanceField.GetSceneRevision() != 0) {
                    for (uint32_t i = 0; i < GlobalDistanceField::kNumClipmaps; ++i) {
                        if (!(dirtyMask & (1u << i))) continue;
                        const auto& c = m_globalDistanceField.GetClipmap(i);
                        const Vec3 pc = prevCenterValid ? prevCenter[i] : c.center;
                        const bool moved = pc.x != c.center.x || pc.y != c.center.y || pc.z != c.center.z;
                        UZ_LOG(Renderer, Info, "GI recentre: frame={} gdfClipmap={} reason={} previousCenter=({},{},{}) newCenter=({},{},{}) camera=({},{},{})",
                               ctx.frameIndex, i, moved ? "recentre" : (prevCenterValid ? "revoxelise" : "initial"),
                               pc.x, pc.y, pc.z, c.center.x, c.center.y, c.center.z, camPos.x, camPos.y, camPos.z);
                    }
                }
                for (uint32_t i = 0; i < GlobalDistanceField::kNumClipmaps; ++i) prevCenter[i] = m_globalDistanceField.GetClipmap(i).center;
                prevCenterValid = true;
            }

            // The draw list contains the full scene before frustum culling and
            // resolves streamed material textures and instance parameters.
            std::vector<MeshSDF> meshSDFs;
            std::vector<Mat4> meshTransforms;

            for (const auto& draw : ctx.drawList.GetCommands()) {
                if (!IsGIOccluder(draw) || draw.meshId >= m_meshes.size()) continue;
                const GPUMesh& gpuMesh = m_meshes[draw.meshId];
                if (!gpuMesh.HasSDF()) continue;

                MeshSDF sdfCopy = gpuMesh.sdf;
                sdfCopy.albedoSrv = draw.albedoSrvIndex;
                sdfCopy.metallicSrv = (draw.materialFlags & 0x4u) != 0
                    ? draw.aoSrvIndex : draw.metallicSrvIndex;
                sdfCopy.baseColorTint[0] = draw.baseColorTintR;
                sdfCopy.baseColorTint[1] = draw.baseColorTintG;
                sdfCopy.baseColorTint[2] = draw.baseColorTintB;
                sdfCopy.metallicMultiplier = draw.metallicMultiplier;
                sdfCopy.materialFlags = draw.materialFlags;
                sdfCopy.instanceKey   = draw.entityId;
                Mat4 worldMat = draw.worldMatrix;
                Mat4 inv = worldMat.Inverse();
                sdfCopy.invTransform[0]  = inv.m._11;
                sdfCopy.invTransform[1]  = inv.m._21;
                sdfCopy.invTransform[2]  = inv.m._31;
                sdfCopy.invTransform[3]  = inv.m._41;
                sdfCopy.invTransform[4]  = inv.m._12;
                sdfCopy.invTransform[5]  = inv.m._22;
                sdfCopy.invTransform[6]  = inv.m._32;
                sdfCopy.invTransform[7]  = inv.m._42;
                sdfCopy.invTransform[8]  = inv.m._13;
                sdfCopy.invTransform[9]  = inv.m._23;
                sdfCopy.invTransform[10] = inv.m._33;
                sdfCopy.invTransform[11] = inv.m._43;

                meshSDFs.push_back(sdfCopy);
                meshTransforms.push_back(worldMat);
            }

            const auto sdfCount = static_cast<uint32_t>(meshSDFs.size());
            const uint64_t previousRevision = m_globalDistanceField.GetSceneRevision();
            m_globalDistanceField.CompositeFromMeshSDFs(
                cmd,
                sdfCount > 0 ? meshSDFs.data() : nullptr,
                sdfCount > 0 ? meshTransforms.data() : nullptr,
                sdfCount,
                gdfPipeline,
                m_cbRing.get(),
                ctx.perFrameAlloc.bufferHandle,
                ctx.perFrameAlloc.offsetBytes,
                ctx.perFrameAlloc.cpuPtr,
                sizeof(PerFrameCB));
            // (Phase D stage 3: the surface cache resolve is registered right after this pass, so
            // the change boxes above reach it before the probe writers read the cells.)
            if (m_globalDistanceField.GetSceneRevision() != previousRevision) {
                m_radianceCache.InvalidateHistory();      // whole windows rewritten: the history is gone
            } else if (!m_globalDistanceField.GetChangedRegions().empty()) {
                // Only the neighbourhood of changed instances was recomposed (block B.2): retrace
                // every probe but keep the history, as a recentre does.
                const auto& regions = m_globalDistanceField.GetChangedRegions();
                std::vector<RadianceCache::FieldRegion> boxes;
                boxes.reserve(regions.size());
                for (const auto& r : regions) boxes.push_back({r.lo, r.hi});
                if (cv_GdfRegionalRetrace->value != 0.0f) {
                    m_radianceCache.RetraceKeepingHistory(boxes.data(), boxes.size());
                } else {
                    m_radianceCache.InvalidateHistory();
                }
                UZ_LOG(Renderer, Info, "GDF regional recompose: frame={} regions={} first=({},{},{})-({},{},{})",
                       ctx.frameIndex, regions.size(), regions[0].lo.x, regions[0].lo.y, regions[0].lo.z,
                       regions[0].hi.x, regions[0].hi.y, regions[0].hi.z);
            }
        });
    });

    // ── Pass: Radiance Cache Trace (SDF) and DDGI Probe Update (DXR) ───
    // The SDF path always runs (writes to the L2 SH probe buffer sampled
    // by the existing `_rcEnabled` block in deferred lighting). When
    // `r.RayTracing.GI` is enabled and a TLAS is ready, the DDGI atlas
    // writer also runs and updates the octahedral irradiance + depth
    // atlases used by the Chebyshev sampler in deferred lighting.
    // @ref Majercik 2019 "DDGI" — atlases + Chebyshev visibility
    const bool visibleSeeds = RadianceCache::ClassificationMode() == 3
        && CVarRegistry::Get().GetBool("r.GI.RadianceCache.ReachVisibleSeeds", false)
        && !m_meshes.empty();
    // Phase D stage 3: the surface cache resolve between the composite (its change boxes) and the
    // probe writers (the SH writer reads the cells, the DDGI trace reads and writes them); the
    // exact-material table for the DDGI trace and the feed, refreshed while the cache is on.
    RegisterSurfaceCacheResolvePass(rgBuilder, ctx);
    const bool surfaceCacheFrame = m_surfaceCacheResolveFrame == ctx.frameIndex;
    const uint32_t surfaceCacheMaterialTableSrv = surfaceCacheFrame ? UpdateGIMaterialTable(ctx) : UINT32_MAX;
    rgBuilder.AddPass("RadianceCache_Trace", [&, surfaceCacheFrame, surfaceCacheMaterialTableSrv](rg::RgPassBuilder& pb) {
        // Mode 3's visible-surface seeds read the G-buffer world position (r.GI.RadianceCache.ReachVisibleSeeds).
        // Do not bind stale/unwritten positions when the G-buffer pass has no geometry.
        if (visibleSeeds) pb.Read(ctx.positionRes, RHIResourceState::ShaderResource);
        pb.SetExecutionCallback([this, &ctx, visibleSeeds, surfaceCacheFrame, surfaceCacheMaterialTableSrv](IRHICommandList* cmd, const rg::RgPassResources& res) {
            UZ_PROFILE_SCOPE("RadianceCache::Trace");
            // Phase D stage 3: the record the resolve published this frame (sentinel: no cache, or
            // the stage-3 switches off), with the barriers that order its writes before these reads.
            const uint32_t probeCacheSrv = (surfaceCacheFrame && SurfaceRadianceCache::SdfConsumersUseRecord())
                ? m_surfaceCache.GetParamsSrv(ctx.frameIndex) : UINT32_MAX;
            const uint32_t ddgiCacheSrv = (surfaceCacheFrame && SurfaceRadianceCache::DdgiConsumerBound())
                ? m_surfaceCache.GetParamsSrv(ctx.frameIndex) : UINT32_MAX;
            if (probeCacheSrv != UINT32_MAX || ddgiCacheSrv != UINT32_MAX) m_surfaceCache.PrepareConsumer(cmd);

            // Always run the SDF SH path so the existing deferred lighting
            // SH sample stays populated regardless of DXR availability.
            // Stage-1 stability (docs/analysis/lumen-radiance-cache-stability): the UZ_RC_STABILITY
            // variant only when one of its CVars is on; the default pipeline is the unchanged trace,
            // and a variant that failed to compile falls back to it. r.GI.FinalGather.HitSpecular
            // (doc 06 section 6.4) adds the UZ_GI_HIT_SPECULAR variants, alone or combined with the
            // stability one; a missing combined variant falls back to the stability variant (the
            // stage-2 state records must stay maintained), logged once so a run that silently lost
            // the cache term is visible.
            auto rcPipeline = ctx.pipelines->GetRadianceCacheTrace();
            {
                const bool stability = RadianceCache::StabilityEnabled();
                const bool hitSpecular = SSGIRenderer::HitSpecularEnabled();
                RHIPipelineHandle variant = RHIPipelineHandle::Invalid();
                if (stability && hitSpecular) variant = ctx.pipelines->GetRadianceCacheTraceStabilityHitSpecular();
                else if (hitSpecular)         variant = ctx.pipelines->GetRadianceCacheTraceHitSpecular();
                if (hitSpecular && !variant.IsValid()) {
                    static bool loggedHitSpecularFallback = false;
                    if (!loggedHitSpecularFallback) {
                        loggedHitSpecularFallback = true;
                        UZ_LOG(Renderer, Warning, "Radiance cache trace: the HitSpecular variant (stability={}) failed to compile; the probe writer runs without the hit-vertex sun lobe", stability);
                    }
                }
                if (!variant.IsValid() && stability) variant = ctx.pipelines->GetRadianceCacheTraceStability();
                if (variant.IsValid()) rcPipeline = variant;
            }
            if (ctx.frameIndex % 120 == 0) {
                UZ_LOG(Renderer, Debug, "SDF GI trace: frame={}, pipelineValid={}",
                       ctx.frameIndex, rcPipeline.IsValid());
            }
            if (rcPipeline.IsValid()) {
                Vec3 camPos = ctx.perFrame.cameraPos.xyz();
                // r.GI.RadianceCache.FitScene: the grid is placed against the union world AABB of this
                // frame's GI occluders (the distance field / TLAS membership, the mesh bounds through the
                // draw's transform). Off = no bounds, and Update() keeps the camera-centred placement.
                if (RadianceCache::FitSceneEnabled()) {
                    Vec3 sceneMin(FLT_MAX, FLT_MAX, FLT_MAX);
                    Vec3 sceneMax(-FLT_MAX, -FLT_MAX, -FLT_MAX);
                    for (const auto& draw : ctx.drawList.GetCommands()) {
                        if (!IsGIOccluder(draw) || draw.meshId >= m_meshes.size()) continue;
                        const GPUMesh& mesh = m_meshes[draw.meshId];
                        for (uint32_t corner = 0; corner < 8; ++corner) {
                            const Vec3 p = draw.worldMatrix.TransformPoint(Vec3(
                                (corner & 1) ? mesh.boundsMax.x : mesh.boundsMin.x,
                                (corner & 2) ? mesh.boundsMax.y : mesh.boundsMin.y,
                                (corner & 4) ? mesh.boundsMax.z : mesh.boundsMin.z));
                            sceneMin.x = std::min(sceneMin.x, p.x);
                            sceneMin.y = std::min(sceneMin.y, p.y);
                            sceneMin.z = std::min(sceneMin.z, p.z);
                            sceneMax.x = std::max(sceneMax.x, p.x);
                            sceneMax.y = std::max(sceneMax.y, p.y);
                            sceneMax.z = std::max(sceneMax.z, p.z);
                        }
                    }
                    if (sceneMin.x <= sceneMax.x) m_radianceCache.SetSceneBounds(sceneMin, sceneMax);
                    else                          m_radianceCache.ClearSceneBounds();
                } else {
                    m_radianceCache.ClearSceneBounds();
                }
                m_radianceCache.Update(camPos);
                if (m_radianceCache.IsDirty() && m_radianceCache.HasProducedResult()) {
                    const Vec3 o = m_radianceCache.GetGridOrigin();
                    const Vec3 c = m_radianceCache.GetCompletedGridOrigin();
                    const int32_t* sh = m_radianceCache.GetPendingHistoryShift();
                    const bool recentred = sh[0] != 0 || sh[1] != 0 || sh[2] != 0;
                    UZ_LOG(Renderer, Info, "GI recentre: frame={} radianceCache reason={} shiftProbes=({},{},{}) previousOrigin=({},{},{}) newOrigin=({},{},{})",
                           ctx.frameIndex, recentred ? (m_radianceCache.IsHistoryInvalid() ? "recentre+invalidate" : "recentre")
                                                     : (m_radianceCache.IsHistoryInvalid() ? "invalidate" : "retrace"),
                           sh[0], sh[1], sh[2], c.x, c.y, c.z, o.x, o.y, o.z);
                }
                m_radianceCache.SetFrozen(cv_RCFreezeAfter->value >= 0.f
                                          && ctx.frameIndex >= static_cast<uint32_t>(cv_RCFreezeAfter->value));
                // The probe side classifier is only built when the candidate classification is on
                // (r.GI.RadianceCache.ProbeClassification, followup-01); the current rule needs nothing.
                // Mode 3 (reachability from the camera) replaces the classifier with its own passes.
                const uint32_t classificationMode = RadianceCache::ClassificationMode();
                const RHIPipelineHandle sidePipeline = classificationMode == 3 ? ctx.pipelines->GetProbeReach()
                    : classificationMode != 0 ? ctx.pipelines->GetProbeSide() : RHIPipelineHandle::Invalid();
                const uint32_t positionSrv = visibleSeeds
                    ? m_device->GetTextureSRVIndex(res.GetTexture(ctx.positionRes)) : UINT32_MAX;
                m_radianceCache.SetVisibleSeedSource(positionSrv,
                    visibleSeeds ? ctx.renderWidth : 0u, visibleSeeds ? ctx.renderHeight : 0u);
                // Stage-2 visibility (r.GI.RadianceCache.Visibility): the UZ_RC_DEPTH DDGI depth pass and
                // the DDGI border fill on the cache's own depth atlas; invalid handles = no visibility.
                const bool rcVisibility = RadianceCache::VisibilityEnabled();
                const RHIPipelineHandle rcDepthPipeline = rcVisibility
                    ? ctx.pipelines->GetRadianceCacheDepthMoments() : RHIPipelineHandle::Invalid();
                const RHIPipelineHandle rcBorderPipeline = rcVisibility
                    ? ctx.pipelines->GetDdgiBorderFill() : RHIPipelineHandle::Invalid();
                m_radianceCache.UpdateProbes(
                    cmd, m_globalDistanceField, rcPipeline,
                    m_cbRing.get(),
                    ctx.perFrameAlloc.bufferHandle,
                    ctx.perFrameAlloc.offsetBytes,
                    ctx.perFrameAlloc.cpuPtr,
                    sizeof(PerFrameCB),
                    ctx.frameIndex,
                    sidePipeline,
                    probeCacheSrv,
                    rcDepthPipeline,
                    rcBorderPipeline);
            }

            // DDGI atlas writer — only when DXR is ON (master switch `r.RayTracing`
            // AND `r.RayTracing.GI`), the TLAS actually holds instances and the
            // system is initialised. `IsReady()` alone was not enough: with the
            // master switch off RTManager::BeginFrame never rebuilds the TLAS, so
            // the writer ran against an EMPTY TLAS — every RayQuery missed and the
            // probes were filled with pure sky (the "brighter DXR path" of
            // followup-01; caught by scripts/rendering/test_gi_energy_gpu.ps1, skyFraction 1.0).
            const bool rtGiOn = m_rtManager && m_rtManager->IsGIEnabled();
            const uint32_t tlasInstances = m_rtManager ? m_rtManager->GetTLASInstanceCount() : 0u;
            const bool wantDdgi = rtGiOn && tlasInstances > 0u && m_ddgiSystem.IsInitialized();
            const uz::CVar* rayTracingGI = RayTracingGICVar();
            if (rayTracingGI && rayTracingGI->value && !wantDdgi && !m_ddgiSkipLogged) {
                m_ddgiSkipLogged = true;
                UZ_LOG(Renderer, Warning,
                       "DDGI: r.RayTracing.GI=1 but the writer is skipped (r.RayTracing master switch on={}, TLAS instances={}, ddgi initialised={}); deferred lighting stays on the SDF radiance cache",
                       m_rtManager && m_rtManager->IsEnabled(), tlasInstances, m_ddgiSystem.IsInitialized());
            }
            if (wantDdgi) {
                auto ddgiPipeline   = ctx.pipelines->GetDdgiProbeUpdate();
                // block B.6; invalid = per-texel trace. The trace is the only DDGI writer that reads the
                // material table (the per-texel fallback traces with the sentinel), so it alone is permuted
                // for r.GI.HitMaterial.WrapUv.
                auto tracePipeline  = GiHitUvWrapOrDefault(ctx.pipelines, PipelineLibrary::GiHitUvWrapVariant::DdgiProbeTrace,
                                                           ctx.pipelines->GetDdgiProbeTrace());
                auto borderPipeline = ctx.pipelines->GetDdgiBorderFill();
                if (ddgiPipeline.IsValid() && borderPipeline.IsValid()) {
                    const uint32_t tlasSrv = m_rtManager->GetTLASSRVIndex();

                    // VFX emissive feed — `GatherAndUploadVfxEmissiveSamples`
                    // runs earlier in the frame (after the simulation tick)
                    // and stages the top-N most-emissive samples into the
                    // bindless StructuredBuffer. When the `r.VFX.DDGIInjection`
                    // CVar is off the gather path calls `Reset()` which forces
                    // `GetSampleCount() == 0`, so passing the values verbatim
                    // here naturally disables the in-shader accumulation
                    // without an extra branch on the C++ side.
                    const uint32_t vfxSrv =
                        m_vfxDDGIEmissiveFeed.IsInitialized()
                            ? m_vfxDDGIEmissiveFeed.GetBufferSrvIndex()
                            : UINT32_MAX;
                    const uint32_t vfxCount =
                        m_vfxDDGIEmissiveFeed.IsInitialized()
                            ? m_vfxDDGIEmissiveFeed.GetSampleCount()
                            : 0u;

                    if (ddgiCacheSrv != UINT32_MAX) m_surfaceCache.PrepareConsumer(cmd);   // after the SH writer's reads
                    m_ddgiSystem.DispatchUpdate(
                        cmd, ddgiPipeline, tracePipeline, borderPipeline, tlasSrv,
                        m_cbRing.get(), ctx.frameIndex,
                        &m_globalDistanceField, ctx.perFrameAlloc.cpuPtr,
                        vfxSrv, vfxCount,
                        ddgiCacheSrv, surfaceCacheMaterialTableSrv);
                }
            }
        });
    });
    // Phase D stage 3: the feed trace fills the SDF consumers' cells from the probe grid the SH
    // writer just traced (its completed buffer is the hit's indirect term).
    RegisterSurfaceCacheFeedPass(rgBuilder, ctx, surfaceCacheMaterialTableSrv);
}

// ── Brixelizer GI (AMD FidelityFX sparse SDF voxel GI) ─────────────────────
// Dispatches Brixelizer SDF bake + BrixelizerGI probe-based GI.
// Produces two RGBA16F textures: diffuseGI and specularGI.
// The SRV indices are written to PerFrameCB in frame_constants.cpp.

void SceneRenderer::RegisterBrixelizerGIPasses(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    if (!CVarRegistry::Get().GetBool("r.BrixelizerGI", false)) return;
    if (!m_brixelizerGI || !m_brixelizerGI->IsInitialized()) return;
    if (!m_passInspector.IsPassEnabled("brixelizer_gi")) return;
    // Diagnostic gate — file-scope `cv_BrixDispatch` lives in
    // `brixelizer_gi_pass.cpp`. Reach the same value via the global CVar
    // registry so a CLI `--cvar r.BrixelizerGI.Dispatch=0` override is
    // honoured here even though the C++ pointer lives in another TU.
    if (!uz::CVarRegistry::Get().GetBool("r.BrixelizerGI.Dispatch", true)) return;

    ctx.brixDiffuseRes = rgBuilder.ImportTrackedTexture("Brixelizer_Diffuse", m_brixelizerGI->GetDiffuseGITexture());
    ctx.brixSpecularRes = rgBuilder.ImportTrackedTexture("Brixelizer_Specular", m_brixelizerGI->GetSpecularGITexture());
    rgBuilder.AddPass("BrixelizerGI", [&](rg::RgPassBuilder& pb) {
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.velocityRes, RHIResourceState::ShaderResource);
        pb.Write(ctx.brixDiffuseRes, RHIResourceState::UnorderedAccess);
        pb.Write(ctx.brixSpecularRes, RHIResourceState::UnorderedAccess);
        // HDR scene color is read by the BrixelizerGI dispatch as
        // `prevLitOutput` (temporal GI history). Without declaring this
        // dependency, the render graph leaves the HDR target in whatever
        // state the previous pass left it (UAV in many configurations),
        // and the FFX backend's internal barrier diverges from the
        // RG-tracked state. The resulting tonemap then samples a
        // misbarriered HDR target and reads zero — the screen turns black
        // even though the GBuffer + lighting wrote correct values.
        pb.Read(ctx.hdrRes, RHIResourceState::ShaderResource);

        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources& /*res*/) {
            UZ_PROFILE_SCOPE("BrixelizerGI::Execute");

            // Register geometry from the draw list for SDF voxelization.
            // Pass the renderer-owned mesh array so the pass can extract
            // vertex/index buffers and AABBs by `meshId`.
            m_brixelizerGI->RegisterGeometry(
                ctx.drawList.GetCommands(),
                m_meshes.data(),
                static_cast<uint32_t>(m_meshes.size()));

            // Execute SDF bake + GI dispatch
            const auto& camera = m_cameraManager->GetActiveCamera();
            m_brixelizerGI->Execute(
                cmd,
                camera.GetView().data(),
                camera.GetProjection().data(),
                camera.GetView().data(),
                camera.GetProjection().data(),
                ctx.perFrame.cameraPos.x,
                ctx.perFrame.cameraPos.y,
                ctx.perFrame.cameraPos.z,
                ctx.frameIndex,
                m_gbuffer.depth,
                m_gbuffer.normal,
                m_gbuffer.velocity,
                m_skyCubemap,
                m_hdrSceneColor);
        });
    });
}

// ── SSR Compute Passes (after GBuffer + depth prepass + HiZ, before lighting)
// Two compute passes:
//   1. SSR_Trace:   Hi-Z ray march → trace output (rgb=hit color, a=confidence)
//   2. SSR_Resolve: Fresnel weight + roughness fade → resolved SSR for lighting
//
// The lighting pass blends SSR with IBL specular via ssrSrvIndex in PerFrameCB.

void SceneRenderer::RegisterSSRPasses(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    if (!m_showFlags.Get(ShowFlag::SSR)) return;
    // Screen-space reflections: Hi-Z ray march + Fresnel-weighted resolve.
    // Gate: skip if SSR not active OR if we don't have a prev-frame color copy yet.
    // On frame 0, m_ssrHasPrevColor is false — SSR starts on frame 1+.
    // @ref UE5 ScreenSpaceReflections.cpp — reads PrevViewInfo.TemporalAAHistory
    if (!ctx.ssrActive || !m_ssrHasPrevColor) return;

    // ── SSR Tile Classification ─────────────────────────────────────────
    // @ref AMD FidelityFX SSSR — classify tiles, compact ray list, prepare indirect args.
    // Skips tiles where all pixels have roughness >= MaxRoughness.
    rgBuilder.AddPass("SSR_TileClassify", [&](rg::RgPassBuilder& pb) {
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);

        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("SSR::TileClassify");

            auto classifyPSO = ctx.pipelines->GetSsrTileClassify();
            if (!classifyPSO.IsValid()) return;

            // Counter was reset to 0 by last frame's PrepareIndirect pass.
            // Transition counter buffer to UAV for the classify shader.
            {
                m_rgStates->Transition(cmd, m_ssrRayCounterArgs, RHIResourceState::UnorderedAccess);
            }

            cmd->SetPipeline(classifyPSO);

            const float ssrMaxRoughness = std::max(0.05f, cv_SSRMaxRoughness->value);

            struct SsrClassifyConstants {
                uint32_t normalSrvIdx, depthSrvIdx, rayListUavIdx, counterArgsUavIdx;
                uint32_t outputWidth, outputHeight;
                float roughnessThreshold;
                uint32_t pad7;
            };

            SsrClassifyConstants rc{};
            rc.normalSrvIdx       = m_gbuffer.normalSRV;
            rc.depthSrvIdx        = m_gbuffer.depthSRV;
            rc.rayListUavIdx      = m_ssrRayListUav;
            rc.counterArgsUavIdx  = m_ssrRayCounterArgsUav;
            rc.outputWidth        = m_renderWidth;
            rc.outputHeight       = m_renderHeight;
            rc.roughnessThreshold = ssrMaxRoughness;

            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 8);

            const uint32_t groupsX = (m_renderWidth + 7) / 8;
            const uint32_t groupsY = (m_renderHeight + 7) / 8;
            cmd->Dispatch(groupsX, groupsY, 1);

            // UAV barrier on ray list + counter before prepare indirect reads them
            {
                m_rgStates->UavBarrier(cmd, m_ssrRayCounterArgs);
            }
        });
    });

    // ── SSR Prepare Indirect Args ───────────────────────────────────────
    rgBuilder.AddPass("SSR_PrepareIndirect", [&](rg::RgPassBuilder& pb) {
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);   // block B.5: keeps it after the tile classify
        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("SSR::PrepareIndirect");

            auto preparePSO = ctx.pipelines->GetSsrPrepareIndirect();
            if (!preparePSO.IsValid()) return;

            cmd->SetPipeline(preparePSO);

            struct SsrPrepareConstants {
                uint32_t counterArgsUavIdx;
            };
            SsrPrepareConstants prc{};
            prc.counterArgsUavIdx = m_ssrRayCounterArgsUav;
            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&prc), 1);

            cmd->Dispatch(1, 1, 1);

            // Transition counter/args buffer to IndirectArgument state for DispatchIndirect
            {
                m_rgStates->Transition(cmd, m_ssrRayCounterArgs, RHIResourceState::IndirectArgument);
            }
        });
    });

    // ── SSR Trace (now with indirect dispatch) ──────────────────────────
    rgBuilder.AddPass("SSR_Trace", [&](rg::RgPassBuilder& pb) {
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);

        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("SSR::Trace");

            auto ssrTracePSO = ctx.pipelines->GetSsrTrace();
            if (!ssrTracePSO.IsValid() || cv_SSRTrace->value < 0.5f) return;

            // Transition both trace output and hit distance to UAV
            {
                m_rgStates->Transition(cmd, m_ssrTraceOutput, RHIResourceState::UnorderedAccess);
                m_rgStates->Transition(cmd, m_ssrHitDistance, RHIResourceState::UnorderedAccess);
            }

            cmd->SetPipeline(ssrTracePSO);

            struct SsrTraceConstants {
                uint32_t depthSrvIdx, normalSrvIdx, hizSrvIdx, sceneColorSrvIdx;
                uint32_t outputWidth, outputHeight;
                float intensity, roughnessMaskScale;
                uint32_t hitDistUavIdx, hizMip0SrvIdx, hizMip1SrvIdx, hizMipCount;
                float exposureCorrection;
                uint32_t numSteps;
                float startMipLevel, slopeToleranceScale;
            };

            // Read SSR MaxRoughness from CVar (avoid hardcoded constant)
            const float ssrMaxRoughness = std::max(0.05f, cv_SSRMaxRoughness->value);

            SsrTraceConstants rc{};
            rc.depthSrvIdx      = m_gbuffer.depthSRV;
            rc.normalSrvIdx     = m_gbuffer.normalSRV;
            // Full-res depth for binary refinement (phase 3)
            rc.hizSrvIdx        = m_gbuffer.depthSRV;
            // Use previous frame's HDR copy — breaks SSR feedback loop (UE5 pattern)
            rc.sceneColorSrvIdx = m_ssrPrevSceneColorSrv;
            rc.outputWidth      = m_renderWidth;
            rc.outputHeight     = m_renderHeight;
            rc.intensity        = cv_SSRIntensity->value;
            rc.roughnessMaskScale = -2.0f / ssrMaxRoughness;
            rc.hitDistUavIdx    = m_ssrHitDistanceUav;
            // Hi-Z mip SRV indices for hierarchical march
            rc.hizMip0SrvIdx    = (m_hizMipCount >= 1) ? m_hizMipLevels[0].srvIndex : UINT32_MAX;
            rc.hizMip1SrvIdx    = (m_hizMipCount >= 2) ? m_hizMipLevels[1].srvIndex : UINT32_MAX;
            rc.hizMipCount      = m_hizMipCount;
            // The previous scene colour is linear HDR, not pre-exposed.
            rc.exposureCorrection = 1.0f;
            rc.numSteps           = static_cast<uint32_t>(cv_SSRNumSteps->value);
            rc.startMipLevel      = cv_SSRStartMip->value;
            rc.slopeToleranceScale = cv_SSRSlopeTolerance->value;

            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 16);
            cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle,
                            ctx.perFrameAlloc.offsetBytes, ctx.perFrameAlloc.cpuPtr,
                            sizeof(PerFrameCB));
            cmd->SetDescriptorTable(4, m_ssrTraceOutputUav);

            const uint32_t groupsX = (m_renderWidth + 7) / 8;
            const uint32_t groupsY = (m_renderHeight + 7) / 8;
            cmd->Dispatch(groupsX, groupsY, 1);

            // Transition both back to SRV
            {
                m_rgStates->Transition(cmd, m_ssrTraceOutput, RHIResourceState::ShaderResource);
                m_rgStates->Transition(cmd, m_ssrHitDistance, RHIResourceState::ShaderResource);
            }
        });
    });

    rgBuilder.AddPass("SSR_Resolve", [&](rg::RgPassBuilder& pb) {
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);

        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("SSR::Resolve");

            auto ssrResolvePSO = ctx.pipelines->GetSsrResolve();
            if (!ssrResolvePSO.IsValid() || cv_SSRResolve->value < 0.5f) return;

            {
                m_rgStates->Transition(cmd, m_ssrResolvedOutput, RHIResourceState::UnorderedAccess);
            }

            cmd->SetPipeline(ssrResolvePSO);

            struct SsrResolveConstants {
                uint32_t ssrTraceSrvIdx, normalSrvIdx, depthSrvIdx, reserved;
                uint32_t outputWidth, outputHeight;
                float intensity, roughnessMaskScale;
            };

            SsrResolveConstants rc{};
            rc.ssrTraceSrvIdx   = m_ssrTraceOutputSrv;
            rc.normalSrvIdx     = m_gbuffer.normalSRV;
            rc.depthSrvIdx      = m_gbuffer.depthSRV;
            rc.outputWidth      = m_renderWidth;
            rc.outputHeight     = m_renderHeight;
            rc.intensity        = cv_SSRIntensity->value;
            rc.roughnessMaskScale = -2.0f / std::max(0.05f, cv_SSRMaxRoughness->value);

            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 8);
            cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle,
                            ctx.perFrameAlloc.offsetBytes, ctx.perFrameAlloc.cpuPtr,
                            sizeof(PerFrameCB));
            cmd->SetDescriptorTable(4, m_ssrResolvedOutputUav);

            const uint32_t groupsX = (m_renderWidth + 7) / 8;
            const uint32_t groupsY = (m_renderHeight + 7) / 8;
            cmd->Dispatch(groupsX, groupsY, 1);

            {
                m_rgStates->Transition(cmd, m_ssrResolvedOutput, RHIResourceState::ShaderResource);
            }
        });
    });

    // Stage 2 denoise route (`r.RayTracing.Reflections.Denoise`): the ray texels are written into the
    // resolved buffer here, before the temporal pass reads it as this frame's input, so they are
    // accumulated and filtered with the screen-trace texels. Registered only when that route is on.
    RegisterRTReflectionPass(rgBuilder, ctx, /*beforeDenoise=*/true);

    RegisterSSRDenoisePasses(rgBuilder, ctx);
}

// ── SSR temporal accumulation + spatial bilateral denoise ──────────────────────────────────
// The tail of the SSR chain over the resolved buffer (temporal -> history, spatial -> resolved),
// and (stage 3) the denoiser of the ray-traced reflections when the screen trace is off: the ray
// pass writes the resolved buffer and the hit distance, and these two passes run over them.

void SceneRenderer::RegisterSSRDenoisePasses(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    // SSR Temporal accumulation — virtual hit reprojection + YCoCg variance clip.
    // @ref AMD FidelityFX SSSR — temporal pass uses hit distance for virtual reprojection.
    {
        const uint32_t ssrWriteIdx = m_ssrHistoryIndex;
        const uint32_t ssrReadIdx  = 1 - m_ssrHistoryIndex;
        const bool ssrFirstFrame = !ctx.temporal.matrixValid
                                 || !m_ssrHistory[ssrReadIdx].IsValid();
        // r.RayTracing.Reflections.TemporalFix: the corrected permutation and its moments / lens guide pairs (created
        // on first use). While off nothing else changes on this path but the size of the b2 block below.
        const bool ssrTemporalFix = cv_SSRTemporalFix->value > 0.5f && ctx.bindless
                                 && EnsureSsrTemporalFixResources();

        rgBuilder.AddPass("SSR_Temporal", [&, ssrWriteIdx, ssrReadIdx, ssrFirstFrame, ssrTemporalFix](rg::RgPassBuilder& pb) {
            // Block B.5: the depth read was undeclared, so the graph (which orders passes only through
            // the resources they declare) scheduled this pass right after the velocity pass, before the
            // trace and the resolve; it read last frame's resolved texture, the denoise then read its
            // stale history and wrote zeros that it read back the next frame: no reflection ever reached
            // the lighting while the denoise was on.
            pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
            pb.Read(ctx.velocityRes, RHIResourceState::ShaderResource);

            pb.SetExecutionCallback([this, &ctx, ssrWriteIdx, ssrReadIdx, ssrFirstFrame, ssrTemporalFix](IRHICommandList* cmd, const rg::RgPassResources&) {
                UZ_PROFILE_SCOPE("SSR::Temporal");

                auto ssrTemporalPSO = ctx.pipelines->GetSsrTemporal();
                if (!ssrTemporalPSO.IsValid() || cv_SSRTemporal->value < 0.5f) return;
                // The fix's permutation, or the default pipeline if it failed to compile (logged once).
                const RHIPipelineHandle fixPSO = ssrTemporalFix ? ctx.pipelines->GetSsrTemporalFix()
                                                                : RHIPipelineHandle::Invalid();
                const bool fix = fixPSO.IsValid();

                {
                    m_rgStates->Transition(cmd, m_ssrHistory[ssrWriteIdx], RHIResourceState::UnorderedAccess);
                    m_rgStates->Transition(cmd, m_ssrHistory[ssrReadIdx], RHIResourceState::ShaderResource);
                    if (fix) {
                        m_rgStates->Transition(cmd, m_ssrMoments[ssrWriteIdx], RHIResourceState::UnorderedAccess);
                        m_rgStates->Transition(cmd, m_ssrMoments[ssrReadIdx], RHIResourceState::ShaderResource);
                        m_rgStates->Transition(cmd, m_ssrLens[ssrWriteIdx], RHIResourceState::UnorderedAccess);
                        m_rgStates->Transition(cmd, m_ssrLens[ssrReadIdx], RHIResourceState::ShaderResource);
                    }
                }

                cmd->SetPipeline(fix ? fixPSO : ssrTemporalPSO);

                struct SsrTemporalConstants {
                    uint32_t currentSsrSrvIdx, historySsrSrvIdx, velocitySrvIdx, depthSrvIdx;
                    uint32_t outputWidth, outputHeight, firstFrame, hitDistSrvIdx;
                };

                SsrTemporalConstants rc{};
                rc.currentSsrSrvIdx = m_ssrResolvedOutputSrv;
                rc.historySsrSrvIdx = m_ssrHistorySrv[ssrReadIdx];
                rc.velocitySrvIdx   = m_gbuffer.velocitySRV;
                rc.depthSrvIdx      = m_gbuffer.depthSRV;
                rc.outputWidth      = m_renderWidth;
                rc.outputHeight     = m_renderHeight;
                rc.firstFrame       = ssrFirstFrame ? 1u : 0u;
                rc.hitDistSrvIdx    = m_ssrHitDistanceSrv;

                cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 8);
                cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle,
                                ctx.perFrameAlloc.offsetBytes, ctx.perFrameAlloc.cpuPtr,
                                sizeof(PerFrameCB));

                // Bind prevViewProj matrix at slot 2 (b2) via CBV from the CB ring.
                // @ref AMD FidelityFX SSSR — prevVP needed for virtual hit reprojection.
                // The default permutation declares and reads the matrix only; the UZ_SSR_TEMPORAL_FIX=1
                // permutation declares the rest (ssr_temporal_cs.hlsl).
                struct SsrTemporalPrevVP {
                    Mat4 prevViewProj;
                    float prevCameraPos[4];
                    uint32_t normalSrvIdx, momentsSrvIdx, momentsUavIdx, resetHistory;
                    float clipFloorK, roughnessFull;
                    uint32_t lensSrvIdx, lensUavIdx;
                };
                static_assert(sizeof(SsrTemporalPrevVP) == 112);
                const auto* perFrame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
                const uint64_t fixEpoch = (fix && perFrame) ? SsrTemporalFixEpoch(ctx, *perFrame) : 0ull;
                auto prevVPAlloc = m_cbRing->Allocate(sizeof(SsrTemporalPrevVP));
                if (prevVPAlloc.cpuPtr) {
                    auto* pvp = reinterpret_cast<SsrTemporalPrevVP*>(prevVPAlloc.cpuPtr);
                    *pvp = {};
                    pvp->prevViewProj = ctx.temporal.prevViewProj;
                    if (fix) {
                        // The moments the pass reads must be last frame's, written under the same lighting /
                        // reflection-mode epoch (a light step restarts the history instead of trailing through it).
                        const bool reusable = RealtimeHistoryReusable(m_ssrTemporalFixFrame, ctx.frameIndex,
                                                                      m_ssrTemporalFixEpoch, fixEpoch, /*reset=*/false);
                        for (int i = 0; i < 3; ++i) pvp->prevCameraPos[i] = m_ssrTemporalFixPrevCameraPos[i];
                        pvp->prevCameraPos[3] = 1.f;
                        pvp->normalSrvIdx  = m_gbuffer.normalSRV;
                        pvp->momentsSrvIdx = m_ssrMomentsSrv[ssrReadIdx];
                        pvp->momentsUavIdx = m_ssrMomentsUav[ssrWriteIdx];
                        pvp->resetHistory  = reusable ? 0u : 1u;
                        pvp->clipFloorK    = cv_SSRTemporalFixClipFloor->value;
                        pvp->roughnessFull = cv_SSRTemporalFixRoughnessFull->value;
                        pvp->lensSrvIdx    = m_ssrLensSrv[ssrReadIdx];
                        pvp->lensUavIdx    = m_ssrLensUav[ssrWriteIdx];
                    }
                    cmd->SetRootCBV(kSlotPerObject, prevVPAlloc.bufferHandle,
                                    prevVPAlloc.offsetBytes, prevVPAlloc.cpuPtr,
                                    sizeof(SsrTemporalPrevVP));
                }

                cmd->SetDescriptorTable(4, m_ssrHistoryUav[ssrWriteIdx]);

                const uint32_t groupsX = (m_renderWidth + 7) / 8;
                const uint32_t groupsY = (m_renderHeight + 7) / 8;
                cmd->Dispatch(groupsX, groupsY, 1);

                {
                    m_rgStates->Transition(cmd, m_ssrHistory[ssrWriteIdx], RHIResourceState::ShaderResource);
                    if (fix) {
                        m_rgStates->Transition(cmd, m_ssrMoments[ssrWriteIdx], RHIResourceState::ShaderResource);
                        m_rgStates->Transition(cmd, m_ssrLens[ssrWriteIdx], RHIResourceState::ShaderResource);
                    }
                }
                if (fix) {
                    m_ssrTemporalFixFrame = ctx.frameIndex;
                    m_ssrTemporalFixEpoch = fixEpoch;
                    if (perFrame) {
                        m_ssrTemporalFixPrevCameraPos[0] = perFrame->cameraPos.x;
                        m_ssrTemporalFixPrevCameraPos[1] = perFrame->cameraPos.y;
                        m_ssrTemporalFixPrevCameraPos[2] = perFrame->cameraPos.z;
                    }
                }
            });
        });

        m_ssrHistoryIndex = 1 - m_ssrHistoryIndex;
    }

    // SSR Spatial Bilateral Denoise — post-temporal cleanup.
    // @ref AMD FidelityFX SSSR DNSR_Prefilter — bilateral denoise after temporal.
    {
        const uint32_t ssrJustWritten = 1 - m_ssrHistoryIndex;

        rgBuilder.AddPass("SSR_SpatialDenoise", [&, ssrJustWritten](rg::RgPassBuilder& pb) {
            pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
            pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);

            pb.SetExecutionCallback([this, &ctx, ssrJustWritten](IRHICommandList* cmd, const rg::RgPassResources&) {
                UZ_PROFILE_SCOPE("SSR::SpatialDenoise");

                auto ssrDenoisePSO = ctx.pipelines->GetSsrSpatialDenoise();
                if (!ssrDenoisePSO.IsValid() || cv_SSRSpatialDenoise->value < 0.5f) return;

                // Transition resolved output to UAV for writing
                {
                    m_rgStates->Transition(cmd, m_ssrResolvedOutput, RHIResourceState::UnorderedAccess);
                }

                cmd->SetPipeline(ssrDenoisePSO);

                const float ssrMaxRoughness = std::max(0.05f, cv_SSRMaxRoughness->value);

                struct SsrDenoiseConstants {
                    uint32_t ssrInputSrvIdx, normalSrvIdx, depthSrvIdx, reserved;
                    uint32_t outputWidth, outputHeight;
                    float intensity, roughnessMaskScale;
                };

                SsrDenoiseConstants rc{};
                rc.ssrInputSrvIdx   = m_ssrHistorySrv[ssrJustWritten];
                rc.normalSrvIdx     = m_gbuffer.normalSRV;
                rc.depthSrvIdx      = m_gbuffer.depthSRV;
                rc.outputWidth      = m_renderWidth;
                rc.outputHeight     = m_renderHeight;
                rc.intensity        = cv_SSRIntensity->value;
                rc.roughnessMaskScale = -2.0f / ssrMaxRoughness;

                cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 8);
                cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle,
                                ctx.perFrameAlloc.offsetBytes, ctx.perFrameAlloc.cpuPtr,
                                sizeof(PerFrameCB));
                cmd->SetDescriptorTable(4, m_ssrResolvedOutputUav);

                const uint32_t groupsX = (m_renderWidth + 7) / 8;
                const uint32_t groupsY = (m_renderHeight + 7) / 8;
                cmd->Dispatch(groupsX, groupsY, 1);

                // Transition back to SRV for lighting to read
                {
                    m_rgStates->Transition(cmd, m_ssrResolvedOutput, RHIResourceState::ShaderResource);
                }
            });
        });
    }
    RegisterRoughSpecularReconstruction(rgBuilder, ctx);
}

// ── Hardware Ray-Traced Reflections (stage 1) ───────────────────────────────────
// After the SSR chain: one mirror ray per pixel whose screen trace found no confident hit this
// frame (the ray left the screen or found nothing), inline RayQuery against the TLAS, the hit
// shaded from the global distance field + sun + shadow ray as the DDGI probe writer shades its
// rays (ddgi_probe_common.hlsli::TraceProbeRay). The result replaces that texel of the resolved
// SSR buffer, which the deferred lighting already blends before the BRDF, so the ladder is
// SSR (on screen) -> ray (off screen) -> the lighting's prefiltered probe / sky (texel untouched
// on a miss or a hit the field does not cover). Stage 1 = mirror / low roughness only (the
// r.SSR.MaxRoughness cutoff); glossy GGX-VNDF rays, the radiance-cache indirect term at the hit
// and a denoiser are stage 2; stage 3 runs the pass with SSR off (RTReflectionsStandalone: the
// pass owns the resolved buffer, every eligible texel traced). @ref docs/specs/rendering/rt-reflections.md

bool SceneRenderer::RTReflectionRaysAvailable() const {
    // Phase B capability gate: DXR initialised, `r.RayTracing.Reflections` on and a built,
    // non-empty TLAS (RTManager::ReflectionsAvailable — with no TLAS every ray would miss, the DDGI
    // writer's lesson, followup-08), plus the buffer the pass writes. False on a device without
    // DXR (m_rtManager is null then), with the switch off, or with nothing in the TLAS: the pass
    // is not registered at all — nothing compiled, bound or dispatched — and the frame renders
    // the screen-space / probe reflections it rendered before Phase B. The resolved buffer is
    // created with the other SSR resources whether or not SSR is on, and is the texture
    // PerFrameCB::ssrSrvIndex publishes.
    return m_rtManager && m_rtManager->ReflectionsAvailable()
        && m_ssrResolvedOutput.IsValid() && m_ssrResolvedOutputSrv != UINT32_MAX
        && m_ssrResolvedOutputUav != UINT32_MAX;
}

bool SceneRenderer::RTReflectionsStandalone() const {
    // SSR switched off (`r.SSR` 0, or the show flag) — not SSR warming up: on an SSR run the ray
    // pass waits for the chain (its first frame has no previous colour) as in stages 1 and 2, so
    // SSR-on frames are unchanged.
    const bool ssrOff = !m_ssrEnabled || !m_showFlags.Get(ShowFlag::SSR);
    return SelectRTReflectionRoute(/*screenTraceThisFrame=*/false, ssrOff, RTReflectionRaysAvailable())
        == RTReflectionRoute::RaysOnly;
}

// ── Surface radiance cache resolve (Phase D stage 1, r.GI.SurfaceCache) ────────────────────
// Registered right after the GDF composite (RegisterSDFGIPasses) and before every GI consumer;
// in stage 1 the only consumer is the ray-traced reflection pass, so without it nothing is
// registered and nothing allocated. The cache buffers are not graph resources: the cache
// transitions them through m_rgStates like the SSR textures, and registration order is the
// execution order (the pass has no graph accesses, as the GDF composite).

// FNV-1a of the frame's GI-occluder instances (mesh + transform): the TLAS content the cells were
// filled against. A change with no distance-field change box clears the cache (spec 2.6).
static uint64_t SurfaceCacheGeometryHash(const FrameContext& ctx) {
    uint64_t hash = 14695981039346656037ull;
    for (const auto& draw : ctx.drawList.GetCommands()) {
        if (!IsGIOccluder(draw)) continue;
        hash = SurfaceCacheHashBytes(&draw.meshId, sizeof(draw.meshId), hash);
        hash = SurfaceCacheHashBytes(&draw.worldMatrix, sizeof(draw.worldMatrix), hash);
    }
    return hash;
}

// FNV-1a of the frame's lights: the sun and skylight of the PerFrameCB and the point / spot / rect
// lights of the frame. The cells hold lit radiance, so a lighting change clears them (stages 1-3).
static uint64_t SurfaceCacheLightingHash(const FrameContext& ctx, const PerFrameCB& perFrame) {
    uint64_t hash = 14695981039346656037ull;
    hash = SurfaceCacheHashBytes(&perFrame.lightDir, sizeof(perFrame.lightDir), hash);
    hash = SurfaceCacheHashBytes(&perFrame.lightColor, sizeof(perFrame.lightColor), hash);
    const float sky[4] = {perFrame.skyLightColorR, perFrame.skyLightColorG, perFrame.skyLightColorB, perFrame.skyLightIntensity};
    hash = SurfaceCacheHashBytes(sky, sizeof(sky), hash);
    if (const auto* lighting = static_cast<const LightingCB*>(ctx.lightingAlloc.cpuPtr)) {
        const uint32_t points = std::min(lighting->pointLightCount, kMaxPointLights);
        const uint32_t spots  = std::min(lighting->spotLightCount, kMaxSpotLights);
        hash = SurfaceCacheHashBytes(&points, sizeof(points), hash);
        hash = SurfaceCacheHashBytes(lighting->pointLights, points * sizeof(PointLightData), hash);
        hash = SurfaceCacheHashBytes(&spots, sizeof(spots), hash);
        hash = SurfaceCacheHashBytes(lighting->spotLights, spots * sizeof(SpotLightData), hash);
    }
    const uint32_t rects = std::min(ctx.lightData.rectLightCount, kMaxRectLights);
    hash = SurfaceCacheHashBytes(&rects, sizeof(rects), hash);
    hash = SurfaceCacheHashBytes(ctx.lightData.rectLights, rects * sizeof(RectLightData), hash);
    return hash;
}

// The epoch of the corrected SSR temporal history (r.RayTracing.Reflections.TemporalFix): the lighting hash the
// surface cache and the rough reconstruction reset on, the reflection-mode CVars and the fix's own tunables. A
// change restarts the history (the pass's resetHistory), as the reconstruction's epoch does for its own.
static uint64_t SsrTemporalFixEpoch(const FrameContext& ctx, const PerFrameCB& perFrame) {
    uint64_t hash = SurfaceCacheLightingHash(ctx, perFrame);
    const float modes[] = {float(cv_RTReflectionsGlossy->value), float(cv_RTReflectionsIndirect->value),
        float(cv_RTReflectionsRough->value), cv_RTReflectionsMaxRoughness->value, cv_SSRIntensity->value,
        cv_RTReflectionsMaxDistance->value, cv_SSRMaxRoughness->value,
        cv_SSRTemporalFixClipFloor->value, cv_SSRTemporalFixRoughnessFull->value};
    return SurfaceCacheHashBytes(modes, sizeof(modes), hash);
}

void SceneRenderer::RegisterRoughSpecularReconstruction(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    // Preserve the current reflection estimator's energy normalization and the
    // entire mirror route. The raw SSR+RT route remains raw when denoise is off.
    RoughSpecularReconstruction::MotionAware motionAware{};
    motionAware.enabled = cv_RoughMotionAware->value > 0.5f;
    motionAware.fireflyK = cv_RoughMotionAwareFireflyK->value;
    motionAware.shortHistory = cv_RoughMotionAwareShortHistory->value;
    motionAware.parallaxPower = cv_RoughMotionAwareParallaxPower->value;
    motionAware.curvatureGate = cv_RoughMotionAwareCurvatureGate->value > 0.5f ? 1.f : 0.f;
    motionAware.debugMode = cv_RoughMotionAwareDebug->value;
    if (!cv_RoughReconstruct->value || !cv_RTReflectionsRough->value || !ctx.bindless
        || !RTReflectionRaysAvailable()
        || (!cv_RTReflectionsDenoise->value && !RTReflectionsStandalone())
        || !m_roughSpecularReconstruction.Prepare(m_device, m_shaderMgr.get(), m_renderWidth, m_renderHeight,
                                                  motionAware.enabled)) return;
    // The motion-aware tunables are part of the epoch: a toggle restarts the history instead of blending
    // two estimators.
    auto epoch = [this, &ctx, motionAware]() {
        const auto* frame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
        uint64_t hash = frame ? SurfaceCacheLightingHash(ctx, *frame) : 0ull;
        const float modes[] = {float(cv_RTReflectionsGlossy->value), float(cv_RTReflectionsIndirect->value),
            cv_RTReflectionsMaxRoughness->value, cv_SSRIntensity->value, cv_RTReflectionsMaxDistance->value,
            motionAware.enabled ? 1.f : 0.f, motionAware.fireflyK, motionAware.shortHistory,
            motionAware.parallaxPower, motionAware.curvatureGate, motionAware.debugMode};
        return SurfaceCacheHashBytes(modes, sizeof(modes), hash);
    };
    m_roughSpecularReconstruction.Register(rgBuilder, ctx, m_cbRing.get(), ctx.unifiedReflectionRes,
        m_ssrResolvedOutputSrv, m_gbuffer.depthSRV, m_gbuffer.normalSRV, m_gbuffer.velocitySRV,
        m_ssrHitDistanceSrv, epoch, motionAware);
    m_roughSpecularReconstruction.Apply(rgBuilder, ctx, ctx.unifiedReflectionRes, m_ssrResolvedOutput,
        m_ssrResolvedOutputUav, m_gbuffer.normalSRV, m_rgStates.get());
}

// GI-01 (`r.GI.LocalLights` with the cache off): the GI lighting record - the cache's binding record
// with the table unbound and the frame's light list, both K values and the emissive flag set - is
// published at the point of the frame the resolve pass would run at, so every GI consumer that binds
// `GetParamsSrv` (the SH writer, the DDGI trace, the SSGI gather / ReSTIR GI, the RT reflections and,
// through the LightingCB pad, the deferred lighting's SDF reflections) shades the frame's local lights
// exactly as it does on a cache miss. Nothing is dispatched: the record and the light records are
// upload-heap buffers written here and read as SRVs.
void SceneRenderer::RegisterGILightingRecordPass(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    if (!SurfaceRadianceCache::LocalLightsEnabled() || !m_device || !m_device->IsBindless()) return;
    if (m_surfaceCacheResolveFrame == ctx.frameIndex) return;   // once per frame, as the resolve
    m_surfaceCacheResolveFrame = ctx.frameIndex;
    rgBuilder.AddPass("GI_LightingRecord", [&](rg::RgPassBuilder& pb) {
        pb.SetExecutionCallback([this, &ctx](IRHICommandList*, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("GI::LightingRecord");
            // The PerFrameCB is populated by execution time, not at registration (the resolve pass's rule).
            const auto* perFrame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
            if (perFrame == nullptr) return;
            SurfaceRadianceCache::FrameInputs in{};
            in.device         = m_device;
            in.frameIndex     = ctx.frameIndex;
            in.lighting       = static_cast<const LightingCB*>(ctx.lightingAlloc.cpuPtr);
            in.rectLights     = ctx.lightData.rectLights;
            in.rectLightCount = ctx.lightData.rectLightCount;
            in.cameraPos      = perFrame->cameraPos.xyz();
            // The volume GI hits lie in: the radiance-cache probe grid's half-diagonal (0 before the grid exists).
            in.giRadius       = m_radianceCache.IsInitialized() ? m_radianceCache.GetGridExtent() * 1.7320508f : 0.0f;
            const bool published = m_surfaceCache.PublishLightingRecord(in);
            // The deferred lighting's SDF reflections read the record through the LightingCB (its former
            // pad), as they read the cache's; the sentinel leaves their hit shading as it was.
            if (auto* lightingCB = static_cast<LightingCB*>(ctx.lightingAlloc.cpuPtr)) {
                lightingCB->surfaceCacheParamsSrv = published ? m_surfaceCache.GetParamsSrv(ctx.frameIndex) : UINT32_MAX;
            }
        });
    });
}

void SceneRenderer::RegisterSurfaceCacheResolvePass(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    if (!m_device || !m_device->IsBindless()) return;
    if (!SurfaceRadianceCache::Enabled()) {
        RegisterGILightingRecordPass(rgBuilder, ctx);   // GI-01: the light list without the cache (r.GI.LocalLights)
        return;
    }
    if (!RTReflectionRaysAvailable()) return;
    // Once per frame: RegisterSDFGIPasses registers it between the GDF composite and the probe
    // writers (stage 3: the SH writer and the DDGI trace read the record the resolve publishes);
    // RegisterLightingPasses' call after the SDF GI chain covers the frames without that chain.
    if (m_surfaceCacheResolveFrame == ctx.frameIndex) return;
    m_surfaceCacheResolveFrame = ctx.frameIndex;
    // The SDF GI gate of RegisterSDFGIPasses: only then do this frame's change boxes and revision
    // belong to a composite that ran; otherwise the geometry hash stands in.
    const bool gdfActive = m_sdfGiEnabled
                        && m_globalDistanceField.IsInitialized()
                        && m_radianceCache.IsInitialized()
                        && m_device->IsBindless()
                        && m_passInspector.IsPassEnabled("sdf_gi");

    rgBuilder.AddPass("SurfaceCache_Resolve", [&, gdfActive](rg::RgPassBuilder& pb) {
        pb.SetExecutionCallback([this, &ctx, gdfActive](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("SurfaceCache::Resolve");
            // The PerFrameCB is populated by execution time, not at registration (the path tracer's rule).
            const auto* perFrame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
            if (perFrame == nullptr) return;
            SurfaceRadianceCache::FrameInputs in{};
            in.device         = m_device;
            in.cbRing         = m_cbRing.get();
            in.pipelines      = ctx.pipelines;
            in.frameIndex     = ctx.frameIndex;
            in.changedRegions = gdfActive ? &m_globalDistanceField.GetChangedRegions() : nullptr;
            in.sceneRevision  = gdfActive ? m_globalDistanceField.GetSceneRevision() : 0ull;
            in.geometryHash   = SurfaceCacheGeometryHash(ctx);
            in.lightingHash   = SurfaceCacheLightingHash(ctx, *perFrame);
            // Stage 2: the frame's local lights (the same sources the lighting hash covers).
            in.lighting       = static_cast<const LightingCB*>(ctx.lightingAlloc.cpuPtr);
            in.rectLights     = ctx.lightData.rectLights;
            in.rectLightCount = ctx.lightData.rectLightCount;
            // Stage 3: the camera of the level rule (D3) for the consumers that bind no PerFrameCB.
            in.cameraPos      = perFrame->cameraPos.xyz();
            // GI-01: the volume GI hits lie in, the region the light records are ranked against (r.GI.LocalLights).
            in.giRadius       = m_radianceCache.IsInitialized() ? m_radianceCache.GetGridExtent() * 1.7320508f : 0.0f;
            const bool resolved = m_surfaceCache.Resolve(cmd, in);
            // Stage 3: the deferred lighting's SDF reflections read the cache through the LightingCB
            // (its former pad). The allocation is persistently mapped and read by the GPU at the
            // lighting draw, after this list is submitted; the sentinel leaves the hit shading as it
            // was.
            if (auto* lightingCB = static_cast<LightingCB*>(ctx.lightingAlloc.cpuPtr)) {
                lightingCB->surfaceCacheParamsSrv = (resolved && SurfaceRadianceCache::SdfConsumersUseRecord())
                    ? m_surfaceCache.GetParamsSrv(ctx.frameIndex) : UINT32_MAX;
            }
        });
    });
    // Stage 4 must run here, before ANY probe/feed/reflection consumer. Between resolve and
    // finish the drained accumulator is scratch storage, not a writable sample accumulator.
    if (!SurfaceRadianceCache::SurfaceRecordActive()) return;
    const uint32_t materialTableSrv = UpdateGIMaterialTable(ctx);
    for (const bool indirect : {false, true}) {
        if (indirect ? !SurfaceRadianceCache::IndirectActive() : !SurfaceRadianceCache::RelightEnabled()) continue;
        rgBuilder.AddPass(indirect ? "SurfaceCache_Indirect" : "SurfaceCache_Relight",
            [&, indirect, materialTableSrv](rg::RgPassBuilder& pb) {
            pb.SetExecutionCallback([this, &ctx, indirect, materialTableSrv](IRHICommandList* cmd, const rg::RgPassResources&) {
                const uint32_t paramsSrv = m_surfaceCache.GetParamsSrv(ctx.frameIndex);
                if (paramsSrv == UINT32_MAX || !m_rtManager || !m_rtManager->IsReady()) return;
                const auto* perFrame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
                if (!perFrame) return;
                // r.GI.HitMaterial.WrapUv: the indirect pass re-shades its cold hits from the material table;
                // the relight pass reads the cells' stored attributes only.
                const auto pso = indirect
                    ? GiHitUvWrapOrDefault(ctx.pipelines, PipelineLibrary::GiHitUvWrapVariant::SurfaceCacheIndirect,
                                           ctx.pipelines->GetSurfaceCacheIndirect())
                    : ctx.pipelines->GetSurfaceCacheRelight();
                if (!pso.IsValid()) return;
                RadianceCacheTraceConstants trace{};
                FillRTReflectionTraceConstants(trace, m_globalDistanceField, *perFrame, ctx.frameIndex);
                trace.maxTraceDistance = cv_RTReflectionsMaxDistance->value;
                auto alloc = m_cbRing->Allocate(sizeof(trace));
                if (!alloc.cpuPtr) return;
                std::memcpy(alloc.cpuPtr, &trace, sizeof(trace));
                const auto slice = m_surfaceCache.GetRelightSlice(ctx.frameIndex);
                SurfaceCacheRelightRootConstants rc{};
                rc.tlasSrv = m_rtManager->GetTLASSRVIndex();
                rc.materialTableSrv = materialTableSrv;
                rc.surfaceCacheParamsSrv = paramsSrv;
                rc.resolvedUav = m_surfaceCache.GetResolvedUav(ctx.frameIndex);
                rc.sliceIndex = slice.index;
                rc.sliceCount = slice.count;
                rc.indirectRays = indirect ? SurfaceRadianceCache::IndirectRays() : 0u;
                rc.skyCubemapSrv = m_hdriActive ? m_hdriCubemapSrv
                    : (m_skyCubemapFilled ? m_skyCubemapSrv : UINT32_MAX);
                rc.bounces = SurfaceRadianceCache::Bounces();
                cmd->SetPipeline(pso);
                cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle, ctx.perFrameAlloc.offsetBytes,
                    ctx.perFrameAlloc.cpuPtr, sizeof(PerFrameCB));
                cmd->SetRootCBV(kSlotPerObject, alloc.bufferHandle, alloc.offsetBytes, alloc.cpuPtr, sizeof(trace));
                const auto dispatch = [&](uint32_t mode, uint32_t groups) {
                    m_surfaceCache.PrepareRelight(cmd);
                    rc.transportMode = mode;
                    cmd->SetRootConstants(kSlotRootConstants, reinterpret_cast<const uint32_t*>(&rc), kSurfaceCacheRelightRootDwords);
                    cmd->Dispatch(groups, 1, 1);
                };
                if (!indirect) {
                    dispatch(surfacecache::kSurfaceCacheTransportBase, slice.groups);
                } else {
                    // A finite-depth Jacobi solve needs the whole previous iterate. Updating only
                    // a slice per bounce would give neighbours different, undefined path depths.
                    const uint32_t groups = (1u << m_surfaceCache.GetEntriesLog2()) / 64u;
                    dispatch(surfacecache::kSurfaceCacheTransportBase, groups);
                    for (uint32_t bounce = 1u; bounce < rc.bounces; ++bounce) {
                        rc.bounceIndex = bounce;
                        dispatch(surfacecache::kSurfaceCacheTransportGather, groups);
                        if (bounce + 1u < rc.bounces) dispatch(surfacecache::kSurfaceCacheTransportSnapshot, groups);
                    }
                    dispatch(surfacecache::kSurfaceCacheTransportFinish, groups);
                }
                m_surfaceCache.PrepareConsumer(cmd);
            });
        });
    }
}

void SceneRenderer::RegisterSurfaceCacheFeedPass(rg::RgBuilder& rgBuilder, FrameContext& ctx, uint32_t materialTableSrv) {
    if (!SurfaceRadianceCache::Enabled() || SurfaceRadianceCache::FeedRays() == 0u) return;
    if (m_surfaceCacheResolveFrame != ctx.frameIndex || !RTReflectionRaysAvailable()) return;
    if (!m_sdfGiEnabled || !m_radianceCache.IsInitialized()) return;   // the probe grid the feed shoots from

    rgBuilder.AddPass("SurfaceCache_Feed", [&, materialTableSrv](rg::RgPassBuilder& pb) {
        // No graph resources: registration order (after RadianceCache_Trace, before the SSGI
        // gather) is the execution order, as for the resolve.
        pb.SetExecutionCallback([this, &ctx, materialTableSrv](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("SurfaceCache::Feed");
            const uint32_t paramsSrv = m_surfaceCache.GetParamsSrv(ctx.frameIndex);
            if (paramsSrv == UINT32_MAX) return;
            const uint32_t rays = SurfaceRadianceCache::FeedRays();
            if (rays == 0u || !m_rtManager || !m_rtManager->IsReady() || m_rtManager->GetTLASInstanceCount() == 0u) return;
            const RHIPipelineHandle pso = GiHitUvWrapOrDefault(ctx.pipelines, PipelineLibrary::GiHitUvWrapVariant::SurfaceCacheFeed,
                                                               ctx.pipelines->GetSurfaceCacheFeed());
            if (!pso.IsValid()) return;
            const auto* perFrame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
            if (perFrame == nullptr) return;

            // The shared b2 trace constants: the GDF clipmaps, the sun and the skylight as the
            // reflection pass binds them, plus the probe grid of the completed SH buffer (the
            // hit's indirect term) and the radiance cache's trace range.
            RadianceCacheTraceConstants traceConstants{};
            FillRTReflectionTraceConstants(traceConstants, m_globalDistanceField, *perFrame, ctx.frameIndex);
            const bool probes = m_radianceCache.HasProducedResult();
            SetRTReflectionProbeGrid(traceConstants, m_radianceCache.GetCompletedGridOrigin(),
                                     m_radianceCache.GetProbeSpacing(), RadianceCache::kProbesPerAxis);
            traceConstants.maxTraceDistance = m_radianceCache.GetGridExtent() * 2.0f;
            auto traceAlloc = m_cbRing->Allocate(sizeof(traceConstants));
            if (!traceAlloc.cpuPtr) return;
            std::memcpy(traceAlloc.cpuPtr, &traceConstants, sizeof(traceConstants));

            m_surfaceCache.PrepareConsumer(cmd);
            cmd->SetPipeline(pso);
            SurfaceCacheFeedRootConstants rc{};
            rc.tlasSrv               = m_rtManager->GetTLASSRVIndex();
            rc.materialTableSrv      = materialTableSrv;
            rc.probeShSrv            = probes ? m_radianceCache.GetProbeSHBufferSrv() : UINT32_MAX;
            rc.surfaceCacheParamsSrv = paramsSrv;
            rc.feedRays              = rays;
            cmd->SetRootConstants(kSlotRootConstants, reinterpret_cast<const uint32_t*>(&rc), kSurfaceCacheFeedRootDwords);
            cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle, ctx.perFrameAlloc.offsetBytes,
                            ctx.perFrameAlloc.cpuPtr, sizeof(PerFrameCB));
            cmd->SetRootCBV(kSlotPerObject, traceAlloc.bufferHandle, traceAlloc.offsetBytes,
                            traceAlloc.cpuPtr, sizeof(traceConstants));
            const uint32_t threads = RadianceCache::kTotalProbes * rays;
            cmd->Dispatch((threads + 63u) / 64u, 1, 1);
        });
    });
}

void SceneRenderer::RegisterRTReflectionPass(rg::RgBuilder& rgBuilder, FrameContext& ctx, bool beforeDenoise) {
    // The fallback (no DXR, switch off, empty TLAS): nothing registered, the frame without the pass.
    if (!RTReflectionRaysAvailable()) return;
    // Placement (stage 2): called once from RegisterSSRPasses after SSR_Resolve and once from
    // RegisterLightingPasses after the SSR chain; the denoise CVar selects which call registers.
    // The render graph chains every access to a resource in registration order (depth is read by
    // every SSR pass), so the registration point is the execution point.
    const bool rough = cv_RTReflectionsRough->value;
    // With the SSR chain (RegisterSSRPasses' gate) the pass fills the holes of this frame's screen
    // trace in the resolved buffer the lighting reads this frame (PerFrameCB::ssrSrvIndex). Stage 3:
    // with SSR off the pass runs on its own from the RegisterLightingPasses call, owning that
    // buffer (the lighting reads it under the same RTReflectionsStandalone test), the SSR denoiser
    // chained behind it on the denoise route. SSR on but not yet running (its first frame, no
    // previous colour) registers nothing, as before.
    const bool ssrChain = m_showFlags.Get(ShowFlag::SSR) && ctx.ssrActive && m_ssrHasPrevColor;
    const bool ssrOff   = !m_ssrEnabled || !m_showFlags.Get(ShowFlag::SSR);
    const RTReflectionRoute route = SelectRTReflectionRoute(ssrChain, ssrOff, /*raysAvailable=*/true);
    const bool standalone = route == RTReflectionRoute::RaysOnly;
    // Rough reflections stage 1: one glossy sample per texel is too noisy for the TAA, whose HDR
    // weights pull a noisy signal's mean down (-60 % of the floor's specular on Sponza), and the SSR
    // temporal + spatial denoise loses energy on it too, so rough mode on the rays-only route takes
    // the unified reconstruction. On the SSR chain the denoise CVar stays in charge.
    const bool denoise = cv_RTReflectionsDenoise->value || (rough && standalone);
    if (route == RTReflectionRoute::ScreenTraceAndRays ? (denoise != beforeDenoise)
                                                       : (!standalone || beforeDenoise)) return;
    // No screen trace this frame — SSR off, or its trace pass skipped (r.SSR.Trace 0): every
    // eligible texel is traced and the pass writes every texel (kRTReflectionFlagNoScreenTrace).
    const bool ownsOutput = standalone || cv_SSRTrace->value < 0.5f;
    const bool unified = standalone && denoise && (cv_UnifiedDenoiser->value || rough) && ctx.bindless
        && m_realtimeDenoiser.Prepare(m_device, m_shaderMgr.get(), m_renderWidth, m_renderHeight);
    if (unified) {
        ctx.unifiedReflectionRes = rgBuilder.ImportTrackedTexture("RT_ReflectionSignal", m_ssrResolvedOutput);
    }
    // Hit attributes: the per-mesh geometry + material table by TLAS InstanceID the path tracer
    // shades its bounce vertices with (refreshed here, as the path tracer does, only while the
    // pass is on), the global distance field for meshes without an entry.
    const uint32_t materialTableSrv = UpdateGIMaterialTable(ctx);

    rgBuilder.AddPass("RT_Reflections", [&, materialTableSrv, ownsOutput, unified, denoise, rough](rg::RgPassBuilder& pb) {
        // The GBuffer reads order this pass after the GBuffer and, in registration order, after
        // SSR_SpatialDenoise (the last writer of the resolved buffer) and before the lighting.
        // The TLAS (built in RTManager::BeginFrame, before the graph executes) and the SSR
        // textures are not graph resources; the latter go through the state registry exactly
        // as the SSR passes do.
        pb.Read(ctx.depthRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.normalRes, RHIResourceState::ShaderResource);
        pb.Read(ctx.velocityRes, RHIResourceState::ShaderResource);
        if (unified) pb.Write(ctx.unifiedReflectionRes, RHIResourceState::UnorderedAccess);

        pb.SetExecutionCallback([this, &ctx, materialTableSrv, ownsOutput, unified, denoise, rough](IRHICommandList* cmd, const rg::RgPassResources&) {
            UZ_PROFILE_SCOPE("RTReflections::Trace");

            auto rtReflectionPSO = GiHitUvWrapOrDefault(ctx.pipelines, PipelineLibrary::GiHitUvWrapVariant::RtReflection,
                                                        ctx.pipelines->GetRtReflection());
            if (!rtReflectionPSO.IsValid()) return;

            // The shared b2 trace constants, built at execution time like the path tracer's:
            // the PerFrameCB is populated by then, not at registration.
            const auto* perFrame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
            if (perFrame == nullptr) return;
            RadianceCacheTraceConstants traceConstants{};
            FillRTReflectionTraceConstants(traceConstants, m_globalDistanceField, *perFrame, ctx.frameIndex);
            // Stage 2 indirect term: the radiance cache's published SH buffer and the grid it was
            // traced with, under the gate the deferred lighting consumes it (frame_constants.cpp):
            // an allocated but never-written buffer is not irradiance.
            const bool indirect = cv_RTReflectionsIndirect->value && m_sdfGiEnabled
                               && m_radianceCache.HasProducedResult();
            if (indirect) {
                SetRTReflectionProbeGrid(traceConstants, m_radianceCache.GetCompletedGridOrigin(),
                                         m_radianceCache.GetProbeSpacing(), RadianceCache::kProbesPerAxis);
            }
            auto traceAlloc = m_cbRing->Allocate(sizeof(traceConstants));
            if (!traceAlloc.cpuPtr) return;
            std::memcpy(traceAlloc.cpuPtr, &traceConstants, sizeof(traceConstants));

            const bool denoiseRoute = denoise;
            {
                // The screen trace is read only with the chain (unread, sentinel index, when the
                // pass owns the buffer).
                if (!ownsOutput) m_rgStates->Transition(cmd, m_ssrTraceOutput, RHIResourceState::ShaderResource);
                if (!unified) m_rgStates->Transition(cmd, m_ssrResolvedOutput, RHIResourceState::UnorderedAccess);
                // The hit distance feeds the temporal pass's virtual-hit reprojection on the
                // denoise route; the trace pass left it in ShaderResource.
                if (denoiseRoute) m_rgStates->Transition(cmd, m_ssrHitDistance, RHIResourceState::UnorderedAccess);
            }

            cmd->SetPipeline(rtReflectionPSO);

            const float ssrMaxRoughness = std::max(0.05f, cv_SSRMaxRoughness->value);
            // Stage 2: the ray-traced cutoff may exceed the screen trace's; unset = the SSR cutoff,
            // which keeps the stage 1 range and blend weights.
            // Rough reflections stage 1: every roughness is eligible.
            const float rtMaxRoughness  = rough ? 1.0f
                                                : RTReflectionMaxRoughness(cv_RTReflectionsMaxRoughness->value,
                                                                           ssrMaxRoughness);

            RTReflectionRootConstants rc{};
            rc.depthSrvIdx        = m_gbuffer.depthSRV;
            rc.normalSrvIdx       = m_gbuffer.normalSRV;
            rc.ssrTraceSrvIdx     = ownsOutput ? UINT32_MAX : m_ssrTraceOutputSrv;
            rc.outputUavIdx       = m_ssrResolvedOutputUav;
            rc.tlasSrvIdx         = m_rtManager->GetTLASSRVIndex();
            rc.outputWidth        = m_renderWidth;
            rc.outputHeight       = m_renderHeight;
            rc.maxRoughness       = rtMaxRoughness;
            rc.rayMaxDistance     = cv_RTReflectionsMaxDistance->value;
            rc.intensity          = cv_SSRIntensity->value;
            rc.roughnessMaskScale = -2.0f / rtMaxRoughness;
            rc.materialTableSrv   = materialTableSrv;
            // The sky an escaping ray returns: the same SRV every path-tracer sky read uses (HDRI
            // when active, else the atmosphere capture once filled, else the flat skylight).
            rc.skyCubemapSrv      = m_hdriActive ? m_hdriCubemapSrv
                                  : (m_skyCubemapFilled ? m_skyCubemapSrv : UINT32_MAX);
            rc.probeShSrv         = indirect ? m_radianceCache.GetProbeSHBufferSrv() : UINT32_MAX;
            rc.hitDistUavIdx      = denoiseRoute ? m_ssrHitDistanceUav : UINT32_MAX;
            rc.flags              = (cv_RTReflectionsGlossy->value ? kRTReflectionFlagGlossy : 0u)
                                  | (indirect ? kRTReflectionFlagIndirect : 0u)
                                  | (denoiseRoute ? kRTReflectionFlagHitDistance : 0u)
                                  | (ownsOutput ? kRTReflectionFlagNoScreenTrace : 0u)
                                  | (rough ? kRTReflectionFlagRough : 0u);
            // Phase D stage 1: the surface radiance cache, bound only when its resolve ran this
            // frame (r.GI.SurfaceCache on, table created); its buffers stay in the UAV / SRV states
            // the resolve left them in, ordered by the barriers PrepareConsumer emits.
            rc.surfaceCacheParamsSrv = m_surfaceCache.GetParamsSrv(ctx.frameIndex);
            if (rc.surfaceCacheParamsSrv != UINT32_MAX) {
                m_surfaceCache.PrepareConsumer(cmd);
                rc.flags |= kRTReflectionFlagSurfaceCache;
            }

            cmd->SetRootConstants(kSlotRootConstants, reinterpret_cast<const uint32_t*>(&rc),
                                  kRTReflectionRootDwords);
            cmd->SetRootCBV(kSlotPerFrame, ctx.perFrameAlloc.bufferHandle,
                            ctx.perFrameAlloc.offsetBytes, ctx.perFrameAlloc.cpuPtr,
                            sizeof(PerFrameCB));
            cmd->SetRootCBV(kSlotPerObject, traceAlloc.bufferHandle, traceAlloc.offsetBytes,
                            traceAlloc.cpuPtr, sizeof(traceConstants));

            const uint32_t groupsX = (m_renderWidth + 7) / 8;
            const uint32_t groupsY = (m_renderHeight + 7) / 8;
            cmd->Dispatch(groupsX, groupsY, 1);

            // Back to SRV for the lighting (or, on the denoise route, the temporal pass) to read
            {
                if (!unified) m_rgStates->Transition(cmd, m_ssrResolvedOutput, RHIResourceState::ShaderResource);
                if (denoiseRoute) m_rgStates->Transition(cmd, m_ssrHitDistance, RHIResourceState::ShaderResource);
            }
            // Phase D stage 3: the deferred lighting's SDF reflections read the cells this pass
            // wrote (through the LightingCB); the barriers order those writes before its draw.
            if (rc.surfaceCacheParamsSrv != UINT32_MAX && SurfaceRadianceCache::SdfConsumersBound()) {
                m_surfaceCache.PrepareConsumer(cmd);
            }
        });
    });

    // Stage 3 denoise route without the SSR chain: the temporal accumulation + spatial denoise over
    // the ray texels (and their hit distances) the pass just wrote, then the lighting reads the
    // denoised buffer.
    if (unified) {
        // Geometry motion is validated per tap; global illumination/producer edits start a new epoch.
        auto epoch = [&ctx]() {
            const auto* frame = static_cast<const PerFrameCB*>(ctx.perFrameAlloc.cpuPtr);
            uint64_t hash = frame ? SurfaceCacheLightingHash(ctx, *frame) : 0ull;
            const float modes[] = {float(cv_RTReflectionsGlossy->value), float(cv_RTReflectionsIndirect->value),
                                   cv_RTReflectionsMaxRoughness->value, cv_SSRIntensity->value,
                                   cv_RTReflectionsMaxDistance->value, float(cv_RTReflectionsRough->value)};
            return SurfaceCacheHashBytes(modes, sizeof(modes), hash);
        };
        m_realtimeDenoiser.Register(rgBuilder, ctx, m_cbRing.get(), ctx.unifiedReflectionRes,
            m_ssrResolvedOutputSrv, m_ssrResolvedOutputUav, m_gbuffer.depthSRV, m_gbuffer.normalSRV,
            m_gbuffer.velocitySRV, epoch, RealtimeDenoiser::Policy{});
        RegisterRoughSpecularReconstruction(rgBuilder, ctx);
    } else if (standalone && denoise) RegisterSSRDenoisePasses(rgBuilder, ctx);
}

// ── SSGI Previous Frame Color Copy ─────────────────────────────────────────
// Copy the current HDR scene color (after lighting + atmosphere) to the
// prev-frame buffer for SSGI to use next frame. This must happen AFTER
// all scene color contributions (lighting, atmosphere, fog) and BEFORE
// post-process modifies the HDR buffer (bloom, tonemap, etc.).

void SceneRenderer::RegisterSSGIPrevColorCopy(rg::RgBuilder& rgBuilder, FrameContext& ctx) {
    if (ctx.perFrame.sdfDiffuseSamples != 0) return;
    const bool ssgiActive = m_ssgiRenderer.IsReady()
                          && m_device->IsBindless()
                          && m_passInspector.IsPassEnabled("ssgi");
    if (!ssgiActive) return;

    rgBuilder.AddPass("SSGI_CopyPrevColor", [&](rg::RgPassBuilder& pb) {
        pb.Read(ctx.hdrRes, RHIResourceState::RenderTarget);

        pb.SetExecutionCallback([this, &ctx](IRHICommandList* cmd, const rg::RgPassResources& /*res*/) {
            UZ_PROFILE_SCOPE("SSGI::CopyPrevColor");

            m_ssgiRenderer.CopyPrevSceneColor(
                cmd, m_hdrSceneColor,
                static_cast<uint32_t>(ctx.renderWidth),
                static_cast<uint32_t>(ctx.renderHeight));
        });
    });
}

} // namespace uz
