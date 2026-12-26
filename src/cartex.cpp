// car_textures: uncompressed 32-bit A8R8G8B8 composite car liveries and decals in races.
//
// During level load (ss_game_state == 1), VehicleCompositor (0x7966C0):
//   1. Creates one D3DPOOL_MANAGED DXT1 texture (lv = 0) per car: 1024x2048 for the player in 1P,
//      1024x1024 for AI opponents and split-screen cars.
//   2. For each car in order, composites the base _bodyPaint texture + decals + racing number + badges
//      into an uncompressed 1024x2048 A8R8G8B8 render target, StretchRect-generates all 11 mip levels
//      (1024x2048 down to 1x2) with point filtering from level 0, and calls GetRenderTargetData() so
//      the CPU compressor thread can re-compress the result into DXT1.
//
// We intercept CreateTexture (23), GetRenderTargetData (32), and SetTexture (65) on IDirect3DDevice9's
// vtable (works across EN/RU/PL builds and both native D3D9 and DXVK/Vulkan):
//   * Record the pending DXT1 car textures created during race load.
//   * On each 1024x2048 A8R8G8B8 GetRenderTargetData (mip 0 of the next car), copy mip 0 into a
//     D3DPOOL_DEFAULT A8R8G8B8 texture via StretchRect and cascade linear-filtered mip levels down
//     to 1x1 (0 MB of 32-bit process VA, <0.5 ms GPU cost, full 1024x2048 for player and AI cars).
//   * In SetTexture, substitute the uncompressed GPU texture whenever the game binds the DXT1 original.
//   * On return to the front end (state 3 / 7) or Device::Reset (ss_cartex_before_reset), release all
//     default-pool copies cleanly so VRAM is reclaimed and Reset always succeeds.
#include <windows.h>
#include <d3d9.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "cartex_core.h"
#include "ss_shared.h"

namespace {

constexpr int kSlotCreateTexture = 23;
constexpr int kSlotGetRenderTargetData = 32;
constexpr int kSlotSetTexture = 65;

cartex::Mode g_mode = cartex::Mode::kOff;
bool g_parsed = false;
void** g_vt = nullptr;

using CreateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                         IDirect3DTexture9**, HANDLE*);
using GetRenderTargetDataFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, IDirect3DSurface9*);
using SetTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);

CreateTextureFn o_create_texture = nullptr;
GetRenderTargetDataFn o_get_rt_data = nullptr;
SetTextureFn o_set_texture = nullptr;

CRITICAL_SECTION g_cs;
bool g_cs_init = false;

constexpr int kMaxCars = 16;

struct CarTexPair {
  IDirect3DBaseTexture9* orig;  // non-owning key (never dereferenced in SetTexture)
  IDirect3DTexture9* hi;        // owned D3DPOOL_DEFAULT A8R8G8B8 copy
};

IDirect3DBaseTexture9* g_pending[kMaxCars] = {};
int g_pending_n = 0;
int g_bake_idx = 0;
volatile LONG g_in_load_batch = 0;

CarTexPair g_active[kMaxCars] = {};
int g_active_n = 0;
volatile LONG g_active_count = 0;

// Caller must hold g_cs. Collects released textures into `out` so Release() runs outside g_cs.
int DetachAllLocked(IDirect3DTexture9* out[kMaxCars]) {
  int n = 0;
  for (int i = 0; i < g_active_n; ++i) {
    if (g_active[i].hi) out[n++] = g_active[i].hi;
  }
  g_active_n = 0;
  InterlockedExchange(&g_active_count, 0);
  g_pending_n = 0;
  g_bake_idx = 0;
  InterlockedExchange(&g_in_load_batch, 0);
  return n;
}

void ReleaseAllActive() {
  IDirect3DTexture9* doomed[kMaxCars] = {};
  int n = 0;
  EnterCriticalSection(&g_cs);
  n = DetachAllLocked(doomed);
  LeaveCriticalSection(&g_cs);
  for (int i = 0; i < n; ++i) doomed[i]->Release();
}

// Caller must hold g_cs. Returns detached hi texture (caller must Release outside g_cs) or nullptr.
IDirect3DTexture9* RemoveActiveByOrigLocked(IDirect3DBaseTexture9* orig) {
  for (int i = 0; i < g_active_n; ++i) {
    if (g_active[i].orig == orig) {
      IDirect3DTexture9* doomed = g_active[i].hi;
      g_active[i] = g_active[--g_active_n];
      InterlockedExchange(&g_active_count, g_active_n);
      return doomed;
    }
  }
  return nullptr;
}

