// texoverride_core.h: portable hash, DDS parser/writer, and config helpers for texture_override.
// Zero Windows headers so test/texoverridetest.cpp runs directly on the build machine.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace texoverride {

// D3DFORMAT numeric values (matches d3d9types.h).
constexpr uint32_t kFmtA8R8G8B8 = 21;
constexpr uint32_t kFmtX8R8G8B8 = 22;
constexpr uint32_t kFmtA8       = 28;
constexpr uint32_t kFmtA8B8G8R8 = 32;
constexpr uint32_t kFmtX8B8G8R8 = 33;
constexpr uint32_t kFmtL8       = 50;
constexpr uint32_t kFmtDXT1     = 0x31545844u;  // 'DXT1'
constexpr uint32_t kFmtDXT2     = 0x32545844u;  // 'DXT2'
constexpr uint32_t kFmtDXT3     = 0x33545844u;  // 'DXT3'
constexpr uint32_t kFmtDXT4     = 0x34545844u;  // 'DXT4'
constexpr uint32_t kFmtDXT5     = 0x35545844u;  // 'DXT5'

struct SurfaceLayout {
  uint32_t row_bytes = 0;  // tight bytes per row (or block-row for DXT)
  uint32_t rows = 0;       // pixel rows (or block rows for DXT)
  bool compressed = false;
  uint32_t block_bytes = 0;

  uint32_t TotalBytes() const { return row_bytes * rows; }
  bool Valid() const { return row_bytes > 0 && rows > 0; }
};

inline SurfaceLayout ComputeLayout(uint32_t w, uint32_t h, uint32_t fmt) {
  SurfaceLayout l;
  if (w == 0 || h == 0 || w > 16384 || h > 16384) return l;
  switch (fmt) {
    case kFmtDXT1:
      l.compressed = true;
      l.block_bytes = 8;
      l.row_bytes = ((w + 3u) / 4u) * 8u;
      l.rows = (h + 3u) / 4u;
      return l;
    case kFmtDXT2:
    case kFmtDXT3:
    case kFmtDXT4:
    case kFmtDXT5:
      l.compressed = true;
      l.block_bytes = 16;
      l.row_bytes = ((w + 3u) / 4u) * 16u;
      l.rows = (h + 3u) / 4u;
      return l;
    case kFmtA8R8G8B8:
    case kFmtX8R8G8B8:
    case kFmtA8B8G8R8:
    case kFmtX8B8G8R8:
      l.row_bytes = w * 4u;
      l.rows = h;
      return l;
    case kFmtA8:
    case kFmtL8:
      l.row_bytes = w;
      l.rows = h;
      return l;
    default:
      return l;
  }
}

inline const char* FormatTag(uint32_t fmt) {
  switch (fmt) {
    case kFmtDXT1:     return "DXT1";
    case kFmtDXT2:     return "DXT2";
    case kFmtDXT3:     return "DXT3";
    case kFmtDXT4:     return "DXT4";
    case kFmtDXT5:     return "DXT5";
    case kFmtA8R8G8B8: return "A8R8G8B8";
    case kFmtX8R8G8B8: return "X8R8G8B8";
    case kFmtA8B8G8R8: return "A8B8G8R8";
    case kFmtX8B8G8R8: return "X8B8G8R8";
    case kFmtL8:       return "L8";
    case kFmtA8:       return "A8";
    default:           return "UNK";
  }
}

