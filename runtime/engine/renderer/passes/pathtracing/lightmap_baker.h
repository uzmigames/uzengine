#pragma once

/// Offline GPU lightmap baker (phase2_baked-lightmap-gi Phase D, decisions D3/D4/D5).
///
/// Produces the atlas Phase C consumes: for every static instance whose mesh carries the
/// Phase A UV1 side stream, the baker allocates a rect of the scene atlas, rasterizes the
/// mesh's UV1 charts into atlas space (world position + shading normal per texel), traces
/// N samples per texel of *indirect* irradiance with the DXR path tracer's own closest-hit
/// and light sampling (E/pi, albedo excluded - the units the deferred pass's RT4 expects),
/// denoises in texture space (edge-aware a-trous), dilates chart borders so bilinear sampling
/// at seams never reads an empty texel, reads the RGBA16F result back, writes it as an
/// `.uztexture` (Phase B format) and rewrites the `.uzscene` with `lightmapPath` and every
/// instance's `lightmapped` / `lightmapScaleBias`, so `r.Lightmap=1` picks it up unchanged.
///
/// The bake runs over several engine frames inside the render graph (one raster frame, then
/// `samplesPerFrame` DispatchRays per frame until `samplesPerTexel`, then filter + readback):
/// every submission stays far below the OS GPU timeout and the TLAS/material tables are the
/// ones the frame already built. DX12 + SM6.6 bindless + DXR only, like the path tracer.

