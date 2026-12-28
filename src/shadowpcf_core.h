// Pure PS 3.0 bytecode helpers for upgrading Split/Second's 8-tap rotated Poisson shadow PCF:
//   - soft 16-tap / 32-tap Vogel disk + Interleaved Gradient Noise (keeps soft world-space penumbra)
//   - crisp exact 1-texel 3x3..6x6 bilinear PCF (zero noise, zero shimmer)
#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace shadowpcf {

enum FilterMode : int {
  kFilterGame = 0,  // original 8-tap rotated Poisson (ShadowMap_texRotate)
  kFilter16 = 1,    // 16-tap Vogel disk + Interleaved Gradient Noise (IGN)
  kFilter32 = 2,    // 32-tap Vogel disk + Interleaved Gradient Noise (IGN)
  kFilterPcf = 3,   // exact 1-texel 3x3..6x6 bilinear PCF (zero noise, zero shimmer)
};

inline int ParseFilter(const std::string& v) {
  if (v == "game" || v == "off" || v == "false" || v == "0" || v == "8") return kFilterGame;
  if (v == "16" || v == "soft" || v == "1") return kFilter16;
  if (v == "32" || v == "ultra" || v == "2") return kFilter32;
  if (v == "pcf" || v == "crisp" || v == "clean" || v == "3") return kFilterPcf;
  return kFilter16;  // default: 16-tap Vogel + IGN (soft physical penumbra, Deck-friendly, much cleaner than stock)
}

inline const char* FilterLabel(int mode) {
  switch (mode) {
    case kFilter16: return "16-tap Vogel IGN";
    case kFilter32: return "32-tap Vogel IGN";
    case kFilterPcf: return "crisp bilinear PCF";
    default: return "game (8-tap)";
  }
}

struct Tap2 {
  float x, y;
};

// Vogel disk (golden-angle spiral) normalized to unit radius (matching ShadowMap_Poisson's [-1, 1] scale).
inline std::vector<Tap2> MakeVogelDisk(int n) {
  std::vector<Tap2> out;
  if (n <= 0) return out;
  out.reserve(static_cast<size_t>(n));
  constexpr float kGoldenAngle = 2.39996322972865332f;  // pi * (3 - sqrt(5))
  for (int i = 0; i < n; ++i) {
    const float r = std::sqrt((static_cast<float>(i) + 0.5f) / static_cast<float>(n));
    const float theta = static_cast<float>(i) * kGoldenAngle;
    out.push_back({r * std::cos(theta), r * std::sin(theta)});
  }
  return out;
}

// Detected 8-tap INTZ shadow PCF block inside a ps_3_0 shader.
struct PcfBlock {
  bool valid = false;
  size_t start_word = 0;      // word offset of first instruction reading ShadowMap_Poisson
  size_t end_word = 0;        // word offset of the final `add` combining the two 4-tap dp4s
  size_t after_end_word = 0;  // word offset of the instruction immediately after end_word
  uint32_t rot_reg = 0;       // temp register holding 2x2 rotated+scaled basis (xy = e1, zw = e2)
  bool has_invw = false;      // true: Variant A (base_uv = uv_tok * invw_tok, z = z_src0 * z_src1); false: Variant B
  uint32_t uv_tok = 0;        // source token for shadow UV (normalized so .xy = (u, v))
  uint32_t invw_tok = 0;      // source token for 1/w (Variant A only)
  uint32_t z_src0 = 0;        // depth compare src0 (Variant A: r2.z; Variant B: -r1.w)
  uint32_t z_src1 = 0;        // depth compare src1 (Variant A: -r2.w; Variant B: unused)
  uint32_t smap_reg = 0;      // sampler register index for INTZ shadow map (typically s6)
  uint32_t out_dst = 0;       // destination token of the final shadow factor (e.g. r2.z or r0.x)
};

inline uint32_t RegType(uint32_t r) { return ((r >> 28) & 7u) | ((r >> 8) & 0x18u); }

