// Ambient occlusion (GTAO): config parsing, quality presets, projection extraction and HLSL shader sources.
// Pure logic header with no D3D9 / Win32 runtime calls, so test/aotest.cpp can compile and verify it directly.
//
// Algorithm: Ground Truth Ambient Occlusion (Jimenez et al., "Practical Real-Time Strategies for Accurate Indirect
// Occlusion", SIGGRAPH 2016), written from the published equations for Shader Model 3.0 (ps_3_0):
//   1. Half-resolution GTAO pass: snaps to exact full-res texel centres, reconstructs view-space positions and
//      edge-preserving normals from the game's INTZ depth buffer, integrates cosine-weighted horizon angles over
//      N slices with distance falloff, and outputs (ao, 1/z) to a half-res G16R16F (or A8R8G8B8 fallback) target.
//   2. Two-pass separable plane-aware bilateral blur (horizontal + vertical) on inverse depth at half resolution.
//   3. Full-resolution composite pass: 4-tap bilateral upsample of AO with Jimenez multi-bounce approximation,
//      applied directly to the pre-particle linear HDR lit scene (before particles, DoF, motion blur and tone
//      mapping), or to the post-grade sRGB frame with luminance protection as a fallback on frames without a
//      particle composite.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace ss_ao {

enum Quality {
  AO_OFF = 0,
  AO_LOW = 1,
  AO_MEDIUM = 2,
  AO_HIGH = 3,
};

inline int ParseQuality(const std::string& v) {
  if (v == "low") return AO_LOW;
  if (v == "medium" || v == "on" || v == "true" || v == "1") return AO_MEDIUM;
  if (v == "high") return AO_HIGH;
  return AO_OFF;
}

inline const char* QualityName(int q) {
  switch (q) {
    case AO_LOW: return "low";
    case AO_MEDIUM: return "medium";
    case AO_HIGH: return "high";
    default: return "off";
  }
}

struct Preset {
  int dirs;           // horizon slice directions (half-circle)
  int steps;          // steps per side along each slice
  float radius;       // world-space occlusion radius in metres
  float strength;     // occlusion power / intensity
  float max_rad_uv;   // maximum screen-space sampling radius (fraction of viewport height)
  float far_fade;     // distance in metres where AO has fully faded out
};

inline Preset PresetFor(int q) {
  switch (q) {
    case AO_LOW:    return {2, 3, 0.80f, 1.2f, 0.060f, 100.0f};
    case AO_MEDIUM: return {3, 4, 1.00f, 1.4f, 0.080f, 140.0f};
    case AO_HIGH:   return {5, 5, 1.20f, 1.6f, 0.100f, 200.0f};
    default:        return {0, 0, 0.0f,  0.0f,  0.0f,   0.0f};
  }
}

// Camera projection parameters extracted from Split/Second's row-major left-handed perspective matrix P:
//   clip = (vx * p0, vy * p5, vz * p10 + p14, vz)
//   depth d = p10 + p14 / vz   =>   vz = p14 / (d - p10)
struct ProjParams {
  float p0 = 0.0f;
  float p5 = 0.0f;
  float inv_p0 = 0.0f;
  float inv_p5 = 0.0f;
  float p10 = 0.0f;
  float p14 = 0.0f;
};

inline bool ExtractProj(const float P[16], ProjParams* out) {
  if (!P || !out) return false;
  // Standard perspective projection made by 0x50AAF0: P[11] = 1, P[15] = 0, P[0] > 0, P[5] > 0, P[14] < 0.
  if (!(P[11] > 0.5f) || std::fabs(P[15]) > 1e-4f) return false;
  if (!std::isfinite(P[0]) || !std::isfinite(P[5]) || !std::isfinite(P[10]) || !std::isfinite(P[14])) return false;
  if (!(P[0] > 1e-4f) || !(P[5] > 1e-4f) || !(P[10] > 0.5f) || !(P[14] < -1e-5f)) return false;
  out->p0 = P[0];
  out->p5 = P[5];
  out->inv_p0 = 1.0f / P[0];
  out->inv_p5 = 1.0f / P[5];
  out->p10 = P[10];
  out->p14 = P[14];
  return true;
}

inline float LinearizeDepth(float d, const ProjParams& p) {
  const float denom = d - p.p10;
  if (denom >= -1e-6f) return 1e5f;
  return p.p14 / denom;
}

// Half-resolution dimensions for the AO buffer (at least 1x1).
inline void HalfSize(unsigned full_w, unsigned full_h, unsigned* half_w, unsigned* half_h) {
  *half_w = full_w > 1 ? (full_w + 1) / 2 : 1;
  *half_h = full_h > 1 ? (full_h + 1) / 2 : 1;
}

