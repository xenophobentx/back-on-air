// Pure CTAB parser and HLSL generator for modern tone mapping (tonemap.cpp, tested by test/tonemaptest.cpp).
//
// Split/Second lights each race into a 16-bit float HDR buffer and runs one full-screen tone mapper pass
// (`SSFilmicToneMapper` or `SSToneMapper`, optionally with `SSBloomAdd_tex` / `SSBloomAdd_Curve`) into an 8-bit
// target before colour grading and Scaleform UI. Replacing that pass's pixel shader (the mblur.cpp route: compiled
// off-thread via shadercache.cpp) lets us apply modern filmic tone mapping directly on the float HDR scene before
// 8-bit clipping, with zero extra render passes and zero extra VRAM:
//
//   tonemap = game | aces | agx | agx_punchy   (default: game)   SS_TONEMAP
//
// Modes:
//   * game:    untouched (hook exits immediately with zero work)
//   * aces:    Stephen Hill's fitted ACES (sRGB -> AP1 -> RRT+ODT -> sRGB): cinematic contrast and warm highlight roll-off
//   * agx:     Troy Sobotka's AgX (base look): clean, hue-preserving highlight desaturation without doubling the LUT's contrast
//   * agx_punchy: AgX with Sobotka's Punchy look (more contrast and saturation)
//
// Exposure is anchored to the game's own mid-grey (L = 0.18) using the track's live tone-mapper constants so day,
// sunset, night and tunnel tracks stay at their authored brightness while gaining smooth highlight roll-off.
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace tonemap {

enum Mode {
  kGame = 0,
  kAces = 1,
  kAgx = 2,
  kAgxPunchy = 3,
};

inline Mode ParseMode(const std::string& raw) {
  std::string s;
  for (char c : raw) {
    if (!std::isspace(static_cast<unsigned char>(c))) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (s == "aces" || s == "aces_filmic") return kAces;
  if (s == "agx") return kAgx;
  if (s == "agx_punchy" || s == "punchy") return kAgxPunchy;
  return kGame;
}

inline const char* ModeName(int m) {
  switch (m) {
    case kAces: return "aces";
    case kAgx: return "agx";
    case kAgxPunchy: return "agx_punchy";
    default: return "game";
  }
}

struct Layout {
  bool filmic = false;     // true: SSFilmicToneMapper; false: SSToneMapper (Reinhard)
  bool encoded = false;    // true: shader gamma-encodes oC0 itself (exp/pow); false: hardware sRGB write
  int r_consts = -1;       // SSFilmicToneMapper_Consts or SSToneMapper_Consts
  int r_consts2 = -1;      // SSFilmicToneMapper_Consts2 (filmic white point)
  int r_curve = -1;        // SSBloomAdd_Curve (optional)
  int s_scene = -1;        // PosUVUVPassThru_texture (lit HDR scene)
  int s_adapt = -1;        // AveLum (optional)
  int s_bloom = -1;        // SSBloomAdd_tex (optional)

  bool operator==(const Layout& o) const {
    return filmic == o.filmic && encoded == o.encoded && r_consts == o.r_consts && r_consts2 == o.r_consts2 &&
           r_curve == o.r_curve && s_scene == o.s_scene && s_adapt == o.s_adapt && s_bloom == o.s_bloom;
  }
};

constexpr uint32_t kPs30 = 0xFFFF0300u;
constexpr uint32_t kEnd = 0x0000FFFFu;
constexpr uint32_t kComment = 0x0000FFFEu;
constexpr uint32_t kCtab = 0x42415443u;  // 'CTAB'
constexpr uint32_t kExp = 0x000Eu, kPow = 0x0020u, kExpp = 0x004Eu;
constexpr uint32_t kDcl = 0x001Fu, kDef = 0x0051u, kDefb = 0x002Fu, kDefi = 0x0030u;

inline uint32_t RegType(uint32_t r) { return ((r >> 28) & 7u) | ((r >> 8) & 0x18u); }

// Inspects ps_3_0 bytecode and extracts the tone mapper's register layout. Returns false for non-tone-mapper shaders
// or shaders with unsupported extra samplers.
inline bool ParseLayout(const uint32_t* code, size_t n, Layout* out) {
  if (!code || n < 2 || code[0] != kPs30 || !out) return false;
  Layout l;
  bool filmic = false, plain = false, ctab_found = false;
  int other_samplers = 0, last_other_sampler = -1;

  for (size_t i = 1; i < n;) {
    const uint32_t op = code[i];
    if (op == kEnd) break;
    if ((op & 0xFFFFu) != kComment) break;
    const size_t words = (op >> 16) & 0x7FFFu;
    if (words >= 8 && i + 1 + words <= n && code[i + 1] == kCtab) {
      ctab_found = true;
      const uint8_t* t = reinterpret_cast<const uint8_t*>(&code[i + 2]);
      const size_t size = (words - 1) * 4;
      uint32_t count = 0, info = 0;
      std::memcpy(&count, t + 12, 4);
      std::memcpy(&info, t + 16, 4);
      if (info > size) break;
      const size_t max_entries = (size - info) / 20;
      for (size_t k = 0; k < count && k < max_entries; ++k) {
        const uint8_t* e = t + info + k * 20;
        uint32_t name = 0;
        uint16_t reg_set = 0, reg_idx = 0;
        std::memcpy(&name, e + 0, 4);
        std::memcpy(&reg_set, e + 4, 2);
        std::memcpy(&reg_idx, e + 6, 2);
        if (name >= size || !std::memchr(t + name, 0, size - name)) continue;
        const char* s = reinterpret_cast<const char*>(t + name);
        const bool flt = reg_set == 2, smp = reg_set == 3;
        if (flt && !std::strcmp(s, "SSFilmicToneMapper_Consts")) {
          l.r_consts = reg_idx;
          filmic = true;
        } else if (flt && !std::strcmp(s, "SSFilmicToneMapper_Consts2")) {
          l.r_consts2 = reg_idx;
        } else if (smp && !std::strcmp(s, "SSFilmicToneMapper_AveLum")) {
          l.s_adapt = reg_idx;
        } else if (flt && !std::strcmp(s, "SSToneMapper_Consts")) {
          l.r_consts = reg_idx;
          plain = true;
        } else if (smp && !std::strcmp(s, "SSToneMapper_AveLum")) {
          l.s_adapt = reg_idx;
          plain = true;
        } else if (flt && !std::strcmp(s, "SSBloomAdd_Curve")) {
          l.r_curve = reg_idx;
        } else if (smp && !std::strcmp(s, "SSBloomAdd_tex")) {
          l.s_bloom = reg_idx;
        } else if (smp && !std::strcmp(s, "PosUVUVPassThru_texture")) {
          l.s_scene = reg_idx;
        } else if (smp) {
          ++other_samplers;
          last_other_sampler = reg_idx;
        }
      }
      break;
    }
    i += 1 + words;
  }

  if (!ctab_found || (!filmic && !plain)) return false;
  if (l.s_scene < 0) {
    if (other_samplers == 1) {
      l.s_scene = last_other_sampler;
    } else {
      return false;
    }
  } else if (other_samplers > 0) {
    // Unknown extra sampler (e.g. a combined effect shader): leave to the game.
    return false;
  }

  l.filmic = filmic;
  if (l.r_consts < 0 || (l.filmic && l.r_consts2 < 0)) return false;
  if (l.s_bloom >= 0 && l.r_curve < 0) return false;

  // Detect whether the original shader gamma-encodes oC0 itself (exp / expp / pow writing oC0), as deband.cpp does.
  for (size_t i = 1; i < n;) {
    const uint32_t op = code[i];
    if (op == kEnd) break;
    if ((op & 0xFFFFu) == kComment) {
      i += 1 + ((op >> 16) & 0x7FFFu);
      continue;
    }
    const uint32_t c = op & 0xFFFFu;
    const uint32_t len = (op >> 24) & 0xFu;
    if (i + len >= n) return false;
    if (c != kDcl && c != kDef && c != kDefi && c != kDefb && len >= 1) {
      const uint32_t dst = code[i + 1];
      if ((dst & 0x80000000u) && RegType(dst) == 8 && (dst & 0x7FFu) == 0) {
        if (c == kExp || c == kExpp || c == kPow) l.encoded = true;
      }
    }
    i += 1 + len;
  }

  *out = l;
  return true;
}

// Generates a ps_3_0 HLSL replacement shader for the given tone mapper layout, mode, and deband setting.
inline std::string Source(const Layout& l, Mode mode, bool deband) {
  char buf[512];
  std::string s;
  s.reserve(4096);

  std::snprintf(buf, sizeof buf, "sampler2D s_scene : register(s%d);\n", l.s_scene);
  s += buf;
  if (l.s_adapt >= 0) {
    std::snprintf(buf, sizeof buf, "sampler2D s_adapt : register(s%d);\n", l.s_adapt);
    s += buf;
  }
  if (l.s_bloom >= 0) {
    std::snprintf(buf, sizeof buf, "sampler2D s_bloom : register(s%d);\n", l.s_bloom);
    s += buf;
  }
  std::snprintf(buf, sizeof buf, "float4 c_consts : register(c%d);\n", l.r_consts);
  s += buf;
  if (l.filmic && l.r_consts2 >= 0) {
    std::snprintf(buf, sizeof buf, "float4 c_consts2 : register(c%d);\n", l.r_consts2);
    s += buf;
  }
  if (l.s_bloom >= 0 && l.r_curve >= 0) {
    std::snprintf(buf, sizeof buf, "float4 c_curve : register(c%d);\n", l.r_curve);
    s += buf;
  }

  s += R"(
// Stephen Hill's fitted ACES (sRGB -> AP1 -> RRT+ODT -> sRGB).
float3 ToneMapACES(float3 color) {
  static const float3x3 ACESInputMat = float3x3(
    0.59719, 0.35458, 0.04823,
    0.07600, 0.90834, 0.01566,
    0.02840, 0.13383, 0.83777
  );
  static const float3x3 ACESOutputMat = float3x3(
     1.60475, -0.53108, -0.07367,
    -0.10208,  1.10813, -0.00605,
    -0.00327, -0.07276,  1.07602
  );
  float3 v = mul(ACESInputMat, color);
  float3 a = v * (v + 0.0245786) - 0.000090537;
  float3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
  v = a / b;
  return saturate(mul(ACESOutputMat, v));
}

// Troy Sobotka's AgX (Benjamin Wrensch minimal polynomial approximation, base look).
float3 AgxDefaultContrastApprox(float3 x) {
  float3 x2 = x * x;
  float3 x4 = x2 * x2;
  return + 15.5     * x4 * x2
         - 40.14    * x4 * x
         + 31.96    * x4
         - 6.868    * x2 * x
         + 0.4298   * x2
         + 0.1191   * x
         - 0.00232;
}

float3 ToneMapAgX(float3 color, bool punchy) {
  static const float3x3 agx_mat = float3x3(
    0.842479062253094, 0.0784335999999992, 0.0792237451477643,
    0.0423282422610123, 0.878468636469772, 0.0791661274605434,
    0.0423756549057051, 0.0784336, 0.879142973793104
  );
  static const float3x3 agx_mat_inv = float3x3(
     1.19687900512017,  -0.0980208811401368, -0.0990297440797205,
    -0.0528968517574562, 1.15190312990417,   -0.0989611768448433,
    -0.0529716355144438,-0.0980434501171241,  1.15107367264116
  );
  float3 val = mul(agx_mat, max(color, 1e-10));
  val = clamp(log2(val), -12.47393, 4.026069);
  val = (val - (-12.47393)) / (4.026069 - (-12.47393));
  val = AgxDefaultContrastApprox(val);
  if (punchy) {
    // Punchy look in AgX inset space; luma is taken after the power so greys stay neutral.
    val = pow(max(val, 1e-10), 1.35);
    float luma = dot(val, float3(0.2125, 0.7154, 0.0721));
    val = luma + 1.25 * (val - luma);
  }
  val = saturate(mul(agx_mat_inv, val));
  return pow(max(val, 1e-10), 2.2);
}

)";

  if (deband) {
    s += R"(
float Ign(float2 p) { return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715)))); }
float4 main(float4 uv : TEXCOORD0, float2 vp : VPOS) : COLOR {
)";
  } else {
    s += "float4 main(float4 uv : TEXCOORD0) : COLOR {\n";
  }

  s += "  float4 sc = tex2D(s_scene, uv.xy);\n";
  if (l.s_adapt >= 0) {
    s += "  float e = tex2D(s_adapt, float2(0.5, 0.5)).r;\n";
  } else {
    s += "  float e = 1.0;\n";
  }
  s += "  float k = (e * c_consts.x - 1.0) * c_consts.y + 1.0;\n";
  s += "  float3 c = max(k * sc.rgb, 0.0);\n";

  // Anchor mid-grey (L = 0.18) to the game's own per-track curve so overall brightness stays faithful.
  if (l.filmic) {
    s += "  float ln18 = pow(0.18, max(c_consts.z, 0.1));\n";
    s += "  float g_mid = c_consts2.x * ln18 / max(ln18 + c_consts.w, 1e-4);\n";
  } else {
    s += "  float z = max(c_consts.z, 1e-4);\n";
    s += "  float g_mid = 0.18 * (1.0 + 0.18 / z) / 1.18;\n";
  }
  s += "  float match = clamp(g_mid / 0.18, 0.5, 2.2);\n";
  s += "  c *= match;\n";

  // Per-operator mid-grey compensation so each curve maps 0.18 -> ~0.18 (matching the game's brightness).
  if (mode == kAces) {
    s += "  float3 tm = ToneMapACES(c * 1.46);\n";
  } else {
    // 0.82 / 1.43 make L = 0.18 come out as 0.18 for the base and the Punchy look (the latter's power darkens mid-tones).
    s += mode == kAgxPunchy ? "  float3 tm = ToneMapAgX(c * 1.43, true);\n" : "  float3 tm = ToneMapAgX(c * 0.82, false);\n";
  }

  if (l.s_bloom >= 0) {
    s += "  float3 bl = max(tex2D(s_bloom, uv.zw).rgb, 0.0);\n";
    s += "  float3 bp = saturate(exp2(log2(max(bl, 1e-6)) * c_curve.x));\n";
    s += "  tm = saturate(tm * (1.0 - bp) + bp);\n";
  }

  if (l.encoded) {
    s += "  tm = pow(max(tm, 1e-6), 1.0 / 2.2);\n";
    if (deband) {
      s += "  tm += (Ign(vp) - 0.5) / 255.0;\n";
    }
  } else {
    if (deband) {
      s += "  float3 step_lin = max(2.2749 * pow(max(tm, 1e-6), 1.0 / 1.714286), 1.0 / 12.92);\n";
      s += "  tm += step_lin * ((Ign(vp) - 0.5) / 255.0);\n";
    }
  }

  s += "  return float4(saturate(tm), sc.a);\n";
  s += "}\n";
  return s;
}

}  // namespace tonemap
