// texture_override & texture_dump: runtime D3D9 texture replacement and dumper.
//
// Replaces 2D game textures on the fly by the 64-bit FNV-1a hash of their mip 0 data
// (width, height, D3DFORMAT, tight mip0 rows — pitch-independent, matching tools/textures/texpipe.py).
//
// Replacement .dds files are loaded from `texture_override_dir` (default: "textures", scanning
// the root and one level of subdirectories for `<16-hex-hash>[_name].dds`) directly into
// D3DPOOL_DEFAULT via a short-lived D3DPOOL_SYSTEMMEM staging upload that is released immediately:
//   * 0 MB in 32-bit process virtual address space (avoids OOM crashes on heavy tracks)
//   * Full mipmap chain + DXT1/DXT3/DXT4/DXT5/A8R8G8B8 support
//   * Released automatically when the game releases the original texture (0 VRAM leaks)
//   * Released before Device::Reset and lazily reloaded on next SetTexture (alt-tab safe)
//   * Pure D3D9 vtable hooks (no .text patches; works on EN/RU/PL, native D3D9, and DXVK/Steam Deck)
#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "menu.h"
#include "ss_shared.h"
#include "texoverride_core.h"

namespace {

// IID_IDirect3DTexture9 = {85C31227-3DE5-4F00-9B3A-F11AC38C18B5} (defined locally so we don't link d3d9.lib)
constexpr GUID kIidTexture9 = {0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};

// IDirect3DDevice9 vtable slots
constexpr int kSlotCreateTexture = 23;
constexpr int kSlotUpdateTexture = 31;
constexpr int kSlotSetTexture = 65;

// IDirect3DTexture9 vtable slots
constexpr int kSlotTexRelease = 2;
constexpr int kSlotTexLockRect = 19;
constexpr int kSlotTexUnlockRect = 20;

// IDirect3DSurface9 vtable slots
constexpr int kSlotSurfLockRect = 13;
constexpr int kSlotSurfUnlockRect = 14;

using CreateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                         IDirect3DTexture9**, HANDLE*);
using UpdateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DBaseTexture9*, IDirect3DBaseTexture9*);
using SetTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);

