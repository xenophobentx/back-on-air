// Shadow smoothing: the sun shadow's hand-over from one cascade to the next as a dithered band instead of a line.
// The port's key, values and default (its SHADOW SMOOTHING row):
//   shadow_smoothing = off | on | high   (default high since 2026-11-13; the band 0.25 / 0.4 of each split)   SS_SHADOW_SMOOTHING
//
// What the title does (the same on PC and on the console; reverse engineering of the Steam build 385319, run-time VAs):
// the sun shadow is three cascades of 1024 x 1024 texels in one atlas. The fit (0x8950C0 at HIGH, 0x898D70 at MEDIUM)
// takes for each cascade a sphere around its slice of the view, with the radius of its first fit kept (cascade
// +0x748) and the light's projection moved to whole texels (the projected origin truncated to the texel grid,
// 0x897F72..0x898095 / 0x8995DC): the maps themselves are stable while driving. What moves is the line where one
// cascade gives way to the next: the shaders that read the shadow (the deferred sun pass and the forward ones) pick
// the cascade per pixel by its view depth against ShadowMap_SplitDists (x and y the first two splits, z the shadow's
// range; for example `if_lt depth, c40.x` in the deferred pass). The first split is 25 to 35 m ahead of the camera
// (split weight 0.8 or 0.7 by camera type), so a band where a sharp shadow turns into a coarse one runs along in front
// of the car and every shadow it crosses changes its look at once.
//
// What this does: every pixel shader the game sets that has ShadowMap_SplitDists in its constant table (the
// bytecode's CTAB; 18 of the PC's shaders, all ps_3_0, none with relative addressing) is replaced, at
// SetPixelShader (slot 107 of the device's vtable, in d3d9.dll's memory), by a variant made on first use: a few
// instructions in front put the splits into a free temporary, x and y moved towards the camera by up to the band's
// share of themselves by an interleaved gradient noise of the pixel position (fixed in screen space), and every read
// of the constant reads that temporary instead. Over the band before each split the finer cascade gives way to the
// next one in a growing share of the pixels: a dithered transition. Towards the camera, not away from it as the
// port's last form does: a cascade's map is the square around a sphere through its slice's far corners (its first
// fit's radius), so past the far split it covers the middle of the picture but not its sides (at 25 m with a 70
// degree view, 1.25 times the split is already outside at the edges, where the atlas's next tile would be read); the
// next, much larger cascade covers the band before the split everywhere. z and w (the range and the fade) are left
// as they are. Off: nothing is hooked; the menu switches between on and high at once,
// and to off (the game's shader again) while the hook is in.
//
// Softness and TAA's tap rotation (this patch's own key):
//   shadow_softness = 0.75 | console | 1.25 | 1.5   (console)   SS_SHADOW_SOFTNESS
// The readers take 8 Poisson taps (ShadowMap_Poisson) in the INTZ atlas, compare each with the receiver's depth and
// average: 9 shades. The taps are turned per pixel by an angle from ShadowMap_texRotate (s5) read at the screen
// position times the depth, range-reduced and put through one sincos, and scaled by ShadowMap_FilterScale of the
// cascade: 1.56 / 1024 x (1, 2/3, 1/3) in the race (the tweak 0xD4786C over the map's 1024 texels). The same variant
// reads that register times live.x and, before that sincos, turns the angle by live.y - 0.5 of a full turn
// (frac(angle / 2 pi + live.y) * 2 pi - pi), where live is a free float constant the hook sets every time it binds
// the variant. live.y moves only in frames TAA draws jittered (postfx.cpp), so TAA's history sees the 8 taps at many
// angles; elsewhere it is 0.5, the game's angle. The depth bias (in the cascade matrices) is not scaled. In the
// race's 18 readers: 12 deferred and forward ones with the rotation (one sincos each, after the s5 read), 4 forward
// ones with the radius and no rotation, 2 with the splits only.
#include <windows.h>
#include <d3d9.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "menu.h"
#include "shadowpcf_core.h"
#include "ss_shared.h"