inline uint32_t ExtractUvTok(uint32_t uv_tok, uint32_t dst_tok) {
  const uint32_t mask = (dst_tok >> 16) & 0xFu;
  const uint32_t sw = (uv_tok >> 16) & 0xFFu;
  // Pick the two source swizzle lanes that correspond to the two written lanes of dst (typically .xy=3 or .yz=6).
  uint32_t c_u = sw & 3u, c_v = (sw >> 2) & 3u;
  if (mask == 6u) {  // .yz
    c_u = (sw >> 2) & 3u;
    c_v = (sw >> 4) & 3u;
  } else if (mask == 12u) {  // .zw
    c_u = (sw >> 4) & 3u;
    c_v = (sw >> 6) & 3u;
  }
  return (uv_tok & ~0x00FF0000u) | ((c_u | (c_v << 2) | (c_v << 4) | (c_v << 6)) << 16);
}

inline int BilinearGridIndex(float softness) {
  // Maps shadow_softness (0.75 / 1.0 / 1.25 / 1.5) to exact 1-texel bilinear PCF grid index:
  //   1 -> 3x3 (9 taps), 2 -> 4x4 (16 taps), 3 -> 5x5 (25 taps), 4 -> 6x6 (36 taps).
  // Step is ALWAYS exactly 1.0 real atlas texel so POINT reads never skip texels or shimmer on motion.
  if (softness <= 0.85f) return 1;
  if (softness <= 1.10f) return 2;
  if (softness <= 1.35f) return 3;
  return 4;
}

inline int BilinearGridSize(int grid_idx) {
  return (grid_idx >= 1 && grid_idx <= 4) ? (grid_idx + 2) : 0;
}

inline bool IsBroadcastSwizzle(uint32_t tok) {
  const uint32_t sw = (tok >> 16) & 0xFFu;
  const uint32_t c0 = sw & 3u;
  return ((sw >> 2) & 3u) == c0 && ((sw >> 4) & 3u) == c0 && ((sw >> 6) & 3u) == c0;
}

