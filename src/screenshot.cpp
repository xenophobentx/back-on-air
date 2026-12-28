// In-game lossless PNG screenshot capture on F11 (screenshot_mode: all | game).
// Copies the back buffer on the render thread (~3 ms), then decodes HDR10 PQ (if active) and encodes PNG on a
// background worker thread via Windows Imaging Component (WIC, with a 24-bit BMP fallback) so gameplay never hitches.
// Saves into screenshots\SplitSecond_YYYYMMDD_HHMMSS_mmm.png beside the DLL. Log: [shot].
#include <windows.h>
#include <d3d9.h>
#include <d3dx9.h>
#include <wincodec.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "menu.h"
#include "ss_shared.h"

namespace {

enum ShotMode {
  SHOT_ALL = 0,   // final back buffer as shown on screen (3D + game HUD + overlays)
  SHOT_GAME = 1,  // back buffer before F1 menu / patch overlays (3D + game HUD)
};

volatile LONG g_mode = SHOT_ALL;
volatile LONG g_saving = 0;  // prevents spawning overlapping background encodes on F11 spam
bool g_on = false;
bool g_f11_prev = false;
bool g_pending = false;      // capture requested by F11

CRITICAL_SECTION g_toast_cs;
bool g_toast_cs_init = false;
DWORD g_toast_until = 0;     // GetTickCount() deadline for the "SCREENSHOT SAVED" banner
std::string g_toast_text;

void EnsureToastCs() {
  if (!g_toast_cs_init) {
    InitializeCriticalSection(&g_toast_cs);
    g_toast_cs_init = true;
  }
}

void SetToast(const std::string& text) {
  EnsureToastCs();
  EnterCriticalSection(&g_toast_cs);
  g_toast_text = text;
  g_toast_until = GetTickCount() + 2500;
  LeaveCriticalSection(&g_toast_cs);
}

int ParseMode(const std::string& v) {
  return (v == "game" || v == "no_overlay") ? SHOT_GAME : SHOT_ALL;
}

const char* ModeName(int m) { return m == SHOT_GAME ? "game" : "all"; }

bool GameInFront() {
  HWND fg = GetForegroundWindow();
  if (!fg) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  return pid == GetCurrentProcessId();
}

// Builds "<dll_dir>screenshots\SplitSecond_YYYYMMDD_HHMMSS_mmm.<ext>" and ensures the folder exists.
std::string MakeShotPath(const char* ext) {
  char dir[MAX_PATH] = {};
  HMODULE me = nullptr;
  GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<const char*>(&MakeShotPath), &me);
  GetModuleFileNameA(me, dir, sizeof dir);
  char* slash = strrchr(dir, '\\');
  if (slash) slash[1] = 0;
  std::string folder = std::string(dir) + "screenshots";
  CreateDirectoryA(folder.c_str(), nullptr);
  SYSTEMTIME st;
  GetLocalTime(&st);
  char name[96];
  snprintf(name, sizeof name, "\\SplitSecond_%04u%02u%02u_%02u%02u%02u_%03u.%s",
           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, ext);
  return folder + name;
}

bool WriteBmpFallback(const char* path, const unsigned char* bgra, int w, int h) {
  FILE* f = fopen(path, "wb");
  if (!f) return false;
  const int row = w * 3, pad = (4 - row % 4) % 4, size = (row + pad) * h;
  BITMAPFILEHEADER fh = {};
  BITMAPINFOHEADER ih = {};
  fh.bfType = 0x4D42;
  fh.bfOffBits = sizeof fh + sizeof ih;
  fh.bfSize = fh.bfOffBits + size;
  ih.biSize = sizeof ih;
  ih.biWidth = w;
  ih.biHeight = h;
  ih.biPlanes = 1;
  ih.biBitCount = 24;
  ih.biSizeImage = size;
  fwrite(&fh, sizeof fh, 1, f);
  fwrite(&ih, sizeof ih, 1, f);
  std::vector<unsigned char> line(row + pad, 0);
  for (int y = h - 1; y >= 0; --y) {
    const unsigned char* src = bgra + static_cast<size_t>(y) * w * 4;
    for (int x = 0; x < w; ++x) {
      line[x * 3 + 0] = src[x * 4 + 0];
      line[x * 3 + 1] = src[x * 4 + 1];
      line[x * 3 + 2] = src[x * 4 + 2];
    }
    fwrite(line.data(), line.size(), 1, f);
  }
  fclose(f);
  return true;
}

