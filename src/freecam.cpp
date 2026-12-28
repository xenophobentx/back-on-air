// Freecam / Photo Mode: free camera flight, smooth acceleration/inertia toggle, Dutch angle (roll),
// zoom (FOV), world pause, slow-motion (1/2, 1/5, 1/10, 1/20), camera/car input toggle, and F1-style
// side hints panel. Multiplayer automatically locks out pause and slow-motion while keeping free camera flight.
#include <windows.h>
#include <d3d9.h>
#include <d3dx9.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "freecam_core.h"
#include "ss_shared.h"

namespace {

constexpr uintptr_t kCamBuild = 0x50C0D0;
constexpr uintptr_t kCamPublish = 0x50C250;
constexpr uintptr_t kModeObj = 0xD64E18;         // +8: 2 or 3 in multiplayer (as patch.cpp)
constexpr uintptr_t kController = 0xD66B24;      // cInGameController
constexpr uint32_t kControllerVt = 0xBB642C;
constexpr uint32_t kCtrlCachedCamPos = 0x1A64C;  // cached camera world pos inside cInGameController
// 3D car / bumper HUD render bool tweaks in .data ("UI/HUD/3D Components/Render Powerbar" & "Render Infobar").
constexpr uintptr_t kHudPowerbar = 0xD1BC94;
constexpr uintptr_t kHudInfobar = 0xD1BC9C;
// 2D Scaleform bumper-cam dial layers in UI layer manager ([0xD64E0C]+4 count, +8 array; GFxMovieRoot vtable 0xC41CF4):
//   0x40 = UI/HUD/DialsInfo.gfx, 0x44 = UI/HUD/DialsPower.gfx (race banners/timer stay visible for hide-hud / tournaments).
constexpr uintptr_t kUiLayerMgr = 0xD64E0C;
constexpr uint32_t kHudLayerIds[] = {0x40, 0x44};
constexpr int kHudLayerCount = static_cast<int>(sizeof(kHudLayerIds) / sizeof(kHudLayerIds[0]));
constexpr uint32_t kMovieRootVt = 0xC41CF4;
constexpr uint32_t kMovieSetVisibleOff = 0x20;
constexpr uint32_t kMovieGetVisibleOff = 0x24;

using SetVisibleFn = void(__attribute__((thiscall)) *)(void*, bool);
using GetVisibleFn = bool(__attribute__((thiscall)) *)(void*);

// Race camera vtable slot 5 (Update) in .rdata and cGameCameraState layout (+0x04 Pos, +0x14/+0x24/+0x34 Left/Up/Fwd,
// +0x44/+0x48 FOV rad, +0x60/+0x64 custom near-plane override; FOV/near offsets documented by Glimpse-Fix, verified
// against 0x4B8DD0 disassembly where [[ctrl+0x14]+0x2C]+0x43C is the director's output cGameCameraState).
constexpr uintptr_t kChaseSlot5 = 0xC5AE64;
constexpr uint32_t kChaseUpdateFn = 0xA89240;
constexpr uintptr_t kBumperSlot5 = 0xC5B1F0;
constexpr uint32_t kBumperUpdateFn = 0xA8D9A0;
// Camera director mode transition slots (vtable slot 4 = GetNextMode):
//   cPlayerCameraMode (0xC5F54C): returns 5 for cTakeDownCameraMode, 8 for cRubberNeckCameraMode, 0 to stay in race cam.
//   cTakeDownCameraMode (0xC5EDEC) & cRubberNeckCameraMode (0xC5E838): returning 0 exits an active cutaway via Exit().
constexpr uintptr_t kPlayerModeSlot4 = 0xC5F55C;
constexpr uint32_t kPlayerModeNextFn = 0xAB3C40;
constexpr uintptr_t kTakedownModeSlot4 = 0xC5EDFC;
constexpr uint32_t kTakedownModeNextFn = 0xAB26E0;
constexpr uintptr_t kRubberNeckModeSlot4 = 0xC5E848;
constexpr uint32_t kRubberNeckModeNextFn = 0xAB1600;
// "LetterBox/LetterBox Amount" float tweakable (default 0.118f).
constexpr uintptr_t kLetterboxAmount = 0xD36F54;
constexpr uint32_t kStateSize = 0x68;
constexpr uint32_t kDirectorStateOff = 0x43C;

using RaceCamUpdateFn = void(__attribute__((thiscall)) *)(void*, void*);
using CamModeNextFn = int(__attribute__((thiscall)) *)(void*, void*);

bool Readable(uintptr_t p, size_t n) {
  if (!p) return false;
  if (ss_region_known(p, n)) return true;
  if (ss_region_bad(p)) return false;
  MEMORY_BASIC_INFORMATION mi;
  uintptr_t end = p + n;
  while (p < end) {
    if (!SS_VQ(reinterpret_cast<const void*>(p), &mi, sizeof mi)) return false;
    if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
      ss_region_note_bad(reinterpret_cast<uintptr_t>(mi.BaseAddress), mi.RegionSize);
      return false;
    }
    if (mi.Protect != 0) ss_region_note(reinterpret_cast<uintptr_t>(mi.BaseAddress), mi.RegionSize, mi.Type);
    p = reinterpret_cast<uintptr_t>(mi.BaseAddress) + mi.RegionSize;
  }
  return true;
}

inline uint32_t Rd(uintptr_t va) { return *reinterpret_cast<const volatile uint32_t*>(va); }

bool Sig(uintptr_t va, const uint8_t* b, size_t n) {
  return Readable(va, n) && memcmp(reinterpret_cast<const void*>(va), b, n) == 0;
}

bool CheckCamCode() {
  static int ok = -1;
  if (ok >= 0) return ok == 1;
  static const uint8_t build[] = {0x83, 0xEC, 0x40, 0x56, 0x8B, 0xF1, 0x80, 0xBE, 0xE2, 0x01, 0x00, 0x00, 0x00};
  static const uint8_t publish[] = {0x53, 0x55, 0x56, 0x8B, 0xF1, 0x83, 0xBE, 0x1C, 0x02, 0x00, 0x00, 0x00};
  ok = (Sig(kCamBuild, build, sizeof build) && Sig(kCamPublish, publish, sizeof publish)) ? 1 : 0;
  if (!ok) ss_log("[freecam] kCamBuild/kCamPublish signature mismatch; freecam disabled");
  return ok == 1;
}

bool IsMultiplayer() {
  if (!Readable(kModeObj, 4)) return false;
  const uintptr_t mode = Rd(kModeObj);
  if (!mode || !Readable(mode + 8, 4)) return false;
  const uint32_t m = Rd(mode + 8);
  return m == 2 || m == 3;
}

// ------------------------------------------------------------------------------------------- state & sync

CRITICAL_SECTION g_cs;
bool g_cs_init = false;
freecam::State g_st;
bool g_want_enter = false;
bool g_want_exit = false;

