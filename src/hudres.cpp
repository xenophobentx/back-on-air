// hud_resolution: auto / 2x / 4x resolution for the 3D car HUD cards (DialsPower / DialsInfo) and 3D player names.
//
// In the original game (0xB1C540), the offscreen Scaleform HUD targets are fixed at:
//   * hud_color / hud_depth: 512x288 (256x128 in split-screen) — 3D powerbar and info cards behind the car
//   * hud_playername_color:  512x256                           — 3D player names over cars in multiplayer
//
// We hook IDirect3DDevice9's vtable before the game creates its targets (works on both native D3D9 and DXVK/Vulkan,
// across all Steam builds):
//   * CreateTexture (23) / CreateRenderTarget (28) / CreateDepthStencilSurface (29): scale the HUD targets by the
//     effective factor for the mode, screen resolution, and GPU MaxTextureWidth/MaxTextureHeight.
//     Each enlarged surface receives a D3D9 private-data tag (SetPrivateData) tied to its COM lifetime, so there is
//     no pointer-table limit, no ABA hazard on reallocation, and no collision with the game's 1024x576 gfx_color.
//   * SetRenderTarget (37) / SetDepthStencilSurface (39): read the private-data tag of the bound surface.
//   * SetViewport (47) / SetScissorRect (75) / StretchRect (34): scale base-space coordinates while a tagged target
//     is bound; coordinates already scaled (e.g. by Scaleform GViewport scaling in aspect.cpp or ClearOffscreenTarget)
//     are preserved without double-scaling.
//
// hud_resolution = game (the default, a missing key included) does nothing at all: no hook.
#include <windows.h>
#include <d3d9.h>
#include <cstdint>
#include <cstring>
#include <string>
#include "hudres_core.h"
#include "ss_shared.h"

namespace {

constexpr int kSlotCreateTexture = 23;
constexpr int kSlotCreateRenderTarget = 28;
constexpr int kSlotCreateDepthStencil = 29;
constexpr int kSlotStretchRect = 34;
constexpr int kSlotSetRenderTarget = 37;
constexpr int kSlotSetDepthStencil = 39;
constexpr int kSlotSetViewport = 47;
constexpr int kSlotSetScissorRect = 75;

// Private-data GUID and payload attached to every enlarged HUD surface.
constexpr GUID kHudTagGuid = {0x6b3a91c4, 0x4e2d, 0x48a1, {0x9c, 0x17, 0x52, 0xe8, 0x3b, 0x0f, 0x74, 0xa2}};
constexpr uint32_t kHudTagMagic = 0x53534852u;  // "SSHR"

struct SurfaceTag {
  uint32_t magic;
  UINT base_w, base_h;
  int scale;
};

hudres::Mode g_mode = hudres::Mode::kOff;
bool g_parsed = false;
void** g_vt = nullptr;
unsigned g_scr_w = 0, g_scr_h = 0;
unsigned g_max_tex_w = 0, g_max_tex_h = 0;

using CreateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                         IDirect3DTexture9**, HANDLE*);
using CreateRenderTargetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD,
                                              BOOL, IDirect3DSurface9**, HANDLE*);
using CreateDepthStencilFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD,
                                              BOOL, IDirect3DSurface9**, HANDLE*);
using StretchRectFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                       const RECT*, D3DTEXTUREFILTERTYPE);
using SetRenderTargetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetDepthStencilFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*);
using SetViewportFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using SetScissorRectFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*);

CreateTextureFn o_create_texture = nullptr;
CreateRenderTargetFn o_create_rt = nullptr;
CreateDepthStencilFn o_create_ds = nullptr;
StretchRectFn o_stretch_rect = nullptr;
SetRenderTargetFn o_set_rt = nullptr;
SetDepthStencilFn o_set_ds = nullptr;
SetViewportFn o_set_viewport = nullptr;
SetScissorRectFn o_set_scissor = nullptr;

// Render-thread state only.
SurfaceTag g_rt_bound = {};
SurfaceTag g_ds_bound = {};

int ScaleFor(UINT w, UINT h) {
  return hudres::EffectiveScale(g_mode, w, h, g_scr_w, g_scr_h, g_max_tex_w, g_max_tex_h);
}

