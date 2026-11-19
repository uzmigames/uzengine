#include "uzmesh_format.h"
#include "mesh.h"
#include "mesh_importer.h"
#include "lightmap_uv_generator.h"
#include "fbx_importer.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

using namespace uz;

namespace {
std::vector<uint8_t> Triangle(bool uv1, bool skinned = false, bool legacy = false) {
    UzMeshHeader h;
    h.vertexCount = 3;
    h.indexCount = 3;
    h.vertexStride = skinned ? 56 : 48;
    h.indexStride = 4;
    h.lodCount = h.totalSubmeshCount = 1;
    h.flags = (uv1 ? kUzMeshFlag_HasLightmapUV : 0) |
              (skinned && !legacy ? kUzMeshFlag_Skinned : 0);
    std::vector<uint8_t> vertices(h.vertexCount * h.vertexStride, 0);
    for (size_t i = 0; i < 3; ++i) {
        const float x = static_cast<float>(i);
        std::memcpy(vertices.data() + i * h.vertexStride, &x, sizeof(x));
        if (skinned) vertices[i * h.vertexStride + 52] = 255;
    }
    uint32_t indices[] = {0, 1, 2};
    std::vector<uint8_t> indexBytes(sizeof(indices));
    std::memcpy(indexBytes.data(), indices, sizeof(indices));
    UzMeshLOD lod;
    lod.submeshCount = 1;
    UzMeshSubmesh sub;
    sub.indexCount = 3;
    return WriteUzMesh(h, {lod}, {sub}, vertices, indexBytes,
        skinned && !legacy ? "sample.uzskel" : "",
        uv1 ? std::vector<float>{.1f,.2f,.3f,.4f,.5f,.6f} : std::vector<float>{});
}

std::vector<uint8_t> Glb(bool uv1) {
    std::string json = R"({"asset":{"version":"2.0"},"meshes":[{"primitives":[{"attributes":{"POSITION":0)";
    if (uv1) json += R"(,"TEXCOORD_1":2)";
    json += R"(},"indices":1}]}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","max":[1,1,0],"min":[0,0,0]},{"bufferView":1,"componentType":5125,"count":3,"type":"SCALAR"})";
    if (uv1) json += R"(,{"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"})";
    json += R"(],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":12})";
    if (uv1) json += R"(,{"buffer":0,"byteOffset":48,"byteLength":24})";
    json += R"(],"buffers":[{"byteLength":)" + std::to_string(uv1 ? 72 : 48) + "}]}";
    while (json.size() % 4) json += ' ';
    std::vector<uint8_t> bin(uv1 ? 72 : 48);
    const float positions[] = {0,0,0, 1,0,0, 0,1,0};
    const uint32_t indices[] = {2,0,1}; // Explicitly exercise fetch reordering.
    const float uvs[] = {.1f,.2f, .3f,.4f, .5f,.6f};
    std::memcpy(bin.data(), positions, 36);
    std::memcpy(bin.data()+36, indices, 12);
    if (uv1) std::memcpy(bin.data()+48, uvs, 24);
    std::vector<uint8_t> bytes;
    auto word = [&](uint32_t n) {
        const size_t at = bytes.size();
        bytes.resize(at+4);
        std::memcpy(bytes.data()+at, &n, 4);
    };
    word(0x46546c67); word(2); word(static_cast<uint32_t>(28+json.size()+bin.size()));
    word(static_cast<uint32_t>(json.size())); word(0x4e4f534a);
    bytes.insert(bytes.end(), json.begin(), json.end());
    word(static_cast<uint32_t>(bin.size())); word(0x004e4942);
    bytes.insert(bytes.end(), bin.begin(), bin.end());
    return bytes;
}

