#pragma once

#include <algorithm>
#include <cstdint>

#include "world/zone.h"

namespace sk::gxm {

inline constexpr int kSurfacePaletteWidth = 256;
inline constexpr int kSurfacePaletteHeight = 16 * 64;
inline constexpr int kFlashRow = 63;

struct SurfacePaletteEntry {
    uint16_t rgb444;
    bool opaque;
};

// Rows 0–62 in each 64-row block cover effective rungs 4–66.
// Row 63 is reserved for the corresponding model flash ramp.
inline SurfacePaletteEntry SurfacePaletteAt(const Zone& zone, int x, int y) {
    const int rung = y % 64 + 4;
    const int brightness = std::min(rung, 63);
    const uint16_t base = zone.PaletteColor(rung - brightness, brightness << 8, x) & 0xfff;
    return {zone.FogColor(y / 64, base), base != 0xf0f};
}

}  // namespace sk::gxm