namespace {

constexpr uintptr_t kRenderer = 0xD64708;  // renderer; the device is renderer+0x578 (as patch.cpp)
constexpr uint32_t kRendererDevice = 0x578;
constexpr int kCreatePixelShaderSlot = 106, kSetPixelShaderSlot = 107;
constexpr float kBands[3] = {0.0f, 0.25f, 0.4f};  // off, on, high: the share of each split (the port's values)

volatile int g_level = 0;  // 0 off, 1 on, 2 high
volatile float g_softness = 1.0f;  // shadow_softness: the filter radius's factor (1 = console)
volatile int g_filter = shadowpcf::kFilter16;  // shadow_filter: 0 game (8), 1 soft (16), 2 ultra (32), 3 crisp (PCF)
bool g_rotate = false;              // aa = taa / taa_high at start (and SS_SHADOW_ROTATE not 0): TAA's per-frame tap rotation
bool g_said_rotation = false;
int g_ab_n = 0, g_ab_phase = -1;  // test aid SS_SHADOW_AB_AT (seconds after the hook's first call)
DWORD g_ab_at[2] = {}, g_ab_t0 = 0;
IDirect3DDevice9* g_dev = nullptr;
using SetPixelShaderFn = HRESULT(__stdcall*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using CreatePixelShaderFn = HRESULT(__stdcall*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
SetPixelShaderFn g_set_ps = nullptr;
CreatePixelShaderFn g_create_ps = nullptr;

// ------------------------------------------------------------------ shader bytecode (shader model 3)

constexpr uint32_t kTemp = 0x80000000, kConst = 0xA0000000, kSampler = 0xA0000800, kMisc = 0x90001000;  // register parameter tokens
constexpr uint32_t kX = 0, kY = 1, kZ = 2, kW = 3;
constexpr uint32_t Dst(uint32_t reg, uint32_t mask) { return reg | (mask << 16); }
constexpr uint32_t Src(uint32_t reg, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  return reg | ((a | (b << 2) | (c << 4) | (d << 6)) << 16);
}
constexpr uint32_t Op(uint32_t code, uint32_t params) { return code | (params << 24); }
constexpr uint32_t kMov = 1, kAdd = 2, kMad = 4, kMul = 5, kDp4 = 9, kFrc = 0x13, kDcl = 0x1F, kDef = 0x51, kDefi = 0x30,
                   kDefb = 0x2F, kCmp = 0x58;
constexpr uint32_t kSincos = 0x25, kTexld = 0x42, kTexldl = 0x5F;
constexpr uint32_t kCtab = 0x42415443;  // 'CTAB'

uint32_t RegType(uint32_t r) { return ((r >> 28) & 7) | ((r >> 8) & 0x18); }
uint32_t Bits(float f) {
  uint32_t v;
  memcpy(&v, &f, 4);
  return v;
}

// The register a parameter of the shader's constant table (the bytecode's CTAB) is bound to, or -1. set: 2 a float
// constant, 3 a sampler.
int CtabRegister(const std::vector<uint32_t>& code, const char* want, uint16_t want_set) {
  const size_t want_len = strlen(want) + 1;
  for (size_t i = 1; i < code.size();) {
    const uint32_t op = code[i];
    if (op == 0x0000FFFF) break;
    if ((op & 0xFFFF) != 0xFFFE) {
      i += 1 + ((op >> 24) & 0xF);
      continue;
    }
    const size_t words = (op >> 16) & 0x7FFF;
    if (words >= 8 && i + 1 + words <= code.size() && code[i + 1] == kCtab) {
      const uint8_t* t = reinterpret_cast<const uint8_t*>(&code[i + 2]);
      const size_t size = (words - 1) * 4;
      uint32_t count, info;
      memcpy(&count, t + 12, 4);
      memcpy(&info, t + 16, 4);
      for (uint32_t k = 0; k < count && info + (k + 1) * 20 <= size; ++k) {
        const uint8_t* c = t + info + k * 20;
        uint32_t name;
        uint16_t set, index;
        memcpy(&name, c, 4);
        memcpy(&set, c + 4, 2);
        memcpy(&index, c + 6, 2);
        if (set == want_set && name + want_len <= size && memcmp(t + name, want, want_len) == 0) return index;
      }
      return -1;
    }
    i += 1 + words;
  }
  return -1;
}

// What a shader that reads the sun shadow names: the splits, the filter radius per cascade, the Poisson disk, the rotation noise.
struct Regs {
  int split = -1;    // ShadowMap_SplitDists (float constant)
  int filter = -1;   // ShadowMap_FilterScale (float constant)
  int poisson = -1;  // ShadowMap_Poisson (8 float constants)
  int rotate = -1;   // ShadowMap_texRotate (sampler)
};

Regs ShadowRegs(const std::vector<uint32_t>& code) {
  Regs r;
  r.split = CtabRegister(code, "ShadowMap_SplitDists", 2);
  r.filter = CtabRegister(code, "ShadowMap_FilterScale", 2);
  r.poisson = CtabRegister(code, "ShadowMap_Poisson", 2);
  r.rotate = CtabRegister(code, "ShadowMap_texRotate", 3);
  return r;
}

// A variant: what it carries and the free constant it reads at run time (-1: none; the hook sets it at every bind).
// Variant slot encoding for shadow_filter:
//   0 = game (8-tap), 1 = 16-tap Vogel IGN, 2 = 32-tap Vogel IGN, 3..6 = exact 1-texel 3x3 / 4x4 / 5x5 / 6x6 bilinear PCF.
constexpr int kFilterSlots = 7;

int FilterSlotOf(int filter_mode, float softness) {
  if (filter_mode == shadowpcf::kFilter16) return 1;
  if (filter_mode == shadowpcf::kFilter32) return 2;
  if (filter_mode == shadowpcf::kFilterPcf) return 2 + shadowpcf::BilinearGridIndex(softness);  // 3..6
  return 0;
}

struct Made {
  std::vector<uint32_t> code;  // empty: no variant (refused, or nothing to change)
  bool refused = false;        // the shader could not take it (else nothing applied to it)
  int band_from = -1, filter_from = -1, sincos_at = -1, live = -1, fslot = 0;
};

// The variant. band >= 0: the splits read from a temporary with x and y times 1 - band * noise (shadow smoothing).
// ext: the filter radius read times live.x (shadow_softness) and the taps' rotation angle turned by live.y - 0.5 of a
// full turn before its sincos (TAA's per-frame rotation; live.y = 0.5 leaves it as it is).
// fslot: 0 = game, 1 = 16-tap Vogel + IGN, 2 = 32-tap Vogel + IGN, 3..6 = exact 1-texel 3x3..6x6 bilinear PCF.
Made MakeVariant(const std::vector<uint32_t>& code, const Regs& regs, float band, bool ext, int fslot, int atlas_scale) {
  Made m;
  const bool want_band = band >= 0.0f && regs.split >= 0 && regs.split < 224;
  const bool want_filter = ext && regs.filter >= 0 && regs.filter < 224;
  const bool want_rot = ext && regs.rotate >= 0 && regs.rotate < 16;
  const int vogel_n = (fslot == 1) ? 16 : (fslot == 2) ? 32 : 0;
  const int grid_n = (fslot >= 3 && fslot <= 6) ? (fslot) : 0;  // 3..6
  const shadowpcf::PcfBlock pcf =
      ((vogel_n > 0 || grid_n > 0) && regs.poisson >= 0) ? shadowpcf::FindPcfBlock(code, regs.poisson)
                                                         : shadowpcf::PcfBlock{};
  const bool do_vogel = pcf.valid && vogel_n > 0;
  const bool do_bilinear = pcf.valid && grid_n > 0;
  const bool do_pcf = do_vogel || do_bilinear;
  const bool do_zero_rot = do_bilinear && regs.rotate >= 0 && regs.rotate < 16;
  const bool do_ign_rot = do_vogel && regs.rotate >= 0 && regs.rotate < 16;
  const bool need_sincos = want_rot || do_zero_rot || do_ign_rot;
  if (!want_band && !want_filter && !need_sincos && !do_pcf) return m;
  m.refused = true;
  if (code.size() < 2 || code[0] != 0xFFFF0300) return m;
  bool temp_used[32] = {}, const_used[224] = {}, vpos = false, ended = false, rotate_read = false;
  size_t at = 0;  // the first instruction after the declarations and definitions
  size_t sincos = 0;  // the sincos that turns the rotation noise into the taps' sine and cosine
  for (size_t i = 1; i < code.size();) {
    const uint32_t op = code[i];
    if (op == 0x0000FFFF) {
      ended = true;
      break;
    }
    if ((op & 0xFFFF) == 0xFFFE) {
      i += 1 + ((op >> 16) & 0x7FFF);
      continue;
    }
    const uint32_t c = op & 0xFFFF, len = (op >> 24) & 0xF;
    if (!at && c != kDcl && c != kDef && c != kDefi && c != kDefb) at = i;
    if (i + len >= code.size()) return m;
    if (c == kDef) {
      if (RegType(code[i + 1]) == 2 && (code[i + 1] & 0x7FF) < 224) const_used[code[i + 1] & 0x7FF] = true;
    } else if (c == kDcl) {
      if (len >= 2 && RegType(code[i + 2]) == 17 && (code[i + 2] & 0x7FF) == 0) vpos = true;
    } else if (c != kDefi && c != kDefb) {
      // texld / texldl from the rotation sampler (its third token), then the first sincos with one plain source
      if ((c == kTexld || c == kTexldl) && len >= 3 && RegType(code[i + 3]) == 10 &&
          (code[i + 3] & 0x7FF) == static_cast<uint32_t>(regs.rotate))
        rotate_read = true;
      if (c == kSincos && rotate_read && !sincos && len == 2 && !(code[i + 2] & 0x2000)) sincos = i;
      for (uint32_t k = 1; k <= len; ++k) {
        const uint32_t r = code[i + k];
        if (!(r & 0x80000000)) continue;
        const uint32_t type = RegType(r), num = r & 0x7FF;
        if (type == 2 && num < 224) {
          const_used[num] = true;
          if (r & 0x2000) return m;  // relative addressing of a float constant: left alone
        }
        if (type == 0 && num < 32) temp_used[num] = true;
      }
    }
    i += 1 + len;
  }
  if (!ended || !at) return m;
  if (need_sincos && !sincos) return m;  // the rotation is not where the known readers have it

  const int tap_consts = do_vogel ? (vogel_n / 2) : 0;
  const bool need_rot_tmp = (want_rot && !do_zero_rot) || do_ign_rot;
  const bool need_kr = need_rot_tmp;
  const bool need_live = want_filter || (want_rot && !do_zero_rot);
  const bool need_ign_c = do_ign_rot;
  const bool need_vpos = want_band || do_ign_rot;

  // Free registers, from the top.
  std::vector<int> temps, consts;
  const int need_t = int(want_band) + int(want_filter) + int(need_rot_tmp) + (do_bilinear ? 6 : (do_vogel ? 4 : 0));
  const int need_c = (want_band ? 2 : 0) + (need_kr ? 1 : 0) + (need_live ? 1 : 0) + (need_ign_c ? 1 : 0) +
                     (do_bilinear ? 4 : (do_vogel ? (1 + tap_consts) : 0));
  for (int i = 31; i >= 0 && static_cast<int>(temps.size()) < need_t; --i)
    if (!temp_used[i]) temps.push_back(i);
  for (int i = 223; i >= 0 && static_cast<int>(consts.size()) < need_c; --i)
    if (!const_used[i]) consts.push_back(i);
  if (static_cast<int>(temps.size()) < need_t || static_cast<int>(consts.size()) < need_c) return m;

  int ti = 0, ci = 0;
  const int t_band = want_band ? temps[ti++] : -1;
  const int t_filter = want_filter ? temps[ti++] : -1;
  const int t_rot = need_rot_tmp ? temps[ti++] : -1;
  const int t_uv = do_pcf ? temps[ti++] : -1;
  const int t_s = do_pcf ? temps[ti++] : -1;
  const int t_d = do_pcf ? temps[ti++] : -1;
  const int t_acc = do_pcf ? temps[ti++] : -1;
  const int t_wx = do_bilinear ? temps[ti++] : -1;
  const int t_f = do_bilinear ? temps[ti++] : -1;

  const int k0 = want_band ? consts[ci++] : -1;
  const int k1 = want_band ? consts[ci++] : -1;
  const int kr = need_kr ? consts[ci++] : -1;
  const int live = need_live ? consts[ci++] : -1;
  const int k_ign = need_ign_c ? consts[ci++] : -1;
  const int c_cfg = do_pcf ? consts[ci++] : -1;
  const int c_atlas = do_bilinear ? consts[ci++] : -1;
  const int c_off0 = do_bilinear ? consts[ci++] : -1;
  const int c_off1 = do_bilinear ? consts[ci++] : -1;
  std::vector<int> c_taps;
  if (tap_consts > 0) {
    c_taps.reserve(static_cast<size_t>(tap_consts));
    for (int i = 0; i < tap_consts; ++i) c_taps.push_back(consts[ci++]);
  }

  // The definitions and the declaration first, then the instructions.
  std::vector<uint32_t> add;
  if (want_band) {
    add.insert(add.end(), {
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(k0), 15), Bits(0.06711056f), Bits(0.00583715f), Bits(52.9829189f), Bits(-band),
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(k1), 15), Bits(1.0f), 0, 0, 0,
    });
  }
  if (need_ign_c) {
    add.insert(add.end(), {
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(k_ign), 15), Bits(0.06711056f), Bits(0.00583715f), Bits(52.9829189f), 0,
    });
  }
  if (need_kr)
    add.insert(add.end(), {Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(kr), 15), Bits(0.159154943f), Bits(6.28318548f),
                           Bits(-3.14159274f), 0});
  if (do_bilinear) {
    const float aw = 1024.0f * static_cast<float>(atlas_scale > 0 ? atlas_scale : 1);
    const float ah = 3072.0f * static_cast<float>(atlas_scale > 0 ? atlas_scale : 1);
    const float inv_norm = 1.0f / static_cast<float>((grid_n - 1) * (grid_n - 1));
    const float odd_shift = (grid_n & 1) ? 0.5f : 0.0f;  // odd grids (3x3, 5x5) center at floor(uv*W)+0.5
    add.insert(add.end(), {
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(c_cfg), 15), Bits(1.0f), Bits(0.0f), Bits(inv_norm), Bits(odd_shift - 0.5f),
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(c_atlas), 15), Bits(aw), Bits(ah), Bits(1.0f / aw), Bits(1.0f / ah),
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(c_off0), 15), Bits(-2.0f), Bits(-1.0f), Bits(0.0f), Bits(1.0f),
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(c_off1), 15), Bits(2.0f), Bits(3.0f), Bits(0.5f), 0,
    });
  } else if (do_vogel) {
    add.insert(add.end(), {
        Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(c_cfg), 15), Bits(1.0f), Bits(0.0f), Bits(1.0f / static_cast<float>(vogel_n)), 0,
    });
    const std::vector<shadowpcf::Tap2> disk = shadowpcf::MakeVogelDisk(vogel_n);
    for (int i = 0; i < tap_consts; ++i) {
      add.insert(add.end(), {
          Op(kDef, 5), Dst(kConst | static_cast<uint32_t>(c_taps[i]), 15),
          Bits(disk[2 * i].x), Bits(disk[2 * i].y), Bits(disk[2 * i + 1].x), Bits(disk[2 * i + 1].y),
      });
    }
  }
  if (need_vpos && !vpos) add.insert(add.end(), {Op(kDcl, 2), 0x80000000, Dst(kMisc, 3)});

  if (want_band) {
    const uint32_t s = kTemp | static_cast<uint32_t>(t_band), c0 = kConst | static_cast<uint32_t>(k0),
                   c1 = kConst | static_cast<uint32_t>(k1), sp = kConst | static_cast<uint32_t>(regs.split), pos = kMisc;
    add.insert(add.end(), {
        // s.x = frac(52.98 * frac(dot(vPos.xy, (0.0671, 0.00584)))): the interleaved gradient noise, 0 .. 1
        Op(kMul, 3), Dst(s, 3), Src(pos, kX, kY, kY, kY), Src(c0, kX, kY, kY, kY),
        Op(kAdd, 3), Dst(s, 1), Src(s, kX, kX, kX, kX), Src(s, kY, kY, kY, kY),
        Op(kFrc, 2), Dst(s, 1), Src(s, kX, kX, kX, kX),
        Op(kMul, 3), Dst(s, 1), Src(s, kX, kX, kX, kX), Src(c0, kZ, kZ, kZ, kZ),
        Op(kFrc, 2), Dst(s, 1), Src(s, kX, kX, kX, kX),
        // s.x = 1 - band * noise; s.xy = the first two splits times it; s.zw the range and the fade as they are
        Op(kMad, 4), Dst(s, 1), Src(s, kX, kX, kX, kX), Src(c0, kW, kW, kW, kW), Src(c1, kX, kX, kX, kX),
        Op(kMul, 3), Dst(s, 3), Src(sp, kX, kY, kY, kY), Src(s, kX, kX, kX, kX),
        Op(kMov, 2), Dst(s, 12), Src(sp, kX, kY, kZ, kW),
    });
  }
  if (want_filter) {  // f = the filter radius of each cascade times live.x
    const uint32_t f = kTemp | static_cast<uint32_t>(t_filter), fc = kConst | static_cast<uint32_t>(regs.filter),
                   lv = kConst | static_cast<uint32_t>(live);
    add.insert(add.end(), {Op(kMul, 3), Dst(f, 15), Src(fc, kX, kY, kZ, kW), Src(lv, kX, kX, kX, kX)});
  }
  m.code.assign(code.begin(), code.begin() + static_cast<ptrdiff_t>(at));
  m.code.insert(m.code.end(), add.begin(), add.end());

  // The shader's own instructions: every read of the splits' or the filter's register made a read of its temporary;
  // at sincos: replace with fixed angle 0 (clean), IGN angle (smooth/ultra), or TAA-turned angle (game);
  // at pcf.start_word: replace the 8-tap Poisson block with 16-tap / 24-tap Vogel disk PCF.
  for (size_t i = at; i < code.size();) {
    const uint32_t op = code[i];
    if (op == 0x0000FFFF) {
      m.code.push_back(op);
      break;
    }
    const uint32_t c = op & 0xFFFF;
    const size_t n = c == 0xFFFE ? ((op >> 16) & 0x7FFF) : ((op >> 24) & 0xF);
    const bool regs_here = c != 0xFFFE && c != kDef && c != kDefi && c != kDefb && c != kDcl;

    if (do_pcf && i == pcf.start_word) {
      const uint32_t uv = kTemp | static_cast<uint32_t>(t_uv);
      const uint32_t s_reg = kTemp | static_cast<uint32_t>(t_s);
      const uint32_t d_reg = kTemp | static_cast<uint32_t>(t_d);
      const uint32_t cfg = kConst | static_cast<uint32_t>(c_cfg);
      const uint32_t smap = Src(kSampler | pcf.smap_reg, kX, kY, kZ, kW);
      const uint32_t acc = kTemp | static_cast<uint32_t>(t_acc);

      // Compute base shadow UV in uv.xy and negated receiver depth in uv.z once.
      if (pcf.has_invw) {
        m.code.insert(m.code.end(), {
            Op(kMul, 3), Dst(uv, 3), pcf.uv_tok, pcf.invw_tok,
            Op(kMul, 3), Dst(uv, 4), pcf.z_src0, pcf.z_src1,
        });
      } else {
        m.code.insert(m.code.end(), {
            Op(kMov, 2), Dst(uv, 3), pcf.uv_tok,
            Op(kMov, 2), Dst(uv, 4), pcf.z_src0,
        });
      }

      if (do_vogel) {
        // 16-tap or 32-tap Vogel disk PCF in the game's world-space ShadowMap_FilterScale radius.
        const uint32_t rot = kTemp | pcf.rot_reg;
        const int groups = vogel_n / 4;
        for (int g = 0; g < groups; ++g) {
          for (int j = 0; j < 4; ++j) {
            const int k = g * 4 + j;
            const uint32_t ctap = kConst | static_cast<uint32_t>(c_taps[k / 2]);
            const uint32_t cx = (k & 1) ? kZ : kX;
            const uint32_t cy = (k & 1) ? kW : kY;
            m.code.insert(m.code.end(), {
                Op(kMad, 4), Dst(s_reg, 3), Src(rot, kX, kY, kY, kY), Src(ctap, cx, cx, cx, cx), Src(uv, kX, kY, kY, kY),
                Op(kMad, 4), Dst(s_reg, 3), Src(rot, kZ, kW, kW, kW), Src(ctap, cy, cy, cy, cy), Src(s_reg, kX, kY, kY, kY),
                Op(kMov, 2), Dst(s_reg, 12), Src(cfg, kY, kY, kY, kY),
                Op(kTexldl, 3), Dst(s_reg, 15), Src(s_reg, kX, kY, kZ, kW), smap,
                Op(kMov, 2), Dst(d_reg, 1u << j), Src(s_reg, kX, kX, kX, kX),
            });
          }
          m.code.insert(m.code.end(), {
              Op(kAdd, 3), Dst(d_reg, 15), Src(d_reg, kX, kY, kZ, kW), Src(uv, kZ, kZ, kZ, kZ),
              Op(kCmp, 4), Dst(d_reg, 15), Src(d_reg, kX, kY, kZ, kW), Src(cfg, kX, kX, kX, kX), Src(cfg, kY, kY, kY, kY),
          });
          if (g == 0) {
            m.code.insert(m.code.end(), {Op(kDp4, 3), Dst(acc, 1), Src(d_reg, kX, kY, kZ, kW), Src(cfg, kZ, kZ, kZ, kZ)});
          } else {
            m.code.insert(m.code.end(), {
                Op(kDp4, 3), Dst(s_reg, 1), Src(d_reg, kX, kY, kZ, kW), Src(cfg, kZ, kZ, kZ, kZ),
                Op(kAdd, 3), Dst(acc, 1), Src(acc, kX, kX, kX, kX), Src(s_reg, kX, kX, kX, kX),
            });
          }
        }
        m.code.insert(m.code.end(), {Op(kMov, 2), pcf.out_dst, Src(acc, kX, kX, kX, kX)});
      } else {
        const uint32_t wx = kTemp | static_cast<uint32_t>(t_wx);
        const uint32_t f_reg = kTemp | static_cast<uint32_t>(t_f);
        const uint32_t atl = kConst | static_cast<uint32_t>(c_atlas);
        const uint32_t off0 = kConst | static_cast<uint32_t>(c_off0);  // (-2, -1, 0, +1)
        const uint32_t off1 = kConst | static_cast<uint32_t>(c_off1);  // (+2, +3, 0.5, 0)
        constexpr uint32_t kNeg = 0x01000000u;

        auto off_tok = [&](int d) -> uint32_t {
          if (d == -2) return Src(off0, kX, kX, kX, kX);
          if (d == -1) return Src(off0, kY, kY, kY, kY);
          if (d == 0) return Src(off0, kZ, kZ, kZ, kZ);
          if (d == 1) return Src(off0, kW, kW, kW, kW);
          if (d == 2) return Src(off1, kX, kX, kX, kX);
          return Src(off1, kY, kY, kY, kY);
        };

        // Exact 1-texel NxN bilinear PCF (N = 3, 4, 5, or 6):
        m.code.insert(m.code.end(), {
            Op(kMad, 4), Dst(s_reg, 3), Src(uv, kX, kY, kY, kY), Src(atl, kX, kY, kY, kY), Src(cfg, kW, kW, kW, kW),
            Op(kFrc, 2), Dst(s_reg, 3), Src(s_reg, kX, kY, kY, kY),
            Op(kMad, 4), Dst(uv, 3), Src(s_reg, kX, kY, kY, kY) | kNeg, Src(atl, kZ, kW, kW, kW), Src(uv, kX, kY, kY, kY),
        });
        if (grid_n & 1) {
          m.code.insert(m.code.end(), {
              Op(kMad, 4), Dst(uv, 3), Src(off1, kZ, kZ, kZ, kZ), Src(atl, kZ, kW, kW, kW), Src(uv, kX, kY, kY, kY),
          });
        }
        m.code.insert(m.code.end(), {
            Op(kAdd, 3), Dst(f_reg, 1), Src(cfg, kX, kX, kX, kX), Src(s_reg, kX, kX, kX, kX) | kNeg,
            Op(kMov, 2), Dst(f_reg, 2), Src(s_reg, kX, kX, kX, kX),
            Op(kAdd, 3), Dst(f_reg, 4), Src(cfg, kX, kX, kX, kX), Src(s_reg, kY, kY, kY, kY) | kNeg,
            Op(kMov, 2), Dst(f_reg, 8), Src(s_reg, kY, kY, kY, kY),
            Op(kMov, 2), Dst(wx, 1), Src(f_reg, kX, kX, kX, kX),
            Op(kMov, 2), Dst(wx, 2), Src(cfg, kX, kX, kX, kX),
            Op(kMov, 2), Dst(wx, 4), (grid_n == 3) ? Src(f_reg, kY, kY, kY, kY) : Src(cfg, kX, kX, kX, kX),
            Op(kMov, 2), Dst(wx, 8),
            (grid_n == 3) ? Src(cfg, kY, kY, kY, kY) : (grid_n == 4) ? Src(f_reg, kY, kY, kY, kY) : Src(cfg, kX, kX, kX, kX),
        });

        const int d_min = -(grid_n - 1) / 2;
        const int g0_cnt = grid_n < 4 ? grid_n : 4;
        for (int r = 0; r < grid_n; ++r) {
          const int dy = d_min + r;
          m.code.insert(m.code.end(), {
              Op(kMad, 4), Dst(uv, 8), off_tok(dy), Src(atl, kW, kW, kW, kW), Src(uv, kY, kY, kY, kY),
          });
          for (int c_i = 0; c_i < g0_cnt; ++c_i) {
            m.code.insert(m.code.end(), {
                Op(kMad, 4), Dst(s_reg, 1), off_tok(d_min + c_i), Src(atl, kZ, kZ, kZ, kZ), Src(uv, kX, kX, kX, kX),
                Op(kMov, 2), Dst(s_reg, 2), Src(uv, kW, kW, kW, kW),
                Op(kMov, 2), Dst(s_reg, 12), Src(cfg, kY, kY, kY, kY),
                Op(kTexldl, 3), Dst(s_reg, 15), Src(s_reg, kX, kY, kZ, kW), smap,
                Op(kMov, 2), Dst(d_reg, 1u << c_i), Src(s_reg, kX, kX, kX, kX),
            });
          }
          if (g0_cnt == 3) m.code.insert(m.code.end(), {Op(kMov, 2), Dst(d_reg, 8), Src(cfg, kY, kY, kY, kY)});
          m.code.insert(m.code.end(), {
              Op(kAdd, 3), Dst(d_reg, 15), Src(d_reg, kX, kY, kZ, kW), Src(uv, kZ, kZ, kZ, kZ),
              Op(kCmp, 4), Dst(d_reg, 15), Src(d_reg, kX, kY, kZ, kW), Src(cfg, kX, kX, kX, kX), Src(cfg, kY, kY, kY, kY),
              Op(kDp4, 3), Dst(acc, 1), Src(d_reg, kX, kY, kZ, kW), Src(wx, kX, kY, kZ, kW),
          });
          if (grid_n > 4) {
            const int rem = grid_n - 4;
            for (int c_i = 0; c_i < rem; ++c_i) {
              m.code.insert(m.code.end(), {
                  Op(kMad, 4), Dst(s_reg, 1), off_tok(d_min + 4 + c_i), Src(atl, kZ, kZ, kZ, kZ), Src(uv, kX, kX, kX, kX),
                  Op(kMov, 2), Dst(s_reg, 2), Src(uv, kW, kW, kW, kW),
                  Op(kMov, 2), Dst(s_reg, 12), Src(cfg, kY, kY, kY, kY),
                  Op(kTexldl, 3), Dst(s_reg, 15), Src(s_reg, kX, kY, kZ, kW), smap,
                  Op(kMov, 2), Dst(d_reg, 1u << c_i), Src(s_reg, kX, kX, kX, kX),
              });
            }
            m.code.insert(m.code.end(), {
                Op(kAdd, 3), Dst(d_reg, 3), Src(d_reg, kX, kY, kY, kY), Src(uv, kZ, kZ, kZ, kZ),
                Op(kCmp, 4), Dst(d_reg, 3), Src(d_reg, kX, kY, kY, kY), Src(cfg, kX, kX, kX, kX), Src(cfg, kY, kY, kY, kY),
            });
            if (rem == 1) {
              m.code.insert(m.code.end(), {
                  Op(kMad, 4), Dst(acc, 1), Src(d_reg, kX, kX, kX, kX), Src(f_reg, kY, kY, kY, kY), Src(acc, kX, kX, kX, kX),
              });
            } else {
              m.code.insert(m.code.end(), {
                  Op(kAdd, 3), Dst(acc, 1), Src(acc, kX, kX, kX, kX), Src(d_reg, kX, kX, kX, kX),
                  Op(kMad, 4), Dst(acc, 1), Src(d_reg, kY, kY, kY, kY), Src(f_reg, kY, kY, kY, kY), Src(acc, kX, kX, kX, kX),
              });
            }
          }
          if (r == 0) {
            m.code.insert(m.code.end(), {Op(kMul, 3), Dst(acc, 2), Src(acc, kX, kX, kX, kX), Src(f_reg, kZ, kZ, kZ, kZ)});
          } else if (r == grid_n - 1) {
            m.code.insert(m.code.end(), {
                Op(kMad, 4), Dst(acc, 2), Src(acc, kX, kX, kX, kX), Src(f_reg, kW, kW, kW, kW), Src(acc, kY, kY, kY, kY),
            });
          } else {
            m.code.insert(m.code.end(), {Op(kAdd, 3), Dst(acc, 2), Src(acc, kY, kY, kY, kY), Src(acc, kX, kX, kX, kX)});
          }
        }
        m.code.insert(m.code.end(), {Op(kMul, 3), pcf.out_dst, Src(acc, kY, kY, kY, kY), Src(cfg, kZ, kZ, kZ, kZ)});
      }
      i = pcf.after_end_word;
      continue;
    }

    if (need_sincos && i == sincos) {
      if (do_zero_rot) {
        const uint32_t sc_r = kTemp | (code[i + 1] & 0x7FFu);
        const uint32_t cfg = kConst | static_cast<uint32_t>(c_cfg);
        m.code.insert(m.code.end(), {
            Op(kMov, 2), Dst(sc_r, 1), Src(cfg, kX, kX, kX, kX),  // cos(0) = 1.0
            Op(kMov, 2), Dst(sc_r, 2), Src(cfg, kY, kY, kY, kY),  // sin(0) = 0.0
        });
      } else if (do_ign_rot) {
        const uint32_t r = kTemp | static_cast<uint32_t>(t_rot);
        const uint32_t ci_reg = kConst | static_cast<uint32_t>(k_ign);
        const uint32_t k = kConst | static_cast<uint32_t>(kr);
        const uint32_t pos = kMisc;
        m.code.insert(m.code.end(), {
            Op(kMul, 3), Dst(r, 3), Src(pos, kX, kY, kY, kY), Src(ci_reg, kX, kY, kY, kY),
            Op(kAdd, 3), Dst(r, 1), Src(r, kX, kX, kX, kX), Src(r, kY, kY, kY, kY),
            Op(kFrc, 2), Dst(r, 1), Src(r, kX, kX, kX, kX),
            Op(kMul, 3), Dst(r, 1), Src(r, kX, kX, kX, kX), Src(ci_reg, kZ, kZ, kZ, kZ),
            Op(kFrc, 2), Dst(r, 1), Src(r, kX, kX, kX, kX),
        });
        if (live >= 0) {
          const uint32_t lv = kConst | static_cast<uint32_t>(live);
          m.code.insert(m.code.end(), {
              Op(kAdd, 3), Dst(r, 1), Src(r, kX, kX, kX, kX), Src(lv, kY, kY, kY, kY),
              Op(kFrc, 2), Dst(r, 1), Src(r, kX, kX, kX, kX),
          });
        }
        m.code.insert(m.code.end(), {
            Op(kMad, 4), Dst(r, 1), Src(r, kX, kX, kX, kX), Src(k, kY, kY, kY, kY), Src(k, kZ, kZ, kZ, kZ),
            op, code[i + 1], Src(r, kX, kX, kX, kX),
        });
      } else {
        const uint32_t r = kTemp | static_cast<uint32_t>(t_rot), k = kConst | static_cast<uint32_t>(kr),
                       lv = kConst | static_cast<uint32_t>(live);
        m.code.insert(m.code.end(), {
            Op(kMad, 4), Dst(r, 1), code[i + 2], Src(k, kX, kX, kX, kX), Src(lv, kY, kY, kY, kY),
            Op(kFrc, 2), Dst(r, 1), Src(r, kX, kX, kX, kX),
            Op(kMad, 4), Dst(r, 1), Src(r, kX, kX, kX, kX), Src(k, kY, kY, kY, kY), Src(k, kZ, kZ, kZ, kZ),
            op, code[i + 1], Src(r, kX, kX, kX, kX),
        });
      }
      i += 1 + n;
      continue;
    }
    m.code.push_back(op);
    for (size_t k = 1; k <= n; ++k) {
      uint32_t r = code[i + k];
      if (regs_here && (r & 0x80000000) && RegType(r) == 2) {
        const uint32_t num = r & 0x7FF;
        if (want_band && num == static_cast<uint32_t>(regs.split))
          r = 0x80000000 | (r & 0x0FFF0000) | static_cast<uint32_t>(t_band);
        else if (want_filter && num == static_cast<uint32_t>(regs.filter))
          r = 0x80000000 | (r & 0x0FFF0000) | static_cast<uint32_t>(t_filter);
      }
      m.code.push_back(r);
    }
    i += 1 + n;
  }
  m.refused = false;
  m.band_from = want_band ? regs.split : -1;
  m.filter_from = want_filter ? regs.filter : -1;
  m.sincos_at = need_sincos ? static_cast<int>(sincos) : -1;
  m.live = live;
  m.fslot = do_pcf ? fslot : 0;
  return m;
}