std::vector<uint8_t> CubeGlb() {
    const float positions[] = {-1,-1,-1, 1,-1,-1, 1,1,-1, -1,1,-1,
                              -1,-1,1, 1,-1,1, 1,1,1, -1,1,1};
    const uint32_t indices[] = {0,2,1,0,3,2, 4,5,6,4,6,7, 0,1,5,0,5,4,
                               2,3,7,2,7,6, 0,4,7,0,7,3, 1,2,6,1,6,5};
    std::string json = R"({"asset":{"version":"2.0"},"meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":2,"TEXCOORD_0":3,"TANGENT":4},"indices":1}]}],"accessors":[{"bufferView":0,"componentType":5126,"count":8,"type":"VEC3","max":[1,1,1],"min":[-1,-1,-1]},{"bufferView":1,"componentType":5125,"count":36,"type":"SCALAR"},{"bufferView":2,"componentType":5126,"count":8,"type":"VEC3"},{"bufferView":3,"componentType":5126,"count":8,"type":"VEC2"},{"bufferView":4,"componentType":5126,"count":8,"type":"VEC4"}],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":96},{"buffer":0,"byteOffset":96,"byteLength":144},{"buffer":0,"byteOffset":240,"byteLength":96},{"buffer":0,"byteOffset":336,"byteLength":64},{"buffer":0,"byteOffset":400,"byteLength":128}],"buffers":[{"byteLength":528}]})";
    while (json.size() % 4) json += ' ';
    std::vector<uint8_t> bin(528, 0);
    std::memcpy(bin.data(), positions, 96);
    std::memcpy(bin.data()+96, indices, 144);
    for (size_t i = 0; i < 8; ++i) {
        const float normal[] = {0,0,1};
        const float uv[] = {static_cast<float>(i)/8, .25f};
        const float tangent[] = {1,0,0, i % 2 ? -1.f : 1.f};
        std::memcpy(bin.data()+240+i*12, normal, 12);
        std::memcpy(bin.data()+336+i*8, uv, 8);
        std::memcpy(bin.data()+400+i*16, tangent, 16);
    }
    std::vector<uint8_t> bytes;
    auto word = [&](uint32_t n) {
        const size_t at = bytes.size();
        bytes.resize(at+4);
        std::memcpy(bytes.data()+at, &n, 4);
    };
    word(0x46546c67); word(2); word(static_cast<uint32_t>(28+json.size()+bin.size()));
    word(static_cast<uint32_t>(json.size())); word(0x4e4f534a);
    bytes.insert(bytes.end(), json.begin(), json.end());
    word(static_cast<uint32_t>(bin.size())); word(0x004e4942);
    bytes.insert(bytes.end(), bin.begin(), bin.end());
    return bytes;
}
}

TEST(LightmapUVStream, RoundTripAndRuntimeLoad) {
    for (bool skinned : {false, true}) {
        const auto bytes = Triangle(true, skinned);
        const auto parsed = ReadUzMesh(bytes);
        ASSERT_TRUE(parsed.success) << parsed.error;
        EXPECT_EQ(parsed.file.header.version, 3u);
        EXPECT_EQ(parsed.file.header.vertexStride, skinned ? 56u : 48u);
        EXPECT_EQ(parsed.file.lightmapUVs, (std::vector<float>{.1f,.2f,.3f,.4f,.5f,.6f}));
        EXPECT_EQ(WriteUzMesh(parsed.file.header, parsed.file.lods, parsed.file.submeshes,
            parsed.file.vertexData, parsed.file.indexData, parsed.file.skeletonPath,
            parsed.file.lightmapUVs), bytes);
        const auto mesh = LoadMeshFromMemory(bytes, "uv1");
        ASSERT_TRUE(mesh.IsValid());
        EXPECT_EQ(mesh.header.vertexStride, 48u);
        EXPECT_EQ(mesh.lightmapUVs, parsed.file.lightmapUVs);
        EXPECT_EQ(mesh.skinnedVertexData.empty(), !skinned);
    }
}

TEST(LightmapUVStream, V2GoldenByteIdentityAndLegacySkinning) {
    for (bool skin : {false, true}) {
        auto bytes = Triangle(false, skin, true);
        auto parsed = ReadUzMesh(bytes);
        ASSERT_TRUE(parsed.success);
        EXPECT_EQ(parsed.file.header.version, 2u);
        EXPECT_TRUE(parsed.file.lightmapUVs.empty());
        EXPECT_EQ(WriteUzMesh(parsed.file.header, parsed.file.lods, parsed.file.submeshes,
            parsed.file.vertexData, parsed.file.indexData), bytes);
        // Independently reconstruct the old v2 writer's complete layout.
        UzMeshHeader h;
        h.version = 2;
        h.vertexCount = 3; h.indexCount = 3;
        h.vertexStride = skin ? 56 : 48; h.indexStride = 4;
        h.lodCount = h.totalSubmeshCount = 1;
        h.vertexDataOffset = 128; h.indexDataOffset = 320;
        std::vector<uint8_t> golden(332, 0);
        std::memcpy(golden.data(), &h, 64);
        UzMeshLOD lod; lod.submeshCount = 1;
        UzMeshSubmesh sub; sub.indexCount = 3;
        std::memcpy(golden.data()+64, &lod, 16);
        std::memcpy(golden.data()+80, &sub, 16);
        std::memcpy(golden.data()+128, parsed.file.vertexData.data(), parsed.file.vertexData.size());
        std::memcpy(golden.data()+320, parsed.file.indexData.data(), 12);
        EXPECT_EQ(bytes, golden);
        const auto mesh = LoadMeshFromMemory(bytes, "legacy");
        ASSERT_TRUE(mesh.IsValid());
        EXPECT_EQ(mesh.skinnedVertexData.empty(), !skin);
        if (skin) EXPECT_EQ(mesh.skinnedVertexData, parsed.file.vertexData);
    }
}

