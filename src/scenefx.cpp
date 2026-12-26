// The frame plumbing of the screen-space scene effects (see scenefx.h).
//
// Where an effect runs: in postfx.cpp's Apply, before the anti-aliasing, on the graded picture. With HDR's passes
// running hdr.cpp finds that place itself; without them postfx.cpp's own split is the first Scaleform display, which
// is after the car's 3D HUD cards (place, power bar). An effect must not see those, so while one is on and HDR's
// passes do not run, DrawIndexedPrimitive (slot 82) is watched for the colour grade's draw (its pixel shader has the
// sampler "color_cube_color_cube_texture") and the split is made right after it.
//
// The G-buffer: the game draws the scene into three colour targets (0: sqrt(albedo), specular intensity / 2;
// 1: normal * 0.5 + 0.5, motion byte; 2: pre-lit colour, specular power / 64) with an INTZ depth. hdr.cpp's stencil
// tag established that the pass ends when target 1 is taken off, with targets 0 and 2 and the depth still bound. The
// SetRenderTarget wrap here (slot 37) copies the targets the active effects need at that moment with StretchRect,
// which changes no device state. Later passes may reuse the game's own surfaces; the copies stay good to the split.
// The channel layout is described in docs of frankyfife/glimpse_fix (facts only, no code).
//
// Only slots of d3d9's vtable are written, never the game's code. With every effect off the wraps pass calls on.
#include "scenefx.h"

#include <cmath>
#include <cstring>
#include <vector>

#include "scenefx_core.h"
#include "ss_shared.h"

const char kSceneQuadVs[] = R"(
void main(float4 p : POSITION, float2 t : TEXCOORD0, out float4 op : POSITION, out float2 ot : TEXCOORD0) {
  op = p;
  ot = t;
}
)";

namespace {

constexpr int kMaxFx = 8, kSetRenderTargetSlot = 37, kDrawIndexedSlot = 82;
const D3DFORMAT kIntz = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));
const GUID kIidTexture9 = {0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};

struct FxList {
  SceneFx fx[kMaxFx];
  int n = 0;
};
FxList& List() {  // filled by static initialisers of other files
  static FxList l;
  return l;
}