volatile LONG g_wheel_accum = 0;  // mouse wheel ticks accumulated from WndProc
volatile LONG g_active_flag = 0;
volatile LONG g_capturing_flag = 0;        // CAMERA mode: the whole keyboard drives the camera
volatile LONG g_capturing_mouse_flag = 0;  // CAMERA and CAR + CAM: the mouse drives the camera
volatile LONG g_mode_flag = 0;             // freecam::InputMode, for the game thread's key filter
volatile LONG g_esc_latch = 0;             // keeps VK_ESCAPE masked after Esc exits freecam until released
volatile LONG g_paused_flag = 0;
volatile LONG g_timescale_bits = 0x3F800000;  // 1.0f

LARGE_INTEGER g_qpc_freq = {};
LARGE_INTEGER g_last_qpc = {};

float RealDt() {
  if (!g_qpc_freq.QuadPart) QueryPerformanceFrequency(&g_qpc_freq);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (!g_last_qpc.QuadPart) {
    g_last_qpc = now;
    return 1.0f / 60.0f;
  }
  const double dt = double(now.QuadPart - g_last_qpc.QuadPart) / double(g_qpc_freq.QuadPart);
  g_last_qpc = now;
  return freecam::Clamp(static_cast<float>(dt), 0.0f, 0.1f);
}

bool g_hud_suppressed = false;
uint8_t g_saved_powerbar = 1;
uint8_t g_saved_infobar = 1;
uintptr_t g_hidden_2d_huds[kHudLayerCount] = {};

bool g_letterbox_suppressed = false;
float g_saved_letterbox = 0.118f;

void SyncLetterbox() {
  const bool active = (ss_game_state == 5) && g_st.active;
  // Suppress cinematic letterbox bars while freecam is active so vertical framing never shifts.
  if (active) {
    if (Readable(kLetterboxAmount, 4)) {
      float cur = 0.0f;
      memcpy(&cur, reinterpret_cast<const void*>(kLetterboxAmount), 4);
      if (!g_letterbox_suppressed) {
        g_saved_letterbox = cur;
        g_letterbox_suppressed = true;
      }
      if (cur != 0.0f) {
        const float zero = 0.0f;
        memcpy(reinterpret_cast<void*>(kLetterboxAmount), &zero, 4);
      }
    }
  } else if (g_letterbox_suppressed) {
    if (Readable(kLetterboxAmount, 4))
      memcpy(reinterpret_cast<void*>(kLetterboxAmount), &g_saved_letterbox, 4);
    g_letterbox_suppressed = false;
  }
}

// Main-thread sync for the 2D bumper-cam dial layers (0x40, 0x44) via GFxMovieRoot::SetVisible.
void Sync2dHudMovie() {
  const bool in_race = (ss_game_state == 5);
  const bool want_hide = in_race && g_st.active && g_st.input_mode == freecam::kInputCamera;
  if (!in_race) {
    // Race unloaded: drop stale GFxMovieRoot pointers without calling into freed movies.
    for (int i = 0; i < kHudLayerCount; ++i) g_hidden_2d_huds[i] = 0;
    return;
  }
  if (!Readable(kMovieRootVt + kMovieGetVisibleOff, 4)) return;
  const auto set_vis = reinterpret_cast<SetVisibleFn>(Rd(kMovieRootVt + kMovieSetVisibleOff));
  const auto get_vis = reinterpret_cast<GetVisibleFn>(Rd(kMovieRootVt + kMovieGetVisibleOff));
  if (!set_vis || !get_vis) return;

  if (want_hide) {
    const uintptr_t mgr = Rd(kUiLayerMgr);
    if (!mgr || !Readable(mgr, 16)) return;
    const uint32_t count = Rd(mgr + 4);
    const uintptr_t arr = Rd(mgr + 8);
    if (!arr || count == 0 || count > 256 || !Readable(arr, count * 4)) return;
    for (int i = 0; i < kHudLayerCount; ++i) {
      const uint32_t id = kHudLayerIds[i];
      if (id >= count) continue;
      const uintptr_t layer = Rd(arr + id * 4);
      if (!layer || !Readable(layer + 0x68, 4)) continue;
      const uintptr_t holder = Rd(layer + 0x68);
      if (!holder || !Readable(holder + 4, 4)) continue;
      const uintptr_t m = Rd(holder + 4);
      if (!m || !Readable(m, 4) || Rd(m) != kMovieRootVt) continue;
      if (get_vis(reinterpret_cast<void*>(m))) {
        set_vis(reinterpret_cast<void*>(m), false);
        g_hidden_2d_huds[i] = m;
      }
    }
  } else {
    for (int i = 0; i < kHudLayerCount; ++i) {
      const uintptr_t m = g_hidden_2d_huds[i];
      if (m && Readable(m, 4) && Rd(m) == kMovieRootVt) set_vis(reinterpret_cast<void*>(m), true);
      g_hidden_2d_huds[i] = 0;
    }
  }
}

void SyncCameraOnlyHud() {
  const bool want_hide = g_st.active && g_st.input_mode == freecam::kInputCamera;
  if (want_hide && !g_hud_suppressed) {
    if (Readable(kHudPowerbar, 1) && Readable(kHudInfobar, 1)) {
      volatile uint8_t* pb = reinterpret_cast<volatile uint8_t*>(kHudPowerbar);
      volatile uint8_t* ib = reinterpret_cast<volatile uint8_t*>(kHudInfobar);
      if (*pb <= 1 && *ib <= 1) {
        g_saved_powerbar = *pb;
        g_saved_infobar = *ib;
        *pb = 0;
        *ib = 0;
        g_hud_suppressed = true;
      }
    }
  } else if (!want_hide && g_hud_suppressed) {
    if (Readable(kHudPowerbar, 1) && Readable(kHudInfobar, 1)) {
      *reinterpret_cast<volatile uint8_t*>(kHudPowerbar) = g_saved_powerbar;
      *reinterpret_cast<volatile uint8_t*>(kHudInfobar) = g_saved_infobar;
    }
    g_hud_suppressed = false;
  } else if (want_hide && g_hud_suppressed) {
    if (Readable(kHudPowerbar, 1) && Readable(kHudInfobar, 1)) {
      *reinterpret_cast<volatile uint8_t*>(kHudPowerbar) = 0;
      *reinterpret_cast<volatile uint8_t*>(kHudInfobar) = 0;
    }
  }
}

void PublishAtomicFlags(bool mp) {
  SyncCameraOnlyHud();
  SyncLetterbox();
  const bool on = g_st.active && !ss_menu_open();
  InterlockedExchange(&g_active_flag, g_st.active ? 1 : 0);
  InterlockedExchange(&g_capturing_flag, (on && g_st.input_mode == freecam::kInputCamera) ? 1 : 0);
  InterlockedExchange(&g_capturing_mouse_flag, (on && g_st.input_mode != freecam::kInputCarLocked) ? 1 : 0);
  InterlockedExchange(&g_mode_flag, g_st.input_mode);
  InterlockedExchange(&g_paused_flag, g_st.EffectivePaused(mp) ? 1 : 0);
  const float ts = g_st.EffectiveTimeScale(mp);
  LONG bits = 0;
  memcpy(&bits, &ts, 4);
  InterlockedExchange(&g_timescale_bits, bits);
}

