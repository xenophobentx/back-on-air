#!/usr/bin/env python3
"""texpipe.py - Universal offline texture pipeline for Split/Second (back-on-air).

Supports extracting textures from game .ark archives AND/OR runtime texture-dump/ folders,
automatically classifying them (albedo, albedo_alpha, normal, normal_ag, skipped), processing
them via three interchangeable backends, and packing mipmapped DXT1/DXT4/DXT5 .dds files for
dinput8.dll's texture_override (D3DPOOL_DEFAULT, 0 MB 32-bit VA).

Modes:
  1. detail  - Zero neural network; works fast on any PC or Steam Deck (DXT de-blocking +
               Lanczos upscale + edge-aware micro-contrast + tileable procedural micro-detail
               + safe vector-renormalized normal maps).
  2. spandrel - PyTorch/CUDA neural upscaler via spandrel (supports RealESRGAN, RealPLKSR,
               SPAN, SwinIR, etc.) with auto-selected MODEL_PRESETS, GPU luma/detail lock,
               and automatic seamless tiling wrap-padding.
  3. custom  - Universal export/import: drop your own re-rendered PNGs (from ComfyUI, SDXL/Flux
               ControlNet Tile, Photoshop, etc.) into --custom-dir with `<hash16>.png` names
               and run `pack`.

Examples (2-command workflow):
  # Step 1: After driving tracks with texture_dump = on, top up texture-dump/ from all .ark files:
  python tools/textures/texpipe.py dump-arks --game "D:/SteamLibrary/steamapps/common/SplitSecond"

  # Step 2: Upscale everything into <game>/textures/<model-name>/ (Ctrl+C safe, auto-resumes!):
  python tools/textures/texpipe.py run --game "D:/SteamLibrary/steamapps/common/SplitSecond" --model "RealESRGAN_x4plus.pth"

  # Optional: No-AI fast mode (works on CPU / Steam Deck without PyTorch):
  python tools/textures/texpipe.py run --game "D:/SteamLibrary/steamapps/common/SplitSecond" --mode detail

  # Advanced multi-step mode (for manual PNG inspection or ComfyUI/SDXL via --custom-dir):
  python tools/textures/texpipe.py extract --ark "D:/.../airport_test_03.ark" --work work/airport
  python tools/textures/texpipe.py process --work work/airport --mode spandrel --model "RealESRGAN_x4plus.pth"
  python tools/textures/texpipe.py pack --work work/airport --custom-dir work/airport/custom --out "D:/.../textures/custom"
"""
import argparse
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import glob
import json
import os
import struct
import subprocess
import sys
import time

import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter, sobel

# Allow importing ark_pc from tools/dlc (lazily, only when reading .ark files) and dxt_codec from this folder
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, SCRIPT_DIR)
sys.path.insert(0, os.path.join(os.path.dirname(SCRIPT_DIR), "dlc"))

import dxt_codec as dxt


def _import_ark_pc():
    try:
        import ark_pc
        return ark_pc
    except ImportError as exc:
        raise SystemExit(
            f"Could not import tools/dlc/ark_pc.py ({exc}). "
            "Run texpipe.py from the back-on-air repository when using --ark or dump-arks."
        ) from None


# --------------------------------------------------------------------------- recommended model presets
# Auto-selected by matching the model filename (case-insensitive substring).
# Any other model falls back to DEFAULT_PRESET. Explicit CLI flags always override the preset.
DEFAULT_PRESET = {
    "label": "default",
    "scale": 2,
    "preserve_detail": 0.25,
    "match_luma": 0.90,
}

MODEL_PRESETS = [
    {
        "match": "realesrgan_x4plus",
        "label": "RealESRGAN_x4plus (remaster look, 4x->2x)",
        "scale": 2,
        "preserve_detail": 0.30,
        "match_luma": 0.90,
    },
    {
        "match": "ultrasharpv2_lite",
        "label": "4x-UltraSharpV2_Lite (RealPLKSR, balanced remaster, 4x->2x)",
        "scale": 2,
        "preserve_detail": 0.20,
        "match_luma": 0.75,
    },
    {
        "match": "clearreality",
        "label": "4x-ClearRealityV1 (SPAN, ultra-fast / Steam Deck friendly, 4x->2x)",
        "scale": 2,
        "preserve_detail": 0.20,
        "match_luma": 0.75,
    },
]


def resolve_model_preset(model_path):
    """Returns the matching preset dict for a model filename, or DEFAULT_PRESET."""
    if model_path:
        low = os.path.basename(model_path).lower()
        for preset in MODEL_PRESETS:
            if preset["match"] in low:
                return preset
    return DEFAULT_PRESET


# --------------------------------------------------------------------------- classification

def classify_texture(rgba, fmt, include_uncompressed=False):
    """Classifies a decoded (H, W, 4) uint8 RGBA texture into a safe processing category."""
    # 0. Single-channel 8-bit textures (Bink video Y/U/V planes, Scaleform font glyph caches)
    if fmt in (dxt.FMT_A8, dxt.FMT_L8):
        return "skipped"
    # Uncompressed A8R8G8B8/X8R8G8B8 are dynamic 64x768 lighting strips, LUTs, and Scaleform UI
    if (not include_uncompressed) and (fmt not in dxt.COMPRESSED_FMTS):
        return "skipped"
    h, w = rgba.shape[:2]
    # 1. Tiny textures or 1D strips / LUTs (e.g. 64x768 = 12:1, 1024x32 = 32:1)
    if max(w, h) < 64:
        return "skipped"
    aspect = max(w, h) / max(1, min(w, h))
    if aspect >= 12.0:
        return "skipped"

    rgb = rgba[..., :3].astype(np.float32)
    alpha = rgba[..., 3].astype(np.float32)

    # Flat / constant textures (masks, solid placeholders)
    if float(rgb.std()) < 2.0 and float(alpha.std()) < 2.0:
        return "skipped"

    # 2. Detect standard tangent-space RGB normal map (blue-dominant, unit-length vectors)
    r_mean, g_mean, b_mean = float(rgb[..., 0].mean()), float(rgb[..., 1].mean()), float(rgb[..., 2].mean())
    b_p05 = float(np.percentile(rgb[..., 2], 5))
    if b_mean > 180.0 and b_p05 > 125.0 and 90.0 <= r_mean <= 165.0 and 90.0 <= g_mean <= 165.0:
        v = (rgb / 127.5) - 1.0
        norms = np.sqrt(np.sum(v * v, axis=-1))
        if float(np.mean(np.abs(norms - 1.0))) < 0.24:
            return "normal"

    # 3. Detect swizzled DXT5nm / DXT4 normal map (X in Alpha, Y in Green; R constant near 255 or 0)
    if fmt in (dxt.FMT_DXT4, dxt.FMT_DXT5):
        r_std = float(rgb[..., 0].std())
        b_std = float(rgb[..., 2].std())
        a_mean = float(alpha.mean())
        a_std = float(alpha.std())
        g_std = float(rgb[..., 1].std())
        if r_std < 3.0 and b_std < 8.0 and a_std > 2.0 and g_std > 2.0:
            if 95.0 <= g_mean <= 160.0 and 95.0 <= a_mean <= 160.0:
                return "normal_ag"

    # 4. Albedo with meaningful alpha (fences, foliage, signs, decals)
    if fmt != dxt.FMT_DXT1 and fmt != dxt.FMT_X8R8G8B8 and fmt != dxt.FMT_X8B8G8R8:
        if float(alpha.min()) < 245.0 and float(alpha.std()) > 3.0:
            return "albedo_alpha"

    return "albedo"


# --------------------------------------------------------------------------- extraction

