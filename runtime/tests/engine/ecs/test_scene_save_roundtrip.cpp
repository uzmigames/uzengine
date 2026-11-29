#include "scene_loader.h"
#include "world.h"
#include "name_component.h"
#include "scene_component.h"
#include "static_mesh_component.h"
#include "material/material_asset.h"

#include <gtest/gtest.h>
#include <json.hpp>

#include <cmath>
#include <map>
#include <string>
#include <vector>

namespace {

std::vector<uint8_t> SceneBytes(const std::string& text) {
    return {text.begin(), text.end()};
}

nlohmann::json MaterialState(const uz::MaterialInterface& material) {
    nlohmann::json state;
    for (const char* slot : {"Albedo", "Normal", "Roughness", "Metallic", "Ao", "Emissive", "ORM"})
        state[slot] = material.GetTexturePath(slot);
    for (const char* field : {"RoughnessMultiplier", "MetallicMultiplier", "NormalIntensity",
                             "AoIntensity", "Specular", "Transmission", "IOR", "ThicknessScale"})
        state[field] = material.GetScalarParam(field, -1.f);
    float r, g, b;
    material.GetBaseColorTint(r, g, b);
    state["baseColor"] = {r, g, b};
    material.GetEmissiveColor(r, g, b);
    state["emissiveColor"] = {r, g, b};
    state["emissiveIntensity"] = material.GetEmissiveIntensity();
    state["blendMode"] = uz::BlendModeToString(material.GetBlendMode());
    state["shadingModel"] = uz::ShadingModelToString(material.GetShadingModel());
    state["twoSided"] = material.IsTwoSided();
    state["alphaTest"] = material.IsAlphaTest();
    state["alphaClipThreshold"] = material.GetAlphaClipThreshold();
    state["orm"] = material.IsORM();
    return state;
}

struct MeshState {
    uz::Vec3 position;
    uz::Quat rotation;
    uz::Vec3 scale;
    nlohmann::json material;
    std::string graph;
};

// Copy values before another LoadScene: loaded materials have scene lifetime.
std::map<std::string, MeshState> CaptureMeshes(const uz::World& world) {
    std::map<std::string, MeshState> states;
    const auto& registry = world.GetRegistry();
    for (auto [entity, mesh, name] : registry.view<uz::StaticMeshComponent, uz::CName>().each()) {
        const uz::SceneComponent* transform = registry.try_get<uz::SceneComponent>(entity);
        if (!transform) transform = &mesh;
        const auto* material = mesh.GetMaterial(0);
        states[name.name] = {transform->GetPosition(), transform->GetRotation(), transform->GetScale(),
                            material ? MaterialState(*material) : nlohmann::json(), mesh.materialGraphPath};
    }
    return states;
}

void ExpectMeshesEqual(const std::map<std::string, MeshState>& expected, const uz::World& world) {
    const auto actual = CaptureMeshes(world);
    ASSERT_EQ(actual.size(), expected.size());
    for (const auto& [name, before] : expected) {
        SCOPED_TRACE(name);
        const auto found = actual.find(name);
        ASSERT_NE(found, actual.end());
        const auto& after = found->second;
        EXPECT_FLOAT_EQ(after.position.x, before.position.x);
        EXPECT_FLOAT_EQ(after.position.y, before.position.y);
        EXPECT_FLOAT_EQ(after.position.z, before.position.z);
        EXPECT_NEAR(std::fabs(after.rotation.Dot(before.rotation)), 1.f, 1e-5f);
        EXPECT_FLOAT_EQ(after.scale.x, before.scale.x);
        EXPECT_FLOAT_EQ(after.scale.y, before.scale.y);
        EXPECT_FLOAT_EQ(after.scale.z, before.scale.z);
        EXPECT_EQ(after.material, before.material);
        EXPECT_EQ(after.graph, before.graph);
    }
}

TEST(SceneSaveRoundtrip, MeshTransformsAndInlineMaterialsSurviveReloadAndSecondSave) {
    const auto fixture = SceneBytes(R"({"entities":[
        {"name":"constant","components":{
            "transform":{"position":[12.5,-4,8],"rotation":[23.25,413.5,-17.75],"scale":[2,0.5,-3]},
            "mesh":{"asset":"test-constant.uzmesh"},
            "material":{"baseColorR":0.2,"baseColorG":0.4,"baseColorB":0.7,
                "roughnessMultiplier":0.25,"metallicMultiplier":0.65,
                "normalIntensity":0.75,"aoIntensity":0.3,"specular":0.15,
                "transmission":0.6,"ior":1.33,"thicknessScale":0.9,
                "emissiveColorR":0.5,"emissiveColorG":0.25,"emissiveColorB":0.125,
                "emissiveIntensity":0}
        }},
        {"name":"textured","components":{
            "transform":{"position":[-2,7,3],"rotation":[-45,80,12],"scale":[0.25,3,2]},
            "mesh":{"asset":"test-textured.uzmesh"},
            "material":{"material_graph":"test.uzmat","albedo":"test-albedo.uztexture",
                "normal":"test-normal.uztexture","orm":"test-orm.uztexture",
                "roughness":"test-roughness.uztexture","metallic":"test-metallic.uztexture",
                "ao":"test-ao.uztexture","emissive":"test-emissive.uztexture",
                "baseColorR":0.8,"roughnessMultiplier":0.45,"metallicMultiplier":0.35,
                "blendMode":"Masked","shadingModel":"Cloth","twoSided":true,
                "alphaClipThreshold":0.6,"emissiveIntensity":2,"emissiveColorG":0.75}
        }}
    ]})");
    uz::World world;
    ASSERT_TRUE(uz::LoadSceneEx(world, fixture, "roundtrip").ok());
    const auto expected = CaptureMeshes(world);
    ASSERT_EQ(expected.size(), 2u);
    ASSERT_FALSE(expected.at("constant").material.is_null());
    EXPECT_EQ(expected.at("constant").material["Albedo"], "");
    EXPECT_FLOAT_EQ(expected.at("constant").material["RoughnessMultiplier"].get<float>(), 0.25f);
    EXPECT_EQ(expected.at("constant").material["baseColor"], nlohmann::json({0.2f, 0.4f, 0.7f}));
    EXPECT_EQ(expected.at("constant").material["shadingModel"], "ThinTranslucent");

    const auto saved = uz::SaveScene(world);
    const auto document = nlohmann::json::parse(saved.begin(), saved.end());
    ASSERT_EQ(document["entities"].size(), 2u);
    // Both source winding and array order remain stable, not just orientation.
    EXPECT_EQ(document["entities"][0]["name"], "constant");
    EXPECT_EQ(document["entities"][0]["components"]["transform"]["rotation"],
              nlohmann::json({23.25f, 413.5f, -17.75f}));
    ASSERT_TRUE(document["entities"][0]["components"].contains("material"));

    uz::World restored;
    ASSERT_TRUE(uz::LoadSceneEx(restored, saved, "roundtrip-restored").ok());
    ExpectMeshesEqual(expected, restored);
    EXPECT_EQ(uz::SaveScene(restored), saved);
}

