// Live filmic tone mapping on the game's float HDR buffer before 8-bit clipping.
//   tonemap = game | aces | agx | agx_punchy   (game)   SS_TONEMAP
//
// How: SetPixelShader (slot 107 of the device's vtable, chained with deband.cpp, shadowsmooth.cpp, lodfade.cpp and
// mblur.cpp via ss_write_word) watches for ps_3_0 tone mapper shaders (SSFilmicToneMapper_Consts / SSToneMapper_Consts).
// When `tonemap = game` (the default), the hook exits immediately with zero work and zero AddRef calls. When set to
// aces, agx or agx_punchy, our HLSL replacement (tonemap_core.h) is compiled off-thread by shadercache.cpp (or loaded
// from disk cache) and bound in place of the game's tone mapper; until compile finishes, the game's shader draws.
// Non-tone-mapper shaders use a bounded 512-entry FIFO cache with Release() on eviction so the 32-bit 2 GB address
// space cannot leak across track changes. Nothing in the game's code or data is written.
#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "menu.h"
#include "shadercache.h"
#include "ss_shared.h"
#include "tonemap_core.h"

namespace {

constexpr uintptr_t kRenderer = 0xD64708;  // renderer; the device is renderer+0x578 (as patch.cpp)
constexpr uint32_t kRendererDevice = 0x578;
constexpr int kCreatePixelShaderSlot = 106, kSetPixelShaderSlot = 107;
constexpr DWORD kOptimise3 = 1u << 15;  // D3DXSHADER_OPTIMIZATION_LEVEL3
constexpr size_t kNonTmCap = 512;

volatile LONG g_mode = tonemap::kGame;
volatile LONG g_started = 0;
IDirect3DDevice9* volatile g_dev = nullptr;
using SetPixelShaderFn = HRESULT(__stdcall*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using CreatePixelShaderFn = HRESULT(__stdcall*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
SetPixelShaderFn g_set_ps = nullptr;
CreatePixelShaderFn g_create_ps = nullptr;
DWORD g_thread = 0;

struct VariantKey {
  int layout_idx = -1;
  int mode = 0;
  bool deband = false;
  bool operator==(const VariantKey& o) const { return layout_idx == o.layout_idx && mode == o.mode && deband == o.deband; }
};

struct Variant {
  VariantKey key;
  std::shared_ptr<SsShaderJob> job;
  IDirect3DPixelShader9* ps = nullptr;
  IDirect3DPixelShader9* first = nullptr;
  bool failed = false;
};

std::vector<tonemap::Layout> g_layouts;
std::vector<Variant> g_variants;
std::unordered_map<IDirect3DPixelShader9*, int> g_tm_progs;  // tone mapper shader -> index in g_layouts (-1 = refused)
std::unordered_map<IDirect3DPixelShader9*, IDirect3DPixelShader9*> g_ours;  // our variant -> input shader

// Bounded FIFO cache of non-tone-mapper shaders so we don't re-read bytecode every draw call or leak refs.
IDirect3DPixelShader9* g_nontm_ring[kNonTmCap] = {};
size_t g_nontm_pos = 0;
std::unordered_set<IDirect3DPixelShader9*> g_nontm_set;

int g_said_layout = 0;

void RememberNonTm(IDirect3DPixelShader9* ps) {
  if (g_nontm_set.count(ps)) return;
  if (IDirect3DPixelShader9* old = g_nontm_ring[g_nontm_pos]) {
    g_nontm_set.erase(old);
    old->Release();
  }
  ps->AddRef();
  g_nontm_ring[g_nontm_pos] = ps;
  g_nontm_set.insert(ps);
  g_nontm_pos = (g_nontm_pos + 1) % kNonTmCap;
}

std::vector<uint32_t> Code(IDirect3DPixelShader9* ps) {
  std::vector<uint32_t> code;
  UINT size = 0;
  if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8 && size < (1u << 20) && (size & 3u) == 0) {
    code.resize(size / 4);
    if (FAILED(ps->GetFunction(code.data(), &size))) code.clear();
  }
  return code;
}

int LayoutIndexOf(IDirect3DPixelShader9* ps) {
  auto it = g_tm_progs.find(ps);
  if (it != g_tm_progs.end()) return it->second;
  if (g_nontm_set.count(ps)) return -1;

  const std::vector<uint32_t> code = Code(ps);
  tonemap::Layout lay;
  if (!tonemap::ParseLayout(code.data(), code.size(), &lay)) {
    RememberNonTm(ps);
    return -1;
  }

  int idx = -1;
  for (size_t i = 0; i < g_layouts.size(); ++i) {
    if (g_layouts[i] == lay) {
      idx = static_cast<int>(i);
      break;
    }
  }
  if (idx < 0) {
    idx = static_cast<int>(g_layouts.size());
    g_layouts.push_back(lay);
    if (g_said_layout++ < 8)
      ss_log("[tonemap] tone mapper %p (%s, %s): scene s%d, adapt s%d, bloom s%d, consts c%d/c%d, curve c%d", ps,
             lay.filmic ? "filmic" : "reinhard", lay.encoded ? "gamma" : "linear", lay.s_scene, lay.s_adapt, lay.s_bloom,
             lay.r_consts, lay.r_consts2, lay.r_curve);
  }
  ps->AddRef();
  g_tm_progs.emplace(ps, idx);
  return idx;
}

IDirect3DPixelShader9* VariantOf(IDirect3DDevice9* d, IDirect3DPixelShader9* ps, int mode, bool deband) {
  const int lay_idx = LayoutIndexOf(ps);
  if (lay_idx < 0) return nullptr;

  const VariantKey key{lay_idx, mode, deband};
  Variant* v = nullptr;
  for (Variant& e : g_variants) {
    if (e.key == key) {
      v = &e;
      break;
    }
  }
  if (!v) {
    Variant nv;
    nv.key = key;
    nv.first = ps;
    g_variants.push_back(std::move(nv));
    v = &g_variants.back();
  }
  if (v->ps || v->failed) return v->ps;

  if (!v->job) {
    auto j = std::make_shared<SsShaderJob>();
    j->tag = "[tonemap]";
    j->what = std::string("tonemap ") + tonemap::ModeName(mode);
    j->Add(tonemap::Source(g_layouts[lay_idx], static_cast<tonemap::Mode>(mode), deband), "main", "ps_3_0", kOptimise3);
    v->job = ss_shader_submit(j);
    return nullptr;
  }
  if (!v->job->Done()) return nullptr;

  const std::vector<uint32_t>& code = v->job->items[0].code;
  IDirect3DPixelShader9* made = nullptr;
  HRESULT hr = E_FAIL;
  if (!code.empty()) {
    ++ss_own_drawing;  // hdr.cpp's create hook does not class it
    hr = g_create_ps(d, reinterpret_cast<const DWORD*>(code.data()), &made);
    --ss_own_drawing;
  }
  const bool compiled = !code.empty();
  const unsigned tokens = static_cast<unsigned>(code.size());
  v->job.reset();
  if (FAILED(hr) || !made) {
    v->failed = true;
    ss_log("[tonemap] %s (layout %d): %s; the game's tone mapper draws", tonemap::ModeName(mode), lay_idx,
           !compiled ? "shader did not compile (see [shaders])" : "CreatePixelShader failed");
    return nullptr;
  }
  v->ps = made;
  g_ours[made] = v->first;
  ++ss_shader_map_gen;  // hdr.cpp's cache of Original() is rebuilt
  ss_log("[tonemap] %s (layout %d, deband %s): active (%u tokens)", tonemap::ModeName(mode), lay_idx, deband ? "on" : "off",
         tokens);
  return made;
}

HRESULT __attribute__((stdcall, force_align_arg_pointer)) SetPixelShaderHook(IDirect3DDevice9* d, IDirect3DPixelShader9* ps) {
  const LONG mode = g_mode;
  if (!ps || mode == tonemap::kGame || d != g_dev || ss_own_drawing != 0) return g_set_ps(d, ps);
  // Leave the game's tone mapper untouched when HDR10 output is active (hdr.cpp relies on the game's curve).
  if (ss_hdr_active()) return g_set_ps(d, ps);
  const DWORD tid = GetCurrentThreadId();
  if (!g_thread) g_thread = tid;
  if (tid != g_thread || g_ours.count(ps)) return g_set_ps(d, ps);
  // If deband.cpp's hook ran before ours, inspect the game's original shader so gamma-output detection and
  // ss_tonemap_original() never depend on hook order.
  IDirect3DPixelShader9* const orig = static_cast<IDirect3DPixelShader9*>(ss_deband_original(ps));
  if (!orig || g_ours.count(orig)) return g_set_ps(d, ps);
  IDirect3DPixelShader9* v = VariantOf(d, orig, static_cast<int>(mode), ss_deband_on());
  return g_set_ps(d, v ? v : ps);
}

bool Readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi;
  if (p < 0x10000 || !SS_VQ(reinterpret_cast<void*>(p), &mbi, sizeof mbi)) return false;
  if (mbi.State != MEM_COMMIT || mbi.Protect == 0 || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool HookDevice() {
  if (!Readable(kRenderer, 4)) return false;
  const uintptr_t r = *reinterpret_cast<const volatile uint32_t*>(kRenderer);
  if (!r || !Readable(r + kRendererDevice, 4)) return false;
  const uintptr_t dev = *reinterpret_cast<const volatile uint32_t*>(r + kRendererDevice);
  if (!dev || !Readable(dev, 4)) return false;
  uint32_t* vt = *reinterpret_cast<uint32_t**>(dev);
  if (!vt || !Readable(reinterpret_cast<uintptr_t>(vt), (kSetPixelShaderSlot + 1) * 4)) return false;
  HMODULE owner = nullptr;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<const char*>(vt[kCreatePixelShaderSlot]), &owner) ||
      !owner || owner == GetModuleHandleA(nullptr)) {
    ss_log("[tonemap] the device's CreatePixelShader is not in a d3d9 module; tone mapping stays as the game draws it");
    return true;
  }
  g_create_ps = reinterpret_cast<CreatePixelShaderFn>(vt[kCreatePixelShaderSlot]);
  g_set_ps = reinterpret_cast<SetPixelShaderFn>(vt[kSetPixelShaderSlot]);
  uintptr_t prev = 0;
  const bool ok = ss_write_word(&vt[kSetPixelShaderSlot], reinterpret_cast<uintptr_t>(&SetPixelShaderHook), &prev);
  if (ok) {
    if (prev) g_set_ps = reinterpret_cast<SetPixelShaderFn>(prev);
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&g_dev), reinterpret_cast<void*>(dev));
  }
  ss_log("[tonemap] device %p, vtable %p: SetPixelShader %s", reinterpret_cast<void*>(dev), vt, ok ? "hooked" : "NOT hooked (error)");
  return true;
}

