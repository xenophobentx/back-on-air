// The scene effects' reprojection and accumulation over frames: matrices and HLSL, no D3D9 (test/scenefxtest.cpp).
#pragma once
#include <cmath>
#include <string>

namespace scenefx {

// out = a x b, row-major, row vectors.
inline void Mul(const float a[16], const float b[16], float out[16]) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      float s = 0;
      for (int k = 0; k < 4; ++k) s += a[4 * r + k] * b[4 * k + c];
      out[4 * r + c] = s;
    }
}

// This frame's view space -> last frame's clip space. A view matrix is a rotation and a move, so its inverse is the
// transposed rotation and the move turned back. The camera's own step is taken first (doubles), so a track thousands of
// metres from the origin costs no precision. False: the camera cut (or a matrix is no view), the past is worth nothing.
inline bool Reproject(const float view[16], const float last_view[16], const float last_proj[16], float out[16]) {
  auto eye = [](const float v[16], double e[3]) {
    for (int i = 0; i < 3; ++i) e[i] = -(double(v[12]) * v[4 * i] + double(v[13]) * v[4 * i + 1] + double(v[14]) * v[4 * i + 2]);
  };
  double now[3], was[3];
  eye(view, now);
  eye(last_view, was);
  double step = 0, d[3];
  for (int i = 0; i < 3; ++i) d[i] = now[i] - was[i], step += d[i] * d[i];
  const float ahead = view[2] * last_view[2] + view[6] * last_view[6] + view[10] * last_view[10];
  if (!(step < 36.0) || !(ahead > 0.9f)) return false;  // 6 m, about 25 degrees in one frame
  float to[16] = {};
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 3; ++c)
      for (int k = 0; k < 3; ++k) to[4 * r + c] += view[4 * k + r] * last_view[4 * k + c];
  for (int c = 0; c < 3; ++c)
    for (int k = 0; k < 3; ++k) to[12 + c] += float(d[k] * last_view[4 * k + c]);
  to[15] = 1;
  Mul(to, last_proj, out);
  return true;
}

// Blends this frame's result (s0) with the last frames' (s7), looked up where the surface was on the screen then. The
// past is held within what the neighbours show now, so what has moved or come into view does not leave a trail.
//   c0 = (1 / width, 1 / height, depth width, depth height)  c1 = (1 / P00, 1 / P11, P22, P32)
//   c2 = (share of the past, 0: none; where in a pixel its depth texel lies; 0; 0)  c3..c6 = Reproject's rows
inline std::string AccumulateShader() {
  return R"(
sampler2D nowTex : register(s0);
sampler2D pastTex : register(s7);
sampler2D depthTex : register(s5);
float4 size : register(c0);
float4 unproj : register(c1);
float4 mixing : register(c2);
float4 m0 : register(c3);
float4 m1 : register(c4);
float4 m2 : register(c5);
float4 m3 : register(c6);
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float4 now = tex2Dlod(nowTex, float4(uv, 0, 0));
  float2 duv = (floor((uv - mixing.y * size.xy) * size.zw) + 0.5) / size.zw;
  float d = tex2Dlod(depthTex, float4(duv, 0, 0)).r;
  if (mixing.x <= 0 || d >= 0.99997) return now;
  float z = unproj.w / min(d - unproj.z, -1e-7);
  float4 p = float4((uv.x * 2 - 1) * z * unproj.x, (1 - uv.y * 2) * z * unproj.y, z, 1);
  float4 q = p.x * m0 + p.y * m1 + p.z * m2 + m3;
  if (q.w < 0.05) return now;
  float2 was = float2(0.5 + 0.5 * q.x / q.w, 0.5 - 0.5 * q.y / q.w);
  if (any(was != saturate(was))) return now;
  // 5-tap cross neighbourhood: nearly 2x faster than 3x3 and avoids over-clamping smooth blurred GI.
  float3 c1 = tex2Dlod(nowTex, float4(uv + float2(size.x, 0), 0, 0)).rgb;
  float3 c2 = tex2Dlod(nowTex, float4(uv - float2(size.x, 0), 0, 0)).rgb;
  float3 c3 = tex2Dlod(nowTex, float4(uv + float2(0, size.y), 0, 0)).rgb;
  float3 c4 = tex2Dlod(nowTex, float4(uv - float2(0, size.y), 0, 0)).rgb;
  float3 a = (now.rgb + c1 + c2 + c3 + c4) * 0.2;
  float3 b = (now.rgb * now.rgb + c1 * c1 + c2 * c2 + c3 * c3 + c4 * c4) * 0.2;
  float3 spread = sqrt(max(b - a * a, 0)) * 2.5 + a * 0.15 + 0.008;
  float4 pastSample = tex2Dlod(pastTex, float4(was, 0, 0));
  float3 past = clamp(pastSample.rgb, a - spread, a + spread);
  float blend = mixing.x;
  if (mixing.z > 0.5) {
    float dz = abs(pastSample.a - q.w) / max(q.w, 0.1);
    blend *= saturate(1.0 - max(dz - 0.12, 0.0) * 4.0) * (pastSample.a > 0 ? 1.0 : 0.0);
  }
  return float4(lerp(now.rgb, past, blend), now.a);
}
)";
}

}  // namespace scenefx