TEST(SceneSaveRoundtrip, EditedStandaloneTransformWinsOverInheritedMeshTransform) {
    uz::World world;
    ASSERT_TRUE(uz::LoadSceneEx(world, SceneBytes(R"({"entities":[{"name":"edited","components":{
        "transform":{"position":[1,2,3],"rotation":[15,25,35],"scale":[2,3,4]},
        "mesh":{"asset":"test.uzmesh"},"material":{"baseColorR":0.25}
    }}]})"), "edited").ok());
    auto& registry = world.GetRegistry();
    const auto entity = *registry.view<uz::StaticMeshComponent>().begin();
    auto& mesh = registry.get<uz::StaticMeshComponent>(entity);
    mesh.SetPosition({100, 200, 300});
    auto& transform = registry.get<uz::SceneComponent>(entity);
    transform.SetPosition({-4, 5, 6});
    transform.SetRotation(uz::Quat::FromEuler(0.2f, -0.7f, 0.4f));
    transform.SetScale({3, 2, 1});
    const auto expected = CaptureMeshes(world);
    const auto saved = uz::SaveScene(world);
    uz::World restored;
    ASSERT_TRUE(uz::LoadSceneEx(restored, saved, "edited-restored").ok());
    ExpectMeshesEqual(expected, restored);
    EXPECT_EQ(uz::SaveScene(restored), saved);
}

TEST(SceneSaveRoundtrip, MeshWithoutStandaloneTransformUsesItsInheritedTransform) {
    uz::World world;
    const auto entity = world.CreateEntity();
    world.AddComponent<uz::CName>(entity, uz::CName{"generated"});
    auto& mesh = world.AddComponent<uz::StaticMeshComponent>(entity);
    mesh.meshPath = "test-generated.uzmesh";
    mesh.SetPosition({9, -8, 7});
    mesh.SetRotation(uz::Quat::FromEuler(-0.3f, 0.5f, 0.1f));
    mesh.SetScale({4, 2, 0.5f});
    uz::Material material;
    material.baseColorTintR = 0.125f;
    material.roughnessMultiplier = 0.375f;
    mesh.SetMaterial(0, &material);
    const auto expected = CaptureMeshes(world);
    const auto saved = uz::SaveScene(world);
    uz::World restored;
    ASSERT_TRUE(uz::LoadSceneEx(restored, saved, "generated-restored").ok());
    ExpectMeshesEqual(expected, restored);
    EXPECT_EQ(uz::SaveScene(restored), saved);
}

} // namespace
