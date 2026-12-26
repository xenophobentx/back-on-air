// Screen-space global illumination: settings, quality presets and the HLSL (ps_3_0). No D3D9 or Win32 calls, so
// test/ssgitest.cpp can check it directly.
//
// One bounce of diffuse light: a lit wall, a neon sign or a fire colours the road and the cars beside it. Horizon
// based, written from the published equations of ground-truth ambient occlusion (Jimenez et al. 2016) turned around:
// where that method asks how much of the cosine-weighted hemisphere a slice's horizon closes, this one takes the
// light of the surface that closes it.
//   1. Shrink: the picture to a quarter of its size, in linear light (a sample then stands for an area: less noise).
//   2. Gather (a quarter of the size on low, half checkerboard on medium and high): per pixel some slices through the
//      view vector; along each, on both sides, samples raise the horizon, and each rise adds its share of the
//      hemisphere times the sample's colour. Half-res presets pack every second pixel into a half-width target (a pixel
//      skipped in place saves next to nothing: GPUs shade 2 x 2 quads), and Unpack fills the rest from 4 neighbours.
//   3. Blur across and down, two rounds on low (three on medium and high), each twice as wide as the last, stopping at depth edges.
//   4. Composite: picture + light x albedo x strength, in linear light. Albedo from the G-buffer.
// Light from outside the picture is not known and not guessed. It only adds: nothing gets darker.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>