using TexReleaseFn = ULONG(WINAPI*)(IUnknown*);
using TexLockRectFn = HRESULT(WINAPI*)(IDirect3DTexture9*, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using TexUnlockRectFn = HRESULT(WINAPI*)(IDirect3DTexture9*, UINT);

using SurfLockRectFn = HRESULT(WINAPI*)(IDirect3DSurface9*, D3DLOCKED_RECT*, const RECT*, DWORD);
using SurfUnlockRectFn = HRESULT(WINAPI*)(IDirect3DSurface9*);

// Config state (parsed once at startup)
bool g_parsed = false;
bool g_override_on = false;
volatile LONG g_override_live = 0;  // live A/B toggle in F1 menu (active when hooked)
volatile LONG g_dump_on = 0;
uint32_t g_dump_min_size = 64;
std::string g_override_dir = "textures";
std::string g_pack_setting = "all";
std::string g_dump_dir = "texture-dump";
bool g_hooked = false;

// Device hooks
CreateTextureFn o_create_texture = nullptr;
UpdateTextureFn o_update_texture = nullptr;
SetTextureFn o_set_texture = nullptr;

// Multiple vtables may exist per pool on native D3D9 / DXVK; track up to 8 cleanly.
constexpr int kMaxVts = 8;

struct TexVtEntry {
  void** vt = nullptr;
  TexReleaseFn orig_release = nullptr;
  TexLockRectFn orig_lock = nullptr;
  TexUnlockRectFn orig_unlock = nullptr;
};
TexVtEntry g_tex_vts[kMaxVts];
int g_tex_vt_n = 0;

struct SurfVtEntry {
  void** vt = nullptr;
  SurfLockRectFn orig_lock = nullptr;
  SurfUnlockRectFn orig_unlock = nullptr;
};
SurfVtEntry g_surf_vts[kMaxVts];
int g_surf_vt_n = 0;

SRWLOCK g_srw = SRWLOCK_INIT;
SRWLOCK g_vt_srw = SRWLOCK_INIT;
thread_local int t_inside = 0;

// Indexed override packs on disk (read-only after startup scan):
// pack 0 = "all" (root + all subfolders), pack 1..N = each direct subfolder of texture_override_dir.
struct PackEntry {
  std::string name;   // conf value (subfolder name, or "all")
  std::string label;  // uppercase menu label
  std::unordered_map<uint64_t, std::string> files;
};
std::vector<PackEntry> g_packs;
std::unordered_set<uint64_t> g_all_hashes;  // union of all packs so live switching catches every seen texture
volatile LONG g_active_pack = 0;
volatile LONG g_pack_gen = 1;

struct ActiveEntry {
  IDirect3DTexture9* hi = nullptr;  // owned D3DPOOL_DEFAULT override (nullptr until lazy load or after Reset/pack switch)
  uint64_t hash = 0;
  LONG tried_gen = 0;               // matches g_pack_gen once checked against active pack (avoids repeated disk I/O)
};
std::unordered_map<IDirect3DBaseTexture9*, ActiveEntry> g_active;
volatile LONG g_active_count = 0;

// Staging (D3DPOOL_SYSTEMMEM) textures hashed on UnlockRect(0), waiting for UpdateTexture(src, dst)
std::unordered_map<IDirect3DBaseTexture9*, uint64_t> g_staging_hash;

struct PendingLock {
  void* key = nullptr;            // texture or surface pointer
  IDirect3DTexture9* tex = nullptr;
  uint8_t* bits = nullptr;
  int pitch = 0;
  uint32_t w = 0;
  uint32_t h = 0;
  uint32_t fmt = 0;
  D3DPOOL pool = D3DPOOL_MANAGED;
  DWORD when = 0;
};
std::vector<PendingLock> g_pending;

// Textures queued for Release() on the render thread (avoids cross-thread D3D9 Release at race end)
std::vector<IDirect3DTexture9*> g_release_queue;
volatile LONG g_release_pending = 0;

std::unordered_set<uint64_t> g_dumped;
volatile LONG g_loaded_count = 0;
volatile LONG g_dumped_count = 0;
volatile LONG g_swap_logged = 0;
volatile LONG g_skip_diag = 0;
volatile LONG g_vt_overflow_logged = 0;

bool IsFullRect(const RECT* r, uint32_t w, uint32_t h) {
  if (!r) return true;
  return r->left == 0 && r->top == 0 && static_cast<uint32_t>(r->right) == w && static_cast<uint32_t>(r->bottom) == h;
}

std::string Setting(const char* env, const char* key) {
  const char* e = getenv(env);
  return e ? std::string(e) : ss_conf(key);
}

std::string ResolveGamePath(const std::string& raw) {
  std::string d = raw;
  std::replace(d.begin(), d.end(), '/', '\\');
  while (d.size() > 1 && d.back() == '\\' && !(d.size() == 3 && d[1] == ':')) d.pop_back();
  if (d.size() > 1 && (d[1] == ':' || (d[0] == '\\' && d[1] == '\\'))) return d;
  char exe[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return d;
  std::string base(exe, n);
  const size_t slash = base.find_last_of("\\/");
  if (slash == std::string::npos) return d;
  return base.substr(0, slash + 1) + d;
}

void ParseConfig() {
  if (g_parsed) return;
  g_parsed = true;
  g_override_on = texoverride::ParseBool(Setting("SS_TEXTURE_OVERRIDE", "texture_override"), false);
  InterlockedExchange(&g_override_live, g_override_on ? 1 : 0);
  const bool dump = texoverride::ParseBool(Setting("SS_TEXTURE_DUMP", "texture_dump"), false);
  InterlockedExchange(&g_dump_on, dump ? 1 : 0);
  g_dump_min_size = texoverride::ParseMinSize(Setting("SS_TEXTURE_DUMP_MIN_SIZE", "texture_dump_min_size"), 64);
  const std::string dir = Setting("SS_TEXTURE_OVERRIDE_DIR", "texture_override_dir");
  g_override_dir = ResolveGamePath(dir.empty() ? "textures" : dir);
  g_dump_dir = ResolveGamePath("texture-dump");
  const std::string pack = Setting("SS_TEXTURE_PACK", "texture_pack");
  if (!pack.empty()) g_pack_setting = pack;
}

std::string UpperLabel(const std::string& s) {
  std::string out = s;
  for (char& c : out) {
    if (c == '_' || c == '-') c = ' ';
    else c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

void ScanFolderFlat(const std::string& dir, std::unordered_map<uint64_t, std::string>* dst) {
  WIN32_FIND_DATAA fd;
  const std::string pattern = dir + "\\*";
  HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    uint64_t hv = 0;
    if (texoverride::ParseHashFilename(fd.cFileName, &hv)) {
      (*dst)[hv] = dir + "\\" + fd.cFileName;
    }
  } while (FindNextFileA(h, &fd));
  FindClose(h);
}

void RegisterPackMenuRow() {
  if (g_packs.size() <= 1) return;  // no subfolders -> no pack switcher needed
  MenuRow r;
  std::memset(&r, 0, sizeof r);
  r.key = "texture_pack";
  r.label = "TEXTURE PACK";
  r.page = MENU_PAGE_GRAPHICS;
  r.acts = MENU_LIVE;
  r.fallback = "all";
  r.unit = "";
  r.apply = ss_texoverride_apply;
  const size_t n = std::min<size_t>(g_packs.size(), static_cast<size_t>(kMenuMaxChoices));
  for (size_t i = 0; i < n; ++i) {
    r.choices[i] = {g_packs[i].name.c_str(), g_packs[i].label.c_str()};
  }
  ss_menu_register(r);
}

void IndexOverrides() {
  g_packs.clear();
  g_all_hashes.clear();
  InterlockedExchange(&g_active_pack, 0);
  if (!g_override_on) return;

  // Pack 0: "all" (root + all direct subfolders)
  PackEntry all_pack;
  all_pack.name = "all";
  all_pack.label = "ALL";
  ScanFolderFlat(g_override_dir, &all_pack.files);

  // Discover direct subfolders
  std::vector<std::string> subdirs;
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA((g_override_dir + "\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
      if (fd.cFileName[0] == '.' && (fd.cFileName[1] == '\0' || (fd.cFileName[1] == '.' && fd.cFileName[2] == '\0')))
        continue;
      subdirs.emplace_back(fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
  }
  std::sort(subdirs.begin(), subdirs.end());

  std::vector<PackEntry> sub_packs;
  size_t omitted_packs = 0;
  for (const std::string& sub : subdirs) {
    PackEntry pe;
    pe.name = sub;
    pe.label = UpperLabel(sub);
    ScanFolderFlat(g_override_dir + "\\" + sub, &pe.files);
    if (pe.files.empty()) continue;
    // Always merge into "all" even if there are more subfolders than menu choices
    for (const auto& kv : pe.files) all_pack.files[kv.first] = kv.second;
    if (sub_packs.size() < static_cast<size_t>(kMenuMaxChoices - 1)) {
      sub_packs.push_back(std::move(pe));
    } else {
      ++omitted_packs;
    }
  }
  if (omitted_packs > 0) {
    ss_log("[texoverride] warning: %zu subfolder(s) exceeded the %d-pack menu limit (still included in 'all')",
           omitted_packs, kMenuMaxChoices - 1);
  }

  for (const auto& kv : all_pack.files) g_all_hashes.insert(kv.first);

  g_packs.reserve(1 + sub_packs.size());
  g_packs.push_back(std::move(all_pack));
  for (PackEntry& pe : sub_packs) g_packs.push_back(std::move(pe));

  // Select configured pack if present
  LONG chosen = 0;
  for (size_t i = 0; i < g_packs.size(); ++i) {
    if (_stricmp(g_packs[i].name.c_str(), g_pack_setting.c_str()) == 0) {
      chosen = static_cast<LONG>(i);
      break;
    }
  }
  InterlockedExchange(&g_active_pack, chosen);
  ss_log("[texoverride] indexed %zu unique textures across %zu pack(s) in '%s' (active pack: '%s' [%zu files])",
         g_all_hashes.size(), g_packs.size(), g_override_dir.c_str(), g_packs[chosen].name.c_str(),
         g_packs[chosen].files.size());
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>* out) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
  const long sz = std::ftell(f);
  if (sz <= 128 || sz > (64L << 20)) { std::fclose(f); return false; }  // 64 MB sanity cap per texture
  std::rewind(f);
  out->resize(static_cast<size_t>(sz));
  const bool ok = std::fread(out->data(), 1, out->size(), f) == out->size();
  std::fclose(f);
  return ok;
}

// Creates a D3DPOOL_DEFAULT GPU texture from a .dds file on disk (0 MB in 32-bit process VA).
// Must be called WITHOUT holding g_srw.
IDirect3DTexture9* LoadOverrideDds(IDirect3DDevice9* dev, const std::string& path) {
  if (!dev || !o_create_texture || !o_update_texture) return nullptr;
  std::vector<uint8_t> buf;
  if (!ReadWholeFile(path, &buf)) {
    ss_log("[texoverride] failed to read '%s'", path.c_str());
    return nullptr;
  }
  texoverride::DdsInfo info;
  if (!texoverride::ParseDds(buf.data(), buf.size(), &info)) {
    ss_log("[texoverride] invalid or unsupported DDS '%s'", path.c_str());
    return nullptr;
  }

  ++t_inside;
  IDirect3DTexture9* gpu_tex = nullptr;
  IDirect3DTexture9* sys_tex = nullptr;
  const UINT levels = static_cast<UINT>(info.mips.size());
  const D3DFORMAT fmt = static_cast<D3DFORMAT>(info.format);

  HRESULT hr = o_create_texture(dev, info.width, info.height, levels, 0, fmt, D3DPOOL_DEFAULT, &gpu_tex, nullptr);
  if (SUCCEEDED(hr) && gpu_tex) {
    hr = o_create_texture(dev, info.width, info.height, levels, 0, fmt, D3DPOOL_SYSTEMMEM, &sys_tex, nullptr);
  }
  if (SUCCEEDED(hr) && gpu_tex && sys_tex) {
    bool copy_ok = true;
    for (UINT lv = 0; lv < levels; ++lv) {
      const texoverride::DdsMip& m = info.mips[lv];
      D3DLOCKED_RECT lr{};
      if (FAILED(sys_tex->LockRect(lv, &lr, nullptr, 0)) || !lr.pBits) {
        copy_ok = false;
        break;
      }
      if (lr.Pitch < static_cast<INT>(m.row_bytes)) {
        sys_tex->UnlockRect(lv);
        copy_ok = false;
        break;
      }
      const uint8_t* src = buf.data() + m.offset;
      uint8_t* dst = static_cast<uint8_t*>(lr.pBits);
      for (uint32_t r = 0; r < m.rows; ++r) {
        std::memcpy(dst + static_cast<size_t>(r) * static_cast<size_t>(lr.Pitch),
                    src + static_cast<size_t>(r) * m.row_bytes, m.row_bytes);
      }
      sys_tex->UnlockRect(lv);
    }
    if (copy_ok) {
      sys_tex->AddDirtyRect(nullptr);  // ensure all mip levels are marked dirty for UpdateTexture
      hr = o_update_texture(dev, sys_tex, gpu_tex);
    } else {
      hr = E_FAIL;
    }
  }
  if (sys_tex) sys_tex->Release();
  if (FAILED(hr) && gpu_tex) {
    gpu_tex->Release();
    gpu_tex = nullptr;
  }
  --t_inside;

  if (!gpu_tex) {
    ss_log("[texoverride] GPU upload failed for '%s' (%ux%u %s, hr=0x%08lx)", path.c_str(), info.width, info.height,
           texoverride::FormatTag(info.format), static_cast<unsigned long>(hr));
  } else {
    const LONG n = InterlockedIncrement(&g_loaded_count);
    if (n <= 8 || (n % 50) == 0) {
      ss_log("[texoverride] loaded #%ld: '%s' (%ux%u %s, %u mips -> D3DPOOL_DEFAULT)", n, path.c_str(), info.width,
             info.height, texoverride::FormatTag(info.format), levels);
    }
  }
  return gpu_tex;
}

void DrainReleaseQueue() {
  std::vector<IDirect3DTexture9*> doomed;
  AcquireSRWLockExclusive(&g_srw);
  if (!g_release_queue.empty()) doomed.swap(g_release_queue);
  InterlockedExchange(&g_release_pending, 0);
  ReleaseSRWLockExclusive(&g_srw);
  if (!doomed.empty()) {
    ++t_inside;
    for (IDirect3DTexture9* t : doomed) t->Release();
    --t_inside;
  }
}

void DumpMip0(uint64_t hv, const uint8_t* bits, int pitch, uint32_t w, uint32_t h, uint32_t fmt) {
  if (w < g_dump_min_size && h < g_dump_min_size) return;
  // Only dump block-compressed world/asset textures (DXT1/DXT3/DXT4/DXT5).
  // Uncompressed formats (A8/L8/A8R8G8B8) are Bink video planes, Scaleform font atlases,
  // and dynamic 64x768 lighting/LUT strips regenerated every second.
  const texoverride::SurfaceLayout l = texoverride::ComputeLayout(w, h, fmt);
  if (!l.Valid() || !l.compressed) return;
  AcquireSRWLockExclusive(&g_srw);
  const bool already = g_dumped.find(hv) != g_dumped.end();
  if (!already) g_dumped.insert(hv);
  ReleaseSRWLockExclusive(&g_srw);
  if (already) return;

  uint8_t hdr[128];
  if (!texoverride::BuildDdsHeader(w, h, 1, fmt, hdr)) return;

  CreateDirectoryA(g_dump_dir.c_str(), nullptr);
  char path[MAX_PATH];
  snprintf(path, sizeof path, "%s\\%016llx_%ux%u_%s.dds", g_dump_dir.c_str(), static_cast<unsigned long long>(hv), w, h,
           texoverride::FormatTag(fmt));
  if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;  // already on disk from a previous run

  // Atomic write via .tmp -> rename so a crash mid-dump never leaves a half-written .dds
  char tmp_path[MAX_PATH];
  if (snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path) >= static_cast<int>(sizeof tmp_path)) return;
  FILE* f = std::fopen(tmp_path, "wb");
  if (!f) return;
  bool ok = (std::fwrite(hdr, 1, 128, f) == 128);
  for (uint32_t r = 0; ok && r < l.rows; ++r) {
    ok = (std::fwrite(bits + static_cast<size_t>(r) * static_cast<size_t>(pitch), 1, l.row_bytes, f) == l.row_bytes);
  }
  std::fclose(f);
  if (!ok || !MoveFileExA(tmp_path, path, MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileA(tmp_path);
    return;
  }
  const LONG n = InterlockedIncrement(&g_dumped_count);
  if (n <= 5 || (n % 100) == 0) {
    ss_log("[texoverride] dumped #%ld: %s", n, path);
  }
}

void ClearOverrideFor(IDirect3DBaseTexture9* orig) {
  AcquireSRWLockExclusive(&g_srw);
  auto it = g_active.find(orig);
  if (it != g_active.end()) {
    if (it->second.hi) {
      g_release_queue.push_back(it->second.hi);
      InterlockedExchange(&g_release_pending, 1);
    }
    g_active.erase(it);
    InterlockedExchange(&g_active_count, static_cast<LONG>(g_active.size()));
  }
  ReleaseSRWLockExclusive(&g_srw);
}

// Records a pending override (hi = nullptr) so GPU creation happens strictly on the render thread in SetTexture.
void MarkOverridePending(IDirect3DBaseTexture9* orig, uint64_t hv) {
  if (g_all_hashes.find(hv) == g_all_hashes.end()) return;
  AcquireSRWLockExclusive(&g_srw);
  auto act = g_active.find(orig);
  if (act != g_active.end()) {
    if (act->second.hash != hv) {
      if (act->second.hi) {
        g_release_queue.push_back(act->second.hi);
        InterlockedExchange(&g_release_pending, 1);
        act->second.hi = nullptr;
      }
      act->second.hash = hv;
      act->second.tried_gen = 0;
    }
  } else {
    g_active[orig] = ActiveEntry{nullptr, hv, 0};
    InterlockedExchange(&g_active_count, static_cast<LONG>(g_active.size()));
  }
  ReleaseSRWLockExclusive(&g_srw);
}

// Render-thread only: loads and binds the GPU override for the currently selected pack.
IDirect3DTexture9* EnsureOverrideLoadedOnRenderThread(IDirect3DDevice9* dev, IDirect3DBaseTexture9* orig, uint64_t hv,
                                                      LONG cur_gen) {
  const LONG pack_idx = InterlockedCompareExchange(&g_active_pack, 0, 0);
  if (pack_idx < 0 || static_cast<size_t>(pack_idx) >= g_packs.size()) return nullptr;
  const auto& files = g_packs[static_cast<size_t>(pack_idx)].files;
  auto it = files.find(hv);
  if (it == files.end()) {
    // Mark checked for this pack generation so we don't re-check on every SetTexture call.
    AcquireSRWLockExclusive(&g_srw);
    auto act = g_active.find(orig);
    if (act != g_active.end() && act->second.hash == hv) act->second.tried_gen = cur_gen;
    ReleaseSRWLockExclusive(&g_srw);
    return nullptr;
  }

  IDirect3DTexture9* hi = LoadOverrideDds(dev, it->second);

  IDirect3DTexture9* old_hi = nullptr;
  bool kept = false;
  AcquireSRWLockExclusive(&g_srw);
  auto act = g_active.find(orig);
  if (act != g_active.end() && act->second.hash == hv) {
    act->second.tried_gen = cur_gen;
    if (hi) {
      old_hi = act->second.hi;
      act->second.hi = hi;
      hi->AddRef();  // caller's temporary ref
      kept = true;
    }
  }
  ReleaseSRWLockExclusive(&g_srw);

  if (old_hi) {
    ++t_inside;
    old_hi->Release();
    --t_inside;
  }
  if (hi && !kept) {
    ++t_inside;
    hi->Release();
    --t_inside;
    return nullptr;
  }
  return hi;
}

void OnMip0Unlocked(const PendingLock& p) {
  if (!p.tex || !p.bits || p.pitch <= 0) return;
  const uint64_t hv = texoverride::HashMip0(p.bits, p.pitch, p.w, p.h, p.fmt);
  if (hv == 0) {
    if (InterlockedCompareExchange(&g_dump_on, 0, 0) != 0 && p.w >= 64 && InterlockedIncrement(&g_skip_diag) <= 15) {
      ss_log("[texoverride] skipped mip0 unlock: %ux%u fmt=0x%08x (%s) pitch=%d pool=%d", p.w, p.h, p.fmt,
             texoverride::FormatTag(p.fmt), p.pitch, static_cast<int>(p.pool));
    }
    return;
  }

  if (InterlockedCompareExchange(&g_dump_on, 0, 0) != 0) {
    DumpMip0(hv, p.bits, p.pitch, p.w, p.h, p.fmt);
  }

  if (!g_override_on || g_all_hashes.empty()) return;

  const bool matched = g_all_hashes.find(hv) != g_all_hashes.end();
  if (p.pool == D3DPOOL_SYSTEMMEM) {
    AcquireSRWLockExclusive(&g_srw);
    if (matched) g_staging_hash[p.tex] = hv;
    else g_staging_hash.erase(p.tex);
    ReleaseSRWLockExclusive(&g_srw);
    return;
  }

  if (matched) {
    MarkOverridePending(p.tex, hv);
  } else {
    // If this texture object was reused with different pixels, queue its old override for render-thread release.
    ClearOverrideFor(p.tex);
  }
}

// ------------------------------------------------------------------ vtable lookup helpers

TexVtEntry* FindTexVt(void** vt) {
  AcquireSRWLockShared(&g_vt_srw);
  for (int i = 0; i < g_tex_vt_n; ++i) {
    if (g_tex_vts[i].vt == vt) {
      TexVtEntry* e = &g_tex_vts[i];
      ReleaseSRWLockShared(&g_vt_srw);
      return e;
    }
  }
  ReleaseSRWLockShared(&g_vt_srw);
  return nullptr;
}

SurfVtEntry* FindSurfVt(void** vt) {
  AcquireSRWLockShared(&g_vt_srw);
  for (int i = 0; i < g_surf_vt_n; ++i) {
    if (g_surf_vts[i].vt == vt) {
      SurfVtEntry* e = &g_surf_vts[i];
      ReleaseSRWLockShared(&g_vt_srw);
      return e;
    }
  }
  ReleaseSRWLockShared(&g_vt_srw);
  return nullptr;
}

// ------------------------------------------------------------------ IDirect3DTexture9 hooks

ULONG WINAPI HookTexRelease(IUnknown* unk) {
  void** vt = *reinterpret_cast<void***>(unk);
  TexVtEntry* e = FindTexVt(vt);
  TexReleaseFn orig = e ? e->orig_release : nullptr;
  if (!orig) return 0;

  const ULONG rc = orig(unk);
  if (rc == 0 && t_inside == 0) {
    AcquireSRWLockExclusive(&g_srw);
    auto it = g_active.find(reinterpret_cast<IDirect3DBaseTexture9*>(unk));
    if (it != g_active.end()) {
      if (it->second.hi) {
        g_release_queue.push_back(it->second.hi);
        InterlockedExchange(&g_release_pending, 1);
      }
      g_active.erase(it);
      InterlockedExchange(&g_active_count, static_cast<LONG>(g_active.size()));
    }
    g_staging_hash.erase(reinterpret_cast<IDirect3DBaseTexture9*>(unk));
    for (size_t i = g_pending.size(); i-- > 0;) {
      if (g_pending[i].key == unk || g_pending[i].tex == unk) {
        g_pending.erase(g_pending.begin() + static_cast<ptrdiff_t>(i));
      }
    }
    ReleaseSRWLockExclusive(&g_srw);
  }
  return rc;
}

HRESULT WINAPI HookTexLockRect(IDirect3DTexture9* tex, UINT level, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) {
  void** vt = *reinterpret_cast<void***>(tex);
  TexVtEntry* e = FindTexVt(vt);
  TexLockRectFn orig = e ? e->orig_lock : nullptr;
  if (!orig) return E_FAIL;

  if (t_inside > 0 || level != 0 || (flags & D3DLOCK_READONLY) != 0) {
    return orig(tex, level, lr, rect, flags);
  }

  ++t_inside;
  const HRESULT hr = orig(tex, level, lr, rect, flags);
  D3DSURFACE_DESC desc{};
  const bool got_desc = SUCCEEDED(hr) && lr && lr->pBits && SUCCEEDED(tex->GetLevelDesc(0, &desc));
  --t_inside;

  if (got_desc && !(desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC))) {
    if (IsFullRect(rect, desc.Width, desc.Height)) {
      PendingLock p;
      p.key = tex;
      p.tex = tex;
      p.bits = static_cast<uint8_t*>(lr->pBits);
      p.pitch = lr->Pitch;
      p.w = desc.Width;
      p.h = desc.Height;
      p.fmt = static_cast<uint32_t>(desc.Format);
      p.pool = desc.Pool;
      p.when = GetTickCount();
      AcquireSRWLockExclusive(&g_srw);
      for (size_t i = g_pending.size(); i-- > 0;) {
        if (g_pending[i].key == tex || (p.when - g_pending[i].when) > 10000u)
          g_pending.erase(g_pending.begin() + static_cast<ptrdiff_t>(i));
      }
      g_pending.push_back(p);
      ReleaseSRWLockExclusive(&g_srw);
    } else if (InterlockedCompareExchange(&g_dump_on, 0, 0) != 0 && desc.Width >= 64 &&
               InterlockedIncrement(&g_skip_diag) <= 15) {
      ss_log("[texoverride] partial TexLockRect(0) skipped: %ux%u rect=(%ld,%ld,%ld,%ld) fmt=%s", desc.Width,
             desc.Height, rect->left, rect->top, rect->right, rect->bottom,
             texoverride::FormatTag(static_cast<uint32_t>(desc.Format)));
    }
  }
  return hr;
}

HRESULT WINAPI HookTexUnlockRect(IDirect3DTexture9* tex, UINT level) {
  void** vt = *reinterpret_cast<void***>(tex);
  TexVtEntry* e = FindTexVt(vt);
  TexUnlockRectFn orig = e ? e->orig_unlock : nullptr;
  if (!orig) return E_FAIL;

  if (t_inside > 0 || level != 0) return orig(tex, level);

  PendingLock found;
  bool has_found = false;
  AcquireSRWLockExclusive(&g_srw);
  for (size_t i = g_pending.size(); i-- > 0;) {
    if (g_pending[i].key == tex) {
      found = g_pending[i];
      g_pending.erase(g_pending.begin() + static_cast<ptrdiff_t>(i));
      has_found = true;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_srw);

  if (has_found) OnMip0Unlocked(found);

  ++t_inside;
  const HRESULT hr = orig(tex, level);
  --t_inside;
  return hr;
}

// ------------------------------------------------------------------ IDirect3DSurface9 hooks

HRESULT WINAPI HookSurfLockRect(IDirect3DSurface9* surf, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) {
  void** vt = *reinterpret_cast<void***>(surf);
  SurfVtEntry* e = FindSurfVt(vt);
  SurfLockRectFn orig = e ? e->orig_lock : nullptr;
  if (!orig) return E_FAIL;

  if (t_inside > 0 || (flags & D3DLOCK_READONLY) != 0) {
    return orig(surf, lr, rect, flags);
  }

  ++t_inside;
  const HRESULT hr = orig(surf, lr, rect, flags);
  IDirect3DTexture9* parent_tex = nullptr;
  D3DSURFACE_DESC desc{};
  bool track = false;
  if (SUCCEEDED(hr) && lr && lr->pBits && SUCCEEDED(surf->GetDesc(&desc)) &&
      !(desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC)) &&
      IsFullRect(rect, desc.Width, desc.Height)) {
    if (SUCCEEDED(surf->GetContainer(kIidTexture9, reinterpret_cast<void**>(&parent_tex))) && parent_tex) {
      D3DSURFACE_DESC lv0{};
      if (SUCCEEDED(parent_tex->GetLevelDesc(0, &lv0)) && lv0.Width == desc.Width && lv0.Height == desc.Height) {
        track = true;
      }
      parent_tex->Release();
    }
  }
  --t_inside;

  if (track && parent_tex) {
    PendingLock p;
    p.key = surf;
    p.tex = parent_tex;
    p.bits = static_cast<uint8_t*>(lr->pBits);
    p.pitch = lr->Pitch;
    p.w = desc.Width;
    p.h = desc.Height;
    p.fmt = static_cast<uint32_t>(desc.Format);
    p.pool = desc.Pool;
    p.when = GetTickCount();
    AcquireSRWLockExclusive(&g_srw);
    for (size_t i = g_pending.size(); i-- > 0;) {
      if (g_pending[i].key == surf || (p.when - g_pending[i].when) > 10000u)
        g_pending.erase(g_pending.begin() + static_cast<ptrdiff_t>(i));
    }
    g_pending.push_back(p);
    ReleaseSRWLockExclusive(&g_srw);
  }
  return hr;
}

HRESULT WINAPI HookSurfUnlockRect(IDirect3DSurface9* surf) {
  void** vt = *reinterpret_cast<void***>(surf);
  SurfVtEntry* e = FindSurfVt(vt);
  SurfUnlockRectFn orig = e ? e->orig_unlock : nullptr;
  if (!orig) return E_FAIL;

  if (t_inside > 0) return orig(surf);

  PendingLock found;
  bool has_found = false;
  AcquireSRWLockExclusive(&g_srw);
  for (size_t i = g_pending.size(); i-- > 0;) {
    if (g_pending[i].key == surf) {
      found = g_pending[i];
      g_pending.erase(g_pending.begin() + static_cast<ptrdiff_t>(i));
      has_found = true;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_srw);

  if (has_found) OnMip0Unlocked(found);

  ++t_inside;
  const HRESULT hr = orig(surf);
  --t_inside;
  return hr;
}

// ------------------------------------------------------------------ Vtable installation

void EnsureTexAndSurfHooks(IDirect3DTexture9* tex) {
  if (!tex) return;
  void** tvt = *reinterpret_cast<void***>(tex);
  if (tvt && tvt[kSlotTexLockRect] != reinterpret_cast<void*>(&HookTexLockRect)) {
    AcquireSRWLockExclusive(&g_vt_srw);
    bool exists = false;
    for (int i = 0; i < g_tex_vt_n; ++i)
      if (g_tex_vts[i].vt == tvt) exists = true;
    if (!exists && g_tex_vt_n < kMaxVts) {
      TexVtEntry& e = g_tex_vts[g_tex_vt_n];
      e.vt = tvt;
      e.orig_release = reinterpret_cast<TexReleaseFn>(tvt[kSlotTexRelease]);
      e.orig_lock = reinterpret_cast<TexLockRectFn>(tvt[kSlotTexLockRect]);
      e.orig_unlock = reinterpret_cast<TexUnlockRectFn>(tvt[kSlotTexUnlockRect]);
      ++g_tex_vt_n;
      ss_write_word(&tvt[kSlotTexRelease], reinterpret_cast<uintptr_t>(&HookTexRelease));
      ss_write_word(&tvt[kSlotTexLockRect], reinterpret_cast<uintptr_t>(&HookTexLockRect));
      ss_write_word(&tvt[kSlotTexUnlockRect], reinterpret_cast<uintptr_t>(&HookTexUnlockRect));
    } else if (!exists && InterlockedExchange(&g_vt_overflow_logged, 1) == 0) {
      ss_log("[texoverride] warning: texture vtable table full (%d); some textures may not be intercepted", kMaxVts);
    }
    ReleaseSRWLockExclusive(&g_vt_srw);
  }

  ++t_inside;
  IDirect3DSurface9* surf = nullptr;
  if (SUCCEEDED(tex->GetSurfaceLevel(0, &surf)) && surf) {
    void** svt = *reinterpret_cast<void***>(surf);
    if (svt && svt[kSlotSurfLockRect] != reinterpret_cast<void*>(&HookSurfLockRect)) {
      AcquireSRWLockExclusive(&g_vt_srw);
      bool exists = false;
      for (int i = 0; i < g_surf_vt_n; ++i)
        if (g_surf_vts[i].vt == svt) exists = true;
      if (!exists && g_surf_vt_n < kMaxVts) {
        SurfVtEntry& e = g_surf_vts[g_surf_vt_n];
        e.vt = svt;
        e.orig_lock = reinterpret_cast<SurfLockRectFn>(svt[kSlotSurfLockRect]);
        e.orig_unlock = reinterpret_cast<SurfUnlockRectFn>(svt[kSlotSurfUnlockRect]);
        ++g_surf_vt_n;
        ss_write_word(&svt[kSlotSurfLockRect], reinterpret_cast<uintptr_t>(&HookSurfLockRect));
        ss_write_word(&svt[kSlotSurfUnlockRect], reinterpret_cast<uintptr_t>(&HookSurfUnlockRect));
      } else if (!exists && InterlockedExchange(&g_vt_overflow_logged, 1) == 0) {
        ss_log("[texoverride] warning: surface vtable table full (%d); some textures may not be intercepted", kMaxVts);
      }
      ReleaseSRWLockExclusive(&g_vt_srw);
    }
    surf->Release();
  }
  --t_inside;
}

// ------------------------------------------------------------------ IDirect3DDevice9 hooks

HRESULT WINAPI HookCreateTexture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt,
                                 D3DPOOL pool, IDirect3DTexture9** out, HANDLE* shared) {
  const HRESULT hr = o_create_texture(dev, w, h, levels, usage, fmt, pool, out, shared);
  if (SUCCEEDED(hr) && t_inside == 0 && out && *out &&
      !(usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC))) {
    EnsureTexAndSurfHooks(*out);
  }
  return hr;
}

HRESULT WINAPI HookUpdateTexture(IDirect3DDevice9* dev, IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst) {
  const HRESULT hr = o_update_texture(dev, src, dst);
  if (SUCCEEDED(hr) && t_inside == 0 && src && dst && g_override_on && !g_all_hashes.empty()) {
    uint64_t hv = 0;
    AcquireSRWLockShared(&g_srw);
    auto it = g_staging_hash.find(src);
    if (it != g_staging_hash.end()) hv = it->second;
    ReleaseSRWLockShared(&g_srw);
    if (hv != 0) MarkOverridePending(dst, hv);
    else ClearOverrideFor(dst);  // dst was reused with a non-overridden texture; drop any stale override
  }
  return hr;
}

HRESULT WINAPI HookSetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex) {
  if (t_inside > 0) return o_set_texture(dev, stage, tex);
  if (InterlockedCompareExchange(&g_release_pending, 0, 0) != 0) DrainReleaseQueue();
  if (!tex || InterlockedCompareExchange(&g_override_live, 0, 0) == 0 ||
      InterlockedCompareExchange(&g_active_count, 0, 0) == 0) {
    return o_set_texture(dev, stage, tex);
  }

  const LONG cur_gen = InterlockedCompareExchange(&g_pack_gen, 0, 0);
  IDirect3DTexture9* hi = nullptr;
  uint64_t reload_hash = 0;

  AcquireSRWLockShared(&g_srw);
  auto it = g_active.find(tex);
  if (it != g_active.end()) {
    hi = it->second.hi;
    if (hi) hi->AddRef();
    else if (it->second.tried_gen != cur_gen) reload_hash = it->second.hash;
  }
  ReleaseSRWLockShared(&g_srw);

  if (!hi && reload_hash != 0) {
    hi = EnsureOverrideLoadedOnRenderThread(dev, tex, reload_hash, cur_gen);
  }

  if (hi) {
    if (InterlockedExchange(&g_swap_logged, 1) == 0) {
      ss_log("[texoverride] first override texture bound on stage %lu", static_cast<unsigned long>(stage));
    }
    const HRESULT hr = o_set_texture(dev, stage, hi);
    ++t_inside;
    hi->Release();
    --t_inside;
    return hr;
  }
  return o_set_texture(dev, stage, tex);
}

}  // namespace