// Copies mip 0 from the compositor's GPU A8R8G8B8 render target into a fresh D3DPOOL_DEFAULT A8R8G8B8
// texture, then builds every smaller mip level sequentially from the level above with D3DTEXF_LINEAR
// (replacing the game's point-filtered downsamples from level 0).
IDirect3DTexture9* CloneMipChainOnGpu(IDirect3DDevice9* dev, IDirect3DSurface9* src_mip0, UINT w, UINT h) {
  IDirect3DTexture9* dst_tex = nullptr;
  const HRESULT hr =
      o_create_texture(dev, w, h, 0, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &dst_tex, nullptr);
  if (FAILED(hr) || !dst_tex) return nullptr;

  const UINT levels = dst_tex->GetLevelCount();
  IDirect3DSurface9* prev = nullptr;
  bool ok = SUCCEEDED(dst_tex->GetSurfaceLevel(0, &prev)) && prev &&
            SUCCEEDED(dev->StretchRect(src_mip0, nullptr, prev, nullptr, D3DTEXF_NONE));

  for (UINT lvl = 1; ok && lvl < levels; ++lvl) {
    IDirect3DSurface9* cur = nullptr;
    if (SUCCEEDED(dst_tex->GetSurfaceLevel(lvl, &cur)) && cur) {
      if (FAILED(dev->StretchRect(prev, nullptr, cur, nullptr, D3DTEXF_LINEAR))) ok = false;
      prev->Release();
      prev = cur;
    } else {
      ok = false;
    }
  }
  if (prev) prev->Release();

  if (!ok) {
    dst_tex->Release();
    return nullptr;
  }
  return dst_tex;
}

HRESULT WINAPI CreateTextureHook(IDirect3DDevice9* d, UINT w, UINT h, UINT lv, DWORD u, D3DFORMAT f, D3DPOOL p,
                                 IDirect3DTexture9** o, HANDLE* s) {
  const HRESULT hr = o_create_texture(d, w, h, lv, u, f, p, o, s);
  if (FAILED(hr) || !o || !*o) return hr;

  IDirect3DTexture9* doomed[kMaxCars] = {};
  int doomed_n = 0;
  const bool is_car_dxt = (ss_game_state == 1 && lv == 0 && u == 0 && f == D3DFMT_DXT1 && p == D3DPOOL_MANAGED &&
                           cartex::IsCompositeDxtSize(w, h));

  if (g_active_count > 0 || is_car_dxt) {
    EnterCriticalSection(&g_cs);
    // Guard against address reuse if a new texture lands at a previously tracked pointer.
    if (IDirect3DTexture9* old = RemoveActiveByOrigLocked(*o)) doomed[doomed_n++] = old;
    if (is_car_dxt) {
      if (!g_in_load_batch) {
        doomed_n += DetachAllLocked(doomed + doomed_n);
        InterlockedExchange(&g_in_load_batch, 1);
      }
      if (g_pending_n < kMaxCars) {
        g_pending[g_pending_n++] = *o;
      }
    }
    LeaveCriticalSection(&g_cs);
  }

  for (int i = 0; i < doomed_n; ++i) doomed[i]->Release();
  return hr;
}

HRESULT WINAPI GetRenderTargetDataHook(IDirect3DDevice9* d, IDirect3DSurface9* src, IDirect3DSurface9* dst) {
  if (ss_game_state == 1 && g_in_load_batch && src) {
    D3DSURFACE_DESC sd = {};
    if (SUCCEEDED(src->GetDesc(&sd)) && sd.Format == D3DFMT_A8R8G8B8 &&
        cartex::IsCompositorRtSize(sd.Width, sd.Height)) {
      IDirect3DBaseTexture9* orig = nullptr;
      int car_idx = -1;
      bool is_last = false;
      EnterCriticalSection(&g_cs);
      if (g_in_load_batch && g_bake_idx < g_pending_n) {
        car_idx = g_bake_idx++;
        orig = g_pending[car_idx];
        is_last = (g_bake_idx == g_pending_n);
      }
      LeaveCriticalSection(&g_cs);

      if (orig) {
        IDirect3DTexture9* hi = CloneMipChainOnGpu(d, src, sd.Width, sd.Height);
        if (hi) {
          IDirect3DTexture9* replaced = nullptr;
          IDirect3DTexture9* evicted = nullptr;
          int active_now = 0;
          EnterCriticalSection(&g_cs);
          replaced = RemoveActiveByOrigLocked(orig);
          if (g_active_n >= kMaxCars) {
            evicted = g_active[0].hi;
            for (int i = 1; i < g_active_n; ++i) g_active[i - 1] = g_active[i];
            --g_active_n;
          }
          g_active[g_active_n++] = {orig, hi};
          active_now = g_active_n;
          InterlockedExchange(&g_active_count, active_now);
          LeaveCriticalSection(&g_cs);
          if (replaced) replaced->Release();
          if (evicted) evicted->Release();
          if (is_last) {
            ss_log("[cartex] captured %d uncompressed %ux%u A8R8G8B8 car liveries on GPU (0 MB 32-bit RAM)",
                   active_now, sd.Width, sd.Height);
          }
        } else {
          ss_log("[cartex] GPU clone failed for car #%d (%ux%u); keeping DXT1", car_idx, sd.Width, sd.Height);
        }
      }
    }
  }
  return o_get_rt_data(d, src, dst);
}

