// Unit tests for src/scenefx_core.h: a point seen by two cameras lands where the last one had it.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "../src/scenefx_core.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++g_fail; } } while (0)

static void View(float yaw, float pitch, const double eye[3], float v[16]) {
  const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
  const float x[3] = {cy, 0, -sy}, z[3] = {sy * cp, -sp, cy * cp};
  const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
  const float* a[3] = {x, y, z};
  memset(v, 0, 64);
  for (int c = 0; c < 3; ++c) {
    for (int r = 0; r < 3; ++r) v[4 * r + c] = a[c][r];
    v[12 + c] = -float(eye[0] * a[c][0] + eye[1] * a[c][1] + eye[2] * a[c][2]);
  }
  v[15] = 1;
}
static void Point(const float m[16], const float p[3], float o[4]) {
  for (int c = 0; c < 4; ++c) o[c] = p[0] * m[c] + p[1] * m[4 + c] + p[2] * m[8 + c] + m[12 + c];
}

int main() {
  const float n = 0.25f, f = 2000, P[16] = {0.95f, 0, 0, 0, 0, 1.7f, 0, 0, 0, 0, f / (f - n), 1, 0, 0, -n * f / (f - n), 0};
  const double e0[3] = {120, 3, -340}, e1[3] = {121.1, 3.05, -339.2}, far0[3] = {900, 3, 0};
  float v0[16], v1[16], m[16];
  View(0.40f, 0.10f, e0, v0);
  View(0.43f, 0.09f, e1, v1);
  CHECK(scenefx::Reproject(v1, v0, P, m));
  for (float z : {3.0f, 20.0f, 150.0f}) {
    const float world[3] = {float(e0[0] + z * std::sin(0.4) + 1), 0, float(e0[2] + z * std::cos(0.4))};
    float s1[4], c0[4], want[4], got[4];
    Point(v1, world, s1);
    Point(v0, world, c0);
    Point(P, c0, want);
    Point(m, s1, got);
    CHECK(std::fabs(got[0] / got[3] - want[0] / want[3]) < 1e-3f && std::fabs(got[1] / got[3] - want[1] / want[3]) < 1e-3f);
  }
  CHECK(scenefx::Reproject(v0, v0, P, m) && std::fabs(m[0] - P[0]) < 1e-5f && std::fabs(m[14] - P[14]) < 1e-5f);
  View(0.40f, 0.10f, far0, v1);
  CHECK(!scenefx::Reproject(v1, v0, P, m));  // moved too far
  View(1.40f, 0.10f, e0, v1);
  CHECK(!scenefx::Reproject(v1, v0, P, m));  // turned too far
  v1[0] = NAN, v1[12] = NAN;
  CHECK(!scenefx::Reproject(v1, v0, P, m));
  if (g_fail) return 1;
  puts("scenefxtest: all checks passed");
  return 0;
}