// ------------------------------------------------------------------ public hooks

bool ss_texoverride_wanted() {
  ParseConfig();
  return g_override_on || InterlockedCompareExchange(&g_dump_on, 0, 0) != 0;
}

void ss_texoverride_device(void* device) {
  ParseConfig();
  if (!ss_texoverride_wanted() || !device || g_hooked) return;
  IndexOverrides();

  void** vt = *reinterpret_cast<void***>(device);
  o_create_texture = reinterpret_cast<CreateTextureFn>(vt[kSlotCreateTexture]);
  o_update_texture = reinterpret_cast<UpdateTextureFn>(vt[kSlotUpdateTexture]);
  o_set_texture = reinterpret_cast<SetTextureFn>(vt[kSlotSetTexture]);

  if (!ss_write_word(&vt[kSlotCreateTexture], reinterpret_cast<uintptr_t>(&HookCreateTexture)) ||
      !ss_write_word(&vt[kSlotUpdateTexture], reinterpret_cast<uintptr_t>(&HookUpdateTexture)) ||
      !ss_write_word(&vt[kSlotSetTexture], reinterpret_cast<uintptr_t>(&HookSetTexture))) {
    ss_log("[texoverride] failed to hook IDirect3DDevice9 vtable; texture_override left off");
    return;
  }
  g_hooked = true;
  RegisterPackMenuRow();  // register only after hooks succeed so g_packs is immutable and row is guaranteed live
  ss_log("[texoverride] active (override=%s [%zu unique files], dump=%s [min=%upx])",
         g_override_on ? "on" : "off", g_all_hashes.size(),
         InterlockedCompareExchange(&g_dump_on, 0, 0) ? "on" : "off", g_dump_min_size);
}