template <typename T>
void SafeRelease(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

struct Copy {
  IDirect3DTexture9* t = nullptr;
  UINT w = 0, h = 0;
  D3DFORMAT fmt = D3DFMT_UNKNOWN;
  bool fresh = false;  // written in this frame
};

struct State {
  IDirect3DDevice9* dev = nullptr;
  Copy gbuf[3];
  Copy scene;
  IDirect3DStateBlock9* sb = nullptr;
  IDirect3DVertexDeclaration9* decl = nullptr;
  float last_view[16] = {}, last_proj[16] = {};
  bool has_last = false;
  unsigned turn = 0;
  IDirect3DTexture9* depth = nullptr;  // the G-buffer pass's depth; held only from the pass to the split of one frame
} g;

unsigned Needs() {
  unsigned n = 0;
  const FxList& l = List();
  for (int i = 0; i < l.n; ++i)
    if (l.fx[i].active()) n |= l.fx[i].needs;
  return n;
}
bool AnyActive() {
  const FxList& l = List();
  for (int i = 0; i < l.n; ++i)
    if (l.fx[i].active()) return true;
  return false;
}

void ReleaseCopies() {
  for (Copy& c : g.gbuf) {
    SafeRelease(c.t);
    c = Copy();
  }
  SafeRelease(g.scene.t);
  g.scene = Copy();
  SafeRelease(g.sb);
  SafeRelease(g.depth);
}

void TakeDevice(IDirect3DDevice9* d) {
  if (g.dev == d) return;
  if (g.dev) {
    const FxList& l = List();
    for (int i = 0; i < l.n; ++i) l.fx[i].forget();
  }
  g = State();  // the old device's objects are abandoned with it
  g.dev = d;
}

bool EnsureCopy(IDirect3DDevice9* d, Copy* c, const D3DSURFACE_DESC& desc) {
  if (c->t && c->w == desc.Width && c->h == desc.Height && c->fmt == desc.Format) return true;
  SafeRelease(c->t);
  *c = Copy();
  if (!SceneTarget(d, desc.Width, desc.Height, desc.Format, &c->t)) return false;
  c->w = desc.Width;
  c->h = desc.Height;
  c->fmt = desc.Format;
  return true;
}

bool CopyInto(IDirect3DDevice9* d, Copy* c, IDirect3DSurface9* from) {
  D3DSURFACE_DESC desc = {};
  if (!from || FAILED(from->GetDesc(&desc)) || desc.MultiSampleType != D3DMULTISAMPLE_NONE || !EnsureCopy(d, c, desc)) return false;
  IDirect3DSurface9* to = nullptr;
  if (FAILED(c->t->GetSurfaceLevel(0, &to)) || !to) return false;
  const bool ok = SUCCEEDED(d->StretchRect(from, nullptr, to, nullptr, D3DTEXF_NONE));
  to->Release();
  return ok;
}

// The G-buffer pass is about to end: targets 0..2 and the depth are still bound.
void CaptureGbuffer(IDirect3DDevice9* d) {
  const unsigned needs = Needs();
  TakeDevice(d);
  IDirect3DSurface9* ds = nullptr;
  D3DSURFACE_DESC dd = {};
  if (FAILED(d->GetDepthStencilSurface(&ds)) || !ds) return;
  if (FAILED(ds->GetDesc(&dd)) || dd.Format != kIntz) {
    ds->Release();
    return;
  }
  SafeRelease(g.depth);
  ds->GetContainer(kIidTexture9, reinterpret_cast<void**>(&g.depth));
  ds->Release();
  ++ss_own_drawing;
  for (DWORD i = 0; i < 3; ++i) {
    if (!(needs & (1u << i))) continue;
    IDirect3DSurface9* rt = nullptr;
    D3DSURFACE_DESC desc = {};
    g.gbuf[i].fresh = SUCCEEDED(d->GetRenderTarget(i, &rt)) && rt && SUCCEEDED(rt->GetDesc(&desc)) && desc.Width == dd.Width &&
                      desc.Height == dd.Height && desc.Format == D3DFMT_A8R8G8B8 && CopyInto(d, &g.gbuf[i], rt);
    SafeRelease(rt);
  }
  --ss_own_drawing;
  static bool said = false;
  if (!said) {
    said = true;
    ss_log("[scenefx] G-buffer seen at %ux%u: albedo %s, normals %s, specular power %s (no = not needed or not readable)", dd.Width,
           dd.Height, g.gbuf[0].fresh ? "yes" : "no", g.gbuf[1].fresh ? "yes" : "no", g.gbuf[2].fresh ? "yes" : "no");
  }
}

void EndFrame() {
  for (Copy& c : g.gbuf) c.fresh = false;
  SafeRelease(g.depth);
}

// ----------------------------------------------------------------------------------------------- the device wraps

using SetRenderTargetFn = HRESULT(__stdcall*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using DrawIndexedFn = HRESULT(__stdcall*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
SetRenderTargetFn o_set_render_target = nullptr;
DrawIndexedFn o_draw_indexed = nullptr;
bool g_gbuf_bound = false;

HRESULT __attribute__((stdcall, force_align_arg_pointer)) SetRenderTargetHook(IDirect3DDevice9* d, DWORD index, IDirect3DSurface9* s) {
  if (index == 1 && ss_own_drawing == 0) {
    if (!s && g_gbuf_bound && AnyActive()) CaptureGbuffer(d);
    g_gbuf_bound = s != nullptr;
  }
  return o_set_render_target(d, index, s);
}

// Does the byte code's constant table name the colour grade's look-up texture?
bool NamesColourCube(const std::vector<uint32_t>& code) {
  static const char kName[] = "color_cube_color_cube_texture";
  const char* p = reinterpret_cast<const char*>(code.data());
  const size_t n = code.size() * 4;
  for (size_t i = 0; i + sizeof kName <= n; ++i)
    if (p[i] == 'c' && !memcmp(p + i, kName, sizeof kName)) return true;
  return false;
}

// Answers kept per shader address; emptied when a variant map changes (deband.cpp draws the grade with its own
// variant) and at a Reset, so a new shader at an old address is not mistaken for long.
struct Seen {
  IDirect3DPixelShader9* ps;
  bool grade;
};
Seen g_seen[64];
int g_nseen = 0;
unsigned long g_seen_gen = 0;

bool IsGrade(IDirect3DPixelShader9* ps) {
  if (g_seen_gen != ss_shader_map_gen) {
    g_nseen = 0;
    g_seen_gen = ss_shader_map_gen;
  }
  for (int i = 0; i < g_nseen; ++i)
    if (g_seen[i].ps == ps) return g_seen[i].grade;
  auto* game = static_cast<IDirect3DPixelShader9*>(ss_deband_original(ps));
  UINT bytes = 0;
  bool grade = false;
  if (game && SUCCEEDED(game->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes <= 131072) {
    std::vector<uint32_t> code((bytes + 3) / 4);
    grade = SUCCEEDED(game->GetFunction(code.data(), &bytes)) && NamesColourCube(code);
  }
  if (g_nseen == 64) g_nseen = 0;
  g_seen[g_nseen++] = {ps, grade};
  return grade;
}

HRESULT __attribute__((stdcall, force_align_arg_pointer)) DrawIndexedHook(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT base, UINT minv, UINT numv, UINT start, UINT prims) {
  bool grade = false;
  if (prims == 2 && ss_own_drawing == 0 && !ss_hdr_active() && AnyActive()) {
    IDirect3DPixelShader9* ps = nullptr;
    if (SUCCEEDED(d->GetPixelShader(&ps)) && ps) {
      grade = IsGrade(ps);
      ps->Release();
    }
  }
  const HRESULT hr = o_draw_indexed(d, t, base, minv, numv, start, prims);
  if (grade && SUCCEEDED(hr)) {
    IDirect3DSurface9* rt = nullptr;
    if (SUCCEEDED(d->GetRenderTarget(0, &rt)) && rt) {
      ss_postfx_split(d, rt);  // does nothing when rt is not the final target or the frame is already split
      rt->Release();
    }
  }
  return hr;
}

// Slot `i` of `vt` pointed at `mine`; the original is taken once per vtable, so another module's wrap put over ours
// later is never taken as our original (that would loop).
template <typename Fn>
void Wrap(uint32_t* vt, int i, Fn mine, Fn* original, uint32_t** taken_from, const char* what) {
  const uint32_t m = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mine));
  if (*taken_from == vt) return;
  if (vt[i] != m) *original = reinterpret_cast<Fn>(static_cast<uintptr_t>(vt[i]));
  if (vt[i] == m || ss_write_word(&vt[i], m)) *taken_from = vt;
  else ss_log("[scenefx] cannot write %s's slot (error %lu)", what, GetLastError());
}

}  // namespace

// ------------------------------------------------------------------------------------------------------ helpers

bool SceneTarget(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** out) {
  return SUCCEEDED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, out, nullptr)) && *out;
}