// Encodes tightly-packed 32-bit BGRX pixels into a lossless 24-bit RGB PNG via WIC (pure CPU, worker thread).
bool WritePngWic(const char* path, const unsigned char* bgrx, UINT w, UINT h) {
  using CoInitExFn = HRESULT(WINAPI*)(LPVOID, DWORD);
  using CoUninitFn = void(WINAPI*)();
  using CoCreateFn = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
  HMODULE ole = LoadLibraryA("ole32.dll");
  if (!ole) return false;
  auto co_init = reinterpret_cast<CoInitExFn>(GetProcAddress(ole, "CoInitializeEx"));
  auto co_uninit = reinterpret_cast<CoUninitFn>(GetProcAddress(ole, "CoUninitialize"));
  auto co_create = reinterpret_cast<CoCreateFn>(GetProcAddress(ole, "CoCreateInstance"));
  if (!co_init || !co_uninit || !co_create) {
    FreeLibrary(ole);
    return false;
  }

  const HRESULT hr_init = co_init(nullptr, COINIT_MULTITHREADED);
  const bool need_uninit = SUCCEEDED(hr_init);

  bool ok = false;
  IWICImagingFactory* fac = nullptr;
  IWICStream* stream = nullptr;
  IWICBitmapEncoder* enc = nullptr;
  IWICBitmapFrameEncode* frame = nullptr;
  if (SUCCEEDED(co_create(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                          reinterpret_cast<void**>(&fac))) &&
      fac) {
    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    std::vector<wchar_t> wpath(wlen > 0 ? wlen : 1, 0);
    if (wlen > 0) MultiByteToWideChar(CP_ACP, 0, path, -1, wpath.data(), wlen);
    if (SUCCEEDED(fac->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(wpath.data(), GENERIC_WRITE)) &&
        SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
        SUCCEEDED(frame->SetSize(w, h))) {
      WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
      if (SUCCEEDED(frame->SetPixelFormat(&pf)) && IsEqualGUID(pf, GUID_WICPixelFormat24bppBGR)) {
        const UINT stride = w * 3;
        std::vector<unsigned char> bgr(static_cast<size_t>(stride) * h);
        for (UINT y = 0; y < h; ++y) {
          const unsigned char* s = bgrx + static_cast<size_t>(y) * w * 4;
          unsigned char* d = bgr.data() + static_cast<size_t>(y) * stride;
          for (UINT x = 0; x < w; ++x) {
            d[x * 3 + 0] = s[x * 4 + 0];
            d[x * 3 + 1] = s[x * 4 + 1];
            d[x * 3 + 2] = s[x * 4 + 2];
          }
        }
        if (SUCCEEDED(frame->WritePixels(h, stride, static_cast<UINT>(bgr.size()), bgr.data())) &&
            SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit())) {
          ok = true;
        }
      }
    }
  }
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  if (fac) fac->Release();
  if (need_uninit) co_uninit();
  FreeLibrary(ole);
  return ok;
}

struct ShotJob {
  std::vector<unsigned char> raw;  // tightly packed w * h * 4 bytes
  UINT w = 0, h = 0;
  D3DFORMAT fmt = D3DFMT_UNKNOWN;
  bool hdr_pq = false;
  float paper = 200.0f;
  std::string tag;
};