RaceCamUpdateFn g_chase_orig = nullptr;
RaceCamUpdateFn g_bumper_orig = nullptr;
CamModeNextFn g_player_mode_orig = nullptr;
CamModeNextFn g_takedown_mode_orig = nullptr;
CamModeNextFn g_rubberneck_mode_orig = nullptr;
bool g_race_cams_hooked = false;
bool g_cam_modes_hooked = false;
bool g_race_cam_ran_this_step = false;
uintptr_t g_owner_cam_self = 0;  // in split-screen, bind freecam to player 1's camera instance only

struct SavedCamState {
  uintptr_t ptr = 0;
  uint8_t bytes[kStateSize] = {};
  bool valid = false;
};
SavedCamState g_saved_chase, g_saved_bumper, g_saved_other;

bool IsCamStateSane(uintptr_t st_va) {
  float f[12];
  memcpy(f, reinterpret_cast<const void*>(st_va + 0x04), sizeof f);
  for (float v : f)
    if (!std::isfinite(v)) return false;
  // Forward vector at +0x34 (f[9..11]) must be non-zero.
  const float fwd_sq = f[9] * f[9] + f[10] * f[10] + f[11] * f[11];
  return fwd_sq > 0.01f;
}

// The race camera's FOV when freecam started: the speed-dependent widening is left out while freecam runs.
float g_base_fov1 = 0.0f, g_base_fov2 = 0.0f;
bool g_have_base_fov = false;

void CaptureBaseFov(uintptr_t st_va) {
  float f1 = 0.0f, f2 = 0.0f;
  memcpy(&f1, reinterpret_cast<const void*>(st_va + 0x44), 4);
  memcpy(&f2, reinterpret_cast<const void*>(st_va + 0x48), 4);
  g_have_base_fov = f1 > 0.01f && f1 < 3.10f && f2 > 0.01f && f2 < 3.10f;
  g_base_fov1 = f1;
  g_base_fov2 = f2;
  if (g_have_base_fov)
    ss_log("[freecam] base FOV frozen at %.1f deg (speed widening off)", f1 * freecam::kRadToDeg);
}

float ScaleFovRadians(float fov_rad, float scale) {
  if (!(fov_rad > 0.01f && fov_rad < 3.10f) || std::fabs(scale - 1.0f) <= 1e-4f) return fov_rad;
  const float v = 2.0f * std::atan(std::tan(fov_rad * 0.5f) * scale);
  return freecam::Clamp(v, 5.0f * freecam::kDegToRad, 165.0f * freecam::kDegToRad);
}

void WriteCameraStateStruct(uintptr_t st_va) {
  const freecam::Basis b = freecam::BuildBasis(g_st.yaw, g_st.pitch, g_st.roll);
  const freecam::Vec3 left = b.right * -1.0f;
  memcpy(reinterpret_cast<void*>(st_va + 0x04), &g_st.pos, 12);
  memcpy(reinterpret_cast<void*>(st_va + 0x14), &left, 12);
  memcpy(reinterpret_cast<void*>(st_va + 0x24), &b.up, 12);
  memcpy(reinterpret_cast<void*>(st_va + 0x34), &b.forward, 12);

  if (g_have_base_fov) {
    const float f1 = ScaleFovRadians(g_base_fov1, g_st.fov_scale);
    const float f2 = ScaleFovRadians(g_base_fov2, g_st.fov_scale);
    memcpy(reinterpret_cast<void*>(st_va + 0x44), &f1, 4);
    memcpy(reinterpret_cast<void*>(st_va + 0x48), &f2, 4);
  } else if (std::fabs(g_st.fov_scale - 1.0f) > 1e-4f) {
    float f1 = 0.0f, f2 = 0.0f;
    memcpy(&f1, reinterpret_cast<const void*>(st_va + 0x44), 4);
    memcpy(&f2, reinterpret_cast<const void*>(st_va + 0x48), 4);
    f1 = ScaleFovRadians(f1, g_st.fov_scale);
    f2 = ScaleFovRadians(f2, g_st.fov_scale);
    memcpy(reinterpret_cast<void*>(st_va + 0x44), &f1, 4);
    memcpy(reinterpret_cast<void*>(st_va + 0x48), &f2, 4);
  }

  // Set native near-plane override inside cGameCameraState BEFORE 0x4B8DD0 runs, so static sectors,
  // dynamic cars, and deferred sun shadows all share the exact same depth range (0.20 m for close-ups).
  *reinterpret_cast<volatile uint8_t*>(st_va + 0x60) = 1;
  const float near_z = 0.20f;
  memcpy(reinterpret_cast<void*>(st_va + 0x64), &near_z, 4);
}