void TagSurface(IDirect3DSurface9* s, UINT base_w, UINT base_h, int scale) {
  if (!s || scale <= 1) return;
  const SurfaceTag tag = {kHudTagMagic, base_w, base_h, scale};
  s->SetPrivateData(kHudTagGuid, &tag, sizeof tag, 0);
}

bool ReadTag(IDirect3DSurface9* s, SurfaceTag* out) {
  if (!s) return false;
  SurfaceTag tag = {};
  DWORD sz = sizeof tag;
  if (FAILED(s->GetPrivateData(kHudTagGuid, &tag, &sz)) || sz != sizeof tag || tag.magic != kHudTagMagic ||
      tag.scale <= 1) {
    return false;
  }
  if (out) *out = tag;
  return true;
}

const SurfaceTag* ActiveBound() {
  if (g_rt_bound.magic == kHudTagMagic) return &g_rt_bound;
  if (g_ds_bound.magic == kHudTagMagic) return &g_ds_bound;
  return nullptr;
}

HRESULT WINAPI CreateTextureHook(IDirect3DDevice9* d, UINT w, UINT h, UINT lv, DWORD u, D3DFORMAT f, D3DPOOL p,
                                 IDirect3DTexture9** o, HANDLE* s) {
  if (p != D3DPOOL_DEFAULT || !(u & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)))
    return o_create_texture(d, w, h, lv, u, f, p, o, s);
  const int k = ScaleFor(w, h);
  if (k <= 1) return o_create_texture(d, w, h, lv, u, f, p, o, s);
  const UINT sw = w * static_cast<UINT>(k);
  const UINT sh = h * static_cast<UINT>(k);
  HRESULT hr = o_create_texture(d, sw, sh, lv, u, f, p, o, s);
  static int said = 0;
  if (said < 12) {
    ++said;
    ss_log("[hudres] HUD texture %ux%u (format 0x%lx, usage 0x%lx) made %ux%u (%dx): 0x%08lx", w, h,
           static_cast<unsigned long>(f), static_cast<unsigned long>(u), sw, sh, k, static_cast<unsigned long>(hr));
  }
  if (FAILED(hr)) {
    ss_log("[hudres] %ux%u texture refused; keeping %ux%u", sw, sh, w, h);
    return o_create_texture(d, w, h, lv, u, f, p, o, s);
  }
  if (o && *o) {
    IDirect3DSurface9* surf = nullptr;
    if (SUCCEEDED((*o)->GetSurfaceLevel(0, &surf)) && surf) {
      TagSurface(surf, w, h, k);
      surf->Release();
    }
  }
  return hr;
}

HRESULT WINAPI CreateRenderTargetHook(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms,
                                      DWORD msq, BOOL lockable, IDirect3DSurface9** o, HANDLE* s) {
  const int k = ScaleFor(w, h);
  if (k <= 1) return o_create_rt(d, w, h, f, ms, msq, lockable, o, s);
  const UINT sw = w * static_cast<UINT>(k);
  const UINT sh = h * static_cast<UINT>(k);
  HRESULT hr = o_create_rt(d, sw, sh, f, ms, msq, lockable, o, s);
  static int said = 0;
  if (said < 12) {
    ++said;
    ss_log("[hudres] HUD render target %ux%u (format 0x%lx, msaa %d) made %ux%u (%dx): 0x%08lx", w, h,
           static_cast<unsigned long>(f), static_cast<int>(ms), sw, sh, k, static_cast<unsigned long>(hr));
  }
  if (FAILED(hr)) {
    ss_log("[hudres] %ux%u render target refused; keeping %ux%u", sw, sh, w, h);
    return o_create_rt(d, w, h, f, ms, msq, lockable, o, s);
  }
  if (o && *o) TagSurface(*o, w, h, k);
  return hr;
}

HRESULT WINAPI CreateDepthStencilHook(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms,
                                      DWORD msq, BOOL discard, IDirect3DSurface9** o, HANDLE* s) {
  const int k = ScaleFor(w, h);
  if (k <= 1) return o_create_ds(d, w, h, f, ms, msq, discard, o, s);
  const UINT sw = w * static_cast<UINT>(k);
  const UINT sh = h * static_cast<UINT>(k);
  HRESULT hr = o_create_ds(d, sw, sh, f, ms, msq, discard, o, s);
  static int said = 0;
  if (said < 12) {
    ++said;
    ss_log("[hudres] HUD depth-stencil %ux%u (format 0x%lx, msaa %d) made %ux%u (%dx): 0x%08lx", w, h,
           static_cast<unsigned long>(f), static_cast<int>(ms), sw, sh, k, static_cast<unsigned long>(hr));
  }
  if (FAILED(hr)) {
    ss_log("[hudres] %ux%u depth-stencil refused; keeping %ux%u", sw, sh, w, h);
    return o_create_ds(d, w, h, f, ms, msq, discard, o, s);
  }
  if (o && *o) TagSurface(*o, w, h, k);
  return hr;
}