def _save_extracted(work_dir, manifest, dds_bytes, source_label, min_size):
    info = dxt.parse_dds_header(dds_bytes)
    if info is None:
        return False
    w, h, fmt = info["width"], info["height"], info["format"]
    if max(w, h) < min_size:
        return False
    mip0 = dds_bytes[128:128 + info["mip0_size"]]
    hv = dxt.hash_mip0(w, h, fmt, mip0)
    if hv == 0:
        return False
    hhex = f"{hv:016x}"
    if hhex in manifest:
        return False

    rgba = dxt.decode_dds_to_rgba(dds_bytes)
    if rgba is None:
        return False

    cat = classify_texture(rgba, fmt)
    cat_dir = os.path.join(work_dir, cat)
    raw_dir = os.path.join(work_dir, "raw_dds")
    os.makedirs(cat_dir, exist_ok=True)
    os.makedirs(raw_dir, exist_ok=True)

    # Save original DDS (mip0 + header is sufficient for reference/hash verification)
    with open(os.path.join(raw_dir, f"{hhex}.dds"), "wb") as f:
        f.write(dds_bytes[:128 + info["mip0_size"]])

    # Save PNG for easy preview / processing / external AI tools
    Image.fromarray(rgba, mode="RGBA").save(os.path.join(cat_dir, f"{hhex}.png"))

    manifest[hhex] = {
        "hash": hhex,
        "width": w,
        "height": h,
        "format": fmt,
        "format_name": info["format_name"],
        "category": cat,
        "source": source_label,
    }
    return True


def _iter_member_dds(data, min_size, include_uncompressed=False):
    """Yields (info, dds_mip0_bytes) for every valid DDS embedded in an .ark member without copying tails."""
    mv = memoryview(data)
    dlen = len(data)
    pos = 0
    while True:
        idx = data.find(b"DDS ", pos)
        if idx == -1:
            break
        if idx + 128 <= dlen and struct.unpack_from("<I", data, idx + 4)[0] == 124:
            info = dxt.parse_dds_header(mv[idx:])
            if (info is not None and max(info["width"], info["height"]) >= min_size and
                    info["format"] not in (dxt.FMT_A8, dxt.FMT_L8) and
                    (include_uncompressed or info["format"] in dxt.COMPRESSED_FMTS)):
                yield info, bytes(mv[idx:idx + 128 + info["mip0_size"]])
        pos = idx + 4


def cmd_extract(args):
    t0 = time.time()
    os.makedirs(args.work, exist_ok=True)
    manifest_path = os.path.join(args.work, "manifest.json")
    manifest = {}
    if os.path.exists(manifest_path):
        with open(manifest_path, "r", encoding="utf-8") as f:
            manifest = json.load(f)

    added = 0
    # 1. Extract from .ark archives
    if args.ark:
        ark_pc = _import_ark_pc()
    for pattern in (args.ark or []):
        paths = sorted(glob.glob(pattern)) or [pattern]
        for ark_path in paths:
            if not os.path.isfile(ark_path):
                print(f"[warn] not found: {ark_path}")
                continue
            print(f"[extract] scanning {os.path.basename(ark_path)} ...")
            a = ark_pc.Archive(ark_path)
            for m in a.members:
                try:
                    d = a.content(m)
                except Exception:
                    continue
                for _, chunk in _iter_member_dds(d, args.min_size, include_uncompressed=True):
                    if _save_extracted(args.work, manifest, chunk, os.path.basename(ark_path), args.min_size):
                        added += 1
            a.close()

    # 2. Ingest runtime dumped .dds files (from texture_dump = on)
    if args.dump_dir and os.path.isdir(args.dump_dir):
        dds_files = sorted(glob.glob(os.path.join(args.dump_dir, "*.dds")))
        print(f"[extract] scanning {len(dds_files)} dumped .dds files in {args.dump_dir} ...")
        for p in dds_files:
            with open(p, "rb") as f:
                data = f.read()
            if _save_extracted(args.work, manifest, data, "runtime-dump", args.min_size):
                added += 1

    with open(manifest_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2, sort_keys=True)

    counts = {}
    for entry in manifest.values():
        c = entry["category"]
        counts[c] = counts.get(c, 0) + 1
    print(f"[extract] done in {time.time() - t0:.1f}s: +{added} new, {len(manifest)} total -> {counts}")


# --------------------------------------------------------------------------- processing (no-AI detail & normal)

def deblock_dxt4x4(rgb_f, strength=0.35):
    """Edge-preserving de-blocking along 4x4 DXT block boundaries."""
    h, w, _ = rgb_f.shape
    if h < 8 or w < 8:
        return rgb_f
    out = rgb_f.copy()
    # Horizontal block seams: between row 4k-1 and 4k
    r_top = np.arange(3, h - 1, 4)
    r_bot = r_top + 1
    diff_v = np.abs(out[r_top] - out[r_bot])
    # Suppress smoothing across strong real edges (threshold ~22/255)
    w_v = strength * np.exp(-((diff_v / 18.0) ** 2))
    avg_v = 0.5 * (out[r_top] + out[r_bot])
    out[r_top] = out[r_top] * (1.0 - w_v) + avg_v * w_v
    out[r_bot] = out[r_bot] * (1.0 - w_v) + avg_v * w_v

    # Vertical block seams: between col 4k-1 and 4k
    c_left = np.arange(3, w - 1, 4)
    c_right = c_left + 1
    diff_h = np.abs(out[:, c_left] - out[:, c_right])
    w_h = strength * np.exp(-((diff_h / 18.0) ** 2))
    avg_h = 0.5 * (out[:, c_left] + out[:, c_right])
    out[:, c_left] = out[:, c_left] * (1.0 - w_h) + avg_h * w_h
    out[:, c_right] = out[:, c_right] * (1.0 - w_h) + avg_h * w_h
    return out


def tileable_micro_grain(h, w, seed):
    """Generates a seamless tileable multi-octave surface grain map in [-1, 1]."""
    rng = np.random.default_rng(seed)
    n1 = rng.standard_normal((h, w)).astype(np.float32)
    # Periodic wrap filtering via mode='wrap' guarantees seamless UV tiling!
    fine = n1 - gaussian_filter(n1, sigma=1.1, mode="wrap")
    med = gaussian_filter(n1, sigma=1.4, mode="wrap") - gaussian_filter(n1, sigma=3.5, mode="wrap")
    grain = 0.65 * fine + 0.35 * med
    std = float(grain.std())
    if std > 1e-5:
        grain /= std
    return np.clip(grain, -2.5, 2.5) / 2.5


def process_albedo_detail(rgba, scale, strength, seed):
    """Zero-AI enhancement: DXT de-blocking + Lanczos upscale + halo-clamped micro-contrast + adaptive micro-detail."""
    h, w = rgba.shape[:2]
    nw, nh = w * scale, h * scale

    rgb_f = rgba[..., :3].astype(np.float32)
    rgb_f = deblock_dxt4x4(rgb_f, strength=0.38)
    deblocked = np.clip(rgb_f, 0, 255).astype(np.uint8)

    up_rgb = np.asarray(
        Image.fromarray(deblocked, mode="RGB").resize((nw, nh), Image.Resampling.LANCZOS),
        dtype=np.float32,
    )
    if scale > 1:
        up_a = np.asarray(
            Image.fromarray(rgba[..., 3], mode="L").resize((nw, nh), Image.Resampling.LANCZOS),
            dtype=np.uint8,
        )
    else:
        up_a = rgba[..., 3].copy()

    # Luminance for edge & mid-tone gating
    lum = 0.299 * up_rgb[..., 0] + 0.587 * up_rgb[..., 1] + 0.114 * up_rgb[..., 2]

    # Halo-clamped local micro-contrast (sharpens weathered concrete/asphalt without ringing)
    blur = gaussian_filter(up_rgb, sigma=(1.2, 1.2, 0.0), mode="wrap")
    high = up_rgb - blur
    # Clamp high-frequency boost to prevent dark/bright halos around text and stripes
    high = np.clip(high * (0.28 + 0.22 * strength), -16.0, 16.0)
    out_rgb = up_rgb + high

    if strength > 0.0:
        # Local surface activity mask: suppress grain on flat glass/sky and strong hard edges
        gx = sobel(lum, axis=1, mode="wrap")
        gy = sobel(lum, axis=0, mode="wrap")
        grad = np.sqrt(gx * gx + gy * gy)
        # Local texture variance (captures roads/walls/gravel while staying ~0 on flat panels)
        local_var = gaussian_filter(np.abs(lum - gaussian_filter(lum, sigma=2.5, mode="wrap")), sigma=3.0, mode="wrap")
        tex_mask = np.clip((local_var - 1.5) / 8.0, 0.0, 1.0)
        edge_suppress = np.exp(-((grad / 65.0) ** 2))
        midtone = np.clip(4.0 * (lum / 255.0) * (1.0 - lum / 255.0), 0.0, 1.0)
        amp = tex_mask * edge_suppress * midtone * (strength * 14.0)

        grain = tileable_micro_grain(nh, nw, seed)
        out_rgb = out_rgb + (grain * amp)[..., None]

    out = np.empty((nh, nw, 4), dtype=np.uint8)
    out[..., :3] = np.clip(out_rgb + 0.5, 0, 255).astype(np.uint8)
    out[..., 3] = up_a
    return out