TEST(LightmapUVStream, RejectsTruncatedAndUnknownTail) {
    auto bytes = Triangle(true);
    bytes.pop_back();
    EXPECT_FALSE(ReadUzMesh(bytes).success);
    bytes = Triangle(true);
    uint32_t flags = 0x80000002;
    std::memcpy(bytes.data()+8, &flags, 4);
    EXPECT_FALSE(ReadUzMesh(bytes).success);
    bytes = Triangle(true);
    uint32_t version = 2;
    std::memcpy(bytes.data()+4, &version, 4);
    EXPECT_FALSE(ReadUzMesh(bytes).success);
}

TEST(LightmapUVStream, V2FlaggedSkinningRetainsSkeletonAndBones) {
    const auto bytes = Triangle(false, true);
    const auto parsed = ReadUzMesh(bytes);
    ASSERT_TRUE(parsed.success);
    EXPECT_EQ(parsed.file.header.version, 2u);
    EXPECT_EQ(WriteUzMesh(parsed.file.header, parsed.file.lods, parsed.file.submeshes,
        parsed.file.vertexData, parsed.file.indexData, parsed.file.skeletonPath), bytes);
    const auto mesh = LoadMeshFromMemory(bytes, "v2-skinned");
    ASSERT_TRUE(mesh.IsValid());
    EXPECT_EQ(mesh.skeletonPath, "sample.uzskel");
    EXPECT_EQ(mesh.skinnedVertexData, parsed.file.vertexData);
}

