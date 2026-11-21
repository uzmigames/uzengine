#pragma once

/// Lightmap atlas allocation for the bake (phase2_baked-lightmap-gi Phase D, decision D5).
///
/// Phase A's UV1 side stream is a per-mesh 0..1 chart layout (xatlas or authored TEXCOORD_1).
/// Every lightmapped *instance* owns a square rect of the scene atlas; the GBuffer samples the
/// atlas at `uv1 * scale + bias` (Phase C, `lightmapScaleBias` in .uzscene). The packer decides
/// those rects from each instance's world-space surface area, so a 6 m floor gets more texels
/// than a 1 m box, and converts them to the scale/bias the runtime already consumes. Pure CPU
/// code, no device: covered by `LightmapBakerTest`.

#include <cstdint>
#include <vector>

namespace uz {

/// One instance to place. `area` is the instance's world-space surface area (any consistent
/// unit); `weight` is derived from it. Output: the texel rect inside the atlas.
struct LightmapRectRequest {
    uint32_t entityId = UINT32_MAX;   ///< ECS entity the rect belongs to (passthrough).
    uint32_t drawIndex = UINT32_MAX;  ///< Index into the frame's draw list (passthrough).
    float area = 1.0f;                ///< World-space surface area estimate (> 0).
    uint32_t x = 0, y = 0;            ///< Output: rect origin in texels.
    uint32_t size = 0;                ///< Output: rect side in texels (square; 0 = not placed).
};

/// Result of a packing: whether every request fits, and the fraction of the atlas covered.
struct LightmapPackResult {
    bool allPlaced = false;
    float coverage = 0.0f;            ///< Sum of rect areas / atlas area (0..1).
    uint32_t scaleIterations = 0;     ///< How many times the texel budget had to shrink.
};

/// Allocates one square rect per request inside an `atlasSize x atlasSize` texel atlas.
///
/// Rect sides are proportional to `sqrt(area)` (equal texel density across instances) and
/// start from a budget that would fill `targetFill` of the atlas; a shelf packer (rows of
/// height-sorted squares) places them with `padding` empty texels between any two rects and
/// the atlas border. When a row does not fit, the budget shrinks by 10 % and the layout is
/// retried, so the result is deterministic and always fits once rects reach `minSize`.
/// `padding` must be at least the bake's dilation radius so a dilated chart never reaches a
/// neighbour's texels. Returns `allPlaced == false` only when even `minSize` rects overflow.
LightmapPackResult PackLightmapRects(std::vector<LightmapRectRequest>& requests, uint32_t atlasSize,
                                     uint32_t padding = 8, uint32_t minSize = 8,
                                     float targetFill = 0.80f);

/// Phase C's `lightmapScaleBias` for a rect: `atlasUV = uv1 * scale + bias` with the rect's
/// texel edges mapped to UV1 0 and 1. `out[0..3] = {scaleX, scaleY, biasX, biasY}`.
void LightmapRectToScaleBias(const LightmapRectRequest& rect, uint32_t atlasSize, float out[4]);

/// Approximate world-space surface area of an instance from its mesh-local AABB and world
/// matrix (the area of the transformed box's six faces). Degenerate boxes return a small
/// positive value so every instance still receives a rect.
float LightmapEstimateInstanceArea(const float boundsMin[3], const float boundsMax[3],
                                   const float worldRowMajor[16]);

} // namespace uz
