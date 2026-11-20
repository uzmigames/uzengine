/// UzEngine Pipeline Library — Cached PSO Factory for Standard Render Passes.
///
/// Provides lazily-created, cached pipeline state objects for the engine's
/// standard render passes: forward PBR, G-Buffer, deferred lighting, and
/// G-Buffer debug visualization.
///
/// # Ownership
/// Owns all `RHIPipelineHandle` and `RHIShaderHandle` objects it creates.
/// Does NOT own the `IRHIDevice` or `ShaderManager` — both must outlive
/// this object.
///
/// # Thread Safety
/// NOT thread-safe. All calls must happen on the render/init thread (same
/// constraint as `ShaderManager`).
///
/// # Examples
/// ```cpp
/// PipelineLibrary pipelines;
/// if (!pipelines.Init(device, &shaderMgr)) { /* handle failure */ }
///
/// auto gbufferPSO = pipelines.GetGBuffer();
/// auto lightingPSO = pipelines.GetLighting();
/// // ... bind PSOs in render passes ...
///
/// pipelines.Shutdown();
/// ```

#pragma once

#include "rhi_pso_disk_cache.h"
#include "rhi_pso_cache.h"
#include "rhi_types.h"
#include "engine/renderer/core/shader/shader_permutation_cache.h"

#include <memory>
#include <string>

namespace uz {

class IRHIDevice;
class ShaderManager;

/// Cached PSO factory for standard engine render passes.
///
/// Creates pipeline state objects lazily on first request and caches them
/// for the lifetime of the library. Uses `ShaderManager` for shader
/// compilation and `VertexLayout::Standard()` for input layouts (SM5 path).
///
/// Each getter returns an `RHIPipelineHandle` — invalid on creation failure.
/// Once created, the same handle is returned on every subsequent call.
///
/// # Supported Pipelines
/// - **ForwardPBR** — Single-pass Cook-Torrance PBR (1 RT + depth).
/// - **GBuffer** — Deferred geometry pass (3 RT + depth).
/// - **Lighting** — Fullscreen deferred lighting (1 RT, no depth).
/// - **GBufferDebug** — Fullscreen G-Buffer channel visualization (1 RT, no depth).
class PipelineLibrary {
public:
    PipelineLibrary() = default;
    ~PipelineLibrary();

    PipelineLibrary(const PipelineLibrary&) = delete;
    PipelineLibrary& operator=(const PipelineLibrary&) = delete;
    PipelineLibrary(PipelineLibrary&&) = delete;
    PipelineLibrary& operator=(PipelineLibrary&&) = delete;

    /// Initializes the pipeline library with a device, shader manager, and
    /// optional PSO disk cache directory.
    ///
    /// Must be called before any `Get*()` method. No PSOs are created during
    /// init — they are compiled lazily on first access.
    ///
    /// # Arguments
    /// * `device` — Initialized RHI device. Must outlive this library.
    /// * `shaderMgr` — Initialized shader manager. Must outlive this library.
    /// * `psoCacheDir` — Directory for PSO disk cache (e.g., "cache/pso").
    ///   If empty, disk caching is disabled.
    ///
    /// # Returns
    /// `true` on success, `false` if either argument is null.
    [[nodiscard]] bool Init(IRHIDevice* device, ShaderManager* shaderMgr,
                            const std::string& psoCacheDir = "");


    /// Destroys all cached PSOs and shaders, releases references.
    ///
    /// Safe to call multiple times or without prior `Init()`. Called
    /// automatically by the destructor.
    void Shutdown();

    /// Returns the forward PBR pipeline (mesh_vs + mesh_ps, 1 RT + depth).
    ///
    /// Rasterizer: back-face cull, clockwise front.
    /// Depth: enabled, write enabled, less comparison.
    /// Render target: RGBA8Unorm.
    /// Depth format: D32Float.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///   Defaults to the device's bindless capability.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetForwardPBR(bool bindless);

    /// Returns the forward PBR pipeline using the device's default bindless mode.
    [[nodiscard]] RHIPipelineHandle GetForwardPBR();

    /// Returns the reflection-probe capture pipeline (mesh_vs + probe_capture_ps, 1 RGBA16F RT + depth).
    ///
    /// The ForwardPBR state with the capture's pixel shader: the sun through the capture's own
    /// cascades (ShadowDataCB at slot 3) and the sky IBL, as deferred_lighting_ps.hlsl lights the
    /// frame (phase3a 3.37.0, item 1.10). Used only by ReflectionProbeRenderer::RenderProbeCubemap.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetProbeCapture(bool bindless);

    /// Returns the G-Buffer geometry pipeline (mesh_vs + gbuffer_ps, 2 RT + depth).
    ///
    /// Rasterizer: back-face cull, clockwise front.
    /// Depth: enabled, write enabled.
    /// Render targets: RGBA8Unorm (albedo+AO), RGBA8Unorm (octNormal+metallic+roughness).
    /// Depth format: D32Float.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///   Defaults to the device's bindless capability.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetGBuffer(bool bindless);

    /// Returns the G-Buffer pipeline using the device's default bindless mode.
    [[nodiscard]] RHIPipelineHandle GetGBuffer();

    /// Returns the G-Buffer Masked pipeline (mesh_vs + gbuffer_ps, 4 RT + depth, no cull).
    ///
    /// Identical to the standard GBuffer pipeline except:
    /// - Rasterizer cull mode is None (two-sided for masked materials).
    /// - The pixel shader performs alpha test via `if (opacity < threshold) discard;`
    ///   controlled by `blendMode == 1` in the per-object CB.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetGBufferMasked(bool bindless);

    /// Returns the G-Buffer Masked pipeline using the device's default bindless mode.
    [[nodiscard]] RHIPipelineHandle GetGBufferMasked();

    /// Block B.4c: the depth prepass is the GBuffer pass in depth-only mode. This pipeline is the
    /// GBuffer's vertex shader with no pixel shader and no colour targets (reversed-Z `Greater`,
    /// depth writes); `GetGBufferEqual` is the GBuffer pipeline with `Equal` and no depth write,
    /// used by the colour pass for the standard opaque draws the prepass wrote.
    [[nodiscard]] RHIPipelineHandle GetGBufferDepthOnly(bool bindless);
    [[nodiscard]] RHIPipelineHandle GetGBufferEqual(bool bindless);

