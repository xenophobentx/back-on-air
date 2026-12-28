// Colour grading presets, custom sliders, and .cube 3D LUT replacement for the game's colour grade pass.
//
//   color_grade       = game | neutral | vivid | cinematic | custom | lut  (game)   SS_COLOR_GRADE
//   color_exposure    = -50..50                                                     (0)      SS_COLOR_EXPOSURE
//   color_contrast    = 50..150                                                     (100)    SS_COLOR_CONTRAST
//   color_highlights  = -50..50                                                     (0)      SS_COLOR_HIGHLIGHTS
//   color_shadows     = -50..50                                                     (0)      SS_COLOR_SHADOWS
//   color_gamma       = 50..150                                                     (100)    SS_COLOR_GAMMA
//   color_saturation  = 50..150                                                     (100)    SS_COLOR_SATURATION
//   color_vibrance    = -50..50                                                     (0)      SS_COLOR_VIBRANCE
//   color_temperature = -50..50                                                     (0)      SS_COLOR_TEMPERATURE
//   color_tint        = -50..50                                                     (0)      SS_COLOR_TINT
//   color_lut         = <path to .cube file>                                        (empty)  SS_COLOR_LUT
//
// How it works (no game code written, no game build-specific VAs beyond kRenderer):
//   The game's colour grade pass binds a pixel shader whose CTAB names `color_cube_color_cube_texture` (a 1024x32
//   unfolded 2D LUT strip of 32 slices of 32x32) and draws a full-screen quad before Scaleform UI. We read that
//   sampler's register index directly from the shader's CTAB in SetPixelShader (works with both the game's shader and
//   deband.cpp's dither variant), and during the grade draw call temporarily swap that sampler slot to our own 1024x32
//   D3DPOOL_MANAGED 2D texture (rebuilt on CPU in <0.2 ms whenever a live menu setting changes), then restore the
//   game's texture immediately after the draw. When color_grade = game, nothing is swapped.
#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "colorgrade_core.h"
#include "menu.h"
#include "ss_shared.h"

