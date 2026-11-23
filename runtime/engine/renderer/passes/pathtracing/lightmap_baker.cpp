#include "lightmap_baker.h"
#include "lightmap_atlas_packer.h"
#include "pipeline_path_tracer_pass.h"
#include "nrd_denoiser.h"

#include "draw_list.h"
#include "gpu_mesh.h"
#include "vertex.h"
#include "raytracing/rt_manager.h"
#include "render_graph_builder.h"
#include "rhi.h"
#include "log.h"
#include "world.h"
#include "name_component.h"
#include "scene_component.h"
#include "static_mesh_component.h"
#include "cvar.h"
#include "vfs.h"
#include "uztexture_format.h"

#include <json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include "engine/rhi/dx12/dx12_device.h"
#include "engine/rhi/dx12/dx12_command_list.h"
#include "engine_shaders.h"
#include "shader_compiler.h"
#endif

UZ_DECLARE_LOG_CATEGORY(Renderer);

namespace uz {

namespace {

// IEEE 754 binary16 with round-to-nearest-even; the atlas is written as RGBA16F (Phase B).
uint16_t FloatToHalf(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16u) & 0x8000u;
    const int32_t exponent = int32_t((bits >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mantissa = bits & 0x7FFFFFu;
    if (((bits >> 23u) & 0xFFu) == 0xFFu) // inf / nan
        return uint16_t(sign | 0x7C00u | (mantissa ? 0x200u : 0u));
    if (exponent >= 31) return uint16_t(sign | 0x7C00u);
    if (exponent <= 0) {
        if (exponent < -10) return uint16_t(sign);
        mantissa |= 0x800000u;
        const uint32_t shift = uint32_t(14 - exponent);
        uint32_t half = mantissa >> shift;
        const uint32_t remainder = mantissa & ((1u << shift) - 1u);
        const uint32_t halfway = 1u << (shift - 1u);
        if (remainder > halfway || (remainder == halfway && (half & 1u))) ++half;
        return uint16_t(sign | half);
    }
    uint32_t half = sign | (uint32_t(exponent) << 10u) | (mantissa >> 13u);
    const uint32_t remainder = mantissa & 0x1FFFu;
    if (remainder > 0x1000u || (remainder == 0x1000u && (half & 1u))) ++half;
    return uint16_t(half);
}

float HalfToFloat(uint16_t h) {
    const uint32_t sign = (uint32_t(h) & 0x8000u) << 16u;
    uint32_t exponent = (h >> 10u) & 0x1Fu;
    uint32_t mantissa = h & 0x3FFu;
    uint32_t bits;
    if (exponent == 0u) {
        if (mantissa == 0u) { bits = sign; }
        else {
            exponent = 127u - 15u + 1u;
            while ((mantissa & 0x400u) == 0u) { mantissa <<= 1u; --exponent; }
            mantissa &= 0x3FFu;
            bits = sign | (exponent << 23u) | (mantissa << 13u);
        }
    } else if (exponent == 31u) {
        bits = sign | 0x7F800000u | (mantissa << 13u);
    } else {
        bits = sign | ((exponent + 127u - 15u) << 23u) | (mantissa << 13u);
    }
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::string ParentDir(const std::string& path) {
    const auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string Stem(const std::string& path) {
    const auto slash = path.find_last_of("/\\");
    std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
    const auto dot = file.find_last_of('.');
    return dot == std::string::npos ? file : file.substr(0, dot);
}

} // namespace

struct LightmapBaker::Impl {
    IRHIDevice* device = nullptr;
    PipelinePathTracerPass* pathTracer = nullptr;
    bool ready = false;
    LightmapBakeRequest request;
    LightmapBakeState state = LightmapBakeState::Idle;
    std::string summary;

    struct Instance {
        uint32_t entityId = UINT32_MAX;
        uint32_t drawIndex = UINT32_MAX;
        std::string name, meshPath;
        float position[3] = {};
        float scaleBias[4] = {1, 1, 0, 0};
        uint32_t rectX = 0, rectY = 0, rectSize = 0;
    };
    std::vector<Instance> instances;

    RHITextureHandle position, normal, accumulation, compensation, filtered[2], output;
    RHIBufferHandle instanceBuffer, readback;
    uint32_t atlasSize = 0;
    uint32_t samples = 0;
    uint32_t readbackRowPitch = 0;
    uint32_t readbackFrame = UINT32_MAX;
    std::chrono::steady_clock::time_point start{};
    double bakeSeconds = 0.0;
    double traceSeconds = 0.0;
    uint32_t traceFrames = 0;
    uint32_t coveredTexelsEstimate = 0;

#ifdef _WIN32
    ComPtr<ID3D12RootSignature> rtRoot, rasterRoot, denoiseRoot, dilateRoot;
    ComPtr<ID3D12StateObject> rtPipeline;
    ComPtr<ID3D12PipelineState> rasterPSO, denoisePSO, dilatePSO;
    RHIBufferHandle sbt;
#endif

    void Fail(std::string why) {
        state = LightmapBakeState::Failed;
        summary = std::move(why);
        UZ_LOG(Renderer, Error, "LightmapBaker: {}", summary);
    }

    void ReleaseBakeResources() {
        if (!device) return;
        for (auto* texture : {&position, &normal, &accumulation, &compensation, &filtered[0], &filtered[1], &output}) {
            if (texture->IsValid()) device->DestroyTexture(*texture);
            *texture = {};
        }
        for (auto* buffer : {&instanceBuffer, &readback}) {
            if (buffer->IsValid()) device->DestroyBuffer(*buffer);
            *buffer = {};
        }
    }

    ~Impl() {
        if (!device) return;
        device->WaitIdle();
        ReleaseBakeResources();
#ifdef _WIN32
        if (sbt.IsValid()) device->DestroyBuffer(sbt);
#endif
    }

    bool CollectInstances(std::span<const DrawCommand> draws, std::span<const GPUMesh> meshes, World* world);
    bool CreateResources();
    bool WriteOutputs(IVFS* vfs, World* world);
#ifdef _WIN32
    bool CreateComputePipeline(DX12Device* dx, ShaderCompiler& compiler, EngineShader shader, uint32_t rootDwords,
                               ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso);
#endif
};

LightmapBaker::LightmapBaker() : m_impl(std::make_unique<Impl>()) {}
LightmapBaker::~LightmapBaker() = default;

LightmapBakeState LightmapBaker::GetState() const { return m_impl->state; }
bool LightmapBaker::IsActive() const {
    return m_impl->state != LightmapBakeState::Idle && m_impl->state != LightmapBakeState::Done
        && m_impl->state != LightmapBakeState::Failed;
}
const std::string& LightmapBaker::GetSummary() const { return m_impl->summary; }
uint32_t LightmapBaker::GetAccumulatedSamples() const { return m_impl->samples; }
double LightmapBaker::GetBakeSeconds() const { return m_impl->bakeSeconds; }

#ifdef _WIN32
bool LightmapBaker::Impl::CreateComputePipeline(DX12Device* dx, ShaderCompiler& compiler, EngineShader shader,
                                                uint32_t rootDwords, ComPtr<ID3D12RootSignature>& root,
                                                ComPtr<ID3D12PipelineState>& pso) {
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants = {0, 0, rootDwords};
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 1;
    desc.pParameters = &parameter;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> serialized, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
    if (SUCCEEDED(hr))
        hr = dx->GetDevice()->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                                  IID_PPV_ARGS(&root));
    if (FAILED(hr)) {
        UZ_LOG(Renderer, Error, "LightmapBaker: root signature for '{}' failed hr=0x{:08X}",
               EngineShaders::GetName(shader), uint32_t(hr));
        return false;
    }
    ShaderCompileDesc compile{};
    compile.source = EngineShaders::GetSource(shader);
    compile.sourceName = EngineShaders::GetName(shader);
    compile.stage = ShaderStageCompile::Compute;
    compile.model = ShaderModelCompile::SM6_6;
    auto result = compiler.Compile(compile);
    if (!result.success) {
        UZ_LOG(Renderer, Error, "LightmapBaker: compile failed for '{}': {}", compile.sourceName, result.errors);
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root.Get();
    pipeline.CS = {result.bytecode.data(), result.bytecode.size()};
    hr = dx->GetDevice()->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        UZ_LOG(Renderer, Error, "LightmapBaker: PSO for '{}' failed hr=0x{:08X}", compile.sourceName, uint32_t(hr));
        return false;
    }
    UZ_LOG(Renderer, Info, "LightmapBaker: '{}' compiled cs_6_6; PSO ready", compile.sourceName);
    return true;
}
#endif

bool LightmapBaker::Init(IRHIDevice* device, PipelinePathTracerPass& pathTracer) {
    auto& p = *m_impl;
    if (p.ready) return true;
    if (!device || device->GetBackend() != RHIBackend::DX12 || !device->IsBindless()
        || !device->SupportsRayTracing()) {
        UZ_LOG(Renderer, Error, "LightmapBaker: --bake-lightmaps requires DX12, SM6.6 bindless and DXR");
        return false;
    }
#ifdef _WIN32
    p.device = device;
    p.pathTracer = &pathTracer;
    auto* dx = static_cast<DX12Device*>(device);
    ShaderCompiler compiler;
    if (!compiler.Init()) return false;
    if (!p.CreateComputePipeline(dx, compiler, EngineShader::LightmapRasterCS, sizeof(LightmapRasterRoot) / 4,
                                 p.rasterRoot, p.rasterPSO)
        || !p.CreateComputePipeline(dx, compiler, EngineShader::LightmapDenoiseCS, sizeof(LightmapDenoiseRoot) / 4,
                                    p.denoiseRoot, p.denoisePSO)
        || !p.CreateComputePipeline(dx, compiler, EngineShader::LightmapDilateCS, sizeof(LightmapDilateRoot) / 4,
                                    p.dilateRoot, p.dilatePSO))
        return false;

    // The path tracer's global root signature plus one 8-DWORD block (b5) for the per-texel
    // inputs: 24 + 2 + 1 + 1 + 8 + 12 + 8 + 8 = 64 DWORDs, the D3D12 limit.
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER params[8]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, PipelinePathTracerPass::kRootDwords};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1;
    for (uint32_t i = 0; i < 2; ++i) {
        params[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[2 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
    }
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[4].Constants = {2, 0, sizeof(NrdSignalRoot) / sizeof(uint32_t)};
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[5].Constants = {3, 0, sizeof(PathVolumeRoot) / sizeof(uint32_t)};
    params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[6].Constants = {4, 0, sizeof(RestirGIRoot) / sizeof(uint32_t)};
    params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[7].Constants = {5, 0, sizeof(LightmapBakeRoot) / sizeof(uint32_t)};
    static_assert(PipelinePathTracerPass::kRootDwords + 2 + 1 + 1 + sizeof(NrdSignalRoot) / 4
                  + sizeof(PathVolumeRoot) / 4 + sizeof(RestirGIRoot) / 4 + sizeof(LightmapBakeRoot) / 4 <= 64);
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 8;
    rootDesc.pParameters = params;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &sampler;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> serialized, errors;
    HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
    if (SUCCEEDED(hr))
        hr = dx->GetDevice()->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                                  IID_PPV_ARGS(&p.rtRoot));
    if (FAILED(hr)) {
        UZ_LOG(Renderer, Error, "LightmapBaker: RT root signature failed hr=0x{:08X}", uint32_t(hr));
        return false;
    }

    // The bake raygen is linked with the path tracer's own miss and closest-hit libraries,
    // compiled from the same text with the same transport defines, so a hit is shaded and its
    // lights sampled exactly as the camera path tracer does. GI-ReSTIR stays out: it is a
    // screen-space reservoir scheme and the bake never enables it.
    const bool frostbite = CVarRegistry::Get().GetBool("r.PathTracer.FrostbiteDiffuse", false);
    const EngineShader shaders[] = {
        EngineShader::LightmapBakeRaygen, EngineShader::PathtracerMiss, EngineShader::PathtracerClosesthit};
    std::array<std::vector<uint8_t>, 3> bytecodes;
    for (uint32_t i = 0; i < 3; ++i) {
        ShaderCompileDesc desc{};
        desc.source = EngineShaders::GetSource(shaders[i]);
        desc.sourceName = EngineShaders::GetName(shaders[i]);
        desc.stage = ShaderStageCompile::Library;
        desc.model = ShaderModelCompile::SM6_6;
        if (frostbite) desc.defines.push_back("UZ_PT_FROSTBITE_DIFFUSE=1");
        auto result = compiler.Compile(desc);
        if (!result.success) {
            UZ_LOG(Renderer, Error, "LightmapBaker: compile failed for '{}': {}", desc.sourceName, result.errors);
            return false;
        }
        bytecodes[i] = std::move(result.bytecode);
        UZ_LOG(Renderer, Info, "LightmapBaker: '{}' main compiled lib_6_6", desc.sourceName);
    }
    D3D12_EXPORT_DESC exports[4]{};
    exports[0].Name = L"LightmapBakeRayGen"; exports[0].ExportToRename = L"main";
    exports[1].Name = L"PathMiss"; exports[1].ExportToRename = L"main";
    exports[2].Name = L"ShadowMiss";
    exports[3].Name = L"PathClosestHit"; exports[3].ExportToRename = L"main";
    D3D12_DXIL_LIBRARY_DESC libs[3]{};
    D3D12_STATE_SUBOBJECT objects[7]{};
    for (uint32_t i = 0; i < 3; ++i) {
        libs[i].DXILLibrary = {bytecodes[i].data(), bytecodes[i].size()};
        libs[i].NumExports = i == 1 ? 2 : 1;
        libs[i].pExports = &exports[i == 2 ? 3 : i];
        objects[i] = {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &libs[i]};
    }
    D3D12_HIT_GROUP_DESC hitGroup{};
    hitGroup.HitGroupExport = L"PathHitGroup";
    hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hitGroup.ClosestHitShaderImport = L"PathClosestHit";
    objects[3] = {D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hitGroup};
    D3D12_RAYTRACING_SHADER_CONFIG config{PipelinePathTracerPass::kPayloadBytes, 8};
    objects[4] = {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &config};
    D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{PipelinePathTracerPass::kRecursionDepth};
    objects[5] = {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipelineConfig};
    D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{p.rtRoot.Get()};
    objects[6] = {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &globalRoot};
    D3D12_STATE_OBJECT_DESC stateDesc{D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 7, objects};
    ComPtr<ID3D12Device5> device5;
    hr = dx->GetDevice()->QueryInterface(IID_PPV_ARGS(&device5));
    if (SUCCEEDED(hr)) hr = device5->CreateStateObject(&stateDesc, IID_PPV_ARGS(&p.rtPipeline));
    if (FAILED(hr)) {
        UZ_LOG(Renderer, Error, "LightmapBaker: CreateStateObject failed hr=0x{:08X}", uint32_t(hr));
        return false;
    }
    ComPtr<ID3D12StateObjectProperties> properties;
    hr = p.rtPipeline.As(&properties);
    if (FAILED(hr)) return false;
    RHIBufferDesc sbtDesc{};
    sbtDesc.sizeBytes = 192;
    sbtDesc.usage = RHIBufferUsage::ShaderBindingTable;
    sbtDesc.memory = RHIMemoryType::Upload;
    sbtDesc.debugName = "LightmapBaker_SBT";
    p.sbt = device->CreateBuffer(sbtDesc);
    if (!p.sbt.IsValid()) return false;
    auto* mapped = static_cast<uint8_t*>(device->MapBuffer(p.sbt));
    if (!mapped) return false;
    std::memset(mapped, 0, 192);
    const wchar_t* names[] = {L"LightmapBakeRayGen", L"PathMiss", L"ShadowMiss", L"PathHitGroup"};
    const uint32_t offsets[] = {0, 64, 96, 128};
    for (uint32_t i = 0; i < 4; ++i) {
        auto* identifier = properties->GetShaderIdentifier(names[i]);
        if (!identifier) { device->UnmapBuffer(p.sbt); return false; }
        std::memcpy(mapped + offsets[i], identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    }
    device->UnmapBuffer(p.sbt);
    p.ready = true;
    UZ_LOG(Renderer, Info, "LightmapBaker: RT-PSO ready (bake raygen + path tracer miss/closest-hit), "
           "raster/denoise/dilate compute PSOs ready");
    return true;
#else
    return false;
#endif
}

void LightmapBaker::Request(const LightmapBakeRequest& request) {
    auto& p = *m_impl;
    p.request = request;
    p.request.atlasSize = std::clamp(request.atlasSize, 64u, 8192u);
    p.request.samplesPerTexel = std::clamp(request.samplesPerTexel, 1u, 65536u);
    p.request.samplesPerFrame = std::clamp(request.samplesPerFrame, 1u, 64u);
    p.request.maxBounces = std::clamp(request.maxBounces, 1u, 16u);
    p.request.denoiseIterations = std::min(request.denoiseIterations, 8u);
    p.request.dilateTexels = std::min(request.dilateTexels, 16u);
    p.samples = 0;
    p.instances.clear();
    p.summary.clear();
    p.bakeSeconds = 0.0;
    p.traceSeconds = 0.0;
    p.traceFrames = 0;
    p.readbackFrame = UINT32_MAX;
    p.state = LightmapBakeState::Rasterizing;
    UZ_LOG(Renderer, Info, "LightmapBaker: bake requested: atlas {}x{} RGBA16F, {} spp ({} per frame), {} bounces, "
           "denoise {} iterations, dilate {} texels, scene '{}'",
           p.request.atlasSize, p.request.atlasSize, p.request.samplesPerTexel, p.request.samplesPerFrame,
           p.request.maxBounces, p.request.denoiseIterations, p.request.dilateTexels, p.request.sceneVfsPath);
}

void LightmapBaker::Abort(const std::string& reason) {
    m_impl->Fail(reason);
}

bool LightmapBaker::Impl::CollectInstances(std::span<const DrawCommand> draws, std::span<const GPUMesh> meshes,
                                           World* world) {
    instances.clear();
    std::vector<LightmapRectRequest> requests;
    uint32_t skippedNoUV1 = 0, skippedUnnamed = 0;
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        if (!IsGIOccluder(draw) || draw.meshId >= meshes.size()) continue;
        const auto& mesh = meshes[draw.meshId];
        if (!mesh.IsValid()) continue;
        if (mesh.lightmapUVSrvIndex == 0) { ++skippedNoUV1; continue; }
        if (!world || draw.entityId == UINT32_MAX) { ++skippedUnnamed; continue; }
        const auto entity = static_cast<entt::entity>(draw.entityId);
        if (!world->GetRegistry().valid(entity)) { ++skippedUnnamed; continue; }
        const auto* name = world->GetRegistry().try_get<CName>(entity);
        const auto* meshComponent = world->GetRegistry().try_get<StaticMeshComponent>(entity);
        if (!name || name->name.empty() || !meshComponent) { ++skippedUnnamed; continue; }
        Instance instance;
        instance.entityId = draw.entityId;
        instance.drawIndex = static_cast<uint32_t>(i);
        instance.name = name->name;
        instance.meshPath = meshComponent->meshPath;
        if (const auto* scene = world->GetRegistry().try_get<SceneComponent>(entity)) {
            const Vec3 position = scene->GetPosition();
            instance.position[0] = position.x; instance.position[1] = position.y; instance.position[2] = position.z;
        }
        instances.push_back(std::move(instance));
        LightmapRectRequest rect;
        rect.entityId = draw.entityId;
        rect.drawIndex = static_cast<uint32_t>(i);
        const float boundsMin[3] = {mesh.boundsMin.x, mesh.boundsMin.y, mesh.boundsMin.z};
        const float boundsMax[3] = {mesh.boundsMax.x, mesh.boundsMax.y, mesh.boundsMax.z};
        rect.area = LightmapEstimateInstanceArea(boundsMin, boundsMax, &draw.worldMatrix.m.m[0][0]);
        requests.push_back(rect);
    }
    if (instances.empty()) {
        Fail("no lightmappable instance: " + std::to_string(skippedNoUV1) + " opaque draw(s) without a UV1 side stream"
             " (cook the meshes with TEXCOORD_1 or --generate-lightmap-uvs), " + std::to_string(skippedUnnamed)
             + " without a named entity");
        return false;
    }
    const uint32_t padding = std::max(request.dilateTexels * 2u + 2u, 8u);
    const auto packed = PackLightmapRects(requests, request.atlasSize, padding);
    if (!packed.allPlaced) {
        Fail("atlas " + std::to_string(request.atlasSize) + " too small for " + std::to_string(instances.size())
             + " instances");
        return false;
    }
    coveredTexelsEstimate = 0;
    for (size_t i = 0; i < instances.size(); ++i) {
        instances[i].rectX = requests[i].x;
        instances[i].rectY = requests[i].y;
        instances[i].rectSize = requests[i].size;
        LightmapRectToScaleBias(requests[i], request.atlasSize, instances[i].scaleBias);
        coveredTexelsEstimate += requests[i].size * requests[i].size;
        UZ_LOG(Renderer, Info, "LightmapBaker: '{}' ({}) rect {}x{} at ({},{}) area {:.1f} -> scaleBias [{:.5f}, {:.5f}, {:.5f}, {:.5f}]",
               instances[i].name, instances[i].meshPath, requests[i].size, requests[i].size, requests[i].x, requests[i].y,
               requests[i].area, instances[i].scaleBias[0], instances[i].scaleBias[1], instances[i].scaleBias[2],
               instances[i].scaleBias[3]);
    }
    UZ_LOG(Renderer, Info, "LightmapBaker: {} instance(s) packed, atlas coverage {:.1f} % ({} budget shrink(s)); "
           "skipped {} draw(s) without UV1, {} without a named entity",
           instances.size(), packed.coverage * 100.f, packed.scaleIterations, skippedNoUV1, skippedUnnamed);
    if (skippedNoUV1)
        UZ_LOG(Renderer, Warning, "LightmapBaker: skipped {} draw(s) without UV1; cook with --generate-lightmap-uvs before baking",
               skippedNoUV1);
    return true;
}

bool LightmapBaker::Impl::CreateResources() {
    ReleaseBakeResources();
    atlasSize = request.atlasSize;
    RHITextureDesc desc{};
    desc.width = atlasSize; desc.height = atlasSize;
    desc.format = RHIFormat::RGBA32Float;
    desc.usage = RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess;
    desc.debugName = "LightmapBake_Position";
    position = device->CreateTexture(desc);
    desc.debugName = "LightmapBake_Normal";
    normal = device->CreateTexture(desc);
    desc.debugName = "LightmapBake_Accumulation";
    accumulation = device->CreateTexture(desc);
    desc.debugName = "LightmapBake_Compensation";
    compensation = device->CreateTexture(desc);
    desc.debugName = "LightmapBake_Filtered0";
    filtered[0] = device->CreateTexture(desc);
    desc.debugName = "LightmapBake_Filtered1";
    filtered[1] = device->CreateTexture(desc);
    desc.format = RHIFormat::RGBA16Float;
    desc.usage = RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc;
    desc.debugName = "LightmapBake_Output";
    output = device->CreateTexture(desc);
    for (auto texture : {position, normal, accumulation, compensation, filtered[0], filtered[1], output})
        if (!texture.IsValid()) { Fail("atlas texture allocation failed"); return false; }

    RHIBufferDesc instanceDesc{};
    instanceDesc.sizeBytes = uint64_t(instances.size()) * sizeof(LightmapRasterInstance);
    instanceDesc.stride = sizeof(LightmapRasterInstance);
    instanceDesc.memory = RHIMemoryType::Upload;
    instanceDesc.usage = RHIBufferUsage::StructuredBuffer;
    instanceDesc.debugName = "LightmapBake_Instances";
    instanceBuffer = device->CreateBuffer(instanceDesc);
    if (!instanceBuffer.IsValid()) { Fail("instance buffer allocation failed"); return false; }

    // D3D12 requires a 256-byte aligned row pitch for texture -> buffer copies.
    readbackRowPitch = (atlasSize * 8u + 255u) & ~255u;
    RHIBufferDesc readbackDesc{};
    readbackDesc.sizeBytes = uint64_t(readbackRowPitch) * atlasSize;
    readbackDesc.memory = RHIMemoryType::Readback;
    readbackDesc.debugName = "LightmapBake_Readback";
    readback = device->CreateBuffer(readbackDesc);
    if (!readback.IsValid()) { Fail("readback buffer allocation failed"); return false; }
    return true;
}

bool LightmapBaker::Impl::WriteOutputs(IVFS* vfs, World* world) {
    if (!vfs) { Fail("no VFS to write through"); return false; }
    const auto sceneOs = vfs->ResolvePath(request.sceneVfsPath);
    if (!sceneOs) { Fail("scene path '" + request.sceneVfsPath + "' does not resolve inside the content root"); return false; }
    std::string atlasVfs = request.atlasVfsPath;
    if (atlasVfs.empty()) {
        const std::string dir = ParentDir(request.sceneVfsPath);
        atlasVfs = (dir.empty() ? std::string() : dir + "/") + Stem(request.sceneVfsPath) + "_lightmap.uztexture";
    }
    std::string atlasOs;
    if (auto resolved = vfs->ResolvePath(atlasVfs)) {
        atlasOs = *resolved;
    } else if (ParentDir(atlasVfs) == ParentDir(request.sceneVfsPath)) {
        atlasOs = ParentDir(*sceneOs) + "/" + atlasVfs.substr(atlasVfs.find_last_of("/\\") + 1);
    } else {
        Fail("atlas path '" + atlasVfs + "' does not resolve inside the content root");
        return false;
    }

    // Readback rows are pitch-aligned; the file wants them tightly packed (8 bytes per texel).
    device->WaitIdle();
    const auto* mapped = static_cast<const uint8_t*>(device->MapBuffer(readback));
    if (!mapped) { Fail("readback map failed"); return false; }
    std::vector<uint8_t> texels(size_t(atlasSize) * atlasSize * 8u);
    double sum[3] = {0, 0, 0}; uint32_t covered = 0; float maxValue = 0.f;
    for (uint32_t y = 0; y < atlasSize; ++y) {
        std::memcpy(texels.data() + size_t(y) * atlasSize * 8u, mapped + size_t(y) * readbackRowPitch, size_t(atlasSize) * 8u);
        const auto* row = reinterpret_cast<const uint16_t*>(mapped + size_t(y) * readbackRowPitch);
        for (uint32_t x = 0; x < atlasSize; ++x) {
            if (HalfToFloat(row[x * 4 + 3]) <= 0.f) continue;
            ++covered;
            for (int c = 0; c < 3; ++c) {
                const float v = HalfToFloat(row[x * 4 + c]);
                sum[c] += v; maxValue = std::max(maxValue, v);
            }
        }
    }
    device->UnmapBuffer(readback);

    UzTextureHeader header{};
    header.width = atlasSize; header.height = atlasSize; header.mipCount = 1;
    header.format = static_cast<uint32_t>(TextureFormat::Uncompressed_RGBA16F);
    header.flags = 0; // linear HDR
    const auto file = WriteUzTexture(header, {texels});
    {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(atlasOs).parent_path(), ec);
        std::ofstream out(atlasOs, std::ios::binary | std::ios::trunc);
        if (!out) { Fail("cannot write atlas '" + atlasOs + "'"); return false; }
        out.write(reinterpret_cast<const char*>(file.data()), std::streamsize(file.size()));
        if (!out) { Fail("short write on atlas '" + atlasOs + "'"); return false; }
    }

    // Scene write-back: a targeted JSON edit (root lightmapPath, per-entity mesh.lightmapped +
    // lightmapScaleBias) that keeps every other field. Entities match by name, mesh asset and
    // transform position, so duplicate names resolve by placement.
    const auto sceneBytes = vfs->Read(request.sceneVfsPath);
    if (sceneBytes.empty()) { Fail("cannot read scene '" + request.sceneVfsPath + "'"); return false; }
    nlohmann::json root;
    try {
        root = nlohmann::json::parse(sceneBytes.begin(), sceneBytes.end());
    } catch (const nlohmann::json::exception& e) {
        Fail(std::string("scene JSON parse failed: ") + e.what());
        return false;
    }
    if (!root.is_object() || !root.contains("entities") || !root["entities"].is_array()) {
        Fail("scene JSON has no entities array"); return false;
    }
    root["lightmapPath"] = atlasVfs;
    uint32_t written = 0;
    std::vector<bool> used(instances.size(), false);
    for (auto& entityJson : root["entities"]) {
        if (!entityJson.is_object() || !entityJson.contains("components")) continue;
        auto& components = entityJson["components"];
        if (!components.is_object() || !components.contains("mesh") || !components["mesh"].is_object()) continue;
        const std::string name = entityJson.value("name", std::string());
        const std::string asset = components["mesh"].value("asset", std::string());
        float position[3] = {0, 0, 0};
        if (components.contains("transform") && components["transform"].is_object()
            && components["transform"].contains("position") && components["transform"]["position"].is_array()
            && components["transform"]["position"].size() == 3) {
            for (int c = 0; c < 3; ++c) position[c] = components["transform"]["position"][c].get<float>();
        }
        int best = -1;
        for (size_t i = 0; i < instances.size(); ++i) {
            if (used[i] || instances[i].name != name || instances[i].meshPath != asset) continue;
            const float d = std::fabs(instances[i].position[0] - position[0]) + std::fabs(instances[i].position[1] - position[1])
                          + std::fabs(instances[i].position[2] - position[2]);
            if (d > 1e-3f) continue;
            best = int(i); break;
        }
        if (best < 0) continue;
        used[size_t(best)] = true;
        components["mesh"]["lightmapped"] = true;
        components["mesh"]["lightmapScaleBias"] = {instances[size_t(best)].scaleBias[0], instances[size_t(best)].scaleBias[1],
                                                   instances[size_t(best)].scaleBias[2], instances[size_t(best)].scaleBias[3]};
        ++written;
    }
    {
        std::ofstream out(*sceneOs, std::ios::binary | std::ios::trunc);
        if (!out) { Fail("cannot write scene '" + *sceneOs + "'"); return false; }
        const std::string text = root.dump(1);
        out.write(text.data(), std::streamsize(text.size()));
        if (!out) { Fail("short write on scene '" + *sceneOs + "'"); return false; }
    }
    // Publish the exact produced metadata for callers that preserve their own
    // original scene text rather than serializing the entire World.
    if (world) {
        world->lightmapPath = atlasVfs;
        auto& registry = world->GetRegistry();
        for (auto [entity, mesh] : registry.view<StaticMeshComponent>().each()) mesh.lightmapped = false;
        for (const auto& instance : instances) {
            const auto entity = static_cast<entt::entity>(instance.entityId);
            if (auto* mesh = registry.try_get<StaticMeshComponent>(entity)) {
                mesh->lightmapped = true;
                mesh->lightmapScaleX = instance.scaleBias[0];
                mesh->lightmapScaleY = instance.scaleBias[1];
                mesh->lightmapBiasX = instance.scaleBias[2];
                mesh->lightmapBiasY = instance.scaleBias[3];
            }
        }
    }
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer),
                  "wrote '%s' (%ux%u RGBA16F, %u covered texels, mean E/pi %.4f %.4f %.4f, max %.3f) and '%s' "
                  "(lightmapPath + %u/%zu instance rects) in %.2f s (%u spp, trace %.2f s over %u frames)",
                  atlasVfs.c_str(), atlasSize, atlasSize, covered,
                  covered ? sum[0] / covered : 0.0, covered ? sum[1] / covered : 0.0, covered ? sum[2] / covered : 0.0,
                  maxValue, request.sceneVfsPath.c_str(), written, instances.size(), bakeSeconds, samples,
                  traceSeconds, traceFrames);
    summary = buffer;
    if (written != instances.size())
        UZ_LOG(Renderer, Warning, "LightmapBaker: {} of {} baked instances were not found in the scene JSON (name/asset/position match)",
               instances.size() - written, instances.size());
    UZ_LOG(Renderer, Info, "LightmapBaker: {}", summary);
    return true;
}