    /// Returns the translucent forward pipeline (mesh_vs + mesh_ps, 1 HDR RT, depth read-only).
    ///
    /// Uses SrcAlpha/InvSrcAlpha blending for Porter-Duff alpha compositing.
    /// Depth is read but NOT written (translucent objects do not occlude).
    /// Must be drawn after the deferred lighting pass, sorted back-to-front.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetTranslucent(bool bindless);

    /// Returns the translucent pipeline using the device's default bindless mode.
    [[nodiscard]] RHIPipelineHandle GetTranslucent();

    /// Returns the additive forward pipeline (mesh_vs + mesh_ps, 1 HDR RT, depth read-only).
    ///
    /// Uses One/One additive blending for emissive/particle effects.
    /// Depth is read but NOT written. No sorting required.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetAdditive(bool bindless);

    /// Returns the additive pipeline using the device's default bindless mode.
    [[nodiscard]] RHIPipelineHandle GetAdditive();

    /// Returns the deferred lighting pipeline (fullscreen_vs + deferred_lighting_ps, 1 RT).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Render target: RGBA8Unorm.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetLighting();

    /// Returns the light cull compute pipeline (`cluster_assign_cs.hlsl`, block B.7): one thread per
    /// cluster of the view frustum, writes the indices of the point and spot lights whose range
    /// sphere touches it; the deferred lighting evaluates those lights only.
    [[nodiscard]] RHIPipelineHandle GetLightCull();

    /// Returns the PixelDebug compute pipeline (pixel_debug_cs, 1x1x1 dispatch).
    ///
    /// A single-thread compute shader that reads GBuffer + HDR textures at a
    /// specific pixel and writes debug records to the PixelDebug UAV buffers.
    /// Replaces the inline PDEBUG writes in the pixel shader (which DXC
    /// dead-code-eliminates). Dispatched after the render graph executes.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetPixelDebugCompute();

    /// Returns the GPU skinning compute pipeline (gpu_skinning_cs, 64 threads / group).
    ///
    /// Applies linear-blend skinning on the GPU: reads a SkinnedVertex[] SRV +
    /// a bone palette SRV, writes animated Vertex[] into a UAV that is then
    /// consumed by the GBuffer pass as a vertex buffer. Dispatched per
    /// skeletal instance by `SkeletalMeshSubsystem` each frame, ahead of the
    /// main geometry pass.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure.
    [[nodiscard]] RHIPipelineHandle GetGpuSkinning();

    /// Returns the G-Buffer debug visualization pipeline (fullscreen_vs + gbuffer_debug_ps, 1 RT).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Render target: RGBA8Unorm.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetGBufferDebug();

    /// Returns the debug view mode pipeline (fullscreen_vs + debug_view_ps, 1 RT).
    ///
    /// Used by `AddDebugViewPass` to visualize individual G-Buffer channels
    /// (albedo, normals, depth, etc.) selected at runtime via root constants.
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Render target: RGBA8Unorm.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetDebugView();

    /// Returns the shadow depth pipeline (shadow_depth_vs, no pixel shader, depth-only).
    ///
    /// Rasterizer: back-face cull, clockwise front.
    /// Depth: enabled, write enabled.
    /// Render targets: 0 (depth-only).
    /// Depth format: D32Float.
    ///
    /// # Arguments
    /// * `bindless` — If true, omits vertex input layout (SM6.6 path).
    ///   Defaults to the device's bindless capability.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetShadowDepth(bool bindless);

    /// Returns the shadow depth pipeline using the device's default bindless mode.
    [[nodiscard]] RHIPipelineHandle GetShadowDepth();

    /// Returns the local-light shadow pipeline: the depth VS with UZ_SHADOW_LINEAR plus
    /// `shadow_depth_linear_ps.hlsl`, which writes distance / radius to SV_Depth (block A.1).
    [[nodiscard]] RHIPipelineHandle GetShadowDepthLinear(bool bindless);

    /// Returns the instanced G-Buffer pipeline (mesh_vs+UZ_INSTANCED + gbuffer_ps, 3 RT + depth).
    ///
    /// Uses `DrawIndexedInstanced` with per-instance transforms read from a
    /// StructuredBuffer via `SV_InstanceID`. Only available on SM6.6 bindless path.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetGBufferInstanced();

    /// Returns the baked-lightmap G-Buffer pipeline (mesh_vs + gbuffer_ps, both with UZ_LIGHTMAP=1;
    /// the four GBuffer targets plus RT4 baked irradiance, RGBA16Float; depth `Equal`, no depth
    /// write; no culling). r.Lightmap >= 1 only: the GBuffer pass re-draws its lightmapped commands
    /// with it after the opaque pass, so only the visible surface of each lightmapped mesh writes
    /// RT4 whatever the draw order. SM6.6 bindless only (UV1 is a bindless side stream).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged once; the
    /// feature then stays off and the render is the stock one).
    [[nodiscard]] RHIPipelineHandle GetGBufferLightmap();

    /// Returns the instanced shadow depth pipeline (shadow_depth_vs+UZ_INSTANCED, depth-only).
    ///
    /// Uses `DrawIndexedInstanced` with per-instance world matrices read from a
    /// StructuredBuffer via `SV_InstanceID`. Only available on SM6.6 bindless path.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetShadowDepthInstanced();

    /// Returns the sky atmosphere pipeline (fullscreen_vs + sky_atmosphere_ps, 1 RT, no depth).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Render target: RGBA8Unorm.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSkyAtmosphere();

    /// Returns the HDRI skybox pipeline (fullscreen_vs + skybox_cubemap_ps, 1 RT, no depth).
    ///
    /// Renders an HDRI cubemap as the sky background, replacing the procedural
    /// sky atmosphere pass when an external HDRI environment map is active.
    /// Only fills pixels where depth == 0.0 (reversed-Z far plane).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Render target: RGBA16Float (HDR scene color).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetHdriSkybox();

    /// Returns the transmittance LUT compute pipeline (transmittance_lut_cs.hlsl).
    ///
    /// Compute pipeline dispatched once per scene to fill a 256x64 RGBA16F texture
    /// encoding optical transmittance vs (camera height, sun zenith angle).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetTransmittanceLut();

    /// Returns the path tracer fullscreen graphics pipeline (path_tracer_ps.hlsl).
    /// Step 1: writes solid magenta to hdrSceneColor as a runtime mode toggle.
    /// @ref Kajiya 1986 "The Rendering Equation"
    [[nodiscard]] RHIPipelineHandle GetPathTracer();