namespace ss_ssgi {

enum Quality { SSGI_OFF = 0, SSGI_LOW, SSGI_MEDIUM, SSGI_HIGH };

inline int ParseQuality(const std::string& v) {
  if (v == "low") return SSGI_LOW;
  if (v == "medium" || v == "on" || v == "true" || v == "1") return SSGI_MEDIUM;
  if (v == "high") return SSGI_HIGH;
  return SSGI_OFF;
}
inline const char* QualityName(int q) {
  return q == SSGI_LOW ? "low" : q == SSGI_MEDIUM ? "medium" : q == SSGI_HIGH ? "high" : "off";
}
// ssgi_strength, in percent -> a factor. Empty or unreadable: 100 %.
inline float ParseStrength(const std::string& v) {
  char* end = nullptr;
  const float f = strtof(v.c_str(), &end);
  if (v.empty() || end == v.c_str() || !(f >= 0.0f)) return 1.0f;
  return f > 300.0f ? 3.0f : f / 100.0f;
}
// ssgi_saturation, in percent (50..200) -> a factor. Empty or unreadable: 100 %.
inline float ParseSaturation(const std::string& v) {
  char* end = nullptr;
  const float f = strtof(v.c_str(), &end);
  if (v.empty() || end == v.c_str() || !(f >= 0.0f)) return 1.0f;
  return f < 50.0f ? 0.5f : f > 200.0f ? 2.0f : f / 100.0f;
}

struct Preset {
  int slices, steps;  // slices through the view vector, samples on each side of one
  float radius;       // how far light is gathered from, in metres
  float reach;        // ... but no farther on the screen than this share of its height
  int divide;         // the gather's size: the picture's divided by this
  bool checker;       // gathers half of those pixels, packed as a checkerboard
  int rounds;         // of blur; two at a quarter reach as far on the screen as the last two of three at a half
};
inline Preset PresetFor(int q) {
  switch (q) {
    case SSGI_LOW: return {2, 4, 5.0f, 0.25f, 4, false, 2};
    case SSGI_MEDIUM: return {3, 5, 8.0f, 0.35f, 2, true, 3};
    case SSGI_HIGH: return {4, 7, 12.0f, 0.45f, 2, true, 3};
    default: return {0, 0, 0.0f, 0.0f, 2, false, 0};
  }
}
// ssgi_gather, for comparing in the game: auto (the preset's), half, checker (half, every second pixel) or quarter.
enum Gather { GATHER_AUTO = 0, GATHER_HALF, GATHER_CHECKER, GATHER_QUARTER };
inline int ParseGather(const std::string& v) {
  return v == "half" ? GATHER_HALF : v == "checker" ? GATHER_CHECKER : v == "quarter" ? GATHER_QUARTER : GATHER_AUTO;
}
// The preset with ssgi_gather's size in place of its own, and the blur rounds that go with that size.
inline Preset PresetWith(int q, int gather) {
  Preset p = PresetFor(q);
  if (gather == GATHER_AUTO || !p.slices) return p;
  p.divide = gather == GATHER_QUARTER ? 4 : 2;
  p.checker = gather == GATHER_CHECKER;
  p.rounds = p.divide == 2 ? 3 : 2;
  return p;
}
// What 100 % adds, in multiples of the computed bounce. The computed amount is scarcely seen on dark tarmac in the
// game's tone-mapped picture, so this is a choice of look, not physics.
constexpr float kGain = 2.4f;
// How much of the past frames' light stays (scenefx_core.h).
constexpr float kPast = 0.88f;
inline unsigned Shrunk(unsigned full, unsigned divide) { return full > divide ? (full + divide - 1) / divide : 1; }

// Shared by the pixel shaders. Registers: s0 the pass's input, s1 G-buffer 0 (albedo), s2 G-buffer 1 (normal),
// s4 the gathered light (composite), s5 depth.
//   c0 = (1 / gather width, 1 / gather height, depth width, depth height)   c1 = (1 / P00, 1 / P11, P22, P32)
//   c2 = (P00 / 2, P11 / 2, radius, checkerboard parity)   c3..c5 = the view's rotation rows;
//   c3.w normals there, c4.w albedo there, c5.w strength   c6 = (blur step or texel x, y, dither / packed flag, reach);
//   in gather c6.z = 1: packed checkerboard; in unpack c6.x = 1 / packed width
static const char kCommon[] = R"(
sampler2D sceneTex : register(s0);
sampler2D albedoTex : register(s1);
sampler2D normalTex : register(s2);
sampler2D farTex : register(s3);
sampler2D lightTex : register(s4);
sampler2D depthTex : register(s5);
float4 size : register(c0);
float4 unproj : register(c1);
float4 proj : register(c2);
float4 row0 : register(c3);
float4 row1 : register(c4);
float4 row2 : register(c5);
float4 misc : register(c6);
static const float SKY = 0.99997;
static const float HALF_PI = 1.57079633;
float Depth(float2 uv) { return tex2Dlod(depthTex, float4(uv, 0, 0)).r; }
float LinearZ(float d) { return unproj.w / min(d - unproj.z, -1e-7); }
float3 ViewPos(float2 uv, float z) { return float3((uv.x * 2 - 1) * z * unproj.x, (1 - uv.y * 2) * z * unproj.y, z); }
float3 ViewAt(float2 uv) { return ViewPos(uv, LinearZ(Depth(uv))); }
// The depth texel a gathered pixel stands for: one near the upper left of those it covers, so no tap falls between two.
float2 Snap(float2 uv) { return (floor((uv - 0.25 * size.xy) * size.zw) + 0.5) / size.zw; }
// From the depth: of each pair of neighbours the one nearer in depth, so an edge does not bend it.
float3 DepthNormal(float2 uv, float3 P) {
  float2 px = 1.0 / size.zw;
  float3 l = P - ViewAt(uv - float2(px.x, 0)), r = ViewAt(uv + float2(px.x, 0)) - P;
  float3 u = ViewAt(uv - float2(0, px.y)) - P, b = P - ViewAt(uv + float2(0, px.y));
  float3 dx = abs(l.z) < abs(r.z) ? l : r, dy = abs(u.z) < abs(b.z) ? u : b;
  float3 n = cross(dy, dx);
  n *= rsqrt(max(dot(n, n), 1e-20));
  return dot(n, P) > 0 ? -n : n;
}
// The G-buffer's normal in view space. Whether the game stores it in world or in view space is decided per pixel by
// the depth's normal; smoothly blended so normal-mapped surfaces do not pop when dot(n, g) crosses a threshold.
float3 Normal(float2 uv, float3 P) {
  float3 g = DepthNormal(uv, P);
  if (row0.w < 0.5) return g;
  float3 t = tex2Dlod(normalTex, float4(uv, 0, 0)).rgb * 2 - 1;
  t *= rsqrt(max(dot(t, t), 1e-6));
  float3 w = t.x * row0.xyz + t.y * row1.xyz + t.z * row2.xyz;
  float3 n = dot(w, g) + 0.05 >= dot(t, g) ? w : t;
  float blend = saturate((dot(n, g) - 0.35) * 4.0) * 0.5;
  float3 res = lerp(g, n, blend);
  return res * rsqrt(max(dot(res, res), 1e-8));
}
)";