#include "constant_buffers.h"
#include "render_graph_types.h"
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace uz {
class IRHIDevice;
class IRHICommandList;
class RTManager;
class World;
class IVFS;
class PipelinePathTracerPass;
struct DrawCommand;
struct GPUMesh;
namespace rg { class RgBuilder; }

/// What `--bake-lightmaps` asks for. Paths are VFS-relative; the baker resolves them through
/// the loose-file VFS for writing.
struct LightmapBakeRequest {
    uint32_t atlasSize = 2048;        ///< Square atlas side in texels (RGBA16F -> 32 MB at 2048).
    uint32_t samplesPerTexel = 256;   ///< Paths traced per covered texel.
    uint32_t samplesPerFrame = 8;     ///< DispatchRays per engine frame (bounds GPU time per submit).
    uint32_t maxBounces = 4;          ///< Surface vertices per path after the texel (PT semantics).
    uint32_t denoiseIterations = 3;   ///< A-trous passes (step 1, 2, 4, ...); 0 = raw accumulation.
    uint32_t dilateTexels = 4;        ///< Seam dilation radius in texels (<= packer padding).
    float    rayOffset = 0.1f;        ///< Ray origin offset along the normal, world units (cm).
    std::string atlasVfsPath;         ///< Output `.uztexture`, VFS-relative (derived from the scene when empty).
    std::string sceneVfsPath;         ///< The `.uzscene` to update (VFS-relative). Required.
};

enum class LightmapBakeState : uint8_t {
    Idle,          ///< No bake requested.
    Rasterizing,   ///< Next frame rasterizes the UV1 charts.
    Accumulating,  ///< Tracing samples.
    Filtering,     ///< Denoise + dilate + readback copy recorded.
    Writing,       ///< Readback mapped and files written next frame.
    Done,          ///< Files written; `GetSummary()` describes the result.
    Failed         ///< Unrecoverable error; `GetSummary()` says why.
};

/// Per-texel bake root block (b5 in the bake RT root signature; the rest is the path tracer's).
struct LightmapBakeRoot {
    uint32_t positionSrv;     ///< RGBA32F: world position xyz, w = coverage (0 = no chart here).
    uint32_t normalSrv;       ///< RGBA32F: shading normal xyz.
    uint32_t atlasWidth;
    uint32_t atlasHeight;
    float    rayOffset;       ///< Origin offset along the normal.
    uint32_t sampleCount;     ///< Samples this dispatch adds per texel (1).
    uint32_t padding0;
    uint32_t padding1;
};
static_assert(sizeof(LightmapBakeRoot) == 32);

/// UV1 chart rasterizer root block (compute, b0).
struct LightmapRasterRoot {
    uint32_t instanceSrv;     ///< StructuredBuffer<LightmapRasterInstance>.
    uint32_t instanceIndex;   ///< Which instance this dispatch rasterizes.
    uint32_t positionUav;
    uint32_t normalUav;
    uint32_t atlasWidth;
    uint32_t atlasHeight;
    uint32_t mode;            ///< 0 = texel centres inside the triangle; 1 = conservative border fill.
    float    expandTexels;    ///< Edge expansion for mode 1, in texels.
};
static_assert(sizeof(LightmapRasterRoot) == 32);

/// One lightmapped instance for the rasterizer (StructuredBuffer element, 192 bytes).
struct LightmapRasterInstance {
    float world[4][4];          ///< Row-major model matrix (`mul(float4(p,1), world)`).
    float normalMatrix[4][4];   ///< Row-major inverse-transpose for normals.
    uint32_t vbSrv;             ///< Raw vertex buffer SRV (ByteAddressBuffer).
    uint32_t ibSrv;             ///< Raw index buffer SRV, UINT32_MAX = non-indexed.
    uint32_t uv1Srv;            ///< StructuredBuffer<float2> UV1 side stream.
    uint32_t vertexStride;
    uint32_t normalOffset;
    uint32_t normalFormat;      ///< 0 = float3, 1 = packed int8x4 (VertexPacked).
    uint32_t indexFormat;       ///< 2 or 4 bytes.
    uint32_t triangleCount;
    float scaleBias[4];         ///< atlasUV = uv1 * scale + bias (Phase C contract).
    float rectMin[2];           ///< Rect bounds in texels, inclusive min ...
    float rectMax[2];           ///< ... exclusive max; the raster never writes outside.
};
static_assert(sizeof(LightmapRasterInstance) == 192);

/// Texture-space a-trous root block (compute, b0).
struct LightmapDenoiseRoot {
    uint32_t inputSrv;
    uint32_t positionSrv;
    uint32_t normalSrv;
    uint32_t outputUav;
    uint32_t atlasWidth;
    uint32_t atlasHeight;
    uint32_t stepWidth;       ///< 1, 2, 4, ... texels between taps.
    uint32_t padding0;
    float sigmaLuminance;     ///< Relative luminance tolerance.
    float normalPower;        ///< Exponent of the normal weight.
    float sigmaPosition;      ///< Position tolerance in local texel footprints.
    float padding1;
};
static_assert(sizeof(LightmapDenoiseRoot) == 48);

/// Seam dilation + final RGBA16F compose root block (compute, b0).
struct LightmapDilateRoot {
    uint32_t inputSrv;
    uint32_t positionSrv;
    uint32_t outputUav;
    uint32_t radius;          ///< Search radius in texels for empty texels next to a chart.
    uint32_t atlasWidth;
    uint32_t atlasHeight;
    uint32_t padding0;
    uint32_t padding1;
};
static_assert(sizeof(LightmapDilateRoot) == 32);

class LightmapBaker {
public:
    LightmapBaker();
    ~LightmapBaker();

    /// Compiles the raster / denoise / dilate compute PSOs and links the bake raygen with the
    /// path tracer's miss + closest-hit libraries into one DXR state object. Requires DX12,
    /// bindless and DXR; the path tracer pass must be initialised (its root constants, material
    /// table and light sampling are reused).
    bool Init(IRHIDevice* device, PipelinePathTracerPass& pathTracer);

    /// Starts (or restarts) a bake. Progress happens in `AddPasses`.
    void Request(const LightmapBakeRequest& request);

    /// Marks the bake Failed with `reason` (for prerequisites the renderer checks before any pass).
    void Abort(const std::string& reason);

    /// Registers this frame's bake work. Call once per frame while `IsActive()`, after the
    /// TLAS rebuild, with the frame's draw list and meshes. Returns false when the bake failed
    /// this frame (`GetState() == Failed`, `GetSummary()` explains).
    bool AddPasses(rg::RgBuilder& builder, CBAllocation perFrame, RTManager& rt, IRHICommandList* buildCmd,
                   std::span<const DrawCommand> draws, std::span<const GPUMesh> meshes, uint32_t envSrv,
                   uint32_t frameIndex, World* world, IVFS* vfs);

    [[nodiscard]] LightmapBakeState GetState() const;
    [[nodiscard]] bool IsActive() const;   ///< Requested and neither Done nor Failed.
    [[nodiscard]] const std::string& GetSummary() const;
    /// Samples accumulated so far (for progress logs).
    [[nodiscard]] uint32_t GetAccumulatedSamples() const;

    /// Wall-clock seconds from the first bake frame to the written files (0 until Done).
    [[nodiscard]] double GetBakeSeconds() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace uz
