// arkdump.cpp: fast native C++ extractor for embedded compressed DDS textures in Split/Second .ark archives.
// Reuses src/arkscan.cpp (Okumura LZSS) and src/texoverride_core.h (DDS parser/header + FNV-1a HashMip0).
//
// Usage: arkdump <out-dir> <min-size> <ark1> [ark2 ...]
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

#include "../../src/arkscan.h"
#include "../../src/texoverride_core.h"

namespace fs = std::filesystem;

namespace {

uint32_t Rd32(const uint8_t* p) {
  uint32_t v = 0;
  std::memcpy(&v, p, 4);
  return v;
}

int FSeek64(FILE* f, int64_t off, int origin) {
#ifdef _WIN32
  return _fseeki64(f, off, origin);
#else
  return fseeko(f, static_cast<off_t>(off), origin);
#endif
}

int64_t FTell64(FILE* f) {
#ifdef _WIN32
  return _ftelli64(f);
#else
  return static_cast<int64_t>(ftello(f));
#endif
}

bool WriteAtomic(const fs::path& dst, const uint8_t* hdr, const uint8_t* mip0, size_t mip0_len) {
  fs::path tmp = dst;
  tmp += ".tmp";
  FILE* f = std::fopen(tmp.string().c_str(), "wb");
  if (!f) return false;
  const bool ok = (std::fwrite(hdr, 1, 128, f) == 128) && (std::fwrite(mip0, 1, mip0_len, f) == mip0_len);
  std::fclose(f);
  if (!ok) {
    std::error_code ec;
    fs::remove(tmp, ec);
    return false;
  }
  std::error_code ec;
  fs::rename(tmp, dst, ec);
  if (ec) {
    fs::remove(dst, ec);
    ec.clear();
    fs::rename(tmp, dst, ec);
    if (ec) {
      fs::remove(tmp, ec);
      return false;
    }
  }
  return true;
}

int ScanOneArchive(const fs::path& ark_path, const fs::path& out_dir, uint32_t min_size,
                   std::unordered_set<uint64_t>* existing) {
  FILE* f = std::fopen(ark_path.string().c_str(), "rb");
  if (!f) return -1;
  if (FSeek64(f, 0, SEEK_END) != 0) {
    std::fclose(f);
    return -1;
  }
  const int64_t fsize = FTell64(f);
  if (fsize < 0x18 || FSeek64(f, 0, SEEK_SET) != 0) {
    std::fclose(f);
    return -1;
  }

  uint8_t head[0x18];
  if (std::fread(head, 1, 0x18, f) != 0x18) {
    std::fclose(f);
    return -1;
  }
  const uint32_t ver = Rd32(head);
  const uint32_t f4 = Rd32(head + 4);
  const uint32_t count = Rd32(head + 8);
  const uint32_t fc = Rd32(head + 12);
  const uint32_t named = Rd32(head + 16);
  const uint32_t f14 = Rd32(head + 20);
  if (ver != 0x00010000u || named != 0u || fc != 0x10u || f4 != 0x10u + 20u * count || f14 != f4) {
    std::fclose(f);
    return -1;
  }

  std::vector<uint8_t> toc(static_cast<size_t>(count) * 20u);
  if (std::fread(toc.data(), 1, toc.size(), f) != toc.size()) {
    std::fclose(f);
    return -1;
  }

  std::vector<uint8_t> raw, dec;
  int added = 0;

  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* e = toc.data() + static_cast<size_t>(i) * 20u;
    const uint32_t flags = Rd32(e);
    const uint32_t off = Rd32(e + 4);
    const uint32_t csize = Rd32(e + 8);
    const uint32_t usize = Rd32(e + 12);
    if ((flags != 0u && flags != 1u) || usize > (64u << 20) || csize > (64u << 20)) continue;
    if (static_cast<int64_t>(off) + static_cast<int64_t>(csize) > fsize) continue;

    raw.resize(csize);
    if (FSeek64(f, static_cast<int64_t>(off), SEEK_SET) != 0) continue;
    if (std::fread(raw.data(), 1, csize, f) != csize) continue;

    const uint8_t* data = nullptr;
    size_t dsize = 0;
    if (flags == 0u) {
      data = raw.data();
      dsize = csize;
    } else {
      if (csize < 4u || Rd32(raw.data()) != usize) continue;
      dec.resize(usize);
      if (arkscan::Lzss(raw.data() + 4, csize - 4, dec.data(), usize) != usize) continue;
      data = dec.data();
      dsize = usize;
    }

    // Fast skip: only members containing "DDS " can hold textures (SXET sets start with "SXET")
    if (dsize < 132) continue;
    size_t pos = 0;
    while (pos + 128 <= dsize) {
      const uint8_t* hit = static_cast<const uint8_t*>(std::memchr(data + pos, 'D', dsize - pos));
      if (!hit) break;
      const size_t idx = static_cast<size_t>(hit - data);
      if (idx + 128 <= dsize && data[idx + 1] == 'D' && data[idx + 2] == 'S' && data[idx + 3] == ' ' &&
          Rd32(data + idx + 4) == 124u) {
        texoverride::DdsInfo info;
        if (texoverride::ParseDds(data + idx, dsize - idx, &info)) {
          const auto layout = texoverride::ComputeLayout(info.width, info.height, info.format);
          if (layout.Valid() && layout.compressed && std::max(info.width, info.height) >= min_size &&
              !info.mips.empty()) {
            const auto& m0 = info.mips[0];
            const uint8_t* mip0 = data + idx + m0.offset;
            const uint64_t hv = texoverride::HashMip0(mip0, static_cast<int>(m0.row_bytes), info.width, info.height,
                                                      info.format);
            if (hv != 0 && existing->find(hv) == existing->end()) {
              uint8_t hdr[128];
              if (texoverride::BuildDdsHeader(info.width, info.height, 1, info.format, hdr)) {
                char fn[96];
                std::snprintf(fn, sizeof fn, "%016llx_%ux%u_%s.dds", static_cast<unsigned long long>(hv), info.width,
                              info.height, texoverride::FormatTag(info.format));
                if (WriteAtomic(out_dir / fn, hdr, mip0, m0.byte_size)) {
                  existing->insert(hv);
                  ++added;
                }
              }
            }
          }
        }
      }
      pos = idx + 1;
    }
  }