TEST(LightmapUVStream, FbxUVSetOneLoadsAsSideStream) {
    const std::string source = R"(; FBX 7.4.0 project file
FBXHeaderExtension: {
 FBXHeaderVersion: 1003
 FBXVersion: 7400
}
Objects: {
 Geometry: 1, "Geometry::Triangle", "Mesh" {
  Vertices: *9 { a: 0,0,0,1,0,0,0,1,0 }
  PolygonVertexIndex: *3 { a: 0,1,-3 }
  LayerElementUV: 0 {
   Version: 101
   Name: "UV0"
   MappingInformationType: "ByPolygonVertex"
   ReferenceInformationType: "Direct"
   UV: *6 { a: 0,0,1,0,0,1 }
  }
  LayerElementUV: 1 {
   Version: 101
   Name: "Lightmap"
   MappingInformationType: "ByPolygonVertex"
   ReferenceInformationType: "Direct"
   UV: *6 { a: 0.1,0.2,0.3,0.4,0.5,0.6 }
  }
  Layer: 0 {
   Version: 100
   LayerElement: { Type: "LayerElementUV"
    TypedIndex: 0
   }
  }
  Layer: 1 {
   Version: 100
   LayerElement: { Type: "LayerElementUV"
    TypedIndex: 1
   }
  }
 }
 Model: 2, "Model::Triangle", "Mesh" { Version: 232 }
}
Connections: {
 C: "OO",1,2
 C: "OO",2,0
}
)";
    FbxImporter importer;
    const auto result = importer.Import({source.begin(), source.end()}, "uv1.fbx", {});
    ASSERT_TRUE(result.success) << result.error;
    const auto parsed = ReadUzMesh(result.data);
    ASSERT_TRUE(parsed.success) << parsed.error;
    const auto mesh = LoadMeshFromMemory(result.data, "uv1.fbx");
    ASSERT_TRUE(mesh.IsValid());
    ASSERT_EQ(mesh.lightmapUVs.size(), 6u);
    EXPECT_TRUE(mesh.skinnedVertexData.empty());
    // FBX V is flipped; fetch order can change, so check the UV pairs.
    std::vector<std::array<float,2>> pairs;
    for (size_t i = 0; i < 3; ++i)
        pairs.push_back({mesh.lightmapUVs[i*2], mesh.lightmapUVs[i*2+1]});
    std::sort(pairs.begin(), pairs.end());
    EXPECT_FLOAT_EQ(pairs[0][0], .1f); EXPECT_FLOAT_EQ(pairs[0][1], .8f);
    EXPECT_FLOAT_EQ(pairs[1][0], .3f); EXPECT_FLOAT_EQ(pairs[1][1], .6f);
    EXPECT_FLOAT_EQ(pairs[2][0], .5f); EXPECT_FLOAT_EQ(pairs[2][1], .4f);

    // ufbx normalizes alternate source mappings to the same corner-indexed API.
    std::string byVertex = source;
    const std::string mapping = "MappingInformationType: \"ByPolygonVertex\"";
    const size_t secondMapping = byVertex.rfind(mapping);
    ASSERT_NE(secondMapping, std::string::npos);
    byVertex.replace(secondMapping, mapping.size(), "MappingInformationType: \"ByVertex\"");
    const auto vertexResult = importer.Import({byVertex.begin(), byVertex.end()}, "byvertex.fbx", {});
    ASSERT_TRUE(vertexResult.success) << vertexResult.error;
    EXPECT_EQ(ReadUzMesh(vertexResult.data).file.lightmapUVs, mesh.lightmapUVs);

    std::string indexed = source;
    const std::string reference = "ReferenceInformationType: \"Direct\"";
    const size_t secondReference = indexed.rfind(reference);
    ASSERT_NE(secondReference, std::string::npos);
    indexed.replace(secondReference, reference.size(),
        "ReferenceInformationType: \"IndexToDirect\"\n   UVIndex: *3 { a: 2,0,1 }");
    const auto indexedResult = importer.Import({indexed.begin(), indexed.end()}, "indexed.fbx", {});
    ASSERT_TRUE(indexedResult.success) << indexedResult.error;
    const auto indexedMesh = LoadMeshFromMemory(indexedResult.data, "indexed.fbx");
    ASSERT_EQ(indexedMesh.lightmapUVs.size(), 6u);
    const std::array<size_t,3> uvIndices = {2,0,1};
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_FLOAT_EQ(indexedMesh.lightmapUVs[i*2], mesh.lightmapUVs[uvIndices[i]*2]);
        EXPECT_FLOAT_EQ(indexedMesh.lightmapUVs[i*2+1], mesh.lightmapUVs[uvIndices[i]*2+1]);
    }

    // Truncated and invalid file-level UV indices are normalized by ufbx.
    // They must never result in an unchecked read in the importer.
    for (const std::string invalid : {"UVIndex: *1 { a: 0 }",
                                     "UVIndex: *3 { a: 99,-1,1 }"}) {
        auto malformed = indexed;
        const std::string valid = "UVIndex: *3 { a: 2,0,1 }";
        const auto at = malformed.find(valid);
        ASSERT_NE(at, std::string::npos);
        malformed.replace(at, valid.size(), invalid);
        const auto imported = importer.Import({malformed.begin(), malformed.end()}, "bad-uv.fbx", {});
        if (imported.success) {
            const auto loaded = LoadMeshFromMemory(imported.data, "bad-uv.fbx");
            EXPECT_TRUE(loaded.IsValid());
            EXPECT_EQ(loaded.lightmapUVs.size(), 6u);
        } else {
            EXPECT_FALSE(imported.error.empty());
        }
    }
}

TEST(LightmapUVStream, GltfUV1MatchesRemappedPositions) {
    MeshImporter importer;
    const auto result = importer.Import(Glb(true), "uv1.glb", {});
    ASSERT_TRUE(result.success) << result.error;
    AssetImportOptions generate;
    generate.generateLightmapUVs = true;
    EXPECT_EQ(importer.Import(Glb(true), "uv1.glb", generate).data, result.data);
    const auto mesh = LoadMeshFromMemory(result.data, "uv1.glb");
    ASSERT_TRUE(mesh.IsValid());
    ASSERT_EQ(mesh.lightmapUVs.size(), mesh.header.vertexCount * 2);
    for (size_t i = 0; i < mesh.header.vertexCount; ++i) {
        Vertex vertex;
        std::memcpy(&vertex, mesh.vertexData.data()+i*sizeof(Vertex), sizeof(Vertex));
        const size_t source = vertex.position.x > .5f ? 1 : vertex.position.y > .5f ? 2 : 0;
        EXPECT_FLOAT_EQ(mesh.lightmapUVs[i*2], .1f + static_cast<float>(source)*.2f);
        EXPECT_FLOAT_EQ(mesh.lightmapUVs[i*2+1], .2f + static_cast<float>(source)*.2f);
    }
}