HRESULT WINAPI StretchRectHook(IDirect3DDevice9* d, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                               const RECT* dr, D3DTEXTUREFILTERTYPE filter) {
  RECT s_scaled, d_scaled;
  const RECT* s_use = sr;
  const RECT* d_use = dr;
  SurfaceTag t;
  if (sr && ReadTag(src, &t)) {
    const hudres::Rect r = hudres::ScaleRect({sr->left, sr->top, sr->right, sr->bottom}, t.scale, t.base_w, t.base_h);
    s_scaled = {r.left, r.top, r.right, r.bottom};
    s_use = &s_scaled;
  }
  if (dr && ReadTag(dst, &t)) {
    const hudres::Rect r = hudres::ScaleRect({dr->left, dr->top, dr->right, dr->bottom}, t.scale, t.base_w, t.base_h);
    d_scaled = {r.left, r.top, r.right, r.bottom};
    d_use = &d_scaled;
  }
  return o_stretch_rect(d, src, s_use, dst, d_use, filter);
}

HRESULT WINAPI SetRenderTargetHook(IDirect3DDevice9* d, DWORD i, IDirect3DSurface9* s) {
  const HRESULT hr = o_set_rt(d, i, s);
  if (i == 0 && SUCCEEDED(hr)) {
    SurfaceTag t;
    if (ReadTag(s, &t)) g_rt_bound = t;
    else g_rt_bound = {};
  }
  return hr;
}

HRESULT WINAPI SetDepthStencilHook(IDirect3DDevice9* d, IDirect3DSurface9* s) {
  const HRESULT hr = o_set_ds(d, s);
  if (SUCCEEDED(hr)) {
    SurfaceTag t;
    if (ReadTag(s, &t)) g_ds_bound = t;
    else g_ds_bound = {};
  }
  return hr;
}

HRESULT WINAPI SetViewportHook(IDirect3DDevice9* d, const D3DVIEWPORT9* vp) {
  const SurfaceTag* b = ActiveBound();
  if (!vp || !b) return o_set_viewport(d, vp);
  const hudres::Viewport scaled =
      hudres::ScaleViewport({vp->X, vp->Y, vp->Width, vp->Height}, b->scale, b->base_w, b->base_h);
  D3DVIEWPORT9 v = *vp;
  v.X = scaled.x;
  v.Y = scaled.y;
  v.Width = scaled.w;
  v.Height = scaled.h;
  static int said = 0;
  if (said < 8 && (v.Width != vp->Width || v.Height != vp->Height || v.X != vp->X || v.Y != vp->Y)) {
    ++said;
    ss_log("[hudres] HUD viewport %lu,%lu %lux%lu -> %lu,%lu %lux%lu", vp->X, vp->Y, vp->Width, vp->Height, v.X, v.Y,
           v.Width, v.Height);
  }
  return o_set_viewport(d, &v);
}

HRESULT WINAPI SetScissorRectHook(IDirect3DDevice9* d, const RECT* r) {
  const SurfaceTag* b = ActiveBound();
  if (!r || !b) return o_set_scissor(d, r);
  const hudres::Rect scaled =
      hudres::ScaleRect({r->left, r->top, r->right, r->bottom}, b->scale, b->base_w, b->base_h);
  RECT s = {scaled.left, scaled.top, scaled.right, scaled.bottom};
  return o_set_scissor(d, &s);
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
  if (!Env("SS_HUD_RESOLUTION", &v)) v = ss_conf("hud_resolution");
  const hudres::Mode m = hudres::ParseMode(v.c_str());
  if (m == hudres::Mode::kInvalid) {
    ss_log("[hudres] hud_resolution = %s is not known; game (1x)", v.c_str());
    g_mode = hudres::Mode::kOff;
  } else {
    g_mode = m;
  }
}