// Downsample quarter -> eighth (2x2 box on RGB only, point-sampled so depth in alpha is not filtered): gives Gather
// a pre-filtered far-field radiance map so coarse ray steps across sharp sunlit/shadow bands do not alias into blotches.
static const char kMipBody[] = R"(
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float3 rgb = 0;
  float wSum = 0;
  [unroll] for (int y = -1; y <= 1; y += 2) {
    [unroll] for (int x = -1; x <= 1; x += 2) {
      float4 s = tex2Dlod(sceneTex, float4(uv + float2(x, y) * misc.xy, 0, 0));
      float lit = s.a > 0 ? 1 : 0;
      rgb += s.rgb * lit;
      wSum += lit;
    }
  }
  return wSum > 0.5 ? float4(rgb / wSum, 1) : 0;
}
)";

// 4 x 4 overlapping tent box in linear light through four bilinear taps; the sky gives no bounce,
// except bright warm fire/explosion particles overlapping the sky (which do not write depth).
// Alpha carries the harmonic-mean linear depth of opaque geometry (0 when all sky).
static const char kShrinkBody[] = R"(
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float3 rgb = 0;
  float izSum = 0;
  float wRgb = 0;
  float wZ = 0;
  [unroll] for (int y = -1; y <= 1; y += 2) {
    [unroll] for (int x = -1; x <= 1; x += 2) {
      float2 o = uv + float2(x, y) * (misc.xy * 1.25);
      float d = Depth((floor(o * size.zw) + 0.5) / size.zw);
      float lit = d < SKY ? 1 : 0;
      float3 c = pow(max(tex2Dlod(sceneTex, float4(o, 0, 0)).rgb, 0), 2.2);
      // Softly compress extreme HDR/specular spikes to prevent firefly shimmering.
      float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
      c /= 1.0 + max(luma - 1.5, 0) * 0.5;
      // Keep warm fire/explosion particles even when drawn over the sky (transparent particles don't write depth).
      float warmFire = (c.r > 0.35 && c.r > c.b * 1.6) ? 1.0 : 0.0;
      float keep = max(lit, warmFire);
      rgb += c * keep;
      wRgb += keep;
      izSum += (1.0 / max(LinearZ(d), 0.01)) * lit;
      wZ += lit;
    }
  }
  if (wRgb < 0.5) return 0;
  float zOut = wZ > 0.5 ? min(wZ / max(izSum, 1e-5), 60000.0) : 0.0;
  return float4(rgb / wRgb, zOut);
}
)";

