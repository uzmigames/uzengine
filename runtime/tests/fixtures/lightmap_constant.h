#pragma once
#include <cstdint>

// Hand-authored UZTX v1: 2x2 RGBA16F, mip 0 at byte 88, each texel
// (0.25, 0.5, 1.0, 1.0). E/pi, linear; alpha 1 means full coverage.
inline constexpr uint8_t kConstantLightmap[] = {
    0x55,0x54,0x58,0x5a, 1,0,0,0, 2,0,0,0, 2,0,0,0,
    1,0,0,0, 7,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    88,0,0,0,0,0,0,0, 32,0,0,0,0,0,0,0, 2,0,0,0, 2,0,0,0,
    0,0x34,0,0x38,0,0x3c,0,0x3c,
    0,0x34,0,0x38,0,0x3c,0,0x3c,
    0,0x34,0,0x38,0,0x3c,0,0x3c,
    0,0x34,0,0x38,0,0x3c,0,0x3c,
};