void HandleRaceCamUpdate(void* self, void* arg, RaceCamUpdateFn orig, SavedCamState& saved) {
  const uintptr_t self_va = reinterpret_cast<uintptr_t>(self);
  const uintptr_t st_before = Readable(self_va + 4, 4) ? Rd(self_va + 4) : 0;
  if (saved.valid && st_before && st_before == saved.ptr && Readable(st_before, kStateSize)) {
    memcpy(reinterpret_cast<void*>(st_before), saved.bytes, kStateSize);
    saved.valid = false;
  }

  // In split-screen, player 2's camera runs orig() with dt ~ 1.6e-7 while world pause is active, which makes
  // cChaseCamera::Update produce a NaN/degenerate view matrix (solid blue clear color on the second viewport).
  // Snapshot P2's last valid state before orig() and hold it frozen while paused.
  const bool is_other_cam = g_active_flag && g_owner_cam_self != 0 && self_va != g_owner_cam_self;
  if (is_other_cam && g_paused_flag && st_before && Readable(st_before, kStateSize)) {
    if (g_saved_other.valid && st_before == g_saved_other.ptr) {
      memcpy(reinterpret_cast<void*>(st_before), g_saved_other.bytes, kStateSize);
    } else if (IsCamStateSane(st_before)) {
      memcpy(g_saved_other.bytes, reinterpret_cast<const void*>(st_before), kStateSize);
      g_saved_other.ptr = st_before;
      g_saved_other.valid = true;
    }
  }

  orig(self, arg);

  if (!g_cs_init || !(g_active_flag || g_want_enter || g_want_exit)) return;

  EnterCriticalSection(&g_cs);
  const uintptr_t st = Readable(self_va + 4, 4) ? Rd(self_va + 4) : 0;
  if (g_want_exit) {
    g_want_exit = false;
    g_st.Exit();
    g_have_base_fov = false;
    g_owner_cam_self = 0;
    g_saved_other.valid = false;
    ss_log("[freecam] exited");
    PublishAtomicFlags(IsMultiplayer());
  }
  if (g_want_enter && st && Readable(st, kStateSize)) {
    g_want_enter = false;
    g_owner_cam_self = self_va;
    g_saved_other.valid = false;
    freecam::Vec3 p, left, up, fwd;
    memcpy(&p, reinterpret_cast<const void*>(st + 0x04), 12);
    memcpy(&left, reinterpret_cast<const void*>(st + 0x14), 12);
    memcpy(&up, reinterpret_cast<const void*>(st + 0x24), 12);
    memcpy(&fwd, reinterpret_cast<const void*>(st + 0x34), 12);
    g_st.EnterFromBasis(p, left * -1.0f, up, fwd);
    CaptureBaseFov(st);
    g_last_qpc.QuadPart = 0;
    ss_log("[freecam] entered (race cam) at (%.1f, %.1f, %.1f) yaw=%.1f deg pitch=%.1f deg roll=%.1f deg",
           g_st.pos.x, g_st.pos.y, g_st.pos.z, g_st.yaw * freecam::kRadToDeg, g_st.pitch * freecam::kRadToDeg,
           g_st.roll * freecam::kRadToDeg);
    PublishAtomicFlags(IsMultiplayer());
  }
  if (g_st.active && st && Readable(st, kStateSize)) {
    if (g_owner_cam_self == 0) g_owner_cam_self = self_va;
    if (self_va == g_owner_cam_self) {
      memcpy(saved.bytes, reinterpret_cast<const void*>(st), kStateSize);
      saved.ptr = st;
      saved.valid = true;
      WriteCameraStateStruct(st);
      g_race_cam_ran_this_step = true;
    } else if (g_paused_flag) {
      if (g_saved_other.valid && st == g_saved_other.ptr) {
        memcpy(reinterpret_cast<void*>(st), g_saved_other.bytes, kStateSize);
      }
    } else if (IsCamStateSane(st)) {
      memcpy(g_saved_other.bytes, reinterpret_cast<const void*>(st), kStateSize);
      g_saved_other.ptr = st;
      g_saved_other.valid = true;
    }
  }
  LeaveCriticalSection(&g_cs);
}

void __attribute__((thiscall, force_align_arg_pointer)) ChaseUpdateHook(void* self, void* arg) {
  HandleRaceCamUpdate(self, arg, g_chase_orig, g_saved_chase);
}

void __attribute__((thiscall, force_align_arg_pointer)) BumperUpdateHook(void* self, void* arg) {
  HandleRaceCamUpdate(self, arg, g_bumper_orig, g_saved_bumper);
}

int __attribute__((thiscall, force_align_arg_pointer)) PlayerModeNextHook(void* self, void* ctx) {
  const int next = g_player_mode_orig(self, ctx);
  // While freecam is active, suppress opponent takedown cutaways (5 = cTakeDownCameraMode) and
  // Power Play rubberneck cameras (8 = cRubberNeckCameraMode) without affecting post-race or own crash respot.
  if (g_active_flag && (next == 5 || next == 8)) return 0;
  return next;
}

int __attribute__((thiscall, force_align_arg_pointer)) TakedownModeNextHook(void* self, void* ctx) {
  // If a takedown cutaway was already playing when freecam was toggled on, exit it cleanly on the next tick.
  if (g_active_flag || g_want_enter) return 0;
  return g_takedown_mode_orig(self, ctx);
}

int __attribute__((thiscall, force_align_arg_pointer)) RubberNeckModeNextHook(void* self, void* ctx) {
  // If a rubberneck cutaway was already playing when freecam was toggled on, exit it cleanly on the next tick.
  if (g_active_flag || g_want_enter) return 0;
  return g_rubberneck_mode_orig(self, ctx);
}

void EnsureRaceCamHooks() {
  if (!g_race_cams_hooked && Readable(kChaseSlot5, 4) && Readable(kBumperSlot5, 4)) {
    const uint32_t c = Rd(kChaseSlot5), b = Rd(kBumperSlot5);
    if (c == kChaseUpdateFn && b == kBumperUpdateFn) {
      g_chase_orig = reinterpret_cast<RaceCamUpdateFn>(c);
      g_bumper_orig = reinterpret_cast<RaceCamUpdateFn>(b);
      const bool ok_c = ss_write_word(reinterpret_cast<void*>(kChaseSlot5), reinterpret_cast<uintptr_t>(&ChaseUpdateHook));
      const bool ok_b = ss_write_word(reinterpret_cast<void*>(kBumperSlot5), reinterpret_cast<uintptr_t>(&BumperUpdateHook));
      g_race_cams_hooked = ok_c && ok_b;
      ss_log("[freecam] race camera slots hooked (chase=%d bumper=%d)", ok_c ? 1 : 0, ok_b ? 1 : 0);
    }
  }
  if (!g_cam_modes_hooked && Readable(kPlayerModeSlot4, 4) && Readable(kTakedownModeSlot4, 4) &&
      Readable(kRubberNeckModeSlot4, 4)) {
    const uint32_t pm = Rd(kPlayerModeSlot4), td = Rd(kTakedownModeSlot4), rn = Rd(kRubberNeckModeSlot4);
    if (pm == kPlayerModeNextFn && td == kTakedownModeNextFn && rn == kRubberNeckModeNextFn) {
      g_player_mode_orig = reinterpret_cast<CamModeNextFn>(pm);
      g_takedown_mode_orig = reinterpret_cast<CamModeNextFn>(td);
      g_rubberneck_mode_orig = reinterpret_cast<CamModeNextFn>(rn);
      const bool ok_p = ss_write_word(reinterpret_cast<void*>(kPlayerModeSlot4), reinterpret_cast<uintptr_t>(&PlayerModeNextHook));
      const bool ok_t = ss_write_word(reinterpret_cast<void*>(kTakedownModeSlot4), reinterpret_cast<uintptr_t>(&TakedownModeNextHook));
      const bool ok_r = ss_write_word(reinterpret_cast<void*>(kRubberNeckModeSlot4), reinterpret_cast<uintptr_t>(&RubberNeckModeNextHook));
      g_cam_modes_hooked = ok_p && ok_t && ok_r;
      ss_log("[freecam] camera mode slots hooked (player=%d takedown=%d rubberneck=%d)", ok_p ? 1 : 0, ok_t ? 1 : 0,
             ok_r ? 1 : 0);
    }
  }
}

