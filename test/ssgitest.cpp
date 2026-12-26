// Unit tests for src/ssgi_core.h: settings, presets, sizes, constants, and the arc integral the gather pass is built on.
#include <cmath>
#include <cstdio>

#include "../src/ssgi_core.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++g_fail; } } while (0)

// kGatherBody's Arc
static double Arc(double h, double n) { return 0.25 * (-std::cos(2 * h - n) + std::cos(n) + 2 * h * std::sin(n)); }

int main() {
  using namespace ss_ssgi;
  CHECK(ParseQuality("") == SSGI_OFF && ParseQuality("bogus") == SSGI_OFF && ParseQuality("on") == SSGI_MEDIUM);
  for (int q = SSGI_OFF; q <= SSGI_HIGH; ++q) CHECK(ParseQuality(QualityName(q)) == q);
  CHECK(ParseStrength("") == 1.0f && ParseStrength("x") == 1.0f && ParseStrength("-5") == 1.0f && ParseStrength("nan") == 1.0f);
  CHECK(ParseStrength("0") == 0.0f && ParseStrength("50") == 0.5f && ParseStrength("900") == 3.0f);
  CHECK(ParseSaturation("") == 1.0f && ParseSaturation("x") == 1.0f && ParseSaturation("-5") == 1.0f && ParseSaturation("nan") == 1.0f);
  CHECK(ParseSaturation("10") == 0.5f && std::fabs(ParseSaturation("120") - 1.2f) < 1e-6f && ParseSaturation("500") == 2.0f);
  for (int q = SSGI_LOW; q <= SSGI_HIGH; ++q) {
    const Preset p = PresetFor(q), less = PresetFor(q - 1);
    CHECK(p.slices * p.steps > less.slices * less.steps && p.radius > less.radius && p.reach > less.reach && p.reach <= 1);
    CHECK((p.divide == 2 || p.divide == 4) && p.divide == (q == SSGI_LOW ? 4 : 2) && p.rounds == (q == SSGI_LOW ? 2 : 3));
    const std::string s = GatherShader(q);
    CHECK(s.find("#define SLICES " + std::to_string(p.slices) + "\n#define STEPS " + std::to_string(p.steps) + "\n") == 0);
    CHECK(s.find((p.slices > 1 ? "EACH_SLICE [loop]" : "EACH_SLICE [unroll]")) != std::string::npos);
    CHECK(s.find("break;") == std::string::npos);
  }
  CHECK(ParseGather("") == GATHER_AUTO && ParseGather("auto") == GATHER_AUTO && ParseGather("half") == GATHER_HALF &&
        ParseGather("checker") == GATHER_CHECKER && ParseGather("quarter") == GATHER_QUARTER);
  CHECK(PresetWith(SSGI_HIGH, GATHER_AUTO).divide == 2 && PresetWith(SSGI_HIGH, GATHER_AUTO).checker);
  CHECK(PresetWith(SSGI_MEDIUM, GATHER_AUTO).divide == 2 && PresetWith(SSGI_MEDIUM, GATHER_AUTO).checker);
  CHECK(PresetWith(SSGI_LOW, GATHER_AUTO).divide == 4 && !PresetWith(SSGI_LOW, GATHER_AUTO).checker);
  CHECK(PresetWith(SSGI_HIGH, GATHER_QUARTER).divide == 4 && !PresetWith(SSGI_HIGH, GATHER_QUARTER).checker &&
        PresetWith(SSGI_HIGH, GATHER_QUARTER).rounds == 2);
  CHECK(PresetWith(SSGI_HIGH, GATHER_HALF).divide == 2 && !PresetWith(SSGI_HIGH, GATHER_HALF).checker &&
        PresetWith(SSGI_HIGH, GATHER_HALF).rounds == 3);
  CHECK(PresetWith(SSGI_OFF, GATHER_QUARTER).rounds == 0);
  CHECK(UnpackShader().find("Packed") != std::string::npos);
  CHECK(Shrunk(1920, 4) == 480 && Shrunk(1367, 2) == 684 && Shrunk(1, 4) == 1);

  // The arc's derivative is the cosine-weighted hemisphere's: cos(h - n) * sin(h). A normal along the view has all of
  // it (1) between the two open horizons, and a sample never adds a negative share while it raises one.
  const double kHalfPi = 1.57079632679;
  CHECK(std::fabs(Arc(kHalfPi, 0) + Arc(-kHalfPi, 0) - 1) < 1e-9);
  for (double n = -1.4; n <= 1.4; n += 0.2) {
    double sum = 0;
    const int kSteps = 20000;
    const double top = n + kHalfPi;
    for (int i = 0; i < kSteps; ++i) {
      const double h = top * (i + 0.5) / kSteps;
      sum += std::cos(h - n) * std::sin(h) * top / kSteps;
    }
    CHECK(std::fabs(sum - Arc(top, n)) < 1e-5);
    for (double h = 0.05; h < top; h += 0.05) CHECK(Arc(h, n) >= Arc(h - 0.05, n) - 1e-12);
  }

  const float P[16] = {0.95f, 0, 0, 0, 0, 1.7f, 0, 0, 0, 0, 1.0001f, 1, 0, 0, -0.25f, 0};
  const float V[16] = {1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9, 0, 10, 11, 12, 1};
  float c[28];
  Constants(c, V, P, 960, 540, 1920, 1080, SSGI_HIGH, 2, 0.5f, false, true, 0.1f, 0.2f, 0.3f);
  CHECK(c[2] == 1920 && c[3] == 1080 && c[6] == P[10] && c[7] == P[14] && c[10] == PresetFor(SSGI_HIGH).radius && c[11] == 2);
  CHECK(c[12] == 1 && c[15] == 0 && c[16] == 4 && c[19] == 1 && c[22] == 9 && c[23] == 0.5f * kGain);
  CHECK(std::fabs(c[24] - 0.1f) < 1e-6f && std::fabs(c[25] - 0.2f) < 1e-6f && std::fabs(c[26] - 0.3f) < 1e-6f &&
        std::fabs(c[27] - PresetFor(SSGI_HIGH).reach) < 1e-6f);
  if (g_fail) return 1;
  puts("ssgitest: all checks passed");
  return 0;
}
