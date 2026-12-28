// Unit tests for src/hudres_core.h.
#include <cstdio>
#include <cstdlib>
#include "../src/hudres_core.h"

namespace {

int g_fail = 0;
void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fail;
  }
}

}  // namespace

int main() {
  using hudres::Mode;

  // ParseMode
  Check(hudres::ParseMode(nullptr) == Mode::kOff, "null -> kOff");
  Check(hudres::ParseMode("") == Mode::kOff, "empty -> kOff");
  Check(hudres::ParseMode("game") == Mode::kOff, "game -> kOff");
  Check(hudres::ParseMode("1x") == Mode::kOff, "1x -> kOff");
  Check(hudres::ParseMode("1") == Mode::kOff, "1 -> kOff");
  Check(hudres::ParseMode("auto") == Mode::kAuto, "auto -> kAuto");
  Check(hudres::ParseMode("2x") == Mode::k2x, "2x -> k2x");
  Check(hudres::ParseMode("2") == Mode::k2x, "2 -> k2x");
  Check(hudres::ParseMode("4x") == Mode::k4x, "4x -> k4x");
  Check(hudres::ParseMode("4") == Mode::k4x, "4 -> k4x");
  Check(hudres::ParseMode("8x") == Mode::kInvalid, "8x -> kInvalid");
  Check(hudres::ParseMode("console") == Mode::kInvalid, "console -> kInvalid");

  // IsTargetSize
  Check(hudres::IsTargetSize(512, 288), "512x288 (3D car HUD)");
  Check(hudres::IsTargetSize(256, 128), "256x128 (split-screen 3D car HUD)");
  Check(hudres::IsTargetSize(512, 256), "512x256 (3D player names)");
  Check(!hudres::IsTargetSize(1024, 576), "1024x576 (gfx_color) excluded");
  Check(!hudres::IsTargetSize(1024, 3072), "shadow atlas excluded");
  Check(!hudres::IsTargetSize(512, 512), "512x512 excluded");
  Check(!hudres::IsTargetSize(1920, 1080), "screen size excluded");

  // EffectiveScale: auto mode across screen resolutions
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 288, 1280, 720, 4096, 4096) == 2, "auto 720p SP -> 2x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 288, 1920, 1080, 4096, 4096) == 2, "auto 1080p SP -> 2x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 288, 2560, 1080, 4096, 4096) == 2, "auto 2560x1080 UW SP -> 2x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 288, 1920, 1200, 4096, 4096) == 2, "auto 1920x1200 16:10 SP -> 2x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 288, 2560, 1440, 4096, 4096) == 4, "auto 1440p SP -> 4x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 288, 3840, 2160, 4096, 4096) == 4, "auto 4K SP -> 4x");
  Check(hudres::EffectiveScale(Mode::kAuto, 256, 128, 1920, 1080, 4096, 4096) == 4, "auto 1080p split-screen -> 4x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 256, 1920, 1080, 4096, 4096) == 2, "auto 1080p 3D names -> 2x");
  Check(hudres::EffectiveScale(Mode::kAuto, 512, 256, 2560, 1440, 4096, 4096) == 4, "auto 1440p 3D names -> 4x");

  // EffectiveScale: GPU MaxTextureWidth / MaxTextureHeight cap
  Check(hudres::EffectiveScale(Mode::k4x, 512, 288, 3840, 2160, 1024, 1024) == 2, "4x capped to 2x on 1024 maxtex");
  Check(hudres::EffectiveScale(Mode::k4x, 512, 288, 3840, 2160, 512, 512) == 1, "4x capped to 1x on 512 maxtex");
  Check(hudres::EffectiveScale(Mode::k4x, 256, 128, 1920, 1080, 1024, 1024) == 4, "256x128 4x fits 1024 maxtex");
  Check(hudres::EffectiveScale(Mode::kOff, 512, 288, 3840, 2160, 4096, 4096) == 1, "kOff -> 1");
  Check(hudres::EffectiveScale(Mode::k4x, 1024, 576, 3840, 2160, 4096, 4096) == 1, "non-target -> 1");

  // ScaleViewport: normal base-space viewport
  {
    const auto v = hudres::ScaleViewport({0, 0, 512, 288}, 2, 512, 288);
    Check(v.x == 0 && v.y == 0 && v.w == 1024 && v.h == 576, "2x full 512x288 viewport");
  }
  {
    const auto v = hudres::ScaleViewport({10, 20, 200, 100}, 4, 512, 288);
    Check(v.x == 40 && v.y == 80 && v.w == 800 && v.h == 400, "4x sub-viewport");
  }
  // ScaleViewport: already-scaled viewport (e.g. Scaleform GViewport scaling or ClearOffscreenTarget)
  {
    const auto v = hudres::ScaleViewport({0, 0, 1024, 576}, 2, 512, 288);
    Check(v.x == 0 && v.y == 0 && v.w == 1024 && v.h == 576, "already-scaled 2x viewport preserved");
  }
  {
    const auto v = hudres::ScaleViewport({0, 0, 2048, 1152}, 4, 512, 288);
    Check(v.x == 0 && v.y == 0 && v.w == 2048 && v.h == 1152, "already-scaled 4x viewport preserved");
  }

  // ScaleRect
  {
    const auto r = hudres::ScaleRect({8, 12, 500, 280}, 2, 512, 288);
    Check(r.left == 16 && r.top == 24 && r.right == 1000 && r.bottom == 560, "2x scissor rect");
  }
  {
    const auto r = hudres::ScaleRect({0, 0, 1024, 576}, 2, 512, 288);
    Check(r.left == 0 && r.top == 0 && r.right == 1024 && r.bottom == 576, "already-scaled rect preserved");
  }

  if (g_fail) return 1;
  std::printf("hudrestest: all checks passed\n");
  return 0;
}