def process_normal_safe(rgba, scale, swizzled=False):
    """Safe normal-map upscale with strict unit-vector renormalization (never breaks lighting)."""
    h, w = rgba.shape[:2]
    nw, nh = w * scale, h * scale
    if scale > 1:
        # Resize RGB and Alpha independently so specular/X-in-alpha never premultiplies RGB
        up = dxt.resize_rgba_independent(rgba, nw, nh, Image.Resampling.BICUBIC)
    else:
        up = rgba.copy()
    return dxt.renormalize_normal_ag(up) if swizzled else dxt.renormalize_normal_rgb(up)


def _gpu_blur_box(t, k):
    """Fast GPU periodic-padded 2-pass box blur (approximates Gaussian on CUDA in <1 ms)."""
    import torch.nn.functional as F
    k = max(3, int(k) | 1)
    pad = k // 2
    x = F.pad(t, (pad, pad, pad, pad), mode="circular")
    x = F.avg_pool2d(x, kernel_size=k, stride=1)
    x = F.pad(x, (pad, pad, pad, pad), mode="circular")
    return F.avg_pool2d(x, kernel_size=k, stride=1)


def blend_preserve_detail_and_luma(orig_rgb_u8, up_rgb_u8, preserve_detail=0.20, match_luma=0.90, device=None):
    """Prevents neural upscalers from darkening surfaces or wiping fine asphalt/grating grain into plastic."""
    th, tw, _ = up_rgb_u8.shape
    if device is not None and getattr(device, "type", "") == "cuda":
        import torch
        import torch.nn.functional as F
        with torch.no_grad():
            o = torch.from_numpy(np.ascontiguousarray(orig_rgb_u8)).permute(2, 0, 1).unsqueeze(0).to(device, dtype=torch.float32)
            orig_up = F.interpolate(o, size=(th, tw), mode="bicubic", align_corners=False).clamp(0.0, 255.0)
            up_f = torch.from_numpy(np.ascontiguousarray(up_rgb_u8)).permute(2, 0, 1).unsqueeze(0).to(device, dtype=torch.float32)
            if match_luma > 0.0:
                k_lo = max(9, min(63, int(min(tw, th) / 16) | 1))
                orig_lo = _gpu_blur_box(orig_up, k_lo)
                up_lo = _gpu_blur_box(up_f, k_lo)
                up_f = up_f + match_luma * (orig_lo - up_lo)
            if preserve_detail > 0.0:
                orig_hf = orig_up - _gpu_blur_box(orig_up, 5)
                up_hf = up_f - _gpu_blur_box(up_f, 5)
                e_orig = _gpu_blur_box(orig_hf.abs().mean(dim=1, keepdim=True), 7)
                e_up = _gpu_blur_box(up_hf.abs().mean(dim=1, keepdim=True), 7)
                lost = ((e_orig - e_up) / e_orig.clamp(min=2.0)).clamp(0.0, 1.0)
                up_f = up_f + (preserve_detail * lost) * orig_hf
            return up_f.clamp(0.0, 255.0).add_(0.5).byte().squeeze(0).permute(1, 2, 0).cpu().numpy()

    orig_up = np.asarray(
        Image.fromarray(orig_rgb_u8, mode="RGB").resize((tw, th), Image.Resampling.LANCZOS),
        dtype=np.float32,
    )
    up_f = up_rgb_u8.astype(np.float32)

    # 1. Low-frequency brightness/color match (prevents darkening shadows & concrete)
    if match_luma > 0.0:
        sigma_lo = max(4.0, min(tw, th) / 32.0)
        orig_lo = gaussian_filter(orig_up, sigma=(sigma_lo, sigma_lo, 0.0), mode="wrap")
        up_lo = gaussian_filter(up_f, sigma=(sigma_lo, sigma_lo, 0.0), mode="wrap")
        up_f = up_f + match_luma * (orig_lo - up_lo)

    # 2. Adaptive high-frequency detail recovery: only restore grain where the model smoothed it out!
    if preserve_detail > 0.0:
        orig_hf = orig_up - gaussian_filter(orig_up, sigma=(1.8, 1.8, 0.0), mode="wrap")
        up_hf = up_f - gaussian_filter(up_f, sigma=(1.8, 1.8, 0.0), mode="wrap")
        e_orig = gaussian_filter(np.abs(orig_hf).mean(axis=-1), sigma=3.0, mode="wrap")
        e_up = gaussian_filter(np.abs(up_hf).mean(axis=-1), sigma=3.0, mode="wrap")
        # Ratio in [0, 1]: 1 where model completely wiped out texture grain, 0 where model kept/sharpened edges
        lost = np.clip((e_orig - e_up) / np.maximum(e_orig, 2.0), 0.0, 1.0)
        up_f = up_f + (preserve_detail * lost)[..., None] * orig_hf

    return np.clip(up_f + 0.5, 0, 255).astype(np.uint8)


def detect_tiling(rgb_u8):
    """Detects whether a texture tiles seamlessly along X and/or Y (for circular wrap-padding in upscalers)."""
    h, w, _ = rgb_u8.shape
    f = rgb_u8.astype(np.float32)
    wrap_x = False
    wrap_y = False
    if w >= 32:
        seam_x = float(np.abs(f[:, 0, :] - f[:, -1, :]).mean())
        inner_x = float(np.abs(f[:, :-1, :] - f[:, 1:, :]).mean())
        wrap_x = (inner_x > 1.5) and (seam_x <= max(inner_x * 1.40, inner_x + 4.0))
    if h >= 32:
        seam_y = float(np.abs(f[0, :, :] - f[-1, :, :]).mean())
        inner_y = float(np.abs(f[:-1, :, :] - f[1:, :, :]).mean())
        wrap_y = (inner_y > 1.5) and (seam_y <= max(inner_y * 1.40, inner_y + 4.0))
    return wrap_x, wrap_y


