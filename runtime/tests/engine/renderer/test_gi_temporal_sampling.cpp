// gi-temporal-sampling-correctness (GI-04/05/06/09/18/19): the CPU-testable parts - the stall-free
// buffer growth bookkeeping (GI-09), the GI-ReSTIR history rule with its own enable flags (GI-06) and
// the perspective-correct depth the legacy screen-space march now compares against (GI-19).
#include "pathtracing/pipeline_path_tracer_pass.h"
#include "mat4.h"
#include <gtest/gtest.h>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {
struct FakeHandle {
    uint32_t id = 0;
    bool IsValid() const { return id != 0; }
};
}

// GI-09: the app waits on frame fence N % 3 before recording frame N, so a handle retired at frame N
// is destroyed when frame N + kPathTracerFrameSlots is collected and not one frame earlier.
TEST(GiTemporalSamplingCorrectness, RetireQueueDestroysOnlyFenceCoveredHandles) {
    uz::FrameRetireQueue<FakeHandle> queue;
    std::vector<uint32_t> destroyed;
    auto destroy = [&](FakeHandle handle) { destroyed.push_back(handle.id); };
    queue.Retire(FakeHandle{7u}, 10u);
    queue.Retire(FakeHandle{}, 10u);                 // an invalid handle is not queued
    EXPECT_EQ(queue.Pending(), 1u);
    queue.Collect(10u, destroy);                      // the retiring frame itself
    queue.Collect(11u, destroy);                      // frames N + 1 and N + 2 may still be in flight
    queue.Collect(12u, destroy);
    EXPECT_TRUE(destroyed.empty());
    EXPECT_EQ(queue.Pending(), 1u);
    queue.Collect(10u + uz::kPathTracerFrameSlots, destroy);
    ASSERT_EQ(destroyed.size(), 1u);
    EXPECT_EQ(destroyed[0], 7u);
    EXPECT_EQ(queue.Pending(), 0u);
}

// Retire and Collect order within a frame does not matter: UploadSceneTables (also the lightmap
// baker's) may retire before or after the camera pass's per-frame Collect.
TEST(GiTemporalSamplingCorrectness, RetireQueueIsSafeWhateverTheOrderWithinAFrame) {
    uz::FrameRetireQueue<FakeHandle> queue;
    std::vector<uint32_t> destroyed;
    auto destroy = [&](FakeHandle handle) { destroyed.push_back(handle.id); };
    queue.Collect(20u, destroy);
    queue.Retire(FakeHandle{3u}, 20u);
    queue.Collect(20u, destroy);                      // a second collect in the retiring frame frees nothing
    EXPECT_TRUE(destroyed.empty());
    queue.Retire(FakeHandle{4u}, 21u);
    queue.Collect(23u, destroy);                      // 20 + 3 <= 23, 21 + 3 > 23
    ASSERT_EQ(destroyed.size(), 1u);
    EXPECT_EQ(destroyed[0], 3u);
    queue.Collect(24u, destroy);
    ASSERT_EQ(destroyed.size(), 2u);
    EXPECT_EQ(destroyed[1], 4u);
    EXPECT_EQ(queue.Pending(), 0u);
}

TEST(GiTemporalSamplingCorrectness, RetireQueueDrainReleasesEverythingPending) {
    uz::FrameRetireQueue<FakeHandle> queue;
    std::vector<uint32_t> destroyed;
    auto destroy = [&](FakeHandle handle) { destroyed.push_back(handle.id); };
    queue.Retire(FakeHandle{1u}, 5u);
    queue.Retire(FakeHandle{2u}, 6u);
    queue.Drain(destroy);                             // shutdown, after the device WaitIdle
    ASSERT_EQ(destroyed.size(), 2u);
    EXPECT_EQ(destroyed[0], 1u);
    EXPECT_EQ(destroyed[1], 2u);
    EXPECT_EQ(queue.Pending(), 0u);
}

// GI-09: growth doubles the capacity (streaming re-creates a table O(log n) times) and always covers
// the need; the slot count mirrors the app's three frames in flight.
TEST(GiTemporalSamplingCorrectness, GrownCapacityDoublesAndCoversTheNeed) {
    EXPECT_EQ(uz::GrownCapacity(0u, 1u), 1u);
    EXPECT_EQ(uz::GrownCapacity(1u, 2u), 2u);
    EXPECT_EQ(uz::GrownCapacity(4u, 5u), 8u);
    EXPECT_EQ(uz::GrownCapacity(4u, 17u), 17u);
    EXPECT_EQ(uz::GrownCapacity(UINT32_MAX / 2u + 1u, 1u), UINT32_MAX);
    EXPECT_EQ(uz::kPathTracerFrameSlots, 3u);
}

