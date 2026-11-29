#include "lightmap_atlas_packer.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace uz {

namespace {

// Row-vector convention of the engine's Mat4 (`mul(float4(p, 1), model)`, row 3 = translation).
void TransformPointRowMajor(const float m[16], const float p[3], float out[3]) {
    for (int j = 0; j < 3; ++j)
        out[j] = p[0] * m[0 * 4 + j] + p[1] * m[1 * 4 + j] + p[2] * m[2 * 4 + j] + m[3 * 4 + j];
}

float TriangleArea(const float a[3], const float b[3], const float c[3]) {
    const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    const float v[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    const float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    return 0.5f * std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
}

// Shelf layout of height-sorted squares. Returns false when a square does not fit.
bool Shelve(std::vector<LightmapRectRequest*>& sorted, const std::vector<uint32_t>& sizes,
            uint32_t atlasSize, uint32_t padding) {
    uint32_t cursorX = padding, cursorY = padding, rowHeight = 0;
    for (size_t i = 0; i < sorted.size(); ++i) {
        const uint32_t size = sizes[i];
        if (size + 2 * padding > atlasSize) return false;
        if (cursorX + size + padding > atlasSize) {
            // Next shelf. Squares are sorted by size, so the first one sets the row height.
            cursorX = padding;
            cursorY += rowHeight + padding;
            rowHeight = 0;
        }
        if (cursorY + size + padding > atlasSize) return false;
        sorted[i]->x = cursorX;
        sorted[i]->y = cursorY;
        sorted[i]->size = size;
        cursorX += size + padding;
        rowHeight = std::max(rowHeight, size);
    }
    return true;
}

} // namespace

LightmapPackResult PackLightmapRects(std::vector<LightmapRectRequest>& requests, uint32_t atlasSize,
                                     uint32_t padding, uint32_t minSize, float targetFill) {
    LightmapPackResult result{};
    for (auto& request : requests) request.size = 0;
    if (requests.empty()) { result.allPlaced = true; return result; }
    if (atlasSize == 0) return result;
    minSize = std::max(minSize, 1u);
    targetFill = std::clamp(targetFill, 0.05f, 1.0f);

    // Equal texel density: side_i = s * sqrt(area_i). Start from the budget that would fill
    // `targetFill` of the atlas if the squares tiled perfectly.
    std::vector<LightmapRectRequest*> sorted;
    sorted.reserve(requests.size());
    double weightSquaredSum = 0.0;
    for (auto& request : requests) {
        sorted.push_back(&request);
        const double w = std::sqrt(std::max(request.area, 1e-6f));
        weightSquaredSum += w * w;
    }
    std::stable_sort(sorted.begin(), sorted.end(), [](const LightmapRectRequest* a, const LightmapRectRequest* b) {
        return a->area > b->area;
    });
    const double atlasArea = double(atlasSize) * double(atlasSize);
    double scale = std::sqrt(atlasArea * targetFill / std::max(weightSquaredSum, 1e-12));

    std::vector<uint32_t> sizes(sorted.size());
    for (uint32_t iteration = 0; iteration < 64; ++iteration) {
        bool allMin = true;
        for (size_t i = 0; i < sorted.size(); ++i) {
            const double side = scale * std::sqrt(std::max(sorted[i]->area, 1e-6f));
            // Even sides keep bilinear texel centres aligned when charts are mirrored in xatlas.
            uint32_t s = static_cast<uint32_t>(std::floor(side));
            s = std::max(s - (s & 1u), minSize);
            s = std::min(s, atlasSize > 2 * padding ? atlasSize - 2 * padding : 1u);
            sizes[i] = s;
            if (s > minSize) allMin = false;
        }
        if (Shelve(sorted, sizes, atlasSize, padding)) {
            result.allPlaced = true;
            break;
        }
        if (allMin) break;
        scale *= 0.9;
        ++result.scaleIterations;
    }
    double covered = 0.0;
    for (const auto& request : requests) covered += double(request.size) * double(request.size);
    result.coverage = static_cast<float>(covered / atlasArea);
    if (!result.allPlaced)
        for (auto& request : requests) request.size = 0;
    return result;
}

void LightmapRectToScaleBias(const LightmapRectRequest& rect, uint32_t atlasSize, float out[4]) {
    const float inv = atlasSize ? 1.0f / static_cast<float>(atlasSize) : 0.0f;
    out[0] = static_cast<float>(rect.size) * inv;
    out[1] = static_cast<float>(rect.size) * inv;
    out[2] = static_cast<float>(rect.x) * inv;
    out[3] = static_cast<float>(rect.y) * inv;
}

float LightmapEstimateInstanceArea(const float boundsMin[3], const float boundsMax[3],
                                   const float worldRowMajor[16]) {
    float corners[8][3];
    for (int c = 0; c < 8; ++c) {
        const float local[3] = {(c & 1) ? boundsMax[0] : boundsMin[0],
                                (c & 2) ? boundsMax[1] : boundsMin[1],
                                (c & 4) ? boundsMax[2] : boundsMin[2]};
        TransformPointRowMajor(worldRowMajor, local, corners[c]);
    }
    // Six faces of the transformed box, two triangles each (exact for affine transforms).
    static constexpr int kFaces[6][4] = {
        {0, 1, 3, 2}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 3, 7, 5}};
    float area = 0.0f;
    for (const auto& face : kFaces) {
        area += TriangleArea(corners[face[0]], corners[face[1]], corners[face[2]]);
        area += TriangleArea(corners[face[0]], corners[face[2]], corners[face[3]]);
    }
    return std::max(area, 1e-4f);
}

} // namespace uz
