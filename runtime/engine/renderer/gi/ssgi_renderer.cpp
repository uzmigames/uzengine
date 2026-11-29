/// UzEngine SSGI Renderer — Implementation.
///
/// Shared half-resolution diffuse gather, geometric temporal filtering and reconstruction.

#include "ssgi_renderer.h"

#include "pipeline_library.h"
#include "cb_ring_allocator.h"
#include "root_slots.h"
#include "constant_buffers.h"
#include "rhi.h"
#include "log.h"
#include "engine_assert.h"
#include "profiler.h"
#include "cvar.h"

#include <cstring>
#include <algorithm>
#include <vector>

UZ_DECLARE_LOG_CATEGORY(Renderer);

// ── CVars ────────────────────────────────────────────────────────────────
static auto* cv_SSGIEnabled   = UZ_CVAR_BOOL("r.SSGI", false, "Screen-space global illumination");
static auto* cv_SSGIQuality   = UZ_CVAR_INT("r.SSGI.Quality", 2, "SSGI quality (1=4rays, 2=8, 3=16, 4=32)", 1, 4);
static auto* cv_SSGIIntensity = UZ_CVAR_FLOAT("r.SSGI.Intensity", 0.3f, "SSGI indirect diffuse intensity", 0.f, 10.f);
static auto* cv_SSGIRayCount     = UZ_CVAR_INT("r.SSGI.RayCount", 8, "Rays per pixel (overrides quality preset)", 1, 32);
// Diagnostic (H-31): shifts ONLY the diffuse gather's sample sequence, by whole frames. The jitter,
// the TAA and every resource binding are untouched, so if the alternating groups follow it, the
// alternation is in the sampling and not in what the sampling reads. Declared here, at file scope,
// because a CVar declared inside the dispatch registers only on the first frame — after the command
// line has been parsed, which drops every override silently.
static auto* cv_SampleFrameOffset = UZ_CVAR_INT("r.GI.SDF.SampleFrameOffset", 0,
    "Diagnostic: offset the diffuse gather's sample sequence by N frames", -8, 8);
static auto* cv_SSGIMaxSteps     = UZ_CVAR_INT("r.SSGI.MaxMarchSteps", 32, "Max linear march steps per ray", 8, 128);
static auto* cv_SSGIStepSize     = UZ_CVAR_FLOAT("r.SSGI.StepSize", 0.02f, "UV-space step size per march step", 0.005f, 0.1f);
// Thickness default 0.5 cm is way too small for indoor scenes at cm scale.
// Sponza columns are ~60cm wide; the screen-space march needs a much higher
// tolerance to register hits. Bumped to a more defensible default. The legacy
// march in ssgi_trace_cs.hlsl now compares the ray's perspective-correct depth
// against the depth buffer (GI-19); this is how far behind the surface (cm) the
// ray may pass and still count as a hit. Brixelizer GI is the preferred indoor GI.
static auto* cv_SSGIThickness    = UZ_CVAR_FLOAT("r.SSGI.Thickness", 50.0f, "Depth comparison thickness (cm)", 0.01f, 1000.0f);
static auto* cv_SSGITemporalAlpha = UZ_CVAR_FLOAT("r.SSGI.TemporalAlpha", 0.05f, "Temporal accumulation alpha (0=full history, 1=no history)", 0.01f, 0.5f);
// GI-05 (gi-temporal-sampling-correctness): the gather's temporal pass reprojected its history through
// the previous view-projection alone - where this WORLD point was - so a moved object inherited the
// history of whatever stood there, and nothing bounded a stale history when only the lighting changed.
// Both OFF by default: the accumulation then runs the unchanged code (the velocity SRV and the gamma
// DWORD were already uploaded; the shader read neither).
static auto* cv_SSGITemporalVelocity = UZ_CVAR_BOOL("r.SSGI.TemporalVelocity", false,
    "Reproject the diffuse-gather history through the GBuffer velocity (camera + object motion) instead of the previous view-projection alone; a surface that moved takes the 2% receiver-plane tolerance and a 4-frame history cap");
static auto* cv_SSGITemporalClampGamma = UZ_CVAR_FLOAT("r.SSGI.TemporalClampGamma", 0.0f,
    "Clamp the reprojected diffuse-gather history to the current frame's 3x3 receiver-plane neighbourhood mean +- gamma sigma per channel (0 = off; 3 = NRD's at-rest value, tightened to 0.5 on a moved surface)", 0.0f, 8.0f);
static auto* cv_StableTemporal = UZ_CVAR_BOOL("r.GI.FinalGather.StableTemporal", true,
    "Variance/confidence-guided diffuse gather accumulation beyond 64 frames");
// Hit-vertex sun specular (docs/analysis/lumen-radiance-cache-stability/06): the gather shades its
// secondary hits Lambert-only, which is 33.5% of the measured real-time indirect deficit. Default ON:
// OFF dispatches the unchanged pipelines (byte-identical DXIL); ON selects the UZ_GI_HIT_SPECULAR=1
// permutations of the gather trace/upsample and the radiance-cache trace.
static auto* cv_HitSpecular = UZ_CVAR_BOOL("r.GI.FinalGather.HitSpecular", true,
    "Sun GGX lobe at the final gather's hit vertices and in the radiance-cache probe writer (F0 0.04), with the "
    "hit's sun Lambert weighted by the IBL LUT's (1 - E_spec) as the path tracer does (D7), so the hit's sun "
    "energy stays <= 1. Scene-constant roughness (.Roughness); metals stay under-lit, never over-lit");
static auto* cv_HitSpecularRoughness = UZ_CVAR_FLOAT("r.GI.FinalGather.HitSpecular.Roughness", 0.7f,
    "Roughness of the hit-vertex sun lobe (the GI material table and the SDF clipmap carry none; Sponza's ORM "
    "averages 0.6-0.8). The lobe's D*Vis*NoL is capped at 1: a no-op from 0.74 up, below that it trims only the "
    "grazing-mirror configuration (19% at 0.7, the whole low end at 0.4)",
    0.4f, 1.0f);
// Hit-material UV wrap (docs/analysis/lumen-radiance-cache-stability/07-firstbounce-diffuse-decomposition): every GI consumer
// fetches a hit's albedo with the bilinear CLAMP sampler at the raw triangle UV, so a tiled surface reads the
// texture's edge texel (Sponza's floors and walls: 0.66-0.78x of the texture mean; 28% of the measured
// first-bounce deficit, the gather's E/pi at 0.880 of the path tracer's). Default ON: OFF dispatches the
// unchanged pipelines (byte-identical DXIL); ON selects the UZ_GI_HIT_UV_WRAP=1 permutations, which sample
// with the shared WRAP static sampler as the raster path and the path tracer do.
static auto* cv_HitMaterialWrapUv = UZ_CVAR_BOOL("r.GI.HitMaterial.WrapUv", true,
    "Sample the GI hit material's albedo/emissive texture with the WRAP sampler (a tiled UV reads the tiled "
    "content instead of the texture's edge texel) in the DXR final gather, the DDGI probe trace, the "
    "surface-cache feed/indirect writers and the RT reflections, as the raster path and the path tracer do");
// Per-mesh hit material (docs/analysis/lumen-radiance-cache-stability/08-per-mesh-hit-material): the hit-vertex
// sun lobe landed with a scene-constant roughness and F0 = 0.04 because the GI hit material carries no
// roughness / metallic, and the DXR gather shades a metal's base colour as a white Lambertian. Default ON: OFF
// dispatches the unchanged pipelines (byte-identical DXIL); ON selects the UZ_GI_HIT_PERMESH=1 permutations
// (a superset of HitSpecular) of the DXR gather trace/upsample, which read a 32-byte sibling material record.
static auto* cv_HitMaterialPerMesh = UZ_CVAR_BOOL("r.GI.HitMaterial.PerMesh", true,
    "Per-mesh roughness and metallic at the DXR final gather's hits (the draw's roughness/metallic/ORM maps and "
    "multipliers, the path tracer's rule): F0 = lerp(0.04, baseColor, metallic), diffuse x (1 - metallic), the "
    "probe term coupled by the LUT's E_spec. Requires r.GI.FinalGather.HitSpecular 1 and r.GI.FinalGather.DXR 1; "
    "the SDF paths keep the scene-constant lobe");
static auto* cv_HitMaterialPerMeshMinRoughness = UZ_CVAR_FLOAT("r.GI.HitMaterial.PerMesh.MinRoughness", 0.4f,
    "Floor on a hit's authored roughness before the sun lobe and the LUT (the secondary-bounce glossy blur: a "
    "smooth metal's glint is spread at equal energy so one ray stays bounded). The per-mesh lobe's cap on D*Vis*NoL "
    "(3.2, gi_hit_specular.hlsli) is sized to the 0.4 default; below it the cap trims the glint's energy",
    0.1f, 1.0f);
// Screen-space ReSTIR GI (Lumen-parity phase C). Opt-in: 0 dispatches the unchanged gather trace.
// File scope so command-line overrides register before the first frame (see SampleFrameOffset).
static auto* cv_GIReSTIR = UZ_CVAR_INT("r.GI.ReSTIR", 0,
    "Screen-space ReSTIR GI for the surface final gather (r.GI.FinalGather 1): reservoir reuse of the gather rays", 0, 1);
static auto* cv_GIReSTIRMaxHistory = UZ_CVAR_INT("r.GI.ReSTIR.MaxHistory", 20,
    "Temporal M cap in frames (x r.GI.FinalGather.Samples candidates)", 1, 64);
// Spatial reuse replays a neighbour's direction from this surface (2 rays per neighbour, unbiased);
// measured noisier than the temporal reuse alone once converged (phase C stage 1), so it is opt-in.
static auto* cv_GIReSTIRSpatial = UZ_CVAR_INT("r.GI.ReSTIR.Spatial", 0,
    "Spatial reuse neighbours per pixel (0 = temporal reuse only; each neighbour costs two replayed rays)", 0, 4);
static auto* cv_GIReSTIRSpatialRadius = UZ_CVAR_FLOAT("r.GI.ReSTIR.SpatialRadius", 6.0f,
    "Spatial reuse disk radius in half-resolution pixels", 1.0f, 32.0f);