inline uint64_t Fnv1aUpdate(uint64_t h, const void* data, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

inline uint64_t Fnv1aUpdateU32(uint64_t h, uint32_t v) {
  uint8_t b[4] = {
      static_cast<uint8_t>(v & 0xFFu),
      static_cast<uint8_t>((v >> 8) & 0xFFu),
      static_cast<uint8_t>((v >> 16) & 0xFFu),
      static_cast<uint8_t>((v >> 24) & 0xFFu),
  };
  return Fnv1aUpdate(h, b, 4);
}

// Pitch-independent 64-bit FNV-1a of (width, height, format, tight mip0 rows).
// Matches tools/textures/texpipe.py hash_mip0() identically.
inline uint64_t HashMip0(const uint8_t* bits, int pitch, uint32_t w, uint32_t h, uint32_t fmt) {
  if (!bits || pitch <= 0) return 0;
  const SurfaceLayout l = ComputeLayout(w, h, fmt);
  if (!l.Valid() || static_cast<uint32_t>(pitch) < l.row_bytes) return 0;
  uint64_t hv = 14695981039346656037ULL;
  hv = Fnv1aUpdateU32(hv, w);
  hv = Fnv1aUpdateU32(hv, h);
  hv = Fnv1aUpdateU32(hv, fmt);
  for (uint32_t r = 0; r < l.rows; ++r) {
    hv = Fnv1aUpdate(hv, bits + static_cast<size_t>(r) * static_cast<size_t>(pitch), l.row_bytes);
  }
  return hv;
}

// Parses a leading 16-hex-digit hash from a filename (e.g. "0123456789abcdef.dds" or
// "0123456789abcdef_road.dds"). Requires ".dds" extension (case-insensitive).
inline bool ParseHashFilename(const char* name, uint64_t* out_hash) {
  if (!name || !out_hash) return false;
  const size_t len = std::strlen(name);
  if (len < 20) return false;  // 16 hex + ".dds"
  // Check ".dds" suffix
  if (std::tolower(static_cast<unsigned char>(name[len - 4])) != '.' ||
      std::tolower(static_cast<unsigned char>(name[len - 3])) != 'd' ||
      std::tolower(static_cast<unsigned char>(name[len - 2])) != 'd' ||
      std::tolower(static_cast<unsigned char>(name[len - 1])) != 's') {
    return false;
  }
  // Character right after 16 hex digits must be '.' or '_' or '-'
  const char sep = name[16];
  if (sep != '.' && sep != '_' && sep != '-') return false;
  uint64_t v = 0;
  for (int i = 0; i < 16; ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    uint64_t nib = 0;
    if (c >= '0' && c <= '9') nib = c - '0';
    else if (c >= 'a' && c <= 'f') nib = 10 + (c - 'a');
    else if (c >= 'A' && c <= 'F') nib = 10 + (c - 'A');
    else return false;
    v = (v << 4) | nib;
  }
  *out_hash = v;
  return true;
}

inline uint32_t ReadU32LE(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline void WriteU32LE(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFFu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

struct DdsMip {
  size_t offset = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t row_bytes = 0;
  uint32_t rows = 0;
  uint32_t byte_size = 0;
};

struct DdsInfo {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  std::vector<DdsMip> mips;
};

// Parses a standard 2D DDS file (128-byte header). Rejects cubemaps, volume textures, and DX10 headers.
inline bool ParseDds(const uint8_t* data, size_t size, DdsInfo* out) {
  if (!data || !out || size < 128) return false;
  if (data[0] != 'D' || data[1] != 'D' || data[2] != 'S' || data[3] != ' ') return false;
  if (ReadU32LE(data + 4) != 124u) return false;

  const uint32_t flags = ReadU32LE(data + 8);
  const uint32_t height = ReadU32LE(data + 12);
  const uint32_t width = ReadU32LE(data + 16);
  uint32_t mip_count = (flags & 0x20000u) ? ReadU32LE(data + 28) : 1u;
  if (mip_count == 0) mip_count = 1;
  if (mip_count > 16) return false;

  const uint32_t caps2 = ReadU32LE(data + 112);
  if (caps2 & 0x200200u) return false;  // reject cubemap (0x200) or volume (0x200000)

  const uint32_t pf_size = ReadU32LE(data + 76);
  const uint32_t pf_flags = ReadU32LE(data + 80);
  const uint32_t pf_fourcc = ReadU32LE(data + 84);
  const uint32_t pf_bpp = ReadU32LE(data + 88);
  const uint32_t pf_r = ReadU32LE(data + 92);
  const uint32_t pf_g = ReadU32LE(data + 96);
  const uint32_t pf_b = ReadU32LE(data + 100);
  const uint32_t pf_a = ReadU32LE(data + 104);
  if (pf_size != 32u) return false;

  uint32_t fmt = 0;
  if (pf_flags & 0x4u) {  // DDPF_FOURCC
    if (pf_fourcc == kFmtDXT1 || pf_fourcc == kFmtDXT2 || pf_fourcc == kFmtDXT3 ||
        pf_fourcc == kFmtDXT4 || pf_fourcc == kFmtDXT5) {
      fmt = pf_fourcc;
    } else {
      return false;
    }
  } else if (pf_flags & 0x40u) {  // DDPF_RGB
    if (pf_bpp != 32u) return false;
    if (pf_r == 0x00FF0000u && pf_g == 0x0000FF00u && pf_b == 0x000000FFu) {
      fmt = (pf_flags & 0x1u) && pf_a == 0xFF000000u ? kFmtA8R8G8B8 : kFmtX8R8G8B8;
    } else if (pf_r == 0x000000FFu && pf_g == 0x0000FF00u && pf_b == 0x00FF0000u) {
      fmt = (pf_flags & 0x1u) && pf_a == 0xFF000000u ? kFmtA8B8G8R8 : kFmtX8B8G8R8;
    } else {
      return false;
    }
  } else if ((pf_flags & 0x20000u) && pf_bpp == 8u) {  // DDPF_LUMINANCE
    fmt = kFmtL8;
  } else if ((pf_flags & 0x2u) && pf_bpp == 8u) {  // DDPF_ALPHA
    fmt = kFmtA8;
  } else {
    return false;
  }

  DdsInfo info;
  info.width = width;
  info.height = height;
  info.format = fmt;
  info.mips.reserve(mip_count);

  size_t off = 128;
  uint32_t mw = width;
  uint32_t mh = height;
  for (uint32_t i = 0; i < mip_count; ++i) {
    const SurfaceLayout l = ComputeLayout(mw, mh, fmt);
    if (!l.Valid()) return false;
    const uint32_t bytes = l.TotalBytes();
    if (bytes > size - off) return false;
    DdsMip m;
    m.offset = off;
    m.width = mw;
    m.height = mh;
    m.row_bytes = l.row_bytes;
    m.rows = l.rows;
    m.byte_size = bytes;
    info.mips.push_back(m);
    off += bytes;
    mw = std::max(1u, mw >> 1);
    mh = std::max(1u, mh >> 1);
  }

  *out = std::move(info);
  return true;
}

// Builds a standard 128-byte DDS header for dumping a 2D texture.
inline bool BuildDdsHeader(uint32_t w, uint32_t h, uint32_t levels, uint32_t fmt, uint8_t out[128]) {
  const SurfaceLayout l = ComputeLayout(w, h, fmt);
  if (!l.Valid() || !out) return false;
  if (levels == 0) levels = 1;
  std::memset(out, 0, 128);
  out[0] = 'D'; out[1] = 'D'; out[2] = 'S'; out[3] = ' ';
  WriteU32LE(out + 4, 124u);
  uint32_t flags = 0x1u | 0x2u | 0x4u | 0x1000u;  // CAPS | HEIGHT | WIDTH | PIXELFORMAT
  if (l.compressed) flags |= 0x80000u;            // LINEARSIZE
  else flags |= 0x8u;                             // PITCH
  if (levels > 1) flags |= 0x20000u;              // MIPMAPCOUNT
  WriteU32LE(out + 8, flags);
  WriteU32LE(out + 12, h);
  WriteU32LE(out + 16, w);
  WriteU32LE(out + 20, l.compressed ? l.TotalBytes() : l.row_bytes);
  WriteU32LE(out + 28, levels);

  // DDS_PIXELFORMAT at offset 76
  WriteU32LE(out + 76, 32u);
  if (l.compressed) {
    WriteU32LE(out + 80, 0x4u);  // DDPF_FOURCC
    WriteU32LE(out + 84, fmt);
  } else if (fmt == kFmtA8R8G8B8 || fmt == kFmtX8R8G8B8) {
    WriteU32LE(out + 80, fmt == kFmtA8R8G8B8 ? 0x41u : 0x40u);
    WriteU32LE(out + 88, 32u);
    WriteU32LE(out + 92, 0x00FF0000u);
    WriteU32LE(out + 96, 0x0000FF00u);
    WriteU32LE(out + 100, 0x000000FFu);
    WriteU32LE(out + 104, fmt == kFmtA8R8G8B8 ? 0xFF000000u : 0u);
  } else if (fmt == kFmtA8B8G8R8 || fmt == kFmtX8B8G8R8) {
    WriteU32LE(out + 80, fmt == kFmtA8B8G8R8 ? 0x41u : 0x40u);
    WriteU32LE(out + 88, 32u);
    WriteU32LE(out + 92, 0x000000FFu);
    WriteU32LE(out + 96, 0x0000FF00u);
    WriteU32LE(out + 100, 0x00FF0000u);
    WriteU32LE(out + 104, fmt == kFmtA8B8G8R8 ? 0xFF000000u : 0u);
  } else if (fmt == kFmtL8) {
    WriteU32LE(out + 80, 0x20000u);
    WriteU32LE(out + 88, 8u);
    WriteU32LE(out + 92, 0xFFu);
  } else if (fmt == kFmtA8) {
    WriteU32LE(out + 80, 0x2u);
    WriteU32LE(out + 88, 8u);
    WriteU32LE(out + 104, 0xFFu);
  } else {
    return false;
  }

  uint32_t caps = 0x1000u;  // DDSCAPS_TEXTURE
  if (levels > 1) caps |= 0x400008u;  // COMPLEX | MIPMAP
  WriteU32LE(out + 108, caps);
  return true;
}

inline bool ParseBool(const std::string& raw, bool fallback) {
  std::string v = raw;
  for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
  if (v == "0" || v == "false" || v == "no" || v == "off") return false;
  return fallback;
}

inline uint32_t ParseMinSize(const std::string& raw, uint32_t fallback) {
  if (raw.empty()) return fallback;
  uint32_t v = 0;
  for (char c : raw) {
    if (c < '0' || c > '9') return fallback;
    v = v * 10u + static_cast<uint32_t>(c - '0');
    if (v > 4096u) return 4096u;
  }
  return v;
}

}  // namespace texoverride