    /// Returns the aerial perspective volume compute pipeline (aerial_perspective_volume_cs.hlsl).
    /// 32x32x16 RGBA16F 3D texture, precomputed per-frame AP inscattering + transmittance.
    [[nodiscard]] RHIPipelineHandle GetAerialPerspectiveVolume();

    /// Returns the sky cubemap capture compute pipeline (sky_cubemap_cs.hlsl).
    ///
    /// Compute pipeline dispatched to capture sky radiance into a 64x64x6 RGBA16F
    /// cubemap for IBL baking. Reads the transmittance LUT via bindless SRV index.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSkyCubemapCapture();

    /// Returns the sky cubemap capture pixel shader pipeline (fullscreen_vs + sky_cubemap_ps).
    ///
    /// SM5-compatible alternative to the compute path. Renders 6 fullscreen
    /// triangles (one per cubemap face) using explicit register(t0) binding
    /// for the transmittance LUT — no bindless/ResourceDescriptorHeap required.
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Render target: RGBA16F (cubemap face).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSkyCubemapCapturePS();

    /// Returns the tonemap pipeline (fullscreen_vs + tonemap_ps, 1 RT RGBA8).
    ///
    /// Reads HDR scene color (RGBA16F) via bindless SRV, applies exposure + ACES
    /// tonemap + sRGB gamma, outputs LDR to backbuffer.
    [[nodiscard]] RHIPipelineHandle GetTonemap();

    /// Returns the velocity buffer pipeline (fullscreen_vs + velocity_ps, 1 RT RG16Float, no depth).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Blend: None (write velocity directly).
    /// Render target: RG16Float.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetVelocityPass();
    [[nodiscard]] RHIPipelineHandle GetVelocityObject(bool twoSided);

    /// Returns the height fog pipeline (fullscreen_vs + height_fog_ps, 1 RT, alpha blend).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Blend: SrcAlpha / InvSrcAlpha (fog compositing).
    /// Render target: RGBA8Unorm.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetHeightFog();

    /// Returns the cloud composite pipeline (fullscreen triangle, premultiplied-alpha blend).
    ///
    /// Blends half-res volumetric cloud output over the HDR scene color.
    /// Blend mode: Src=One, Dst=SrcAlpha (premultiplied alpha compositing):
    ///   final.rgb = cloud.rgb + scene.rgb * transmittance
    ///
    /// Depth: disabled (no depth test or write).
    /// Render target: RGBA16Float (HDR scene color).
    [[nodiscard]] RHIPipelineHandle GetCloudComposite();

    /// Returns the Hi-Z pyramid compute pipeline (hiz_pyramid_cs.hlsl).
    ///
    /// Compute pipeline dispatched once per mip level to downsample the depth
    /// buffer into a hierarchical Z-buffer for occlusion culling, SSAO, and SSR.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetHiZPyramid();

    /// Returns the GPU frustum + HiZ occlusion culling compute pipeline (gpu_cull_cs.hlsl).
    ///
    /// Two-phase culling: frustum test (always) + HiZ occlusion test (optional,
    /// requires bindless SM6.6). Projects bounding spheres to screen-space rects,
    /// selects Hi-Z mip level, and rejects occluded instances.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetGpuCull();

    /// Returns the DFS object culling compute pipeline (dfs_cull_objects_cs.hlsl).
    ///
    /// Frustum-culls SDF objects against the shadow convex hull and appends
    /// surviving indices to a compacted buffer for the cone tracing pass.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetDfsCullObjects();

    /// Returns the DFS cone tracing compute pipeline (dfs_cone_trace_cs.hlsl).
    ///
    /// Per-pixel ray march through mesh SDFs with cone expansion for soft shadows.
    /// Reads the culled object list and outputs a shadow factor texture.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetDfsConeTrace();

    /// Returns the TAA resolve compute pipeline (taa_resolve_cs.hlsl).
    ///
    /// Temporal anti-aliasing resolve pass: samples current frame and history,
    /// performs YCoCg neighborhood clamping, and blends with HDR weighting.
    ///
    /// @ref Karis 2014 "High Quality Temporal Supersampling" (SIGGRAPH Advances)
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetTaaResolve();

    /// Returns the TAA resolve pipeline compiled with UZ_TAA_SILHOUETTE_REJECT=1 (r.TAA.SilhouetteReject): the
    /// history rejection across silhouettes. Compiled on first use; a compile failure is logged once and the handle
    /// stays invalid, so the caller keeps the default pipeline (whose shader text is the prior resolve, unchanged).
    [[nodiscard]] RHIPipelineHandle GetTaaResolveSilhouette();

    /// Returns the TSR velocity dilation compute pipeline (tsr_resolve_cs.hlsl + TSR_PASS_DILATE_VELOCITY).
    ///
    /// @ref Yang et al. 2020 "Temporal Super Resolution" — closest depth search, velocity dilation
    [[nodiscard]] RHIPipelineHandle GetTsrDilateVelocity();

    /// Returns the TSR shading rejection compute pipeline (tsr_resolve_cs.hlsl + TSR_PASS_REJECT_SHADING).
    [[nodiscard]] RHIPipelineHandle GetTsrRejectShading();

    /// Returns the TSR history update compute pipeline (tsr_resolve_cs.hlsl + TSR_PASS_UPDATE_HISTORY).
    [[nodiscard]] RHIPipelineHandle GetTsrUpdateHistory();

    /// Returns the SSR trace compute pipeline (ssr_trace_cs.hlsl).
    ///
    /// Per-pixel screen-space reflection ray marching using the Hi-Z depth
    /// pyramid for acceleration. Reads depth, normals, Hi-Z pyramid, and scene
    /// color; writes ray-hit color + confidence to an RGBA16F output texture.
    ///
    /// @ref McGuire & Mara 2014 "Efficient GPU Screen-Space Ray Tracing"
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSsrTrace();

    /// Returns the SSR resolve compute pipeline (ssr_resolve_cs.hlsl).
    ///
    /// Composites SSR trace output with Fresnel-weighted blending and
    /// roughness-based filtering. Reads trace result + G-Buffer normals +
    /// depth; writes final SSR reflection color with blend weight in alpha.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSsrResolve();

    /// Returns the SSR temporal accumulation compute pipeline (ssr_temporal_cs.hlsl).
    ///
    /// Blends current-frame resolved SSR with reprojected history using
    /// motion-vector reprojection and 3x3 neighborhood variance clipping.
    /// Reads resolved SSR, SSR history, and velocity buffer; writes
    /// temporally-accumulated SSR to the ping-pong history target.
    ///
    /// @ref Stachowiak 2015 "Stochastic Screen-Space Reflections" — temporal accumulation
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSsrTemporal();

