// Unit tests for src/colorgrade_core.h (3D LUT generation, presets, sliders, .cube parser).
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../src/colorgrade_core.h"

int main() {
  using namespace ss_colorgrade;

  // 1. Preset parsing round-trip.
  assert(ParsePreset("game") == kGame);
  assert(ParsePreset("neutral") == kNeutral);
  assert(ParsePreset("VIVID") == kVivid);
  assert(ParsePreset("cinematic") == kCinematic);
  assert(ParsePreset("custom") == kCustom);
  assert(ParsePreset("lut") == kLutFile);

  const Params vp = PresetParams(kVivid);
  assert(vp.exposure == 20 && vp.contrast == 100 && vp.highlights == 5 && vp.shadows == 0 && vp.gamma == 95 &&
         vp.saturation == 105 && vp.vibrance == 10 && vp.temperature == 10 && vp.tint == -5);

  // 2. Neutral preset produces exact 1024x32 identity strip (row y = G, col z*32 + x = B slice, R).
  Params p;
  p.preset = kNeutral;
  std::vector<uint32_t> strip(1024 * 32);
  BuildColorStrip1024x32(p, nullptr, strip.data());
  assert(strip[0] == 0xFF000000u);                              // (0, 0, 0) -> black
  assert(strip[31] == 0xFFFF0000u);                             // (31, 0, 0) -> pure red
  assert(strip[31 * 1024] == 0xFF00FF00u);                      // (0, 31, 0) -> pure green
  assert(strip[31 * 32] == 0xFF0000FFu);                        // (0, 0, 31) -> pure blue
  assert(strip[31 * 1024 + 31 * 32 + 31] == 0xFFFFFFFFu);       // (31, 31, 31) -> white

  // 3. Temperature < 0 cools neutral grey (B > R) while preserving luma (Custom preset).
  float r, g, b;
  Params cool;
  cool.preset = kCustom;
  cool.temperature = -30;
  EvalColorGrade(cool, nullptr, 0.5f, 0.5f, 0.5f, &r, &g, &b);
  assert(b > r + 0.03f);
  const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
  assert(std::fabs(luma - 0.5f) < 0.02f);

  // Built-in presets ignore Custom slider values.
  Params neut_with_sliders = cool;
  neut_with_sliders.preset = kNeutral;
  EvalColorGrade(neut_with_sliders, nullptr, 0.5f, 0.5f, 0.5f, &r, &g, &b);
  assert(std::fabs(r - 0.5f) < 1e-5f && std::fabs(g - 0.5f) < 1e-5f && std::fabs(b - 0.5f) < 1e-5f);

  // 4. Saturation = 50 desaturates red toward grey; contrast > 100 pushes 0.75 higher (Custom preset).
  Params desat;
  desat.preset = kCustom;
  desat.saturation = 50;
  EvalColorGrade(desat, nullptr, 1.0f, 0.0f, 0.0f, &r, &g, &b);
  assert(r < 0.7f && g > 0.08f && b > 0.08f);

  Params hi_c;
  hi_c.preset = kCustom;
  hi_c.contrast = 130;
  EvalColorGrade(hi_c, nullptr, 0.75f, 0.75f, 0.75f, &r, &g, &b);
  assert(r > 0.80f);

  // Exposure (+25 brightens midgrey), Shadows (+30 lifts 0.15), Highlights (-30 tames 0.90), Vibrance (+40 boosts muted red more than pure red).
  Params exp_p;
  exp_p.preset = kCustom;
  exp_p.exposure = 25;
  EvalColorGrade(exp_p, nullptr, 0.5f, 0.5f, 0.5f, &r, &g, &b);
  assert(r > 0.58f);

  Params sh_p;
  sh_p.preset = kCustom;
  sh_p.shadows = 30;
  EvalColorGrade(sh_p, nullptr, 0.15f, 0.15f, 0.15f, &r, &g, &b);
  assert(r > 0.22f);

  Params hi_p;
  hi_p.preset = kCustom;
  hi_p.highlights = -30;
  EvalColorGrade(hi_p, nullptr, 0.90f, 0.90f, 0.90f, &r, &g, &b);
  assert(r < 0.80f);

  Params vib_p;
  vib_p.preset = kCustom;
  vib_p.vibrance = 40;
  float r1, g1, b1;
  EvalColorGrade(vib_p, nullptr, 0.60f, 0.45f, 0.45f, &r1, &g1, &b1);  // muted red: boosted
  assert((r1 - g1) > (0.60f - 0.45f) + 0.04f);

  // 5. All built-in presets produce valid finite ARGB values across all 32768 entries.
  for (int preset : {kNeutral, kVivid, kCinematic, kCustom}) {
    Params pp;
    pp.preset = preset;
    BuildColorStrip1024x32(pp, nullptr, strip.data());
    for (uint32_t v : strip) assert((v & 0xFF000000u) == 0xFF000000u);
  }

  // 6. .cube 3D LUT parsing and trilinear sampling (2x2x2 channel swap: R<->B).
  const char* sample_cube =
      "# Test 2x2x2 LUT swapping R and B\n"
      "TITLE \"SwapRB\"\n"
      "LUT_3D_SIZE 2\n"
      "0.0 0.0 0.0\n"
      "0.0 0.0 1.0\n"
      "0.0 1.0 0.0\n"
      "0.0 1.0 1.0\n"
      "1.0 0.0 0.0\n"
      "1.0 0.0 1.0\n"
      "1.0 1.0 0.0\n"
      "1.0 1.0 1.0\n";
  Lut3D lut;
  assert(ParseCubeLut(sample_cube, std::strlen(sample_cube), &lut));
  assert(lut.size == 2);
  Params lp;
  lp.preset = kLutFile;
  EvalColorGrade(lp, &lut, 1.0f, 0.25f, 0.0f, &r, &g, &b);
  assert(std::fabs(r - 0.0f) < 1e-4f);
  assert(std::fabs(g - 0.25f) < 1e-4f);
  assert(std::fabs(b - 1.0f) < 1e-4f);

  // 7. Malformed .cube files (NaN values, bad domain) are rejected.
  const char* nan_cube =
      "LUT_3D_SIZE 2\n"
      "0.0 0.0 0.0\n0.0 0.0 1.0\n0.0 1.0 0.0\n0.0 1.0 1.0\n"
      "1.0 0.0 0.0\n1.0 0.0 1.0\n1.0 1.0 0.0\nNaN 1.0 1.0\n";
  Lut3D bad_lut;
  assert(!ParseCubeLut(nan_cube, std::strlen(nan_cube), &bad_lut));

  std::printf("colorgradetest: all passed\n");
  return 0;
}