// Per game shader: what it reads, and its variants per smoothing level (0..2), softness/rotation (0..1), and filter slot (0..6).
struct Entry {
  Regs regs;
  IDirect3DPixelShader9* variant[3][2][kFilterSlots] = {};
  int live[3][2][kFilterSlots] = {};
  bool tried[3][2][kFilterSlots] = {};
  Entry() {
    for (int a = 0; a < 3; ++a)
      for (int b = 0; b < 2; ++b)
        for (int c = 0; c < kFilterSlots; ++c) live[a][b][c] = -1;
  }
};
std::unordered_map<IDirect3DPixelShader9*, Entry> g_shaders;
std::unordered_map<IDirect3DPixelShader9*, IDirect3DPixelShader9*> g_ours;  // our variants (passed through as they are) -> the game's shader
DWORD g_thread = 0;
unsigned g_made = 0, g_refused = 0;

std::vector<uint32_t> Code(IDirect3DPixelShader9* ps) {
  std::vector<uint32_t> code;
  UINT size = 0;
  if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size >= 8 && size < (1u << 20)) {
    code.resize(size / 4);
    if (FAILED(ps->GetFunction(code.data(), &size))) code.clear();
  }
  return code;
}

IDirect3DPixelShader9* VariantOf(IDirect3DDevice9* d, IDirect3DPixelShader9* ps, int level, int ext, int fslot, int* live) {
  auto it = g_shaders.find(ps);
  if (it == g_shaders.end()) {
    Entry e;
    e.regs = ShadowRegs(Code(ps));
    ps->AddRef();  // held, so the address stays this shader's
    it = g_shaders.emplace(ps, e).first;
  }
  Entry& e = it->second;
  if (e.regs.split < 0 && e.regs.filter < 0 && e.regs.rotate < 0 && e.regs.poisson < 0) return nullptr;
  if (e.regs.filter < 0 && e.regs.rotate < 0) ext = 0;  // nothing of the softness / rotation part to carry
  if (e.regs.poisson < 0) fslot = 0;
  if (level == 0 && ext == 0 && fslot == 0) return nullptr;
  if (!e.tried[level][ext][fslot]) {
    e.tried[level][ext][fslot] = true;
    const std::vector<uint32_t> code = Code(ps);
    const Made v = MakeVariant(code, e.regs, level > 0 ? kBands[level] : -1.0f, ext != 0, fslot, ss_shadowres_scale());
    IDirect3DPixelShader9* made = nullptr;
    if (v.code.empty() || FAILED(g_create_ps(d, reinterpret_cast<const DWORD*>(v.code.data()), &made))) made = nullptr;
    e.variant[level][ext][fslot] = made;
    e.live[level][ext][fslot] = made ? v.live : -1;
    if (made) {
      g_ours[made] = ps;
      ++ss_shader_map_gen;  // hdr.cpp's cache of Original() is made again
      ss_pipewarm_derived(made, ps, 2);
      if (++g_made <= 60) {
        std::string flbl = "game";
        if (v.fslot == 1) flbl = "16-tap Vogel IGN";
        else if (v.fslot == 2) flbl = "32-tap Vogel IGN";
        else if (v.fslot >= 3) flbl = std::to_string(v.fslot) + "x" + std::to_string(v.fslot) + " bilinear";
        ss_log("[shadow] variant %u: splits from c%d (band %.2f), filter radius from c%d, pcf %s, tap rotation %s; run-time constant c%d "
               "(%u -> %u tokens)",
               g_made, v.band_from, level > 0 ? kBands[level] : 0.0f, v.filter_from, flbl.c_str(),
               v.sincos_at >= 0 ? ("at the sincos, token " + std::to_string(v.sincos_at)).c_str() : "none", v.live,
               static_cast<unsigned>(code.size()), static_cast<unsigned>(v.code.size()));
      }
    } else if (v.refused && ++g_refused <= 8) {
      ss_log("[shadow] a shader reading the sun shadow (splits c%d, filter c%d, poisson c%d, rotation s%d) took no variant (%u tokens): "
             "drawn as the game has it",
             e.regs.split, e.regs.filter, e.regs.poisson, e.regs.rotate, static_cast<unsigned>(code.size()));
    }
  }
  *live = e.live[level][ext][fslot];
  return e.variant[level][ext][fslot];
}

