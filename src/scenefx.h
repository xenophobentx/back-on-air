// scenefx.cpp: the frame plumbing shared by screen-space scene effects (e.g. ssgi.cpp).
//
// An effect registers itself (SceneFxRegistrar) and gets, once a frame, the finished 3D picture before anti-aliasing
// and before any HUD, with the game's depth, its G-buffer and the scene camera. It draws its result into `target`.
// The plumbing saves and restores every device state around the effects.
#pragma once
#include <windows.h>
#include <d3d9.h>
#include <cstdint>

struct SceneFrame {
  IDirect3DDevice9* d = nullptr;
  IDirect3DSurface9* target = nullptr;  // the game's final colour target: the effect writes the whole of it, alpha kept
  IDirect3DTexture9* scene = nullptr;   // a copy of it, to read
  UINT w = 0, h = 0;                    // both of these
  IDirect3DTexture9* depth = nullptr;   // the game's depth (INTZ), never null here
  UINT dw = 0, dh = 0;                  // its size (larger than w x h when the game supersamples)
  // Copies of the game's G-buffer of this frame, dw x dh, or null when it was not seen (an effect needs a fallback):
  IDirect3DTexture9* albedo = nullptr;  // rgb sqrt(albedo), a specular intensity / 2
  IDirect3DTexture9* normal = nullptr;  // rgb normal * 0.5 + 0.5, a the motion byte
  IDirect3DTexture9* light = nullptr;   // a specular power / 64
  float view[16] = {}, proj[16] = {};   // row-major, row vectors, left-handed
  float last[16] = {};                  // this view space -> the last frame's clip space (scenefx_core.h)
  bool has_last = false;                // false: the first frame, a camera cut, or the effects did not run last frame
  unsigned turn = 0;                    // counts the frames the effects ran in
  float phase = 0.0f;                   // the noise's turn: 0, or 0..7 while TAA averages jittered frames
  float dither = 0.0f;                  // one code step of the target's format, 0 with deband off
};

enum { SCENE_NEEDS_ALBEDO = 1, SCENE_NEEDS_NORMAL = 2, SCENE_NEEDS_LIGHT = 4 };

struct SceneFx {
  const char* name;
  int order;                       // low first
  unsigned needs;                  // SCENE_NEEDS_*
  bool (*active)();                // render thread: the effect wants this frame
  bool (*run)(const SceneFrame&);  // true: it has written `target`
  void (*release)();               // default-pool objects let go (before a Reset, or when turned off)
  void (*forget)();                // the game made another device: every object is abandoned with the old one
};
void ss_scenefx_register(const SceneFx& fx);
struct SceneFxRegistrar {
  explicit SceneFxRegistrar(const SceneFx& fx) { ss_scenefx_register(fx); }
};

// Drawing helpers for the effects (inside run()).
extern const char kSceneQuadVs[];  // the source of the pass's vertex shader, "main", vs_3_0
bool SceneTarget(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** out);
bool SceneFormatOk(IDirect3DDevice9* d, D3DFORMAT f);  // can be drawn into and read as a texture
void SceneSampler(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t, bool linear);
void ScenePass(IDirect3DDevice9* d, IDirect3DSurface9* target, UINT w, UINT h, IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps);
void ScenePass(IDirect3DDevice9* d, IDirect3DTexture9* target, UINT w, UINT h, IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps);

// An effect's result gathered over frames: Step() blends `now` with the past ones and returns the texture that holds the
// outcome (`now` itself when it cannot). `share`: how much of the past is kept. `depth_at`: offset (in gather-pixel
// units) from the pixel centre to its snapped depth texel (e.g. 0.25).
struct SceneHistory {
  IDirect3DTexture9* t[2] = {};
  UINT w = 0, h = 0;
  D3DFORMAT fmt = D3DFMT_UNKNOWN;
  int cur = 0;
  unsigned turn = 0;  // the frame it was last written in
  IDirect3DTexture9* Step(const SceneFrame& f, IDirect3DTexture9* now, UINT tw, UINT th, float share, float depth_at,
                          IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps, bool depth_in_alpha = false);
  void Release();
};

// The hook-ups (postfx.cpp).
bool ss_scenefx_wanted();                          // an effect is on (at start: the frame hooks are needed)
void ss_scenefx_hook_device(void* vtable);         // from postfx.cpp's HookDevice, for a new device vtable
bool ss_scenefx_run(void* device, void* target);   // before the anti-aliasing; true when something was drawn
void ss_scenefx_before_reset();