void ss_texoverride_before_reset() {
  if (!g_hooked) return;
  std::vector<IDirect3DTexture9*> doomed;
  AcquireSRWLockExclusive(&g_srw);
  for (auto& kv : g_active) {
    if (kv.second.hi) {
      doomed.push_back(kv.second.hi);
      kv.second.hi = nullptr;  // kept with hash for lazy reload after Reset
      kv.second.tried_gen = 0;
    }
  }
  if (!g_release_queue.empty()) {
    doomed.insert(doomed.end(), g_release_queue.begin(), g_release_queue.end());
    g_release_queue.clear();
  }
  InterlockedExchange(&g_release_pending, 0);
  g_pending.clear();
  ReleaseSRWLockExclusive(&g_srw);

  if (!doomed.empty()) {
    ++t_inside;
    for (IDirect3DTexture9* t : doomed) t->Release();
    --t_inside;
    ss_log("[texoverride] released %zu default-pool override textures before Reset", doomed.size());
  }
}

bool ss_texoverride_apply(const char* key, const char* value) {
  if (!key || !g_hooked) return false;
  if (std::strcmp(key, "texture_override") == 0) {
    if (!g_override_on) return false;  // started off (no index built); menu shows RESTART NEEDED
    const bool on = texoverride::ParseBool(value ? value : "", false);
    InterlockedExchange(&g_override_live, on ? 1 : 0);
    ss_log("[texoverride] texture_override %s (live toggle from menu)", on ? "on" : "off");
    return true;
  }
  if (std::strcmp(key, "texture_pack") == 0) {
    if (!g_override_on || g_packs.empty()) return false;
    const char* want = value ? value : "all";
    LONG idx = -1;
    for (size_t i = 0; i < g_packs.size(); ++i) {
      if (_stricmp(g_packs[i].name.c_str(), want) == 0) {
        idx = static_cast<LONG>(i);
        break;
      }
    }
    if (idx < 0) return false;
    InterlockedExchange(&g_active_pack, idx);
    InterlockedIncrement(&g_pack_gen);
    AcquireSRWLockExclusive(&g_srw);
    for (auto& kv : g_active) {
      if (kv.second.hi) {
        g_release_queue.push_back(kv.second.hi);
        InterlockedExchange(&g_release_pending, 1);
        kv.second.hi = nullptr;
      }
      kv.second.tried_gen = 0;
    }
    ReleaseSRWLockExclusive(&g_srw);
    ss_log("[texoverride] texture_pack -> '%s' (%zu files, live switch)", g_packs[static_cast<size_t>(idx)].name.c_str(),
           g_packs[static_cast<size_t>(idx)].files.size());
    return true;
  }
  if (std::strcmp(key, "texture_dump") == 0) {
    const bool on = texoverride::ParseBool(value ? value : "", false);
    InterlockedExchange(&g_dump_on, on ? 1 : 0);
    ss_log("[texoverride] texture_dump %s (from menu)", on ? "on" : "off");
    return true;
  }
  return false;
}
