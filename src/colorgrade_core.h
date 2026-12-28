// Pure 3D LUT generation and .cube parser for colorgrade.cpp (unit-tested by test/colorgradetest.cpp).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ss_colorgrade {

enum Preset {
  kGame = 0,       // game's own per-track 3D LUT untouched
  kNeutral = 1,    // identity 3D LUT (removes the yellow/oversaturated track filter)
  kVivid = 2,      // bright, punchy warm daylight look
  kCinematic = 3,  // deeper shadows with subtle cool/warm split-toning, clean highlights
  kCustom = 4,     // neutral base + user sliders
  kLutFile = 5,    // external .cube 3D LUT file (sliders locked)
};

struct Params {
  int preset = kGame;
  int exposure = 0;       // -50..+50
  int contrast = 100;     // 50..150 (%)
  int highlights = 0;     // -50..+50
  int shadows = 0;        // -50..+50
  int gamma = 100;        // 50..150 (%)
  int saturation = 100;   // 50..150 (%)
  int vibrance = 0;       // -50..+50
  int temperature = 0;    // -50..+50 (negative = cooler, positive = warmer)
  int tint = 0;           // -50..+50 (negative = greener, positive = more magenta)
};

struct Lut3D {
  int size = 0;
  float domain_min[3] = {0.0f, 0.0f, 0.0f};
  float domain_max[3] = {1.0f, 1.0f, 1.0f};
  std::vector<float> rgb;  // size^3 * 3 floats; index = ((b * size + g) * size + r) * 3
};

inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

inline int ParsePreset(const char* s) {
  if (!s || !*s) return kGame;
  auto eq = [&](const char* lit) {
    const char* a = s;
    const char* b = lit;
    while (*a && *b) {
      char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + 32) : *a;
      if (ca != *b) return false;
      ++a;
      ++b;
    }
    return *a == 0 && *b == 0;
  };
  if (eq("neutral") || eq("off")) return kNeutral;
  if (eq("vivid")) return kVivid;
  if (eq("cinematic")) return kCinematic;
  if (eq("custom")) return kCustom;
  if (eq("lut") || eq("file")) return kLutFile;
  return kGame;
}

inline const char* PresetName(int p) {
  switch (p) {
    case kNeutral: return "neutral";
    case kVivid: return "vivid";
    case kCinematic: return "cinematic";
    case kCustom: return "custom";
    case kLutFile: return "lut";
    default: return "game";
  }
}

// Parse a standard Adobe / DaVinci Resolve .cube 3D LUT file.
// In .cube files, R varies fastest, then G, then B: index = (b * N + g) * N + r.
inline bool ParseCubeLut(const char* text, size_t len, Lut3D* out) {
  if (!text || !len || !out) return false;
  Lut3D tmp;
  const char* p = text;
  const char* end = text + len;
  while (p < end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (p >= end) break;
    const char* line_end = p;
    while (line_end < end && *line_end != '\n' && *line_end != '\r') ++line_end;
    if (*p == '#') {
      p = line_end;
      continue;
    }
    const size_t llen = static_cast<size_t>(line_end - p);
    auto starts = [&](const char* kw) {
      const size_t klen = std::strlen(kw);
      return llen >= klen && std::memcmp(p, kw, klen) == 0 && (llen == klen || p[klen] == ' ' || p[klen] == '\t');
    };
    if (starts("TITLE")) {
      p = line_end;
      continue;
    }
    if (starts("LUT_3D_SIZE")) {
      const int n = std::atoi(p + 11);
      if (n < 2 || n > 65) return false;
      tmp.size = n;
      tmp.rgb.reserve(static_cast<size_t>(n) * n * n * 3);
      p = line_end;
      continue;
    }
    if (starts("DOMAIN_MIN") || starts("DOMAIN_MAX")) {
      float* dst = starts("DOMAIN_MIN") ? tmp.domain_min : tmp.domain_max;
      char buf[128];
      const size_t ncopy = llen - 10 < sizeof(buf) - 1 ? llen - 10 : sizeof(buf) - 1;
      std::memcpy(buf, p + 10, ncopy);
      buf[ncopy] = 0;
      char* cur = buf;
      for (int k = 0; k < 3; ++k) {
        char* nxt = nullptr;
        const float v = std::strtof(cur, &nxt);
        if (nxt == cur || !std::isfinite(v)) return false;
        dst[k] = v;
        cur = nxt;
      }
      p = line_end;
      continue;
    }
    if (starts("LUT_1D_SIZE") || starts("LUT_1D_INPUT_RANGE") || starts("LUT_3D_INPUT_RANGE")) {
      p = line_end;
      continue;
    }
    // Numeric triplet: r g b
    char buf[128];
    const size_t ncopy = llen < sizeof(buf) - 1 ? llen : sizeof(buf) - 1;
    std::memcpy(buf, p, ncopy);
    buf[ncopy] = 0;
    char* cur = buf;
    float vals[3];
    bool ok = true;
    for (int k = 0; k < 3; ++k) {
      char* nxt = nullptr;
      vals[k] = std::strtof(cur, &nxt);
      if (nxt == cur || !std::isfinite(vals[k])) {
        ok = false;
        break;
      }
      cur = nxt;
    }
    if (ok) {
      tmp.rgb.push_back(vals[0]);
      tmp.rgb.push_back(vals[1]);
      tmp.rgb.push_back(vals[2]);
    }
    p = line_end;
  }
  if (tmp.size < 2) return false;
  const size_t expected = static_cast<size_t>(tmp.size) * tmp.size * tmp.size * 3;
  if (tmp.rgb.size() != expected) return false;
  *out = std::move(tmp);
  return true;
}