bool SceneFormatOk(IDirect3DDevice9* d, D3DFORMAT f) {
  D3DDEVICE_CREATION_PARAMETERS cp = {};
  D3DDISPLAYMODE mode = {};
  IDirect3D9* d3d = nullptr;
  if (FAILED(d->GetCreationParameters(&cp)) || FAILED(d->GetDirect3D(&d3d)) || !d3d) return false;
  if (FAILED(d->GetDisplayMode(0, &mode))) mode.Format = D3DFMT_X8R8G8B8;
  const bool ok = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format,
                                                   D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_FILTER, D3DRTYPE_TEXTURE, f));
  d3d->Release();
  return ok;
}

void SceneSampler(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t, bool linear) {
  const DWORD filter = linear ? D3DTEXF_LINEAR : D3DTEXF_POINT;
  d->SetTexture(s, t);
  if (!t) return;
  d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
  d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
  d->SetSamplerState(s, D3DSAMP_MINFILTER, filter);
  d->SetSamplerState(s, D3DSAMP_MAGFILTER, filter);
  d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
  d->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, 0);
  d->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, 0);
  d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
}

void ScenePass(IDirect3DDevice9* d, IDirect3DSurface9* target, UINT w, UINT h, IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps) {
  struct V { float x, y, z, w, u, v; };
  const float dx = -1.0f / w, dy = 1.0f / h;  // half a pixel: texel centres meet pixel centres
  const V q[4] = {{-1 + dx, 1 + dy, 0, 1, 0, 0}, {1 + dx, 1 + dy, 0, 1, 1, 0}, {-1 + dx, -1 + dy, 0, 1, 0, 1}, {1 + dx, -1 + dy, 0, 1, 1, 1}};
  d->SetRenderTarget(0, target);  // also sets the viewport to the whole target
  d->SetVertexShader(vs);
  d->SetPixelShader(ps);
  d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
}