  std::fclose(f);
  return added;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "Usage: arkdump <out-dir> <min-size> <ark1> [ark2 ...]\n");
    return 1;
  }
  const fs::path out_dir = argv[1];
  const uint32_t min_size = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10));
  std::error_code ec;
  fs::create_directories(out_dir, ec);

  std::unordered_set<uint64_t> existing;
  for (const auto& entry : fs::directory_iterator(out_dir, ec)) {
    if (!entry.is_regular_file()) continue;
    uint64_t hv = 0;
    if (texoverride::ParseHashFilename(entry.path().filename().string().c_str(), &hv)) {
      existing.insert(hv);
    }
  }

  const int n_arks = argc - 3;
  std::printf("[dump-arks/c++] scanning %d archive(s) -> '%s' (%zu already in dump) ...\n", n_arks,
              out_dir.string().c_str(), existing.size());
  std::fflush(stdout);

  int total_added = 0;
  for (int i = 0; i < n_arks; ++i) {
    const fs::path ap = argv[3 + i];
    const int added = ScanOneArchive(ap, out_dir, min_size, &existing);
    if (added < 0) {
      std::printf("  [%d/%d] %-32s skipped\n", i + 1, n_arks, ap.filename().string().c_str());
    } else {
      total_added += added;
      std::printf("  [%d/%d] %-32s +%d new\n", i + 1, n_arks, ap.filename().string().c_str(), added);
    }
    std::fflush(stdout);
  }

  std::printf("[dump-arks/c++] DONE: +%d new textures added (total %zu in '%s')\n", total_added, existing.size(),
              out_dir.string().c_str());
  return 0;
}