// Scans a ps_3_0 program for the game's 8-tap INTZ Poisson PCF block.
// Leaves A8R8G8B8 fallback shaders (which unpack depth via mad+frc+sub+dp3) untouched (valid = false).
inline PcfBlock FindPcfBlock(const std::vector<uint32_t>& code, int poisson_reg) {
  PcfBlock b;
  if (poisson_reg < 0 || poisson_reg > 216 || code.size() < 2 || code[0] != 0xFFFF0300u) return b;

  struct Ins {
    size_t off;
    uint32_t c;
    uint32_t len;
  };
  std::vector<Ins> ins;
  ins.reserve(code.size() / 4);
  for (size_t i = 1; i < code.size();) {
    const uint32_t op = code[i];
    if (op == 0x0000FFFFu) break;
    const uint32_t c = op & 0xFFFFu;
    if (c == 0xFFFEu) {
      i += 1 + ((op >> 16) & 0x7FFFu);
      continue;
    }
    const uint32_t l = (op >> 24) & 0xFu;
    if (i + l >= code.size()) return b;
    ins.push_back({i, c, l});
    i += 1 + l;
  }

  constexpr uint32_t kAdd = 0x02, kMad = 0x04, kMul = 0x05, kDp4 = 0x09, kDcl = 0x1F;
  constexpr uint32_t kTexld = 0x42, kDef = 0x51, kCmp = 0x58, kTexldl = 0x5F;

  int first_p = -1, last_p = -1;
  for (int i = 0; i < static_cast<int>(ins.size()); ++i) {
    if (ins[i].c == kDcl || ins[i].c == kDef) continue;
    for (uint32_t k = 1; k <= ins[i].len; ++k) {
      const uint32_t r = code[ins[i].off + k];
      if ((r & 0x80000000u) && RegType(r) == 2u) {
        const int rn = static_cast<int>(r & 0x7FFu);
        if (rn >= poisson_reg && rn < poisson_reg + 8) {
          if (first_p < 0) first_p = i;
          last_p = i;
        }
      }
    }
  }
  if (first_p < 0 || last_p <= first_p) return b;

  int smap_reg = -1, n_smap_tex = 0, cmp_cnt = 0, dp4_cnt = 0, end_idx = -1, depth_idx = -1;
  for (int i = last_p + 1; i < static_cast<int>(ins.size()) && i < last_p + 45; ++i) {
    const auto& x = ins[i];
    if ((x.c == kTexldl || x.c == kTexld) && x.len >= 3 && RegType(code[x.off + 3]) == 10u) {
      const int s = static_cast<int>(code[x.off + 3] & 0x7FFu);
      if (smap_reg < 0) smap_reg = s;
      if (s == smap_reg) ++n_smap_tex;
    } else if (x.c == kCmp && x.len == 4) {
      ++cmp_cnt;
      if (depth_idx < 0 && i > 0) depth_idx = i - 1;
    } else if (x.c == kDp4 && cmp_cnt == 2) {
      ++dp4_cnt;
    } else if (x.c == kAdd && dp4_cnt == 2 && x.len == 3) {
      end_idx = i;
      break;
    }
  }
  if (n_smap_tex != 8 || cmp_cnt != 2 || dp4_cnt != 2 || end_idx < 0 || depth_idx < 0 || smap_reg < 0) return b;

  // Decode Variant A (first=mul, next=mad, depth=mad) vs Variant B (first=mad, depth=add).
  const auto& f0 = ins[first_p];
  const auto& d0 = ins[depth_idx];
  if (f0.c == kMul && f0.len == 3 && first_p + 1 < static_cast<int>(ins.size()) && ins[first_p + 1].c == kMad &&
      ins[first_p + 1].len == 4 && d0.c == kMad && d0.len == 4) {
    const uint32_t s0 = code[f0.off + 2], s1 = code[f0.off + 3];
    const uint32_t rot_tok = (RegType(s0) == 0u) ? s0 : (RegType(s1) == 0u) ? s1 : 0u;
    if (!rot_tok) return b;
    const auto& f1 = ins[first_p + 1];
    b.rot_reg = rot_tok & 0x7FFu;
    b.has_invw = true;
    b.uv_tok = ExtractUvTok(code[f1.off + 2], code[f1.off + 1]);
    b.invw_tok = code[f1.off + 3];
    b.z_src0 = code[d0.off + 2];
    b.z_src1 = code[d0.off + 3];
  } else if (f0.c == kMad && f0.len == 4 && d0.c == kAdd && d0.len == 3) {
    const uint32_t s0 = code[f0.off + 2], s1 = code[f0.off + 3], s2 = code[f0.off + 4];
    const uint32_t rot_tok = (RegType(s1) == 0u) ? s1 : (RegType(s0) == 0u) ? s0 : 0u;
    if (!rot_tok || RegType(s2) != 0u) return b;
    b.rot_reg = rot_tok & 0x7FFu;
    b.has_invw = false;
    b.uv_tok = ExtractUvTok(s2, code[f0.off + 1]);
    const uint32_t a0 = code[d0.off + 2], a1 = code[d0.off + 3];
    if (IsBroadcastSwizzle(a0))
      b.z_src0 = a0;
    else if (IsBroadcastSwizzle(a1))
      b.z_src0 = a1;
    else
      return b;
  } else {
    return b;
  }

  b.smap_reg = static_cast<uint32_t>(smap_reg);
  b.out_dst = code[ins[end_idx].off + 1];
  b.start_word = ins[first_p].off;
  b.end_word = ins[end_idx].off;
  b.after_end_word = b.end_word + 1 + ins[end_idx].len;
  b.valid = true;
  return b;
}

}  // namespace shadowpcf
