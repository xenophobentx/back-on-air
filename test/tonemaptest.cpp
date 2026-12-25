// Unit tests for src/tonemap_core.h: config parsing, CTAB layout extraction, and HLSL generation.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/tonemap_core.h"

namespace {

int g_fail = 0;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fail;
  }
}

struct CtabEntrySpec {
  const char* name;
  uint16_t reg_set;  // 2 = float4, 3 = sampler
  uint16_t reg_idx;
  uint16_t reg_cnt;
};

std::vector<uint32_t> MakeCtabComment(const std::vector<CtabEntrySpec>& entries) {
  const uint32_t info_off = 28;
  uint32_t str_off = info_off + static_cast<uint32_t>(entries.size()) * 20;
  std::vector<uint8_t> buf(str_off, 0);
  auto put32 = [&](size_t at, uint32_t v) { std::memcpy(buf.data() + at, &v, 4); };
  auto put16 = [&](size_t at, uint16_t v) { std::memcpy(buf.data() + at, &v, 2); };

  put32(0, 28);
  put32(12, static_cast<uint32_t>(entries.size()));
  put32(16, info_off);

  for (size_t i = 0; i < entries.size(); ++i) {
    const uint32_t name_pos = static_cast<uint32_t>(buf.size());
    const size_t nlen = std::strlen(entries[i].name) + 1;
    buf.insert(buf.end(), entries[i].name, entries[i].name + nlen);
    const size_t e = info_off + i * 20;
    put32(e + 0, name_pos);
    put16(e + 4, entries[i].reg_set);
    put16(e + 6, entries[i].reg_idx);
    put16(e + 8, entries[i].reg_cnt);
  }
  while (buf.size() % 4 != 0) buf.push_back(0);

  const uint32_t ctab_words = static_cast<uint32_t>(buf.size() / 4);
  const uint32_t total_words = 1 + ctab_words;
  std::vector<uint32_t> out;
  out.push_back(tonemap::kComment | (total_words << 16));
  out.push_back(tonemap::kCtab);
  out.resize(2 + ctab_words);
  std::memcpy(&out[2], buf.data(), buf.size());
  return out;
}

void TestParseMode() {
  Check(tonemap::ParseMode("") == tonemap::kGame, "empty -> game");
  Check(tonemap::ParseMode("game") == tonemap::kGame, "game -> game");
  Check(tonemap::ParseMode("ACES") == tonemap::kAces, "ACES -> aces");
  Check(tonemap::ParseMode("agx") == tonemap::kAgx, "agx -> agx");
  Check(tonemap::ParseMode("agx_punchy") == tonemap::kAgxPunchy, "agx_punchy -> agx_punchy");
  Check(tonemap::ParseMode("neutral") == tonemap::kGame, "removed mode -> game");
  Check(tonemap::ParseMode("unknown") == tonemap::kGame, "unknown -> game");
}

void TestFilmicLayoutAndSource() {
  std::vector<uint32_t> sh;
  sh.push_back(tonemap::kPs30);
  const auto ctab = MakeCtabComment({
      {"PosUVUVPassThru_texture", 3, 0, 1},
      {"SSFilmicToneMapper_AveLum", 3, 1, 1},
      {"SSBloomAdd_tex", 3, 12, 1},
      {"SSFilmicToneMapper_Consts", 2, 100, 1},
      {"SSFilmicToneMapper_Consts2", 2, 101, 1},
      {"SSBloomAdd_Curve", 2, 102, 1},
  });
  sh.insert(sh.end(), ctab.begin(), ctab.end());
  sh.push_back(tonemap::kEnd);

  tonemap::Layout lay;
  Check(tonemap::ParseLayout(sh.data(), sh.size(), &lay), "filmic layout parsed");
  Check(lay.filmic && !lay.encoded, "filmic linear flags");
  Check(lay.s_scene == 0 && lay.s_adapt == 1 && lay.s_bloom == 12, "samplers");
  Check(lay.r_consts == 100 && lay.r_consts2 == 101 && lay.r_curve == 102, "constants");

  const std::string src_aces = tonemap::Source(lay, tonemap::kAces, true);
  Check(src_aces.find("register(s0)") != std::string::npos, "scene s0");
  Check(src_aces.find("register(s12)") != std::string::npos, "bloom s12");
  Check(src_aces.find("ToneMapACES(") != std::string::npos, "calls ACES");
  Check(src_aces.find("VPOS") != std::string::npos, "deband uses VPOS");

  const std::string src_agx = tonemap::Source(lay, tonemap::kAgx, false);
  Check(src_agx.find("ToneMapAgX(") != std::string::npos, "calls AgX");
  Check(src_agx.find("VPOS") == std::string::npos, "no VPOS when deband off");
}

void TestReinhardAndEncodedDetection() {
  std::vector<uint32_t> sh;
  sh.push_back(tonemap::kPs30);
  const auto ctab = MakeCtabComment({
      {"PosUVUVPassThru_texture", 3, 0, 1},
      {"SSToneMapper_Consts", 2, 50, 1},
  });
  sh.insert(sh.end(), ctab.begin(), ctab.end());
  // exp oC0.x, r0.x -> marks shader as gamma-encoded
  sh.insert(sh.end(), {(tonemap::kExp | (2u << 24)), 0x80010800u, 0x80000000u});
  sh.push_back(tonemap::kEnd);

  tonemap::Layout lay;
  Check(tonemap::ParseLayout(sh.data(), sh.size(), &lay), "reinhard layout parsed");
  Check(!lay.filmic && lay.encoded, "reinhard + gamma-encoded detected");
  Check(lay.s_adapt == -1 && lay.s_bloom == -1, "optional samplers absent");

  const std::string src = tonemap::Source(lay, tonemap::kAgxPunchy, true);
  Check(src.find("ToneMapAgX(c * 1.43, true)") != std::string::npos, "calls AgX Punchy");
  Check(src.find("1.0 / 2.2") != std::string::npos, "gamma encodes output");
}

void TestRejectsExtraSampler() {
  std::vector<uint32_t> sh;
  sh.push_back(tonemap::kPs30);
  const auto ctab = MakeCtabComment({
      {"PosUVUVPassThru_texture", 3, 0, 1},
      {"UnknownExtraTex", 3, 4, 1},
      {"SSToneMapper_Consts", 2, 50, 1},
  });
  sh.insert(sh.end(), ctab.begin(), ctab.end());
  sh.push_back(tonemap::kEnd);

  tonemap::Layout lay;
  Check(!tonemap::ParseLayout(sh.data(), sh.size(), &lay), "rejects shader with unknown extra sampler");
}

void TestRejectsMalformedCtab() {
  // CTAB with an overflowing info offset (0xFFFFFFF0) must not wrap 32-bit arithmetic or read out of bounds.
  std::vector<uint32_t> sh = {tonemap::kPs30, tonemap::kComment | (8u << 16), tonemap::kCtab,
                              28u, 0u, 0u, 1u, 0xFFFFFFF0u, 0u, 0u, tonemap::kEnd};
  tonemap::Layout lay;
  Check(!tonemap::ParseLayout(sh.data(), sh.size(), &lay), "rejects CTAB with overflowing info offset");
}

}  // namespace

int main() {
  TestParseMode();
  TestFilmicLayoutAndSource();
  TestReinhardAndEncodedDetection();
  TestRejectsExtraSampler();
  TestRejectsMalformedCtab();
  if (g_fail) {
    std::fprintf(stderr, "tonemaptest: %d failures\n", g_fail);
    return 1;
  }
  std::printf("tonemaptest: ok\n");
  return 0;
}
