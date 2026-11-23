/// UzEngine Atmosphere Renderer — Implementation.
///
/// Registers sky atmosphere render graph passes and handles post-frame
/// IBL bake + SH projection.

#include "atmosphere_renderer.h"
#include "env_map_sampler.h"

#include "world.h"
#include "camera.h"
#include "pipeline_library.h"
#include "render_graph_builder.h"
#include "render_graph_states.h"
#include "sky_atmosphere_component.h"
#include "sky_atmosphere_pass.h"
#include "transmittance_lut_pass.h"
#include "aerial_perspective_volume_pass.h"
#include "sky_cubemap_capture_pass.h"
#include "sky_cubemap_capture_ps_pass.h"
#include "hdri_skybox_pass.h"
#include "light_component.h"
#include "color_utils.h"
#include "ibl_baker.h"
#include "sh_projection.h"
#include "log.h"
#include "rhi.h"
#include "cvar.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

UZ_DECLARE_LOG_CATEGORY(Renderer);

// ── CVars ────────────────────────────────────────────────────────────────
// r.AerialPerspective is registered once, in frame_constants.cpp (default false). A second
// registration here with default true made the effective default depend on static-init order.
// Sky IBL re-bake (block A.5): what counts as a change of the sun, and how often a bake may run.
static auto* cv_SkyRebakeAngleDeg  = UZ_CVAR_FLOAT("r.SkyLight.RebakeAngleDeg", 0.25f, "Re-bake the sky IBL when the sun direction moved by more than this (degrees)", 0.01f, 30.f);
static auto* cv_SkyRebakeIntensity = UZ_CVAR_FLOAT("r.SkyLight.RebakeIntensityDelta", 0.01f, "Re-bake the sky IBL when the sky sun colour changed by more than this (relative)", 0.001f, 1.f);
static auto* cv_SkyRebakeInterval  = UZ_CVAR_INT("r.SkyLight.RebakeMinInterval", 30, "Minimum sky passes between two IBL bakes (each bake stalls on WaitIdle)", 1, 3600);
static auto* cv_ScatteringLut = UZ_CVAR_BOOL("r.ScatteringLut", false, "Use Bruneton 3D scattering LUT for sky (experimental)");