// Fallback for non-race cameras (intro flyover, crash/takedown Tripod cameras, finish): [[ctrl + 0x14] + 0x2C] + 0x43C.
uintptr_t LiveDirectorState(uintptr_t ctrl) {
  if (!ctrl || !Readable(ctrl, 0x18) || Rd(ctrl) != kControllerVt) return 0;
  const uintptr_t race = Rd(ctrl + 0x14);
  if (!race || !Readable(race + 0x30, 4)) return 0;
  const uintptr_t buf = Rd(race + 0x2C);
  if (buf < 0x100000 || (buf & 3) != 0 || !Readable(buf + kDirectorStateOff, kStateSize)) return 0;
  return buf + kDirectorStateOff;
}

bool WriteDirectorFallback(uintptr_t ctrl) {
  if (!g_st.active) return false;
  const uintptr_t st = LiveDirectorState(ctrl);
  if (!st) return false;
  WriteCameraStateStruct(st);
  if (Readable(ctrl + kCtrlCachedCamPos, 12))
    memcpy(reinterpret_cast<void*>(ctrl + kCtrlCachedCamPos), &g_st.pos, 12);
  return true;
}

// ------------------------------------------------------------------------------------------- window / mouse wheel

HWND g_hwnd = nullptr;
WNDPROC g_orig_wndproc = nullptr;
bool g_wnd_unicode = false;
bool g_mouse_locked = false;
bool g_cursor_hidden = false;

void SetCursorHidden(bool hide) {
  if (hide == g_cursor_hidden) return;
  ShowCursor(hide ? FALSE : TRUE);
  g_cursor_hidden = hide;
}

LRESULT CALLBACK FreecamWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_SYSKEYDOWN && wp == VK_F4) {
    PostMessageA(hwnd, WM_CLOSE, 0, 0);
    return 0;
  }
  if (msg == WM_MOUSEWHEEL && g_capturing_mouse_flag) {
    const short delta = GET_WHEEL_DELTA_WPARAM(wp);
    InterlockedExchangeAdd(&g_wheel_accum, delta);
    return 0;
  }
  return g_wnd_unicode ? CallWindowProcW(g_orig_wndproc, hwnd, msg, wp, lp)
                       : CallWindowProcA(g_orig_wndproc, hwnd, msg, wp, lp);
}

void EnsureWndProc(HWND hwnd) {
  if (!hwnd || hwnd == g_hwnd) return;
  const LONG_PTR cur = IsWindowUnicode(hwnd) ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC) : GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
  if (cur == reinterpret_cast<LONG_PTR>(FreecamWndProc)) {
    g_hwnd = hwnd;
    return;
  }
  g_hwnd = hwnd;
  g_wnd_unicode = IsWindowUnicode(hwnd) != FALSE;
  g_orig_wndproc = reinterpret_cast<WNDPROC>(
      g_wnd_unicode ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(FreecamWndProc))
                    : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(FreecamWndProc)));
}

HWND GameWindow() {
  HWND fg = GetForegroundWindow();
  if (!fg) return nullptr;
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  return pid == GetCurrentProcessId() ? fg : nullptr;
}

// ------------------------------------------------------------------------------------------- input polling

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

struct EdgeKey {
  int vk;
  bool prev = false;
  bool Pressed(bool allow) {
    const bool cur = KeyDown(vk);
    const bool edge = allow && cur && !prev;
    prev = cur;
    return edge;
  }
};

EdgeKey g_k_toggle{VK_F9};
EdgeKey g_k_esc{VK_ESCAPE};
EdgeKey g_k_pause{'P'};
EdgeKey g_k_smooth{'M'};
EdgeKey g_k_input{VK_TAB};
EdgeKey g_k_hints{'H'};
EdgeKey g_k_reset{'R'};
EdgeKey g_k_slower{VK_OEM_4};  // '['
EdgeKey g_k_faster{VK_OEM_6};  // ']'