static const char kGatherBody[] = R"(
// Fast monotonic acos approximation (Jimenez et al. 2016, GTAO): avoids heavy ps_3_0 acos expansion in the inner loop.
float2 FastAcos(float2 x) {
  float2 ax = abs(x);
  float2 res = (-0.156583 * ax + HALF_PI) * sqrt(saturate(1.0 - ax));
  return x >= 0 ? res : 3.14159265 - res;
}
// The cosine-weighted share of a slice between the view vector and the horizon angle h (n: the normal's angle).
float Arc(float h, float n, float cosN, float sinN) { return 0.25 * (-cos(2 * h - n) + cosN + 2 * h * sinN); }
float4 main(float2 vp : VPOS) : COLOR {
  // Packed (misc.z = 1): the target holds every second pixel of a row, a checkerboard with parity proj.w.
  // Keep dense `cp` for Bayer/IGN: Bayer's MSB equals (x + y) % 2, so evaluating it on unpacked `p` would restrict
  // every pixel in a checkerboard frame to half the angle range and produce spoke streaks on the road.
  float2 cp = floor(vp);
  float2 p = cp;
  p.x += (p.x + fmod(p.y + proj.w, 2.0)) * misc.z;
  float2 uv = Snap((p + 0.5) * size.xy);
  float d = Depth(uv);
  if (d >= SKY) return 0;
  float z0 = LinearZ(d);
  float3 P = ViewPos(uv, z0);
  float3 V = -normalize(P);
  float3 N = Normal(uv, P);
  // Bias along normal and slightly towards camera to prevent grazing-angle self-intersection rippling.
  P += N * (0.015 + z0 * 0.004) + V * (z0 * 0.002);
  float2 reach = proj.xy * proj.z / z0;  // the radius on the screen
  reach *= min(1, misc.w / max(reach.y, 1e-6));
  if (reach.y < size.y * 2.0) return float4(0, 0, 0, min(z0, 60000.0));
  // Adaptive step count: full STEPS on near geometry (<= 25 m), fewer on distant background where screen reach is small.
  float reachQ = reach.y / misc.y;
  float distScale = saturate(25.0 / max(z0, 1.0));
  int localSteps = (int)clamp(floor(min(STEPS * distScale + 0.5, reachQ * 0.5)), 2.0, (float)STEPS);
  float invSteps = 1.0 / (float)localSteps;
  // Canonical 4 x 4 Bayer pattern for slice angle + Interleaved Gradient Noise for radial slide (no 2x2 clumping).
  float2 c = fmod(cp, 4);
  float2 b0 = fmod(c, 2), b1 = floor(c * 0.5);
  float xor0 = abs(b0.x - b0.y), xor1 = abs(b1.x - b1.y);
  float bayer = (xor0 * 8.0 + b0.y * 4.0 + xor1 * 2.0 + b1.y) / 16.0;
  float turn = bayer;
  float slide = frac(52.9829189 * frac(dot(cp, float2(0.06711056, 0.00583715))));
  float2 qsize = 1.0 / misc.xy;
  float minT = misc.y * 1.25 / max(reach.y, 1e-6);
  float3 light = 0;
  EACH_SLICE for (int i = 0; i < SLICES; ++i) {
    float phi = (i + turn) * (2 * HALF_PI) / SLICES;
    float2 dir = float2(cos(phi), sin(phi));
    float3 along = float3(dir.x, -dir.y, 0);
    float3 T = along - dot(along, V) * V;
    T *= rsqrt(max(dot(T, T), 1e-8));
    float3 axis = cross(V, T);
    float3 pn = N - axis * dot(N, axis);
    float pl = length(pn) + 1e-5;
    float cosN = clamp(dot(pn, V) / pl, -1, 1);
    float n = (dot(pn, T) >= 0 ? 1 : -1) * acos(cosN);
    float sinN = sin(n);
    // The open horizons lie in the surface's own plane; each sample above the horizon so far closes a part.
    float2 low = float2(n + HALF_PI, HALF_PI - n);   // angle from V, towards +T and -T
    float2 closed = float2(Arc(low.x, n, cosN, sinN), Arc(-low.y, n, cosN, sinN));
    float3 slice = 0;
    [loop] for (int s = 0; s < localSteps; ++s) {
      float t = (s + slide) * invSteps;
      float2 o = dir * reach * max(t * sqrt(t), minT);
      // Both sides at once: x towards +T, y towards -T. Quarter-res tap gives exact depth; far steps blend in
      // pre-filtered eighth-res radiance to eliminate spatial aliasing blotches on sharp sunlit bands.
      float2 u1 = uv + o, u2 = uv - o;
      float4 q1 = tex2Dlod(sceneTex, float4(u1, 0, 0));
      float4 q2 = tex2Dlod(sceneTex, float4(u2, 0, 0));
      float2 c1 = (floor(u1 * qsize) + 0.5) * misc.xy;
      float2 c2 = (floor(u2 * qsize) + 0.5) * misc.xy;
      float3 a = ViewPos(c1, q1.a) - P, b = ViewPos(c2, q2.a) - P;
      float2 len = float2(length(a), length(b)) + 1e-5;
      float2 cosH = clamp(float2(dot(a, V), dot(b, V)) / len, -1, 1);
      float2 h = FastAcos(cosH);
      float in1 = all(u1 == saturate(u1)) ? 1.0 : 0.0;
      float in2 = all(u2 == saturate(u2)) ? 1.0 : 0.0;
      float2 valid = float2(q1.a > 0 ? in1 : 0.0, q2.a > 0 ? in2 : 0.0);
      float2 dRatio = saturate(len / proj.z);
      float2 fade = (1.0 - dRatio) * (1.0 - dRatio) * valid;
      float2 up = h < low ? 1 : 0;
      // Algebraic Arc(h, n) and Arc(-h, n) from cosH/sinH: zero cos() calls inside the inner loop.
      float2 cos2h = 2 * cosH * cosH - 1;
      float2 sin2h = 2 * sqrt(saturate(1 - cosH * cosH)) * cosH;
      float2 arc = 0.25 * float2(
          -(cos2h.x * cosN + sin2h.x * sinN) + cosN + 2 * h.x * sinN,
          -(cos2h.y * cosN - sin2h.y * sinN) + cosN - 2 * h.y * sinN);
      float2 share = max(closed - arc, 0) * up * fade;
      float farMix = saturate(t * 1.6 - 0.55);
      float3 r1 = lerp(q1.rgb, tex2Dlod(farTex, float4(u1, 0, 0)).rgb, farMix);
      float3 r2 = lerp(q2.rgb, tex2Dlod(farTex, float4(u2, 0, 0)).rgb, farMix);
      slice += r1 * share.x + r2 * share.y;
      // Emissive / volumetric light (fire, explosions, taillights): transparent particles don't write depth and
      // flush lights sit on the surface plane, so horizon-only SSGI misses them. Tightly gated on chroma + brightness
      // so neutral white walls and sky never trigger it.
      float c1max = max(q1.r, max(q1.g, q1.b)), c1min = min(q1.r, min(q1.g, q1.b));
      float c2max = max(q2.r, max(q2.g, q2.b)), c2min = min(q2.r, min(q2.g, q2.b));
      float em1 = saturate((c1max - c1min - 0.25) * 2.5) * saturate((c1max - 0.35) * 2.0) * in1;
      float em2 = saturate((c2max - c2min - 0.25) * 2.5) * saturate((c2max - 0.35) * 2.0) * in2;
      float emFall = (1.0 - t) * (1.0 - t) * (0.35 * invSteps);
      slice += (q1.rgb * em1 + q2.rgb * em2) * emFall;
      // A sample too far to count leaves the horizon open for the next.
      closed = lerp(closed, arc, up * fade);
      low = lerp(low, h, up * fade);
    }
    light += slice * pl;
  }
  return float4(light / SLICES, min(z0, 60000.0));
}
)";