namespace uz {

// ─────────────────────────────────────────────────────────────────────────────
// AddAtmospherePasses
// ─────────────────────────────────────────────────────────────────────────────

void AddAtmospherePasses(
    rg::RgBuilder& rgBuilder,
    rg::RgResourceId hdrRes,
    rg::RgResourceId depthRes,
    const CBAllocation& perFrameAlloc,
    const AtmosphereFrameContext& ctx)
{
    if (!ctx.world) return;

    // ── HDRI skybox path — replaces procedural sky entirely ─────────────
    // When an external HDRI environment map is active, skip all procedural
    // atmosphere passes (transmittance LUT, multi-scatter LUT, sky cubemap
    // capture, aerial perspective) and render the HDRI cubemap directly as
    // the sky background. The HDRI cubemap was already baked into IBL maps
    // during SetHDRIEnvironment().
    // r.HDRISkybox 0 (HdriSkyboxMode::Off) skips only this pass: the procedural
    // passes below run instead, and their capture / re-bake stay suppressed by
    // ctx.hdriActive, so the IBL keeps the HDRI.
    static const CVar* cvHdriSkybox = CVarRegistry::Get().Find("r.HDRISkybox");
    const bool hdriSkyboxOn = cvHdriSkybox == nullptr
        || static_cast<int>(cvHdriSkybox->value) != static_cast<int>(HdriSkyboxMode::Off);
    if (ctx.hdriActive && ctx.hdriCubemapSrv != UINT32_MAX && hdriSkyboxOn) {
        auto hdriPipeline = ctx.pipelines->GetHdriSkybox();
        if (hdriPipeline.IsValid()) {
            HdriSkyboxPassDesc hdriDesc{};
            hdriDesc.backbuffer      = hdrRes;
            hdriDesc.depthGBuffer    = depthRes;
            hdriDesc.perFrameAlloc   = perFrameAlloc;
            hdriDesc.pipeline        = hdriPipeline;
            hdriDesc.depthSrvIndex   = ctx.depthSrvIndex;
            hdriDesc.depthTexture    = ctx.depthTexture;
            hdriDesc.cubemapSrvIndex = ctx.hdriCubemapSrv;
            hdriDesc.cubemapTexture  = ctx.hdriCubemapTex;
            hdriDesc.bindless        = ctx.bindless;
            hdriDesc.viewportWidth   = ctx.vpWidth;
            hdriDesc.viewportHeight  = ctx.vpHeight;
            AddHdriSkyboxPass(rgBuilder, hdriDesc);
        } else {
            UZ_LOG(Renderer, Error,
                   "AddAtmospherePasses: HdriSkybox pipeline creation failed — "
                   "sky will be black");
        }
        return;  // No procedural atmosphere passes needed when HDRI is active
    }

    auto skyView = ctx.world->GetRegistry().view<SkyAtmosphereComponent>();
    for (auto enttEntity : skyView) {
        auto& skyComp = skyView.get<SkyAtmosphereComponent>(enttEntity);
        if (!skyComp.enabled) continue;

        // ── Transmittance LUT — import every frame so RG can track state ──
        rg::RgResourceId lutRes;
        if (ctx.transmittanceLut.IsValid()) {
            lutRes = rgBuilder.ImportTrackedTexture("TransmittanceLUT",
                ctx.transmittanceLut);
        }

        if (*ctx.transmittanceLutDirty && ctx.transmittanceLut.IsValid()
                && ctx.transmittanceLutUav != UINT32_MAX) {
            TransmittanceLutRootConstants lutRC{};
            lutRC.rayleighBetaX  = skyComp.rayleighScattering.x;
            lutRC.rayleighBetaY  = skyComp.rayleighScattering.y;
            lutRC.rayleighBetaZ  = skyComp.rayleighScattering.z;
            lutRC.rayleighScaleH = skyComp.rayleighScaleHeightKm;
            lutRC.mieBeta        = skyComp.mieScattering;
            lutRC.mieScaleH      = skyComp.mieScaleHeightKm;
            lutRC.bottomRadiusKm = skyComp.bottomRadiusKm;
            lutRC.topRadiusKm    = skyComp.bottomRadiusKm + skyComp.atmosphereHeightKm;

            // ── Ozone CBV for transmittance LUT ───────────────────────
            // Convert ozone tent distribution to linear piecewise coefficients.
            TransmittanceLutOzoneCB ozoneCB{};
            {
                const float px    = skyComp.ozoneTipAltitude;
                const float py    = skyComp.ozoneTipValue;
                const float width = skyComp.ozoneWidth;
                if (width > 0.f && py > 0.f) {
                    const float slope = py / width;
                    ozoneCB.absorptionR = skyComp.ozoneAbsorption.x;
                    ozoneCB.absorptionG = skyComp.ozoneAbsorption.y;
                    ozoneCB.absorptionB = skyComp.ozoneAbsorption.z;
                    ozoneCB.layerWidth  = px;
                    ozoneCB.linTerm0    =  slope;
                    ozoneCB.constTerm0  = py - px * slope;
                    ozoneCB.linTerm1    = -slope;
                    ozoneCB.constTerm1  = py - px * (-slope);
                }
            }
            CBAllocation ozoneAlloc = ctx.cbRing->Allocate(sizeof(TransmittanceLutOzoneCB));
            std::memcpy(ozoneAlloc.cpuPtr, &ozoneCB, sizeof(TransmittanceLutOzoneCB));

            TransmittanceLutPassDesc lutPassDesc{};
            lutPassDesc.lutTarget      = lutRes;
            lutPassDesc.pipeline       = ctx.pipelines->GetTransmittanceLut();
            lutPassDesc.rootConstants  = lutRC;
            lutPassDesc.lutUavIndex    = ctx.transmittanceLutUav;
            lutPassDesc.ozoneCbAlloc   = ozoneAlloc;
            AddTransmittanceLutPass(rgBuilder, lutPassDesc);

            *ctx.transmittanceLutDirty  = false;
            *ctx.transmittanceLutFilled = true;
        }

        // ── Compute atmosphere sun parameters ─────────────────────────────
        const Vec3& sunDir   = *ctx.sunDir;
        const Vec3& sunColor = *ctx.sunColor;
        Vec3 skySunColor = skyComp.sunIlluminance;
        float skySunAngularRadius = skyComp.sunAngularRadius;
        float skySunDiskIntensity = skyComp.sunDiskIntensity;

        {
            auto dirView2 = ctx.world->GetRegistry().view<DirectionalLightComponent>();
            for (auto e2 : dirView2) {
                auto& dl2 = dirView2.get<DirectionalLightComponent>(e2);
                if (dl2.atmosphereSunLight && dl2.atmosphereSunLightIndex == 0) {
                    Vec3 lightTint = dl2.color;
                    if (dl2.useTemperature) {
                        lightTint = lightTint * KelvinToRgb(dl2.temperature);
                    }
                    skySunColor = skyComp.sunIlluminance * lightTint;
                    static constexpr float kDegToRad2 = 3.14159265358979323846f / 180.f;
                    skySunAngularRadius = dl2.lightSourceAngle * 0.5f * kDegToRad2;
                    // Sun disk intensity uses the component's artistic control,
                    // NOT the directional light intensity (which would double-multiply
                    // with sunIlluminance, producing HDR values of 200+).
                    skySunDiskIntensity = skyComp.sunDiskIntensity;
                    break;
                }
            }
        }

        if (ctx.skySunIlluminance) *ctx.skySunIlluminance = skySunColor;

        // ── Sky Cubemap Capture (for IBL) ─────────────────────────────────
        // Two paths: compute shader (bindless, SM6.6) or pixel shader (SM5).
        // The compute path dispatches all 6 faces in a single call via
        // ResourceDescriptorHeap. The PS path draws 6 fullscreen triangles
        // with explicit register(t0) binding — no bindless required.
        //
        // When HDRI is active, the HDRI cubemap is used directly for IBL —
        // skip the procedural sky cubemap capture entirely.
        // ── Sky IBL re-bake on change (block A.5) ───────────────────────────
        // The capture below and PostFrameAtmosphereBake() run only while *skyIBLDirty, which
        // used to be set once at construction: a moving sun kept the SH and prefiltered maps
        // of the first frame forever. Compare the sun direction, the sky sun colour and the
        // angular radius with what the IBL was baked from; a change above r.SkyLight.RebakeAngleDeg
        // / r.SkyLight.RebakeIntensityDelta marks it dirty, at most once per
        // r.SkyLight.RebakeMinInterval passes (each bake stalls on WaitIdle plus an SH readback —
        // an asynchronous bake is the follow-up, not this).
        // The ground albedo is part of the signature too: the capture renders the planet below the
        // horizon with it (sky_cubemap_cs.hlsl), so uz.scene.set_sky_ground_albedo must re-capture.
        if (ctx.skyBakeSignature != nullptr) {
            float* sig = ctx.skyBakeSignature;
            constexpr int kN = kSkyBakeSignatureValues;
            const float now[kN] = {sunDir.x, sunDir.y, sunDir.z,
                                   skySunColor.x, skySunColor.y, skySunColor.z, skySunAngularRadius,
                                   skyComp.groundAlbedo.x, skyComp.groundAlbedo.y, skyComp.groundAlbedo.z};
            sig[kN] += 1.0f;
            if (sig[0] <= -1e29f) {
                for (int i = 0; i < kN; ++i) sig[i] = now[i];   // the initial bake is already pending
                sig[kN] = 0.0f;
            } else {
                const float dirDot = sig[0] * now[0] + sig[1] * now[1] + sig[2] * now[2];
                float colorRel = 0.0f;
                for (int i = 3; i < 6; ++i) {
                    colorRel = std::max(colorRel, std::abs(now[i] - sig[i]) / std::max(std::abs(sig[i]), 1e-3f));
                }
                float albedoDelta = 0.0f;
                for (int i = 7; i < 10; ++i) {
                    albedoDelta = std::max(albedoDelta, std::abs(now[i] - sig[i]));
                }
                const float cosAngle = std::cos(cv_SkyRebakeAngleDeg->value * 3.14159265358979323846f / 180.f);
                const bool changed = dirDot < cosAngle
                                  || colorRel > cv_SkyRebakeIntensity->value
                                  || std::abs(now[6] - sig[6]) > 1e-4f
                                  || albedoDelta > 1e-4f;
                if (changed && sig[kN] >= static_cast<float>(cv_SkyRebakeInterval->value) && !ctx.hdriActive) {
                    *ctx.skyIBLDirty = true;
                    for (int i = 0; i < kN; ++i) sig[i] = now[i];
                    sig[kN] = 0.0f;
                    UZ_LOG(Renderer, Info, "Sky IBL: re-bake queued (sun dir dot={:.6f}, sun colour change={:.3f}, ground albedo change={:.3f})",
                           dirDot, colorRel, albedoDelta);
                }
            }
        }
        if (!ctx.hdriActive && *ctx.skyIBLDirty && ctx.skyCubemap.IsValid()
                && ctx.transmittanceLutSrv != UINT32_MAX) {

            // Shared f16 packing helper for scattering scale factors
            auto packF16Pair = [](float a, float b) -> uint32_t {
                auto toF16 = [](float f) -> uint16_t {
                    uint32_t bits;
                    std::memcpy(&bits, &f, 4);
                    uint32_t sign = (bits >> 16) & 0x8000;
                    int32_t  exp  = ((bits >> 23) & 0xFF) - 127 + 15;
                    uint32_t frac = (bits >> 13) & 0x3FF;
                    if (exp <= 0)    return static_cast<uint16_t>(sign);
                    if (exp >= 0x1F) return static_cast<uint16_t>(sign | 0x7C00);
                    return static_cast<uint16_t>(sign | (exp << 10) | frac);
                };
                return static_cast<uint32_t>(toF16(a))
                     | (static_cast<uint32_t>(toF16(b)) << 16);
            };

            const uint32_t packed = packF16Pair(
                skyComp.rayleighScatteringScale,
                skyComp.mieScatteringScale);

            if (ctx.bindless && ctx.skyCubemapUav != UINT32_MAX) {
                // ── Compute shader path (SM6.6 bindless) ─────────────────
                auto cubeRes = rgBuilder.ImportTrackedTexture(
                    "SkyCubemap", ctx.skyCubemap);

                SkyCubemapCaptureRootConstants cubeRC{};
                cubeRC.bottomRadiusKm      = skyComp.bottomRadiusKm;
                cubeRC.topRadiusKm         = skyComp.bottomRadiusKm + skyComp.atmosphereHeightKm;
                cubeRC.sunDirX             = sunDir.x;
                cubeRC.sunDirY             = sunDir.y;
                cubeRC.sunDirZ             = sunDir.z;
                // Per channel, the sky pass's quantity (block B.5c: the length of the vector was
                // sqrt 3 x the per-channel value of a white sun, and grey for a tinted one).
                cubeRC.sunIllumX           = skySunColor.x;
                cubeRC.sunIllumY           = skySunColor.y;
                cubeRC.sunIllumZ           = skySunColor.z;
                cubeRC.transmittanceLutIdx = ctx.transmittanceLutSrv;
                cubeRC.packedScatterScales = packed;
                // Bruneton 3D scattering LUT for cubemap capture — avoids 16-step ray march.
                // Use 0 when LUT is not available (shader falls back to ray march).
                cubeRC.scatteringLut3DIdx  = (ctx.scatteringLut3DSrv != UINT32_MAX)
                                           ? ctx.scatteringLut3DSrv : 0u;
                // muSMin: cos(102 deg) = cos(1.78 rad) — Bruneton 2017 default minimum sun zenith cosine
                cubeRC.muSMin              = -0.2079116908f;
                // The planet below the horizon: the component's ground albedo, the scene's `ground_albedo`
                // (until 2026-11-11 the shader hardcoded 0.7, which stays the component default; item 2.6).
                cubeRC.groundAlbedoR       = skyComp.groundAlbedo.x;
                cubeRC.groundAlbedoG       = skyComp.groundAlbedo.y;
                cubeRC.groundAlbedoB       = skyComp.groundAlbedo.z;

                SkyCubemapCapturePassDesc cubePassDesc{};
                cubePassDesc.cubemapTarget      = cubeRes;
                cubePassDesc.transmittanceLutDep = lutRes;
                cubePassDesc.pipeline           = ctx.pipelines->GetSkyCubemapCapture();
                cubePassDesc.rootConstants      = cubeRC;
                cubePassDesc.cubemapUavIndex    = ctx.skyCubemapUav;

                // Import scattering LUT 3D as read dependency if available
                if (ctx.scatteringLut3D.IsValid() && ctx.scatteringLut3DFilled
                        && *ctx.scatteringLut3DFilled
                        && ctx.scatteringLut3DSrv != UINT32_MAX) {
                    cubePassDesc.scatteringLut3DDep = rgBuilder.ImportTrackedTexture(
                        "ScatteringLUT3D_CubeCapture", ctx.scatteringLut3D);
                }

                AddSkyCubemapCapturePass(rgBuilder, cubePassDesc);
                rgBuilder.AddPass("SkyCubemap_Readable", [cubeRes](rg::RgPassBuilder& pb) {
                    pb.Read(cubeRes, RHIResourceState::ShaderResource);
                    pb.SetExecutionCallback([](IRHICommandList*, const rg::RgPassResources&) {});
                });
            } else {
                // ── Pixel shader path (SM5, no bindless) ─────────────────
                auto cubeRes = rgBuilder.ImportTrackedTexture(
                    "SkyCubemap", ctx.skyCubemap);

                SkyCubemapCapturePSRootConstants psRC{};
                psRC.bottomRadiusKm      = skyComp.bottomRadiusKm;
                psRC.topRadiusKm         = skyComp.bottomRadiusKm + skyComp.atmosphereHeightKm;
                psRC.sunDirX             = sunDir.x;
                psRC.sunDirY             = sunDir.y;
                psRC.sunDirZ             = sunDir.z;
                psRC.sunIllumX           = skySunColor.x;
                psRC.sunIllumY           = skySunColor.y;
                psRC.sunIllumZ           = skySunColor.z;
                psRC.cubeFaceIndex       = 0; // Updated per-face in the pass
                psRC.packedScatterScales = packed;

                SkyCubemapCapturePSPassDesc psPassDesc{};
                psPassDesc.cubemapTarget       = cubeRes;
                psPassDesc.transmittanceLut    = lutRes;
                psPassDesc.pipeline            = ctx.pipelines->GetSkyCubemapCapturePS();
                psPassDesc.transmittanceLutTex = ctx.transmittanceLut;
                psPassDesc.rootConstants       = psRC;
                AddSkyCubemapCapturePSPass(rgBuilder, psPassDesc);
                rgBuilder.AddPass("SkyCubemap_Readable", [cubeRes](rg::RgPassBuilder& pb) {
                    pb.Read(cubeRes, RHIResourceState::ShaderResource);
                    pb.SetExecutionCallback([](IRHICommandList*, const rg::RgPassResources&) {});
                });
            }
            // The capture registered above runs in this frame's render graph; the path
            // tracer is registered before the atmosphere passes, so it reads the cubemap from
            // the next frame on. Marking it filled here (registration time) keeps frame 0 on
            // the flat-skylight sentinel and never admits an uncaptured cubemap.
            if (ctx.skyCubemapFilled != nullptr) *ctx.skyCubemapFilled = true;
        }

        // ── Build SkyAtmosphereCB ─────────────────────────────────────────
        SkyAtmosphereCB skyCB{};
        skyCB.rayleighScattering = {skyComp.rayleighScattering.x,
                                    skyComp.rayleighScattering.y,
                                    skyComp.rayleighScattering.z,
                                    skyComp.rayleighScaleHeightKm};
        skyCB.mieScattering      = {skyComp.mieScattering,
                                    skyComp.mieAnisotropy,
                                    skyComp.mieScaleHeightKm, 0.f};
        skyCB.groundAlbedo       = {skyComp.groundAlbedo.x,
                                    skyComp.groundAlbedo.y,
                                    skyComp.groundAlbedo.z, 0.f};
        skyCB.sunIlluminance     = {skySunColor.x,
                                    skySunColor.y,
                                    skySunColor.z,
                                    skySunAngularRadius};
        skyCB.bottomRadiusKm        = skyComp.bottomRadiusKm;
        skyCB.atmosphereHeightKm    = skyComp.atmosphereHeightKm;
        skyCB.sunDiskIntensity      = skySunDiskIntensity;
        // Multi-scattering LUT is only precomputed on bindless (SM6.6+).
        // On non-bindless, the LUT texture exists but is uninitialized — set
        // factor to 0 so the sky PS skips the multi-scatter contribution and
        // avoids sampling garbage data (which causes orange/pink sky).
        skyCB.multiScatteringFactor = ctx.bindless
            ? skyComp.multiScatteringFactor : 0.0f;
        skyCB.rayleighScatteringScale = skyComp.rayleighScatteringScale;
        skyCB.mieScatteringScale    = skyComp.mieScatteringScale;
        skyCB.mieAbsorptionScale    = skyComp.mieAbsorptionScale;
        skyCB.mieAbsorption         = skyComp.mieAbsorption;
        skyCB.skyLuminanceFactor    = {skyComp.skyLuminanceFactor.x,
                                        skyComp.skyLuminanceFactor.y,
                                        skyComp.skyLuminanceFactor.z, 1.f};

        // ── Ozone absorption (reference "Other Absorption") ───────────────
        // Convert ozone tent distribution to piecewise-linear coefficients.
        // The tent is: density rises linearly from 0 to tipValue over
        // [tipAltitude - width, tipAltitude], then falls to 0 over
        // [tipAltitude, tipAltitude + width].
        {
            const float px    = skyComp.ozoneTipAltitude;
            const float py    = skyComp.ozoneTipValue;
            const float width = skyComp.ozoneWidth;

            if (width > 0.f && py > 0.f) {
                const float slope = py / width;
                skyCB.ozoneAbsorption = {skyComp.ozoneAbsorption.x,
                                         skyComp.ozoneAbsorption.y,
                                         skyComp.ozoneAbsorption.z,
                                         px};  // w = layerWidth (boundary altitude)
                skyCB.ozoneLinTerm0   =  slope;
                skyCB.ozoneConstTerm0 = py - px * slope;
                skyCB.ozoneLinTerm1   = -slope;
                skyCB.ozoneConstTerm1 = py - px * (-slope);
            } else {
                skyCB.ozoneAbsorption = {0.f, 0.f, 0.f, 0.f};
                skyCB.ozoneLinTerm0   = 0.f;
                skyCB.ozoneConstTerm0 = 0.f;
                skyCB.ozoneLinTerm1   = 0.f;
                skyCB.ozoneConstTerm1 = 0.f;
            }
        }

        CBAllocation skyAlloc = ctx.cbRing->Allocate(sizeof(SkyAtmosphereCB));
        std::memcpy(skyAlloc.cpuPtr, &skyCB, sizeof(SkyAtmosphereCB));

        // ── Bruneton 3D Scattering LUT Precomputation REMOVED ───────────
        // The Bruneton 2017 multi-order precomputed scattering shaders were
        // stubs and have been deleted. Sky atmosphere now relies on the
        // analytic Hillaire 2020 transmittance LUT only.
#if 0  // Bruneton 3D precomputed scattering — shaders deleted, code preserved for reference only
        if (false) {
            TransmittanceLutRootConstants scatRC{};
            scatRC.rayleighBetaX  = skyComp.rayleighScattering.x;
            scatRC.rayleighBetaY  = skyComp.rayleighScattering.y;
            scatRC.rayleighBetaZ  = skyComp.rayleighScattering.z;
            scatRC.rayleighScaleH = skyComp.rayleighScaleHeightKm;
            scatRC.mieBeta        = skyComp.mieScattering;
            scatRC.mieScaleH      = skyComp.mieScaleHeightKm;
            scatRC.bottomRadiusKm = skyComp.bottomRadiusKm;
            scatRC.topRadiusKm    = skyComp.bottomRadiusKm + skyComp.atmosphereHeightKm;

            // Ozone tent coefficients (same math as transmittance LUT section)
            const float tipAlt  = skyComp.ozoneTipAltitude;
            const float tipVal  = skyComp.ozoneTipValue;
            const float ozWidth = skyComp.ozoneWidth;
            const float slopeUp = (ozWidth > 0.0f) ? tipVal / ozWidth : 0.0f;
            const float slopeDn = (ozWidth > 0.0f) ? -tipVal / ozWidth : 0.0f;

            // ── Pass 1: Single Scatter ──────────────────────────────────
            // CBV layout matches single_scattering_lut_cs.hlsl ScatteringParams at b2
            struct SingleScatterCBV {
                float ozoneAbsX, ozoneAbsY, ozoneAbsZ;
                float ozoneLayerWidth;
                float ozoneLinTerm0, ozoneConstTerm0;
                float ozoneLinTerm1, ozoneConstTerm1;
                uint32_t transmittanceLutSrvIdx;
                uint32_t deltaRayleighUavIdx;
                uint32_t deltaMieUavIdx;
                uint32_t scatteringUavIdx;
                float    mieAnisotropy;
                float    _pad[3];
                float    _pad2[48];
            };
            static_assert(sizeof(SingleScatterCBV) == 256);

            SingleScatterCBV ssCBV{};
            ssCBV.ozoneAbsX          = skyComp.ozoneAbsorption.x;
            ssCBV.ozoneAbsY          = skyComp.ozoneAbsorption.y;
            ssCBV.ozoneAbsZ          = skyComp.ozoneAbsorption.z;
            ssCBV.ozoneLayerWidth    = tipAlt;
            ssCBV.ozoneLinTerm0      = slopeUp;
            ssCBV.ozoneConstTerm0    = 0.0f;
            ssCBV.ozoneLinTerm1      = slopeDn;
            ssCBV.ozoneConstTerm1    = tipVal - slopeDn * tipAlt;
            ssCBV.transmittanceLutSrvIdx = ctx.transmittanceLutSrv;
            ssCBV.deltaRayleighUavIdx    = ctx.deltaRayleigh3DUav;
            ssCBV.deltaMieUavIdx         = ctx.deltaMie3DUav;
            ssCBV.scatteringUavIdx       = ctx.scatteringLut3DUav;
            ssCBV.mieAnisotropy          = skyComp.mieAnisotropy;

            CBAllocation ssAlloc = ctx.cbRing->Allocate(sizeof(SingleScatterCBV));
            std::memcpy(ssAlloc.cpuPtr, &ssCBV, sizeof(SingleScatterCBV));

            auto ssPipeline = ctx.pipelines->GetSingleScatterLut();
            if (ssPipeline.IsValid()) {
                rgBuilder.AddPass("SingleScatterLUT", [=, &ctx](rg::RgPassBuilder& pb) {
                    pb.Read(lutRes, RHIResourceState::ShaderResource);
                    pb.Write(deltaRayRes, RHIResourceState::UnorderedAccess);
                    pb.Write(deltaMieRes, RHIResourceState::UnorderedAccess);
                    pb.Write(scatRes, RHIResourceState::UnorderedAccess);

                    pb.SetExecutionCallback([=](IRHICommandList* cmd, const rg::RgPassResources&) {
                        cmd->SetPipeline(ssPipeline);
                        cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&scatRC), 8);
                        cmd->SetRootCBV(2, ssAlloc.gpuAddr);
                        cmd->Dispatch(32, 16, 32); // 256x128x32 at [8,8,1]
                    });
                });
            }

            // ── Pass 2: Direct Irradiance (order 1) ─────────────────────
            // CBV layout matches irradiance_lut_cs.hlsl IrradianceParams at b2
            struct IrradianceCBV {
                float ozoneAbsX, ozoneAbsY, ozoneAbsZ;
                float ozoneLayerWidth;
                float ozoneLinTerm0, ozoneConstTerm0;
                float ozoneLinTerm1, ozoneConstTerm1;
                uint32_t transmittanceLutSrvIdx;
                uint32_t deltaRayleighSrvIdx;
                uint32_t deltaMieSrvIdx;
                uint32_t irradianceUavIdx;
                uint32_t deltaIrradianceUavIdx;
                float    mieAnisotropy;
                int32_t  scatteringOrder;
                float    muSMin;
                float    _pad[48];
            };
            static_assert(sizeof(IrradianceCBV) == 256);

            IrradianceCBV irrCBV{};
            irrCBV.ozoneAbsX          = skyComp.ozoneAbsorption.x;
            irrCBV.ozoneAbsY          = skyComp.ozoneAbsorption.y;
            irrCBV.ozoneAbsZ          = skyComp.ozoneAbsorption.z;
            irrCBV.ozoneLayerWidth    = tipAlt;
            irrCBV.ozoneLinTerm0      = slopeUp;
            irrCBV.ozoneConstTerm0    = 0.0f;
            irrCBV.ozoneLinTerm1      = slopeDn;
            irrCBV.ozoneConstTerm1    = tipVal - slopeDn * tipAlt;
            irrCBV.transmittanceLutSrvIdx = ctx.transmittanceLutSrv;
            irrCBV.deltaRayleighSrvIdx    = ctx.deltaRayleigh3DSrv;
            irrCBV.deltaMieSrvIdx         = ctx.deltaMie3DSrv;
            irrCBV.irradianceUavIdx       = ctx.irradianceLutUav;
            irrCBV.deltaIrradianceUavIdx  = ctx.deltaIrradianceUav;
            irrCBV.mieAnisotropy          = skyComp.mieAnisotropy;
            irrCBV.scatteringOrder        = 1;
            // muSMin: cos(102 deg) = cos(1.78 rad) — Bruneton 2017 default minimum sun zenith cosine
            irrCBV.muSMin = -0.2079116908f;

            CBAllocation irrAlloc = ctx.cbRing->Allocate(sizeof(IrradianceCBV));
            std::memcpy(irrAlloc.cpuPtr, &irrCBV, sizeof(IrradianceCBV));

            auto irrPipeline = ctx.pipelines->GetIrradianceLut();
            if (irrPipeline.IsValid()) {
                rgBuilder.AddPass("DirectIrradiance", [=](rg::RgPassBuilder& pb) {
                    pb.Read(lutRes, RHIResourceState::ShaderResource);
                    pb.Write(irrRes, RHIResourceState::UnorderedAccess);
                    pb.Write(deltaIrrRes, RHIResourceState::UnorderedAccess);

                    pb.SetExecutionCallback([=](IRHICommandList* cmd, const rg::RgPassResources&) {
                        cmd->SetPipeline(irrPipeline);
                        cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&scatRC), 8);
                        cmd->SetRootCBV(2, irrAlloc.gpuAddr);
                        cmd->Dispatch(8, 2, 1); // 64x16 at [8,8,1]
                    });
                });
            }

            // ── Iterative Multi-Scatter (orders 2-4) ────────────────────
            // @ref Bruneton 2017 — iterative accumulation of higher-order scattering.
            // Each order: scattering density -> indirect irradiance -> indirect scattering.
            constexpr int kNumScatterOrders = 4;
            auto densPipeline = ctx.pipelines->GetScatteringDensity();
            auto indPipeline  = ctx.pipelines->GetIndirectScattering();

            for (int order = 2; order <= kNumScatterOrders; ++order) {
                // ── Scattering Density pass ─────────────────────────────
                struct ScatteringDensityCBV {
                    float ozoneAbsX, ozoneAbsY, ozoneAbsZ;
                    float ozoneLayerWidth;
                    float ozoneLinTerm0, ozoneConstTerm0;
                    float ozoneLinTerm1, ozoneConstTerm1;
                    uint32_t transmittanceLutSrvIdx;
                    uint32_t deltaRayleighSrvIdx;
                    uint32_t deltaMieSrvIdx;
                    uint32_t deltaIrradianceSrvIdx;
                    uint32_t scatteringDensityUavIdx;
                    float    mieAnisotropy;
                    float    groundAlbedoR, groundAlbedoG, groundAlbedoB;
                    int32_t  scatteringOrder;
                    float    muSMin;
                    float    _pad[45];
                };
                static_assert(sizeof(ScatteringDensityCBV) == 256);

                ScatteringDensityCBV densCBV{};
                densCBV.ozoneAbsX          = skyComp.ozoneAbsorption.x;
                densCBV.ozoneAbsY          = skyComp.ozoneAbsorption.y;
                densCBV.ozoneAbsZ          = skyComp.ozoneAbsorption.z;
                densCBV.ozoneLayerWidth    = tipAlt;
                densCBV.ozoneLinTerm0      = slopeUp;
                densCBV.ozoneConstTerm0    = 0.0f;
                densCBV.ozoneLinTerm1      = slopeDn;
                densCBV.ozoneConstTerm1    = tipVal - slopeDn * tipAlt;
                densCBV.transmittanceLutSrvIdx  = ctx.transmittanceLutSrv;
                densCBV.deltaRayleighSrvIdx     = ctx.deltaRayleigh3DSrv;
                densCBV.deltaMieSrvIdx          = (order == 2) ? ctx.deltaMie3DSrv : UINT32_MAX;
                densCBV.deltaIrradianceSrvIdx   = ctx.deltaIrradianceSrv;
                densCBV.scatteringDensityUavIdx = ctx.scatteringDensity3DUav;
                densCBV.mieAnisotropy    = skyComp.mieAnisotropy;
                densCBV.groundAlbedoR    = skyComp.groundAlbedo.x;
                densCBV.groundAlbedoG    = skyComp.groundAlbedo.y;
                densCBV.groundAlbedoB    = skyComp.groundAlbedo.z;
                densCBV.scatteringOrder  = order;
                densCBV.muSMin = -0.2079116908f;

                CBAllocation densAlloc = ctx.cbRing->Allocate(sizeof(ScatteringDensityCBV));
                std::memcpy(densAlloc.cpuPtr, &densCBV, sizeof(ScatteringDensityCBV));

                if (densPipeline.IsValid()) {
                    // AddPass keeps the pointer: the name must outlive the graph (a local string
                    // did not, and the profiler read freed memory until 2026-10-05).
                    static constexpr const char* kDensPassNames[] = {
                        "ScatteringDensity_Order0", "ScatteringDensity_Order1", "ScatteringDensity_Order2",
                        "ScatteringDensity_Order3", "ScatteringDensity_Order4"};
                    static_assert(kNumScatterOrders <= 4, "extend the pass-name tables");
                    rgBuilder.AddPass(kDensPassNames[order], [=](rg::RgPassBuilder& pb) {
                        pb.Read(lutRes, RHIResourceState::ShaderResource);
                        pb.Read(deltaRayRes, RHIResourceState::ShaderResource);
                        if (order == 2) pb.Read(deltaMieRes, RHIResourceState::ShaderResource);
                        pb.Read(deltaIrrRes, RHIResourceState::ShaderResource);
                        pb.Write(scatDensRes, RHIResourceState::UnorderedAccess);

                        pb.SetExecutionCallback([=](IRHICommandList* cmd, const rg::RgPassResources&) {
                            cmd->SetPipeline(densPipeline);
                            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&scatRC), 8);
                            cmd->SetRootCBV(2, densAlloc.gpuAddr);
                            cmd->Dispatch(32, 16, 32);
                        });
                    });
                }

                // ── Indirect Irradiance pass (accumulate) ───────────────
                IrradianceCBV indIrrCBV = irrCBV;
                indIrrCBV.scatteringOrder     = order;
                indIrrCBV.deltaRayleighSrvIdx = ctx.deltaRayleigh3DSrv;
                indIrrCBV.deltaMieSrvIdx      = (order == 2) ? ctx.deltaMie3DSrv : UINT32_MAX;

                CBAllocation indIrrAlloc = ctx.cbRing->Allocate(sizeof(IrradianceCBV));
                std::memcpy(indIrrAlloc.cpuPtr, &indIrrCBV, sizeof(IrradianceCBV));

                if (irrPipeline.IsValid()) {
                    static constexpr const char* kIrrPassNames[] = {
                        "IndirectIrradiance_Order0", "IndirectIrradiance_Order1", "IndirectIrradiance_Order2",
                        "IndirectIrradiance_Order3", "IndirectIrradiance_Order4"};
                    rgBuilder.AddPass(kIrrPassNames[order], [=](rg::RgPassBuilder& pb) {
                        pb.Read(deltaRayRes, RHIResourceState::ShaderResource);
                        if (order == 2) pb.Read(deltaMieRes, RHIResourceState::ShaderResource);
                        pb.Write(irrRes, RHIResourceState::UnorderedAccess);
                        pb.Write(deltaIrrRes, RHIResourceState::UnorderedAccess);

                        pb.SetExecutionCallback([=](IRHICommandList* cmd, const rg::RgPassResources&) {
                            cmd->SetPipeline(irrPipeline);
                            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&scatRC), 8);
                            cmd->SetRootCBV(2, indIrrAlloc.gpuAddr);
                            cmd->Dispatch(8, 2, 1);
                        });
                    });
                }

                // ── Indirect Scattering pass (integrate density, accumulate) ─
                struct IndirectScatteringCBV {
                    float ozoneAbsX, ozoneAbsY, ozoneAbsZ;
                    float ozoneLayerWidth;
                    float ozoneLinTerm0, ozoneConstTerm0;
                    float ozoneLinTerm1, ozoneConstTerm1;
                    uint32_t transmittanceLutSrvIdx;
                    uint32_t scatteringDensitySrvIdx;
                    uint32_t scatteringUavIdx;
                    uint32_t deltaScatteringUavIdx;
                    float    muSMin;
                    float    _pad[51];
                };
                static_assert(sizeof(IndirectScatteringCBV) == 256);

                IndirectScatteringCBV indCBV{};
                indCBV.ozoneAbsX          = skyComp.ozoneAbsorption.x;
                indCBV.ozoneAbsY          = skyComp.ozoneAbsorption.y;
                indCBV.ozoneAbsZ          = skyComp.ozoneAbsorption.z;
                indCBV.ozoneLayerWidth    = tipAlt;
                indCBV.ozoneLinTerm0      = slopeUp;
                indCBV.ozoneConstTerm0    = 0.0f;
                indCBV.ozoneLinTerm1      = slopeDn;
                indCBV.ozoneConstTerm1    = tipVal - slopeDn * tipAlt;
                indCBV.transmittanceLutSrvIdx  = ctx.transmittanceLutSrv;
                indCBV.scatteringDensitySrvIdx = ctx.scatteringDensity3DSrv;
                indCBV.scatteringUavIdx        = ctx.scatteringLut3DUav;
                indCBV.deltaScatteringUavIdx   = ctx.deltaRayleigh3DUav; // Reuse deltaRayleigh as delta storage
                indCBV.muSMin = -0.2079116908f;

                CBAllocation indAlloc = ctx.cbRing->Allocate(sizeof(IndirectScatteringCBV));
                std::memcpy(indAlloc.cpuPtr, &indCBV, sizeof(IndirectScatteringCBV));

                if (indPipeline.IsValid()) {
                    static constexpr const char* kIndPassNames[] = {
                        "IndirectScattering_Order0", "IndirectScattering_Order1", "IndirectScattering_Order2",
                        "IndirectScattering_Order3", "IndirectScattering_Order4"};
                    rgBuilder.AddPass(kIndPassNames[order], [=](rg::RgPassBuilder& pb) {
                        pb.Read(lutRes, RHIResourceState::ShaderResource);
                        pb.Read(scatDensRes, RHIResourceState::ShaderResource);
                        pb.Write(scatRes, RHIResourceState::UnorderedAccess);
                        pb.Write(deltaRayRes, RHIResourceState::UnorderedAccess); // Delta storage

                        pb.SetExecutionCallback([=](IRHICommandList* cmd, const rg::RgPassResources&) {
                            cmd->SetPipeline(indPipeline);
                            cmd->SetRootConstants(0, reinterpret_cast<const uint32_t*>(&scatRC), 8);
                            cmd->SetRootCBV(2, indAlloc.gpuAddr);
                            cmd->Dispatch(32, 16, 32);
                        });
                    });
                }
            }

            *ctx.scatteringLut3DDirty  = false;
            *ctx.scatteringLut3DFilled = true;
            UZ_LOG(Renderer, Info, "Bruneton 3D scattering LUT precomputed ({} orders)", kNumScatterOrders);
        }
