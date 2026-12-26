// Pure logic for hud_resolution (auto / 2x / 4x 3D car HUD and 3D player name offscreen targets).
#pragma once
#include <cstring>

namespace hudres {

enum class Mode { kOff, kAuto, k2x, k4x, kInvalid };

// Target sizes created by the game's HUD pass (0xB1C540):
//   512x288: 3D car HUD (DialsPower.gfx / DialsInfo.gfx -> hud_color, hud_depth)
//   256x128: 3D car HUD in split-screen (hud_color, hud_depth)
//   512x256: 3D player names over cars in multiplayer (hud_playername_color)
// Note: gfx_color / gfx_depth (1024x576) is intentionally excluded; private-data tagging on
// created surfaces in hudres.cpp ensures a 2x-scaled 512x288 target (1024x576) is never
// confused with gfx_color.
inline bool IsTargetSize(unsigned w, unsigned h) {
  return (w == 512 && h == 288) || (w == 256 && h == 128) || (w == 512 && h == 256);
}

inline Mode ParseMode(const char* value) {
  if (!value || !value[0] || std::strcmp(value, "game") == 0 || std::strcmp(value, "1x") == 0 ||
      std::strcmp(value, "1") == 0) {
    return Mode::kOff;
  }
  if (std::strcmp(value, "auto") == 0) return Mode::kAuto;
  if (std::strcmp(value, "2x") == 0 || std::strcmp(value, "2") == 0) return Mode::k2x;
  if (std::strcmp(value, "4x") == 0 || std::strcmp(value, "4") == 0) return Mode::k4x;
  return Mode::kInvalid;
}

// Computes the effective scale factor (1, 2, or 4) for a given HUD target size, back-buffer
// resolution, and GPU texture size limit.
// In auto mode:
//   * 512x288 and 512x256 use 2x up to 1080p effective 16:9 height (avoids bilinear minification
//     shimmer on unmipped 3D HUD quads at 1080p) and 4x above 1080p (1440p / 4K).
//   * 256x128 (split-screen) uses 4x (1024x512) at all resolutions.
// Any factor exceeding max_tex_w / max_tex_h is stepped down by halves until it fits.
inline int EffectiveScale(Mode mode, unsigned base_w, unsigned base_h, unsigned scr_w, unsigned scr_h,
                          unsigned max_tex_w, unsigned max_tex_h) {
  if (mode == Mode::kOff || mode == Mode::kInvalid || !IsTargetSize(base_w, base_h)) return 1;
  int k = 1;
  if (mode == Mode::k2x) {
    k = 2;
  } else if (mode == Mode::k4x) {
    k = 4;
  } else {
    if (base_w == 256 && base_h == 128) {
      k = 4;
    } else {
      unsigned eff_h = scr_h;
      if (scr_w > 0 && scr_h > 0) {
        const unsigned h16_9 = (scr_w * 9u) / 16u;
        if (h16_9 < eff_h) eff_h = h16_9;
      }
      k = (eff_h > 1080u) ? 4 : 2;
    }
  }
  while (k > 1 && ((max_tex_w && base_w * static_cast<unsigned>(k) > max_tex_w) ||
                   (max_tex_h && base_h * static_cast<unsigned>(k) > max_tex_h))) {
    k /= 2;
  }
  return k;
}

struct Viewport {
  unsigned x, y, w, h;
};

struct Rect {
  int left, top, right, bottom;
};

// Scales a viewport from the game's base_w x base_h space into (base_w*k) x (base_h*k).
// If the caller already passed coordinates larger than base_w/base_h (e.g. Scaleform after
// GViewport scaling or a helper that queried GetDesc() on the enlarged surface), keep them as-is
// and only clamp to the enlarged bounds.
inline Viewport ScaleViewport(Viewport vp, int k, unsigned base_w, unsigned base_h) {
  const unsigned sw = base_w * static_cast<unsigned>(k);
  const unsigned sh = base_h * static_cast<unsigned>(k);
  if (k <= 1) return vp;
  if (vp.x <= base_w && vp.y <= base_h && vp.x + vp.w <= base_w && vp.y + vp.h <= base_h) {
    vp.x *= static_cast<unsigned>(k);
    vp.y *= static_cast<unsigned>(k);
    vp.w *= static_cast<unsigned>(k);
    vp.h *= static_cast<unsigned>(k);
  }
  if (vp.x > sw) vp.x = sw;
  if (vp.y > sh) vp.y = sh;
  if (vp.x + vp.w > sw) vp.w = sw - vp.x;
  if (vp.y + vp.h > sh) vp.h = sh - vp.y;
  return vp;
}

// Scales a scissor or StretchRect rectangle with the same base-space vs already-scaled guard.
inline Rect ScaleRect(Rect r, int k, unsigned base_w, unsigned base_h) {
  if (k <= 1) return r;
  const int bw = static_cast<int>(base_w);
  const int bh = static_cast<int>(base_h);
  const int sw = bw * k;
  const int sh = bh * k;
  if (r.left >= 0 && r.top >= 0 && r.right <= bw && r.bottom <= bh) {
    r.left *= k;
    r.top *= k;
    r.right *= k;
    r.bottom *= k;
  }
  if (r.left < 0) r.left = 0;
  if (r.top < 0) r.top = 0;
  if (r.right > sw) r.right = sw;
  if (r.bottom > sh) r.bottom = sh;
  if (r.left > r.right) r.left = r.right;
  if (r.top > r.bottom) r.top = r.bottom;
  return r;
}

}  // namespace hudres
