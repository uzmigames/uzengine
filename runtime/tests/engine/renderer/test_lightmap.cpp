// CPU recording tests: no GPU device or shader execution.
#include <gtest/gtest.h>
#include "rhi.h"
#include "rhi_config.h"
#include "gpu_mesh.h"
#include "mesh.h"
#include "gbuffer.h"
#include "gbuffer_pass.h"
#include "draw_list.h"
#include "gbuffer_per_object_params.h"
#include "render_graph_builder.h"
#include "render_graph_resources.h"
#include "root_slots.h"
#include "cvar.h"
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace uz;

namespace {
class LightmapDevice final : public IRHIDevice {
public:
    struct Buffer { RHIBufferDesc desc; std::vector<uint8_t> bytes; };
    std::map<uint32_t, Buffer> buffers;
    std::map<uint32_t, RHITextureDesc> textures;
    uint32_t next = 0;
    bool bindless = true;
    RHIBufferHandle CreateBuffer(const RHIBufferDesc& d) override {
        auto id = ++next;
        buffers.emplace(id, Buffer{d, std::vector<uint8_t>(d.sizeBytes)});
        return {id, 1};
    }
    void DestroyBuffer(RHIBufferHandle h) override { buffers.erase(h.index); }
    void* MapBuffer(RHIBufferHandle h) override { return buffers.at(h.index).bytes.data(); }
    void UnmapBuffer(RHIBufferHandle) override {}
    uint32_t GetBufferSRVIndex(RHIBufferHandle h) const override { return h.index + 100u; }
    uint32_t GetBufferUAVIndex(RHIBufferHandle) const override { return UINT32_MAX; }
    uint64_t GetBufferGPUAddress(RHIBufferHandle h) const override { return uint64_t(h.index) * 65536; }
    RHITextureHandle CreateTexture(const RHITextureDesc& d) override {
        auto id = ++next;
        textures[id] = d;
        return {id, 1};
    }
    void DestroyTexture(RHITextureHandle h) override { textures.erase(h.index); }
    uint32_t GetTextureSRVIndex(RHITextureHandle h) const override { return h.index + 100u; }
    uint32_t GetTextureUAVIndex(RHITextureHandle) const override { return UINT32_MAX; }
    RHITextureDesc GetTextureDesc(RHITextureHandle h) const override { return textures.at(h.index); }
    RHIShaderHandle CreateShader(const RHIShaderDesc&) override { return {}; }
    void DestroyShader(RHIShaderHandle) override {}
    RHIPipelineHandle CreateGraphicsPipeline(const RHIGraphicsPipelineDesc&) override { return {}; }
    RHIPipelineHandle CreateComputePipeline(const RHIComputePipelineDesc&) override { return {}; }
    void DestroyPipeline(RHIPipelineHandle) override {}
    std::vector<uint8_t> GetPipelineCachedBlob(RHIPipelineHandle) override { return {}; }
    RHISamplerHandle CreateSampler(const RHISamplerDesc&) override { return {}; }
    void DestroySampler(RHISamplerHandle) override {}
    uint32_t GetSamplerIndex(RHISamplerHandle) const override { return UINT32_MAX; }
    IRHISwapChain* CreateSwapChain(const RHISwapChainDesc&) override { return nullptr; }
    void DestroySwapChain(IRHISwapChain*) override {}
    IRHIFence* CreateFence() override { return nullptr; }
    void DestroyFence(IRHIFence*) override {}
    IRHICommandList* CreateCommandList(RHIQueueType) override { return nullptr; }
    void DestroyCommandList(IRHICommandList*) override {}
    void WaitIdle() override {}
    const char* GetAdapterName() const override { return "CPU lightmap recorder"; }
    const char* GetFeatureLevel() const override { return "Mock"; }
    RHIMemoryBudget GetMemoryBudget() const override { return {}; }
    ShaderModel GetShaderModel() const override { return bindless ? ShaderModel::SM6_6 : ShaderModel::SM5_0; }
    RHIBackend GetBackend() const override { return RHIBackend::DX12; }
};

class LightmapCommands final : public IRHICommandList {
public:
    LightmapDevice& device;
    std::vector<uint32_t> attachmentCounts;
    std::vector<PerObjectCB> lightmapObjects;
    uint32_t uvSrv = 0;
    explicit LightmapCommands(LightmapDevice& d) : device(d) {}
    void CopyBuffer(RHIBufferHandle src, uint64_t so, RHIBufferHandle dst, uint64_t off, uint64_t size) override {
        std::memcpy(device.buffers.at(dst.index).bytes.data() + off,
                    device.buffers.at(src.index).bytes.data() + so, size);
    }
    void SetRootCBV(uint32_t slot, RHIBufferHandle, uint64_t, const void* data, uint32_t size) override {
        if (slot == kSlotPerObject && size == sizeof(PerObjectCB)) {
            PerObjectCB cb;
            std::memcpy(&cb, data, sizeof(cb));
            lightmapObjects.push_back(cb);
        }
    }
    void SetRootConstants(uint32_t, const uint32_t* data, uint32_t count, uint32_t) override {
        if (count == 5) uvSrv = data[4];
    }
    void BeginRenderPass(const RHIRenderPassDesc& d) override { attachmentCounts.push_back(d.colorAttachmentCount); }
    void Begin() override {}
    void End() override {}
    void Execute() override {}
    void ResourceBarrier(const RHIBarrierDesc*, uint32_t) override {}
    void SetPipeline(RHIPipelineHandle) override {}
    void SetVertexBuffer(uint32_t, RHIBufferHandle, uint32_t) override {}
    void SetIndexBuffer(RHIBufferHandle, RHIIndexFormat, uint32_t) override {}
    void SetViewport(const RHIViewport&) override {}
    void SetScissor(const RHIScissorRect&) override {}
    void SetDescriptorIndex(uint32_t, uint32_t) override {}
    void SetRootCBV(uint32_t, uint64_t) override {}
    void SetDescriptorTable(uint32_t, uint32_t) override {}
    void DrawIndexed(uint32_t, uint32_t, uint32_t, int32_t, uint32_t) override {}
    void Draw(uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void Dispatch(uint32_t, uint32_t, uint32_t) override {}
    void DrawIndexedIndirect(RHIBufferHandle, uint64_t, uint32_t, uint32_t) override {}
    void DispatchIndirect(RHIBufferHandle, uint64_t) override {}
    void ClearRenderTarget(RHITextureHandle, const float[4]) override {}
    void ClearDepthStencil(RHITextureHandle, float, uint8_t) override {}
    void CopyTexture(RHITextureHandle, RHITextureHandle) override {}
    void CopyBufferToTexture(RHIBufferHandle, uint64_t, uint32_t, RHITextureHandle, uint32_t, uint32_t) override {}
    void CopyTextureToBuffer(RHITextureHandle, uint32_t, RHIBufferHandle, uint64_t, uint32_t, uint32_t) override {}
    void EndRenderPass() override {}
};

Mesh Triangle() {
    Mesh source{};
    source.header.magic = kMeshMagic;
    source.header.version = kMeshVersion;
    source.header.vertexFormat = MeshVertexFormat::Standard;
    source.header.vertexStride = sizeof(Vertex);
    source.header.vertexCount = 3;
    source.header.lodCount = 1;
    source.vertexData.resize(3 * sizeof(Vertex));
    return source;
}
}

TEST(LightmapCPU, CVarDefaultsOff) {
    const auto* cv = CVarRegistry::Get().Find("r.Lightmap");
    ASSERT_NE(cv, nullptr);
    EXPECT_EQ(cv->defaultValue, 0.0f);
    EXPECT_EQ(sizeof(Vertex), 48u);
}

TEST(LightmapCPU, UV1UploadBytesAndSRVForBothEntryPoints) {
    for (bool deferred : {false, true}) for (bool present : {false, true}) {
        LightmapDevice device;
        LightmapCommands cmd(device);
        auto source = Triangle();
        if (present) source.lightmapUVs = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
        GPUMesh gpu;
        if (deferred) {
            std::vector<DeferredMeshUpload> uploads;
            uploads.push_back(UploadMeshDeferred(&device, &cmd, source));
            gpu = uploads[0].mesh;
            FlushDeferredMeshUploads(&device, &cmd, uploads);
        } else {
            gpu = UploadMesh(&device, &cmd, source);
        }
        ASSERT_TRUE(gpu.IsValid());
        EXPECT_EQ(gpu.lightmapUVBuffer.IsValid(), present);
        if (present) {
            EXPECT_EQ(gpu.lightmapUVSrvIndex, device.GetBufferSRVIndex(gpu.lightmapUVBuffer));
            const auto& buffer = device.buffers.at(gpu.lightmapUVBuffer.index);
            EXPECT_EQ(buffer.desc.stride, 8u);
            ASSERT_EQ(buffer.bytes.size(), source.lightmapUVs.size() * sizeof(float));
            EXPECT_EQ(std::memcmp(buffer.bytes.data(), source.lightmapUVs.data(), buffer.bytes.size()), 0);
        } else {
            EXPECT_EQ(gpu.lightmapUVSrvIndex, 0u);
        }
        DestroyGPUMesh(&device, gpu);
        EXPECT_FALSE(gpu.lightmapUVBuffer.IsValid());
        EXPECT_EQ(gpu.lightmapUVSrvIndex, 0u);
        EXPECT_TRUE(device.buffers.empty());
    }
}

TEST(LightmapCPU, PartialUV1StreamRejectedBeforeAllocation) {
    LightmapDevice device;
    LightmapCommands cmd(device);
    auto source = Triangle();
    source.lightmapUVs = {0.0f, 0.0f};
    EXPECT_FALSE(UploadMesh(&device, &cmd, source).IsValid());
    EXPECT_FALSE(UploadMeshDeferred(&device, &cmd, source).mesh.IsValid());
    EXPECT_TRUE(device.buffers.empty());
}

TEST(LightmapCPU, AtlasRectReachesPerObjectBufferOnlyInOptionalPass) {
    for (bool enabled : {false, true}) for (bool binder : {false, true}) {
        LightmapDevice device;
        LightmapCommands cmd(device);
        CBRingAllocator ring;
        ASSERT_TRUE(ring.Init(&device, 1, 65536));
        ring.BeginFrame(0);
        GBuffer gbuffer;
        ASSERT_TRUE(gbuffer.Create(&device, 16, 16));
        EXPECT_FALSE(gbuffer.lightmap.IsValid());
        if (enabled) ASSERT_TRUE(gbuffer.CreateLightmapTarget(&device));
        rg::RgResourcePool pool(&device);
        {
            rg::RgBuilder builder(&device, &pool);
            GBufferPassDesc desc{};
            desc.albedoTarget = builder.ImportTexture("Albedo", gbuffer.albedo, RHIResourceState::RenderTarget);
            desc.normalTarget = builder.ImportTexture("Normal", gbuffer.normal, RHIResourceState::RenderTarget);
            desc.positionTarget = builder.ImportTexture("Position", gbuffer.positionWS, RHIResourceState::RenderTarget);
            desc.emissiveTarget = builder.ImportTexture("Emissive", gbuffer.emissive, RHIResourceState::RenderTarget);
            desc.depthBuffer = builder.ImportTexture("Depth", gbuffer.depth, RHIResourceState::DepthStencilWrite);
            desc.depthTexture = gbuffer.depth;
            desc.pipeline = {1, 1};
            desc.bindless = true;
            desc.cbAllocator = &ring;
            if (binder) desc.cbRingAllocator = &ring;
            desc.viewportWidth = desc.viewportHeight = 16;
            GPUMesh mesh;
            mesh.vertexBuffer = {1, 1};
            mesh.vertexCount = mesh.indexCount = 3;
            mesh.lightmapUVSrvIndex = 99;
            desc.meshes = &mesh;
            desc.meshCount = 1;
            DrawList draws;
            for (float bias : {0.125f, 0.625f}) {
                DrawCommand draw{};
                draw.lightmapSrvIndex = 123;
                draw.lightmapScaleX = 0.25f;
                draw.lightmapScaleY = 0.5f;
                draw.lightmapBiasX = bias;
                draw.lightmapBiasY = 0.25f;
                draws.Add(draw);
            }
            desc.drawList = &draws;
            if (enabled) {
                desc.lightmapTarget = builder.ImportTexture("Lightmap", gbuffer.lightmap, RHIResourceState::RenderTarget);
                desc.lightmapPipeline = {2, 1};
            }
            AddGBufferPass(builder, desc);
            builder.Compile();
            builder.Execute(&cmd);
            EXPECT_EQ(cmd.attachmentCounts, enabled ? (std::vector<uint32_t>{4, 5})
                                                   : (std::vector<uint32_t>{4}));
            EXPECT_EQ(cmd.lightmapObjects.size(), enabled ? 2u : 0u);
            if (enabled) {
                EXPECT_EQ(cmd.uvSrv, 99u);
                for (size_t i = 0; i < 2; ++i) {
                    const auto& cb = cmd.lightmapObjects[i];
                    EXPECT_EQ(cb.lightmapAtlasIndex, 123u);
                    EXPECT_FLOAT_EQ(cb.lightmapScaleBias.x, 0.25f);
                    EXPECT_FLOAT_EQ(cb.lightmapScaleBias.y, 0.5f);
                    EXPECT_FLOAT_EQ(cb.lightmapScaleBias.z, i == 0 ? 0.125f : 0.625f);
                    EXPECT_FLOAT_EQ(cb.lightmapScaleBias.w, 0.25f);
                }
            }
        }
        gbuffer.Destroy(&device);
        pool.Trim();
        ring.Shutdown();
    }
}