namespace uz {

// GI-05: what the temporal passes receive for r.SSGI.TemporalVelocity. The reprojection needs the
// GBuffer velocity, so a frame without one runs the static reprojection whatever the CVar says; the
// temporal accumulation gets the root bit (UZ_SSGI_TEMPORAL_VELOCITY), the ReSTIR passes the SRV itself
// (UINT32_MAX = static). Both are the pre-GI-05 values while the CVar is off.
static constexpr uint32_t kSsgiTemporalVelocityFlag = 1u;   // UZ_SSGI_TEMPORAL_VELOCITY (ssgi_temporal_accum_cs.hlsl)
static uint32_t TemporalVelocitySrv(const SSGIRenderParams& params) {
    return cv_SSGITemporalVelocity->value >= 0.5f && params.velocitySrvIndex != UINT32_MAX
        ? params.velocitySrvIndex : UINT32_MAX;
}
static uint32_t TemporalFlags(const SSGIRenderParams& params) {
    return TemporalVelocitySrv(params) != UINT32_MAX ? kSsgiTemporalVelocityFlag : 0u;
}

bool SSGIRenderer::HitSpecularEnabled() {
    return cv_HitSpecular->value >= 0.5f;
}

float SSGIRenderer::HitSpecularRoughness() {
    return std::clamp(cv_HitSpecularRoughness->value, 0.4f, 1.0f);
}

bool SSGIRenderer::HitMaterialWrapUvEnabled() {
    return cv_HitMaterialWrapUv->value >= 0.5f;
}

bool SSGIRenderer::HitMaterialPerMeshEnabled() {
    return cv_HitMaterialPerMesh->value >= 0.5f;
}

float SSGIRenderer::HitMaterialPerMeshMinRoughness() {
    return std::clamp(cv_HitMaterialPerMeshMinRoughness->value, 0.1f, 1.0f);
}

// HistoryCB: the previous view-projection plus the world boxes where the distance field changed this
// frame or the last one (the gather reads the radiance cache one frame late): pixels inside reject
// their history (block B.2 phase 4). Mirrors ssgi_temporal_accum_cs.hlsl and ssgi_restir_gi.hlsli.
struct HistoryCB {
    float    previousViewProj[16];
    uint32_t regionCount;
    uint32_t _pad[3]; // Stable temporal mode and moment SRV/UAV; legacy ABI unchanged.
    float    regionLo[16][4];
    float    regionHi[16][4];
};
static_assert(sizeof(HistoryCB) == 592, "HistoryCB mirrors ssgi_temporal_accum_cs.hlsl");

/// The block as both temporal passes bind it: last frame's jittered view-projection and the union
/// of last frame's and this frame's change boxes (at most 16). No state is updated here; the
/// temporal accumulation, the last reader of the frame, rotates `previousRegions`.
static void FillHistoryCB(HistoryCB& history, const float* previousViewProj,
                          const std::vector<GlobalDistanceField::ChangedRegion>& previousRegions,
                          const std::vector<GlobalDistanceField::ChangedRegion>* changedRegions) {
    history = HistoryCB{};
    std::memcpy(history.previousViewProj, previousViewProj, sizeof(history.previousViewProj));
    std::vector<GlobalDistanceField::ChangedRegion> boxes = previousRegions;
    if (changedRegions) boxes.insert(boxes.end(), changedRegions->begin(), changedRegions->end());
    history.regionCount = static_cast<uint32_t>(std::min<size_t>(boxes.size(), 16));
    for (uint32_t r = 0; r < history.regionCount; ++r) {
        history.regionLo[r][0] = boxes[r].lo.x; history.regionLo[r][1] = boxes[r].lo.y; history.regionLo[r][2] = boxes[r].lo.z;
        history.regionHi[r][0] = boxes[r].hi.x; history.regionHi[r][1] = boxes[r].hi.y; history.regionHi[r][2] = boxes[r].hi.z;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Construction / Destruction
// ─────────────────────────────────────────────────────────────────────────────

SSGIRenderer::~SSGIRenderer() {
    DestroyResources();
}

// ─────────────────────────────────────────────────────────────────────────────
// Resource Management
// ─────────────────────────────────────────────────────────────────────────────

bool SSGIRenderer::CreateResources(IRHIDevice* device, uint32_t width, uint32_t height) {
    if (!device || width == 0 || height == 0) {
        UZ_LOG(Renderer, Error, "SSGIRenderer::CreateResources: invalid params");
        return false;
    }

    m_device = device;
    m_fullWidth  = width;
    m_fullHeight = height;
    m_halfWidth  = (width + 1) / 2;
    m_halfHeight = (height + 1) / 2;

    if (m_halfWidth == 0) m_halfWidth = 1;
    if (m_halfHeight == 0) m_halfHeight = 1;

    if (!CreateTextures(width, height)) {
        UZ_LOG(Renderer, Error, "SSGIRenderer: failed to create textures");
        DestroyTextures();
        return false;
    }

    m_initialized = true;
    m_hasPrevColor = false;
    m_hasHistory = false;
    m_hasProducedResult = false;
    m_historyIndex = 0;

    UZ_LOG(Renderer, Info,
           "SSGIRenderer: initialized ({}x{} full, {}x{} half, result SRV={}, AO SRV={})",
           m_fullWidth, m_fullHeight, m_halfWidth, m_halfHeight,
           m_ssgiResultSrv, m_ssgiResultAOSrv);

    return true;
}

void SSGIRenderer::DestroyResources() {
    DestroyTextures();
    m_initialized = false;
    m_hasPrevColor = false;
    m_hasHistory = false;
    m_hasProducedResult = false;
    m_device = nullptr;
}

void SSGIRenderer::OnResize(uint32_t width, uint32_t height) {
    if (!m_device || width == 0 || height == 0) return;

    DestroyTextures();

    m_fullWidth  = width;
    m_fullHeight = height;
    m_halfWidth  = (width + 1) / 2;
    m_halfHeight = (height + 1) / 2;

    if (!CreateTextures(width, height)) {
        UZ_LOG(Renderer, Error, "SSGIRenderer::OnResize: failed to recreate textures");
        m_initialized = false;
        return;
    }

    m_hasPrevColor = false;
    m_hasHistory = false;
    m_hasProducedResult = false;
    m_historyIndex = 0;

    UZ_LOG(Renderer, Info,
           "SSGIRenderer: resized ({}x{} full, {}x{} half)",
           m_fullWidth, m_fullHeight, m_halfWidth, m_halfHeight);
}

// ─────────────────────────────────────────────────────────────────────────────
// Texture Creation / Destruction
// ─────────────────────────────────────────────────────────────────────────────

bool SSGIRenderer::CreateTextures(uint32_t width, uint32_t height) {
    m_resourceStatesInitialized = false;
    const uint32_t halfW = m_halfWidth;
    const uint32_t halfH = m_halfHeight;

    // Helper lambda for creating SRV+UAV textures
    auto createTexSrvUav = [this](uint32_t w, uint32_t h, RHIFormat fmt,
                                   const char* name,
                                   RHITextureHandle& outTex,
                                   uint32_t& outSrv, uint32_t& outUav) -> bool {
        RHITextureDesc desc{};
        desc.width     = w;
        desc.height    = h;
        desc.format    = fmt;
        desc.usage     = RHITextureUsage::ShaderResource
                       | RHITextureUsage::UnorderedAccess;
        desc.debugName = name;

        outTex = m_device->CreateTexture(desc);
        if (!outTex.IsValid()) {
            UZ_LOG(Renderer, Error, "SSGIRenderer: failed to create texture '{}'", name);
            return false;
        }
        outSrv = m_device->GetTextureSRVIndex(outTex);
        outUav = m_device->GetTextureUAVIndex(outTex);
        return true;
    };

    // Helper for SRV-only textures (prev scene color copy source)
    auto createTexSrvCopy = [this](uint32_t w, uint32_t h, RHIFormat fmt,
                                    const char* name,
                                    RHITextureHandle& outTex,
                                    uint32_t& outSrv) -> bool {
        RHITextureDesc desc{};
        desc.width     = w;
        desc.height    = h;
        desc.format    = fmt;
        desc.usage     = RHITextureUsage::ShaderResource
                       | RHITextureUsage::CopyDst;
        desc.debugName = name;

        outTex = m_device->CreateTexture(desc);
        if (!outTex.IsValid()) {
            UZ_LOG(Renderer, Error, "SSGIRenderer: failed to create texture '{}'", name);
            return false;
        }
        outSrv = m_device->GetTextureSRVIndex(outTex);
        return true;
    };

    // ── Full-res textures ──────────────────────────────────────────────

    // Previous frame scene color copy (full-res, CopyDst + SRV)
    if (!createTexSrvCopy(width, height, RHIFormat::RGBA16Float,
                          "SSGI_PrevSceneColor", m_prevSceneColor, m_prevSceneColorSrv))
        return false;

    // Final upsampled SSGI result (full-res RGBA16F)
    if (!createTexSrvUav(width, height, RHIFormat::RGBA16Float,
                         "SSGI_Result", m_ssgiResult, m_ssgiResultSrv, m_ssgiResultUav))
        return false;

    // Final upsampled SSGI AO result (full-res R16F)
    if (!createTexSrvUav(width, height, RHIFormat::R16Float,
                         "SSGI_ResultAO", m_ssgiResultAO, m_ssgiResultAOSrv, m_ssgiResultAOUav))
        return false;

    // ── Half-res textures ──────────────────────────────────────────────

    // Reduced prev color (half-res RGBA16F)
    if (!createTexSrvUav(halfW, halfH, RHIFormat::RGBA16Float,
                         "SSGI_PrevColorReduced", m_prevColorReduced,
                         m_prevColorReducedSrv, m_prevColorReducedUav))
        return false;

    // Trace output: indirect diffuse (half-res RGBA16F)
    if (!createTexSrvUav(halfW, halfH, RHIFormat::RGBA16Float,
                         "SSGI_Trace", m_ssgiTrace, m_ssgiTraceSrv, m_ssgiTraceUav))
        return false;

    // Trace output: AO (half-res R16F)
    if (!createTexSrvUav(halfW, halfH, RHIFormat::R16Float,
                         "SSGI_TraceAO", m_ssgiTraceAO, m_ssgiTraceAOSrv, m_ssgiTraceAOUav))
        return false;

    // Denoised: indirect diffuse (half-res RGBA16F)
    if (!createTexSrvUav(halfW, halfH, RHIFormat::RGBA16Float,
                         "SSGI_Denoised", m_ssgiDenoised, m_ssgiDenoisedSrv, m_ssgiDenoisedUav))
        return false;

    // Denoised: AO (half-res R16F)
    if (!createTexSrvUav(halfW, halfH, RHIFormat::R16Float,
                         "SSGI_DenoisedAO", m_ssgiDenoisedAO, m_ssgiDenoisedAOSrv, m_ssgiDenoisedAOUav))
        return false;

    // Temporal history ping-pong: color x2
    for (int i = 0; i < 2; ++i) {
        const char* names[2] = {"SSGI_History_0", "SSGI_History_1"};
        if (!createTexSrvUav(halfW, halfH, RHIFormat::RGBA16Float,
                             names[i], m_ssgiHistory[i],
                             m_ssgiHistorySrv[i], m_ssgiHistoryUav[i]))
            return false;
    }

    for (int i = 0; i < 2; ++i) {
        if (!createTexSrvUav(halfW, halfH, RHIFormat::RGBA32Float,
                            "SSGI_HistoryGeometry", m_historyGeometry[i],
                            m_historyGeometrySrv[i], m_historyGeometryUav[i])) return false;
    }

    // Temporal history ping-pong: AO x2
    for (int i = 0; i < 2; ++i) {
        const char* names[2] = {"SSGI_HistoryAO_0", "SSGI_HistoryAO_1"};
        if (!createTexSrvUav(halfW, halfH, RHIFormat::R16Float,
                             names[i], m_ssgiHistoryAO[i],
                             m_ssgiHistoryAOSrv[i], m_ssgiHistoryAOUav[i]))
            return false;
    }

    return true;
}

void SSGIRenderer::DestroyTextures() {
    if (!m_device) return;
    DestroyRestirBuffers();

    auto destroyTex = [this](RHITextureHandle& tex) {
        if (tex.IsValid()) {
            m_device->DestroyTexture(tex);
            tex = RHITextureHandle{};
        }
    };

    destroyTex(m_prevSceneColor);
    m_prevSceneColorSrv = UINT32_MAX;

    destroyTex(m_prevColorReduced);
    m_prevColorReducedSrv = UINT32_MAX;
    m_prevColorReducedUav = UINT32_MAX;

    destroyTex(m_ssgiTrace);
    m_ssgiTraceSrv = UINT32_MAX;
    m_ssgiTraceUav = UINT32_MAX;

    destroyTex(m_ssgiTraceAO);
    m_ssgiTraceAOSrv = UINT32_MAX;
    m_ssgiTraceAOUav = UINT32_MAX;

    destroyTex(m_ssgiDenoised);
    m_ssgiDenoisedSrv = UINT32_MAX;
    m_ssgiDenoisedUav = UINT32_MAX;

    destroyTex(m_ssgiDenoisedAO);
    m_ssgiDenoisedAOSrv = UINT32_MAX;
    m_ssgiDenoisedAOUav = UINT32_MAX;

    for (int i = 0; i < 2; ++i) {
        destroyTex(m_historyGeometry[i]);
        m_historyGeometrySrv[i] = UINT32_MAX;
        m_historyGeometryUav[i] = UINT32_MAX;
        destroyTex(m_historyMoments[i]);
        m_historyMomentsSrv[i] = UINT32_MAX;
        m_historyMomentsUav[i] = UINT32_MAX;
        destroyTex(m_stableHistory[i]);
        m_stableHistorySrv[i] = UINT32_MAX;
        m_stableHistoryUav[i] = UINT32_MAX;
        destroyTex(m_ssgiHistory[i]);
        m_ssgiHistorySrv[i] = UINT32_MAX;
        m_ssgiHistoryUav[i] = UINT32_MAX;
    }

    for (int i = 0; i < 2; ++i) {
        destroyTex(m_ssgiHistoryAO[i]);
        m_ssgiHistoryAOSrv[i] = UINT32_MAX;
        m_ssgiHistoryAOUav[i] = UINT32_MAX;
    }

    destroyTex(m_ssgiResult);
    m_ssgiResultSrv = UINT32_MAX;
    m_ssgiResultUav = UINT32_MAX;

    destroyTex(m_ssgiResultAO);
    m_ssgiResultAOSrv = UINT32_MAX;
    m_ssgiResultAOUav = UINT32_MAX;
}

// ─────────────────────────────────────────────────────────────────────────────
// Render — world gather and reconstruction; legacy SSGI also reduces previous HDR
// ─────────────────────────────────────────────────────────────────────────────

void SSGIRenderer::LogGatherActivation(uint32_t samples) {
    if (samples == m_loggedWorldSamples) return;
    UZ_LOG(Renderer, Info, "SSGI activation: worldGather={} samples={} outputSrv={} half={}x{}",
           samples != 0, samples, samples != 0 ? m_ssgiResultSrv : UINT32_MAX, m_halfWidth, m_halfHeight);
    m_loggedWorldSamples = samples;
}

bool SSGIRenderer::PrepareFrame(PipelineLibrary* pipelines, bool worldGather, bool screenSpace) {
    if (m_worldGather != worldGather || !settings.enabled) m_hasHistory = false;
    m_worldGather = worldGather;
    settings.enabled = worldGather || (screenSpace && cv_SSGIEnabled->value >= 0.5f);
    if (!m_initialized || !settings.enabled || !pipelines) {

        LogGatherActivation(0);
        m_hasHistory = false;
        m_hasProducedResult = false;
        return false;
    }
    const bool ready = pipelines->GetSsgiTrace().IsValid()
        && pipelines->GetSsgiSpatialDenoise().IsValid()
        && (worldGather && cv_StableTemporal->value >= 0.5f
            ? pipelines->GetSsgiStableTemporalAccum() : pipelines->GetSsgiTemporalAccum()).IsValid()
        && pipelines->GetSsgiBilateralUpsample().IsValid()
        && (worldGather || pipelines->GetSsgiPrevColorReduce().IsValid());
    if (!ready) { LogGatherActivation(0); settings.enabled = false; m_hasHistory = false; m_hasProducedResult = false; }
    return ready && (worldGather || m_hasPrevColor);
}
void SSGIRenderer::Render(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_FUNCTION();

    // Apply CVar overrides to settings
    settings.enabled = params.worldGather || cv_SSGIEnabled->value >= 0.5f;
    settings.quality   = static_cast<int>(cv_SSGIQuality->value);
    settings.intensity = cv_SSGIIntensity->value;

    if (!m_initialized || !settings.enabled) return;

    // Skip if no previous frame color is available yet (first frame).
    if (!params.worldGather && !m_hasPrevColor) return;
    const bool stableTemporal = params.worldGather && cv_StableTemporal->value >= 0.5f;
    if (stableTemporal != m_stableTemporal) SetStableTemporalMode(stableTemporal);
    if (m_stableTemporal) UpdateStableTemporalState(cmdList, params);
    const uint32_t dxrMode = params.gatherDxrMode
        && params.pipelines->GetSsgiDxrTrace().IsValid()
        && params.pipelines->GetSsgiDxrUpsample().IsValid() ? params.gatherDxrMode : 0u;
    if (m_gatherDxrMode != dxrMode) {
        m_hasHistory = false;
        m_restirHistoryValid = false;
        m_gatherDxrMode = dxrMode;
        UZ_LOG(Renderer, Info, "Final gather DXR mode={} (0=SDF, 1=full, 2=shadow only)", dxrMode);
    }
    // r.GI.FinalGather.HitSpecular (doc 06 section 6.3): effective only when BOTH gather variants of the
    // selected DXR mode compiled (the DXR precedent above); a change of the effective state invalidates
    // the temporal history exactly as a DXR-mode change does, so the accumulator never blends OFF
    // frames with ON frames.
    bool hitSpecular = params.worldGather && HitSpecularEnabled();
    if (hitSpecular) {
        const bool variantsValid = dxrMode
            ? params.pipelines->GetSsgiDxrTraceHitSpecular().IsValid()
              && params.pipelines->GetSsgiDxrUpsampleHitSpecular().IsValid()
            : params.pipelines->GetSsgiTraceHitSpecular().IsValid()
              && params.pipelines->GetSsgiUpsampleHitSpecular().IsValid();
        if (!variantsValid) {
            if (!m_loggedHitSpecularFallback) {
                m_loggedHitSpecularFallback = true;
                UZ_LOG(Renderer, Warning, "Final gather HitSpecular: a UZ_GI_HIT_SPECULAR variant failed to compile (dxrMode={}); running the plain pipelines", dxrMode);
            }
            hitSpecular = false;
        }
    }
    if (m_hitSpecular != hitSpecular) {
        m_hasHistory = false;
        m_restirHistoryValid = false;
        m_hitSpecular = hitSpecular;
        UZ_LOG(Renderer, Info, "Final gather hit specular={} roughness={}", hitSpecular, HitSpecularRoughness());
    }
    // r.GI.HitMaterial.WrapUv: only the DXR permutations fetch the hit albedo through gi_hit_material.hlsli
    // (the SDF gather shades its hits from the clipmap), so the wrap is effective under DXR only, and only
    // when both gather variants of the effective hit-specular state compiled; a change of the effective
    // state invalidates the temporal history exactly as a DXR-mode change does.
    bool hitUvWrap = params.worldGather && dxrMode != 0u && HitMaterialWrapUvEnabled();
    if (hitUvWrap) {
        using Variant = PipelineLibrary::GiHitUvWrapVariant;
        const bool variantsValid =
            params.pipelines->GetGiHitUvWrap(hitSpecular ? Variant::SsgiDxrTraceHitSpecular : Variant::SsgiDxrTrace).IsValid()
            && params.pipelines->GetGiHitUvWrap(hitSpecular ? Variant::SsgiDxrUpsampleHitSpecular : Variant::SsgiDxrUpsample).IsValid();
        if (!variantsValid) {
            if (!m_loggedHitUvWrapFallback) {
                m_loggedHitUvWrapFallback = true;
                UZ_LOG(Renderer, Warning, "Final gather HitMaterial.WrapUv: a UZ_GI_HIT_UV_WRAP variant failed to compile (hitSpecular={}); running the clamp-sampled pipelines", hitSpecular);
            }
            hitUvWrap = false;
        }
    }
    if (m_hitUvWrap != hitUvWrap) {
        m_hasHistory = false;
        m_restirHistoryValid = false;
        m_hitUvWrap = hitUvWrap;
        UZ_LOG(Renderer, Info, "Final gather hit material UV wrap={}", hitUvWrap);
    }
    // r.GI.HitMaterial.PerMesh (doc 08 section 7.4): a superset of HitSpecular on the DXR gather only (the SDF
    // gather has no mesh identity at a hit), effective when the sibling material table is bound and both gather
    // variants of the effective UV-wrap state compiled; a change of the effective state invalidates the temporal
    // history exactly as a DXR-mode change does.
    bool hitPerMesh = params.worldGather && dxrMode != 0u && hitSpecular && HitMaterialPerMeshEnabled()
                   && params.gatherMaterialExtSrv != UINT32_MAX;
    if (hitPerMesh) {
        using Variant = PipelineLibrary::GiHitPerMeshVariant;
        const bool variantsValid =
            params.pipelines->GetGiHitPerMesh(hitUvWrap ? Variant::SsgiDxrTraceWrapUv : Variant::SsgiDxrTrace).IsValid()
            && params.pipelines->GetGiHitPerMesh(hitUvWrap ? Variant::SsgiDxrUpsampleWrapUv : Variant::SsgiDxrUpsample).IsValid();
        if (!variantsValid) {
            if (!m_loggedHitPerMeshFallback) {
                m_loggedHitPerMeshFallback = true;
                UZ_LOG(Renderer, Warning, "Final gather HitMaterial.PerMesh: a UZ_GI_HIT_PERMESH variant failed to compile (hitUvWrap={}); running the scene-constant hit-specular pipelines", hitUvWrap);
            }
            hitPerMesh = false;
        }
    }
    if (m_hitPerMesh != hitPerMesh) {
        m_hasHistory = false;
        m_restirHistoryValid = false;
        m_hitPerMesh = hitPerMesh;
        UZ_LOG(Renderer, Info, "Final gather per-mesh hit material={} minRoughness={}", hitPerMesh, HitMaterialPerMeshMinRoughness());
    }

    if (!m_resourceStatesInitialized) {
        const RHITextureHandle textures[] = {
            m_prevColorReduced, m_ssgiTrace, m_ssgiTraceAO, m_ssgiDenoised, m_ssgiDenoisedAO,
            m_ssgiHistory[0], m_ssgiHistory[1], m_ssgiHistoryAO[0], m_ssgiHistoryAO[1],
            m_historyGeometry[0], m_historyGeometry[1], m_ssgiResult, m_ssgiResultAO
        };
        RHIBarrierDesc barriers[13] = {};
        for (uint32_t i=0; i<13; ++i) {
            barriers[i].texture = textures[i];
            barriers[i].stateBefore = RHIResourceState::Common;
            barriers[i].stateAfter = RHIResourceState::ShaderResource;
        }
        cmdList->ResourceBarrier(barriers,13);
        m_resourceStatesInitialized = true;
    }
    // Pass 1: Downsample prev scene color to half-res
    if (m_stableTemporal) {
        ResetStableTemporalHistory(params);
    } else if (params.resetHistory || m_lastFrame + 1 != params.frameIndex || m_sceneRevision != params.sceneRevision) {
        m_hasHistory = false;
        m_restirHistoryValid = false;   // the reservoirs were accumulated against a frame that no longer follows
    }
    m_sceneRevision = params.sceneRevision;
    if (!params.worldGather) DispatchPrevColorReduce(cmdList, params);

    // Pass 2: SSGI trace (half-res), or the opt-in screen-space ReSTIR GI writing the same textures
    if (params.worldGather && cv_GIReSTIR->value >= 1.0f && EnsureRestirResources(params.pipelines)) {
        // The ReSTIR pipelines are not permuted in pass one (doc 06 section 8.6): their candidates and
        // re-traces are shaded without the hit-specular term.
        if (m_hitSpecular && !m_loggedHitSpecularRestir) {
            m_loggedHitSpecularRestir = true;
            UZ_LOG(Renderer, Warning, "Final gather HitSpecular not applied under r.GI.ReSTIR=1 (the ReSTIR pipelines have no UZ_GI_HIT_SPECULAR variant)");
        }
        DispatchRestir(cmdList, params);
    } else {
        m_restirHistoryValid = false;
        DispatchTrace(cmdList, params);
    }

    // Pass 3: Spatial denoise (half-res)
    DispatchSpatialDenoise(cmdList, params);

    // Pass 4: Temporal accumulation (half-res)
    DispatchTemporalAccum(cmdList, params);

    // Pass 5: Bilateral upsample (half-res -> full-res)
    DispatchUpsample(cmdList, params);

    // Flip history ping-pong for next frame
    m_historyIndex = 1 - m_historyIndex;
    m_hasProducedResult = true;
    const auto* frameConstants = static_cast<const PerFrameCB*>(params.perFrameCpuPtr);
    LogGatherActivation(params.worldGather ? frameConstants->sdfDiffuseSamples : 0u);
    m_hasHistory = true;
    m_lastFrame = params.frameIndex;
    m_lastSampleFrame = params.frameIndex;
    std::memcpy(m_previousViewProj, params.perFrameCpuPtr, sizeof(m_previousViewProj));
    if (m_stableTemporal) StoreStableTemporalState(params);
}


[[gnu::noinline]] void SSGIRenderer::SetStableTemporalMode(bool enabled) {
    m_hasHistory = false;
    m_stableTemporal = enabled;
    m_lightingHistoryRemainder = 0.0f;
}

[[gnu::noinline]] void SSGIRenderer::UpdateStableTemporalState(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    const auto* frame = static_cast<const PerFrameCB*>(params.perFrameCpuPtr);
    const bool lightingChanged = m_hasHistory
        && (std::memcmp(m_previousLighting, &frame->lightDir, sizeof(m_previousLighting)) != 0
            || (m_previousLightingGeneration != 0
                && params.lightingGeneration != m_previousLightingGeneration));
    // At alpha .05, 128 frames leave <.15% of a lighting step. Re-arm only
    // after this catch-up, rather than treating slow Monte Carlo drift as a light change.
    m_lightingHistoryRemainder = GatherLightingHistoryRemainder(
        m_lightingHistoryRemainder, lightingChanged, cv_SSGITemporalAlpha->value);
    EnsureStableTemporalTextures(cmdList);
}

[[gnu::noinline]] void SSGIRenderer::EnsureStableTemporalTextures(IRHICommandList* cmdList) {
    if (!m_historyMoments[0].IsValid()) {
        for (int i = 0; i < 2; ++i) {
            RHITextureDesc desc{};
            desc.width = m_halfWidth;
            desc.height = m_halfHeight;
            desc.format = RHIFormat::RGBA32Float;
            desc.usage = RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess;
            desc.debugName = "SSGI_HistoryMoments";
            m_historyMoments[i] = m_device->CreateTexture(desc);
            UZ_VERIFY(m_historyMoments[i].IsValid());
            m_historyMomentsSrv[i] = m_device->GetTextureSRVIndex(m_historyMoments[i]);
            m_historyMomentsUav[i] = m_device->GetTextureUAVIndex(m_historyMoments[i]);
            RHIBarrierDesc barrier{};
            barrier.texture = m_historyMoments[i];
            barrier.stateBefore = RHIResourceState::Common;
            barrier.stateAfter = RHIResourceState::ShaderResource;
            cmdList->ResourceBarrier(&barrier, 1);
            // FP16 would eventually round away small updates and falsely freeze the signal.
            desc.debugName = "SSGI_StableHistory";
            m_stableHistory[i] = m_device->CreateTexture(desc);
            UZ_VERIFY(m_stableHistory[i].IsValid());
            m_stableHistorySrv[i] = m_device->GetTextureSRVIndex(m_stableHistory[i]);
            m_stableHistoryUav[i] = m_device->GetTextureUAVIndex(m_stableHistory[i]);
            barrier.texture = m_stableHistory[i];
            cmdList->ResourceBarrier(&barrier, 1);
        }
    }
}

[[gnu::noinline]] void SSGIRenderer::ResetStableTemporalHistory(const SSGIRenderParams& params) {
    const uint32_t receiverFrame = params.receiverFrameIndex;
    const bool historyReset = params.resetHistory || m_sceneRevision != params.sceneRevision;
    if (historyReset || m_lastFrame + 1 != receiverFrame) {
        m_hasHistory = false;
    }
    // Keep the producer's existing diagnostic seed/reset behaviour; only the
    // gather reconstruction opts into the independent receiver timeline.
    if (historyReset || m_lastSampleFrame + 1 != params.frameIndex) m_restirHistoryValid = false;
}

[[gnu::noinline]] void SSGIRenderer::StoreStableTemporalState(const SSGIRenderParams& params) {
    m_lastFrame = params.receiverFrameIndex;
    const auto* frameConstants = static_cast<const PerFrameCB*>(params.perFrameCpuPtr);
    std::memcpy(m_previousCamera, &frameConstants->cameraPos, sizeof(m_previousCamera));
    std::memcpy(m_previousLighting, &frameConstants->lightDir, sizeof(m_previousLighting));
    m_previousLightingGeneration = params.lightingGeneration;
}

[[gnu::noinline]] void SSGIRenderer::FillStableTemporalHistory(uint32_t (&pad)[3], const SSGIRenderParams& params) {
    const int writeIdx = m_historyIndex;
    const int readIdx = 1 - m_historyIndex;
    const auto* frame = static_cast<const PerFrameCB*>(params.perFrameCpuPtr);
    // Projective w (the forward direction) is unaffected by TAA jitter.
    bool stationary = std::memcmp(m_previousCamera, &frame->cameraPos, sizeof(m_previousCamera)) == 0;
    stationary = stationary
        && std::memcmp(m_previousLighting, &frame->lightDir, sizeof(m_previousLighting)) == 0
        && params.lightingGeneration == m_previousLightingGeneration
        && m_lightingHistoryRemainder < 0.0015f;
    const auto* matrix = reinterpret_cast<const float*>(&frame->viewProj);
    for (int i = 3; i < 16; i += 4)
        stationary = stationary && matrix[i] == m_previousViewProj[i];
    pad[0] = stationary ? 1u : 2u;
    pad[1] = m_historyMomentsSrv[readIdx];
    pad[2] = m_historyMomentsUav[writeIdx];
}

// ─────────────────────────────────────────────────────────────────────────────
// CopyPrevSceneColor — copy HDR output for next frame
// ─────────────────────────────────────────────────────────────────────────────

void SSGIRenderer::CopyPrevSceneColor(IRHICommandList* cmdList,
                                       RHITextureHandle hdrSceneColor,
                                       uint32_t width, uint32_t height) {
    if (!m_initialized || !settings.enabled || m_worldGather) return;
    if (!hdrSceneColor.IsValid() || !m_prevSceneColor.IsValid()) return;

    UZ_PROFILE_SCOPE("SSGI::CopyPrevSceneColor");

    // Transition: HDR scene color RTV/SRV -> CopySrc
    {
        RHIBarrierDesc barrier{};
        barrier.texture     = hdrSceneColor;
        barrier.stateBefore = RHIResourceState::RenderTarget;
        barrier.stateAfter  = RHIResourceState::CopySrc;
        cmdList->ResourceBarrier(&barrier, 1);
    }

    // Transition: prev scene color -> CopyDst.
    // On the first frame the texture is in Common state (from creation);
    // on subsequent frames it is in ShaderResource (from the restore barrier below).
    {
        RHIBarrierDesc barrier{};
        barrier.texture     = m_prevSceneColor;
        barrier.stateBefore = m_hasPrevColor ? RHIResourceState::ShaderResource
                                             : RHIResourceState::Common;
        barrier.stateAfter  = RHIResourceState::CopyDst;
        cmdList->ResourceBarrier(&barrier, 1);
    }

    cmdList->CopyTexture(hdrSceneColor, m_prevSceneColor);

    // Transition back: HDR scene color CopySrc -> RenderTarget
    {
        RHIBarrierDesc barrier{};
        barrier.texture     = hdrSceneColor;
        barrier.stateBefore = RHIResourceState::CopySrc;
        barrier.stateAfter  = RHIResourceState::RenderTarget;
        cmdList->ResourceBarrier(&barrier, 1);
    }

    // Transition back: prev scene color CopyDst -> SRV
    {
        RHIBarrierDesc barrier{};
        barrier.texture     = m_prevSceneColor;
        barrier.stateBefore = RHIResourceState::CopyDst;
        barrier.stateAfter  = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(&barrier, 1);
    }

    m_hasPrevColor = true;
}

// ─────────────────────────────────────────────────────────────────────────────
// Pass 1: Previous Frame Color Reduction
// ─────────────────────────────────────────────────────────────────────────────

/// SetupPrevSceneColorReduction — mip chain of previous frame color for ray hits
void SSGIRenderer::DispatchPrevColorReduce(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_SCOPE("SSGI::PrevColorReduce");

    auto pso = params.pipelines->GetSsgiPrevColorReduce();
    if (!pso.IsValid()) return;

    // Transition reduced output to UAV
    {
        RHIBarrierDesc barrier{};
        barrier.texture     = m_prevColorReduced;
        barrier.stateBefore = RHIResourceState::ShaderResource;
        barrier.stateAfter  = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(&barrier, 1);
    }

    cmdList->SetPipeline(pso);

    // Root constants: 8 DWORDs matching PrevColorReduceRootCB
    struct PrevColorReduceRC {
        uint32_t prevColorSrvIndex;
        uint32_t outputMip0UavIndex;
        uint32_t outputMip1UavIndex;
        uint32_t outputMip2UavIndex;
        uint32_t outputMip3UavIndex;
        uint32_t outputMip4UavIndex;
        uint32_t fullWidth;
        uint32_t fullHeight;
    };
    static_assert(sizeof(PrevColorReduceRC) == 32, "Must be 8 DWORDs");

    PrevColorReduceRC rc{};
    rc.prevColorSrvIndex  = m_prevSceneColorSrv;
    rc.outputMip0UavIndex = m_prevColorReducedUav;
    // Mip 1-4 reserved for future multi-mip generation
    rc.outputMip1UavIndex = 0;
    rc.outputMip2UavIndex = 0;
    rc.outputMip3UavIndex = 0;
    rc.outputMip4UavIndex = 0;
    rc.fullWidth          = m_fullWidth;
    rc.fullHeight         = m_fullHeight;

    cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 8);

    // PerFrameCB at b1
    cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer,
                        params.perFrameOffset, params.perFrameCpuPtr,
                        params.perFrameSize);

    // UAV at descriptor table slot 4 (u0)
    cmdList->SetDescriptorTable(4, m_prevColorReducedUav);

    // Dispatch: 8x8 thread groups covering half-res output
    const uint32_t groupsX = (m_halfWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_halfHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    cmdList->Dispatch(groupsX, groupsY, 1);

    // Transition reduced output: UAV -> SRV for trace pass
    {
        RHIBarrierDesc barrier{};
        barrier.texture     = m_prevColorReduced;
        barrier.stateBefore = RHIResourceState::UnorderedAccess;
        barrier.stateAfter  = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(&barrier, 1);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Pass 2: SSGI Trace
// ─────────────────────────────────────────────────────────────────────────────

/// Main SSGI trace — screen-space ray tracing for diffuse indirect
void SSGIRenderer::DispatchTrace(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_SCOPE("SSGI::Trace");

    auto pso = m_hitSpecular
        ? (m_gatherDxrMode ? params.pipelines->GetSsgiDxrTraceHitSpecular() : params.pipelines->GetSsgiTraceHitSpecular())
        : (m_gatherDxrMode ? params.pipelines->GetSsgiDxrTrace() : params.pipelines->GetSsgiTrace());
    // r.GI.HitMaterial.WrapUv (DXR only; both variants validated in Render()): the same root constants.
    if (m_hitUvWrap)
        pso = params.pipelines->GetGiHitUvWrap(m_hitSpecular ? PipelineLibrary::GiHitUvWrapVariant::SsgiDxrTraceHitSpecular
                                                             : PipelineLibrary::GiHitUvWrapVariant::SsgiDxrTrace);
    // r.GI.HitMaterial.PerMesh (DXR + HitSpecular only; both variants validated in Render()): a superset define
    // set, so it supersedes the choices above; two more root DWORDs (the sibling table SRV, the roughness floor).
    if (m_hitPerMesh)
        pso = params.pipelines->GetGiHitPerMesh(m_hitUvWrap ? PipelineLibrary::GiHitPerMeshVariant::SsgiDxrTraceWrapUv
                                                            : PipelineLibrary::GiHitPerMeshVariant::SsgiDxrTrace);
    if (!pso.IsValid()) return;

    // Transition trace outputs to UAV
    {
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiTrace;
        barriers[0].stateBefore = RHIResourceState::ShaderResource;
        barriers[0].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[1].texture     = m_ssgiTraceAO;
        barriers[1].stateBefore = RHIResourceState::ShaderResource;
        barriers[1].stateAfter  = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(barriers, 2);
    }

    cmdList->SetPipeline(pso);

    // Root constants: 14 DWORDs matching ssgi_trace_cs.hlsl RootConstants (the 14th: Phase D stage 3),
    // + 3 under UZ_GATHER_DXR, + 1 under UZ_GI_HIT_SPECULAR (the 18th; the DXR trio is declared in that
    // variant too so the index is stable), + 2 under UZ_GI_HIT_PERMESH (the 19th and 20th).
    struct SSGITraceRC {
        uint32_t depthSrvIndex;
        uint32_t normalSrvIndex;
        uint32_t prevColorSrvIndex;
        uint32_t outputUavIndex;
        uint32_t aoOutputUavIndex;
        uint32_t packedDimensions;  // low16 = width, high16 = height
        uint32_t frameIndex;
        uint32_t hizSrvIndex;      // 0xFFFF = disabled
        uint32_t rayCount;
        uint32_t maxSteps;
        uint32_t stepSizeBits;     // float as uint bits
        uint32_t thicknessBits;    // float as uint bits
        uint32_t maxRayDistBits;   // float as uint bits (0.5 default)
        uint32_t surfaceCacheParamsSrv; // Phase D stage 3: StructuredBuffer<SurfaceCacheParams> SRV (UINT32_MAX = no cache)
        uint32_t gatherTlasSrv;
        uint32_t gatherMaterialSrv;
        uint32_t gatherDxrMode;
        uint32_t hitSpecularRoughnessBits; // r.GI.FinalGather.HitSpecular.Roughness as float bits
        uint32_t hitMaterialExtSrv;        // r.GI.HitMaterial.PerMesh: StructuredBuffer<GIMeshMaterialExtGPU> SRV (the 19th)
        uint32_t hitMinRoughnessBits;      // r.GI.HitMaterial.PerMesh.MinRoughness as float bits (the 20th)
    };
    static_assert(sizeof(SSGITraceRC) == 80, "14 legacy + 3 DXR + 1 HitSpecular + 2 PerMesh DWORDs");

    SSGITraceRC rc{};
    rc.depthSrvIndex     = params.depthSrvIndex;
    rc.normalSrvIndex    = params.normalSrvIndex;
    rc.prevColorSrvIndex = m_prevColorReducedSrv;
    rc.outputUavIndex    = m_ssgiTraceUav;
    rc.aoOutputUavIndex  = m_ssgiTraceAOUav;
    rc.packedDimensions  = (m_halfWidth & 0xFFFF) | ((m_halfHeight & 0xFFFF) << 16);
    rc.frameIndex        = params.frameIndex + static_cast<uint32_t>(cv_SampleFrameOffset->value);
    rc.hizSrvIndex       = 0xFFFF; // Hi-Z disabled for now (linear march)
    rc.rayCount          = static_cast<uint32_t>(cv_SSGIRayCount->value);
    rc.maxSteps          = static_cast<uint32_t>(cv_SSGIMaxSteps->value);
    float stepSize = cv_SSGIStepSize->value;
    float thickness = cv_SSGIThickness->value;
    float maxRayDist = 0.5f; // Could be another CVar in future
    std::memcpy(&rc.stepSizeBits, &stepSize, 4);
    std::memcpy(&rc.thicknessBits, &thickness, 4);
    std::memcpy(&rc.maxRayDistBits, &maxRayDist, 4);
    rc.surfaceCacheParamsSrv = params.surfaceCacheParamsSrv;
    rc.gatherTlasSrv = params.gatherTlasSrv;
    rc.gatherMaterialSrv = params.gatherMaterialSrv;
    rc.gatherDxrMode = m_gatherDxrMode;
    const float hitSpecularRoughness = HitSpecularRoughness();
    std::memcpy(&rc.hitSpecularRoughnessBits, &hitSpecularRoughness, 4);
    rc.hitMaterialExtSrv = params.gatherMaterialExtSrv;
    const float hitMinRoughness = HitMaterialPerMeshMinRoughness();
    std::memcpy(&rc.hitMinRoughnessBits, &hitMinRoughness, 4);

    cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc),
                              m_hitPerMesh ? 20 : (m_hitSpecular ? 18 : (m_gatherDxrMode ? 17 : 14)));

    // PerFrameCB at b1
    cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer,
                        params.perFrameOffset, params.perFrameCpuPtr,
                        params.perFrameSize);

    // UAV at descriptor table slot 4 (u0 = trace output)
    cmdList->SetDescriptorTable(4, m_ssgiTraceUav);

    const uint32_t groupsX = (m_halfWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_halfHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    cmdList->Dispatch(groupsX, groupsY, 1);

    // Transition trace outputs: UAV -> SRV for denoise pass
    {
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiTrace;
        barriers[0].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[0].stateAfter  = RHIResourceState::ShaderResource;
        barriers[1].texture     = m_ssgiTraceAO;
        barriers[1].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[1].stateAfter  = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(barriers, 2);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Pass 2 (r.GI.ReSTIR): Screen-space ReSTIR GI — initial candidates, temporal reuse,
// spatial reuse + resolve into the trace textures the plain gather writes.
// ─────────────────────────────────────────────────────────────────────────────

bool SSGIRenderer::EnsureRestirResources(PipelineLibrary* pipelines) {
    if (m_restirUnavailable || !pipelines || !m_device) return false;
    if (!pipelines->GetSsgiRestirInitial().IsValid() || !pipelines->GetSsgiRestirTemporal().IsValid()
        || !pipelines->GetSsgiRestirSpatial().IsValid()) {
        UZ_LOG(Renderer, Error, "SSGI ReSTIR GI: a pipeline failed to create; r.GI.ReSTIR stays on the plain gather");
        m_restirUnavailable = true;
        return false;
    }
    if (m_restirInitial.IsValid()) return true;

    RHIBufferDesc desc{};
    desc.stride    = sizeof(SSGIRestirReservoir);
    desc.sizeBytes = uint64_t(m_halfWidth) * m_halfHeight * desc.stride;
    desc.usage     = RHIBufferUsage::StructuredBuffer | RHIBufferUsage::UnorderedAccess;
    desc.debugName = "SSGI_RestirInitial";
    m_restirInitial = m_device->CreateBuffer(desc);
    const char* names[2] = {"SSGI_RestirHistory_0", "SSGI_RestirHistory_1"};
    for (int i = 0; i < 2; ++i) {
        desc.debugName = names[i];
        m_restirHistory[i] = m_device->CreateBuffer(desc);
    }
    if (!m_restirInitial.IsValid() || !m_restirHistory[0].IsValid() || !m_restirHistory[1].IsValid()) {
        UZ_LOG(Renderer, Error, "SSGI ReSTIR GI: failed to create the reservoir buffers ({}x{} half, {} B each); "
               "r.GI.ReSTIR stays on the plain gather", m_halfWidth, m_halfHeight, desc.stride);
        DestroyRestirBuffers();
        m_restirUnavailable = true;
        return false;
    }
    m_restirInitialUav = m_device->GetBufferUAVIndex(m_restirInitial);
    for (int i = 0; i < 2; ++i) m_restirHistoryUav[i] = m_device->GetBufferUAVIndex(m_restirHistory[i]);
    m_restirIndex = 0;
    m_restirHistoryValid = false;
    UZ_LOG(Renderer, Info, "SSGI ReSTIR GI: reservoirs created ({}x{} half, {} B each, {} KB; initial UAV={}, history UAV={}/{})",
           m_halfWidth, m_halfHeight, desc.stride, 3 * desc.sizeBytes / 1024, m_restirInitialUav,
           m_restirHistoryUav[0], m_restirHistoryUav[1]);
    return true;
}

void SSGIRenderer::DestroyRestirBuffers() {
    if (!m_device) return;
    auto destroyBuf = [this](RHIBufferHandle& buffer) {
        if (buffer.IsValid()) {
            m_device->DestroyBuffer(buffer);
            buffer = RHIBufferHandle{};
        }
    };
    destroyBuf(m_restirInitial);
    m_restirInitialUav = UINT32_MAX;
    for (int i = 0; i < 2; ++i) {
        destroyBuf(m_restirHistory[i]);
        m_restirHistoryUav[i] = UINT32_MAX;
    }
    m_restirIndex = 0;
    m_restirHistoryValid = false;
}

/// Three dispatches over the half-resolution lattice. The reservoir buffers live in the
/// unordered-access state (promoted from Common on first use, as the path tracer's reservoirs);
/// UAV barriers order the three passes and fence last frame's reads before this frame's writes.
/// The spatial pass writes the same two textures DispatchTrace writes, with the same barriers, so
/// the denoise, temporal accumulation, upsample and deferred lighting consume it unchanged.
void SSGIRenderer::DispatchRestir(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_SCOPE("SSGI::RestirGI");

    auto initialPso  = params.pipelines->GetSsgiRestirInitial();
    auto temporalPso = params.pipelines->GetSsgiRestirTemporal();
    auto spatialPso  = params.pipelines->GetSsgiRestirSpatial();
    const auto* frame = static_cast<const PerFrameCB*>(params.perFrameCpuPtr);
    UZ_VERIFY(frame != nullptr);

    const int writeIdx = m_restirIndex;
    const int readIdx  = 1 - m_restirIndex;
    // Last frame's reservoirs are reused only when the gather's own history would be: same mode,
    // consecutive frame, same field revision, no reset, and a ReSTIR frame before this one.
    const bool reuse = m_restirHistoryValid && m_hasHistory;
    const uint32_t candidates = std::clamp<uint32_t>(frame->sdfDiffuseSamples, 1u, 32u);

    SSGIRestirRootConstants rc{};
    rc.depthSrv         = params.depthSrvIndex;
    rc.normalSrv        = params.normalSrvIndex;
    rc.reservoirInUav   = UINT32_MAX;
    rc.reservoirOutUav  = UINT32_MAX;
    rc.historyUav       = UINT32_MAX;
    rc.outputUav        = UINT32_MAX;
    rc.aoOutputUav      = UINT32_MAX;
    rc.packedDimensions = (m_halfWidth & 0xFFFF) | ((m_halfHeight & 0xFFFF) << 16);
    rc.frameIndex       = params.frameIndex + static_cast<uint32_t>(cv_SampleFrameOffset->value);   // the plain trace's
    rc.flags            = reuse ? 1u : 0u;   // UZ_SSGI_RESTIR_HISTORY_VALID
    rc.candidates       = candidates;
    // The CVar counts frames; the shader caps the previous reservoir's M (candidates x frames).
    rc.maxHistory       = static_cast<uint32_t>(cv_GIReSTIRMaxHistory->value) * candidates;
    rc.spatialSamples   = static_cast<uint32_t>(cv_GIReSTIRSpatial->value);
    const float spatialRadius = cv_GIReSTIRSpatialRadius->value;
    std::memcpy(&rc.spatialRadiusBits, &spatialRadius, 4);
    rc.surfaceCacheParamsSrv = params.surfaceCacheParamsSrv;   // Phase D stage 3 (UINT32_MAX = no cache)
    // GI-05: the temporal pass reprojects through the GBuffer velocity when r.SSGI.TemporalVelocity is on
    // (UINT32_MAX = the previous view-projection alone, as before).
    rc.velocitySrv = TemporalVelocitySrv(params);

    const uint32_t groupsX = (m_halfWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_halfHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    auto uavBarrier = [cmdList](RHIBufferHandle buffer) {
        RHIBarrierDesc barrier{};
        barrier.buffer      = buffer;
        barrier.stateBefore = RHIResourceState::UnorderedAccess;
        barrier.stateAfter  = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(&barrier, 1);
    };
    auto bindFrame = [&]() {
        cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), sizeof(rc) / sizeof(uint32_t));
        cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer, params.perFrameOffset,
                            params.perFrameCpuPtr, params.perFrameSize);
        cmdList->SetDescriptorTable(4, m_ssgiTraceUav);
    };

    // Last frame's temporal and spatial reads of every reservoir buffer complete before the writes below.
    uavBarrier(m_restirInitial);
    uavBarrier(m_restirHistory[0]);
    uavBarrier(m_restirHistory[1]);

    // Pass A: the gather's N cosine rays streamed into one reservoir per pixel.
    {
        UZ_PROFILE_SCOPE("SSGI::RestirInitial");
        cmdList->SetPipeline(initialPso);
        rc.reservoirOutUav = m_restirInitialUav;
        bindFrame();
        cmdList->Dispatch(groupsX, groupsY, 1);
        uavBarrier(m_restirInitial);
    }

    // Pass B: temporal reuse of last frame's reservoir at the reprojected pixel (b2 = HistoryCB:
    // the previous jittered view-projection and the change boxes, as the temporal accumulation).
    {
        UZ_PROFILE_SCOPE("SSGI::RestirTemporal");
        cmdList->SetPipeline(temporalPso);
        rc.reservoirInUav  = m_restirInitialUav;
        rc.reservoirOutUav = m_restirHistoryUav[writeIdx];
        rc.historyUav      = m_restirHistoryUav[readIdx];
        bindFrame();
        HistoryCB history{};
        FillHistoryCB(history, m_previousViewProj, m_previousRegions, params.changedRegions);
        auto historyAllocation = params.cbRing->Allocate(sizeof(HistoryCB));
        UZ_VERIFY(historyAllocation.cpuPtr != nullptr);
        std::memcpy(historyAllocation.cpuPtr, &history, sizeof(HistoryCB));
        cmdList->SetRootCBV(kSlotPerObject, historyAllocation.bufferHandle, historyAllocation.offsetBytes,
                            historyAllocation.cpuPtr, sizeof(HistoryCB));
        cmdList->Dispatch(groupsX, groupsY, 1);
        uavBarrier(m_restirHistory[writeIdx]);
    }

    // Pass C: spatial reuse + resolve into the trace textures (the plain trace's outputs and barriers).
    {
        UZ_PROFILE_SCOPE("SSGI::RestirSpatial");
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiTrace;
        barriers[0].stateBefore = RHIResourceState::ShaderResource;
        barriers[0].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[1].texture     = m_ssgiTraceAO;
        barriers[1].stateBefore = RHIResourceState::ShaderResource;
        barriers[1].stateAfter  = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(barriers, 2);

        cmdList->SetPipeline(spatialPso);
        rc.reservoirInUav  = m_restirHistoryUav[writeIdx];
        rc.reservoirOutUav = UINT32_MAX;
        rc.historyUav      = UINT32_MAX;
        rc.outputUav       = m_ssgiTraceUav;
        rc.aoOutputUav     = m_ssgiTraceAOUav;
        bindFrame();
        cmdList->Dispatch(groupsX, groupsY, 1);

        barriers[0].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[0].stateAfter  = RHIResourceState::ShaderResource;
        barriers[1].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[1].stateAfter  = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(barriers, 2);
    }

    if (!m_restirHistoryValid) {
        UZ_LOG(Renderer, Info, "SSGI ReSTIR GI: dispatched (candidates={} maxHistory={} frames spatial={} radius={} px reuse={})",
               candidates, static_cast<uint32_t>(cv_GIReSTIRMaxHistory->value), rc.spatialSamples,
               spatialRadius, reuse);
    }
    m_restirIndex = readIdx;        // next frame writes the other buffer and reads this one
    m_restirHistoryValid = true;
}

// ─────────────────────────────────────────────────────────────────────────────
// Pass 3: Spatial Denoise
// ─────────────────────────────────────────────────────────────────────────────

/// Spatial denoise dispatch — edge-preserving bilateral filter
void SSGIRenderer::DispatchSpatialDenoise(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_SCOPE("SSGI::SpatialDenoise");

    auto pso = params.pipelines->GetSsgiSpatialDenoise();
    if (!pso.IsValid()) return;

    // Transition denoised outputs to UAV
    {
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiDenoised;
        barriers[0].stateBefore = RHIResourceState::ShaderResource;
        barriers[0].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[1].texture     = m_ssgiDenoisedAO;
        barriers[1].stateBefore = RHIResourceState::ShaderResource;
        barriers[1].stateAfter  = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(barriers, 2);
    }

    cmdList->SetPipeline(pso);

    // Root constants: 11 DWORDs matching ssgi_spatial_denoise_cs.hlsl
    struct SpatialDenoiseRC {
        uint32_t inputSrvIndex;
        uint32_t aoInputSrvIndex;
        uint32_t depthSrvIndex;
        uint32_t normalSrvIndex;
        uint32_t outputUavIndex;
        uint32_t aoOutputUavIndex;
        uint32_t texWidth;
        uint32_t texHeight;
        uint32_t sigmaDepthBits;
        uint32_t sigmaNormalBits;
        uint32_t sigmaLuminanceBits;
    };
    static_assert(sizeof(SpatialDenoiseRC) == 44, "Must be 11 DWORDs");

    static auto* cv_SigmaDepth = UZ_CVAR_FLOAT("r.SSGI.SpatialSigmaDepth", 1.0f, "Spatial denoise depth sigma", 0.1f, 10.0f);
    static auto* cv_SigmaNormal = UZ_CVAR_FLOAT("r.SSGI.SpatialSigmaNormal", 128.0f, "Spatial denoise normal sigma", 8.0f, 512.0f);
    static auto* cv_SigmaLum = UZ_CVAR_FLOAT("r.SSGI.SpatialSigmaLuminance", 4.0f, "Spatial denoise luminance sigma", 0.5f, 16.0f);

    SpatialDenoiseRC rc{};
    rc.inputSrvIndex    = m_ssgiTraceSrv;
    rc.aoInputSrvIndex  = m_ssgiTraceAOSrv;
    rc.depthSrvIndex    = params.depthSrvIndex;
    rc.normalSrvIndex   = params.normalSrvIndex;
    rc.outputUavIndex   = m_ssgiDenoisedUav;
    rc.aoOutputUavIndex = m_ssgiDenoisedAOUav;
    rc.texWidth         = m_halfWidth;
    rc.texHeight        = m_halfHeight;
    float sd = cv_SigmaDepth->value, sn = cv_SigmaNormal->value, sl = cv_SigmaLum->value;
    std::memcpy(&rc.sigmaDepthBits, &sd, 4);
    std::memcpy(&rc.sigmaNormalBits, &sn, 4);
    std::memcpy(&rc.sigmaLuminanceBits, &sl, 4);

    cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 11);

    cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer,
                        params.perFrameOffset, params.perFrameCpuPtr,
                        params.perFrameSize);