class SpandrelUpscaler:
    """Universal PyTorch/CUDA upscaler via spandrel (supports RealESRGAN, ESRGAN, SwinIR, SPAN, Compact, DAT, etc.)."""

    def __init__(self, model_path, tile_size=512, tile_pad=32, fp16=True):
        try:
            import torch
            import spandrel
        except ImportError as exc:
            raise SystemExit(
                f"Missing Python dependency ({exc.name}) for --mode spandrel.\n"
                "Run with an existing PyTorch venv (e.g. ComfyUI / WebUI), or create an isolated venv:\n"
                "  python -m venv tex-venv && .\\tex-venv\\Scripts\\Activate.ps1\n"
                "  pip install torch --index-url https://download.pytorch.org/whl/cu121\n"
                '  pip install spandrel pillow scipy "numpy<2"'
            ) from None

        self.torch = torch
        self.device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
        self.use_fp16 = fp16 and self.device.type == "cuda"
        self.tile_size = tile_size
        self.tile_pad = tile_pad

        loader = spandrel.ModelLoader(device=self.device)
        loaded = loader.load_from_file(model_path)
        self.model = loaded.model.eval()
        self.model_scale = int(getattr(loaded, "scale", 4))
        if loaded.architecture.name.lower() in ("swinir", "swin2sr", "hat", "dat"):
            self.use_fp16 = False  # Transformer attention layers require FP32
        if self.use_fp16:
            try:
                self.model = self.model.half()
            except Exception:
                self.use_fp16 = False
        print(
            f"[spandrel] loaded {os.path.basename(model_path)} "
            f"(arch={loaded.architecture.name}, scale={self.model_scale}x, device={self.device}, fp16={self.use_fp16})",
            flush=True,
        )

    @staticmethod
    def _tile_splits(dim, ts):
        """Splits a dimension into balanced tiles, absorbing small wrap-pad overflow (e.g. 560 -> 1 tile, 1072 -> 2)."""
        slack = min(48, ts // 4)
        if dim <= ts + slack:
            return [(0, dim)]
        n = max(2, (dim - slack + ts - 1) // ts)
        return [(i * dim // n, (i + 1) * dim // n) for i in range(n)]

    def _upscale_core(self, rgb_u8):
        """Core tiled/single-pass GPU inference on a (H, W, 3) uint8 RGB image (auto-shrinks tile on CUDA OOM)."""
        torch = self.torch
        h, w, _ = rgb_u8.shape
        scale = self.model_scale
        dtype = torch.float16 if self.use_fp16 else torch.float32

        while True:
            try:
                with torch.no_grad():
                    ys = self._tile_splits(h, self.tile_size)
                    xs = self._tile_splits(w, self.tile_size)
                    if len(ys) == 1 and len(xs) == 1:
                        t = torch.from_numpy(np.ascontiguousarray(rgb_u8)).permute(2, 0, 1).unsqueeze(0).to(self.device, dtype=dtype) / 255.0
                        out = self.model(t).clamp(0.0, 1.0)
                        return (out.squeeze(0).permute(1, 2, 0).float().cpu().numpy() * 255.0 + 0.5).astype(np.uint8)

                    out_img = np.zeros((h * scale, w * scale, 3), dtype=np.uint8)
                    pad = self.tile_pad
                    for y0, y1 in ys:
                        for x0, x1 in xs:
                            px0, py0 = max(0, x0 - pad), max(0, y0 - pad)
                            px1, py1 = min(w, x1 + pad), min(h, y1 + pad)
                            tile = rgb_u8[py0:py1, px0:px1]
                            t = torch.from_numpy(np.ascontiguousarray(tile)).permute(2, 0, 1).unsqueeze(0).to(self.device, dtype=dtype) / 255.0
                            ot = self.model(t).clamp(0.0, 1.0)
                            oa = (ot.squeeze(0).permute(1, 2, 0).float().cpu().numpy() * 255.0 + 0.5).astype(np.uint8)
                            ox0, oy0 = (x0 - px0) * scale, (y0 - py0) * scale
                            ox1, oy1 = ox0 + (x1 - x0) * scale, oy0 + (y1 - y0) * scale
                            out_img[y0 * scale:y1 * scale, x0 * scale:x1 * scale] = oa[oy0:oy1, ox0:ox1]
                    return out_img
            except RuntimeError as exc:
                if self.device.type == "cuda" and "out of memory" in str(exc).lower() and self.tile_size > 128:
                    torch.cuda.empty_cache()
                    self.tile_size = max(128, self.tile_size // 2)
                    print(f"[spandrel] CUDA OOM on {w}x{h}; retrying with tile_size={self.tile_size}", flush=True)
                    continue
                raise

    def upscale_rgb(self, rgb_u8, tiling=None):
        """Upscales a (H, W, 3) uint8 RGB image, applying circular wrap-padding on axes that tile seamlessly."""
        h, w, _ = rgb_u8.shape
        wrap_x, wrap_y = detect_tiling(rgb_u8) if tiling is None else tiling
        px = min(24, w // 4) if wrap_x else 0
        py = min(24, h // 4) if wrap_y else 0
        if px == 0 and py == 0:
            return self._upscale_core(rgb_u8)
        padded = np.pad(rgb_u8, ((py, py), (px, px), (0, 0)), mode="wrap")
        up = self._upscale_core(padded)
        s = self.model_scale
        return up[py * s:(py + h) * s, px * s:(px + w) * s].copy()


def _load_hash_filter(spec):
    if not spec:
        return None
    if os.path.isfile(spec):
        with open(spec, "r", encoding="utf-8") as f:
            return {line.strip().lower() for line in f if line.strip() and not line.strip().startswith("#")}
    return {x.strip().lower() for x in spec.split(",") if x.strip()}


def _init_backend(args):
    """Resolves preset defaults and loads the Spandrel model when args.mode == 'spandrel'."""
    if args.mode == "spandrel":
        if not args.model or not os.path.isfile(args.model):
            raise SystemExit("--mode spandrel requires --model <path to .pth/.pt/.safetensors model>")
        preset = resolve_model_preset(args.model)
        if args.scale is None:
            args.scale = preset["scale"]
        if args.preserve_detail is None:
            args.preserve_detail = preset["preserve_detail"]
        if args.match_luma is None:
            args.match_luma = preset["match_luma"]
        print(
            f"[preset] {preset['label']}: scale={args.scale}x, "
            f"preserve_detail={args.preserve_detail:.2f}, match_luma={args.match_luma:.2f}",
            flush=True,
        )
        return SpandrelUpscaler(args.model, tile_size=args.tile_size, fp16=(not args.no_fp16))

    if args.scale is None:
        args.scale = DEFAULT_PRESET["scale"]
    if args.preserve_detail is None:
        args.preserve_detail = DEFAULT_PRESET["preserve_detail"]
    if args.match_luma is None:
        args.match_luma = DEFAULT_PRESET["match_luma"]
    return None


def _process_single_rgba(rgba, cat, hhex, args, spandrel_up):
    """Shared single-texture processing for both `process` and `run`. Returns (out_rgba, tile_tag)."""
    is_n = (cat == "normal")
    is_nag = (cat == "normal_ag")
    seed = int(hhex[:8], 16)
    tile_tag = "-"

    if is_n or is_nag:
        return process_normal_safe(rgba, args.scale, swizzled=is_nag), tile_tag
    if args.mode == "passthrough":
        return rgba, tile_tag
    if args.mode == "detail":
        return process_albedo_detail(rgba, args.scale, args.detail_strength, seed), tile_tag
    if args.mode == "spandrel":
        wx, wy = detect_tiling(rgba[..., :3])
        tile_tag = "XY" if (wx and wy) else "X" if wx else "Y" if wy else "-"
        up_rgb = spandrel_up.upscale_rgb(rgba[..., :3], tiling=(wx, wy))
        target_w, target_h = rgba.shape[1] * args.scale, rgba.shape[0] * args.scale
        if up_rgb.shape[1] != target_w or up_rgb.shape[0] != target_h:
            # 4x -> 2x Lanczos downscale removes AI ringing and keeps VRAM friendly
            up_rgb = np.asarray(
                Image.fromarray(up_rgb, mode="RGB").resize((target_w, target_h), Image.Resampling.LANCZOS),
                dtype=np.uint8,
            )
        if args.preserve_detail > 0.0 or args.match_luma > 0.0:
            up_rgb = blend_preserve_detail_and_luma(
                rgba[..., :3], up_rgb, preserve_detail=args.preserve_detail, match_luma=args.match_luma,
                device=spandrel_up.device,
            )
        if cat == "albedo_alpha" or int(rgba[..., 3].min()) < 255:
            up_a = np.asarray(
                Image.fromarray(rgba[..., 3], mode="L").resize((target_w, target_h), Image.Resampling.LANCZOS),
                dtype=np.uint8,
            )
        else:
            up_a = np.full((target_h, target_w), 255, dtype=np.uint8)
        out_rgba = np.empty((target_h, target_w, 4), dtype=np.uint8)
        out_rgba[..., :3] = up_rgb
        out_rgba[..., 3] = up_a
        return out_rgba, tile_tag
    raise ValueError(f"Unknown mode {args.mode}")


def _save_png_atomic(path, rgba):
    """Saves an RGBA NumPy array as PNG atomically via .tmp.png -> os.replace."""
    tmp = path + ".tmp.png"
    try:
        Image.fromarray(rgba, mode="RGBA").save(tmp, format="PNG")
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            try:
                os.remove(tmp)
            except OSError:
                pass
        raise


def cmd_process(args):
    t0 = time.time()
    manifest_path = os.path.join(args.work, "manifest.json")
    if not os.path.isfile(manifest_path):
        raise SystemExit(f"manifest.json not found in {args.work}; run `extract` first.")
    with open(manifest_path, "r", encoding="utf-8") as f:
        manifest = json.load(f)
    only = _load_hash_filter(args.only_hashes)

    proc_dir = os.path.join(args.work, "processed")
    os.makedirs(proc_dir, exist_ok=True)
    spandrel_up = _init_backend(args)

    done = 0
    skipped = 0
    already = 0
    for hhex, meta in sorted(manifest.items()):
        if only is not None and hhex not in only:
            continue
        cat = meta["category"]
        if cat == "skipped":
            skipped += 1
            continue
        if cat in ("normal", "normal_ag") and args.skip_normals:
            skipped += 1
            continue

        out_p = os.path.join(proc_dir, f"{hhex}.png")
        if args.skip_existing and os.path.isfile(out_p):
            already += 1
            continue

        src_p = os.path.join(args.work, cat, f"{hhex}.png")
        if not os.path.isfile(src_p):
            continue
        rgba = np.array(Image.open(src_p).convert("RGBA"), dtype=np.uint8, copy=True)
        out_rgba, _ = _process_single_rgba(rgba, cat, hhex, args, spandrel_up)
        _save_png_atomic(out_p, out_rgba)
        done += 1
        if done % 25 == 0:
            print(f"[process] {done} textures processed ...", flush=True)

    print(f"[process] done in {time.time() - t0:.1f}s: {done} processed, {already} already existed, {skipped} skipped -> {proc_dir}")


# --------------------------------------------------------------------------- packing

def _clamp_dimensions(rgba, max_size, is_normal=False, is_swizzled_normal=False):
    h, w = rgba.shape[:2]
    # Clamp max dimension while keeping aspect ratio, and ensure multiple of 4 for DXT
    if max(w, h) > max_size:
        scale = max_size / float(max(w, h))
        nw = max(4, int(round(w * scale)) & ~3)
        nh = max(4, int(round(h * scale)) & ~3)
    else:
        nw = max(4, (w + 3) & ~3)
        nh = max(4, (h + 3) & ~3)
    if nw != w or nh != h:
        filt = Image.Resampling.BILINEAR if (is_normal or is_swizzled_normal) else Image.Resampling.LANCZOS
        rgba = dxt.resize_rgba_independent(rgba, nw, nh, filt)
        if is_normal:
            rgba = dxt.renormalize_normal_rgb(rgba)
        elif is_swizzled_normal:
            rgba = dxt.renormalize_normal_ag(rgba)
    return rgba


def cmd_pack(args):
    t0 = time.time()
    manifest_path = os.path.join(args.work, "manifest.json")
    if not os.path.isfile(manifest_path):
        raise SystemExit(f"manifest.json not found in {args.work}; run `extract` first.")
    with open(manifest_path, "r", encoding="utf-8") as f:
        manifest = json.load(f)
    only = _load_hash_filter(args.only_hashes)

    proc_dir = os.path.join(args.work, "processed")
    os.makedirs(args.out, exist_ok=True)

    packed = 0
    custom_used = 0
    already = 0
    total_bytes = 0

    for hhex, meta in sorted(manifest.items()):
        if only is not None and hhex not in only:
            continue
        cat = meta["category"]
        if cat == "skipped":
            continue

        out_path = os.path.join(args.out, f"{hhex}.dds")
        if args.skip_existing and os.path.isfile(out_path):
            already += 1
            continue

        # Custom directory (e.g. ComfyUI / Flux / Photoshop re-renders) takes priority over processed/
        src_p = None
        from_custom = False
        if args.custom_dir:
            cand = os.path.join(args.custom_dir, f"{hhex}.png")
            if os.path.isfile(cand):
                src_p = cand
                from_custom = True
        if src_p is None:
            cand = os.path.join(proc_dir, f"{hhex}.png")
            if os.path.isfile(cand):
                src_p = cand
        if src_p is None:
            continue

        rgba = np.array(Image.open(src_p).convert("RGBA"), dtype=np.uint8, copy=True)

        # If a custom RGB-only AI render replaced an albedo_alpha texture, re-attach original upscaled alpha!
        if from_custom and cat == "albedo_alpha" and int(rgba[..., 3].min()) == 255:
            orig_p = os.path.join(args.work, cat, f"{hhex}.png")
            if os.path.isfile(orig_p):
                orig_a = Image.open(orig_p).convert("RGBA").split()[3]
                rgba[..., 3] = np.asarray(
                    orig_a.resize((rgba.shape[1], rgba.shape[0]), Image.Resampling.LANCZOS), dtype=np.uint8
                )

        is_n = (cat == "normal")
        is_nag = (cat == "normal_ag")
        rgba = _clamp_dimensions(rgba, args.max_size, is_normal=is_n, is_swizzled_normal=is_nag)
        if is_n:
            rgba = dxt.renormalize_normal_rgb(rgba)
        elif is_nag:
            rgba = dxt.renormalize_normal_ag(rgba)

        target_fmt = meta["format"]
        dds_bytes = dxt.build_dds_with_mips(rgba, target_fmt, is_normal=is_n, is_swizzled_normal=is_nag)
        _write_atomic(out_path, dds_bytes)

        packed += 1
        if from_custom:
            custom_used += 1
        total_bytes += len(dds_bytes)
        if packed % 25 == 0:
            print(f"[pack] {packed} .dds packed ({total_bytes / (1024 * 1024):.1f} MB) ...", flush=True)

    print(
        f"[pack] done in {time.time() - t0:.1f}s: {packed} .dds packed ({custom_used} custom, {already} already existed), "
        f"{total_bytes / (1024 * 1024):.1f} MB new -> {args.out}"
    )


def _fmt_eta(seconds):
    s = max(0, int(round(seconds)))
    h, rem = divmod(s, 3600)
    m, sec = divmod(rem, 60)
    if h > 0:
        return f"{h}h{m:02d}m"
    if m > 0:
        return f"{m}m{sec:02d}s"
    return f"{sec}s"


def _write_atomic(path, data):
    """Writes to <path>.tmp and atomically replaces <path> so Ctrl+C never leaves a half-written .dds."""
    tmp = path + ".tmp"
    try:
        with open(tmp, "wb") as f:
            f.write(data)
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            try:
                os.remove(tmp)
            except OSError:
                pass
        raise


def _parse_hash_prefix(filename):
    """If filename starts with 16 hex chars followed by '_' / '-' / '.', returns lowercase 16-hex hash."""
    if len(filename) >= 20 and filename[16] in ("_", "-", "."):
        h = filename[:16].lower()
        if all(c in "0123456789abcdef" for c in h):
            return h
    return None


def _iter_input_dds(ark_patterns, dump_dir, min_size, include_uncompressed=False):
    """Yields unique (hhex, loader_fn) where loader_fn() returns (info, dds_bytes).

    For --dump-dir files named `<16-hex-hash>_*.dds`, indexing is instant (0 disk reads for already-done files!).
    """
    seen = set()

    # 1. Runtime dumped .dds files (instant lazy indexing by filename hash prefix!)
    if dump_dir and os.path.isdir(dump_dir):
        for p in sorted(glob.glob(os.path.join(dump_dir, "*.dds"))):
            base = os.path.basename(p)
            # Fast-skip A8/L8 and (by default) uncompressed A8R8G8B8/X8R8G8B8 by filename tag
            if base.endswith("_A8.dds") or base.endswith("_L8.dds"):
                continue
            if (not include_uncompressed) and (
                base.endswith("_A8R8G8B8.dds") or base.endswith("_X8R8G8B8.dds") or
                base.endswith("_A8B8G8R8.dds") or base.endswith("_X8B8G8R8.dds")
            ):
                continue
            hhex = _parse_hash_prefix(base)
            if hhex is not None:
                if hhex in seen:
                    continue
                seen.add(hhex)

                def _load_file(path=p, ms=min_size, inc_u=include_uncompressed):
                    try:
                        with open(path, "rb") as f:
                            data = f.read()
                    except OSError:
                        return None, None
                    info = dxt.parse_dds_header(data)
                    if info is None or max(info["width"], info["height"]) < ms or info["format"] in (dxt.FMT_A8, dxt.FMT_L8):
                        return None, None
                    if (not inc_u) and (info["format"] not in dxt.COMPRESSED_FMTS):
                        return None, None
                    return info, data[:128 + info["mip0_size"]]

                yield hhex, _load_file
            else:
                try:
                    with open(p, "rb") as f:
                        data = f.read()
                except OSError:
                    continue
                info = dxt.parse_dds_header(data)
                if info is None or max(info["width"], info["height"]) < min_size or info["format"] in (dxt.FMT_A8, dxt.FMT_L8):
                    continue
                if (not include_uncompressed) and (info["format"] not in dxt.COMPRESSED_FMTS):
                    continue
                mip0 = data[128:128 + info["mip0_size"]]
                hv = dxt.hash_mip0(info["width"], info["height"], info["format"], mip0)
                if hv == 0:
                    continue
                hhex = f"{hv:016x}"
                if hhex in seen:
                    continue
                seen.add(hhex)
                payload = data[:128 + info["mip0_size"]]
                yield hhex, (lambda i=info, b=payload: (i, b))

    # 2. Embedded .ark archives
    if ark_patterns:
        ark_pc = _import_ark_pc()
    for pattern in (ark_patterns or []):
        paths = sorted(glob.glob(pattern)) or [pattern]
        for ark_path in paths:
            if not os.path.isfile(ark_path):
                print(f"[warn] not found: {ark_path}", flush=True)
                continue
            a = ark_pc.Archive(ark_path)
            for m in a.members:
                try:
                    d = a.content(m)
                except Exception:
                    continue
                for info, payload in _iter_member_dds(d, min_size, include_uncompressed=include_uncompressed):
                    hv = dxt.hash_mip0(info["width"], info["height"], info["format"], payload[128:])
                    if hv != 0:
                        hhex = f"{hv:016x}"
                        if hhex not in seen:
                            seen.add(hhex)
                            yield hhex, (lambda i=info, b=payload: (i, b))
            a.close()


def cmd_dump_arks(args):
    """Extracts missing compressed DXT textures from all track/powerplay .ark files straight into <game>/texture-dump/."""
    t0 = time.time()
    game_dir = args.game
    data_dir = os.path.join(game_dir, "data")
    if not os.path.isdir(data_dir):
        raise SystemExit(f"Game data folder not found: {data_dir}")

    out_dir = args.dump_dir or os.path.join(game_dir, "texture-dump")
    os.makedirs(out_dir, exist_ok=True)
    existing = set()
    for p in glob.glob(os.path.join(out_dir, "*.dds")):
        hx = _parse_hash_prefix(os.path.basename(p))
        if hx:
            existing.add(hx)

    arks = sorted(glob.glob(os.path.join(data_dir, "environments", "levels", "*.ark")))
    arks += sorted(glob.glob(os.path.join(data_dir, "*powerplays.ark")))
    if args.include_resident:
        res = os.path.join(data_dir, "resident.ark")
        if os.path.isfile(res):
            arks.append(res)

    if not arks:
        raise SystemExit(f"No .ark archives found under {data_dir}")

    # Prefer native C++ arkdump (reuses src/arkscan.cpp, ~30x faster than pure-Python LZSS) if built for this OS
    repo_root = os.path.dirname(os.path.dirname(SCRIPT_DIR))
    exe_names = ("arkdump.exe",) if os.name == "nt" else ("arkdump",)
    for base_dir in (os.path.join(repo_root, "build"), SCRIPT_DIR):
        for exe in exe_names:
            cand = os.path.join(base_dir, exe)
            if os.path.isfile(cand):
                try:
                    res = subprocess.run([cand, out_dir, str(args.min_size)] + arks, check=False)
                except OSError as exc:
                    print(f"[dump-arks] cannot run native {cand} ({exc}), falling back to Python", flush=True)
                    break
                if res.returncode == 0:
                    print(f"[dump-arks] elapsed: {_fmt_eta(time.time() - t0)}", flush=True)
                    return
                print(f"[dump-arks] native arkdump failed (code {res.returncode}), falling back to Python", flush=True)
                break

    ark_pc = _import_ark_pc()
    print(
        f"[dump-arks] scanning {len(arks)} archive(s) -> '{out_dir}' ({len(existing)} already in dump) ...",
        flush=True,
    )
    added = 0
    for i, ap in enumerate(arks, 1):
        try:
            a = ark_pc.Archive(ap)
        except Exception as exc:
            print(f"  [{i}/{len(arks)}] {os.path.basename(ap)}: skipped ({exc})", flush=True)
            continue
        n_ark = 0
        for m in a.members:
            try:
                d = a.content(m)
            except Exception:
                continue
            for info, payload in _iter_member_dds(d, args.min_size, include_uncompressed=False):
                mip0 = payload[128:]
                hv = dxt.hash_mip0(info["width"], info["height"], info["format"], mip0)
                if hv:
                    hx = f"{hv:016x}"
                    if hx not in existing:
                        existing.add(hx)
                        fn = f"{hx}_{info['width']}x{info['height']}_{info['format_name']}.dds"
                        hdr = dxt.build_dds_header(info["width"], info["height"], 1, info["format"])
                        _write_atomic(os.path.join(out_dir, fn), hdr + mip0)
                        added += 1
                        n_ark += 1
        a.close()
        print(f"  [{i}/{len(arks)}] {os.path.basename(ap):<32} +{n_ark} new", flush=True)

    print(
        f"[dump-arks] DONE in {_fmt_eta(time.time() - t0)}: +{added} new textures added "
        f"(total {len(existing)} in '{out_dir}')",
        flush=True,
    )


def cmd_run(args):
    """Streaming one-step pipeline: processes each texture and saves <out>/<hash>.dds immediately (Ctrl+C safe)."""
    # Resolve --game convenience defaults
    if args.game:
        if not args.dump_dir:
            args.dump_dir = os.path.join(args.game, "texture-dump")
        if not args.out:
            if args.model:
                pack_name = os.path.splitext(os.path.basename(args.model))[0]
            else:
                pack_name = args.mode or "detail"
            args.out = os.path.join(args.game, "textures", pack_name)

    if not args.out:
        raise SystemExit("Specify --game <SplitSecond folder> or --out <output folder>.")
    if not args.dump_dir and not args.ark:
        raise SystemExit("Specify --game <SplitSecond folder>, --dump-dir, or --ark.")
    if not args.ark and args.dump_dir and not os.path.isdir(args.dump_dir):
        raise SystemExit(
            f"Dump folder not found: {args.dump_dir}\n"
            "Collect textures first with texture_dump = on in-game and/or run `texpipe.py dump-arks --game <folder>`."
        )

    if args.mode is None:
        args.mode = "spandrel" if args.model else "detail"

    os.makedirs(args.out, exist_ok=True)
    only = _load_hash_filter(args.only_hashes)

    spandrel_up = _init_backend(args)

    # Stream --ark inputs lazily without holding every extracted DDS payload in RAM at once;
    # for --dump-dir-only runs, materialize lightweight file-path loaders so exact ETA is known upfront.
    streaming_arks = bool(args.ark)
    raw_iter = _iter_input_dds(args.ark, args.dump_dir, args.min_size, include_uncompressed=args.include_uncompressed)
    if only is not None:
        raw_iter = (it for it in raw_iter if it[0] in only)

    if streaming_arks:
        items_iter = raw_iter
        total = None
        existing_count = 0
        todo_est = None
        print(
            f"[run] streaming textures from .ark archive(s) -> '{args.out}'. Press Ctrl+C anytime to pause cleanly.",
            flush=True,
        )
        pw = 11
    else:
        print("[run] indexing input textures ...", flush=True)
        items = list(raw_iter)
        total = len(items)
        if total == 0:
            print("[run] no matching textures found.", flush=True)
            return
        existing_count = 0
        if not args.overwrite:
            for hhex, _ in items:
                if os.path.isfile(os.path.join(args.out, f"{hhex}.dds")):
                    existing_count += 1
        todo_est = total - existing_count
        print(
            f"[run] found {total} unique textures ({existing_count} already in '{args.out}', {todo_est} to process). "
            f"Press Ctrl+C anytime to pause cleanly.",
            flush=True,
        )
        pw = max(11, len(f"{todo_est}/{todo_est}/{total}") if existing_count > 0 else len(f"{todo_est}/{todo_est}"))
        items_iter = iter(items)

    if todo_est is None or todo_est > 0:
        print(
            f"{'Progress':<{pw}}  {'Pct':>6}  {'Time':>5}  {'Avg':>6}  {'ETA':<7}  {'Size':<20}  {'Fmt':<4}  {'Tile':<4}  Hash",
            flush=True,
        )
        print("-" * (pw + 84), flush=True)

    saved = 0
    skipped_exist = 0
    skipped_cat = 0
    total_bytes = 0
    t_start = time.time()

    def _encode_and_save(out_path, out_rgba, fmt, is_n, is_nag):
        out_dds = dxt.build_dds_with_mips(out_rgba, fmt, is_normal=is_n, is_swizzled_normal=is_nag)
        _write_atomic(out_path, out_dds)
        return len(out_dds)

    def _cpu_full_job(hhex, load_fn, out_path):
        t0 = time.time()
        info, dds_bytes = load_fn()
        if info is None or dds_bytes is None:
            return None
        rgba = dxt.decode_dds_to_rgba(dds_bytes)
        if rgba is None:
            return None
        cat = classify_texture(rgba, info["format"], include_uncompressed=args.include_uncompressed)
        if cat == "skipped" or (cat in ("normal", "normal_ag") and args.skip_normals):
            return None
        is_n = (cat == "normal")
        is_nag = (cat == "normal_ag")
        out_rgba, tile_tag = _process_single_rgba(rgba, cat, hhex, args, None)
        out_rgba = _clamp_dimensions(out_rgba, args.max_size, is_normal=is_n, is_swizzled_normal=is_nag)
        if is_n:
            out_rgba = dxt.renormalize_normal_rgb(out_rgba)
        elif is_nag:
            out_rgba = dxt.renormalize_normal_ag(out_rgba)
        nbytes = _encode_and_save(out_path, out_rgba, info["format"], is_n, is_nag)
        iw, ih = info["width"], info["height"]
        ow, oh = out_rgba.shape[1], out_rgba.shape[0]
        sz_str = f"{iw}->{ow}" if (iw == ih and ow == oh) else f"{iw}x{ih}->{ow}x{oh}"
        return (nbytes, time.time() - t0, sz_str, info["format_name"], tile_tag, hhex)

    cpu_parallel = (args.mode != "spandrel")
    n_workers = max(2, min(8, os.cpu_count() or 2)) if cpu_parallel else 2
    pending = deque()
    max_pending = (n_workers * 2) if cpu_parallel else 3

    def _log_saved(dt_item, sz_str, fmt_name, tile_tag, hhex_item):
        elapsed = time.time() - t_start
        avg_saved = elapsed / saved
        todo_done = saved + skipped_cat
        if todo_est is not None:
            todo_rem = max(0, todo_est - todo_done)
            pct = (todo_done * 100.0) / max(1, todo_est)
            eta_str = _fmt_eta(todo_rem * (elapsed / max(1, todo_done)))
            prog_str = f"{todo_done}/{todo_est}/{total}" if existing_count > 0 else f"{todo_done}/{todo_est}"
            pct_str = f"{pct:5.1f}%"
        else:
            prog_str = f"{saved}"
            pct_str = "   -  "
            eta_str = "-"
        print(
            f"{prog_str:<{pw}}  {pct_str}  {dt_item:4.1f}s  {avg_saved:4.1f}/t  {eta_str:<7}  "
            f"{sz_str:<20}  {fmt_name:<4}  {tile_tag:<4}  {hhex_item}",
            flush=True,
        )

    def _finish_one():
        nonlocal saved, skipped_cat, total_bytes
        fut, meta = pending.popleft()
        if meta is None:
            res = fut.result()
            if res is None:
                skipped_cat += 1
                return
            nbytes, dt_item, sz_str, fmt_name, tile_tag, hhex_item = res
        else:
            nbytes = fut.result()
            dt_item, sz_str, fmt_name, tile_tag, hhex_item = meta
        saved += 1
        total_bytes += nbytes
        _log_saved(dt_item, sz_str, fmt_name, tile_tag, hhex_item)

    pool = ThreadPoolExecutor(max_workers=n_workers)
    try:
        for hhex, load_fn in items_iter:
            out_path = os.path.join(args.out, f"{hhex}.dds")
            if not args.overwrite and os.path.isfile(out_path):
                skipped_exist += 1
                continue

            # Drain any already-completed CPU tasks so output stays live
            while pending and pending[0][0].done():
                _finish_one()
            while len(pending) >= max_pending:
                _finish_one()

            if cpu_parallel:
                fut = pool.submit(_cpu_full_job, hhex, load_fn, out_path)
                pending.append((fut, None))
                continue

            t0 = time.time()
            info, dds_bytes = load_fn()
            if info is None or dds_bytes is None:
                skipped_cat += 1
                continue
            rgba = dxt.decode_dds_to_rgba(dds_bytes)
            if rgba is None:
                skipped_cat += 1
                continue
            cat = classify_texture(rgba, info["format"], include_uncompressed=args.include_uncompressed)
            if cat == "skipped" or (cat in ("normal", "normal_ag") and args.skip_normals):
                skipped_cat += 1
                continue

            is_n = (cat == "normal")
            is_nag = (cat == "normal_ag")
            out_rgba, tile_tag = _process_single_rgba(rgba, cat, hhex, args, spandrel_up)
            out_rgba = _clamp_dimensions(out_rgba, args.max_size, is_normal=is_n, is_swizzled_normal=is_nag)
            if is_n:
                out_rgba = dxt.renormalize_normal_rgb(out_rgba)
            elif is_nag:
                out_rgba = dxt.renormalize_normal_ag(out_rgba)

            dt_gpu = time.time() - t0
            iw, ih = info["width"], info["height"]
            ow, oh = out_rgba.shape[1], out_rgba.shape[0]
            sz_str = f"{iw}->{ow}" if (iw == ih and ow == oh) else f"{iw}x{ih}->{ow}x{oh}"
            fut = pool.submit(_encode_and_save, out_path, out_rgba, info["format"], is_n, is_nag)
            pending.append((fut, (dt_gpu, sz_str, info["format_name"], tile_tag, hhex)))

        while pending:
            _finish_one()
    except KeyboardInterrupt:
        # Cancel queued-but-not-started tasks; finish only in-flight writes so no .tmp files or lost GPU work remain
        remaining = deque()
        while pending:
            fut, meta = pending.popleft()
            if not fut.cancel():
                remaining.append((fut, meta))
        pending = remaining
        while pending:
            try:
                _finish_one()
            except Exception:
                break
        pool.shutdown(wait=True, cancel_futures=True)
        print(
            f"\n[run] paused cleanly by Ctrl+C after {_fmt_eta(time.time() - t_start)}: "
            f"saved {saved} new ({total_bytes / (1024 * 1024):.1f} MB), {skipped_exist} already existed, {skipped_cat} skipped. "
            f"Re-run the same command to resume!",
            flush=True,
        )
        return
    finally:
        pool.shutdown(wait=True)

    print(
        f"[run] DONE in {_fmt_eta(time.time() - t_start)}: saved {saved} new ({total_bytes / (1024 * 1024):.1f} MB), "
        f"{skipped_exist} already existed, {skipped_cat} skipped -> {args.out}",
        flush=True,
    )


def main():
    p = argparse.ArgumentParser(description="Universal texture pipeline for Split/Second (back-on-air).")
    sub = p.add_subparsers(dest="cmd", required=True)

    pda = sub.add_parser("dump-arks", help="Extract missing compressed .dds textures from all track .ark files into <game>/texture-dump/")
    pda.add_argument("--game", required=True, help="Path to Split/Second game folder (containing data/)")
    pda.add_argument("--dump-dir", help="Optional custom dump folder (default: <game>/texture-dump)")
    pda.add_argument("--min-size", type=int, default=64, help="Minimum width/height in pixels (default: 64)")
    pda.add_argument("--include-resident", action="store_true", help="Also scan data/resident.ark (cars, shared props, effects)")

    pr = sub.add_parser("run", help="One-step streaming mode: saves each .dds immediately (Ctrl+C safe, auto-resumes)")
    pr.add_argument("--game", help="Path to Split/Second folder (auto-sets --dump-dir and --out <game>/textures/<model>)")
    pr.add_argument("--ark", action="append", help="Path or glob to .ark file(s) (repeatable)")
    pr.add_argument("--dump-dir", help="Path to runtime texture-dump/ folder (default: <game>/texture-dump)")
    pr.add_argument("--out", help="Output folder (default: <game>/textures/<model-name>)")
    pr.add_argument("--mode", choices=["spandrel", "detail", "passthrough"], default=None, help="Auto: spandrel if --model is set, else detail")
    pr.add_argument("--model", help="Path to .pth/.pt/.safetensors upscaler model (for --mode spandrel)")
    pr.add_argument("--scale", type=int, default=None, choices=[1, 2, 4], help="Final upscale factor (default: from model preset)")
    pr.add_argument("--max-size", type=int, default=4096, help="Max width/height in pixels (default: 4096)")
    pr.add_argument("--min-size", type=int, default=64, help="Minimum input width/height to process (default: 64)")
    pr.add_argument("--tile-size", type=int, default=512, help="Tile size for --mode spandrel (default: 512)")
    pr.add_argument("--no-fp16", action="store_true", help="Disable FP16 for --mode spandrel")
    pr.add_argument("--preserve-detail", type=float, default=None, help="Detail preservation (default: from model preset)")
    pr.add_argument("--match-luma", type=float, default=None, help="Brightness/color lock (default: from model preset)")
    pr.add_argument("--detail-strength", type=float, default=0.35, help="Micro-detail intensity for --mode detail")
    pr.add_argument("--only-hashes", help="Optional comma-separated list or file of 16-hex hashes")
    pr.add_argument("--skip-normals", action="store_true", help="Do not process normal maps")
    pr.add_argument("--include-uncompressed", action="store_true", help="Also process uncompressed A8R8G8B8 textures (default: DXT only)")
    pr.add_argument("--overwrite", action="store_true", help="Re-process even if <out>/<hash>.dds already exists")

    pe = sub.add_parser("extract", help="Extract & classify textures from .ark archives and/or texture-dump/")
    pe.add_argument("--ark", action="append", help="Path or glob to .ark file(s) (repeatable)")
    pe.add_argument("--dump-dir", help="Path to runtime texture-dump/ folder from texture_dump = on")
    pe.add_argument("--work", required=True, help="Working directory for manifest.json and categorized PNGs")
    pe.add_argument("--min-size", type=int, default=64, help="Minimum texture width/height to extract (default: 64)")

    pp = sub.add_parser("process", help="Process extracted textures (detail / spandrel / passthrough)")
    pp.add_argument("--work", required=True, help="Working directory created by `extract`")
    pp.add_argument("--mode", choices=["detail", "spandrel", "passthrough"], default="detail")
    pp.add_argument("--scale", type=int, default=None, choices=[1, 2, 4], help="Final upscale factor (default: from model preset, usually 2)")
    pp.add_argument("--model", help="Path to .pth/.pt/.safetensors upscaler model (for --mode spandrel)")
    pp.add_argument("--tile-size", type=int, default=512, help="Tile size for --mode spandrel (default: 512)")
    pp.add_argument("--no-fp16", action="store_true", help="Disable FP16 for --mode spandrel (use if a model produces NaNs)")
    pp.add_argument("--preserve-detail", type=float, default=None, help="Recover fine grain where neural net over-smoothed (default: from model preset)")
    pp.add_argument("--match-luma", type=float, default=None, help="Preserve original low-frequency brightness (default: from model preset)")
    pp.add_argument("--only-hashes", help="Optional comma-separated list or file of 16-hex hashes to process (fast A/B subset)")
    pp.add_argument("--detail-strength", type=float, default=0.35, help="Micro-detail intensity for detail mode (0..1)")
    pp.add_argument("--skip-normals", action="store_true", help="Do not process normal maps")
    pp.add_argument("--skip-existing", action="store_true", help="Skip textures that already exist in work/processed/")

    pk = sub.add_parser("pack", help="Encode processed/custom PNGs into mipmapped .dds files for dinput8.dll")
    pk.add_argument("--work", required=True, help="Working directory created by `extract`")
    pk.add_argument("--custom-dir", help="Optional folder of custom re-rendered <hash16>.png files (overrides processed/)")
    pk.add_argument("--only-hashes", help="Optional comma-separated list or file of 16-hex hashes to pack")
    pk.add_argument("--skip-existing", action="store_true", help="Skip .dds files that already exist in --out")
    pk.add_argument("--out", required=True, help="Output folder (e.g. <game>/textures/airport)")
    pk.add_argument("--max-size", type=int, default=4096, help="Max width/height in pixels (default: 4096)")

    args = p.parse_args()
    if args.cmd == "dump-arks":
        cmd_dump_arks(args)
    elif args.cmd == "run":
        cmd_run(args)
    elif args.cmd == "extract":
        cmd_extract(args)
    elif args.cmd == "process":
        cmd_process(args)
    elif args.cmd == "pack":
        cmd_pack(args)


if __name__ == "__main__":
    main()