// GI-06: the GI reservoirs reuse the DI history rule with their own enable flags (the pass copies the
// DI inputs and swaps those two), so a GI-only frame keeps its history across camera motion and GI not
// having run last frame drops it, independently of DI.
TEST(GiTemporalSamplingCorrectness, GIHistoryFollowsTheDIRuleWithItsOwnFlags) {
    uz::RestirHistoryInputs di{};
    di.enabled = false; di.previousEnabled = false;   // DI ReSTIR off
    di.frameIndex = 42u; di.previousFrame = 41u;
    di.resetGeneration = di.previousResetGeneration = 2u;
    di.transportSignature = di.previousTransportSignature = 0xabcdu;
    EXPECT_FALSE(uz::RestirHistoryValid(di));
    auto gi = di;
    gi.enabled = true; gi.previousEnabled = true;     // GI-ReSTIR on, and on last frame
    EXPECT_TRUE(uz::RestirHistoryValid(gi));
    gi.previousEnabled = false;                       // first GI frame (or fresh GI reservoirs)
    EXPECT_FALSE(uz::RestirHistoryValid(gi));
}

// GI-19: ssgi_trace_cs.hlsl LinearScreenSpaceMarch. Clip space is linear in the ray parameter, so the
// ray's device depth z/w is linear along its projected 2D segment: at fraction f of the screen-space
// segment the 3D parameter is s = f w0 / (f w0 + (1 - f) w1), and the true z/w there must equal
// lerp(z0/w0, z1/w1, f). The near-plane clip of the far end lands exactly on w = near.
TEST(GiTemporalSamplingCorrectness, DeviceDepthIsLinearAlongTheProjectedSegment) {
    const float nearPlane = 1.f, farPlane = 10000.f;
    const uz::Mat4 view = uz::Mat4::LookAt(uz::Vec3(0.f, -400.f, 640.f), uz::Vec3(0.f, 0.f, 0.f),
                                           uz::Vec3(0.f, 0.f, 1.f));
    const uz::Mat4 projection = uz::Mat4::Perspective(45.f * 3.14159265f / 180.f, 640.f / 360.f, nearPlane, farPlane);
    const uz::Mat4 viewProj = view * projection;
    const float origin[3] = {120.f, -50.f, 30.f};
    float direction[3] = {0.3f, 0.8f, 0.2f};
    const float length = std::sqrt(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
    for (float& d : direction) d /= length;
    auto clipAt = [&](float t) {
        return viewProj * uz::Vec4(origin[0] + direction[0] * t, origin[1] + direction[1] * t,
                                   origin[2] + direction[2] * t, 1.f);
    };
    const uz::Vec4 c0 = clipAt(0.f);
    const uz::Vec4 c1 = clipAt(farPlane);
    ASSERT_GT(c0.w, nearPlane);
    ASSERT_GT(c1.w, nearPlane);                       // this ray recedes: no near clip needed
    const float u0 = c0.x / c0.w, v0 = c0.y / c0.w, zw0 = c0.z / c0.w;
    const float u1 = c1.x / c1.w, v1 = c1.y / c1.w, zw1 = c1.z / c1.w;
    for (float f : {0.1f, 0.25f, 0.5f, 0.75f, 0.9f}) {
        const float s = f * c0.w / (f * c0.w + (1.f - f) * c1.w);
        const uz::Vec4 c = clipAt(farPlane * s);
        // The screen position at s is the lerp of the end points: s is the right 3D parameter.
        EXPECT_NEAR(c.x / c.w, u0 + (u1 - u0) * f, 1e-4f);
        EXPECT_NEAR(c.y / c.w, v0 + (v1 - v0) * f, 1e-4f);
        // ...and so is the device depth the march compares against the depth buffer.
        EXPECT_NEAR(c.z / c.w, zw0 + (zw1 - zw0) * f, 1e-5f);
    }
    // A ray toward the camera: the far end goes behind it, and the clip lands its view depth on near.
    const float toward[3] = {-direction[0], -direction[1], -direction[2]};
    const uz::Vec4 behind = viewProj * uz::Vec4(origin[0] + toward[0] * farPlane, origin[1] + toward[1] * farPlane,
                                                origin[2] + toward[2] * farPlane, 1.f);
    ASSERT_LT(behind.w, nearPlane);
    const float clipS = (nearPlane - c0.w) / (behind.w - c0.w);
    EXPECT_GT(clipS, 0.f);
    EXPECT_LT(clipS, 1.f);
    EXPECT_NEAR(c0.w + (behind.w - c0.w) * clipS, nearPlane, 1e-4f);
}