void Decode10To8InPlace(ShotJob& job) {
  static float lut[1024];
  static bool have_lut = false;
  if (job.hdr_pq && !have_lut) {
    for (int i = 0; i < 1024; ++i) {
      const double p = pow(i / 1023.0, 1.0 / 78.84375);
      const double n = (p > 0.8359375 ? p - 0.8359375 : 0.0) / (18.8515625 - 18.6875 * p);
      lut[i] = static_cast<float>(10000.0 * pow(n, 1.0 / 0.1593017578125));
    }
    have_lut = true;
  }
  auto srgb = [](float v) -> unsigned char {
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return static_cast<unsigned char>(255.0f * powf(v, 1.0f / 2.2f) + 0.5f);
  };
  const size_t count = static_cast<size_t>(job.w) * job.h;
  uint32_t* px = reinterpret_cast<uint32_t*>(job.raw.data());
  for (size_t i = 0; i < count; ++i) {
    const uint32_t v = px[i];
    unsigned char* dp = job.raw.data() + i * 4;
    if (!job.hdr_pq) {
      dp[0] = static_cast<unsigned char>((v & 1023) >> 2);
      dp[1] = static_cast<unsigned char>(((v >> 10) & 1023) >> 2);
      dp[2] = static_cast<unsigned char>(((v >> 20) & 1023) >> 2);
      dp[3] = 255;
    } else {
      const float R = lut[(v >> 20) & 1023], G = lut[(v >> 10) & 1023], B = lut[v & 1023];
      const float r709 = 1.6605f * R - 0.5876f * G - 0.0728f * B;
      const float g709 = -0.1246f * R + 1.1329f * G - 0.0083f * B;
      const float b709 = -0.0182f * R - 0.1006f * G + 1.1187f * B;
      dp[0] = srgb(b709 / job.paper);
      dp[1] = srgb(g709 / job.paper);
      dp[2] = srgb(r709 / job.paper);
      dp[3] = 255;
    }
  }
}

DWORD WINAPI SaveWorker(LPVOID param) {
  ShotJob* job = static_cast<ShotJob*>(param);
  if (job->fmt == D3DFMT_A2R10G10B10) Decode10To8InPlace(*job);
  std::string path = MakeShotPath("png");
  bool saved = WritePngWic(path.c_str(), job->raw.data(), job->w, job->h);
  if (!saved) {
    path = MakeShotPath("bmp");
    saved = WriteBmpFallback(path.c_str(), job->raw.data(), static_cast<int>(job->w), static_cast<int>(job->h));
  }
  if (saved) {
    ss_log("[shot] saved %s (%ux%u, %s)", path.c_str(), job->w, job->h, job->tag.c_str());
    const size_t sl = path.find_last_of('\\');
    SetToast("SCREENSHOT SAVED: " + (sl != std::string::npos ? path.substr(sl + 1) : path));
  } else {
    ss_log("[shot] failed to save screenshot (%ux%u)", job->w, job->h);
  }
  delete job;
  InterlockedExchange(&g_saving, 0);
  return 0;
}

