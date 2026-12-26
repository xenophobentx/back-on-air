// Pure math and state machine for Freecam (freecam.cpp), host-testable without Win32/D3D9.
//
// Split/Second uses a right-handed world (+X, +Y up, +Z) with a D3D9 row-vector camera looking along +Z_view
// (+X_view right = Forward x Up, +Y_view up = Up, +Z_view forward = Forward; verified from live cam[0..0x2F4] dump).
//   * cam+0x10 = Pos, cam+0x20 = -Right (Left), cam+0x30 = Up, cam+0x40 = Forward.
//   * View (cam+0xD8, world-to-camera): cols 0..2 are Right, Up, Forward; row 3 is (-dot(Pos,R), -dot(Pos,U), -dot(Pos,F), 1).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace freecam {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

constexpr float kPitchLimit = 89.0f * kDegToRad;
constexpr float kRollLimit = 180.0f * kDegToRad;
constexpr float kSpeedMin = 1.0f;
constexpr float kSpeedMax = 250.0f;
constexpr float kFovScaleMin = 0.25f;
constexpr float kFovScaleMax = 1.60f;

// Exponential damping rates (1/s) for Smooth modes. Frame-rate independent: alpha = 1 - exp(-rate * dt).
constexpr float kSoftMoveDamp = 5.0f;
constexpr float kSoftRotDamp = 9.0f;
constexpr float kSoftFovDamp = 10.0f;
constexpr float kCinemaMoveDamp = 2.5f;
constexpr float kCinemaRotDamp = 5.0f;
constexpr float kCinemaFovDamp = 5.0f;

enum SmoothMode {
  kSmoothOff = 0,     // instant start/stop and rotation
  kSmoothSoft = 1,    // responsive inertia for general flying (default)
  kSmoothCinema = 2,  // heavier cinematic drift, pan, and zoom
  kSmoothModeCount = 3
};

inline const char* SmoothModeLabel(int mode) {
  switch (mode) {
    case kSmoothSoft: return "SOFT";
    case kSmoothCinema: return "CINEMA";
    default: return "OFF";
  }
}

struct Vec3 {
  float x = 0, y = 0, z = 0;
};

inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

inline float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

inline Vec3 Cross(Vec3 a, Vec3 b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

inline Vec3 Normalize(Vec3 v) {
  const float len = std::sqrt(Dot(v, v));
  if (len < 1e-7f) return {0, 0, 1};
  return v * (1.0f / len);
}

inline float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Slow-motion steps: 1x, 1/2, 1/5, 1/10, 1/20.
struct TimeScaleStep {
  float scale;
  const char* label;
};

constexpr TimeScaleStep kTimeSteps[] = {
    {1.0f, "1x"},
    {0.5f, "1/2"},
    {0.2f, "1/5"},
    {0.1f, "1/10"},
    {0.05f, "1/20"},
};
constexpr int kTimeStepCount = static_cast<int>(sizeof(kTimeSteps) / sizeof(kTimeSteps[0]));

struct Basis {
  Vec3 right;
  Vec3 up;
  Vec3 forward;
};

// Camera basis in Split/Second's right-handed world:
// yaw = 0 looks along +Z; +yaw turns right (toward +Right = Forward x WorldUp); +pitch looks up; +roll tilts clockwise.
inline Basis BuildBasis(float yaw, float pitch, float roll) {
  const float cy = std::cos(yaw), sy = std::sin(yaw);
  const float cp = std::cos(pitch), sp = std::sin(pitch);
  const Vec3 fwd = {-sy * cp, sp, cy * cp};
  const Vec3 world_up = {0.0f, 1.0f, 0.0f};
  const Vec3 r0 = Normalize(Cross(fwd, world_up));
  const Vec3 u0 = Cross(r0, fwd);
  const float cr = std::cos(roll), sr = std::sin(roll);
  Basis b;
  b.forward = fwd;
  b.right = r0 * cr + u0 * sr;
  b.up = u0 * cr - r0 * sr;
  return b;
}

// Extracts world position, yaw, pitch, and roll from Split/Second's row-vector View matrix.
inline void ExtractFromView(const float V[16], Vec3& pos, float& yaw, float& pitch, float& roll) {
  const Vec3 r = {V[0], V[4], V[8]};
  const Vec3 u = {V[1], V[5], V[9]};
  const Vec3 f = {V[2], V[6], V[10]};
  pos = {
      -(V[12] * r.x + V[13] * u.x + V[14] * f.x),
      -(V[12] * r.y + V[13] * u.y + V[14] * f.y),
      -(V[12] * r.z + V[13] * u.z + V[14] * f.z),
  };
  const Vec3 fn = Normalize(f);
  yaw = std::atan2(-fn.x, fn.z);
  pitch = std::asin(Clamp(fn.y, -1.0f, 1.0f));
  const Vec3 r0 = Normalize(Cross(fn, {0.0f, 1.0f, 0.0f}));
  const Vec3 u0 = Cross(r0, fn);
  roll = std::atan2(Dot(r, u0), Dot(r, r0));
}

// Builds D3D9 LH row-vector View (world -> camera) and World (camera -> world) matrices.
inline void BuildMatrices(Vec3 pos, float yaw, float pitch, float roll, float view[16], float world[16]) {
  const Basis b = BuildBasis(yaw, pitch, roll);
  if (view) {
    view[0] = b.right.x;   view[1] = b.up.x;   view[2] = b.forward.x;   view[3] = 0.0f;
    view[4] = b.right.y;   view[5] = b.up.y;   view[6] = b.forward.y;   view[7] = 0.0f;
    view[8] = b.right.z;   view[9] = b.up.z;   view[10] = b.forward.z;  view[11] = 0.0f;
    view[12] = -Dot(pos, b.right);
    view[13] = -Dot(pos, b.up);
    view[14] = -Dot(pos, b.forward);
    view[15] = 1.0f;
  }
  if (world) {
    world[0] = b.right.x;    world[1] = b.right.y;    world[2] = b.right.z;    world[3] = 0.0f;
    world[4] = b.up.x;       world[5] = b.up.y;       world[6] = b.up.z;       world[7] = 0.0f;
    world[8] = b.forward.x;  world[9] = b.forward.y;  world[10] = b.forward.z; world[11] = 0.0f;
    world[12] = pos.x;       world[13] = pos.y;       world[14] = pos.z;       world[15] = 1.0f;
  }
}

inline void Mul4x4(const float a[16], const float b[16], float out[16]) {
  float r[16];
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      double s = 0.0;
      for (int k = 0; k < 4; ++k) s += double(a[row * 4 + k]) * double(b[k * 4 + col]);
      r[row * 4 + col] = static_cast<float>(s);
    }
  }
  for (int i = 0; i < 16; ++i) out[i] = r[i];
}