inline void SampleLut3D(const Lut3D& lut, float r, float g, float b, float* or_, float* og, float* ob) {
  const int n = lut.size;
  const auto norm = [&](float v, int ch) {
    const float span = lut.domain_max[ch] - lut.domain_min[ch];
    return Clamp01(span > 1e-6f ? (v - lut.domain_min[ch]) / span : v) * static_cast<float>(n - 1);
  };
  const float fx = norm(r, 0), fy = norm(g, 1), fz = norm(b, 2);
  const int x0 = std::min(static_cast<int>(fx), n - 1), x1 = std::min(x0 + 1, n - 1);
  const int y0 = std::min(static_cast<int>(fy), n - 1), y1 = std::min(y0 + 1, n - 1);
  const int z0 = std::min(static_cast<int>(fz), n - 1), z1 = std::min(z0 + 1, n - 1);
  const float tx = fx - x0, ty = fy - y0, tz = fz - z0;
  auto at = [&](int x, int y, int z, int c) {
    return lut.rgb[(static_cast<size_t>((z * n + y) * n + x) * 3) + c];
  };
  float out[3];
  for (int c = 0; c < 3; ++c) {
    const float c000 = at(x0, y0, z0, c), c100 = at(x1, y0, z0, c);
    const float c010 = at(x0, y1, z0, c), c110 = at(x1, y1, z0, c);
    const float c001 = at(x0, y0, z1, c), c101 = at(x1, y0, z1, c);
    const float c011 = at(x0, y1, z1, c), c111 = at(x1, y1, z1, c);
    const float c00 = c000 + (c100 - c000) * tx;
    const float c10 = c010 + (c110 - c010) * tx;
    const float c01 = c001 + (c101 - c001) * tx;
    const float c11 = c011 + (c111 - c011) * tx;
    const float c0 = c00 + (c10 - c00) * ty;
    const float c1 = c01 + (c11 - c01) * ty;
    out[c] = Clamp01(c0 + (c1 - c0) * tz);
  }
  *or_ = out[0];
  *og = out[1];
  *ob = out[2];
}

inline void ApplyWhiteBalance(float& r, float& g, float& b, float temp, float tint) {
  if (std::fabs(temp) < 1e-5f && std::fabs(tint) < 1e-5f) return;
  // Luma-preserving white balance shift: negative temp cools (reduces yellow), positive warms.
  const float luma_before = 0.2126f * r + 0.7152f * g + 0.0722f * b;
  const float wr = 1.0f + temp * 0.22f + tint * 0.10f;
  const float wg = 1.0f - tint * 0.16f;
  const float wb = 1.0f - temp * 0.22f + tint * 0.10f;
  r *= wr;
  g *= wg;
  b *= wb;
  const float luma_after = 0.2126f * r + 0.7152f * g + 0.0722f * b;
  if (luma_after > 1e-5f) {
    const float scale = luma_before / luma_after;
    r *= scale;
    g *= scale;
    b *= scale;
  }
  r = Clamp01(r);
  g = Clamp01(g);
  b = Clamp01(b);
}

// Effective slider values for built-in presets (single source of truth for both LUT math and menu display).
inline Params PresetParams(int preset) {
  Params p;
  p.preset = preset;
  switch (preset) {
    case kVivid:
      p.exposure = 20;
      p.highlights = 5;
      p.gamma = 95;
      p.saturation = 105;
      p.vibrance = 10;
      p.temperature = 10;
      p.tint = -5;
      break;
    case kCinematic:
      p.contrast = 110;
      p.highlights = -10;
      p.shadows = -10;
      p.gamma = 95;
      p.saturation = 90;
      p.vibrance = 10;
      p.temperature = -5;
      break;
    default:  // kNeutral / kCustom / kGame / kLutFile
      break;
  }
  return p;
}