void CaptureBackBuffer(IDirect3DDevice9* dev, const char* tag) {
  if (!dev) return;
  if (InterlockedCompareExchange(&g_saving, 1, 0) != 0) return;  // previous encode still running
  IDirect3DSurface9* bb = nullptr;
  if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) {
    InterlockedExchange(&g_saving, 0);
    return;
  }
  D3DSURFACE_DESC d;
  if (FAILED(bb->GetDesc(&d)) ||
      (d.Format != D3DFMT_X8R8G8B8 && d.Format != D3DFMT_A8R8G8B8 && d.Format != D3DFMT_A2R10G10B10)) {
    ss_log("[shot] unsupported back buffer format %u", static_cast<unsigned>(d.Format));
    bb->Release();
    InterlockedExchange(&g_saving, 0);
    return;
  }
  IDirect3DSurface9* src = bb;
  IDirect3DSurface9* resolved = nullptr;
  if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {
    if (FAILED(dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr)) ||
        FAILED(dev->StretchRect(bb, nullptr, resolved, nullptr, D3DTEXF_NONE))) {
      if (resolved) resolved->Release();
      bb->Release();
      InterlockedExchange(&g_saving, 0);
      return;
    }
    src = resolved;
  }
  bool handed_off = false;
  IDirect3DSurface9* sys = nullptr;
  if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
      SUCCEEDED(dev->GetRenderTargetData(src, sys))) {
    D3DLOCKED_RECT r;
    if (SUCCEEDED(sys->LockRect(&r, nullptr, D3DLOCK_READONLY))) {
      ShotJob* job = new ShotJob();
      job->w = d.Width;
      job->h = d.Height;
      job->fmt = d.Format;
      job->hdr_pq = (d.Format == D3DFMT_A2R10G10B10) && ss_hdr_encoded(&job->paper);
      job->tag = tag;
      const size_t row_bytes = static_cast<size_t>(d.Width) * 4;
      job->raw.resize(row_bytes * d.Height);
      for (UINT y = 0; y < d.Height; ++y) {
        memcpy(job->raw.data() + y * row_bytes, static_cast<const unsigned char*>(r.pBits) + y * r.Pitch, row_bytes);
      }
      sys->UnlockRect();
      HANDLE th = CreateThread(nullptr, 0, SaveWorker, job, 0, nullptr);
      if (th) {
        SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(th);
        handed_off = true;
      } else {
        SaveWorker(job);
        handed_off = true;
      }
    }
  }
  if (sys) sys->Release();
  if (resolved) resolved->Release();
  bb->Release();
  if (!handed_off) InterlockedExchange(&g_saving, 0);
}

// ------------------------------------------------------------------------------------------- brief saved toast

using CreateFontFn = HRESULT(WINAPI*)(IDirect3DDevice9*, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD, LPCSTR, ID3DXFont**);

ID3DXFont* g_toast_font = nullptr;
IDirect3DStateBlock9* g_toast_sb = nullptr;
IDirect3DDevice9* g_toast_dev = nullptr;
UINT g_toast_h = 0;

void ReleaseToast() {
  if (g_toast_font) g_toast_font->Release(), g_toast_font = nullptr;
  if (g_toast_sb) g_toast_sb->Release(), g_toast_sb = nullptr;
  g_toast_dev = nullptr;
  g_toast_h = 0;
}