// Unpack half-width checkerboard gather (s0, POINT) into full gather size: fresh pixels pass straight through;
// missing pixels take their four cardinal neighbours weighted by linear depth (SceneHistory then blends both halves).
static const char kUnpackBody[] = R"(
float4 Packed(float2 p) { return tex2Dlod(sceneTex, float4((floor(p.x * 0.5) + 0.5) * misc.x, (p.y + 0.5) * size.y, 0, 0)); }
float4 main(float2 vp : VPOS) : COLOR {
  float2 p = floor(vp);
  if (fmod(p.x + p.y + proj.w, 2.0) < 0.5) return Packed(p);
  float d = Depth(Snap((p + 0.5) * size.xy));
  if (d >= SKY) return 0;
  float z = LinearZ(d);
  float4 n[4] = {Packed(p + float2(-1, 0)), Packed(p + float2(1, 0)), Packed(p + float2(0, -1)), Packed(p + float2(0, 1))};
  float3 sum = 0;
  float weight = 0;
  [unroll] for (int i = 0; i < 4; ++i) {
    float e = abs(z / max(n[i].a, 0.01) - 1.0) * 10.0;
    float w = (n[i].a > 0 ? 1.0 / (1.0 + e * e) : 0.0) + 1e-5;
    sum += n[i].rgb * w;
    weight += w;
  }
  return float4(sum / weight, min(z, 60000.0));
}
)";

