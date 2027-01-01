// Unit tests for texoverride_core.h: layout, pitch-independent mip0 hash, filename parsing, DDS roundtrip.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/texoverride_core.h"

int main() {
  using namespace texoverride;

  // 1. SurfaceLayout tests
  {
    auto dxt1 = ComputeLayout(256, 512, kFmtDXT1);
    assert(dxt1.Valid() && dxt1.compressed && dxt1.row_bytes == 512 && dxt1.rows == 128 && dxt1.TotalBytes() == 65536);
    auto dxt4 = ComputeLayout(256, 512, kFmtDXT4);
    assert(dxt4.Valid() && dxt4.compressed && dxt4.row_bytes == 1024 && dxt4.rows == 128 && dxt4.TotalBytes() == 131072);
    auto dxt1_small = ComputeLayout(2, 2, kFmtDXT1);
    assert(dxt1_small.Valid() && dxt1_small.row_bytes == 8 && dxt1_small.rows == 1 && dxt1_small.TotalBytes() == 8);
    auto argb = ComputeLayout(64, 32, kFmtA8R8G8B8);
    assert(argb.Valid() && !argb.compressed && argb.row_bytes == 256 && argb.rows == 32 && argb.TotalBytes() == 8192);
    auto bad = ComputeLayout(0, 64, kFmtDXT1);
    assert(!bad.Valid());
  }

  // 2. Pitch-independent HashMip0 tests (also verifies exact parity with tools/textures/dxt_codec.py)
  {
    std::vector<uint8_t> tight(32);  // 8x8 DXT1 -> 2x2 blocks -> row_bytes=16, rows=2 -> 32 bytes
    for (size_t i = 0; i < tight.size(); ++i) tight[i] = static_cast<uint8_t>(i * 7 + 3);
    const uint64_t h_tight = HashMip0(tight.data(), 16, 8, 8, kFmtDXT1);
    assert(h_tight == 0x668feb1b19072ecaULL);

    // Same data with pitch=32 (16 bytes padding per block row)
    std::vector<uint8_t> padded(64, 0xCC);
    std::memcpy(padded.data(), tight.data(), 16);
    std::memcpy(padded.data() + 32, tight.data() + 16, 16);
    const uint64_t h_padded = HashMip0(padded.data(), 32, 8, 8, kFmtDXT1);
    assert(h_tight == h_padded);

    // Different format -> different hash
    const uint64_t h_other = HashMip0(tight.data(), 16, 4, 4, kFmtDXT5);
    assert(h_other != h_tight);
  }

  // 3. ParseHashFilename tests
  {
    uint64_t hv = 0;
    assert(ParseHashFilename("0123456789abcdef.dds", &hv) && hv == 0x0123456789abcdefULL);
    assert(ParseHashFilename("FEDCBA9876543210_road_asphalt.DDS", &hv) && hv == 0xFEDCBA9876543210ULL);
    assert(ParseHashFilename("0000000000000001-normal.dds", &hv) && hv == 1ULL);
    assert(!ParseHashFilename("0123456789abcde.dds", &hv));         // 15 hex
    assert(!ParseHashFilename("0123456789abcdef0.dds", &hv));       // 17 hex
    assert(!ParseHashFilename("0123456789abcdef.png", &hv));        // wrong ext
    assert(!ParseHashFilename("0123456789abcdeg.dds", &hv));        // non-hex
  }

  // 4. BuildDdsHeader + ParseDds roundtrip (DXT1 with 3 mips: 16x16, 8x8, 4x4)
  {
    uint8_t hdr[128];
    assert(BuildDdsHeader(16, 16, 3, kFmtDXT1, hdr));
    // 16x16 DXT1 = 128B, 8x8 = 32B, 4x4 = 8B => 168B payload
    std::vector<uint8_t> dds(128 + 168, 0x5A);
    std::memcpy(dds.data(), hdr, 128);
    DdsInfo info;
    assert(ParseDds(dds.data(), dds.size(), &info));
    assert(info.width == 16 && info.height == 16 && info.format == kFmtDXT1 && info.mips.size() == 3);
    assert(info.mips[0].offset == 128 && info.mips[0].byte_size == 128);
    assert(info.mips[1].offset == 256 && info.mips[1].byte_size == 32);
    assert(info.mips[2].offset == 288 && info.mips[2].byte_size == 8);

    // Truncated file rejected
    assert(!ParseDds(dds.data(), dds.size() - 1, &info));

    // Cubemap rejected
    WriteU32LE(dds.data() + 112, 0x200u);
    assert(!ParseDds(dds.data(), dds.size(), &info));
  }

  // 4b. ParseDds ignores garbage dwMipMapCount when DDSD_MIPMAPCOUNT (0x20000) is not set
  {
    uint8_t hdr[128];
    assert(BuildDdsHeader(16, 16, 1, kFmtDXT1, hdr));
    WriteU32LE(hdr + 28, 99u);  // garbage mip count, but DDSD_MIPMAPCOUNT is clear
    std::vector<uint8_t> dds(128 + 128, 0x33);
    std::memcpy(dds.data(), hdr, 128);
    DdsInfo info;
    assert(ParseDds(dds.data(), dds.size(), &info));
    assert(info.mips.size() == 1 && info.mips[0].byte_size == 128);
  }

  // 5. BuildDdsHeader + ParseDds roundtrip (A8R8G8B8)
  {
    uint8_t hdr[128];
    assert(BuildDdsHeader(8, 4, 1, kFmtA8R8G8B8, hdr));
    std::vector<uint8_t> dds(128 + 8 * 4 * 4, 0x11);
    std::memcpy(dds.data(), hdr, 128);
    DdsInfo info;
    assert(ParseDds(dds.data(), dds.size(), &info));
    assert(info.width == 8 && info.height == 4 && info.format == kFmtA8R8G8B8 && info.mips.size() == 1);
  }

  std::puts("texoverridetest: PASS");
  return 0;
}