void PollInputAndUpdate(HWND hwnd) {
  const bool in_race = (ss_game_state == 5);
  const bool menu_open = ss_menu_open();
  const bool fg = (hwnd != nullptr);

  // Release Esc latch once the key is physically let go.
  if (g_esc_latch && !KeyDown(VK_ESCAPE)) InterlockedExchange(&g_esc_latch, 0);

  // Auto-exit freecam when leaving the race (back to menus/loading).
  if (!in_race) {
    g_saved_chase.valid = false;
    g_saved_bumper.valid = false;
    g_saved_other.valid = false;
    g_owner_cam_self = 0;
    if (g_st.active) {
      g_st.Exit();
      g_want_enter = false;
      g_want_exit = false;
      g_have_base_fov = false;
      g_mouse_locked = false;
      SetCursorHidden(false);
      ss_log("[freecam] exited (left race)");
    }
    PublishAtomicFlags(false);
    return;
  }

  const bool allow_hotkeys = fg && !menu_open;
  const bool esc_edge = g_k_esc.Pressed(allow_hotkeys);
  if (g_k_toggle.Pressed(allow_hotkeys)) {
    if (!g_st.active) {
      if (CheckCamCode()) {
        EnsureRaceCamHooks();
        g_want_enter = true;
        g_want_exit = false;
        EnsureWndProc(hwnd);
      }
    } else {
      g_want_exit = true;
      g_want_enter = false;
    }
  } else if (g_st.active && esc_edge) {
    // Esc closes freecam (just like F1 menu), keeping VK_ESCAPE latched until released so PauseMenu does not open.
    InterlockedExchange(&g_esc_latch, 1);
    g_want_exit = true;
    g_want_enter = false;
  }

  if (!g_st.active) {
    g_mouse_locked = false;
    SetCursorHidden(false);
    PublishAtomicFlags(false);
    return;
  }

  const bool mp = IsMultiplayer();

  // Hotkeys active whenever freecam is on and F1 menu is closed.
  if (g_k_hints.Pressed(allow_hotkeys)) g_st.show_hints = !g_st.show_hints;
  if (g_k_input.Pressed(allow_hotkeys)) {
    g_st.CycleInputMode();
    if (g_st.input_mode == freecam::kInputCarLocked) {
      g_mouse_locked = false;
      SetCursorHidden(false);
    }
    ss_log("[freecam] input mode -> %s", freecam::InputModeLabel(g_st.input_mode));
  }
  if (g_k_pause.Pressed(allow_hotkeys)) {
    g_st.TogglePause(mp);
    ss_log("[freecam] pause -> %s%s", g_st.paused ? "ON" : "OFF", mp ? " (blocked in MP)" : "");
  }
  if (g_k_slower.Pressed(allow_hotkeys)) {
    g_st.StepTimeScale(+1, mp);
    ss_log("[freecam] time scale -> %s%s", freecam::kTimeSteps[g_st.time_step].label, mp ? " (blocked in MP)" : "");
  }
  if (g_k_faster.Pressed(allow_hotkeys)) {
    g_st.StepTimeScale(-1, mp);
    ss_log("[freecam] time scale -> %s%s", freecam::kTimeSteps[g_st.time_step].label, mp ? " (blocked in MP)" : "");
  }

  const bool cam_active = allow_hotkeys && (g_st.input_mode != freecam::kInputCarLocked);
  if (g_k_smooth.Pressed(cam_active)) {
    g_st.CycleSmoothMode();
    ss_log("[freecam] smooth -> %s", freecam::SmoothModeLabel(g_st.smooth_mode));
  }
  if (g_k_reset.Pressed(cam_active)) g_st.ResetRollAndFov();

  // Mouse wheel adjusts base speed in both CAMERA and CAR + CAM modes.
  const LONG wheel = InterlockedExchange(&g_wheel_accum, 0);
  if (cam_active && wheel != 0) g_st.AdjustSpeed(static_cast<float>(wheel) / 120.0f);

  // Mouse look (center-locked cursor inside client rect) and flight keys.
  freecam::Input in;
  if (cam_active) {
    RECT rc;
    if (GetClientRect(hwnd, &rc) && rc.right > 20 && rc.bottom > 20) {
      POINT center = {(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
      ClientToScreen(hwnd, &center);
      POINT cur;
      if (GetCursorPos(&cur)) {
        if (g_mouse_locked) {
          constexpr float kMouseSens = 0.0022f;  // rad/px
          in.mouse_dx = static_cast<float>(cur.x - center.x) * kMouseSens;
          in.mouse_dy = static_cast<float>(center.y - cur.y) * kMouseSens;
        }
        SetCursorPos(center.x, center.y);
        g_mouse_locked = true;
        SetCursorHidden(true);
      }
    }

    if (g_st.input_mode == freecam::kInputCamera) {
      if (KeyDown('W')) in.move_fwd += 1.0f;
      if (KeyDown('S')) in.move_fwd -= 1.0f;
      if (KeyDown('D')) in.move_right += 1.0f;
      if (KeyDown('A')) in.move_right -= 1.0f;
      if (KeyDown(VK_SPACE)) in.move_up += 1.0f;
      if (KeyDown('C')) in.move_up -= 1.0f;
      if (KeyDown('Q')) in.roll_dir += 1.0f;
      if (KeyDown('E')) in.roll_dir -= 1.0f;
      if (KeyDown('Z')) in.fov_dir -= 1.0f;  // zoom in (narrower FOV)
      if (KeyDown('X')) in.fov_dir += 1.0f;  // zoom out (wider FOV)
      in.fast = KeyDown(VK_SHIFT);
      in.slow = KeyDown(VK_CONTROL);
    } else {
      // CAR + CAM: mouse buttons + IJKL/O/U/7-0 island (keeps arrows, WASD, A/Z/X/C/Space/Shift/Ctrl free for car).
      if (KeyDown(VK_LBUTTON) || KeyDown('I')) in.move_fwd += 1.0f;
      if (KeyDown(VK_RBUTTON) || KeyDown('K')) in.move_fwd -= 1.0f;
      if (KeyDown('L')) in.move_right += 1.0f;
      if (KeyDown('J')) in.move_right -= 1.0f;
      if (KeyDown('O')) in.move_up += 1.0f;
      if (KeyDown('U')) in.move_up -= 1.0f;
      if (KeyDown('7')) in.roll_dir += 1.0f;
      if (KeyDown('9')) in.roll_dir -= 1.0f;
      if (KeyDown('8')) in.fov_dir -= 1.0f;  // zoom in
      if (KeyDown('0')) in.fov_dir += 1.0f;  // zoom out
    }
  } else {
    g_mouse_locked = false;
    SetCursorHidden(false);
  }

  const float dt = RealDt();
  g_st.Update(in, dt);
  PublishAtomicFlags(mp);
}

// ------------------------------------------------------------------------------------------- F1-style side hints overlay

using CreateFontFn = HRESULT(WINAPI*)(IDirect3DDevice9*, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD,
                                      LPCSTR, ID3DXFont**);
using CreateSpriteFn = HRESULT(WINAPI*)(IDirect3DDevice9*, ID3DXSprite**);
CreateFontFn g_create_font = nullptr;
CreateSpriteFn g_create_sprite = nullptr;
bool g_d3dx_tried = false;

struct HintsGfx {
  IDirect3DDevice9* dev = nullptr;
  int h = 0;
  ID3DXFont* title = nullptr;
  ID3DXFont* body = nullptr;
  ID3DXFont* small = nullptr;
  ID3DXSprite* sprite = nullptr;
  IDirect3DStateBlock9* sb = nullptr;
};
HintsGfx g_gfx;

void ReleaseHintsGfx() {
  if (g_gfx.title) g_gfx.title->Release();
  if (g_gfx.body) g_gfx.body->Release();
  if (g_gfx.small) g_gfx.small->Release();
  if (g_gfx.sprite) g_gfx.sprite->Release();
  if (g_gfx.sb) g_gfx.sb->Release();
  g_gfx = {};
}

bool LoadD3dx() {
  if (g_d3dx_tried) return g_create_font && g_create_sprite;
  g_d3dx_tried = true;
  HMODULE m = GetModuleHandleA("d3dx9_42.dll");
  if (!m) m = LoadLibraryA("d3dx9_42.dll");
  if (!m) m = LoadLibraryA("d3dx9_43.dll");
  if (m) {
    g_create_font = reinterpret_cast<CreateFontFn>(GetProcAddress(m, "D3DXCreateFontA"));
    g_create_sprite = reinterpret_cast<CreateSpriteFn>(GetProcAddress(m, "D3DXCreateSprite"));
  }
  return g_create_font && g_create_sprite;
}

bool EnsureHintsGfx(IDirect3DDevice9* dev, int h) {
  if (g_gfx.dev == dev && g_gfx.h == h && g_gfx.title && g_gfx.body && g_gfx.small && g_gfx.sprite && g_gfx.sb) return true;
  ReleaseHintsGfx();
  if (!LoadD3dx()) return false;
  const float u = h / 720.0f;
  auto mk = [&](int px, UINT weight, ID3DXFont** out) {
    return SUCCEEDED(g_create_font(dev, static_cast<INT>(px * u + 0.5f), 0, weight, 1, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Arial", out));
  };
  if (!mk(17, FW_BOLD, &g_gfx.title) || !mk(13, FW_BOLD, &g_gfx.body) || !mk(12, FW_NORMAL, &g_gfx.small) ||
      FAILED(g_create_sprite(dev, &g_gfx.sprite)) || FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_gfx.sb))) {
    ReleaseHintsGfx();
    return false;
  }
  g_gfx.dev = dev;
  g_gfx.h = h;
  return true;
}

struct Vtx {
  float x, y, z, rhw;
  DWORD color;
};

constexpr DWORD kBg = 0xD8141619;
constexpr DWORD kOrange = 0xFFFF8C1A;
constexpr DWORD kWhite = 0xFFFFFFFF;
constexpr DWORD kGrey = 0xFFB0B4B8;
constexpr DWORD kDim = 0xFF70757A;
constexpr DWORD kDiv = 0x38FFFFFF;
constexpr DWORD kShadow = 0xC0000000;

void PushQuad(std::vector<Vtx>& q, float x, float y, float w, float h, DWORD c) {
  const float x0 = x - 0.5f, y0 = y - 0.5f, x1 = x0 + w, y1 = y0 + h;
  const Vtx v[6] = {
      {x0, y0, 0, 1, c}, {x1, y0, 0, 1, c}, {x1, y1, 0, 1, c},
      {x0, y0, 0, 1, c}, {x1, y1, 0, 1, c}, {x0, y1, 0, 1, c},
  };
  q.insert(q.end(), v, v + 6);
}

void DrawStr(ID3DXFont* f, const char* s, float x, float y, float w, float h, DWORD fmt, DWORD c) {
  RECT rs = {static_cast<LONG>(x + 1), static_cast<LONG>(y + 1), static_cast<LONG>(x + w + 1), static_cast<LONG>(y + h + 1)};
  f->DrawTextA(g_gfx.sprite, s, -1, &rs, fmt, kShadow);
  RECT r = {static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(x + w), static_cast<LONG>(y + h)};
  f->DrawTextA(g_gfx.sprite, s, -1, &r, fmt, c);
}

void DrawHints(IDirect3DDevice9* dev, bool mp) {
  if (!g_st.active || !g_st.show_hints || ss_menu_open()) return;
  if (dev->TestCooperativeLevel() != D3D_OK) return;

  IDirect3DSurface9* bb = nullptr;
  if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
  D3DSURFACE_DESC d;
  bb->GetDesc(&d);
  const int W = static_cast<int>(d.Width), H = static_cast<int>(d.Height);
  if (W < 320 || H < 200 || !EnsureHintsGfx(dev, H)) {
    bb->Release();
    return;
  }

  const float u = H / 720.0f;
  const float pad = 12.0f * u;
  const float pw = 268.0f * u;
  const float px = 18.0f * u;
  const float py = 18.0f * u;
  const float row_h = 17.5f * u;
  const float header_h = 26.0f * u;
  const float status_h = 54.0f * u;

  struct Row {
    const char* key;
    const char* desc;
    bool mp_lock = false;
  };
  std::vector<Row> rows;
  rows.reserve(16);
  rows.push_back({"F9 / ESC", "EXIT FREECAM"});
  if (g_st.input_mode == freecam::kInputCamera) {
    rows.push_back({"WASD", "MOVE"});
    rows.push_back({"SPACE / C", "UP / DOWN"});
    rows.push_back({"MOUSE", "LOOK"});
    rows.push_back({"WHEEL", "FLIGHT SPEED"});
    rows.push_back({"SHIFT / CTRL", "FAST / SLOW"});
    rows.push_back({"Q / E", "ROLL (TILT)"});
    rows.push_back({"Z / X", "ZOOM (FOV)"});
    rows.push_back({"R", "RESET TILT & FOV"});
    rows.push_back({"M", "SMOOTH MODE"});
  } else if (g_st.input_mode == freecam::kInputCarAndCam) {
    rows.push_back({"LMB / RMB", "FLY FWD / BACK"});
    rows.push_back({"IJKL", "MOVE"});
    rows.push_back({"O / U", "UP / DOWN"});
    rows.push_back({"MOUSE / WHEEL", "LOOK / SPEED"});
    rows.push_back({"7 / 9", "ROLL (TILT)"});
    rows.push_back({"8 / 0", "ZOOM (FOV)"});
    rows.push_back({"R", "RESET TILT & FOV"});
    rows.push_back({"M", "SMOOTH MODE"});
  } else {
    rows.push_back({"TRIPOD", "CAMERA LOCKED"});
  }
  rows.push_back({"P", mp ? "PAUSE (MP LOCKED)" : "PAUSE WORLD", true});
  rows.push_back({"[ / ]", mp ? "SLOW-MO (MP LOCKED)" : "TIME SCALE", true});
  rows.push_back({"TAB", "CYCLE INPUT MODE"});
  rows.push_back({"H", "HIDE HINTS"});
  const int nrows = static_cast<int>(rows.size());
  const float ph = pad + header_h + status_h + 10.0f * u + nrows * row_h + pad;

  std::vector<Vtx> quads;
  quads.reserve(24);
  PushQuad(quads, px, py, pw, ph, kBg);
  PushQuad(quads, px, py, pw, 3.0f * u, kOrange);  // F1-style orange top accent bar
  PushQuad(quads, px + pad, py + pad + header_h + status_h, pw - 2.0f * pad, 1.0f, kDiv);

  InterlockedIncrement(&ss_own_drawing);
  g_gfx.sb->Capture();
  IDirect3DSurface9* old_rt = nullptr;
  IDirect3DSurface9* old_ds = nullptr;
  dev->GetRenderTarget(0, &old_rt);
  dev->GetDepthStencilSurface(&old_ds);
  dev->SetRenderTarget(0, bb);  // also sets the viewport to the whole back buffer
  dev->SetDepthStencilSurface(nullptr);

  if (SUCCEEDED(dev->BeginScene())) {
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->SetTexture(0, nullptr);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(quads.size() / 3), quads.data(), sizeof(Vtx));

    if (SUCCEEDED(g_gfx.sprite->Begin(D3DXSPRITE_ALPHABLEND))) {
      float y = py + pad;
      DrawStr(g_gfx.title, "FREECAM", px + pad, y, pw - 2.0f * pad, header_h, DT_LEFT | DT_VCENTER, kWhite);
      DrawStr(g_gfx.small, mp ? "MULTIPLAYER" : "PHOTO MODE", px + pad, y, pw - 2.0f * pad, header_h, DT_RIGHT | DT_VCENTER,
              kOrange);
      y += header_h;

      char line1[96], line2[96], line3[96];
      if (mp) {
        snprintf(line1, sizeof line1, "TIME: LIVE (MP)");
      } else if (g_st.paused) {
        snprintf(line1, sizeof line1, "TIME: PAUSED (%s)", freecam::kTimeSteps[g_st.time_step].label);
      } else if (g_st.time_step > 0) {
        snprintf(line1, sizeof line1, "TIME: %s", freecam::kTimeSteps[g_st.time_step].label);
      } else {
        snprintf(line1, sizeof line1, "TIME: LIVE (1x)");
      }
      snprintf(line2, sizeof line2, "SMOOTH: %s  |  %s", freecam::SmoothModeLabel(g_st.smooth_mode),
               freecam::InputModeLabel(g_st.input_mode));
      int roll_deg = static_cast<int>(std::lround(g_st.roll * freecam::kRadToDeg));
      if (roll_deg == 0) roll_deg = 0;
      snprintf(line3, sizeof line3, "SPD %.0f  FOV %.0f%%  ROLL %d\xB0", g_st.speed, g_st.fov_scale * 100.0f,
               roll_deg);

      const DWORD time_col = (!mp && (g_st.paused || g_st.time_step > 0)) ? kOrange : kGrey;
      DrawStr(g_gfx.body, line1, px + pad, y, pw - 2.0f * pad, 17.0f * u, DT_LEFT | DT_VCENTER, time_col);
      DrawStr(g_gfx.body, line2, px + pad, y + 17.0f * u, pw - 2.0f * pad, 17.0f * u, DT_LEFT | DT_VCENTER,
              g_st.smooth_mode != freecam::kSmoothOff ? kOrange : kGrey);
      DrawStr(g_gfx.small, line3, px + pad, y + 34.0f * u, pw - 2.0f * pad, 17.0f * u, DT_LEFT | DT_VCENTER, kWhite);

      y = py + pad + header_h + status_h + 7.0f * u;
      const float key_w = 96.0f * u;
      for (int i = 0; i < nrows; ++i) {
        const bool locked = mp && rows[i].mp_lock;
        DrawStr(g_gfx.body, rows[i].key, px + pad, y, key_w, row_h, DT_LEFT | DT_VCENTER, locked ? kDim : kOrange);
        DrawStr(g_gfx.small, rows[i].desc, px + pad + key_w, y, pw - 2.0f * pad - key_w, row_h, DT_LEFT | DT_VCENTER,
                locked ? kDim : kGrey);
        y += row_h;
      }
      g_gfx.sprite->End();
    }

    dev->EndScene();
  }
  dev->SetRenderTarget(0, old_rt);
  dev->SetDepthStencilSurface(old_ds);
  if (old_rt) old_rt->Release();
  if (old_ds) old_ds->Release();
  bb->Release();
  g_gfx.sb->Apply();
  InterlockedDecrement(&ss_own_drawing);
}

}  // namespace