    /// Returns the corrected SSR temporal pipeline: ssr_temporal_cs.hlsl compiled with UZ_SSR_TEMPORAL_FIX=1
    /// (r.RayTracing.Reflections.TemporalFix). Compiled on first use; a compile failure is logged once and the
    /// handle stays invalid, so the caller keeps the default pipeline.
    [[nodiscard]] RHIPipelineHandle GetSsrTemporalFix();

    /// Returns the SSR spatial bilateral denoise compute pipeline (ssr_spatial_denoise_cs.hlsl).
    ///
    /// Post-temporal cleanup filter that removes residual per-pixel noise using
    /// depth + normal edge-stopping weights. Prevents SSR noise from contaminating
    /// TAA's neighborhood variance statistics on adjacent surfaces.
    ///
    /// @ref AMD FidelityFX SSSR "DNSR_Prefilter" — bilateral spatial denoise
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetSsrSpatialDenoise();

    /// Returns the SSR post-TAA composite compute pipeline (ssr_composite_cs.hlsl).
    ///
    /// Composites denoised SSR reflections onto the TAA-resolved image.
    /// Runs AFTER TAA to prevent SSR noise from contaminating TAA's
    /// neighborhood variance statistics.
    [[nodiscard]] RHIPipelineHandle GetSsrComposite();

    /// Returns the SSR tile classification compute pipeline (ssr_tile_classify_cs.hlsl).
    /// @ref AMD FidelityFX SSSR — classifies 8x8 tiles and compacts ray list.
    [[nodiscard]] RHIPipelineHandle GetSsrTileClassify();

    /// Returns the SSR indirect args prepare compute pipeline (ssr_prepare_indirect_cs.hlsl).
    /// @ref AMD FidelityFX SSSR — converts ray count to DispatchIndirectArgs.
    [[nodiscard]] RHIPipelineHandle GetSsrPrepareIndirect();

    /// Returns the color grading LUT compute pipeline (color_grading_lut_cs.hlsl).
    ///
    /// Generates a 32x32x32 3D LUT that bakes the entire color grading +
    /// tonemapping pipeline into a single texture lookup. Dispatched once
    /// when settings change, then the tonemap shader samples the LUT.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetColorGradingLut();

    /// Returns the motion blur compute pipeline (motion_blur_cs.hlsl).
    ///
    /// Per-pixel velocity-based directional blur. Reads HDR scene color,
    /// velocity buffer, and depth; writes blurred scene color.
    ///
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetMotionBlur();

    /// Returns the motion blur tile max compute pipeline (motionblur_tilemax_cs.hlsl).
    ///
    /// For each 16x16 tile of the velocity buffer, finds the maximum velocity
    /// magnitude and outputs the dominant velocity vector. Produces a downsampled
    /// velocity texture at (width/16) x (height/16).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetMotionBlurTileMax();

    /// Returns the motion blur neighbor max compute pipeline (motionblur_neighbormax_cs.hlsl).
    ///
    /// For each tile, finds the maximum velocity from its 3x3 neighborhood.
    /// Ensures fast-moving objects produce blur extending beyond their tile.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetMotionBlurNeighborMax();

    /// Returns the DOF setup compute pipeline (dof_setup_cs.hlsl).
    ///
    /// Computes per-pixel Circle of Confusion from the depth buffer using
    /// the thin-lens equation. Outputs signed R16F CoC texture.
    ///
    /// @ref thin-lens Circle of Confusion model
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetDofSetup();

    /// Returns the DOF blur compute pipeline (dof_blur_cs.hlsl).
    ///
    /// Disc-shaped gather blur driven by the CoC texture. Samples in concentric
    /// rings with per-sample CoC weighting.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetDofBlur();

    /// Returns the FXAA 3.11 pipeline (fullscreen_vs + fxaa_ps, 1 RT RGBA8Unorm).
    ///
    /// Fullscreen anti-aliasing pass that runs on LDR scene color after tonemapping.
    /// Only used when TAA is disabled (FXAA and TAA are mutually exclusive).
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Blend: None.
    /// Render target: RGBA8Unorm (backbuffer).
    ///
    /// @ref Lottes 2011 "FXAA 3.11"
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetFxaa();

    /// Returns the CAS sharpening pipeline (fullscreen_vs + cas_sharpen_ps, 1 RT RGBA8Unorm).
    ///
    /// Contrast Adaptive Sharpening pass that runs on LDR scene color after
    /// tonemapping and before FXAA. Enhances edges without amplifying noise.
    ///
    /// Rasterizer: no cull (fullscreen triangle).
    /// Depth: disabled.
    /// Blend: None.
    /// Render target: RGBA8Unorm (backbuffer or FXAA intermediate).
    ///
    /// @source AMD FidelityFX CAS — ffx_cas.h
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetCasSharpen();

    // ── Pass Inspector Visualization Pipeline ───────────────────────────

    /// Returns the vis fullscreen pipeline for PassInspector visualization.
    ///
    /// Renders any intermediate render target fullscreen with display-mode-specific
    /// interpretation (color, grayscale, depth, HDR false-color, normal, velocity).
    /// Uses fullscreen_vs + vis_fullscreen_ps.
    [[nodiscard]] RHIPipelineHandle GetVisFullscreen();

    // ── SSGI Compute Pipelines ──────────────────────────────────────────

    /// Returns the SSGI previous frame color reduction compute pipeline.
    ///
    /// Downsamples full-res prev-frame HDR to half-res with Karis luminance
    /// weighting for firefly suppression.
    ///
    [[nodiscard]] RHIPipelineHandle GetSsgiPrevColorReduce();

