#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

#include "../src/shadowpcf_core.h"

namespace {

constexpr uint32_t kTemp = 0x80000000u, kConst = 0xA0000000u, kSampler = 0xA0000800u;
constexpr uint32_t kX = 0, kY = 1, kZ = 2, kW = 3;
constexpr uint32_t Dst(uint32_t reg, uint32_t mask) { return reg | (mask << 16); }
constexpr uint32_t Src(uint32_t reg, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  return reg | ((a | (b << 2) | (c << 4) | (d << 6)) << 16);
}
constexpr uint32_t Op(uint32_t code, uint32_t params) { return code | (params << 24); }

void TestParse() {
  assert(shadowpcf::ParseFilter("game") == shadowpcf::kFilterGame);
  assert(shadowpcf::ParseFilter("8") == shadowpcf::kFilterGame);
  assert(shadowpcf::ParseFilter("16") == shadowpcf::kFilter16);
  assert(shadowpcf::ParseFilter("32") == shadowpcf::kFilter32);
  assert(shadowpcf::ParseFilter("") == shadowpcf::kFilter16);
  assert(shadowpcf::ParseFilter("pcf") == shadowpcf::kFilterPcf);
  assert(shadowpcf::ParseFilter("crisp") == shadowpcf::kFilterPcf);

  for (int n : {16, 32}) {
    const auto disk = shadowpcf::MakeVogelDisk(n);
    assert(static_cast<int>(disk.size()) == n);
    for (const auto& t : disk) {
      const float r = std::sqrt(t.x * t.x + t.y * t.y);
      assert(r > 0.0f && r < 1.0f);
    }
  }

  // Split-screen .yz (mask=6) swizzle extraction: r7.xxyw (0x80d00007) -> .xy = (r7.x, r7.y).
  const uint32_t fixed = shadowpcf::ExtractUvTok(0x80d00007u, Dst(kTemp | 4, 6));
  assert((fixed & 0xFFFFu) == 7u);
  assert(((fixed >> 16) & 0x3u) == 0u);  // .x = r7.x
  assert(((fixed >> 18) & 0x3u) == 1u);  // .y = r7.y

  assert(shadowpcf::BilinearGridSize(shadowpcf::BilinearGridIndex(0.75f)) == 3);
  assert(shadowpcf::BilinearGridSize(shadowpcf::BilinearGridIndex(1.0f)) == 4);
  assert(shadowpcf::BilinearGridSize(shadowpcf::BilinearGridIndex(1.25f)) == 5);
  assert(shadowpcf::BilinearGridSize(shadowpcf::BilinearGridIndex(1.5f)) == 6);
}

void TestFindPcfVariantA() {
  // Synthetic Variant A (deferred sun pass: mul + mad for UV, 8 texldl on s6, mad + cmp x2, dp4 x2, add).
  std::vector<uint32_t> code = {0xFFFF0300u};
  const size_t start = code.size();
  for (uint32_t k = 0; k < 8; ++k) {
    code.insert(code.end(), {
        Op(0x05, 3), Dst(kTemp | (6 + k), 3), Src(kTemp | 4, kX, kY, kZ, kW), Src(kConst | (31 + k), kX, kX, kX, kX),
        Op(0x04, 4), Dst(kTemp | (6 + k), 3), Src(kTemp | 7, kX, kY, kZ, kW), Src(kTemp | 2, kW, kW, kW, kW), Src(kTemp | (6 + k), kX, kY, kZ, kW),
        Op(0x04, 4), Dst(kTemp | (6 + k), 3), Src(kConst | (31 + k), kY, kY, kY, kY), Src(kTemp | 4, kZ, kW, kW, kW), Src(kTemp | (6 + k), kX, kY, kZ, kW),
    });
  }
  for (uint32_t k = 0; k < 8; ++k) {
    code.insert(code.end(), {
        Op(0x5F, 3), Dst(kTemp | (6 + k), 15), Src(kTemp | (6 + k), kX, kY, kZ, kW), Src(kSampler | 6, kX, kY, kZ, kW),
    });
  }
  code.insert(code.end(), {
      Op(0x04, 4), Dst(kTemp | 6, 15), Src(kTemp | 2, kZ, kZ, kZ, kZ), Src(kTemp | 2, kW, kW, kW, kW) | 0x01000000u, Src(kTemp | 6, kX, kY, kZ, kW),
      Op(0x58, 4), Dst(kTemp | 6, 15), Src(kTemp | 6, kX, kY, kZ, kW), Src(kConst | 4, kX, kX, kX, kX), Src(kConst | 4, kZ, kZ, kZ, kZ),
      Op(0x04, 4), Dst(kTemp | 10, 15), Src(kTemp | 2, kZ, kZ, kZ, kZ), Src(kTemp | 2, kW, kW, kW, kW) | 0x01000000u, Src(kTemp | 10, kX, kY, kZ, kW),
      Op(0x58, 4), Dst(kTemp | 10, 15), Src(kTemp | 10, kX, kY, kZ, kW), Src(kConst | 4, kX, kX, kX, kX), Src(kConst | 4, kZ, kZ, kZ, kZ),
      Op(0x09, 3), Dst(kTemp | 2, 4), Src(kTemp | 6, kX, kY, kZ, kW), Src(kConst | 4, kW, kW, kW, kW),
      Op(0x09, 3), Dst(kTemp | 2, 8), Src(kTemp | 10, kX, kY, kZ, kW), Src(kConst | 4, kW, kW, kW, kW),
  });
  const size_t end_off = code.size();
  code.insert(code.end(), {
      Op(0x02, 3), Dst(kTemp | 2, 4), Src(kTemp | 2, kZ, kZ, kZ, kZ), Src(kTemp | 2, kW, kW, kW, kW),
      0x0000FFFFu,
  });

  const auto b = shadowpcf::FindPcfBlock(code, 31);
  assert(b.valid);
  assert(b.start_word == start);
  assert(b.end_word == end_off);
  assert(b.has_invw);
  assert(b.smap_reg == 6);
  assert(b.out_dst == Dst(kTemp | 2, 4));
}

void TestFindPcfVariantB() {
  // Synthetic Variant B (forward car shader: mad for UV, 8 texldl on s6, add + cmp x2, dp4 x2, add).
  std::vector<uint32_t> code = {0xFFFF0300u};
  const size_t start = code.size();
  for (uint32_t k = 0; k < 8; ++k) {
    code.insert(code.end(), {
        Op(0x04, 4), Dst(kTemp | 0, 3), Src(kConst | (73 + k), kX, kX, kX, kX), Src(kTemp | 5, kX, kY, kZ, kW), Src(kTemp | 6, kX, kY, kZ, kW),
        Op(0x04, 4), Dst(kTemp | (7 + k), 3), Src(kConst | (73 + k), kY, kY, kY, kY), Src(kTemp | 5, kZ, kW, kW, kW), Src(kTemp | 0, kX, kY, kZ, kW),
    });
  }
  for (uint32_t k = 0; k < 8; ++k) {
    code.insert(code.end(), {
        Op(0x5F, 3), Dst(kTemp | (6 + k), 15), Src(kTemp | (7 + k), kX, kY, kZ, kW), Src(kSampler | 6, kX, kY, kZ, kW),
    });
  }
  code.insert(code.end(), {
      Op(0x02, 3), Dst(kTemp | 6, 15), Src(kTemp | 1, kW, kW, kW, kW) | 0x01000000u, Src(kTemp | 6, kX, kY, kZ, kW),
      Op(0x58, 4), Dst(kTemp | 6, 15), Src(kTemp | 6, kX, kY, kZ, kW), Src(kConst | 4, kY, kY, kY, kY), Src(kConst | 4, kZ, kZ, kZ, kZ),
      Op(0x02, 3), Dst(kTemp | 5, 15), Src(kTemp | 1, kW, kW, kW, kW) | 0x01000000u, Src(kTemp | 10, kX, kY, kZ, kW),
      Op(0x58, 4), Dst(kTemp | 5, 15), Src(kTemp | 5, kX, kY, kZ, kW), Src(kConst | 4, kY, kY, kY, kY), Src(kConst | 4, kZ, kZ, kZ, kZ),
      Op(0x09, 3), Dst(kTemp | 0, 1), Src(kTemp | 6, kX, kY, kZ, kW), Src(kConst | 2, kW, kW, kW, kW),
      Op(0x09, 3), Dst(kTemp | 0, 2), Src(kTemp | 5, kX, kY, kZ, kW), Src(kConst | 2, kW, kW, kW, kW),
      Op(0x02, 3), Dst(kTemp | 0, 1), Src(kTemp | 0, kX, kX, kX, kX), Src(kTemp | 0, kY, kY, kY, kY),
      0x0000FFFFu,
  });

  const auto b = shadowpcf::FindPcfBlock(code, 73);
  assert(b.valid);
  assert(b.start_word == start);
  assert(!b.has_invw);
  assert(b.uv_tok == Src(kTemp | 6, kX, kY, kY, kY));
  assert(b.z_src0 == (Src(kTemp | 1, kW, kW, kW, kW) | 0x01000000u));
  assert(b.smap_reg == 6);
  assert(b.out_dst == Dst(kTemp | 0, 1));
}

}  // namespace

int main() {
  TestParse();
  TestFindPcfVariantA();
  TestFindPcfVariantB();
  printf("shadowpcftest: all checks passed\n");
  return 0;
}
