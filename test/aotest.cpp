// Unit tests for src/ao_core.h: config parsing, presets, projection extraction, depth linearisation, shader builders.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "../src/ao_core.h"

namespace {

int g_fail = 0;

void Check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fail;
  }
}

void TestConfig() {
  Check(ss_ao::ParseQuality("") == ss_ao::AO_OFF, "empty parses to off");
  Check(ss_ao::ParseQuality("off") == ss_ao::AO_OFF, "off");
  Check(ss_ao::ParseQuality("low") == ss_ao::AO_LOW, "low");
  Check(ss_ao::ParseQuality("medium") == ss_ao::AO_MEDIUM, "medium");
  Check(ss_ao::ParseQuality("on") == ss_ao::AO_MEDIUM, "on alias -> medium");
  Check(ss_ao::ParseQuality("high") == ss_ao::AO_HIGH, "high");
  Check(ss_ao::ParseQuality("bogus") == ss_ao::AO_OFF, "unknown -> off");

  Check(std::string(ss_ao::QualityName(ss_ao::AO_OFF)) == "off", "name off");
  Check(std::string(ss_ao::QualityName(ss_ao::AO_LOW)) == "low", "name low");
  Check(std::string(ss_ao::QualityName(ss_ao::AO_MEDIUM)) == "medium", "name medium");
  Check(std::string(ss_ao::QualityName(ss_ao::AO_HIGH)) == "high", "name high");

  const ss_ao::Preset pl = ss_ao::PresetFor(ss_ao::AO_LOW);
  const ss_ao::Preset pm = ss_ao::PresetFor(ss_ao::AO_MEDIUM);
  const ss_ao::Preset ph = ss_ao::PresetFor(ss_ao::AO_HIGH);
  Check(pl.dirs > 0 && pm.dirs > pl.dirs && ph.dirs > pm.dirs, "preset dirs increase with quality");
  Check(pl.steps >= 3 && pm.steps >= pl.steps && ph.steps >= pm.steps, "preset steps valid");
  Check(pl.radius > 0.0f && pm.radius >= pl.radius && ph.radius >= pm.radius, "preset radius monotonic");
  Check(pl.strength > 0.0f && pm.strength >= pl.strength && ph.strength >= pm.strength, "preset strength monotonic");
}

void TestProjectionAndDepth() {
  // Typical Split/Second 16:9 perspective projection: near = 0.25 m, far = 2000 m, fovY = 60 deg.
  const float n = 0.25f, f = 2000.0f;
  const float fov_y = 60.0f * 3.14159265f / 180.0f;
  const float aspect = 16.0f / 9.0f;
  const float fy = 1.0f / std::tan(fov_y * 0.5f);
  const float fx = fy / aspect;
  float P[16] = {};
  P[0] = fx;
  P[5] = fy;
  P[10] = f / (f - n);
  P[11] = 1.0f;
  P[14] = -n * f / (f - n);
  P[15] = 0.0f;

  ss_ao::ProjParams pp;
  Check(ss_ao::ExtractProj(P, &pp), "valid perspective matrix accepted");
  Check(std::fabs(pp.inv_p0 * pp.p0 - 1.0f) < 1e-5f, "inv_p0 reciprocal");
  Check(std::fabs(pp.inv_p5 * pp.p5 - 1.0f) < 1e-5f, "inv_p5 reciprocal");

  // Depth round-trip at near, 1 m, 10 m, 50 m, 250 m, far (float32 loses precision near far plane).
  const float test_z[] = {n, 1.0f, 10.0f, 50.0f, 250.0f, f};
  for (float z : test_z) {
    const float d = pp.p10 + pp.p14 / z;
    const float rz = ss_ao::LinearizeDepth(d, pp);
    const float tol = z >= 500.0f ? z * 2e-3f : z * 5e-4f + 1e-4f;
    Check(std::fabs(rz - z) < tol, "depth linearisation round-trip");
  }

  // Orthographic matrix (P[11] = 0, P[15] = 1) must be rejected.
  float ortho[16] = {};
  ortho[0] = 1.0f;
  ortho[5] = 1.0f;
  ortho[10] = 1.0f;
  ortho[15] = 1.0f;
  Check(!ss_ao::ExtractProj(ortho, &pp), "orthographic matrix rejected");

  // Half-res helper.
  unsigned hw = 0, hh = 0;
  ss_ao::HalfSize(1920, 1080, &hw, &hh);
  Check(hw == 960 && hh == 540, "half size 1080p");
  ss_ao::HalfSize(1366, 768, &hw, &hh);
  Check(hw == 683 && hh == 384, "half size 768p");
  ss_ao::HalfSize(1, 1, &hw, &hh);
  Check(hw == 1 && hh == 1, "half size 1x1 clamp");
}

void TestShaders() {
  for (int q : {ss_ao::AO_LOW, ss_ao::AO_MEDIUM, ss_ao::AO_HIGH}) {
    const std::string src = ss_ao::BuildGtaoPs(q);
    Check(src.find("#define AO_DIRS") != std::string::npos, "AO_DIRS define present");
    Check(src.find("#define AO_STEPS") != std::string::npos, "AO_STEPS define present");
    Check(src.find("[loop] for (int d = 0; d < AO_DIRS; ++d)") != std::string::npos, "outer loop uses [loop] for ps_3_0 slot budget");
    Check(src.find("tex2Dlod(depthTex") != std::string::npos, "depth uses tex2Dlod");
  }
  Check(std::string(ss_ao::kAoBlurPs).find("tex2Dlod(aoTex") != std::string::npos, "blur shader valid");
  Check(std::string(ss_ao::kAoCompositePs).find("MultiBounce") != std::string::npos, "composite has multi-bounce");
}

}  // namespace

int main() {
  TestConfig();
  TestProjectionAndDepth();
  TestShaders();
  if (g_fail) {
    fprintf(stderr, "aotest: %d failure(s)\n", g_fail);
    return 1;
  }
  printf("aotest: all checks passed\n");
  return 0;
}