DWORD WINAPI Worker(LPVOID) {
  Sleep(5000);  // alongside deband.cpp / shadowsmooth.cpp / lodfade.cpp; hooks chain in any order
  while (!HookDevice()) Sleep(200);
  return 0;
}

bool Apply(const char* key, const char* value) {
  if (strcmp(key, "tonemap") || !g_dev) return false;
  const tonemap::Mode m = tonemap::ParseMode(value ? value : "");
  InterlockedExchange(&g_mode, static_cast<LONG>(m));
  ss_log("[tonemap] from the settings menu: tonemap %s", tonemap::ModeName(m));
  return true;
}

MenuRegistrar g_row(MenuChoiceRow("tonemap", "TONE MAPPING", MENU_PAGE_GRAPHICS, MENU_LIVE, "game",
                                  {{"game", "GAME"}, {"aces", "ACES FILMIC"}, {"agx", "AGX"}, {"agx_punchy", "AGX PUNCHY"}}, Apply));

}  // namespace

void ss_tonemap_start() {
  if (InterlockedExchange(&g_started, 1)) return;
  if (!ss_conf_present() && !getenv("SS_TONEMAP")) return;
  if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
    ss_log("[tonemap] unexpected image base; tone mapping stays as the game draws it");
    return;
  }
  const char* e = getenv("SS_TONEMAP");
  const tonemap::Mode m = tonemap::ParseMode(e ? std::string(e) : ss_conf("tonemap"));
  InterlockedExchange(&g_mode, static_cast<LONG>(m));
  ss_log("[tonemap] tonemap %s%s", tonemap::ModeName(m),
         m == tonemap::kGame ? " (hook ready for live menu changes)" : "");
  CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
}

void* ss_tonemap_original(void* ps) {
  auto it = g_ours.find(static_cast<IDirect3DPixelShader9*>(ps));
  return it == g_ours.end() ? ps : it->second;
}