static const char kBlurBody[] = R"(
float4 main(float2 uvIn : TEXCOORD0) : COLOR {
  float4 c = tex2Dlod(sceneTex, float4(uvIn, 0, 0));
  if (c.a <= 0) return 0;
  float iz = 1.0 / max(c.a, 0.01);
  float2 delta = misc.xy;
  // Fetch i = 1 neighbours first to estimate plane slope (1/z is linear on screen planes) without redundant depth taps.
  float4 n1 = tex2Dlod(sceneTex, float4(uvIn + delta, 0, 0));
  float4 p1 = tex2Dlod(sceneTex, float4(uvIn - delta, 0, 0));
  float izn1 = n1.a > 0 ? 1.0 / max(n1.a, 0.01) : 0;
  float izp1 = p1.a > 0 ? 1.0 / max(p1.a, 0.01) : 0;
  float slope1 = izn1 - iz, slope2 = iz - izp1;
  float slope = abs(slope1) < abs(slope2) ? slope1 : slope2;
  float invTol = 1.0 / (iz * 0.10 + 1e-5);
  // 7-tap kernel: every residue mod 4 sums to 0.25, cancelling the 4 x 4 gather pattern with zero full-res depth taps.
  float3 sum = c.rgb * 0.25;
  float weight = 0.25;
  {
    float d1 = (izn1 - iz - slope) * invTol;
    float w1 = (n1.a > 0 ? 0.19 : 0) / (1.0 + d1 * d1);
    sum += n1.rgb * w1;
    weight += w1;
    float d2 = (izp1 - iz + slope) * invTol;
    float w2 = (p1.a > 0 ? 0.19 : 0) / (1.0 + d2 * d2);
    sum += p1.rgb * w2;
    weight += w2;
  }
  static const float W[2] = {0.125, 0.06};
  [unroll] for (int i = 2; i <= 3; ++i) {
    [unroll] for (int k = -1; k <= 1; k += 2) {
      float4 s = tex2Dlod(sceneTex, float4(uvIn + delta * (i * k), 0, 0));
      float izs = s.a > 0 ? 1.0 / max(s.a, 0.01) : 0;
      float diff = (izs - iz - slope * (i * k)) * invTol;
      float w = (s.a > 0 ? W[i - 2] : 0) / (1.0 + diff * diff);
      sum += s.rgb * w;
      weight += w;
    }
  }
  return float4(sum / weight, c.a);
}
)";

