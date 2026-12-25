// Unit tests for src/addrs.cpp (multi-build VA translation table and signature matcher).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../src/addrs.h"

size_t ss_addrs_table_count();
bool ss_addrs_table_entry(size_t i, uint32_t* en_out, uint32_t* ru_out, uint32_t* pl_out);

int main() {
  const size_t n = ss_addrs_table_count();
  assert(n > 200);

  // 1. Table must be strictly sorted by EN VA with valid (or 0 = unmapped) RU and PL target VAs.
  uint32_t prev = 0;
  for (size_t i = 0; i < n; ++i) {
    uint32_t en = 0, ru = 0, pl = 0;
    assert(ss_addrs_table_entry(i, &en, &ru, &pl));
    assert(en > prev);
    assert(en >= 0x00401000u && en <= 0x0118E000u);
    assert(ru == 0 || (ru >= 0x00401000u && ru <= 0x0118F000u));
    assert(pl == 0 || (pl >= 0x00401000u && pl <= 0x0118E000u));
    prev = en;
  }

  // 2. EN mode: strict identity pass-through.
  ss_addrs_set_build(SsExeBuild::kSteamEn);
  assert(!ss_addrs_translated());
  assert(ss_addr_known(0x00435060));
  assert(ss_addr(0x00435060) == 0x00435060);
  assert(ss_addr(0x00410380) == 0x00410380);
  assert(ss_addr(0x00BA2AA4) == 0x00BA2AA4);
  assert(ss_addr(0x00D64E88) == 0x00D64E88);
  assert(ss_addr(0x0118E000) == 0x0118E000);

  // 3. RU mode: table entries, kImageSectionsEnd, and .data +0x1000 rule.
  ss_addrs_set_build(SsExeBuild::kSteamRu);
  assert(ss_addrs_translated());
  assert(ss_addr_known(0x00410380));
  assert(ss_addr_known(0x00D64E88));
  assert(!ss_addr_known(0x00435060));
  assert(ss_addr(0x00410380) == 0x00410340);
  assert(ss_addr(0x00D64E88) == 0x00D65E88);
  assert(ss_addr(0x00CF5000) == 0x00CF6000);
  assert(ss_addr(0x00D98614) == 0x00D99614);
  assert(ss_addr(0x0118E000) == 0x0118F000);
  for (size_t i = 0; i < n; ++i) {
    uint32_t en = 0, ru = 0, pl = 0;
    assert(ss_addrs_table_entry(i, &en, &ru, &pl));
    assert(ss_addr(en) == ru);
  }

  // 4. PL mode: table entries, unshifted .data/.rdata/kImageSectionsEnd.
  ss_addrs_set_build(SsExeBuild::kSteamPl);
  assert(ss_addrs_translated());
  assert(ss_addr_known(0x00410380));
  assert(ss_addr_known(0x00D64E88));
  assert(!ss_addr_known(0x00435060));
  assert(ss_addr(0x00410380) == 0x00410360);
  assert(ss_addr(0x00BA2AA4) == 0x00BA2AA4);
  assert(ss_addr(0x00D64E88) == 0x00D64E88);
  assert(ss_addr(0x0118E000) == 0x0118E000);
  for (size_t i = 0; i < n; ++i) {
    uint32_t en = 0, ru = 0, pl = 0;
    assert(ss_addrs_table_entry(i, &en, &ru, &pl));
    assert(ss_addr(en) == pl);
  }

  // 5. Signature matcher: literal opcode bytes whose little-endian value falls in [0xCF5000, 0xDA0000)
  //    (e.g. "8D BE D8 00" = lea edi, [esi+0xD8]) must still match when unchanged, while shifted VAs match via LookupActive.
  ss_addrs_set_build(SsExeBuild::kSteamRu);
  const uint8_t op_en[] = {0x8D, 0xBE, 0xD8, 0x00, 0x00, 0x00};
  assert(ss_sig_match_at(reinterpret_cast<uintptr_t>(op_en), op_en, sizeof op_en));
  const uint8_t va_en[] = {0xF3, 0x0F, 0x10, 0x05, 0x98, 0x8A, 0xD3, 0x00};
  const uint8_t va_ru[] = {0xF3, 0x0F, 0x10, 0x05, 0x98, 0x9A, 0xD3, 0x00};
  assert(ss_sig_match_at(reinterpret_cast<uintptr_t>(va_ru), va_en, sizeof va_en));

  // 6. Miss logger fires once per unmapped VA on translated builds and never on EN;
  //    ss_addr returns 0 and ss_sig_match returns false without dereferencing an unmapped EN VA.
  static int g_misses = 0;
  static uintptr_t g_last_miss = 0;
  ss_addrs_set_miss_logger([](uintptr_t va) {
    ++g_misses;
    g_last_miss = va;
  });
  ss_addrs_set_build(SsExeBuild::kSteamRu);
  assert(ss_addr(0x00435060) == 0);
  assert(ss_addr(0x00435060) == 0);  // deduplicated
  const uint8_t dummy_sig[] = {0x55, 0x8B, 0xEC};
  assert(!ss_sig_match(0x00435060, dummy_sig, sizeof dummy_sig));
  assert(!ss_sig_match_at(0, dummy_sig, sizeof dummy_sig));
  assert(g_misses == 1 && g_last_miss == 0x00435060);
  // Cap at 32 unique misses so repeated misses cannot spam the log.
  for (uintptr_t k = 0; k < 40; ++k) assert(ss_addr(0x00401001 + k) == 0);
  assert(g_misses == 32);
  ss_addrs_set_miss_logger(nullptr);

  // 7. Reset back to EN.
  ss_addrs_set_build(SsExeBuild::kSteamEn);
  assert(!ss_addrs_translated());

  std::printf("addrstest: all passed (%zu table entries)\n", n);
  return 0;
}