bool LightmapBaker::AddPasses(rg::RgBuilder& builder, CBAllocation perFrame, RTManager& rt, IRHICommandList* buildCmd,
                              std::span<const DrawCommand> draws, std::span<const GPUMesh> meshes, uint32_t envSrv,
                              uint32_t frameIndex, World* world, IVFS* vfs) {
    auto& p = *m_impl;
    if (!IsActive()) return p.state != LightmapBakeState::Failed;
    if (!p.ready) { p.Fail("baker not initialised"); return false; }
    if (!rt.IsEnabled()) { p.Fail("DXR TLAS disabled (r.RayTracing must be 1)"); return false; }
#ifdef _WIN32
    auto* dx = static_cast<DX12Device*>(p.device);

    if (p.state == LightmapBakeState::Writing) {
        // The readback copy was submitted last frame; map, write the files, finish.
        if (frameIndex <= p.readbackFrame) return true;
        p.bakeSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - p.start).count();
        if (!p.WriteOutputs(vfs, world)) return false;
        p.state = LightmapBakeState::Done;
        p.ReleaseBakeResources();
        return true;
    }

    PathSceneTables tables;
    if (!p.pathTracer->UploadSceneTables(rt, buildCmd, draws, meshes, world, frameIndex, p.request.atlasSize,
                                         p.request.atlasSize, tables)) {
        p.Fail("path tracer scene tables unavailable (TLAS instance mismatch or upload failure)");
        return false;
    }
    if (tables.instanceCount == 0) { p.Fail("TLAS has no instances"); return false; }

    if (p.state == LightmapBakeState::Rasterizing) {
        p.start = std::chrono::steady_clock::now();
        if (!p.CollectInstances(draws, meshes, world) || !p.CreateResources()) return false;
        std::vector<LightmapRasterInstance> gpuInstances(p.instances.size());
        for (size_t i = 0; i < p.instances.size(); ++i) {
            const auto& instance = p.instances[i];
            const auto& draw = draws[instance.drawIndex];
            const auto& mesh = meshes[draw.meshId];
            auto& g = gpuInstances[i];
            std::memcpy(g.world, &draw.worldMatrix.m.m[0][0], sizeof(g.world));
            const Mat4 normalMatrix = draw.worldMatrix.Inverse().Transposed();
            std::memcpy(g.normalMatrix, &normalMatrix.m.m[0][0], sizeof(g.normalMatrix));
            const bool packed = mesh.vertexStride == sizeof(VertexPacked);
            g.vbSrv = p.device->GetBufferRawSRVIndex(mesh.vertexBuffer);
            g.ibSrv = mesh.IsIndexed() ? p.device->GetBufferRawSRVIndex(mesh.indexBuffer) : UINT32_MAX;
            g.uv1Srv = mesh.lightmapUVSrvIndex;
            g.vertexStride = mesh.vertexStride;
            g.normalOffset = packed ? offsetof(VertexPacked, packedNormal) : offsetof(Vertex, normal);
            g.normalFormat = packed ? 1u : 0u;
            g.indexFormat = mesh.indexFormat == RHIIndexFormat::Uint16 ? 2u : 4u;
            g.triangleCount = (mesh.IsIndexed() ? mesh.indexCount : mesh.vertexCount) / 3u;
            std::memcpy(g.scaleBias, instance.scaleBias, sizeof(g.scaleBias));
            g.rectMin[0] = float(instance.rectX); g.rectMin[1] = float(instance.rectY);
            g.rectMax[0] = float(instance.rectX + instance.rectSize); g.rectMax[1] = float(instance.rectY + instance.rectSize);
        }
        if (void* mapped = p.device->MapBuffer(p.instanceBuffer)) {
            std::memcpy(mapped, gpuInstances.data(), gpuInstances.size() * sizeof(LightmapRasterInstance));
            p.device->UnmapBuffer(p.instanceBuffer);
        } else { p.Fail("instance buffer map failed"); return false; }

        const auto positionId = builder.ImportTrackedTexture("LightmapBake_Position", p.position);
        const auto normalId = builder.ImportTrackedTexture("LightmapBake_Normal", p.normal);
        const uint32_t instanceSrv = p.device->GetBufferSRVIndex(p.instanceBuffer);
        const uint32_t instanceCount = uint32_t(p.instances.size());
        const auto triangleCounts = std::make_shared<std::vector<uint32_t>>();
        for (const auto& g : gpuInstances) triangleCounts->push_back(g.triangleCount);
        // Three passes: clear, texel centres inside every triangle, then a conservative border
        // fill that only claims still-empty texels (so a neighbouring chart's interior wins).
        for (const uint32_t mode : {2u, 0u, 1u}) {
            builder.AddPass(mode == 2 ? "LightmapBake_Clear" : mode == 0 ? "LightmapBake_Raster" : "LightmapBake_RasterBorder",
                [=, this](rg::RgPassBuilder& pb) {
                pb.Write(positionId, RHIResourceState::UnorderedAccess);
                pb.Write(normalId, RHIResourceState::UnorderedAccess);
                pb.SetExecutionCallback([=, this](IRHICommandList* cmd, const rg::RgPassResources& res) {
                    auto& state = *m_impl;
                    auto* native = static_cast<DX12CommandList*>(cmd)->GetNative();
                    LightmapRasterRoot constants{};
                    constants.instanceSrv = instanceSrv;
                    constants.positionUav = state.device->GetTextureUAVIndex(res.GetTexture(positionId));
                    constants.normalUav = state.device->GetTextureUAVIndex(res.GetTexture(normalId));
                    constants.atlasWidth = state.atlasSize; constants.atlasHeight = state.atlasSize;
                    constants.mode = mode;
                    constants.expandTexels = 1.0f;
                    native->SetComputeRootSignature(state.rasterRoot.Get());
                    native->SetPipelineState(state.rasterPSO.Get());
                    if (mode == 2) {
                        // Clear: 64 texels per group along x, one group row per atlas row.
                        native->SetComputeRoot32BitConstants(0, sizeof(constants) / 4, &constants, 0);
                        native->Dispatch((state.atlasSize + 63) / 64, state.atlasSize, 1);
                    } else {
                        for (uint32_t i = 0; i < instanceCount; ++i) {
                            constants.instanceIndex = i;
                            native->SetComputeRoot32BitConstants(0, sizeof(constants) / 4, &constants, 0);
                            native->Dispatch(((*triangleCounts)[i] + 63) / 64, 1, 1);
                            // Successive instances may share border texels: order the writes.
                            RHIBarrierDesc barriers[2]{};
                            barriers[0].texture = res.GetTexture(positionId);
                            barriers[0].stateBefore = barriers[0].stateAfter = RHIResourceState::UnorderedAccess;
                            barriers[1] = barriers[0]; barriers[1].texture = res.GetTexture(normalId);
                            cmd->ResourceBarrier(barriers, 2);
                        }
                    }
                    native->SetComputeRootSignature(dx->GetRootSignature());
                });
            });
        }
        UZ_LOG(Renderer, Info, "LightmapBaker: rasterizing {} instance(s) into the {}x{} atlas at frame {}",
               instanceCount, p.atlasSize, p.atlasSize, frameIndex);
        p.state = LightmapBakeState::Accumulating;
        return true;
    }

    if (p.state == LightmapBakeState::Accumulating) {
        const auto& cv = CVarRegistry::Get();
        const uint32_t samplesThisFrame = std::min(p.request.samplesPerFrame, p.request.samplesPerTexel - p.samples);
        const uint32_t firstSample = p.samples;
        const auto positionId = builder.ImportTrackedTexture("LightmapBake_Position", p.position);
        const auto normalId = builder.ImportTrackedTexture("LightmapBake_Normal", p.normal);
        const auto accumulationId = builder.ImportTrackedTexture("LightmapBake_Accumulation", p.accumulation);
        const auto compensationId = builder.ImportTrackedTexture("LightmapBake_Compensation", p.compensation);
        const uint32_t tlasSrv = rt.GetTLASSRVIndex();
        PipelinePathRoot constants{};
        constants.materialTableSrv = tables.materialSrv;
        constants.envMapSrv = envSrv;
        constants.hasGeometry = 1u;
        constants.directionalLightsSrv = tables.lightSrv;
        constants.directionalLightCount = tables.lightCount;
        constants.maxBounces = p.request.maxBounces;
        constants.rrEnabled = cv.GetBool("r.PathTracer.RussianRoulette", true);
        constants.rrMinBounce = std::clamp(cv.GetInt("r.PathTracer.RussianRouletteMinBounce", 2), 0, 16);
        constants.neeSamples = std::clamp(cv.GetInt("r.PathTracer.NEESamples", 4), 1, 32);
        constants.restirWidth = p.atlasSize; constants.restirHeight = p.atlasSize;
        LightmapBakeRoot bake{};
        bake.atlasWidth = p.atlasSize; bake.atlasHeight = p.atlasSize;
        bake.rayOffset = p.request.rayOffset;
        bake.sampleCount = 1u;
        builder.AddPass("LightmapBake_Trace", [=, this](rg::RgPassBuilder& pb) {
            pb.Read(positionId, RHIResourceState::ShaderResource);
            pb.Read(normalId, RHIResourceState::ShaderResource);
            pb.Write(accumulationId, RHIResourceState::UnorderedAccess);
            pb.Write(compensationId, RHIResourceState::UnorderedAccess);
            pb.SetExecutionCallback([=, this](IRHICommandList* cmd, const rg::RgPassResources& res) {
                auto& state = *m_impl;
                ComPtr<ID3D12GraphicsCommandList4> native;
                if (FAILED(static_cast<DX12CommandList*>(cmd)->GetNative()->QueryInterface(IID_PPV_ARGS(&native)))) {
                    state.Fail("command list has no DXR interface");
                    return;
                }
                auto root = constants;
                root.accumulationUav = state.device->GetTextureUAVIndex(res.GetTexture(accumulationId));
                root.compensationUav = state.device->GetTextureUAVIndex(res.GetTexture(compensationId));
                auto bakeRoot = bake;
                bakeRoot.positionSrv = state.device->GetTextureSRVIndex(res.GetTexture(positionId));
                bakeRoot.normalSrv = state.device->GetTextureSRVIndex(res.GetTexture(normalId));
                const NrdSignalRoot signal{};
                const PathVolumeRoot volume{};
                const RestirGIRoot gi{};
                auto& heap = dx->GetDescriptorAllocator(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                native->SetComputeRootSignature(state.rtRoot.Get());
                native->SetComputeRootConstantBufferView(1,
                    state.device->GetBufferGPUAddress(perFrame.bufferHandle) + perFrame.offsetBytes);
                native->SetComputeRootDescriptorTable(2, heap.GpuHandle(tlasSrv));
                native->SetComputeRootDescriptorTable(3, heap.GpuHandle(root.accumulationUav));
                native->SetComputeRoot32BitConstants(4, sizeof(signal) / 4, &signal, 0);
                native->SetComputeRoot32BitConstants(5, sizeof(volume) / 4, &volume, 0);
                native->SetComputeRoot32BitConstants(6, sizeof(gi) / 4, &gi, 0);
                native->SetComputeRoot32BitConstants(7, sizeof(bakeRoot) / 4, &bakeRoot, 0);
                native->SetPipelineState1(state.rtPipeline.Get());
                const uint64_t address = state.device->GetBufferGPUAddress(state.sbt);
                D3D12_DISPATCH_RAYS_DESC dispatch{};
                dispatch.RayGenerationShaderRecord = {address, 32};
                dispatch.MissShaderTable = {address + 64, 64, 32};
                dispatch.HitGroupTable = {address + 128, 32, 32};
                dispatch.Width = state.atlasSize; dispatch.Height = state.atlasSize; dispatch.Depth = 1;
                for (uint32_t s = 0; s < samplesThisFrame; ++s) {
                    root.sampleIndex = firstSample + s;
                    root.accumulatedFrames = firstSample + s;
                    native->SetComputeRoot32BitConstants(0, PipelinePathTracerPass::kRootDwords, &root, 0);
                    native->DispatchRays(&dispatch);
                    // Each sample reads the running mean the previous one wrote.
                    RHIBarrierDesc barriers[2]{};
                    barriers[0].texture = res.GetTexture(accumulationId);
                    barriers[0].stateBefore = barriers[0].stateAfter = RHIResourceState::UnorderedAccess;
                    barriers[1] = barriers[0]; barriers[1].texture = res.GetTexture(compensationId);
                    cmd->ResourceBarrier(barriers, 2);
                }
                native->SetComputeRootSignature(dx->GetRootSignature());
            });
        });
        p.samples += samplesThisFrame;
        ++p.traceFrames;
        if (p.traceFrames == 1 || p.samples == p.request.samplesPerTexel || (p.samples % 64u) < samplesThisFrame)
            UZ_LOG(Renderer, Info, "LightmapBaker: {} / {} spp accumulated (frame {}, {} dispatches this frame, "
                   "{} bounces, NEE {} samples)", p.samples, p.request.samplesPerTexel, frameIndex, samplesThisFrame,
                   constants.maxBounces, constants.neeSamples);
        if (p.samples >= p.request.samplesPerTexel) p.state = LightmapBakeState::Filtering;
        return true;
    }

    if (p.state == LightmapBakeState::Filtering) {
        p.traceSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - p.start).count();
        const auto positionId = builder.ImportTrackedTexture("LightmapBake_Position", p.position);
        const auto normalId = builder.ImportTrackedTexture("LightmapBake_Normal", p.normal);
        const auto accumulationId = builder.ImportTrackedTexture("LightmapBake_Accumulation", p.accumulation);
        const rg::RgResourceId filteredIds[2] = {
            builder.ImportTrackedTexture("LightmapBake_Filtered0", p.filtered[0]),
            builder.ImportTrackedTexture("LightmapBake_Filtered1", p.filtered[1])};
        const auto outputId = builder.ImportTrackedTexture("LightmapBake_Output", p.output);
        rg::RgResourceId source = accumulationId;
        // Texture-space a-trous: edge weights from the chart G-buffer (normal + position) and
        // the signal's relative luminance; the step doubles per iteration. NRD is screen-space
        // (reprojection, motion) and does not apply to an atlas.
        for (uint32_t iteration = 0; iteration < p.request.denoiseIterations; ++iteration) {
            const auto target = filteredIds[iteration & 1u];
            const auto input = source;
            builder.AddPass("LightmapBake_Denoise", [=, this](rg::RgPassBuilder& pb) {
                pb.Read(input, RHIResourceState::ShaderResource);
                pb.Read(positionId, RHIResourceState::ShaderResource);
                pb.Read(normalId, RHIResourceState::ShaderResource);
                pb.Write(target, RHIResourceState::UnorderedAccess);
                pb.SetExecutionCallback([=, this](IRHICommandList* cmd, const rg::RgPassResources& res) {
                    auto& state = *m_impl;
                    auto* native = static_cast<DX12CommandList*>(cmd)->GetNative();
                    LightmapDenoiseRoot constants{};
                    constants.inputSrv = state.device->GetTextureSRVIndex(res.GetTexture(input));
                    constants.positionSrv = state.device->GetTextureSRVIndex(res.GetTexture(positionId));
                    constants.normalSrv = state.device->GetTextureSRVIndex(res.GetTexture(normalId));
                    constants.outputUav = state.device->GetTextureUAVIndex(res.GetTexture(target));
                    constants.atlasWidth = state.atlasSize; constants.atlasHeight = state.atlasSize;
                    constants.stepWidth = 1u << iteration;
                    constants.sigmaLuminance = 0.25f;
                    constants.normalPower = 32.f;
                    constants.sigmaPosition = 2.f;
                    native->SetComputeRootSignature(state.denoiseRoot.Get());
                    native->SetComputeRoot32BitConstants(0, sizeof(constants) / 4, &constants, 0);
                    native->SetPipelineState(state.denoisePSO.Get());
                    native->Dispatch((state.atlasSize + 7) / 8, (state.atlasSize + 7) / 8, 1);
                    native->SetComputeRootSignature(dx->GetRootSignature());
                });
            });
            source = target;
        }
        const auto dilateInput = source;
        builder.AddPass("LightmapBake_Dilate", [=, this](rg::RgPassBuilder& pb) {
            pb.Read(dilateInput, RHIResourceState::ShaderResource);
            pb.Read(positionId, RHIResourceState::ShaderResource);
            pb.Write(outputId, RHIResourceState::UnorderedAccess);
            pb.SetExecutionCallback([=, this](IRHICommandList* cmd, const rg::RgPassResources& res) {
                auto& state = *m_impl;
                auto* native = static_cast<DX12CommandList*>(cmd)->GetNative();
                LightmapDilateRoot constants{};
                constants.inputSrv = state.device->GetTextureSRVIndex(res.GetTexture(dilateInput));
                constants.positionSrv = state.device->GetTextureSRVIndex(res.GetTexture(positionId));
                constants.outputUav = state.device->GetTextureUAVIndex(res.GetTexture(outputId));
                constants.radius = state.request.dilateTexels;
                constants.atlasWidth = state.atlasSize; constants.atlasHeight = state.atlasSize;
                native->SetComputeRootSignature(state.dilateRoot.Get());
                native->SetComputeRoot32BitConstants(0, sizeof(constants) / 4, &constants, 0);
                native->SetPipelineState(state.dilatePSO.Get());
                native->Dispatch((state.atlasSize + 7) / 8, (state.atlasSize + 7) / 8, 1);
                native->SetComputeRootSignature(dx->GetRootSignature());
            });
        });
        builder.AddPass("LightmapBake_Readback", [=, this](rg::RgPassBuilder& pb) {
            pb.Read(outputId, RHIResourceState::CopySrc);
            pb.SetExecutionCallback([=, this](IRHICommandList* cmd, const rg::RgPassResources& res) {
                auto& state = *m_impl;
                // The readback heap buffer needs no barrier (always a copy destination).
                cmd->CopyTextureToBuffer(res.GetTexture(outputId), 0, state.readback, 0, state.readbackRowPitch);
            });
        });
        p.readbackFrame = frameIndex;
        p.state = LightmapBakeState::Writing;
        UZ_LOG(Renderer, Info, "LightmapBaker: {} spp done in {:.2f} s; denoise ({} iterations) + dilate ({} texels) + readback recorded at frame {}",
               p.samples, p.traceSeconds, p.request.denoiseIterations, p.request.dilateTexels, frameIndex);
        return true;
    }
    return true;
#else
    (void)builder; (void)perFrame; (void)buildCmd; (void)envSrv; (void)frameIndex; (void)vfs;
    p.Fail("lightmap baking needs the DX12 backend");
    return false;
#endif
}

} // namespace uz
