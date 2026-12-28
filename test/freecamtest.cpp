// Host test for freecam_core.h
#include <cmath>
#include <cstdio>
#include "../src/freecam_core.h"

static int g_fail = 0;
#define CHECK(c, ...)                             \
  do {                                            \
    if (!(c)) {                                   \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
      ++g_fail;                                   \
    }                                             \
  } while (0)

static bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

using namespace freecam;

int main() {
  // 1. View * World == Identity and round-trip ExtractFromView -> BuildMatrices.
  {
    const Vec3 p0 = {123.5f, -42.25f, 890.0f};
    const float yaw0 = 0.75f, pitch0 = -0.35f, roll0 = 0.4f;
    float V[16], W[16], I[16];
    BuildMatrices(p0, yaw0, pitch0, roll0, V, W);
    Mul4x4(W, V, I);
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c)
        CHECK(Near(I[r * 4 + c], r == c ? 1.0f : 0.0f, 1e-4f), "W*V[%d][%d] = %f", r, c, I[r * 4 + c]);

    Vec3 p1;
    float yaw1, pitch1, roll1;
    ExtractFromView(V, p1, yaw1, pitch1, roll1);
    CHECK(Near(p0.x, p1.x, 1e-3f) && Near(p0.y, p1.y, 1e-3f) && Near(p0.z, p1.z, 1e-3f),
          "pos round-trip: (%.3f,%.3f,%.3f) vs (%.3f,%.3f,%.3f)", p0.x, p0.y, p0.z, p1.x, p1.y, p1.z);
    CHECK(Near(yaw0, yaw1, 1e-4f), "yaw %.4f vs %.4f", yaw0, yaw1);
    CHECK(Near(pitch0, pitch1, 1e-4f), "pitch %.4f vs %.4f", pitch0, pitch1);
    CHECK(Near(roll0, roll1, 1e-4f), "roll %.4f vs %.4f", roll0, roll1);
  }

  // 2. Dutch angle (roll = +90 deg) rotates Right -> Up and Up -> -Right while keeping Forward unchanged.
  {
    const Basis b0 = BuildBasis(0.0f, 0.0f, 0.0f);
    const Basis b = BuildBasis(0.0f, 0.0f, kPi * 0.5f);
    CHECK(Near(b.forward.x, 0) && Near(b.forward.y, 0) && Near(b.forward.z, 1), "forward");
    CHECK(Near(b.right.x, b0.up.x) && Near(b.right.y, b0.up.y) && Near(b.right.z, b0.up.z), "right == u0");
    CHECK(Near(b.up.x, -b0.right.x) && Near(b.up.y, -b0.right.y) && Near(b.up.z, -b0.right.z), "up == -r0");

    // Turning mouse right (+yaw) turns Forward toward +Right.
    const Basis br = BuildBasis(0.05f, 0.0f, 0.0f);
    CHECK(Dot(br.forward - b0.forward, b0.right) > 0.04f, "+yaw must turn toward +right");
  }

  // 2b. Live game View matrix from Split/Second dump must extract upright (roll near 0, NOT 180 deg!).
  {
    const float V_game[16] = {
        -0.066f, -0.258f, 0.964f, 0.0f,
        -0.027f,  0.966f, 0.256f, 0.0f,
         0.997f,  0.009f, 0.071f, 0.0f,
        166.081f, -71.572f, 260.245f, 1.0f,
    };
    Vec3 pos;
    float yaw, pitch, roll;
    ExtractFromView(V_game, pos, yaw, pitch, roll);
    CHECK(std::fabs(roll * kRadToDeg) < 5.0f, "game camera roll must be ~0 deg, got %.2f deg", roll * kRadToDeg);
    float V_rebuilt[16];
    BuildMatrices(pos, yaw, pitch, roll, V_rebuilt, nullptr);
    for (int i = 0; i < 12; ++i)
      CHECK(Near(V_game[i], V_rebuilt[i], 0.01f), "V_rebuilt[%d] = %.3f vs %.3f", i, V_rebuilt[i], V_game[i]);
  }

  // 3. Non-smooth mode: instant start and instant stop.
  {
    State s;
    s.active = true;
    s.smooth_mode = kSmoothOff;
    s.speed = 20.0f;
    Input in;
    in.move_fwd = 1.0f;
    s.Update(in, 0.1f);
    CHECK(Near(s.pos.z, 2.0f, 1e-3f), "non-smooth move z=%f", s.pos.z);
    in.move_fwd = 0.0f;
    s.Update(in, 0.1f);
    CHECK(Near(s.pos.z, 2.0f, 1e-3f), "non-smooth stop z=%f", s.pos.z);
  }

  // 4. Smooth modes (SOFT & CINEMA): gradual acceleration, inertia on stop, and frame-rate independence.
  {
    State s60, s120, scinema;
    s60.active = s120.active = scinema.active = true;
    s60.smooth_mode = s120.smooth_mode = kSmoothSoft;
    scinema.smooth_mode = kSmoothCinema;
    s60.speed = s120.speed = scinema.speed = 30.0f;
    Input in;
    in.move_fwd = 1.0f;
    for (int i = 0; i < 30; ++i) {
      s60.Update(in, 1.0f / 60.0f);
      scinema.Update(in, 1.0f / 60.0f);
    }
    for (int i = 0; i < 60; ++i) s120.Update(in, 1.0f / 120.0f);
    CHECK(s60.vel.z > 0.0f && s60.vel.z < 30.0f, "smooth accelerating vel=%f", s60.vel.z);
    CHECK(Near(s60.vel.z, s120.vel.z, 0.05f), "smooth FPS-independent vel: 60=%f 120=%f", s60.vel.z, s120.vel.z);
    CHECK(scinema.vel.z > 0.0f && scinema.vel.z < s60.vel.z, "cinema must ramp slower than soft: %.2f vs %.2f",
          scinema.vel.z, s60.vel.z);

    // Release input: camera coasts forward (inertia) and slows down.
    const float z_before = s60.pos.z;
    const float v_before = s60.vel.z;
    in.move_fwd = 0.0f;
    s60.Update(in, 0.1f);
    CHECK(s60.pos.z > z_before, "smooth inertia coasted");
    CHECK(s60.vel.z > 0.0f && s60.vel.z < v_before, "smooth inertia decayed vel=%f", s60.vel.z);

    // Smooth mode cycle: SOFT -> CINEMA -> OFF -> SOFT.
    State sc;
    CHECK(sc.smooth_mode == kSmoothSoft, "default smooth SOFT");
    sc.CycleSmoothMode();
    CHECK(sc.smooth_mode == kSmoothCinema, "second smooth CINEMA");
    sc.CycleSmoothMode();
    CHECK(sc.smooth_mode == kSmoothOff, "third smooth OFF");
    sc.CycleSmoothMode();
    CHECK(sc.smooth_mode == kSmoothSoft, "wrap back to SOFT");
  }

  // 5. Slow-mo steps and multiplayer lock.
  {
    State s;
    s.active = true;
    CHECK(Near(s.EffectiveTimeScale(false), 1.0f), "default 1x");
    s.StepTimeScale(1, false);
    CHECK(Near(s.EffectiveTimeScale(false), 0.5f), "1/2");
    s.StepTimeScale(3, false);
    CHECK(Near(s.EffectiveTimeScale(false), 0.05f), "1/20");
    s.StepTimeScale(5, false);
    CHECK(Near(s.EffectiveTimeScale(false), 0.05f), "clamped at 1/20");
    // Multiplayer forces 1x and no pause.
    s.TogglePause(false);
    CHECK(s.EffectivePaused(false), "paused in SP");
    CHECK(!s.EffectivePaused(true), "not paused in MP");
    CHECK(Near(s.EffectiveTimeScale(true), 1.0f), "1x in MP");

    // Input mode cycle: CAMERA -> CAR + CAM -> CAR (LOCKED) -> CAMERA.
    CHECK(s.input_mode == kInputCamera, "initial mode CAMERA");
    s.CycleInputMode();
    CHECK(s.input_mode == kInputCarAndCam, "second mode CAR + CAM");
    s.CycleInputMode();
    CHECK(s.input_mode == kInputCarLocked, "third mode CAR (LOCKED)");
    s.CycleInputMode();
    CHECK(s.input_mode == kInputCamera, "wrap back to CAMERA");

    // Pause, time scale, and input mode persist across Exit/Enter, while inactive runs live at 1x.
    s.CycleInputMode();  // CAR + CAM
    s.Exit();
    CHECK(!s.EffectivePaused(false), "unpaused while inactive");
    CHECK(Near(s.EffectiveTimeScale(false), 1.0f), "1x while inactive");
    float V[16];
    BuildMatrices({0, 0, 0}, 0, 0, 0, V, nullptr);
    s.EnterFromView(V);
    CHECK(s.EffectivePaused(false), "pause restored on re-enter");
    CHECK(Near(s.EffectiveTimeScale(false), 0.05f), "time scale restored on re-enter");
    CHECK(s.input_mode == kInputCarAndCam, "input mode restored on re-enter");
  }

  if (g_fail) {
    printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  printf("freecamtest: all checks passed\n");
  return 0;
}