namespace {

constexpr uintptr_t kRenderer = 0xD64708;  // renderer; device is renderer+0x578 (as deband.cpp / postfx.cpp)
constexpr uint32_t kRendererDevice = 0x578;
constexpr int kDrawSlot = 81, kDrawIndexedSlot = 82, kDrawUpSlot = 83, kDrawIndexedUpSlot = 84;
constexpr int kSetPixelShaderSlot = 107;
constexpr uint32_t kCtab = 0x42415443;  // 'CTAB'

using SetPixelShaderFn = HRESULT(__stdcall*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using DrawFn = HRESULT(__stdcall*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIndexedFn = HRESULT(__stdcall*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DrawUpFn = HRESULT(__stdcall*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using DrawIndexedUpFn = HRESULT(__stdcall*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT,
                                            const void*, UINT);

SetPixelShaderFn g_set_ps = nullptr;
DrawFn g_draw = nullptr;
DrawIndexedFn g_draw_indexed = nullptr;
DrawUpFn g_draw_up = nullptr;
DrawIndexedUpFn g_draw_indexed_up = nullptr;

IDirect3DDevice9* g_dev = nullptr;
IDirect3DTexture9* g_lut_tex = nullptr;
DWORD g_thread = 0;
int g_cur_cube_slot = -1;
// Only the ~6-10 colour-grade shaders are held permanently; non-grade shaders use a bounded FIFO cache
// with Release() on eviction so track changes never pin thousands of shaders in the 32-bit 2 GB address space.
std::unordered_map<IDirect3DPixelShader9*, int> g_grade_slot;
constexpr size_t kNonGradeCap = 512;
IDirect3DPixelShader9* g_non_grade_ring[kNonGradeCap] = {};
size_t g_non_grade_pos = 0;
std::unordered_map<IDirect3DPixelShader9*, bool> g_non_grade_set;

volatile LONG g_started = 0;
volatile LONG g_hooked = 0;
volatile LONG g_failed = 0;
volatile LONG g_lut_dirty = 1;
volatile LONG g_preset = ss_colorgrade::kGame;
volatile LONG g_exposure = 0;
volatile LONG g_contrast = 100;
volatile LONG g_highlights = 0;
volatile LONG g_shadows = 0;
volatile LONG g_gamma = 100;
volatile LONG g_saturation = 100;
volatile LONG g_vibrance = 0;
volatile LONG g_temperature = 0;
volatile LONG g_tint = 0;
volatile LONG g_logged_swap = 0;

ss_colorgrade::Lut3D g_custom_lut;
bool g_has_custom_lut = false;

std::string Setting(const char* env, const char* key) {
  const char* e = getenv(env);
  return e ? std::string(e) : ss_conf(key);
}

int ParseInt(const std::string& s, int def, int lo, int hi) {
  if (s.empty()) return def;
  char* end = nullptr;
  const long v = strtol(s.c_str(), &end, 10);
  if (end == s.c_str()) return def;
  return static_cast<int>(std::max<long>(lo, std::min<long>(hi, v)));
}

std::wstring Utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return L"";
  std::wstring w(static_cast<size_t>(n), 0);
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
  return w;
}

void LoadCubeFile(const std::string& path_in) {
  if (path_in.empty()) return;
  std::wstring wpath = Utf8ToWide(path_in);
  FILE* f = wpath.empty() ? nullptr : _wfopen(wpath.c_str(), L"rb");
  if (!f && !wpath.empty()) {
    // Also try relative to the game/DLL directory (UTF-16 safe for non-ASCII folders).
    wchar_t exe_dir[MAX_PATH * 2] = {};
    if (GetModuleFileNameW(nullptr, exe_dir, MAX_PATH * 2) > 0) {
      if (wchar_t* sl = wcsrchr(exe_dir, L'\\')) *(sl + 1) = 0;
      std::wstring rel = std::wstring(exe_dir) + wpath;
      f = _wfopen(rel.c_str(), L"rb");
    }
  }
  if (!f) {
    ss_log("[colorgrade] color_lut '%s' could not be opened", path_in.c_str());
    return;
  }
  fseek(f, 0, SEEK_END);
  const long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz > 0 && sz < (16 << 20)) {
    std::string buf(static_cast<size_t>(sz), 0);
    if (fread(&buf[0], 1, buf.size(), f) == buf.size()) {
      if (ss_colorgrade::ParseCubeLut(buf.data(), buf.size(), &g_custom_lut)) {
        g_has_custom_lut = true;
        ss_log("[colorgrade] loaded .cube 3D LUT '%s' (%dx%dx%d)", path_in.c_str(), g_custom_lut.size, g_custom_lut.size,
               g_custom_lut.size);
      } else {
        ss_log("[colorgrade] '%s' is not a valid 3D .cube LUT", path_in.c_str());
      }
    }
  }
  fclose(f);
}

// Inspect a D3D9 pixel shader's CTAB and return the sampler register index of `color_cube_color_cube_texture`, or -1.
int FindCubeSampler(IDirect3DPixelShader9* ps) {
  UINT size = 0;
  if (FAILED(ps->GetFunction(nullptr, &size)) || size < 8 || size >= (1u << 20)) return -1;
  std::vector<uint32_t> code(size / 4);
  if (FAILED(ps->GetFunction(code.data(), &size))) return -1;
  for (size_t i = 1; i < code.size();) {
    const uint32_t op = code[i];
    if (op == 0x0000FFFF) break;
    if ((op & 0xFFFF) != 0xFFFE) break;  // comments come first
    const size_t words = (op >> 16) & 0x7FFF;
    if (words >= 8 && i + 1 + words <= code.size() && code[i + 1] == kCtab) {
      const uint8_t* t = reinterpret_cast<const uint8_t*>(&code[i + 2]);
      const size_t csize = (words - 1) * 4;
      uint32_t count = 0, info = 0;
      memcpy(&count, t + 12, 4);
      memcpy(&info, t + 16, 4);
      for (uint32_t k = 0; k < count && info + (k + 1) * 20 <= csize; ++k) {
        const uint8_t* ci = t + info + k * 20;
        uint32_t name = 0;
        uint16_t reg_set = 0, reg_idx = 0;
        memcpy(&name, ci, 4);
        memcpy(&reg_set, ci + 4, 2);
        memcpy(&reg_idx, ci + 6, 2);
        if (name >= csize || !memchr(t + name, 0, csize - name)) continue;
        const char* s = reinterpret_cast<const char*>(t + name);
        if (!strcmp(s, "color_cube_color_cube_texture") && reg_set == 3 && reg_idx < 16) {
          return static_cast<int>(reg_idx);
        }
      }
      return -1;
    }
    i += 1 + words;
  }
  return -1;
}

bool EnsureLutTex(IDirect3DDevice9* d, IDirect3DBaseTexture9* orig) {
  if (!orig || orig->GetType() != D3DRTYPE_TEXTURE) return false;
  if (!g_lut_tex) {
    D3DSURFACE_DESC sd{};
    if (FAILED(static_cast<IDirect3DTexture9*>(orig)->GetLevelDesc(0, &sd)) || sd.Width != 1024 || sd.Height != 32) {
      return false;
    }
    if (FAILED(d->CreateTexture(1024, 32, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_lut_tex, nullptr)) || !g_lut_tex) {
      return false;
    }
    InterlockedExchange(&g_lut_dirty, 1);
    ss_log("[colorgrade] matched game LUT: 1024x32 (fmt %u)", static_cast<unsigned>(sd.Format));
  }
  if (InterlockedExchange(&g_lut_dirty, 0) == 0) return true;

  ss_colorgrade::Params p;
  p.preset = static_cast<int>(g_preset);
  p.exposure = static_cast<int>(g_exposure);
  p.contrast = static_cast<int>(g_contrast);
  p.highlights = static_cast<int>(g_highlights);
  p.shadows = static_cast<int>(g_shadows);
  p.gamma = static_cast<int>(g_gamma);
  p.saturation = static_cast<int>(g_saturation);
  p.vibrance = static_cast<int>(g_vibrance);
  p.temperature = static_cast<int>(g_temperature);
  p.tint = static_cast<int>(g_tint);

  static uint32_t strip[1024 * 32];
  ss_colorgrade::BuildColorStrip1024x32(p, g_has_custom_lut ? &g_custom_lut : nullptr, strip);

  D3DLOCKED_RECT lr{};
  if (FAILED(g_lut_tex->LockRect(0, &lr, nullptr, 0))) {
    InterlockedExchange(&g_lut_dirty, 1);  // retry next frame (e.g. after lost device)
    return false;
  }
  auto* dst = static_cast<uint8_t*>(lr.pBits);
  for (int y = 0; y < 32; ++y) {
    memcpy(dst + y * lr.Pitch, &strip[y * 1024], 1024 * sizeof(uint32_t));
  }
  g_lut_tex->UnlockRect(0);
  return true;
}

struct ScopedLutSwap {
  IDirect3DDevice9* dev = nullptr;
  DWORD slot = 0;
  IDirect3DBaseTexture9* orig = nullptr;
  bool swapped = false;

  explicit ScopedLutSwap(IDirect3DDevice9* d) {
    if (d != g_dev || g_cur_cube_slot < 0 || g_preset == ss_colorgrade::kGame || ss_own_drawing != 0) return;
    if (GetCurrentThreadId() != g_thread) return;
    slot = static_cast<DWORD>(g_cur_cube_slot);
    d->GetTexture(slot, &orig);
    if (!orig) return;
    if (!EnsureLutTex(d, orig)) {
      orig->Release();
      orig = nullptr;
      return;
    }
    dev = d;
    d->SetTexture(slot, g_lut_tex);
    swapped = true;
    if (InterlockedExchange(&g_logged_swap, 1) == 0) {
      ss_log("[colorgrade] active: swapping color_cube sampler s%lu (preset %s)", static_cast<unsigned long>(slot),
             ss_colorgrade::PresetName(g_preset));
    }
  }

  ~ScopedLutSwap() {
    if (swapped) {
      dev->SetTexture(slot, orig);
      if (orig) orig->Release();
    }
  }
};

HRESULT __attribute__((stdcall, force_align_arg_pointer)) SetPixelShaderHook(IDirect3DDevice9* d, IDirect3DPixelShader9* ps) {
  if (d == g_dev && ss_own_drawing == 0) {
    if (g_preset == ss_colorgrade::kGame) {
      g_cur_cube_slot = -1;
      return g_set_ps(d, ps);
    }
    const DWORD tid = GetCurrentThreadId();
    if (!g_thread) g_thread = tid;
    if (tid == g_thread) {
      if (!ps) {
        g_cur_cube_slot = -1;
      } else {
        auto git = g_grade_slot.find(ps);
        if (git != g_grade_slot.end()) {
          g_cur_cube_slot = git->second;
        } else if (g_non_grade_set.count(ps)) {
          g_cur_cube_slot = -1;
        } else {
          const int slot = FindCubeSampler(ps);
          if (slot >= 0) {
            ps->AddRef();  // held for the ~6-10 grade shaders so pointer identity stays valid
            g_grade_slot.emplace(ps, slot);
          } else {
            if (IDirect3DPixelShader9* old = g_non_grade_ring[g_non_grade_pos]) {
              g_non_grade_set.erase(old);
              old->Release();
            }
            ps->AddRef();
            g_non_grade_ring[g_non_grade_pos] = ps;
            g_non_grade_pos = (g_non_grade_pos + 1) % kNonGradeCap;
            g_non_grade_set.emplace(ps, true);
          }
          g_cur_cube_slot = slot;
        }
      }
    }
  }
  return g_set_ps(d, ps);
}

HRESULT __attribute__((stdcall, force_align_arg_pointer)) DrawHook(IDirect3DDevice9* d, D3DPRIMITIVETYPE pt, UINT start, UINT count) {
  ScopedLutSwap swap(d);
  return g_draw(d, pt, start, count);
}

HRESULT __attribute__((stdcall, force_align_arg_pointer))
DrawIndexedHook(IDirect3DDevice9* d, D3DPRIMITIVETYPE pt, INT base, UINT min_v, UINT num_v, UINT start, UINT count) {
  ScopedLutSwap swap(d);
  return g_draw_indexed(d, pt, base, min_v, num_v, start, count);
}

HRESULT __attribute__((stdcall, force_align_arg_pointer))
DrawUpHook(IDirect3DDevice9* d, D3DPRIMITIVETYPE pt, UINT count, const void* data, UINT stride) {
  ScopedLutSwap swap(d);
  return g_draw_up(d, pt, count, data, stride);
}

HRESULT __attribute__((stdcall, force_align_arg_pointer))
DrawIndexedUpHook(IDirect3DDevice9* d, D3DPRIMITIVETYPE pt, UINT min_v, UINT num_v, UINT count, const void* idx, D3DFORMAT fmt,
                  const void* vtx, UINT stride) {
  ScopedLutSwap swap(d);
  return g_draw_indexed_up(d, pt, min_v, num_v, count, idx, fmt, vtx, stride);
}

bool Readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi;
  if (p < 0x10000 || !VirtualQuery(reinterpret_cast<const void*>(p), &mbi, sizeof mbi)) return false;
  if (mbi.State != MEM_COMMIT || mbi.Protect == 0 || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool HookDevice() {
  if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
    g_failed = 1;
    ss_log("[colorgrade] unexpected image base; colour grading left to the game");
    return true;
  }
  if (!Readable(kRenderer, 4)) return false;
  const uintptr_t r = *reinterpret_cast<const volatile uint32_t*>(kRenderer);
  if (!r || !Readable(r + kRendererDevice, 4)) return false;
  const uintptr_t dev = *reinterpret_cast<const volatile uint32_t*>(r + kRendererDevice);
  if (!dev || !Readable(dev, 4)) return false;
  uint32_t* vt = *reinterpret_cast<uint32_t**>(dev);
  if (!vt || !Readable(reinterpret_cast<uintptr_t>(vt), (kSetPixelShaderSlot + 1) * 4)) return false;
  HMODULE owner = nullptr;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<const char*>(vt[kDrawIndexedSlot]), &owner) ||
      !owner || owner == GetModuleHandleA(nullptr)) {
    g_failed = 1;
    ss_log("[colorgrade] device vtable is not in a d3d9 module; colour grading left to the game");
    return true;
  }

  g_dev = reinterpret_cast<IDirect3DDevice9*>(dev);
  auto hook = [&](int slot, void* fn, auto* out_orig) {
    *out_orig = reinterpret_cast<std::decay_t<decltype(*out_orig)>>(vt[slot]);
    uintptr_t prev = 0;
    const bool ok = ss_write_word(&vt[slot], reinterpret_cast<uintptr_t>(fn), &prev);
    if (ok && prev) *out_orig = reinterpret_cast<std::decay_t<decltype(*out_orig)>>(prev);
    return ok;
  };
  const bool ok = hook(kSetPixelShaderSlot, reinterpret_cast<void*>(&SetPixelShaderHook), &g_set_ps) &&
                  hook(kDrawSlot, reinterpret_cast<void*>(&DrawHook), &g_draw) &&
                  hook(kDrawIndexedSlot, reinterpret_cast<void*>(&DrawIndexedHook), &g_draw_indexed) &&
                  hook(kDrawUpSlot, reinterpret_cast<void*>(&DrawUpHook), &g_draw_up) &&
                  hook(kDrawIndexedUpSlot, reinterpret_cast<void*>(&DrawIndexedUpHook), &g_draw_indexed_up);
  g_hooked = ok ? 1 : 0;
  if (!ok) {
    g_failed = 1;
    g_dev = nullptr;
  }
  ss_log("[colorgrade] device %p, vtable %p: SetPixelShader and Draw hooks %s", reinterpret_cast<void*>(dev), vt,
         ok ? "installed" : "FAILED");
  return true;
}

DWORD WINAPI Worker(LPVOID) {
  Sleep(5000);
  while (!HookDevice()) Sleep(200);
  return 0;
}

// ------------------------------------------------------------------------------------------- live menu

bool Apply(const char* key, const char* value) {
  if (g_failed) return false;
  const std::string v = value ? value : "";
  if (!strcmp(key, "color_grade")) {
    g_preset = ss_colorgrade::ParsePreset(v.c_str());
    InterlockedExchange(&g_lut_dirty, 1);
    ss_log("[colorgrade] from menu: color_grade %s", ss_colorgrade::PresetName(g_preset));
    return true;
  }
  if (!strcmp(key, "color_exposure")) {
    g_exposure = ParseInt(v, 0, -50, 50);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_contrast")) {
    g_contrast = ParseInt(v, 100, 50, 150);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_highlights")) {
    g_highlights = ParseInt(v, 0, -50, 50);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_shadows")) {
    g_shadows = ParseInt(v, 0, -50, 50);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_gamma")) {
    g_gamma = ParseInt(v, 100, 50, 150);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_saturation")) {
    g_saturation = ParseInt(v, 100, 50, 150);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_vibrance")) {
    g_vibrance = ParseInt(v, 0, -50, 50);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_temperature")) {
    g_temperature = ParseInt(v, 0, -50, 50);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  if (!strcmp(key, "color_tint")) {
    g_tint = ParseInt(v, 0, -50, 50);
    InterlockedExchange(&g_lut_dirty, 1);
    return true;
  }
  return false;
}

bool SlidersLocked() { return g_preset != ss_colorgrade::kCustom; }

const char* PresetValText(int field) {
  const int p = static_cast<int>(g_preset);
  if (p == ss_colorgrade::kGame || p == ss_colorgrade::kLutFile) return "--";
  const ss_colorgrade::Params pp = ss_colorgrade::PresetParams(p);
  static char bufs[9][16];
  switch (field) {
    case 0: snprintf(bufs[0], sizeof bufs[0], "%d", pp.exposure); return bufs[0];
    case 1: snprintf(bufs[1], sizeof bufs[1], "%d%%", pp.contrast); return bufs[1];
    case 2: snprintf(bufs[2], sizeof bufs[2], "%d", pp.highlights); return bufs[2];
    case 3: snprintf(bufs[3], sizeof bufs[3], "%d", pp.shadows); return bufs[3];
    case 4: snprintf(bufs[4], sizeof bufs[4], "%d%%", pp.gamma); return bufs[4];
    case 5: snprintf(bufs[5], sizeof bufs[5], "%d%%", pp.saturation); return bufs[5];
    case 6: snprintf(bufs[6], sizeof bufs[6], "%d", pp.vibrance); return bufs[6];
    case 7: snprintf(bufs[7], sizeof bufs[7], "%d", pp.temperature); return bufs[7];
    case 8: snprintf(bufs[8], sizeof bufs[8], "%d", pp.tint); return bufs[8];
    default: return "--";
  }
}
const char* DispExp() { return PresetValText(0); }
const char* DispCon() { return PresetValText(1); }
const char* DispHi()  { return PresetValText(2); }
const char* DispSh()  { return PresetValText(3); }
const char* DispGam() { return PresetValText(4); }
const char* DispSat() { return PresetValText(5); }
const char* DispVib() { return PresetValText(6); }
const char* DispTmp() { return PresetValText(7); }
const char* DispTnt() { return PresetValText(8); }

MenuRow MakeSliderRow(const char* key, const char* label, const char* def, int lo, int hi, int step, const char* unit,
                      const char* (*disp)()) {
  MenuRow r = MenuNumberRow(key, label, MENU_PAGE_COLOR, MENU_LIVE, def, lo, hi, step, unit, Apply);
  r.disabled = SlidersLocked;
  r.display_value = disp;
  return r;
}

MenuRegistrar g_rows[] = {
    MenuRegistrar(MenuChoiceRow("color_grade", "COLOR GRADING", MENU_PAGE_COLOR, MENU_LIVE, "game",
                                {{"game", "GAME"},
                                 {"neutral", "NEUTRAL"},
                                 {"vivid", "VIVID"},
                                 {"cinematic", "CINEMATIC"},
                                 {"custom", "CUSTOM"}},
                                Apply)),
    MenuRegistrar(MakeSliderRow("color_exposure", "EXPOSURE", "0", -50, 50, 5, "", DispExp)),
    MenuRegistrar(MakeSliderRow("color_contrast", "CONTRAST", "100", 50, 150, 5, "%", DispCon)),
    MenuRegistrar(MakeSliderRow("color_highlights", "HIGHLIGHTS", "0", -50, 50, 5, "", DispHi)),
    MenuRegistrar(MakeSliderRow("color_shadows", "SHADOWS", "0", -50, 50, 5, "", DispSh)),
    MenuRegistrar(MakeSliderRow("color_gamma", "GAMMA", "100", 50, 150, 5, "%", DispGam)),
    MenuRegistrar(MakeSliderRow("color_saturation", "SATURATION", "100", 50, 150, 5, "%", DispSat)),
    MenuRegistrar(MakeSliderRow("color_vibrance", "VIBRANCE", "0", -50, 50, 5, "", DispVib)),
    MenuRegistrar(MakeSliderRow("color_temperature", "TEMPERATURE", "0", -50, 50, 5, "", DispTmp)),
    MenuRegistrar(MakeSliderRow("color_tint", "TINT", "0", -50, 50, 5, "", DispTnt)),
};

}  // namespace

void ss_colorgrade_start() {
  if (InterlockedExchange(&g_started, 1)) return;
  if (!ss_conf_present() && !getenv("SS_COLOR_GRADE")) return;
  LoadCubeFile(Setting("SS_COLOR_LUT", "color_lut"));
  if (g_has_custom_lut) {
    ss_menu_register(MenuChoiceRow("color_grade", "COLOR GRADING", MENU_PAGE_COLOR, MENU_LIVE, "game",
                                   {{"game", "GAME"},
                                    {"neutral", "NEUTRAL"},
                                    {"vivid", "VIVID"},
                                    {"cinematic", "CINEMATIC"},
                                    {"custom", "CUSTOM"},
                                    {"lut", "LUT FILE"}},
                                   Apply));
  }
  g_preset = ss_colorgrade::ParsePreset(Setting("SS_COLOR_GRADE", "color_grade").c_str());
  if (g_preset == ss_colorgrade::kLutFile && !g_has_custom_lut) {
    ss_log("[colorgrade] color_grade = lut requested but no valid color_lut loaded; falling back to game");
    g_preset = ss_colorgrade::kGame;
  }
  g_exposure = ParseInt(Setting("SS_COLOR_EXPOSURE", "color_exposure"), 0, -50, 50);
  g_contrast = ParseInt(Setting("SS_COLOR_CONTRAST", "color_contrast"), 100, 50, 150);
  g_highlights = ParseInt(Setting("SS_COLOR_HIGHLIGHTS", "color_highlights"), 0, -50, 50);
  g_shadows = ParseInt(Setting("SS_COLOR_SHADOWS", "color_shadows"), 0, -50, 50);
  g_gamma = ParseInt(Setting("SS_COLOR_GAMMA", "color_gamma"), 100, 50, 150);
  g_saturation = ParseInt(Setting("SS_COLOR_SATURATION", "color_saturation"), 100, 50, 150);
  g_vibrance = ParseInt(Setting("SS_COLOR_VIBRANCE", "color_vibrance"), 0, -50, 50);
  g_temperature = ParseInt(Setting("SS_COLOR_TEMPERATURE", "color_temperature"), 0, -50, 50);
  g_tint = ParseInt(Setting("SS_COLOR_TINT", "color_tint"), 0, -50, 50);
  ss_log("[colorgrade] preset %s (exp %+ld, con %ld%%, hi %+ld, sh %+ld, gam %ld%%, sat %ld%%, vib %+ld, temp %+ld, tint %+ld%s)",
         ss_colorgrade::PresetName(g_preset), g_exposure, g_contrast, g_highlights, g_shadows, g_gamma, g_saturation,
         g_vibrance, g_temperature, g_tint, g_has_custom_lut ? ", .cube loaded" : "");
  CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
}