// ----------------------------------------------------------------------------------------------- HLSL shaders (ps_3_0)

// GTAO pass (half resolution).
//   s5 = game's INTZ depth buffer (point, clamped).
//   c0 = (1/fullW, 1/fullH, 1/halfW, 1/halfH)
//   c1 = (inv_p0, inv_p5, p10, p14)
//   c2 = (radius, 1/(radius*radius), strength, far_fade)
//   c3 = (p0*0.5, p5*0.5, max_rad_uv, phase)
//   c4 = (encode_invz_scale, 0, 0, 0) -- 0.0 for G16R16F (raw 1/z), 0.5 for A8R8G8B8 fallback.
//   c5 = (vpMinU, vpMinV, vpMaxU, vpMaxV) -- active viewport bounds in [0..1] (full screen or split-screen half).
//   c6 = (1/vpW, 1/vpH, vpW, vpH) -- inverse and forward normalised viewport size for local NDC & screen-space radius.
inline std::string BuildGtaoPs(int quality) {
  const Preset pr = PresetFor(quality);
  char hdr[128];
  snprintf(hdr, sizeof hdr, "#define AO_DIRS %d\n#define AO_STEPS %d\n", pr.dirs, pr.steps);
  static const char kBody[] = R"(
sampler2D depthTex : register(s5);
float4 rt      : register(c0);
float4 proj    : register(c1);
float4 params  : register(c2);
float4 proj2   : register(c3);
float4 enc     : register(c4);
float4 vpRect  : register(c5);
float4 vpScale : register(c6);

static const float PI = 3.14159265;
static const float HALF_PI = 1.57079633;

float ReadDepth(float2 uv) {
  return tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r;
}

float LinearZ(float d) {
  return proj.w / min(d - proj.z, -1e-6);
}

float3 ViewPos(float2 uv, float vz) {
  float2 luv = (uv - vpRect.xy) * vpScale.xy;
  return float3((luv.x * 2.0 - 1.0) * vz * proj.x,
                (1.0 - luv.y * 2.0) * vz * proj.y,
                vz);
}

float3 SafeNormalize(float3 v, float3 fallback) {
  float lenSq = dot(v, v);
  return lenSq > 1e-12 ? v * rsqrt(lenSq) : fallback;
}

float4 PackOut(float ao, float vz) {
  // Store 1/z (inverse linear depth): strictly linear in screen space on every flat plane (roads, walls, ceilings),
  // so the plane-aware bilateral blur has zero curvature error across grazing asphalt.
  float invZ = 1.0 / max(vz, 0.1);
  float zOut = enc.x > 0.0 ? saturate(invZ * enc.x) : invZ;
  return float4(ao, zOut, 0.0, 1.0);
}

float4 main(float2 vp : VPOS) : COLOR {
  // Snap half-res pixel to an exact full-res texel centre (2*x+0.5, 2*y+0.5): raw half-res uv lands on the
  // exact boundary between 4 full-res texels, causing float32 point-sampling beat bands across grazing roads.
  float2 fullRes = 1.0 / rt.xy;
  float2 uvC = (floor(vp) * 2.0 + 0.5) * rt.xy;
  float dC = ReadDepth(uvC);
  float zC = LinearZ(dC);
  if (dC >= 0.9997 || zC >= params.w) return PackOut(1.0, zC);

  float3 P = ViewPos(uvC, zC);
  float3 V = normalize(-P);

  // Clamp neighbour & horizon taps to the active viewport so split-screen halves never bleed across the seam.
  float2 uvMin = vpRect.xy + rt.xy * 0.5;
  float2 uvMax = vpRect.zw - rt.xy * 0.5;

  // Edge-preserving normal reconstruction from 4 exact full-res neighbours (left-handed: +X right, +Y up, +Z forward).
  float2 uvL = clamp(uvC - float2(rt.x, 0.0), uvMin, uvMax);
  float2 uvR = clamp(uvC + float2(rt.x, 0.0), uvMin, uvMax);
  float2 uvU = clamp(uvC - float2(0.0, rt.y), uvMin, uvMax);
  float2 uvD = clamp(uvC + float2(0.0, rt.y), uvMin, uvMax);
  float zL = LinearZ(ReadDepth(uvL));
  float zR = LinearZ(ReadDepth(uvR));
  float zU = LinearZ(ReadDepth(uvU));
  float zD = LinearZ(ReadDepth(uvD));
  float3 dX = abs(zR - zC) < abs(zL - zC) ? (ViewPos(uvR, zR) - P) : (P - ViewPos(uvL, zL));
  float3 dY = abs(zU - zC) < abs(zD - zC) ? (ViewPos(uvU, zU) - P) : (P - ViewPos(uvD, zD));
  float3 N = SafeNormalize(cross(dY, dX), V);

  // Small normal + view bias prevents self-occlusion acne on flat/grazing surfaces (asphalt roads).
  float3 Pbias = P + N * (zC * 0.0025 + 0.005);

  // Screen-space radius from world-space radius (scaled to active viewport size), clamped for cache coherence up close.
  float2 radUV = proj2.xy * (params.x / zC) * vpScale.zw;
  float aspect = (proj2.x * vpScale.z) / max(proj2.y * vpScale.w, 1e-5);
  float maxRadY = proj2.z * vpScale.w;
  if (radUV.y > maxRadY) {
    radUV.y = maxRadY;
    radUV.x = maxRadY * aspect;
  }
  if (radUV.y < rt.w * 1.25) return PackOut(1.0, zC);

  // Exact 4x4 spatial rotation & step offset pattern (Jimenez et al. 2016, slide 54): every 4x4 block covers
  // all 16 directions and 4 step offsets uniformly with zero low-frequency moire/grid after the bilateral blur.
  float2 p4 = floor(vp) - 4.0 * floor(floor(vp) * 0.25);
  float diag = p4.x + p4.y;
  diag -= 4.0 * floor(diag * 0.25);
  float diff = p4.y - p4.x + 4.0;
  diff -= 4.0 * floor(diff * 0.25);
  float noiseAngle = frac((1.0 / 16.0) * (diag * 4.0 + p4.x) + proj2.w * 0.125) * (PI / float(AO_DIRS));
  float noiseStep  = frac(0.25 * diff + proj2.w * 0.25);

  float falloffStart = 0.25;
  float falloffScale = 1.0 / (1.0 - falloffStart);
  float visSum = 0.0;

  [loop] for (int d = 0; d < AO_DIRS; ++d) {
    float phi = noiseAngle + float(d) * (PI / float(AO_DIRS));
    float2 dir = float2(cos(phi), sin(phi));
    float2 stepVec = dir * radUV;

    float c1 = -1.0;
    float c2 = -1.0;

    [unroll] for (int s = 0; s < AO_STEPS; ++s) {
      float u = (float(s) + 0.35 + 0.65 * noiseStep) / float(AO_STEPS);
      float t = u * sqrt(u);  // denser near the contact point without collapsing step 0 onto the centre pixel
      float2 off = stepVec * t;

      // Positive direction (+dir); snap to full-res texel centre so ReadDepth and ViewPos match exactly, and skip off-viewport taps.
      float2 uv1 = (floor((uvC + off) * fullRes) + 0.5) * rt.xy;
      if (all(uv1 >= uvMin) && all(uv1 <= uvMax)) {
        float d1 = ReadDepth(uv1);
        if (d1 < 0.9997) {
          float z1 = LinearZ(d1);
          float3 diff1 = ViewPos(uv1, z1) - Pbias;
          float lenSq1 = dot(diff1, diff1);
          float h1c = dot(diff1, V) * rsqrt(lenSq1 + 1e-6);
          float f1 = saturate((lenSq1 * params.y - falloffStart) * falloffScale);
          c1 = max(c1, lerp(h1c, -1.0, f1));
        }
      }

      // Negative direction (-dir)
      float2 uv2 = (floor((uvC - off) * fullRes) + 0.5) * rt.xy;
      if (all(uv2 >= uvMin) && all(uv2 <= uvMax)) {
        float d2 = ReadDepth(uv2);
        if (d2 < 0.9997) {
          float z2 = LinearZ(d2);
          float3 diff2 = ViewPos(uv2, z2) - Pbias;
          float lenSq2 = dot(diff2, diff2);
          float h2c = dot(diff2, V) * rsqrt(lenSq2 + 1e-6);
          float f2 = saturate((lenSq2 * params.y - falloffStart) * falloffScale);
          c2 = max(c2, lerp(h2c, -1.0, f2));
        }
      }
    }

    // Project normal onto the slice plane defined by V and the screen-space slice direction.
    float3 sliceDir = float3(dir.x, -dir.y, 0.0);
    float3 orthoDir = sliceDir - dot(sliceDir, V) * V;
    float3 tangent = SafeNormalize(orthoDir, float3(1.0, 0.0, 0.0));
    float3 axis = cross(V, tangent);
    float3 projN = N - axis * dot(N, axis);
    float projNLen = length(projN) + 1e-6;
    float cosN = clamp(dot(projN, V) / projNLen, -1.0, 1.0);
    float signN = dot(projN, tangent) >= 0.0 ? 1.0 : -1.0;
    float n = signN * acos(cosN);
    float sinN = sin(n);

    // Horizon angles clamped to the normal's hemisphere, integrated with exact normalisation (cos(n) + n*sin(n)).
    float h1 = min(acos(clamp(c1, -1.0, 1.0)), n + HALF_PI);
    float h2 = max(-acos(clamp(c2, -1.0, 1.0)), n - HALF_PI);
    float i1 = 0.25 * (-cos(2.0 * h1 - n) + cosN + 2.0 * h1 * sinN);
    float i2 = 0.25 * (-cos(2.0 * h2 - n) + cosN + 2.0 * h2 * sinN);
    float norm = max(cosN + n * sinN, 1e-4);
    visSum += saturate((i1 + i2) / norm);
  }

  float ao = saturate(visSum / float(AO_DIRS));
  // Smooth distance fade towards the far cutoff so distant hills never pop.
  float distFade = smoothstep(params.w * 0.65, params.w, zC);
  ao = lerp(ao, 1.0, distFade);
  ao = pow(max(ao, 1e-4), params.z);
  return PackOut(ao, zC);
}
)";
  return std::string(hdr) + kBody;
}