    /// Returns the SSGI trace compute pipeline.
    ///
    /// Per-pixel cosine-hemisphere ray march in screen space against the HiZ
    /// depth buffer. On hit, samples reduced prev-frame color with Karis weighting.
    ///
    [[nodiscard]] RHIPipelineHandle GetSsgiTrace();
    /// Lazy DXR permutations; the original pipelines remain the non-DXR fallback.
    [[nodiscard]] RHIPipelineHandle GetSsgiDxrTrace();
    [[nodiscard]] RHIPipelineHandle GetSsgiDxrUpsample();
    /// Lazy `UZ_GI_HIT_SPECULAR=1` permutations of the gather trace and upsample, plain and DXR
    /// (`r.GI.FinalGather.HitSpecular`, docs/analysis/lumen-radiance-cache-stability/06): the sun's GGX
    /// lobe at the gather's hit vertices. The default pipelines compile the unchanged text, so OFF is
    /// byte-identical; invalid when the variant failed to compile (the gather runs the plain pipelines).
    [[nodiscard]] RHIPipelineHandle GetSsgiTraceHitSpecular();
    [[nodiscard]] RHIPipelineHandle GetSsgiDxrTraceHitSpecular();
    [[nodiscard]] RHIPipelineHandle GetSsgiUpsampleHitSpecular();
    [[nodiscard]] RHIPipelineHandle GetSsgiDxrUpsampleHitSpecular();
    /// `r.GI.HitMaterial.WrapUv` (docs/analysis/lumen-radiance-cache-stability/07-firstbounce-diffuse-decomposition): the
    /// `UZ_GI_HIT_UV_WRAP=1` permutation of every pipeline whose entry shader fetches the GI material
    /// table's albedo / emissive at a hit (gi_hit_material.hlsli): the DXR gather trace and upsample
    /// (plain and hit-specular), the DDGI probe trace, the surface-cache feed and indirect writers, the
    /// RT reflections. Each is the pipeline's own define string with the wrap define appended, built on
    /// first use (the hit-specular mechanism above), so the default pipelines compile the unchanged text
    /// and OFF is byte-identical; invalid when the variant failed to compile (never retried; the caller
    /// runs the default pipeline).
    enum class GiHitUvWrapVariant : uint8_t {
        SsgiDxrTrace,               ///< SsgiTraceCS    UZ_GATHER_DXR=1
        SsgiDxrTraceHitSpecular,    ///< SsgiTraceCS    UZ_GATHER_DXR=1;UZ_GI_HIT_SPECULAR=1
        SsgiDxrUpsample,            ///< SsgiUpsampleCS UZ_GATHER_DXR=1
        SsgiDxrUpsampleHitSpecular, ///< SsgiUpsampleCS UZ_GATHER_DXR=1;UZ_GI_HIT_SPECULAR=1
        DdgiProbeTrace,             ///< DdgiProbeTraceCS
        SurfaceCacheFeed,           ///< SurfaceCacheFeedCS
        SurfaceCacheIndirect,       ///< SurfaceCacheIndirectCS
        RtReflection,               ///< RtReflectionCS
        Count
    };
    [[nodiscard]] RHIPipelineHandle GetGiHitUvWrap(GiHitUvWrapVariant variant);
    /// `r.GI.HitMaterial.PerMesh` (docs/analysis/lumen-radiance-cache-stability/08-per-mesh-hit-material): the
    /// `UZ_GI_HIT_PERMESH=1` permutation of the DXR hit-specular gather trace and upsample (plain and UV-wrap):
    /// the hit reads its mesh's roughness / metallic from the sibling material table and shades with the path
    /// tracer's F0 / (1 - metallic) / E_spec coupling. A superset of the hit-specular define set, built on
    /// first use (the UV-wrap mechanism above), so the default pipelines compile the unchanged text and OFF
    /// is byte-identical; invalid when the variant failed to compile (never retried; the caller runs the
    /// hit-specular pipeline).
    enum class GiHitPerMeshVariant : uint8_t {
        SsgiDxrTrace,          ///< SsgiTraceCS    UZ_GATHER_DXR=1;UZ_GI_HIT_SPECULAR=1;UZ_GI_HIT_PERMESH=1
        SsgiDxrTraceWrapUv,    ///< SsgiTraceCS    the above + UZ_GI_HIT_UV_WRAP=1
        SsgiDxrUpsample,       ///< SsgiUpsampleCS UZ_GATHER_DXR=1;UZ_GI_HIT_SPECULAR=1;UZ_GI_HIT_PERMESH=1
        SsgiDxrUpsampleWrapUv, ///< SsgiUpsampleCS the above + UZ_GI_HIT_UV_WRAP=1
        Count
    };
    [[nodiscard]] RHIPipelineHandle GetGiHitPerMesh(GiHitPerMeshVariant variant);

    /// Returns the SSGI spatial denoise compute pipeline.
    ///
    /// Cross-bilateral spatial filter with depth+normal edge-stopping (8 samples).
    ///
    [[nodiscard]] RHIPipelineHandle GetSsgiSpatialDenoise();

    /// Returns the SSGI temporal accumulation compute pipeline.
    ///
    /// Velocity-reprojected temporal accumulation with neighborhood variance clipping.
    ///
    [[nodiscard]] RHIPipelineHandle GetSsgiTemporalAccum();
    [[nodiscard]] RHIPipelineHandle GetSsgiStableTemporalAccum();

    /// Returns the SSGI bilateral upsample compute pipeline.
    ///
    /// Joint bilateral upsample from half-res to full-res using depth+normal weights.
    ///
    [[nodiscard]] RHIPipelineHandle GetSsgiBilateralUpsample();

    /// Screen-space ReSTIR GI (Lumen-parity phase C, `r.GI.ReSTIR`): the gather's cosine rays
    /// as reservoir candidates, temporal reuse, spatial reuse + resolve. Created on first use,
    /// never warmed up: the path is opt-in and OFF dispatches the trace pipeline above unchanged.
    [[nodiscard]] RHIPipelineHandle GetSsgiRestirInitial();
    [[nodiscard]] RHIPipelineHandle GetSsgiRestirTemporal();
    [[nodiscard]] RHIPipelineHandle GetSsgiRestirSpatial();

    // ── SVGF Denoiser Compute Pipelines ─────────────────────────────────

    /// Returns the SVGF temporal reprojection compute pipeline.
    [[nodiscard]] RHIPipelineHandle GetSvgfReproject();

    /// Returns the SVGF moments spatial filter compute pipeline.
    [[nodiscard]] RHIPipelineHandle GetSvgfFilterMoments();

    /// Returns the SVGF à-trous wavelet filter compute pipeline.
    [[nodiscard]] RHIPipelineHandle GetSvgfAtrous();

    // ── Volumetric Fog Compute Pipelines ──────────────────────────────────

    /// Returns the volumetric fog inject compute pipeline.
    /// Evaluates density + light at each froxel, writes inscattering + extinction.
    [[nodiscard]] RHIPipelineHandle GetVolumetricFogInject();