#endif // Bruneton 3D precomputed scattering removed

        // ── Aerial Perspective Volume — precomputed 3D AP texture ─────────
        // @ref Hillaire 2020 — camera-relative aerial perspective volume (3D LUT).
        // Dispatched every frame (view-dependent). Requires transmittance LUT filled.
        if (ctx.apVolume.IsValid() && ctx.apVolumeUav != UINT32_MAX
            && *ctx.transmittanceLutFilled && ctx.invViewProjData && ctx.cameraPos) {

            // Reuse pre-imported resource ID from frame_lighting if available,
            // otherwise import here (fallback for standalone atmosphere rendering).
            rg::RgResourceId apRes = ctx.apVolumeRes.IsValid()
                ? ctx.apVolumeRes
                : rgBuilder.ImportTrackedTexture("APVolume", ctx.apVolume);

            APVolumeRootConstants apRC{};
            apRC.rayleighBetaX  = skyComp.rayleighScattering.x;
            apRC.rayleighBetaY  = skyComp.rayleighScattering.y;
            apRC.rayleighBetaZ  = skyComp.rayleighScattering.z;
            apRC.rayleighScaleH = skyComp.rayleighScaleHeightKm;
            apRC.mieBeta        = skyComp.mieScattering;
            apRC.mieScaleH      = skyComp.mieScaleHeightKm;
            apRC.bottomRadiusKm = skyComp.bottomRadiusKm;
            apRC.topRadiusKm    = skyComp.bottomRadiusKm + skyComp.atmosphereHeightKm;

            APVolumeCB apCB{};
            std::memcpy(&apCB.invViewProj, ctx.invViewProjData, 64);
            apCB.cameraPosX         = ctx.cameraPos->x;
            apCB.cameraPosY         = ctx.cameraPos->y;
            apCB.cameraPosZ         = ctx.cameraPos->z;
            apCB._camPadW           = 0.0f;
            apCB.sunDirX            = sunDir.x;
            apCB.sunDirY            = sunDir.y;
            apCB.sunDirZ            = sunDir.z;
            apCB.sunIntensity       = skyComp.sunIlluminance.x; // legacy scalar; shader reads sunColorR/G/B
            // ATM-06: the haze integrates with the same RGB sun the sky pass uses
            // (sunIlluminance * light tint), not a white scalar.
            apCB.sunColorR          = skySunColor.x;
            apCB.sunColorG          = skySunColor.y;
            apCB.sunColorB          = skySunColor.z;
            apCB.sunColorA          = 0.0f;
            apCB.mieAnisotropy      = skyComp.mieAnisotropy;
            apCB.rayleighScale      = skyComp.rayleighScatteringScale;
            apCB.mieScale           = skyComp.mieScatteringScale;
            apCB.transmittanceLutIdx = ctx.transmittanceLutSrv;
            apCB.outputUavIdx       = ctx.apVolumeUav;
            // ATM-05: no pass writes the 32x32 MultiScatterLUT (the shaders were
            // deleted), so it is never handed to the AP shader; the shader no longer
            // samples it either. The field stays for the cbuffer layout.
            apCB.multiScatterLutIdx = UINT32_MAX;
            apCB.depthSlices        = 16;
            apCB.totalDepthKm       = 100.0f;

            // Bruneton 3D scattering LUT for LUT-based aerial perspective.
            // When available and enabled via CVar, the compute shader uses dual 4D
            // LUT lookups instead of the 8-step ray march (Phase 5).
            // @ref Bruneton & Neyret 2017 "Precomputed Atmospheric Scattering"
            //      Section 5 — GetSkyRadianceToPoint
            if (cv_ScatteringLut->value > 0.5f
                && ctx.scatteringLut3DFilled && *ctx.scatteringLut3DFilled
                && ctx.scatteringLut3DSrv != UINT32_MAX) {
                apCB.scatteringLut3DIdx = ctx.scatteringLut3DSrv;
            } else {
                apCB.scatteringLut3DIdx = 0; // 0 = LUT not available, shader uses ray march fallback
            }
            // muSMin: cos(102 deg) = cos(1.78 rad) — Bruneton 2017 default minimum
            // sun zenith cosine for the scattering LUT parameterization.
            apCB.muSMin = -0.2079116908f;

            CBAllocation apAlloc = ctx.cbRing->Allocate(sizeof(APVolumeCB));
            std::memcpy(apAlloc.cpuPtr, &apCB, sizeof(APVolumeCB));

            APVolumePassDesc apPassDesc{};
            apPassDesc.volumeTarget        = apRes;
            apPassDesc.transmittanceLutDep = lutRes;
            // Multi-scatter LUT and Bruneton 3D scattering LUT removed (stub shaders deleted).
            apPassDesc.pipeline            = ctx.pipelines->GetAerialPerspectiveVolume();
            apPassDesc.rootConstants       = apRC;
            apPassDesc.cbAlloc             = apAlloc;
            apPassDesc.depthSlices         = 16;
            AddAerialPerspectiveVolumePass(rgBuilder, apPassDesc);

            // frame_constants gates perFrame.apVolumeSrvIndex on this flag (the
            // deferred pass reads the previous frame's volume); without it the
            // AP branch in deferred_lighting_ps never ran, even with
            // r.AerialPerspective 1.
            if (ctx.apVolumeFilled) *ctx.apVolumeFilled = true;
        }

        SkyAtmospherePassDesc skyDesc{};
        skyDesc.backbuffer              = hdrRes;
        skyDesc.depthGBuffer            = depthRes;
        skyDesc.perFrameAlloc           = perFrameAlloc;
        skyDesc.skyAtmosphereAlloc      = skyAlloc;
        skyDesc.pipeline                = ctx.pipelines->GetSkyAtmosphere();
        skyDesc.depthSrvIndex           = ctx.depthSrvIndex;
        skyDesc.depthTexture            = ctx.depthTexture;
        skyDesc.transmittanceLutSrvIndex = ctx.transmittanceLutSrv;
        skyDesc.transmittanceLutTexture  = ctx.transmittanceLut;
        skyDesc.transmittanceLutRes      = lutRes;
        skyDesc.apVolumeSrvIndex        = ctx.apVolumeSrv;
        // Multi-scatter LUT + Bruneton 3D scattering LUT removed (stub shaders deleted).
        skyDesc.bindless                = ctx.bindless;
        skyDesc.viewportWidth           = ctx.vpWidth;
        skyDesc.viewportHeight          = ctx.vpHeight;
        AddSkyAtmospherePass(rgBuilder, skyDesc);

        break;  // First SkyAtmosphereComponent only
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// PostFrameAtmosphereBake
// ─────────────────────────────────────────────────────────────────────────────