const char* ModeName(hudres::Mode m) {
  switch (m) {
    case hudres::Mode::kAuto: return "auto";
    case hudres::Mode::k2x: return "2x";
    case hudres::Mode::k4x: return "4x";
    default: return "game";
  }
}

}  // namespace

bool ss_hudres_wanted() {
  Parse();
  return g_mode != hudres::Mode::kOff;
}

int ss_hudres_scale_for(unsigned base_w, unsigned base_h) {
  if (!ss_hudres_wanted()) return 1;
  return ScaleFor(base_w, base_h);
}

// display.cpp, inside the game's CreateDevice, before the game has the device.
void ss_hudres_device(void* device, unsigned bb_w, unsigned bb_h) {
  if (!ss_hudres_wanted() || !device) return;
  g_scr_w = bb_w;
  g_scr_h = bb_h;
  D3DCAPS9 caps = {};
  if (SUCCEEDED(static_cast<IDirect3DDevice9*>(device)->GetDeviceCaps(&caps))) {
    g_max_tex_w = caps.MaxTextureWidth;
    g_max_tex_h = caps.MaxTextureHeight;
  }
  void** vt = *static_cast<void***>(device);
  if (vt == g_vt) return;
  if (g_vt) {
    ss_log("[hudres] a device with another vtable (%p, first %p): left at game resolution", vt, g_vt);
    return;
  }
  struct {
    int slot;
    void* mine;
    void** orig;
  } slots[] = {
      {kSlotCreateTexture, reinterpret_cast<void*>(&CreateTextureHook), reinterpret_cast<void**>(&o_create_texture)},
      {kSlotCreateRenderTarget, reinterpret_cast<void*>(&CreateRenderTargetHook), reinterpret_cast<void**>(&o_create_rt)},
      {kSlotCreateDepthStencil, reinterpret_cast<void*>(&CreateDepthStencilHook), reinterpret_cast<void**>(&o_create_ds)},
      {kSlotStretchRect, reinterpret_cast<void*>(&StretchRectHook), reinterpret_cast<void**>(&o_stretch_rect)},
      {kSlotSetRenderTarget, reinterpret_cast<void*>(&SetRenderTargetHook), reinterpret_cast<void**>(&o_set_rt)},
      {kSlotSetDepthStencil, reinterpret_cast<void*>(&SetDepthStencilHook), reinterpret_cast<void**>(&o_set_ds)},
      {kSlotSetViewport, reinterpret_cast<void*>(&SetViewportHook), reinterpret_cast<void**>(&o_set_viewport)},
      {kSlotSetScissorRect, reinterpret_cast<void*>(&SetScissorRectHook), reinterpret_cast<void**>(&o_set_scissor)},
  };
  constexpr int count = static_cast<int>(sizeof(slots) / sizeof(slots[0]));
  for (int i = 0; i < count; ++i) *slots[i].orig = vt[slots[i].slot];
  // Pass-through slots first, Create* slots last: until they are in, nothing is enlarged.
  for (int i = count - 1; i >= 0; --i) {
    if (ss_write_word(&vt[slots[i].slot], reinterpret_cast<uintptr_t>(slots[i].mine))) continue;
    ss_log("[hudres] cannot write device vtable slot %d (error %lu); 3D HUD stays at game resolution", slots[i].slot,
           GetLastError());
    return;
  }
  g_vt = vt;
  const int sp = ScaleFor(512, 288);
  const int ss = ScaleFor(256, 128);
  const int nm = ScaleFor(512, 256);
  ss_log("[hudres] hud_resolution %s (screen %ux%u, maxtex %ux%u): 3D HUD %ux%u (%dx), split %ux%u (%dx), 3D names "
         "%ux%u (%dx)",
         ModeName(g_mode), g_scr_w, g_scr_h, g_max_tex_w, g_max_tex_h, 512u * sp, 288u * sp, sp, 256u * ss, 128u * ss,
         ss, 512u * nm, 256u * nm, nm);
}

// display.cpp, after a Reset: update back-buffer dimensions and clear bound-surface cache.
void ss_hudres_after_reset(unsigned bb_w, unsigned bb_h) {
  if (!g_vt) return;
  g_scr_w = bb_w;
  g_scr_h = bb_h;
  g_rt_bound = {};
  g_ds_bound = {};
}