inline void EvalColorGrade(const Params& p, const Lut3D* custom_lut, float r, float g, float b, float* or_, float* og, float* ob) {
  r = Clamp01(r);
  g = Clamp01(g);
  b = Clamp01(b);

  if (p.preset == kLutFile && custom_lut && custom_lut->size >= 2) {
    SampleLut3D(*custom_lut, r, g, b, &r, &g, &b);
    *or_ = r;
    *og = g;
    *ob = b;
    return;
  }

  // Built-in presets use their own fixed parameters (ignoring user's Custom sliders);
  // Custom uses the user's sliders directly on top of the neutral base.
  const Params eff = (p.preset == kCustom) ? p : PresetParams(p.preset);

  // 1. Exposure in linear light (physically accurate stops: +-50 = +-1.0 EV).
  if (eff.exposure != 0) {
    const float gain = std::pow(2.0f, static_cast<float>(eff.exposure) / 50.0f);
    auto exp_ch = [&](float c) {
      if (c <= 0.0f) return 0.0f;
      return std::pow(Clamp01(std::pow(c, 2.2f) * gain), 1.0f / 2.2f);
    };
    r = exp_ch(r);
    g = exp_ch(g);
    b = exp_ch(b);
  }

  // 2. Gamma (midtones).
  if (eff.gamma != 100) {
    const float exp = 100.0f / static_cast<float>(std::max(10, eff.gamma));
    r = std::pow(r, exp);
    g = std::pow(g, exp);
    b = std::pow(b, exp);
  }

  // 3. Shadows & Highlights (hue-preserving tonal lift/pull).
  if (eff.shadows != 0 || eff.highlights != 0) {
    const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    const float w_sh = (1.0f - l) * (1.0f - l);
    const float w_hi = l * l;
    const float delta = (static_cast<float>(eff.shadows) / 50.0f) * 0.28f * w_sh +
                        (static_cast<float>(eff.highlights) / 50.0f) * 0.28f * w_hi;
    if (l > 0.02f) {
      const float scale = std::max(0.0f, (l + delta) / l);
      r = Clamp01(r * scale);
      g = Clamp01(g * scale);
      b = Clamp01(b * scale);
    } else {
      r = Clamp01(r + delta);
      g = Clamp01(g + delta);
      b = Clamp01(b + delta);
    }
  }

  // 4. White balance (Temperature / Tint).
  if (eff.temperature != 0 || eff.tint != 0) {
    ApplyWhiteBalance(r, g, b, static_cast<float>(eff.temperature) / 50.0f, static_cast<float>(eff.tint) / 50.0f);
  }

  // 5. Contrast around midpoint 0.5.
  if (eff.contrast != 100) {
    const float c = static_cast<float>(eff.contrast) / 100.0f;
    r = Clamp01((r - 0.5f) * c + 0.5f);
    g = Clamp01((g - 0.5f) * c + 0.5f);
    b = Clamp01((b - 0.5f) * c + 0.5f);
  }

  // 6. Cinematic split-toning: subtle cool shadows, clean slightly warm highlights.
  if (p.preset == kCinematic) {
    const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    const float sh = (1.0f - l) * (1.0f - l);
    const float hi = l * l;
    r = Clamp01(r - 0.025f * sh + 0.015f * hi);
    g = Clamp01(g - 0.005f * sh + 0.005f * hi);
    b = Clamp01(b + 0.035f * sh - 0.010f * hi);
  }

  // 7. Vibrance (smart saturation: boosts muted colours more than already-saturated fire/reds).
  if (eff.vibrance != 0) {
    const float mx = std::max({r, g, b});
    const float mn = std::min({r, g, b});
    const float sat = mx - mn;
    const float amt = (static_cast<float>(eff.vibrance) / 50.0f) * 0.65f * (1.0f - sat);
    const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    r = Clamp01(l + (r - l) * (1.0f + amt));
    g = Clamp01(l + (g - l) * (1.0f + amt));
    b = Clamp01(l + (b - l) * (1.0f + amt));
  }

  // 8. Global Saturation.
  if (eff.saturation != 100) {
    const float s = static_cast<float>(eff.saturation) / 100.0f;
    const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    r = Clamp01(l + (r - l) * s);
    g = Clamp01(l + (g - l) * s);
    b = Clamp01(l + (b - l) * s);
  }

  *or_ = r;
  *og = g;
  *ob = b;
}

// Fill a 1024x32 D3DFMT_A8R8G8B8 unfolded 2D LUT strip (32 horizontal slices of 32x32, matching Split/Second's
// color_cube_color_cube_texture). Layout: row y (G), column z*32 + x (B slice, R).
inline void BuildColorStrip1024x32(const Params& p, const Lut3D* custom_lut, uint32_t* argb_out) {
  constexpr int N = 32;
  constexpr int W = N * N;
  constexpr float inv = 1.0f / 31.0f;
  for (int y = 0; y < N; ++y) {
    const float g = y * inv;
    uint32_t* row = argb_out + y * W;
    for (int z = 0; z < N; ++z) {
      const float b = z * inv;
      for (int x = 0; x < N; ++x) {
        float rr, gg, bb;
        EvalColorGrade(p, custom_lut, x * inv, g, b, &rr, &gg, &bb);
        const uint32_t r8 = static_cast<uint32_t>(rr * 255.0f + 0.5f);
        const uint32_t g8 = static_cast<uint32_t>(gg * 255.0f + 0.5f);
        const uint32_t b8 = static_cast<uint32_t>(bb * 255.0f + 0.5f);
        row[z * N + x] = 0xFF000000u | (r8 << 16) | (g8 << 8) | b8;
      }
    }
  }
}

}  // namespace ss_colorgrade