// Per-frame input snapshot (in camera local space, independent of Win32 keys).
struct Input {
  float move_fwd = 0.0f;    // -1..+1 (S / W)
  float move_right = 0.0f;  // -1..+1 (A / D)
  float move_up = 0.0f;     // -1..+1 (C / Space, world Y)
  float mouse_dx = 0.0f;    // radians to add to yaw
  float mouse_dy = 0.0f;    // radians to add to pitch (positive = look up)
  float roll_dir = 0.0f;    // -1..+1 (Q / E)
  float fov_dir = 0.0f;     // -1..+1 (Z / X)
  bool fast = false;        // Shift
  bool slow = false;        // Ctrl
};

enum InputMode {
  kInputCamera = 0,     // WASD + Space/C + mouse drive the camera; the game's keyboard and mouse are quieted
  kInputCarAndCam = 1,  // the car drives as usual; mouse + LMB/RMB + IJKL/O/U/7-0 drive the camera at the same time
  kInputCarLocked = 2,  // tripod: the camera stays where it is, the car drives as usual
  kInputModeCount = 3
};

inline const char* InputModeLabel(int mode) {
  switch (mode) {
    case kInputCarAndCam: return "CAR + CAM";
    case kInputCarLocked: return "CAR (LOCKED)";
    default: return "CAMERA";
  }
}

struct State {
  bool active = false;
  bool paused = false;
  int smooth_mode = kSmoothSoft;  // OFF / SOFT / CINEMA
  int input_mode = kInputCamera;
  bool show_hints = true;     // side panel visibility (H toggles only this panel)
  int time_step = 0;          // index into kTimeSteps (0 = 1x)

  Vec3 pos = {};
  Vec3 vel = {};
  float yaw = 0.0f, pitch = 0.0f, roll = 0.0f;
  float target_yaw = 0.0f, target_pitch = 0.0f, target_roll = 0.0f;
  float speed = 25.0f;        // m/s
  float fov_scale = 1.0f;     // camera zoom multiplier (applied on top of game/user FOV)
  float target_fov_scale = 1.0f;

  void EnterFromBasis(Vec3 p, Vec3 right, Vec3 up, Vec3 fwd) {
    (void)up;
    pos = p;
    const Vec3 fn = Normalize(fwd);
    yaw = std::atan2(-fn.x, fn.z);
    pitch = std::asin(Clamp(fn.y, -1.0f, 1.0f));
    const Vec3 r0 = Normalize(Cross(fn, {0.0f, 1.0f, 0.0f}));
    const Vec3 u0 = Cross(r0, fn);
    roll = std::atan2(Dot(right, u0), Dot(right, r0));
    target_yaw = yaw;
    target_pitch = pitch;
    target_roll = roll;
    vel = {};
    fov_scale = 1.0f;
    target_fov_scale = 1.0f;
    active = true;
  }