void ScenePass(IDirect3DDevice9* d, IDirect3DTexture9* target, UINT w, UINT h, IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps) {
  IDirect3DSurface9* s = nullptr;
  if (FAILED(target->GetSurfaceLevel(0, &s)) || !s) return;
  ScenePass(d, s, w, h, vs, ps);
  s->Release();
}

void SceneHistory::Release() {
  for (auto& x : t) SafeRelease(x);
  *this = SceneHistory();
}

IDirect3DTexture9* SceneHistory::Step(const SceneFrame& f, IDirect3DTexture9* now, UINT tw, UINT th, float share, float depth_at,
                                      IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps, bool depth_in_alpha) {
  D3DSURFACE_DESC desc = {};
  if (FAILED(now->GetLevelDesc(0, &desc))) return now;
  if (!t[0] || !t[1] || w != tw || h != th || fmt != desc.Format) {
    Release();
    if (!SceneTarget(f.d, tw, th, desc.Format, &t[0]) || !SceneTarget(f.d, tw, th, desc.Format, &t[1])) {
      Release();
      return now;
    }
    w = tw;
    h = th;
    fmt = desc.Format;
  }
  const bool past = f.has_last && turn != 0 && turn + 1 == f.turn;
  float c[28] = {1.0f / tw, 1.0f / th, float(f.dw), float(f.dh), 1.0f / f.proj[0], 1.0f / f.proj[5], f.proj[10], f.proj[14],
                 past ? share : 0.0f, depth_at, depth_in_alpha ? 1.0f : 0.0f, 0};
  memcpy(c + 12, f.last, sizeof f.last);
  f.d->SetPixelShaderConstantF(0, c, 7);
  SceneSampler(f.d, 0, now, false);
  SceneSampler(f.d, 7, t[cur], true);  // 1..4 are the effects' own and stay
  SceneSampler(f.d, 5, f.depth, false);
  cur ^= 1;
  ScenePass(f.d, t[cur], tw, th, vs, ps);
  SceneSampler(f.d, 0, nullptr, false);
  SceneSampler(f.d, 7, nullptr, false);
  turn = f.turn;
  return t[cur];
}

// ------------------------------------------------------------------------------------------------- the hook-ups

void ss_scenefx_register(const SceneFx& fx) {
  FxList& l = List();
  if (l.n == kMaxFx) return;
  int i = l.n++;
  for (; i > 0 && l.fx[i - 1].order > fx.order; --i) l.fx[i] = l.fx[i - 1];
  l.fx[i] = fx;
}

bool ss_scenefx_wanted() { return AnyActive(); }

void ss_scenefx_hook_device(void* vtable) {
  uint32_t* vt = static_cast<uint32_t*>(vtable);
  static uint32_t *rt_vt = nullptr, *di_vt = nullptr;
  Wrap(vt, kSetRenderTargetSlot, &SetRenderTargetHook, &o_set_render_target, &rt_vt, "SetRenderTarget");
  Wrap(vt, kDrawIndexedSlot, &DrawIndexedHook, &o_draw_indexed, &di_vt, "DrawIndexedPrimitive");
}

void ss_scenefx_before_reset() {
  const FxList& l = List();
  for (int i = 0; i < l.n; ++i) l.fx[i].release();
  ReleaseCopies();
  g_nseen = 0;
  g_gbuf_bound = false;
}