// Separable plane-aware bilateral blur (half resolution, H then V) operating on inverse depth (1/z).
//   s0 = half-res AO + invZ texture (point, clamped).
//   c0 = (stepX, stepY, rel_tol, decode_invz_scale)
//        decode_invz_scale = 0.0 for G16R16F, 2.0 for A8R8G8B8 fallback.
//   c1 = (minHalfU, minHalfV, maxHalfU, maxHalfV) -- half-res viewport UV clamp (prevents split-screen seam bleed).
static const char kAoBlurPs[] = R"(
sampler2D aoTex : register(s0);
float4 blur    : register(c0);
float4 vpClamp : register(c1);

float DecodeInvZ(float g) { return blur.w > 0.0 ? g * blur.w : g; }

float4 main(float2 uv : TEXCOORD0) : COLOR {
  float2 c = tex2Dlod(aoTex, float4(uv, 0.0, 0.0)).rg;
  float izC = DecodeInvZ(c.g);
  float invSigma = 1.0 / (izC * blur.z + 1e-4);

  // Inverse depth (1/z) is exact-linear across every flat plane in screen space, so dInvZ cancels road/wall slope.
  float2 n1 = tex2Dlod(aoTex, float4(clamp(uv + blur.xy, vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
  float2 n2 = tex2Dlod(aoTex, float4(clamp(uv - blur.xy, vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
  float iz1 = DecodeInvZ(n1.g), iz2 = DecodeInvZ(n2.g);
  float diz = abs(iz1 - izC) < abs(iz2 - izC) ? (iz1 - izC) : (izC - iz2);

  // Smooth 9-tap weights with exact 4-period notch (w0+2*w4 = w1+w3 = 2*w2 = 0.25) so the 4x4 noise tiles cancel to zero.
  float sum = c.r * 0.21;
  float wsum = 0.21;
  static const float kW[4] = { 0.19, 0.125, 0.06, 0.02 };

  [unroll] for (int i = 1; i <= 4; ++i) {
    float fi = float(i);
    float2 o = blur.xy * fi;
    float2 s1 = (i == 1) ? n1 : tex2Dlod(aoTex, float4(clamp(uv + o, vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
    float2 s2 = (i == 1) ? n2 : tex2Dlod(aoTex, float4(clamp(uv - o, vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
    float a1 = (i == 1) ? iz1 : DecodeInvZ(s1.g);
    float a2 = (i == 1) ? iz2 : DecodeInvZ(s2.g);
    float e1 = abs((a1 - izC) - fi * diz);
    float e2 = abs((a2 - izC) + fi * diz);
    float w1 = kW[i - 1] * exp(-e1 * invSigma);
    float w2 = kW[i - 1] * exp(-e2 * invSigma);
    sum += s1.r * w1 + s2.r * w2;
    wsum += w1 + w2;
  }
  return float4(sum / max(wsum, 1e-5), c.g, 0.0, 1.0);
}
)";

// Full-resolution bilateral upsample + linear-light composite with multi-bounce and luminance protection.
//   s0 = scene colour (linear HDR lit scene pre-particles, or sRGB graded scene fallback; point, clamped).
//   s1 = blurred half-res AO + invZ texture (point, clamped).
//   s5 = full-res INTZ depth buffer (point, clamped).
//   c0 = (1/halfW, 1/halfH, halfW, halfH)
//   c1 = (p10, p14, decode_invz_scale, dither_step)
//   c2 = (linear_hdr, 0, 0, 0) -- 1.0 for pre-particle linear HDR lit scene, 0.0 for post-grade sRGB fallback.
//   c3 = (minHalfU, minHalfV, maxHalfU, maxHalfV) -- half-res viewport UV clamp.
static const char kAoCompositePs[] = R"(
sampler2D sceneTex : register(s0);
sampler2D aoTex    : register(s1);
sampler2D depthTex : register(s5);
float4 halfRt  : register(c0);
float4 comp    : register(c1);
float4 comp2   : register(c2);
float4 vpClamp : register(c3);

float Ign(float2 p) {
  return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// Jimenez et al. 2016 multi-bounce approximation: preserves bounced colour inside occluded crevices.
float3 MultiBounce(float ao, float3 albedo) {
  float3 a =  2.0404 * albedo - 0.3324;
  float3 b = -4.7951 * albedo + 0.6417;
  float3 c =  2.7552 * albedo + 0.6903;
  return max(ao, ((ao * a + b) * ao + c) * ao);
}

float4 main(float2 uv : TEXCOORD0, float2 vp : VPOS) : COLOR {
  float4 col = tex2Dlod(sceneTex, float4(uv, 0.0, 0.0));
  float d = tex2Dlod(depthTex, float4(uv, 0.0, 0.0)).r;
  if (d >= 0.9997) return col;
  float zC = comp.y / min(d - comp.x, -1e-6);
  float izC = 1.0 / max(zC, 0.1);

  // 4-tap inverse-depth bilateral upsample from the half-res AO buffer (aligned with (2*x+0.5, 2*y+0.5) full-res taps).
  float2 fpos = uv * halfRt.zw - 0.25;
  float2 base = (floor(fpos) + 0.5) * halfRt.xy;
  float2 f = frac(fpos);
  float invSigma = 1.0 / (izC * 0.08 + 1e-4);

  float2 s00 = tex2Dlod(aoTex, float4(clamp(base, vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
  float2 s10 = tex2Dlod(aoTex, float4(clamp(base + float2(halfRt.x, 0.0), vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
  float2 s01 = tex2Dlod(aoTex, float4(clamp(base + float2(0.0, halfRt.y), vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;
  float2 s11 = tex2Dlod(aoTex, float4(clamp(base + halfRt.xy, vpClamp.xy, vpClamp.zw), 0.0, 0.0)).rg;

  float z00 = comp.z > 0.0 ? s00.g * comp.z : s00.g;
  float z10 = comp.z > 0.0 ? s10.g * comp.z : s10.g;
  float z01 = comp.z > 0.0 ? s01.g * comp.z : s01.g;
  float z11 = comp.z > 0.0 ? s11.g * comp.z : s11.g;

  float w00 = (1.0 - f.x) * (1.0 - f.y) * exp(-abs(z00 - izC) * invSigma) + 1e-4;
  float w10 = f.x         * (1.0 - f.y) * exp(-abs(z10 - izC) * invSigma) + 1e-4;
  float w01 = (1.0 - f.x) * f.y         * exp(-abs(z01 - izC) * invSigma) + 1e-4;
  float w11 = f.x         * f.y         * exp(-abs(z11 - izC) * invSigma) + 1e-4;

  float ao = (s00.r * w00 + s10.r * w10 + s01.r * w01 + s11.r * w11) / (w00 + w10 + w01 + w11);

  if (comp2.x > 0.5) {
    // Pre-particle linear HDR scene: apply directly in linear light (no gamma round-trip) so particles, DoF and
    // motion blur composite naturally on top. No fixed-luma cutoff here because auto-exposure has not been applied yet.
    float3 lin = max(col.rgb, 0.0);
    float3 aoRgb = MultiBounce(ao, lin / (1.0 + lin));
    return float4(lin * aoRgb, col.a);
  }

  // Post-grade sRGB fallback (frames without LowResParticleLightComposite).
  float luma = dot(col.rgb, float3(0.2126, 0.7152, 0.0722));
  float brightProtect = smoothstep(0.60, 0.98, luma) * 0.75;
  ao = lerp(ao, 1.0, brightProtect);

  float3 lin = pow(max(col.rgb, 1e-5), 2.2);
  float3 aoRgb = MultiBounce(ao, saturate(lin));
  float3 outRgb = pow(max(lin * aoRgb, 0.0), 1.0 / 2.2);
  if (comp.w > 0.0) outRgb = saturate(outRgb + (Ign(vp) - 0.5) * comp.w);
  return float4(outRgb, col.a);
}
)";

}  // namespace ss_ao