void ss_freecam_start() {
  if (!g_cs_init) {
    InitializeCriticalSection(&g_cs);
    g_cs_init = true;
  }
}

void ss_freecam_after_update() {
  if (!g_cs_init) return;
  EnterCriticalSection(&g_cs);

  if (g_want_exit) {
    g_want_exit = false;
    g_st.Exit();
    g_have_base_fov = false;
    g_owner_cam_self = 0;
    g_saved_other.valid = false;
    ss_log("[freecam] exited");
    PublishAtomicFlags(IsMultiplayer());
    Sync2dHudMovie();
    LeaveCriticalSection(&g_cs);
    return;
  }

  // Fallback entry when neither cChaseCamera nor cBumperCamera ran this frame (e.g., intro flyover or crash camera).
  if (g_want_enter) {
    g_want_enter = false;
    const uintptr_t ctrl = Rd(kController);
    const uintptr_t st = LiveDirectorState(ctrl);
    if (st) {
      freecam::Vec3 p, left, up, fwd;
      memcpy(&p, reinterpret_cast<const void*>(st + 0x04), 12);
      memcpy(&left, reinterpret_cast<const void*>(st + 0x14), 12);
      memcpy(&up, reinterpret_cast<const void*>(st + 0x24), 12);
      memcpy(&fwd, reinterpret_cast<const void*>(st + 0x34), 12);
      g_st.EnterFromBasis(p, left * -1.0f, up, fwd);
      CaptureBaseFov(st);
      g_last_qpc.QuadPart = 0;
      WriteDirectorFallback(ctrl);
      ss_log("[freecam] entered (director state) at (%.1f, %.1f, %.1f) yaw=%.1f deg pitch=%.1f deg roll=%.1f deg",
             g_st.pos.x, g_st.pos.y, g_st.pos.z, g_st.yaw * freecam::kRadToDeg, g_st.pitch * freecam::kRadToDeg,
             g_st.roll * freecam::kRadToDeg);
      PublishAtomicFlags(IsMultiplayer());
    }
  }

  Sync2dHudMovie();
  if (g_st.active && !g_race_cam_ran_this_step) g_owner_cam_self = 0;
  g_race_cam_ran_this_step = false;
  LeaveCriticalSection(&g_cs);
}