    /// Returns the volumetric fog scatter integration compute pipeline.
    /// Front-to-back accumulation of inscattering + transmittance per column.
    [[nodiscard]] RHIPipelineHandle GetVolumetricFogScatter();

    /// Returns the volumetric fog composite pipeline (fullscreen, alpha blend).
    /// Samples integrated froxel volume at scene depth, applies fog.
    [[nodiscard]] RHIPipelineHandle GetVolumetricFogComposite();

    // ── God Rays Compute Pipeline ────────────────────────────────────────

    /// Returns the god rays radial blur compute pipeline.
    [[nodiscard]] RHIPipelineHandle GetGodRays();

    // ── GDF + Radiance Cache Compute Pipelines ─────────────────────────

    /// Returns the GDF composite compute pipeline (global_sdf_composite_cs.hlsl).
    ///
    /// Per-voxel composite of mesh SDFs into a global distance field clipmap.
    /// Dispatched once per dirty clipmap (4x4x4 thread groups for 64^3 voxels).
    ///
    [[nodiscard]] RHIPipelineHandle GetGdfComposite();

    /// Returns the mesh SDF bake compute pipeline (mesh_sdf_bake_cs.hlsl).
    /// Per-voxel brute-force closest-point-on-triangle. 4x4x4 thread groups.
    [[nodiscard]] RHIPipelineHandle GetMeshSdfBake();

    /// FNV-1a of the mesh SDF bake shader's bytecode (0 when unavailable): part of the mesh
    /// SDF cache key, so a shader change invalidates the cached fields (block B.3).
    [[nodiscard]] uint64_t GetMeshSdfBakeShaderHash();

    /// Returns the radiance cache trace compute pipeline (radiance_cache_trace_cs.hlsl).
    ///
    /// Per-probe ray trace through the GDF, accumulates radiance into L2 SH.
    /// 64 threads per group, one thread per probe.
    ///
    [[nodiscard]] RHIPipelineHandle GetRadianceCacheTrace();

    /// The stage-1 stability variant of the radiance cache trace (`UZ_RC_STABILITY=1`: periodic
    /// ray rotation, count-capped blend with a change detector, classification hysteresis -
    /// docs/analysis/lumen-radiance-cache-stability). `GetRadianceCacheTrace()` compiles the same
    /// source without the define, i.e. exactly the text before the stage-1 additions, so with the
    /// stability CVars at their defaults the probes stay bit-identical. The GI pass selects this
    /// pipeline when `RadianceCache::StabilityEnabled()`; invalid when the variant failed to compile
    /// (the caller falls back to the default pipeline).
    [[nodiscard]] RHIPipelineHandle GetRadianceCacheTraceStability();

    /// The `UZ_GI_HIT_SPECULAR=1` variants of the radiance cache trace, alone and combined with
    /// `UZ_RC_STABILITY=1` (`r.GI.FinalGather.HitSpecular`, doc 06 section 6.2): the probe writer shades
    /// its hits with the same sun lobe and D7 weight as the gather, so cache and gather agree. The GI
    /// pass selects among the four trace pipelines on (RadianceCache::StabilityEnabled(),
    /// SSGIRenderer::HitSpecularEnabled()); invalid when the variant failed to compile.
    [[nodiscard]] RHIPipelineHandle GetRadianceCacheTraceHitSpecular();
    [[nodiscard]] RHIPipelineHandle GetRadianceCacheTraceStabilityHitSpecular();

    /// Returns the DDGI probe update compute pipeline (DXR inline ray tracing).
    ///
    /// Hardware-RT counterpart to `GetRadianceCacheTrace()`. Writes into the
    /// same L2 SH probe buffer using the same 7-float4 packing, so the
    /// deferred lighting sample path is unchanged. Selected at runtime when
    /// `r.RayTracing.GI` is enabled and the device supports DXR 1.1
    /// (`RayQuery<>`).
    ///
    /// @ref Majercik 2019 "DDGI" — ray-traced irradiance probes
    /// @ref Microsoft DirectX-Specs "Inline Raytracing (DXR 1.1)"
    [[nodiscard]] RHIPipelineHandle GetDdgiProbeUpdate();

    /// Returns the DDGI probe trace compute pipeline (`ddgi_probe_trace_cs.hlsl`, block B.6):
    /// one thread per probe ray, writes the (radiance, hitT) and hit-info ray buffers that
    /// `GetDdgiProbeUpdate()` integrates per atlas texel. Before it, every atlas texel traced
    /// the probe's rays itself (292 traces of each ray).
    [[nodiscard]] RHIPipelineHandle GetDdgiProbeTrace();

    /// The radiance cache's depth-moments pass (stage 2 of docs/analysis/lumen-radiance-cache-stability,
    /// `r.GI.RadianceCache.Visibility`): `ddgi_probe_update_cs.hlsl` compiled with `UZ_RC_DEPTH=1`, the
    /// DDGI depth pass run on the cache's own ray buffers (ray directions from the info buffer, the
    /// cache's probe budget, a cleared texel takes the new moments). `GetDdgiProbeUpdate()` compiles the
    /// same source without the define, i.e. exactly the DDGI writer before it. Invalid when the variant
    /// failed to compile (the cache then runs without visibility).
    [[nodiscard]] RHIPipelineHandle GetRadianceCacheDepthMoments();

    /// Returns the DDGI atlas border-fill compute pipeline (`ddgi_border_fill_cs.hlsl`):
    /// copies each probe tile's interior into its 1-texel octahedral border after the probe
    /// update, and clears both atlases once at creation. Without it the deferred lighting's
    /// bilinear tap read uninitialised texels at the tile edges (followup-01, H-55).
    [[nodiscard]] RHIPipelineHandle GetDdgiBorderFill();

    /// Returns the hardware ray-traced reflection compute pipeline (`rt_reflection_cs.hlsl`,
    /// stage 1): one mirror ray per pixel the screen trace left without a confident hit, inline
    /// `RayQuery` against the TLAS, the hit shaded from the global distance field + sun as the
    /// DDGI writer does. Created on first use only when `r.RayTracing.Reflections` is on.
    [[nodiscard]] RHIPipelineHandle GetRtReflection();

    /// Returns the surface radiance cache resolve compute pipeline (`surface_cache_resolve_cs.hlsl`,
    /// Phase D stage 1): one thread per hash entry folding the frame's accumulators into the
    /// per-frame EMA, ageing / evicting cells, or clearing the table. Created on first use only
    /// when `r.GI.SurfaceCache` is on.
    [[nodiscard]] RHIPipelineHandle GetSurfaceCacheResolve();