bool ss_scenefx_run(void* device, void* target) {
  static bool was_active = false;
  if (!AnyActive()) {
    g.has_last = false;
    if (was_active) ss_scenefx_before_reset();  // turned off in the menu: the memory back
    was_active = false;
    return false;
  }
  was_active = true;
  auto* d = static_cast<IDirect3DDevice9*>(device);
  auto* f = static_cast<IDirect3DSurface9*>(target);
  TakeDevice(d);
  D3DSURFACE_DESC desc = {}, dd = {};
  SceneFrame fr;
  bool taa = false;
  unsigned seq = 0;
  bool ok = SUCCEEDED(f->GetDesc(&desc)) && desc.MultiSampleType == D3DMULTISAMPLE_NONE && ss_scene_camera(fr.view, fr.proj, &seq, &taa);
  if (ok && !g.depth) g.depth = static_cast<IDirect3DTexture9*>(ss_scene_depth(desc.Width, desc.Height));
  // The depth must be the picture's: its shape, at its size or larger (supersampling).
  ok = ok && g.depth && SUCCEEDED(g.depth->GetLevelDesc(0, &dd)) && dd.Width >= desc.Width && dd.Height >= desc.Height &&
       std::fabs(float(dd.Width) * desc.Height / (float(dd.Height) * desc.Width) - 1.0f) < 0.01f;
  if (ok && !g.decl) {
    static const D3DVERTEXELEMENT9 kDecl[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                                              {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
                                              D3DDECL_END()};
    ok = SUCCEEDED(d->CreateVertexDeclaration(kDecl, &g.decl));
  }
  if (ok && !g.sb) ok = SUCCEEDED(d->CreateStateBlock(D3DSBT_ALL, &g.sb));
  if (!ok) {
    g.has_last = false;
    EndFrame();
    return false;
  }
  fr.d = d;
  fr.target = f;
  fr.w = desc.Width;
  fr.h = desc.Height;
  fr.depth = g.depth;
  fr.dw = dd.Width;
  fr.dh = dd.Height;
  auto gbuf = [&](int i) { return g.gbuf[i].fresh && g.gbuf[i].w == dd.Width && g.gbuf[i].h == dd.Height ? g.gbuf[i].t : nullptr; };
  fr.albedo = gbuf(0);
  fr.normal = gbuf(1);
  fr.light = gbuf(2);
  fr.turn = ++g.turn;
  fr.has_last = g.has_last && scenefx::Reproject(fr.view, g.last_view, g.last_proj, fr.last);
  memcpy(g.last_view, fr.view, sizeof fr.view);
  memcpy(g.last_proj, fr.proj, sizeof fr.proj);
  g.has_last = true;
  fr.phase = taa ? float(seq & 7u) : 0.0f;
  if (ss_deband_on())
    fr.dither = desc.Format == D3DFMT_A2R10G10B10 || desc.Format == D3DFMT_A2B10G10R10 ? 1.0f / 1023.0f
                : desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8     ? 1.0f / 255.0f
                                                                                      : 0.0f;

  ++ss_own_drawing;
  bool drawn = false;
  if (SUCCEEDED(g.sb->Capture())) {
    IDirect3DSurface9 *rt[4] = {}, *ds = nullptr;  // what a state block does not hold
    for (DWORD i = 0; i < 4; ++i) d->GetRenderTarget(i, &rt[i]);
    d->GetDepthStencilSurface(&ds);
    for (DWORD i = 1; i < 4; ++i)
      if (rt[i]) d->SetRenderTarget(i, nullptr);
    d->SetDepthStencilSurface(nullptr);
    for (DWORD s = 0; s < 8; ++s) d->SetTexture(s, nullptr);
    static const DWORD kStates[][2] = {
        {D3DRS_ZENABLE, D3DZB_FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_ALPHABLENDENABLE, FALSE},
        {D3DRS_SEPARATEALPHABLENDENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE},
        {D3DRS_TWOSIDEDSTENCILMODE, FALSE}, {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_FILLMODE, D3DFILL_SOLID},
        {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_CLIPPLANEENABLE, 0}, {D3DRS_COLORWRITEENABLE, 0xF},
        {D3DRS_SRGBWRITEENABLE, FALSE}, {D3DRS_FOGENABLE, FALSE}};
    for (const auto& s : kStates) d->SetRenderState(static_cast<D3DRENDERSTATETYPE>(s[0]), s[1]);
    d->SetVertexDeclaration(g.decl);
    const FxList& l = List();
    for (int i = 0; i < l.n; ++i) {
      if (!l.fx[i].active() || !CopyInto(d, &g.scene, f)) continue;
      fr.scene = g.scene.t;
      drawn = l.fx[i].run(fr) || drawn;
    }
    for (DWORD s = 0; s < 8; ++s) d->SetTexture(s, nullptr);
    if (rt[0]) d->SetRenderTarget(0, rt[0]);  // first: it resets the viewport, which the state block then puts back
    for (DWORD i = 1; i < 4; ++i)
      if (rt[i]) d->SetRenderTarget(i, rt[i]);
    d->SetDepthStencilSurface(ds);
    g.sb->Apply();
    for (auto& s : rt) SafeRelease(s);
    SafeRelease(ds);
  }
  --ss_own_drawing;
  EndFrame();
  return drawn;
}
