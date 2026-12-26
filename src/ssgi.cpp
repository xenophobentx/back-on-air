// ssgi = off | low | medium | high (default off; SS_SSGI), ssgi_strength = 0..300 (percent, default 100): one bounce of
// diffuse light from what is in the picture. For developers: ssgi_gather = auto | half | checker | quarter (SS_SSGI_GATHER) and
// ssgi_view = off | light (SS_SSGI_VIEW), to compare the gather's sizes in the game. The shaders and what they do: ssgi_core.h. Where the pass runs in the
// frame and where its inputs come from: scenefx.h. All keys act at once from the settings menu while postfx.cpp's
// frame hooks are in.
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "scenefx.h"
#include "scenefx_core.h"
#include "shadercache.h"
#include "ss_shared.h"
#include "ssgi_core.h"

namespace {

volatile LONG g_quality = -1;  // -1: the conf is not read yet
volatile float g_strength = 1.0f;
volatile float g_saturation = 1.0f;
volatile LONG g_gather = 0;  // ParseGather
volatile LONG g_view = 0;    // 1: the bounced light alone

struct Res {
  std::shared_ptr<SsShaderJob> job;
  int quality = 0;  // the job's and the shaders'
  bool failed = false;
  IDirect3DVertexShader9* vs = nullptr;
  IDirect3DPixelShader9 *shrink_ps = nullptr, *mip_ps = nullptr, *gather_ps = nullptr, *unpack_ps = nullptr, *blur_ps = nullptr,
      *comp_ps = nullptr, *past_ps = nullptr;
  int made = 0;     // the quality the shader objects are of
  IDirect3DTexture9 *quarter = nullptr, *eighth = nullptr, *packed = nullptr, *a = nullptr, *b = nullptr;
  UINT w = 0, h = 0;  // the picture they are made for
  int divide = 0;     // and the gather's divisor (Preset)
  bool checker = false;
  SceneHistory past;
} g;

template <typename T>
void Drop(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

std::string Setting(const char* env, const char* key) {
  const char* e = getenv(env);
  return e ? std::string(e) : ss_conf(key);
}

int QualityNow() {
  if (g_quality < 0) {
    const std::string v = Setting("SS_SSGI", "ssgi");
    const int q = ss_ssgi::ParseQuality(v);
    if (q == ss_ssgi::SSGI_OFF && !v.empty() && v != "off") ss_log("[ssgi] ssgi = %s is not off, low, medium or high: off", v.c_str());
    g_strength = ss_ssgi::ParseStrength(Setting("SS_SSGI_STRENGTH", "ssgi_strength"));
    g_saturation = ss_ssgi::ParseSaturation(Setting("SS_SSGI_SATURATION", "ssgi_saturation"));
    g_gather = ss_ssgi::ParseGather(Setting("SS_SSGI_GATHER", "ssgi_gather"));
    g_view = Setting("SS_SSGI_VIEW", "ssgi_view") == "light";
    if (q) ss_log("[ssgi] %s, strength %.0f %%, colour %.0f %%", ss_ssgi::QualityName(q), g_strength * 100.0f, g_saturation * 100.0f);
    InterlockedCompareExchange(&g_quality, q, -1);
  }
  return static_cast<int>(g_quality);
}

bool Active() { return QualityNow() != ss_ssgi::SSGI_OFF; }

void ReleaseTargets() {
  Drop(g.quarter);
  Drop(g.eighth);
  Drop(g.packed);
  Drop(g.a);
  Drop(g.b);
  g.past.Release();
  g.w = g.h = 0;
  g.divide = 0;
  g.checker = false;
}

void Forget() {
  if (g.job) InterlockedExchange(&g.job->cancelled, 1);
  g = Res();
}

// The shaders for `q`. A change of quality keeps the old ones on screen until the worker has the new.
bool EnsureShaders(IDirect3DDevice9* d, int q) {
  if (g.quality != q) {
    if (g.job) InterlockedExchange(&g.job->cancelled, 1);
    g.job = std::make_shared<SsShaderJob>();
    g.job->tag = "[ssgi]";
    g.job->what = std::string("bounce light ") + ss_ssgi::QualityName(q);
    constexpr uint32_t kFast = 0, kOptimise3 = 1u << 15;  // D3DXSHADER_OPTIMIZATION_LEVEL1 (long loops), LEVEL3
    g.job->Add(kSceneQuadVs, "main", "vs_3_0", kOptimise3);
    g.job->Add(ss_ssgi::ShrinkShader(), "main", "ps_3_0", kOptimise3);
    g.job->Add(ss_ssgi::MipShader(), "main", "ps_3_0", kOptimise3);
    g.job->Add(ss_ssgi::GatherShader(q), "main", "ps_3_0", kFast);
    g.job->Add(ss_ssgi::UnpackShader(), "main", "ps_3_0", kOptimise3);
    g.job->Add(ss_ssgi::BlurShader(), "main", "ps_3_0", kOptimise3);
    g.job->Add(ss_ssgi::CompositeShader(), "main", "ps_3_0", kOptimise3);
    g.job->Add(scenefx::AccumulateShader(), "main", "ps_3_0", kOptimise3);
    ss_shader_submit(g.job);
    g.quality = q;
    g.failed = false;
  }
  if (g.job && g.job->Done()) {
    Drop(g.vs);
    Drop(g.shrink_ps);
    Drop(g.mip_ps);
    Drop(g.gather_ps);
    Drop(g.unpack_ps);
    Drop(g.blur_ps);
    Drop(g.comp_ps);
    Drop(g.past_ps);
    auto& it = g.job->items;
    auto code = [&](int i) { return it[i].code.empty() ? nullptr : reinterpret_cast<const DWORD*>(it[i].code.data()); };
    const bool ok = code(0) && code(1) && code(2) && code(3) && code(4) && code(5) && code(6) && code(7) &&
                    SUCCEEDED(d->CreateVertexShader(code(0), &g.vs)) && SUCCEEDED(d->CreatePixelShader(code(1), &g.shrink_ps)) &&
                    SUCCEEDED(d->CreatePixelShader(code(2), &g.mip_ps)) && SUCCEEDED(d->CreatePixelShader(code(3), &g.gather_ps)) &&
                    SUCCEEDED(d->CreatePixelShader(code(4), &g.unpack_ps)) && SUCCEEDED(d->CreatePixelShader(code(5), &g.blur_ps)) &&
                    SUCCEEDED(d->CreatePixelShader(code(6), &g.comp_ps)) && SUCCEEDED(d->CreatePixelShader(code(7), &g.past_ps));
    g.failed = !ok;
    g.made = q;
    if (ok) ss_log("[ssgi] shaders ready (%s)", ss_ssgi::QualityName(q));
    else ss_log("[ssgi] the shaders could not be made (%s); no bounce light", ss_ssgi::QualityName(q));
    g.job.reset();
  }
  return !g.failed && g.comp_ps;
}

bool Run(const SceneFrame& f) {
  if (!EnsureShaders(f.d, QualityNow())) return false;
  const int q = g.made;
  const ss_ssgi::Preset preset = ss_ssgi::PresetWith(q, static_cast<int>(g_gather));
  const UINT gw = ss_ssgi::Shrunk(f.w, preset.divide), gh = ss_ssgi::Shrunk(f.h, preset.divide);
  const UINT pw = ss_ssgi::Shrunk(gw, 2);  // packed checkerboard width
  const UINT qw = ss_ssgi::Shrunk(f.w, 4), qh = ss_ssgi::Shrunk(f.h, 4);
  const UINT ew = ss_ssgi::Shrunk(f.w, 8), eh = ss_ssgi::Shrunk(f.h, 8);
  const bool use_cb = preset.checker && gw >= 4;
  if (!g.quarter || !g.eighth || !g.a || !g.b || g.w != f.w || g.h != f.h || g.divide != preset.divide || g.checker != use_cb) {
    ReleaseTargets();
    const bool fp16 = SceneFormatOk(f.d, D3DFMT_A16B16G16R16F);
    if (!fp16 || !SceneTarget(f.d, qw, qh, D3DFMT_A16B16G16R16F, &g.quarter) ||
        !SceneTarget(f.d, ew, eh, D3DFMT_A16B16G16R16F, &g.eighth) ||
        !SceneTarget(f.d, gw, gh, D3DFMT_A16B16G16R16F, &g.a) || !SceneTarget(f.d, gw, gh, D3DFMT_A16B16G16R16F, &g.b) ||
        (use_cb && !SceneTarget(f.d, pw, gh, D3DFMT_A16B16G16R16F, &g.packed))) {
      ReleaseTargets();
      static bool said = false;
      if (!said) ss_log("[ssgi] the A16B16G16R16F targets could not be made for %ux%u; no bounce light", f.w, f.h);
      said = true;
      return false;
    }
    g.w = f.w;
    g.h = f.h;
    g.divide = preset.divide;
    g.checker = use_cb;
    ss_log("[ssgi] %s: gathered at %ux%u%s for %ux%u (depth %ux%u), normals from the %s, albedo from the %s", ss_ssgi::QualityName(q), gw,
           gh, use_cb ? " (checkerboard)" : "", f.w, f.h, f.dw, f.dh, f.normal ? "G-buffer" : "depth", f.albedo ? "G-buffer" : "picture");
  }
  IDirect3DDevice9* d = f.d;
  // Static Bayer pattern avoids per-frame boiling; only the checkerboard parity alternates so SceneHistory averages both halves.
  const float parity = use_cb ? float(f.turn & 1u) : 0.0f;
  auto constants = [&](float sx, float sy, float sz) {
    float c[28];
    ss_ssgi::Constants(c, f.view, f.proj, gw, gh, f.dw, f.dh, q, parity, g_strength, f.normal != nullptr, f.albedo != nullptr, sx, sy, sz);
    d->SetPixelShaderConstantF(0, c, 7);
  };
  SceneSampler(d, 1, f.albedo, false);
  SceneSampler(d, 2, f.normal, false);
  SceneSampler(d, 5, f.depth, false);
  constants(1.0f / f.w, 1.0f / f.h, 0.0f);
  SceneSampler(d, 0, f.scene, true);
  ScenePass(d, g.quarter, qw, qh, g.vs, g.shrink_ps);
  constants(0.5f / qw, 0.5f / qh, 0.0f);
  SceneSampler(d, 0, g.quarter, false);  // POINT: quarter.a carries depth; +/-0.5 texel hits the 2x2 block
  ScenePass(d, g.eighth, ew, eh, g.vs, g.mip_ps);
  constants(1.0f / qw, 1.0f / qh, use_cb ? 1.0f : 0.0f);
  SceneSampler(d, 0, g.quarter, false);  // POINT: quarter.a carries linear depth, must not filter across edges
  SceneSampler(d, 3, g.eighth, true);    // LINEAR: pre-filtered far radiance
  if (use_cb) ScenePass(d, g.packed, pw, gh, g.vs, g.gather_ps);
  else ScenePass(d, g.a, gw, gh, g.vs, g.gather_ps);
  SceneSampler(d, 3, nullptr, false);
  if (use_cb) {
    constants(1.0f / pw, 0.0f, 0.0f);
    SceneSampler(d, 0, g.packed, false);
    ScenePass(d, g.a, gw, gh, g.vs, g.unpack_ps);
  }
  float wide = 1.0f;
  for (int i = 0; i < preset.rounds; ++i, wide *= 2.0f) {
    constants(wide / gw, 0.0f, 0.0f);
    SceneSampler(d, 0, g.a, false);
    ScenePass(d, g.b, gw, gh, g.vs, g.blur_ps);
    constants(0.0f, wide / gh, 0.0f);
    SceneSampler(d, 0, g.b, false);
    ScenePass(d, g.a, gw, gh, g.vs, g.blur_ps);
  }
  IDirect3DTexture9* done = g.past.Step(f, g.a, gw, gh, ss_ssgi::kPast, 0.25f, g.vs, g.past_ps, true);
  constants(g_saturation, g_view ? 1.0f : 0.0f, f.dither);
  SceneSampler(d, 0, f.scene, false);
  SceneSampler(d, 4, done, false);
  ScenePass(d, f.target, f.w, f.h, g.vs, g.comp_ps);
  SceneSampler(d, 0, nullptr, false);
  SceneSampler(d, 4, nullptr, false);
  return true;
}

const SceneFxRegistrar g_fx({"ssgi", 10, SCENE_NEEDS_ALBEDO | SCENE_NEEDS_NORMAL, Active, Run, ReleaseTargets, Forget});

}  // namespace

bool ss_ssgi_apply(const char* key, const char* value) {
  if (!ss_postfx_hooked()) return false;
  const std::string v = value ? value : "";
  QualityNow();  // the conf first, so that it cannot overwrite this later
  if (!strcmp(key, "ssgi")) InterlockedExchange(&g_quality, ss_ssgi::ParseQuality(v));
  else if (!strcmp(key, "ssgi_strength")) g_strength = ss_ssgi::ParseStrength(v);
  else if (!strcmp(key, "ssgi_saturation")) g_saturation = ss_ssgi::ParseSaturation(v);
  else if (!strcmp(key, "ssgi_gather")) InterlockedExchange(&g_gather, ss_ssgi::ParseGather(v));
  else if (!strcmp(key, "ssgi_view")) InterlockedExchange(&g_view, v == "light");
  else return false;
  return true;
}