HRESULT WINAPI SetTextureHook(IDirect3DDevice9* d, DWORD stage, IDirect3DBaseTexture9* tex) {
  const int st = ss_game_state;
  if (st != 1 && g_in_load_batch) InterlockedExchange(&g_in_load_batch, 0);
  if (g_active_count > 0) {
    if (st == 7 || st == 3) {
      // Returned to front end / title screen: reclaim GPU VRAM immediately.
      ReleaseAllActive();
      return o_set_texture(d, stage, tex);
    }
    if (tex) {
      IDirect3DTexture9* sub = nullptr;
      EnterCriticalSection(&g_cs);
      for (int i = 0; i < g_active_n; ++i) {
        if (g_active[i].orig == tex) {
          sub = g_active[i].hi;
          if (sub) sub->AddRef();
          break;
        }
      }
      LeaveCriticalSection(&g_cs);
      if (sub) {
        const HRESULT hr = o_set_texture(d, stage, sub);
        sub->Release();
        return hr;
      }
    }
  }
  return o_set_texture(d, stage, tex);
}

bool Env(const char* name, std::string* out) {
  char buf[64];
  const DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
  if (!n || n >= sizeof buf) return false;
  *out = buf;
  return true;
}

void Parse() {
  if (g_parsed) return;
  g_parsed = true;
  std::string v;
  if (!Env("SS_CAR_TEXTURES", &v)) v = ss_conf("car_textures");
  const cartex::Mode m = cartex::ParseMode(v.c_str());
  if (m == cartex::Mode::kInvalid) {
    ss_log("[cartex] car_textures = %s is not known; game (DXT1)", v.c_str());
    g_mode = cartex::Mode::kOff;
  } else {
    g_mode = m;
  }
}

}  // namespace

bool ss_cartex_wanted() {
  Parse();
  return g_mode != cartex::Mode::kOff;
}

void ss_cartex_device(void* device) {
  if (!ss_cartex_wanted() || !device) return;
  if (!g_cs_init) {
    InitializeCriticalSection(&g_cs);
    g_cs_init = true;
  }
  void** vt = *static_cast<void***>(device);
  if (vt == g_vt) return;
  if (g_vt) {
    ss_log("[cartex] a device with another vtable (%p, first %p): left at game DXT1", vt, g_vt);
    return;
  }
  struct {
    int slot;
    void* mine;
    void** orig;
  } slots[] = {
      {kSlotCreateTexture, reinterpret_cast<void*>(&CreateTextureHook), reinterpret_cast<void**>(&o_create_texture)},
      {kSlotGetRenderTargetData, reinterpret_cast<void*>(&GetRenderTargetDataHook),
       reinterpret_cast<void**>(&o_get_rt_data)},
      {kSlotSetTexture, reinterpret_cast<void*>(&SetTextureHook), reinterpret_cast<void**>(&o_set_texture)},
  };
  constexpr int count = static_cast<int>(sizeof(slots) / sizeof(slots[0]));
  for (int i = 0; i < count; ++i) *slots[i].orig = vt[slots[i].slot];
  for (int i = count - 1; i >= 0; --i) {
    if (ss_write_word(&vt[slots[i].slot], reinterpret_cast<uintptr_t>(slots[i].mine))) continue;
    ss_log("[cartex] cannot write device vtable slot %d (error %lu); car textures stay DXT1", slots[i].slot,
           GetLastError());
    return;
  }
  g_vt = vt;
  ss_log("[cartex] car_textures uncompressed: capturing 1024x2048 A8R8G8B8 car liveries before CPU DXT1 compression");
}

void ss_cartex_before_reset() {
  if (!g_vt) return;
  ReleaseAllActive();
}