void ss_freecam_before_update() {
  if (!g_cs_init) return;
  g_race_cam_ran_this_step = false;
  if (!g_active_flag) return;
  EnterCriticalSection(&g_cs);
  SyncLetterbox();
  const uintptr_t ctrl = Rd(kController);
  if (ctrl) WriteDirectorFallback(ctrl);
  LeaveCriticalSection(&g_cs);
}

void ss_freecam_on_camctl() {
  if (!g_cs_init || !g_active_flag) return;
  EnterCriticalSection(&g_cs);
  if (!g_race_cam_ran_this_step) {
    const uintptr_t ctrl = Rd(kController);
    if (ctrl) WriteDirectorFallback(ctrl);
  }
  LeaveCriticalSection(&g_cs);
}

void ss_freecam_present(void* device) {
  if (!g_cs_init || !ss_conf_present()) return;
  EnterCriticalSection(&g_cs);
  PollInputAndUpdate(GameWindow());
  const bool active = g_st.active;
  if (!active && g_gfx.dev) ReleaseHintsGfx();
  if (active && device) DrawHints(static_cast<IDirect3DDevice9*>(device), IsMultiplayer());
  LeaveCriticalSection(&g_cs);
}

void ss_freecam_before_reset() {
  if (!g_cs_init) return;
  EnterCriticalSection(&g_cs);
  ReleaseHintsGfx();
  LeaveCriticalSection(&g_cs);
}

bool ss_freecam_active() { return g_active_flag != 0; }
bool ss_freecam_capturing() { return g_capturing_flag != 0; }
bool ss_freecam_capturing_mouse() { return g_capturing_mouse_flag != 0; }
void ss_freecam_filter_keys(unsigned char* state) {
  if (!state || ss_menu_open()) return;
  if (g_esc_latch) state[VK_ESCAPE] = 0;
  if (!g_active_flag) return;
  // Common freecam hotkeys + Esc (exits freecam without opening PauseMenu) + 'C' (game's Change Camera) are masked.
  static const int kCommon[] = {VK_F9, VK_ESCAPE, VK_TAB, 'H', 'P', 'C', VK_OEM_4, VK_OEM_6};
  for (int vk : kCommon) state[vk] = 0;
  if (g_mode_flag == freecam::kInputCarAndCam) {
    // Mask only the right-side camera island so arrows, WASD, A/Z/X/Space/Shift/Ctrl stay untouched for the car.
    static const int kCamIsland[] = {'I', 'J', 'K', 'L', 'O', 'U', '7', '8', '9', '0', 'M', 'R'};
    for (int vk : kCamIsland) state[vk] = 0;
  }
}
bool ss_freecam_paused() { return g_paused_flag != 0; }
float ss_freecam_timescale() {
  LONG bits = g_timescale_bits;
  float f = 1.0f;
  memcpy(&f, &bits, 4);
  return f;
}