static const char kCompositeBody[] = R"(
float Ign(float2 p) { return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715)))); }
float4 main(float2 vp : VPOS, float2 uv : TEXCOORD0) : COLOR {
  float4 col = tex2Dlod(sceneTex, float4(uv, 0, 0));
  float2 duv = (floor(uv * size.zw) + 0.5) / size.zw;
  float d = Depth(duv);
  if (d >= SKY) return col;
  float z = LinearZ(d);
  // The four nearest gathered pixels, weighted by how well their packed linear depth matches.
  float2 at = uv / size.xy - 0.25;
  float2 f = frac(at), base = (floor(at) + 0.5) * size.xy;
  float3 sum = 0;
  float weight = 0;
  [unroll] for (int y = 0; y < 2; ++y) {
    [unroll] for (int x = 0; x < 2; ++x) {
      float2 o = float2(x, y);
      float2 t = base + o * size.xy;
      float2 b = lerp(1 - f, f, o);
      float4 lt = tex2Dlod(lightTex, float4(t, 0, 0));
      float dz = abs(z / max(lt.a, 0.01) - 1.0) * 10.0;
      float w = b.x * b.y * (lt.a > 0 ? 1.0 / (1.0 + dz * dz) : 0.0) + 1e-5;
      sum += lt.rgb * w;
      weight += w;
    }
  }
  float3 lin = pow(max(col.rgb, 0), 2.2);
  float3 albedo;
  if (row1.w > 0.5) {
    float4 gb0 = tex2Dlod(albedoTex, float4(duv, 0, 0));
    // gb0.a is specular intensity / 2: adding a glossy sheen lets dark/black car paint catch fire, explosions & lights.
    albedo = gb0.rgb * gb0.rgb + gb0.a * 0.22;
  } else {
    // Not known: the pixel's hue at a middle brightness.
    albedo = 0.35 * lin / max(max(lin.r, max(lin.g, lin.b)), 0.05);
  }
  float3 bounce = sum / weight;
  // Luminance-preserving saturation (misc.x): adjusts bounce colour richness without shifting shadow brightness.
  float bluma = dot(bounce, float3(0.2126, 0.7152, 0.0722));
  bounce = max(lerp(bluma, bounce, misc.x), 0);
  float newLuma = dot(bounce, float3(0.2126, 0.7152, 0.0722));
  bounce *= newLuma > 1e-5 ? bluma / newLuma : 1.0;
  // ssgi_view = light (misc.y): the gathered light alone on a grey world, to judge its blocks and flicker.
  if (misc.y > 0.5) return float4(pow(max(bounce * 0.5 * row2.w, 0), 1 / 2.2), col.a);
  float3 add = bounce * albedo * row2.w;
  // The picture is tone-mapped: light added to what is nearly white goes only into what is left.
  lin += add * saturate(1 - lin * lin);
  return float4(saturate(pow(max(lin, 0), 1 / 2.2) + (Ign(vp) - 0.5) * misc.z), col.a);
}
)";

inline std::string ShrinkShader() { return std::string(kCommon) + kShrinkBody; }
inline std::string MipShader() { return std::string(kCommon) + kMipBody; }
inline std::string GatherShader(int quality) {
  const Preset p = PresetFor(quality);
  char head[96];
  snprintf(head, sizeof head, "#define SLICES %d\n#define STEPS %d\n#define EACH_SLICE %s\n", p.slices, p.steps, p.slices > 1 ? "[loop]" : "[unroll]");
  return std::string(head) + kCommon + kGatherBody;
}
inline std::string UnpackShader() { return std::string(kCommon) + kUnpackBody; }
inline std::string BlurShader() { return std::string(kCommon) + kBlurBody; }
inline std::string CompositeShader() { return std::string(kCommon) + kCompositeBody; }

// c0..c6 for every pass. gw, gh: the gather's size. step_x, step_y: the blur's step, or the shrink's tap offset.
inline void Constants(float c[28], const float view[16], const float proj[16], unsigned gw, unsigned gh, unsigned dw, unsigned dh,
                      int quality, float parity, float strength, bool normals, bool albedo, float step_x, float step_y, float step_z) {
  const Preset p = PresetFor(quality);
  const float v[28] = {1.0f / gw, 1.0f / gh, float(dw), float(dh),
                       1.0f / proj[0], 1.0f / proj[5], proj[10], proj[14],
                       proj[0] * 0.5f, proj[5] * 0.5f, p.radius, parity,
                       view[0], view[1], view[2], normals ? 1.0f : 0.0f,
                       view[4], view[5], view[6], albedo ? 1.0f : 0.0f,
                       view[8], view[9], view[10], strength * kGain,
                       step_x, step_y, step_z, p.reach};
  for (int i = 0; i < 28; ++i) c[i] = v[i];
}

}  // namespace ss_ssgi
