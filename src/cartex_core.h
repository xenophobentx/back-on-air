// Pure logic for car_textures (uncompressed full-resolution composite car liveries and decals).
#pragma once
#include <cstring>

namespace cartex {

enum class Mode { kOff, kUncompressed, kInvalid };

inline Mode ParseMode(const char* value) {
  if (!value || !value[0] || std::strcmp(value, "game") == 0 || std::strcmp(value, "off") == 0 ||
      std::strcmp(value, "dxt1") == 0) {
    return Mode::kOff;
  }
  if (std::strcmp(value, "uncompressed") == 0 || std::strcmp(value, "high") == 0 || std::strcmp(value, "on") == 0) {
    return Mode::kUncompressed;
  }
  return Mode::kInvalid;
}

// Target DXT1 composite car texture sizes created by VehicleCompositor (0x7966C0) during race load:
//   1024x2048: player car in single-player
//   1024x1024: AI opponents and split-screen cars
inline bool IsCompositeDxtSize(unsigned w, unsigned h) {
  return (w == 1024 && h == 2048) || (w == 1024 && h == 1024);
}

// Uncompressed GPU render target size that VehicleCompositor reads back via GetRenderTargetData
// before CPU DXT1 compression.
inline bool IsCompositorRtSize(unsigned w, unsigned h) { return w == 1024 && h == 2048; }

}  // namespace cartex