HRESULT __attribute__((stdcall, force_align_arg_pointer)) SetPixelShaderHook(IDirect3DDevice9* d, IDirect3DPixelShader9* ps) {
  int level = g_level;
  if (level < 0 || level > 2) level = 0;
  int filter_mode = g_filter;
  if (filter_mode < 0 || filter_mode > 3) filter_mode = shadowpcf::kFilterGame;
  float scale = g_softness;
  bool rotate = g_rotate;
  if (g_ab_n) {  // test aid SS_SHADOW_AB_AT="t1,t2": the console filter without rotation, then rotation, then both
    if (!g_ab_t0) g_ab_t0 = GetTickCount();
    const DWORD sec = (GetTickCount() - g_ab_t0) / 1000;
    const int phase = sec >= g_ab_at[1] ? 2 : sec >= g_ab_at[0] ? 1 : 0;
    if (phase != g_ab_phase) {
      g_ab_phase = phase;
      ss_log("[shadow] test aid: phase %d at %lu s (%s)", phase, static_cast<unsigned long>(sec),
             phase == 0 ? "console radius, no rotation" : phase == 1 ? "console radius, TAA rotation" : "configured radius, TAA rotation");
    }
    if (phase < 2) scale = 1.0f;
    if (phase < 1) rotate = false;
  }
  const int fslot = FilterSlotOf(filter_mode, scale);
  // TAA's per-frame rotation: only in a frame TAA's resolve takes jittered (it averages the frames); never without TAA,
  // where a new pattern every frame would shimmer.
  const int frame = rotate ? ss_postfx_taa_frame() : -1;
  const int ext = scale != 1.0f || frame >= 0;
  if (!ps || (level == 0 && !ext && fslot == 0) || d != g_dev || ss_own_drawing != 0)
    return g_set_ps(d, ps);
  const DWORD tid = GetCurrentThreadId();
  if (!g_thread) g_thread = tid;
  if (tid != g_thread || g_ours.count(ps)) return g_set_ps(d, ps);
  int live = -1;
  IDirect3DPixelShader9* v = VariantOf(d, ps, level, ext, fslot, &live);
  const HRESULT hr = g_set_ps(d, v ? v : ps);
  if (v && live >= 0) {
    // x: the filter radius's factor; y: 0.5 + this frame's turn of the taps (a golden-ratio sequence: every frame a
    // new angle, evenly spread over any run of frames), 0.5 = the game's angle.
    float turn = 0.0f;
    if (frame >= 0) {
      const double t = static_cast<double>(static_cast<uint32_t>(frame)) * 0.6180339887498949;
      turn = static_cast<float>(t - static_cast<double>(static_cast<uint64_t>(t)));
      if (!g_said_rotation) {
        g_said_rotation = true;
        ss_log("[shadow] TAA: the shadow taps' rotation turns every jittered frame (first turn %.3f)", turn);
      }
    }
    const float c[4] = {scale, 0.5f + turn, 0.0f, 0.0f};
    d->SetPixelShaderConstantF(static_cast<UINT>(live), c, 1);
  }
  return hr;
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
    ss_log("[shadow] the device's CreatePixelShader is not in a d3d9 module; shadow smoothing stays off");
    return true;
  }
  g_create_ps = reinterpret_cast<CreatePixelShaderFn>(vt[kCreatePixelShaderSlot]);
  g_set_ps = reinterpret_cast<SetPixelShaderFn>(vt[kSetPixelShaderSlot]);
  g_dev = reinterpret_cast<IDirect3DDevice9*>(dev);
  // The slot's word is swapped under ss_write_word's lock and what was there comes back: another part's worker may
  // have put its own hook in since the read above (deband.cpp, shadowsmooth.cpp and lodfade.cpp hook this slot from
  // their own threads at about the same time); the hook calls what the swap gave back, so neither drops the other.
  uintptr_t prev = 0;
  const bool ok = ss_write_word(&vt[kSetPixelShaderSlot], reinterpret_cast<uintptr_t>(&SetPixelShaderHook), &prev);
  if (ok && prev) g_set_ps = reinterpret_cast<SetPixelShaderFn>(prev);
  ss_log("[shadow] smoothing: device %p, vtable %p: SetPixelShader %s; band %.2f of each split, filter radius x%.2f",
         reinterpret_cast<void*>(dev), vt, ok ? "hooked" : "NOT hooked (error)", kBands[g_level], g_softness);
  if (!ok) g_dev = nullptr;
  return true;
}