    /// Returns the surface radiance cache feed compute pipeline (`surface_cache_feed_cs.hlsl`,
    /// Phase D stage 3): one thread per radiance-cache probe ray, an inline `RayQuery` on the TLAS
    /// whose exact-material hit shading is accumulated into the SDF consumers' cells. Created on
    /// first use only when `r.GI.SurfaceCache` is on with `.FeedRays` > 0.
    [[nodiscard]] RHIPipelineHandle GetSurfaceCacheFeed();

    /// Returns the surface radiance cache relight compute pipeline (`surface_cache_relight_cs.hlsl`,
    /// Phase D stage 4): one thread per entry of the frame's slice, re-shading the direct layer of
    /// the live cells from their surface records (sun + local lights, shadow rays on the TLAS).
    /// Created on first use only when `r.GI.SurfaceCache` is on with `.Relight`.
    [[nodiscard]] RHIPipelineHandle GetSurfaceCacheRelight();

    /// Returns the surface radiance cache cell-indirect compute pipeline
    /// (`surface_cache_indirect_cs.hlsl`, Phase D stage 4): finite-depth whole-table Jacobi
    /// iterations, with distinct previous/next storage and cosine rays on the TLAS.
    /// Created on first use only when `r.GI.SurfaceCache` is on with `.MultiBounce` and
    /// `.IndirectRays` > 0.
    [[nodiscard]] RHIPipelineHandle GetSurfaceCacheIndirect();

    /// Returns the radiance cache probe side classifier (`probe_side_cs.hlsl`, followup-01
    /// candidate `r.GI.RadianceCache.ProbeClassification` = 1): for every probe, the nearest mesh
    /// triangle over the scene's instances — the side the probe lies on and the direction from the
    /// face to the probe.
    [[nodiscard]] RHIPipelineHandle GetProbeSide();

    /// Returns the radiance cache probe reachability passes (`probe_reach_cs.hlsl`, followup-01
    /// candidate `r.GI.RadianceCache.ProbeClassification` = 3): air grid, flood fill from the camera
    /// and the per-probe decision, one pipeline selected by a root constant.
    [[nodiscard]] RHIPipelineHandle GetProbeReach();

    /// Returns the DBuffer decal render pipeline (decal_vs + decal_ps, 3 RT, no depth).
    ///
    /// Rasterizer: front-face cull (render back faces of decal OBB).
    /// Depth: disabled (depth read via SRV in pixel shader).
    /// Blend: SrcAlpha / InvSrcAlpha on all 3 render targets.
    /// Render targets: 3x RGBA8Unorm (DBuffer A, B, C).
    ///
    /// @ref Valient 2014 "Deferred Rendering in Killzone: Shadow Fall"
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure.
    [[nodiscard]] RHIPipelineHandle GetDecalRender();

    /// Returns the DBuffer application compute pipeline (decal_apply_cs.hlsl).
    ///
    /// Fullscreen compute dispatch that merges DBuffer into GBuffer.
    /// 8x8x1 thread groups.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure.
    [[nodiscard]] RHIPipelineHandle GetDecalApply();

    // ── VFX Particle Pipelines ──────────────────────────────────────────

    /// Returns the particle billboard pipeline (particle_billboard_vs + particle_billboard_ps).
    ///
    /// Renders GPU particles as camera-facing billboard quads using DrawIndirect
    /// with vertexCount = aliveParticles * 6 (no vertex/index buffer required).
    ///
    /// Blend: SrcAlpha / InvSrcAlpha (standard alpha compositing).
    /// Depth: enabled (read-only, no write — particles do not occlude).
    /// Rasterizer: no cull (billboards are single-sided but may flip orientation).
    /// Render target: RGBA16Float (HDR scene color).
    /// Depth format: D32Float.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleBillboard();

    /// Returns the additive particle billboard pipeline (particle_billboard_vs + particle_billboard_ps).
    ///
    /// Identical geometry to `GetParticleBillboard()` but uses One/One additive
    /// blending for emissive effects (fire, sparks, magic, energy).
    /// No sorting required since additive blending is order-independent.
    ///
    /// Blend: One / One (additive).
    /// Depth: enabled (read-only, no write).
    /// Rasterizer: no cull.
    /// Render target: RGBA16Float (HDR scene color).
    /// Depth format: D32Float.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleBillboardAdditive();
    [[nodiscard]] RHIPipelineHandle GetParticleBillboardPremulAlpha();

    /// Returns the particle spawn compute pipeline (particle_spawn_cs.hlsl).
    ///
    /// Initializes newly emitted particles with position, velocity, lifetime,
    /// and other per-particle attributes. Dispatched with threadCount = emitCount.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleSpawnCS();

    /// Returns the particle update compute pipeline (particle_update_cs.hlsl).
    ///
    /// Steps the simulation forward: integrates velocity, applies forces/gravity,
    /// ages particles, and writes dead indices to the free list. Dispatched with
    /// threadCount = maxParticles.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleUpdateCS();

    /// Returns the particle indirect args compute pipeline (particle_indirect_args_cs.hlsl).
    ///
    /// Reads the alive count from the particle state buffer and writes DrawIndirect /
    /// DispatchIndirect argument structs for the rendering and instance-transform passes.
    /// Single-thread dispatch (1,1,1).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleIndirectArgsCS();

    /// Returns the particle mesh instance transform compute pipeline (particle_mesh_instance_cs.hlsl).
    ///
    /// Converts per-particle position/rotation/scale into per-instance world matrices
    /// written to a StructuredBuffer consumed by the instanced mesh draw call.
    /// Dispatched with threadCount = aliveParticles.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleMeshInstanceCS();

    /// Returns the particle bitonic sort compute pipeline (particle_sort_cs.hlsl).
    ///
    /// Two-phase depth sort: phase 0 generates sort keys and performs a local
    /// bitonic sort within each thread group using shared memory; phase 1
    /// dispatches global merge passes across thread group boundaries.
    /// Output: sorted index buffer for back-to-front alpha-blended rendering.
    ///
    /// @ref Batcher 1968 "Sorting Networks and Their Applications" — bitonic merge sort
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleSortCS();