  void EnterFromView(const float V[16]) {
    ExtractFromView(V, pos, yaw, pitch, roll);
    target_yaw = yaw;
    target_pitch = pitch;
    target_roll = roll;
    vel = {};
    fov_scale = 1.0f;
    target_fov_scale = 1.0f;
    active = true;
  }

  void CycleInputMode() { input_mode = (input_mode + 1) % kInputModeCount; }
  void CycleSmoothMode() { smooth_mode = (smooth_mode + 1) % kSmoothModeCount; }

  void Exit() {
    active = false;
    vel = {};
    fov_scale = 1.0f;
    target_fov_scale = 1.0f;
  }

  void ResetRollAndFov() {
    target_roll = 0.0f;
    target_fov_scale = 1.0f;
    if (smooth_mode == kSmoothOff) {
      roll = 0.0f;
      fov_scale = 1.0f;
    }
  }

  void AdjustSpeed(float wheel_steps) {
    if (wheel_steps == 0.0f) return;
    speed = Clamp(speed * std::pow(1.18f, wheel_steps), kSpeedMin, kSpeedMax);
  }

  void StepTimeScale(int delta, bool multiplayer) {
    if (multiplayer) {
      time_step = 0;
      return;
    }
    time_step = std::max(0, std::min(kTimeStepCount - 1, time_step + delta));
  }

  void TogglePause(bool multiplayer) {
    if (multiplayer) {
      paused = false;
      return;
    }
    paused = !paused;
  }

  float EffectiveTimeScale(bool multiplayer) const {
    if (!active || multiplayer) return 1.0f;
    return kTimeSteps[time_step].scale;
  }

  bool EffectivePaused(bool multiplayer) const { return active && !multiplayer && paused; }

  void Update(const Input& in, float dt) {
    if (!active) return;
    dt = Clamp(dt, 0.0f, 0.1f);

    // Rotation targets.
    target_yaw += in.mouse_dx;
    target_pitch = Clamp(target_pitch + in.mouse_dy, -kPitchLimit, kPitchLimit);
    constexpr float kRollSpeed = 1.3f;  // rad/s
    target_roll = Clamp(target_roll + in.roll_dir * kRollSpeed * dt, -kRollLimit, kRollLimit);

    constexpr float kFovSpeed = 0.65f;  // scale/s
    target_fov_scale = Clamp(target_fov_scale + in.fov_dir * kFovSpeed * dt, kFovScaleMin, kFovScaleMax);

    const bool cinema = (smooth_mode == kSmoothCinema);
    if (smooth_mode != kSmoothOff) {
      const float rot_damp = cinema ? kCinemaRotDamp : kSoftRotDamp;
      const float fov_damp = cinema ? kCinemaFovDamp : kSoftFovDamp;
      const float ar = 1.0f - std::exp(-rot_damp * dt);
      yaw += (target_yaw - yaw) * ar;
      pitch += (target_pitch - pitch) * ar;
      roll += (target_roll - roll) * ar;
      const float af = 1.0f - std::exp(-fov_damp * dt);
      fov_scale += (target_fov_scale - fov_scale) * af;
    } else {
      yaw = target_yaw;
      pitch = target_pitch;
      roll = target_roll;
      fov_scale = target_fov_scale;
    }

    // Movement in current camera basis (vertical Space/C along world +Y for intuitive flight).
    const Basis b = BuildBasis(yaw, pitch, roll);
    Vec3 dir = b.forward * in.move_fwd + b.right * in.move_right + Vec3{0.0f, in.move_up, 0.0f};
    const float len = std::sqrt(Dot(dir, dir));
    if (len > 1.0f) dir = dir * (1.0f / len);

    float mult = 1.0f;
    if (in.fast) mult *= 3.0f;
    if (in.slow) mult *= 0.25f;
    const Vec3 desired_vel = dir * (speed * mult);

    if (smooth_mode != kSmoothOff) {
      const float move_damp = cinema ? kCinemaMoveDamp : kSoftMoveDamp;
      const float am = 1.0f - std::exp(-move_damp * dt);
      vel = vel + (desired_vel - vel) * am;
      pos = pos + vel * dt;
    } else {
      vel = desired_vel;
      pos = pos + desired_vel * dt;
    }
  }
};

}  // namespace freecam