    cmdList->SetDescriptorTable(4, m_ssgiDenoisedUav);

    const uint32_t groupsX = (m_halfWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_halfHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    cmdList->Dispatch(groupsX, groupsY, 1);

    // Transition denoised outputs: UAV -> SRV for temporal pass
    {
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiDenoised;
        barriers[0].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[0].stateAfter  = RHIResourceState::ShaderResource;
        barriers[1].texture     = m_ssgiDenoisedAO;
        barriers[1].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[1].stateAfter  = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(barriers, 2);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Pass 4: Temporal Accumulation
// ─────────────────────────────────────────────────────────────────────────────

/// Temporal accumulation dispatch — history reprojection + blend
void SSGIRenderer::DispatchTemporalAccum(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_SCOPE("SSGI::TemporalAccum");

    if (m_stableTemporal) {
        DispatchStableTemporalAccum(cmdList, params);
        return;
    }

    auto pso = params.pipelines->GetSsgiTemporalAccum();
    if (!pso.IsValid()) return;

    // Write index = current m_historyIndex, read index = 1 - m_historyIndex
    const int writeIdx = m_historyIndex;
    const int readIdx  = 1 - m_historyIndex;

    // Transition write targets to UAV, read targets to SRV
    {
        RHIBarrierDesc barriers[3] = {};
        barriers[0].texture     = m_ssgiHistory[writeIdx];
        barriers[0].stateBefore = RHIResourceState::ShaderResource;
        barriers[0].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[1].texture     = m_ssgiHistoryAO[writeIdx];
        barriers[1].stateBefore = RHIResourceState::ShaderResource;
        barriers[1].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[2].texture = m_historyGeometry[writeIdx];
        barriers[2].stateBefore = barriers[0].stateBefore;
        barriers[2].stateAfter = barriers[0].stateAfter;
        cmdList->ResourceBarrier(barriers, 3);
    }

    cmdList->SetPipeline(pso);

    // Sixteen DWORDs plus the previous jittered view-projection at b2.
    struct TemporalAccumRC {
        uint32_t currentSrvIndex;
        uint32_t currentAOSrvIndex;
        uint32_t historySrvIndex;
        uint32_t historyAOSrvIndex;
        uint32_t velocitySrvIndex;
        uint32_t outputUavIndex;
        uint32_t aoOutputUavIndex;
        uint32_t packedDimensions;  // low 16 = width, high 16 = height
        uint32_t temporalAlphaBits;
        uint32_t varianceClipGammaBits;
        uint32_t depthSrv;
        uint32_t normalSrv;
        uint32_t historyGeometrySrv;
        uint32_t geometryUav;
        uint32_t historyValid;
        uint32_t temporalFlags;     // UZ_SSGI_TEMPORAL_* (GI-05)
    };
    static_assert(sizeof(TemporalAccumRC) == 64, "Must fit 16 root DWORDs");

    HistoryCB history{};
    FillHistoryCB(history, m_previousViewProj, m_previousRegions, params.changedRegions);
    m_previousRegions = params.changedRegions ? *params.changedRegions : std::vector<GlobalDistanceField::ChangedRegion>{};
    auto historyAllocation = params.cbRing->Allocate(sizeof(HistoryCB));
    UZ_VERIFY(historyAllocation.cpuPtr != nullptr);
    std::memcpy(historyAllocation.cpuPtr, &history, sizeof(HistoryCB));
    cmdList->SetRootCBV(kSlotPerObject, historyAllocation.bufferHandle, historyAllocation.offsetBytes,
                       historyAllocation.cpuPtr, sizeof(HistoryCB));
    TemporalAccumRC rc{};
    rc.depthSrv = params.depthSrvIndex;
    rc.normalSrv = params.normalSrvIndex;
    rc.historyGeometrySrv = m_historyGeometrySrv[readIdx];
    rc.geometryUav = m_historyGeometryUav[writeIdx];
    rc.historyValid = m_hasHistory ? 1u : 0u;
    rc.currentSrvIndex   = m_ssgiDenoisedSrv;
    rc.currentAOSrvIndex = m_ssgiDenoisedAOSrv;
    rc.historySrvIndex   = m_ssgiHistorySrv[readIdx];
    rc.historyAOSrvIndex = m_ssgiHistoryAOSrv[readIdx];
    rc.velocitySrvIndex  = params.velocitySrvIndex;
    rc.outputUavIndex    = m_ssgiHistoryUav[writeIdx];
    rc.aoOutputUavIndex  = m_ssgiHistoryAOUav[writeIdx];
    rc.packedDimensions  = (m_halfWidth & 0xFFFF) | ((m_halfHeight & 0xFFFF) << 16);
    rc.temporalFlags     = TemporalFlags(params);
    float temporalAlpha = cv_SSGITemporalAlpha->value;
    float varClipGamma = cv_SSGITemporalClampGamma->value; // r.SSGI.TemporalClampGamma, 0 = off (GI-05)
    std::memcpy(&rc.temporalAlphaBits, &temporalAlpha, 4);
    std::memcpy(&rc.varianceClipGammaBits, &varClipGamma, 4);

    cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 16);

    cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer,
                        params.perFrameOffset, params.perFrameCpuPtr,
                        params.perFrameSize);

    cmdList->SetDescriptorTable(4, m_ssgiHistoryUav[writeIdx]);

    const uint32_t groupsX = (m_halfWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_halfHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    cmdList->Dispatch(groupsX, groupsY, 1);

    // Transition write targets: UAV -> SRV for upsample pass
    {
        RHIBarrierDesc barriers[3] = {};
        barriers[0].texture     = m_ssgiHistory[writeIdx];
        barriers[0].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[0].stateAfter  = RHIResourceState::ShaderResource;
        barriers[1].texture     = m_ssgiHistoryAO[writeIdx];
        barriers[1].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[1].stateAfter  = RHIResourceState::ShaderResource;
        barriers[2].texture = m_historyGeometry[writeIdx];
        barriers[2].stateBefore = barriers[0].stateBefore;
        barriers[2].stateAfter = barriers[0].stateAfter;
        cmdList->ResourceBarrier(barriers, 3);
    }
}


[[gnu::noinline]] void SSGIRenderer::DispatchStableTemporalAccum(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    auto pso = m_stableTemporal ? params.pipelines->GetSsgiStableTemporalAccum()
                               : params.pipelines->GetSsgiTemporalAccum();
    if (!pso.IsValid()) return;

    // Write index = current m_historyIndex, read index = 1 - m_historyIndex
    const int writeIdx = m_historyIndex;
    const int readIdx  = 1 - m_historyIndex;
    if (m_stableTemporal) {
        RHIBarrierDesc barrier{};
        barrier.texture = m_historyMoments[writeIdx];
        barrier.stateBefore = RHIResourceState::ShaderResource;
        barrier.stateAfter = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(&barrier, 1);
    }

    // Transition write targets to UAV, read targets to SRV
    {
        RHIBarrierDesc barriers[3] = {};
        barriers[0].texture     = m_stableTemporal ? m_stableHistory[writeIdx] : m_ssgiHistory[writeIdx];
        barriers[0].stateBefore = RHIResourceState::ShaderResource;
        barriers[0].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[1].texture     = m_ssgiHistoryAO[writeIdx];
        barriers[1].stateBefore = RHIResourceState::ShaderResource;
        barriers[1].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[2].texture = m_historyGeometry[writeIdx];
        barriers[2].stateBefore = barriers[0].stateBefore;
        barriers[2].stateAfter = barriers[0].stateAfter;
        cmdList->ResourceBarrier(barriers, 3);
    }

    cmdList->SetPipeline(pso);

    // Sixteen DWORDs plus the previous jittered view-projection at b2.
    struct TemporalAccumRC {
        uint32_t currentSrvIndex;
        uint32_t currentAOSrvIndex;
        uint32_t historySrvIndex;
        uint32_t historyAOSrvIndex;
        uint32_t velocitySrvIndex;
        uint32_t outputUavIndex;
        uint32_t aoOutputUavIndex;
        uint32_t packedDimensions;  // low 16 = width, high 16 = height
        uint32_t temporalAlphaBits;
        uint32_t varianceClipGammaBits;
        uint32_t depthSrv;
        uint32_t normalSrv;
        uint32_t historyGeometrySrv;
        uint32_t geometryUav;
        uint32_t historyValid;
        uint32_t temporalFlags;     // UZ_SSGI_TEMPORAL_* (GI-05)
    };
    static_assert(sizeof(TemporalAccumRC) == 64, "Must fit 16 root DWORDs");

    HistoryCB history{};
    FillHistoryCB(history, m_previousViewProj, m_previousRegions, params.changedRegions);
    if (m_stableTemporal) FillStableTemporalHistory(history._pad, params);
    m_previousRegions = params.changedRegions ? *params.changedRegions : std::vector<GlobalDistanceField::ChangedRegion>{};
    auto historyAllocation = params.cbRing->Allocate(sizeof(HistoryCB));
    UZ_VERIFY(historyAllocation.cpuPtr != nullptr);
    std::memcpy(historyAllocation.cpuPtr, &history, sizeof(HistoryCB));
    cmdList->SetRootCBV(kSlotPerObject, historyAllocation.bufferHandle, historyAllocation.offsetBytes,
                       historyAllocation.cpuPtr, sizeof(HistoryCB));
    TemporalAccumRC rc{};
    rc.depthSrv = params.depthSrvIndex;
    rc.normalSrv = params.normalSrvIndex;
    rc.historyGeometrySrv = m_historyGeometrySrv[readIdx];
    rc.geometryUav = m_historyGeometryUav[writeIdx];
    rc.historyValid = m_hasHistory ? 1u : 0u;
    rc.currentSrvIndex   = m_ssgiDenoisedSrv;
    rc.currentAOSrvIndex = m_ssgiDenoisedAOSrv;
    rc.historySrvIndex   = m_stableTemporal ? m_stableHistorySrv[readIdx] : m_ssgiHistorySrv[readIdx];
    rc.historyAOSrvIndex = m_ssgiHistoryAOSrv[readIdx];
    rc.velocitySrvIndex  = params.velocitySrvIndex;
    rc.outputUavIndex    = m_stableTemporal ? m_stableHistoryUav[writeIdx] : m_ssgiHistoryUav[writeIdx];
    rc.aoOutputUavIndex  = m_ssgiHistoryAOUav[writeIdx];
    rc.packedDimensions  = (m_halfWidth & 0xFFFF) | ((m_halfHeight & 0xFFFF) << 16);
    rc.temporalFlags     = TemporalFlags(params);
    float temporalAlpha = cv_SSGITemporalAlpha->value;
    float varClipGamma = cv_SSGITemporalClampGamma->value; // r.SSGI.TemporalClampGamma, 0 = off (GI-05)
    std::memcpy(&rc.temporalAlphaBits, &temporalAlpha, 4);
    std::memcpy(&rc.varianceClipGammaBits, &varClipGamma, 4);

    cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc), 16);

    cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer,
                        params.perFrameOffset, params.perFrameCpuPtr,
                        params.perFrameSize);

    cmdList->SetDescriptorTable(4, rc.outputUavIndex);

    const uint32_t groupsX = (m_halfWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_halfHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    cmdList->Dispatch(groupsX, groupsY, 1);

    // Transition write targets: UAV -> SRV for upsample pass
    if (m_stableTemporal) {
        RHIBarrierDesc barrier{};
        barrier.texture = m_historyMoments[writeIdx];
        barrier.stateBefore = RHIResourceState::UnorderedAccess;
        barrier.stateAfter = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(&barrier, 1);
    }
    {
        RHIBarrierDesc barriers[3] = {};
        barriers[0].texture     = m_stableTemporal ? m_stableHistory[writeIdx] : m_ssgiHistory[writeIdx];
        barriers[0].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[0].stateAfter  = RHIResourceState::ShaderResource;
        barriers[1].texture     = m_ssgiHistoryAO[writeIdx];
        barriers[1].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[1].stateAfter  = RHIResourceState::ShaderResource;
        barriers[2].texture = m_historyGeometry[writeIdx];
        barriers[2].stateBefore = barriers[0].stateBefore;
        barriers[2].stateAfter = barriers[0].stateAfter;
        cmdList->ResourceBarrier(barriers, 3);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Pass 5: Bilateral Upsample
// ─────────────────────────────────────────────────────────────────────────────

/// DIM_UPSCALE_DIFFUSE_INDIRECT — bilateral upsample from half-res to full-res
void SSGIRenderer::DispatchUpsample(IRHICommandList* cmdList, const SSGIRenderParams& params) {
    UZ_PROFILE_SCOPE("SSGI::BilateralUpsample");

    auto pso = m_hitSpecular
        ? (m_gatherDxrMode ? params.pipelines->GetSsgiDxrUpsampleHitSpecular() : params.pipelines->GetSsgiUpsampleHitSpecular())
        : (m_gatherDxrMode ? params.pipelines->GetSsgiDxrUpsample() : params.pipelines->GetSsgiBilateralUpsample());
    // r.GI.HitMaterial.WrapUv (DXR only; both variants validated in Render()): the same root constants.
    if (m_hitUvWrap)
        pso = params.pipelines->GetGiHitUvWrap(m_hitSpecular ? PipelineLibrary::GiHitUvWrapVariant::SsgiDxrUpsampleHitSpecular
                                                             : PipelineLibrary::GiHitUvWrapVariant::SsgiDxrUpsample);
    // r.GI.HitMaterial.PerMesh (DXR + HitSpecular only; both variants validated in Render()): supersedes the above.
    if (m_hitPerMesh)
        pso = params.pipelines->GetGiHitPerMesh(m_hitUvWrap ? PipelineLibrary::GiHitPerMeshVariant::SsgiDxrUpsampleWrapUv
                                                            : PipelineLibrary::GiHitPerMeshVariant::SsgiDxrUpsample);
    if (!pso.IsValid()) return;

    const int readIdx = m_historyIndex; // Just written by temporal pass

    // Transition full-res outputs to UAV
    {
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiResult;
        barriers[0].stateBefore = RHIResourceState::ShaderResource;
        barriers[0].stateAfter  = RHIResourceState::UnorderedAccess;
        barriers[1].texture     = m_ssgiResultAO;
        barriers[1].stateBefore = RHIResourceState::ShaderResource;
        barriers[1].stateAfter  = RHIResourceState::UnorderedAccess;
        cmdList->ResourceBarrier(barriers, 2);
    }

    cmdList->SetPipeline(pso);

    // Root constants: 10 DWORDs matching ssgi_upsample_cs.hlsl, + 3 under UZ_GATHER_DXR, + 1 under
    // UZ_GI_HIT_SPECULAR (the 14th; the DXR trio is declared in that variant too so the index is stable),
    // + 2 under UZ_GI_HIT_PERMESH (the 15th and 16th)
    struct UpsampleRC {
        uint32_t ssgiHalfSrvIndex;
        uint32_t ssgiAOHalfSrvIndex;
        uint32_t depthFullSrvIndex;
        uint32_t normalFullSrvIndex;
        uint32_t outputUavIndex;
        uint32_t aoOutputUavIndex;
        uint32_t fullWidth;
        uint32_t fullHeight;
        uint32_t depthSigmaBits;
        uint32_t normalPowerBits;
        uint32_t gatherTlasSrv;
        uint32_t gatherMaterialSrv;
        uint32_t gatherDxrMode;
        uint32_t hitSpecularRoughnessBits; // r.GI.FinalGather.HitSpecular.Roughness as float bits
        uint32_t hitMaterialExtSrv;        // r.GI.HitMaterial.PerMesh: StructuredBuffer<GIMeshMaterialExtGPU> SRV (the 15th)
        uint32_t hitMinRoughnessBits;      // r.GI.HitMaterial.PerMesh.MinRoughness as float bits (the 16th)
    };
    static_assert(sizeof(UpsampleRC) == 64, "10 legacy + 3 DXR + 1 HitSpecular + 2 PerMesh DWORDs");

    static auto* cv_UpsDepthSigma = UZ_CVAR_FLOAT("r.SSGI.UpsampleDepthSigma", 0.5f, "Upsample depth weight sigma", 0.1f, 2.0f);
    static auto* cv_UpsNormalPow  = UZ_CVAR_FLOAT("r.SSGI.UpsampleNormalSigma", 32.0f, "Upsample normal cosine power", 4.0f, 128.0f);

    UpsampleRC rc{};
    rc.ssgiHalfSrvIndex   = m_stableTemporal ? m_stableHistorySrv[readIdx] : m_ssgiHistorySrv[readIdx];
    rc.ssgiAOHalfSrvIndex = m_ssgiHistoryAOSrv[readIdx];
    rc.depthFullSrvIndex  = params.depthSrvIndex;
    rc.normalFullSrvIndex = params.normalSrvIndex;
    rc.outputUavIndex     = m_ssgiResultUav;
    rc.aoOutputUavIndex   = m_ssgiResultAOUav;
    rc.fullWidth          = m_fullWidth;
    rc.fullHeight         = m_fullHeight;
    float ds = cv_UpsDepthSigma->value, np = cv_UpsNormalPow->value;
    std::memcpy(&rc.depthSigmaBits, &ds, 4);
    std::memcpy(&rc.normalPowerBits, &np, 4);
    rc.gatherTlasSrv = params.gatherTlasSrv;
    rc.gatherMaterialSrv = params.gatherMaterialSrv;
    rc.gatherDxrMode = m_gatherDxrMode;
    const float hitSpecularRoughness = HitSpecularRoughness();
    std::memcpy(&rc.hitSpecularRoughnessBits, &hitSpecularRoughness, 4);
    rc.hitMaterialExtSrv = params.gatherMaterialExtSrv;
    const float hitMinRoughness = HitMaterialPerMeshMinRoughness();
    std::memcpy(&rc.hitMinRoughnessBits, &hitMinRoughness, 4);

    cmdList->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&rc),
                              m_hitPerMesh ? 16 : (m_hitSpecular ? 14 : (m_gatherDxrMode ? 13 : 10)));

    cmdList->SetRootCBV(kSlotPerFrame, params.perFrameBuffer,
                        params.perFrameOffset, params.perFrameCpuPtr,
                        params.perFrameSize);

    cmdList->SetDescriptorTable(4, m_ssgiResultUav);

    const uint32_t groupsX = (m_fullWidth  + kThreadGroupSize - 1) / kThreadGroupSize;
    const uint32_t groupsY = (m_fullHeight + kThreadGroupSize - 1) / kThreadGroupSize;
    cmdList->Dispatch(groupsX, groupsY, 1);

    // Transition full-res outputs: UAV -> SRV for deferred lighting
    {
        RHIBarrierDesc barriers[2] = {};
        barriers[0].texture     = m_ssgiResult;
        barriers[0].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[0].stateAfter  = RHIResourceState::ShaderResource;
        barriers[1].texture     = m_ssgiResultAO;
        barriers[1].stateBefore = RHIResourceState::UnorderedAccess;
        barriers[1].stateAfter  = RHIResourceState::ShaderResource;
        cmdList->ResourceBarrier(barriers, 2);
    }
}

} // namespace uz