DWORD WINAPI Worker(LPVOID) {
  // After the other parts' slots of the same vtable (patch.cpp's present, quality.cpp, lodfade.cpp): their workers
  // wait about as long; the hooks chain whatever the order.
  Sleep(5000);
  while (!HookDevice()) Sleep(200);
  return 0;
}

int Parse(const std::string& v) {
  if (v == "off" || v == "false" || v == "0") return 0;
  if (v == "on" || v == "true" || v == "1") return 1;
  return 2;  // high, and the default (a missing key included)
}

float ParseSoftness(const std::string& v) {
  if (v == "0.75") return 0.75f;
  if (v == "1.25") return 1.25f;
  if (v == "1.5") return 1.5f;
  return 1.0f;  // console, and the default
}

}  // namespace

void ss_shadowsmooth_start() {
  if (!ss_conf_present() && !getenv("SS_SHADOW_SMOOTHING") && !getenv("SS_SHADOW_SOFTNESS") && !getenv("SS_SHADOW_FILTER"))
    return;  // no conf file: the DLL does nothing
  const char* e = getenv("SS_SHADOW_SMOOTHING");
  g_level = Parse(e ? std::string(e) : ss_conf("shadow_smoothing"));
  const char* sf = getenv("SS_SHADOW_SOFTNESS");
  g_softness = ParseSoftness(sf ? std::string(sf) : ss_conf("shadow_softness"));
  const char* fl = getenv("SS_SHADOW_FILTER");
  g_filter = shadowpcf::ParseFilter(fl ? std::string(fl) : ss_conf("shadow_filter"));
  const char* a = getenv("SS_AA");
  const std::string aa = a ? std::string(a) : ss_conf("aa");
  const char* r = getenv("SS_SHADOW_ROTATE");  // a test aid: 0 = no per-frame rotation under TAA (A / B)
  g_rotate = (aa == "taa" || aa == "taa_high") && !(r && *r == '0');
  ss_log("[shadow] shadow_smoothing %s, shadow_softness x%.2f, shadow_filter %s, TAA tap rotation %s",
         g_level == 0 ? "off" : g_level == 1 ? "on (band 0.25)" : "high (band 0.4)", g_softness,
         shadowpcf::FilterLabel(g_filter),
         g_rotate ? "on (in jittered frames)" : (aa == "taa" || aa == "taa_high") ? "off (SS_SHADOW_ROTATE=0)" : "off (no TAA)");
  if (const char* ab = getenv("SS_SHADOW_AB_AT")) {
    unsigned a = 0, b = 0;
    if (sscanf(ab, "%u,%u", &a, &b) == 2 && a < b) {
      g_ab_at[0] = a;
      g_ab_at[1] = b;
      g_ab_n = 2;
      ss_log("[shadow] test aid: SS_SHADOW_AB_AT %u, %u", a, b);
    }
  }
  if (g_level > 0 || g_softness != 1.0f || g_rotate || g_filter != shadowpcf::kFilterGame)
    CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
}