void DrawToast(IDirect3DDevice9* dev) {
  if (!g_toast_cs_init) return;
  DWORD until = 0;
  std::string text;
  EnterCriticalSection(&g_toast_cs);
  until = g_toast_until;
  if (until && static_cast<int32_t>(GetTickCount() - until) < 0) text = g_toast_text;
  else if (until) g_toast_until = 0;
  LeaveCriticalSection(&g_toast_cs);
  if (text.empty()) {
    if (g_toast_font || g_toast_sb) ReleaseToast();  // keep zero default-pool objects while idle
    return;
  }
  IDirect3DSurface9* bb = nullptr;
  if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
  D3DSURFACE_DESC d;
  bb->GetDesc(&d);
  if (g_toast_dev != dev || g_toast_h != d.Height || !g_toast_font || !g_toast_sb) {
    ReleaseToast();
    ss_menu_hook_reset(dev);  // ensure ResetHook is in place before allocating default-pool objects
    HMODULE m = GetModuleHandleA("d3dx9_42.dll");
    if (!m) m = LoadLibraryA("d3dx9_42.dll");
    auto cf = m ? reinterpret_cast<CreateFontFn>(GetProcAddress(m, "D3DXCreateFontA")) : nullptr;
    const float u = d.Height / 720.0f;
    if (!cf || FAILED(cf(dev, static_cast<INT>(16 * u + 0.5f), 0, FW_BOLD, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Arial", &g_toast_font)) ||
        FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_toast_sb))) {
      ReleaseToast();
      bb->Release();
      return;
    }
    g_toast_dev = dev;
    g_toast_h = d.Height;
  }
  const float u = d.Height / 720.0f;
  RECT rc = {0, 0, 0, 0};
  g_toast_font->DrawTextA(nullptr, text.c_str(), -1, &rc, DT_CALCRECT | DT_SINGLELINE | DT_NOCLIP, 0);
  const float tw = static_cast<float>(rc.right - rc.left);
  const float th = static_cast<float>(rc.bottom - rc.top);
  const float pad = 10 * u;
  const float bx = d.Width - tw - pad * 3.0f - 16 * u;
  const float by = 16 * u;
  const float bw = tw + pad * 2.0f + 6 * u;
  const float bh = th + pad * 1.4f;

  ++ss_own_drawing;
  g_toast_sb->Capture();
  IDirect3DSurface9* old_rt = nullptr;
  IDirect3DSurface9* old_ds = nullptr;
  dev->GetRenderTarget(0, &old_rt);
  dev->GetDepthStencilSurface(&old_ds);
  dev->SetRenderTarget(0, bb);
  dev->SetDepthStencilSurface(nullptr);
  D3DVIEWPORT9 vp = {0, 0, d.Width, d.Height, 0.0f, 1.0f};
  dev->SetViewport(&vp);
  if (SUCCEEDED(dev->BeginScene())) {
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetTexture(0, nullptr);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    struct Vtx { float x, y, z, rhw; DWORD c; };
    auto quad = [&](float x, float y, float w, float h, DWORD c) {
      const Vtx v[4] = {{x - 0.5f, y - 0.5f, 0, 1, c}, {x + w - 0.5f, y - 0.5f, 0, 1, c},
                        {x - 0.5f, y + h - 0.5f, 0, 1, c}, {x + w - 0.5f, y + h - 0.5f, 0, 1, c}};
      dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vtx));
    };
    quad(bx, by, bw, bh, 0xD8141618);
    quad(bx, by, 4 * u, bh, 0xFFFF8C1A);
    RECT tr = {static_cast<LONG>(bx + pad + 4 * u), static_cast<LONG>(by),
               static_cast<LONG>(bx + bw - pad), static_cast<LONG>(by + bh)};
    g_toast_font->DrawTextA(nullptr, text.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOCLIP, 0xFFFFFFFF);
    dev->EndScene();
  }
  if (old_rt) dev->SetRenderTarget(0, old_rt), old_rt->Release();
  dev->SetDepthStencilSurface(old_ds);
  if (old_ds) old_ds->Release();
  g_toast_sb->Apply();
  --ss_own_drawing;
  bb->Release();
}

bool Apply(const char* key, const char* value) {
  if (strcmp(key, "screenshot_mode") != 0) return false;
  const int m = ParseMode(value ? value : "");
  InterlockedExchange(&g_mode, m);
  ss_log("[shot] screenshot_mode = %s", ModeName(m));
  return true;
}

MenuRegistrar g_row(MenuChoiceRow("screenshot_mode", "SCREENSHOT (F11)", MENU_PAGE_GAME, MENU_LIVE, "all",
                                  {{"all", "EVERYTHING"}, {"game", "GAME ONLY"}}, Apply));

}  // namespace

void ss_screenshot_start() {
  if (!ss_conf_present()) return;
  EnsureToastCs();
  g_on = true;
  const char* env = getenv("SS_SCREENSHOT_MODE");
  const std::string v = env ? std::string(env) : ss_conf("screenshot_mode");
  if (!v.empty()) g_mode = ParseMode(v);
  ss_log("[shot] F11 screenshot ready (mode %s)", ModeName(static_cast<int>(g_mode)));
}

void ss_screenshot_before_overlay(void* device) {
  if (!g_on) return;
  const bool f11 = GameInFront() && (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
  if (f11 && !g_f11_prev) g_pending = true;
  g_f11_prev = f11;
  if (g_pending && g_mode == SHOT_GAME) {
    CaptureBackBuffer(static_cast<IDirect3DDevice9*>(device), "game");
    g_pending = false;
  }
}

void ss_screenshot_after_overlay(void* device) {
  if (!g_on) return;
  IDirect3DDevice9* dev = static_cast<IDirect3DDevice9*>(device);
  if (g_pending && g_mode == SHOT_ALL) {
    CaptureBackBuffer(dev, "all");
    g_pending = false;
  }
  DrawToast(dev);
}

void ss_screenshot_before_reset() { ReleaseToast(); }