void PostFrameAtmosphereBake(
    IRHICommandList* cmdList,
    AtmosphereFrameContext& ctx)
{
    if (!*ctx.skyIBLDirty || !ctx.iblBaker || !ctx.iblBaker->IsInitialized()
            || ctx.skyCubemapSrv == UINT32_MAX) {
        return;
    }

    ctx.states->Transition(cmdList, ctx.skyCubemap, RHIResourceState::ShaderResource);
    cmdList->End();
    cmdList->Execute();
    ctx.device->WaitIdle();

    // Destroy previous sky IBL textures before re-baking (caller-owned)
    if (ctx.iblResult->irradianceTexture.IsValid()) {
        ctx.device->DestroyTexture(ctx.iblResult->irradianceTexture);
    }
    if (ctx.iblResult->prefilteredTexture.IsValid()) {
        ctx.device->DestroyTexture(ctx.iblResult->prefilteredTexture);
    }
    *ctx.iblResult = ctx.iblBaker->BakeEnvironment(ctx.skyCubemapSrv, ctx.skyCubemap);
    *ctx.skyIBLDirty = false;
    UZ_LOG(Renderer, Info, "SceneRenderer: Sky IBL baked (irrad={}, prefilt={})",
           ctx.iblResult->irradianceSrvIndex, ctx.iblResult->prefilteredSrvIndex);

    // Rebuild env map importance sampler from the same sky cubemap
    if (ctx.envMapSampler) {
        if (ctx.envMapSampler->Rebuild(ctx.skyCubemapSrv)) {
            UZ_LOG(Renderer, Info, "SceneRenderer: EnvMapSampler rebuilt (alias={}, lumMip0={}, totalLum={:.4f})",
                   ctx.envMapSampler->GetAliasSrv(),
                   ctx.envMapSampler->GetLuminanceMip0Srv(),
                   ctx.envMapSampler->GetTotalLuminance());
        }
        // Diagnostics (split-sum item): with a region dump active, the prefiltered specular mips the bake just
        // wrote, as equirects beside the environment dump (`prefiltered_mip<N>.f32`), for a CPU prefilter check.
        if (ctx.envMapSampler->HasDumpDirectory() && ctx.iblResult->prefilteredSrvIndex != UINT32_MAX) {
            for (uint32_t mip = 0; mip < IBLBaker::kPrefilteredMipLevels; ++mip) {
                ctx.envMapSampler->DumpRadiance(ctx.iblResult->prefilteredSrvIndex, mip, "prefiltered_mip" + std::to_string(mip));
            }
        }
    }

    // SH projection from sky cubemap
    {
        constexpr uint32_t kSkyCubeFaceSize = 64;
        auto shResult = ProjectCubemapToSH(ctx.device, cmdList,
                                            ctx.skyCubemap, kSkyCubeFaceSize);

        bool shValid = (std::abs(shResult.coeffs[0].w) > 1e-6f ||
                       std::abs(shResult.coeffs[1].w) > 1e-6f ||
                       std::abs(shResult.coeffs[2].w) > 1e-6f);

        if (shValid) {
            *ctx.skyIrradianceSH = shResult;
            UZ_LOG(Renderer, Info, "SceneRenderer: SH from GPU readback");
        } else {
            // GPU readback returned zero SH — use black ambient rather than
            // invented analytical values. reference always projects from a cubemap
            // and never falls back to analytical SH coefficients.
            for (int i = 0; i < 7; ++i) ctx.skyIrradianceSH->coeffs[i] = {0,0,0,0};
            UZ_LOG(Renderer, Warning, "SceneRenderer: SH readback returned zeros — using black ambient");
        }
    }

    cmdList->Begin();
}

} // namespace uz