// The settings menu: at once while the hook is in (smoothing on or high, a softness other than console, filter other than game,
// or TAA at start); else RESTART NEEDED. The new value takes effect the next time the game sets a shader that reads the shadow
// (every frame for the sun pass).
bool ss_shadowsmooth_apply(const char* key, const char* value) {
  if (!g_dev) return false;
  if (!strcmp(key, "shadow_smoothing")) {
    g_level = Parse(value ? value : "");
    ss_log("[shadow] smoothing from the settings menu: %s", g_level == 0 ? "off" : g_level == 1 ? "on" : "high");
    return true;
  }
  if (!strcmp(key, "shadow_softness")) {
    g_softness = ParseSoftness(value ? value : "");
    ss_log("[shadow] softness from the settings menu: x%.2f", g_softness);
    return true;
  }
  if (!strcmp(key, "shadow_filter")) {
    g_filter = shadowpcf::ParseFilter(value ? value : "");
    ss_log("[shadow] shadow_filter from the settings menu: %s", shadowpcf::FilterLabel(g_filter));
    return true;
  }
  return false;
}

// hdr.cpp classes the game's shaders (the tone mappers, the grade, the self-lit ones); with a variant bound in their
// place it asks for the shader behind it. Called on the game's render thread, as the hook that fills the map.
// What SetPixelShaderHook would bind (the TAA rotation counted as on when it is configured: the race draws jittered).
void* ss_shadowsmooth_variant(void* device, void* ps) {
  auto* d = static_cast<IDirect3DDevice9*>(device);
  int level = g_level;
  if (level < 0 || level > 2) level = 0;
  int filter_mode = g_filter;
  if (filter_mode < 0 || filter_mode > 3) filter_mode = shadowpcf::kFilterGame;
  const int fslot = FilterSlotOf(filter_mode, g_softness);
  const int ext = g_softness != 1.0f || g_rotate;
  if (!ps || !g_create_ps || d != g_dev || g_ours.count(static_cast<IDirect3DPixelShader9*>(ps)) ||
      (level == 0 && !ext && fslot == 0))
    return nullptr;
  int live = -1;
  return VariantOf(d, static_cast<IDirect3DPixelShader9*>(ps), level, ext, fslot, &live);
}

void* ss_shadowsmooth_original(void* ps) {
  auto it = g_ours.find(static_cast<IDirect3DPixelShader9*>(ps));
  return it == g_ours.end() ? ps : it->second;
}