    /// Returns the deferred decal projection pipeline (decal_deferred_vs + decal_deferred_ps).
    ///
    /// Renders a unit cube per decal with front-face culling (draws the inside of the
    /// box). The pixel shader reprojects world position from depth and writes to the
    /// G-Buffer (albedo, normal, roughness/metallic). Depth is read-only.
    ///
    /// Rasterizer: front-face cull (RHICullMode::Front).
    /// Depth: read-only, Greater (reversed-Z).
    /// Blend: disabled (opaque overwrite for now).
    /// Render targets: 4 matching GBuffer (albedo RGBA8, normal RGBA8, position RGBA32F, emissive RGBA16F).
    /// Depth format: D32Float.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetDecalDeferred();

    /// Returns the trail ribbon pipeline (trail_vs + trail_ps, alpha blended, two-sided).
    ///
    /// Renders ribbon geometry generated from trail control points. Uses SV_VertexID
    /// to read from a structured buffer (no vertex input layout). Two-sided rendering
    /// with alpha blending over HDR scene color.
    ///
    /// Rasterizer: no cull (two-sided ribbons).
    /// Depth: read-only, Greater (reversed-Z).
    /// Blend: SrcAlpha / InvSrcAlpha.
    /// Render target: RGBA16Float (HDR scene color).
    /// Depth format: D32Float.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetTrailRibbon();

    /// Returns the instanced mesh particle pipeline (particle_mesh_vs + particle_mesh_ps).
    ///
    /// Renders 3D mesh instances with pre-computed per-particle world transforms
    /// from ParticleMeshInstanceCS. Two variants: opaque (depth writes) and
    /// transparent (alpha blend, no depth writes). This returns the OPAQUE variant.
    ///
    /// Rasterizer: back-face cull.
    /// Depth: enabled, write enabled, Greater (reversed-Z).
    /// Blend: disabled (opaque).
    /// Render target: RGBA16Float (HDR scene color).
    /// Depth format: D32Float.
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetParticleMeshOpaque();

    /// Returns the transparent variant of the instanced mesh particle pipeline.
    ///
    /// Same shaders as GetParticleMeshOpaque() but with:
    /// Depth: read-only (no writes).
    /// Blend: SrcAlpha / InvSrcAlpha.
    [[nodiscard]] RHIPipelineHandle GetParticleMeshTransparent();

    /// Returns the flipbook debug pipeline (flipbook_debug_vs + flipbook_debug_ps).
    ///
    /// Renders a screen-space quad in the top-right corner that samples a sprite
    /// atlas with time-based frame cycling. Used to verify atlas sampling math
    /// independently of the particle data flow.
    ///
    /// Geometry: 2 triangles via SV_VertexID (Draw(6,1,0,0)), no vertex buffer.
    /// Rasterizer: no cull.
    /// Depth: disabled (no depth test, no depth write).
    /// Blend: disabled (opaque overwrite).
    /// Render target: RGBA8Unorm (backbuffer, post-tonemap).
    /// Depth format: Unknown (no depth attachment).
    ///
    /// # Returns
    /// Valid `RHIPipelineHandle` on success, invalid handle on failure (error logged).
    [[nodiscard]] RHIPipelineHandle GetFlipbookDebugPSO();

    /// Pre-creates all standard pipelines eagerly instead of on first use.
    ///
    /// Call at scene load time to avoid hitches during the first frame.
    /// Internally calls every `Get*()` method for both bindless and SM5 variants.
    /// Pipelines that fail to compile are logged but do not abort warmup.
    ///
    /// # Returns
    /// Number of pipelines successfully created (max 8: 4 types x 2 bindless variants,
    /// though lighting/debug have no bindless variant so max is typically 6).
    uint32_t WarmupAll();

    /// Returns true if `Init()` has been called successfully and `Shutdown()`
    /// has not been called since.
    [[nodiscard]] bool IsInitialized() const noexcept { return m_initialized; }

private:
    #include "pipeline_library_impl.h"

    // ── VFX pipeline members (from VFX system PR) ───────────────────────
    // ── VFX shader/pipeline ensure methods ──────────────────────────────
    [[nodiscard]] bool EnsureParticleBillboardShaders();
    [[nodiscard]] bool EnsureParticleSpawnCSShader();
    [[nodiscard]] bool EnsureParticleUpdateCSShader();
    [[nodiscard]] bool EnsureParticleIndirectArgsCSShader();
    [[nodiscard]] bool EnsureParticleMeshInstanceCSShader();
    [[nodiscard]] bool EnsureParticleSortCSShader();
    [[nodiscard]] bool EnsureDecalDeferredShaders();
    [[nodiscard]] bool EnsureTrailRibbonShaders();
    [[nodiscard]] bool EnsureParticleMeshShaders();
    [[nodiscard]] bool EnsureFlipbookDebugShaders();

    // ── VFX cached shader handles ────────────────────────────────────────
    RHIShaderHandle m_particleBillboardVS       = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleBillboardPS       = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleSpawnCS           = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleUpdateCS          = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleIndirectArgsCS    = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleMeshInstanceCS    = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleSortCS            = RHIShaderHandle::Invalid();
    RHIShaderHandle m_decalDeferredVS           = RHIShaderHandle::Invalid();
    RHIShaderHandle m_decalDeferredPS           = RHIShaderHandle::Invalid();
    RHIShaderHandle m_trailVS                   = RHIShaderHandle::Invalid();
    RHIShaderHandle m_trailPS                   = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleMeshVS            = RHIShaderHandle::Invalid();
    RHIShaderHandle m_particleMeshPS            = RHIShaderHandle::Invalid();
    RHIShaderHandle m_flipbookDebugVS           = RHIShaderHandle::Invalid();
    RHIShaderHandle m_flipbookDebugPS           = RHIShaderHandle::Invalid();

    // ── VFX cached pipeline handles ──────────────────────────────────────
    RHIPipelineHandle m_particleBillboard          = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleBillboardAdditive  = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleBillboardPremulAlpha = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleSpawnCS_PSO        = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleUpdateCS_PSO       = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleIndirectArgsCS_PSO = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleMeshInstanceCS_PSO = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleSortCS_PSO         = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_decalDeferred              = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_trailRibbon                = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleMeshOpaque         = RHIPipelineHandle::Invalid();
    RHIPipelineHandle m_particleMeshTransparent    = RHIPipelineHandle::Invalid();
    bool              m_particleMeshOpaqueFailed      = false;
    bool              m_particleMeshTransparentFailed = false;
    RHIPipelineHandle m_flipbookDebug              = RHIPipelineHandle::Invalid();
};

} // namespace uz