TEST(LightmapUVStream, GeneratedCubeSplitsAndPreservesAllVertexAttributes) {
    MeshImporter importer;
    AssetImportOptions options;
    options.generateLightmapUVs = true;
    const auto result = importer.Import(CubeGlb(), "cube.glb", options);
    ASSERT_TRUE(result.success) << result.error;
    const auto mesh = LoadMeshFromMemory(result.data, "cube.glb");
    ASSERT_TRUE(mesh.IsValid());
    ASSERT_GT(mesh.header.vertexCount, 8u);
    EXPECT_EQ(mesh.lightmapUVs.size(), mesh.header.vertexCount * 2);
    const std::array<Vec3,8> positions = {{{-1,-1,-1},{1,-1,-1},{1,1,-1},{-1,1,-1},
                                         {-1,-1,1},{1,-1,1},{1,1,1},{-1,1,1}}};
    for (size_t i = 0; i < mesh.header.vertexCount; ++i) {
        Vertex v;
        std::memcpy(&v, mesh.vertexData.data()+i*48, 48);
        size_t source = 0;
        while (source < positions.size() &&
            (positions[source].x != v.position.x || positions[source].y != v.position.y ||
             positions[source].z != v.position.z)) ++source;
        ASSERT_LT(source, positions.size());
        EXPECT_FLOAT_EQ(v.texcoord.x, static_cast<float>(source)/8);
        EXPECT_FLOAT_EQ(v.texcoord.y, .25f);
        EXPECT_FLOAT_EQ(v.normal.x, 0); EXPECT_FLOAT_EQ(v.normal.y, 0);
        EXPECT_FLOAT_EQ(v.normal.z, 1);
        EXPECT_FLOAT_EQ(v.tangent.x, 1); EXPECT_FLOAT_EQ(v.tangent.y, 0);
        EXPECT_FLOAT_EQ(v.tangent.z, 0);
        EXPECT_FLOAT_EQ(v.tangent.w, source % 2 ? -1.f : 1.f);
    }
    for (size_t i = 0; i < mesh.indexData.size()/4; ++i) {
        uint32_t index;
        std::memcpy(&index, mesh.indexData.data()+i*4, 4);
        EXPECT_LT(index, mesh.header.vertexCount);
    }
}

TEST(LightmapUVStream, GenerationIsOptInAndIndicesRemainConsistent) {
    MeshImporter importer;
    const auto off = importer.Import(Glb(false), "off.glb", {});
    ASSERT_TRUE(off.success);
    EXPECT_TRUE(ReadUzMesh(off.data).file.lightmapUVs.empty());
    AssetImportOptions options;
    options.generateLightmapUVs = true;
    const auto on = importer.Import(Glb(false), "on.glb", options);
    ASSERT_TRUE(on.success) << on.error;
    const auto mesh = LoadMeshFromMemory(on.data, "on.glb");
    ASSERT_TRUE(mesh.IsValid());
    ASSERT_EQ(mesh.lightmapUVs.size(), mesh.header.vertexCount*2);
    EXPECT_EQ(mesh.vertexData.size(), mesh.header.vertexCount*48);
    for (size_t i = 0; i < mesh.indexData.size()/4; ++i) {
        uint32_t index;
        std::memcpy(&index, mesh.indexData.data()+i*4, 4);
        EXPECT_LT(index, mesh.header.vertexCount);
    }
    for (float uv : mesh.lightmapUVs) {
        EXPECT_GE(uv, 0.f); EXPECT_LE(uv, 1.f);
    }
}

TEST(LightmapUVStream, XatlasSplitRemapPreservesEveryCorner) {
    const float positions[] = {-1,-1,-1, 1,-1,-1, 1,1,-1, -1,1,-1,
                              -1,-1,1, 1,-1,1, 1,1,1, -1,1,1};
    const uint32_t indices[] = {0,2,1,0,3,2, 4,5,6,4,6,7, 0,1,5,0,5,4,
                               2,3,7,2,7,6, 0,4,7,0,7,3, 1,2,6,1,6,5};
    const auto out = GenerateLightmapUVs({positions,nullptr,nullptr,indices,8,36});
    ASSERT_TRUE(out.success) << out.error;
    ASSERT_GT(out.vertexCount, 8u);
    ASSERT_GT(out.chartCount, 1u);
    ASSERT_EQ(out.vertexRemap.size(), out.vertexCount);
    ASSERT_EQ(out.indices.size(), 36u);
    for (size_t i = 0; i < 36; ++i) {
        ASSERT_LT(out.indices[i], out.vertexCount);
        EXPECT_EQ(out.vertexRemap[out.indices[i]], indices[i]);
        for (size_t j = 0; j < 3; ++j)
            EXPECT_EQ(out.positions[out.indices[i]*3+j], positions[indices[i]*3+j]);
    }
}
