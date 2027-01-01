#!/usr/bin/env python3
"""dxt_codec.py - DDS header parser/writer, FNV-1a mip0 hash, and fast NumPy DXT1/DXT5 encoder.

Produces hashes byte-for-byte identical to src/texoverride_core.h::HashMip0.
"""
import io
import struct
import numpy as np
from PIL import Image

FMT_A8R8G8B8 = 21
FMT_X8R8G8B8 = 22
FMT_A8       = 28
FMT_A8B8G8R8 = 32
FMT_X8B8G8R8 = 33
FMT_L8       = 50
FMT_DXT1     = 0x31545844  # 'DXT1'
FMT_DXT2     = 0x32545844  # 'DXT2'
FMT_DXT3     = 0x33545844  # 'DXT3'
FMT_DXT4     = 0x34545844  # 'DXT4'
FMT_DXT5     = 0x35545844  # 'DXT5'

FMT_NAMES = {
    FMT_DXT1: "DXT1",
    FMT_DXT2: "DXT2",
    FMT_DXT3: "DXT3",
    FMT_DXT4: "DXT4",
    FMT_DXT5: "DXT5",
    FMT_A8R8G8B8: "A8R8G8B8",
    FMT_X8R8G8B8: "X8R8G8B8",
    FMT_A8B8G8R8: "A8B8G8R8",
    FMT_X8B8G8R8: "X8B8G8R8",
    FMT_L8: "L8",
    FMT_A8: "A8",
}

COMPRESSED_FMTS = {FMT_DXT1, FMT_DXT2, FMT_DXT3, FMT_DXT4, FMT_DXT5}


def surface_layout(w, h, fmt):
    """Returns (row_bytes, rows, compressed) matching texoverride::ComputeLayout."""
    if w <= 0 or h <= 0 or w > 16384 or h > 16384:
        return (0, 0, False)
    if fmt == FMT_DXT1:
        return (((w + 3) // 4) * 8, (h + 3) // 4, True)
    if fmt in (FMT_DXT2, FMT_DXT3, FMT_DXT4, FMT_DXT5):
        return (((w + 3) // 4) * 16, (h + 3) // 4, True)
    if fmt in (FMT_A8R8G8B8, FMT_X8R8G8B8, FMT_A8B8G8R8, FMT_X8B8G8R8):
        return (w * 4, h, False)
    if fmt in (FMT_A8, FMT_L8):
        return (w, h, False)
    return (0, 0, False)


def hash_mip0(w, h, fmt, mip0_bytes):
    """Exact 64-bit FNV-1a matching src/texoverride_core.h::HashMip0."""
    row_bytes, rows, _ = surface_layout(w, h, fmt)
    need = row_bytes * rows
    if need == 0 or len(mip0_bytes) < need:
        return 0
    prefix = struct.pack("<3I", w, h, fmt)
    hv = 14695981039346656037
    mask = 0xFFFFFFFFFFFFFFFF
    prime = 1099511628211
    for b in prefix:
        hv = ((hv ^ b) * prime) & mask
    for b in memoryview(mip0_bytes)[:need]:
        hv = ((hv ^ b) * prime) & mask
    return hv


def parse_dds_header(data):
    """Parses a 128-byte DDS header. Returns dict or None if unsupported/invalid."""
    if len(data) < 128 or data[:4] != b"DDS ":
        return None
    if struct.unpack_from("<I", data, 4)[0] != 124:
        return None
    flags = struct.unpack_from("<I", data, 8)[0]
    h, w = struct.unpack_from("<II", data, 12)
    mips = (struct.unpack_from("<I", data, 28)[0] or 1) if (flags & 0x20000) else 1
    caps2 = struct.unpack_from("<I", data, 112)[0]
    if caps2 & 0x200200:  # cubemap or volume
        return None
    pf_size, pf_flags, pf_fourcc, pf_bpp, pf_r, pf_g, pf_b, pf_a = struct.unpack_from("<8I", data, 76)
    if pf_size != 32:
        return None

    fmt = 0
    if pf_flags & 0x4:  # DDPF_FOURCC
        if pf_fourcc in COMPRESSED_FMTS:
            fmt = pf_fourcc
        else:
            return None
    elif pf_flags & 0x40:  # DDPF_RGB
        if pf_bpp != 32:
            return None
        if pf_r == 0x00FF0000 and pf_g == 0x0000FF00 and pf_b == 0x000000FF:
            fmt = FMT_A8R8G8B8 if ((pf_flags & 1) and pf_a == 0xFF000000) else FMT_X8R8G8B8
        elif pf_r == 0x000000FF and pf_g == 0x0000FF00 and pf_b == 0x00FF0000:
            fmt = FMT_A8B8G8R8 if ((pf_flags & 1) and pf_a == 0xFF000000) else FMT_X8B8G8R8
        else:
            return None
    elif (pf_flags & 0x20000) and pf_bpp == 8:
        fmt = FMT_L8
    elif (pf_flags & 0x2) and pf_bpp == 8:
        fmt = FMT_A8
    else:
        return None

    row_bytes, rows, compressed = surface_layout(w, h, fmt)
    mip0_size = row_bytes * rows
    if mip0_size == 0 or 128 + mip0_size > len(data):
        return None

    return {
        "width": w,
        "height": h,
        "mips": mips,
        "format": fmt,
        "format_name": FMT_NAMES.get(fmt, "UNK"),
        "compressed": compressed,
        "mip0_offset": 128,
        "mip0_size": mip0_size,
    }


def build_dds_header(w, h, levels, fmt):
    """Builds a 128-byte DDS header matching texoverride::BuildDdsHeader."""
    row_bytes, rows, compressed = surface_layout(w, h, fmt)
    if row_bytes == 0:
        raise ValueError(f"Unsupported format {fmt} or size {w}x{h}")
    levels = max(1, levels)
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    struct.pack_into("<I", hdr, 4, 124)
    flags = 0x1 | 0x2 | 0x4 | 0x1000
    flags |= 0x80000 if compressed else 0x8
    if levels > 1:
        flags |= 0x20000
    struct.pack_into("<I", hdr, 8, flags)
    struct.pack_into("<I", hdr, 12, h)
    struct.pack_into("<I", hdr, 16, w)
    struct.pack_into("<I", hdr, 20, row_bytes * rows if compressed else row_bytes)
    struct.pack_into("<I", hdr, 28, levels)

    struct.pack_into("<I", hdr, 76, 32)
    if compressed:
        struct.pack_into("<II", hdr, 80, 0x4, fmt)
    elif fmt in (FMT_A8R8G8B8, FMT_X8R8G8B8):
        struct.pack_into("<I", hdr, 80, 0x41 if fmt == FMT_A8R8G8B8 else 0x40)
        struct.pack_into("<5I", hdr, 88, 32, 0x00FF0000, 0x0000FF00, 0x000000FF,
                         0xFF000000 if fmt == FMT_A8R8G8B8 else 0)
    elif fmt in (FMT_A8B8G8R8, FMT_X8B8G8R8):
        struct.pack_into("<I", hdr, 80, 0x41 if fmt == FMT_A8B8G8R8 else 0x40)
        struct.pack_into("<5I", hdr, 88, 32, 0x000000FF, 0x0000FF00, 0x00FF0000,
                         0xFF000000 if fmt == FMT_A8B8G8R8 else 0)
    elif fmt == FMT_L8:
        struct.pack_into("<I", hdr, 80, 0x20000)
        struct.pack_into("<2I", hdr, 88, 8, 0xFF)
    elif fmt == FMT_A8:
        struct.pack_into("<I", hdr, 80, 0x2)
        struct.pack_into("<I", hdr, 88, 8)
        struct.pack_into("<I", hdr, 104, 0xFF)
    else:
        raise ValueError(f"Unsupported format {fmt}")

    caps = 0x1000 | (0x400008 if levels > 1 else 0)
    struct.pack_into("<I", hdr, 108, caps)
    return bytes(hdr)


def decode_dds_to_rgba(data):
    """Decodes mip 0 of a DDS buffer into a (H, W, 4) uint8 RGBA NumPy array."""
    info = parse_dds_header(data)
    if info is None:
        return None
    w, h, fmt = info["width"], info["height"], info["format"]
    mip0 = data[128:128 + info["mip0_size"]]

    if fmt in COMPRESSED_FMTS:
        # Pillow natively decodes DXT1, DXT3, DXT5. DXT2 == DXT3 and DXT4 == DXT5 block layout.
        buf = bytearray(build_dds_header(w, h, 1, fmt))
        if fmt == FMT_DXT4:
            buf[84:88] = b"DXT5"
        elif fmt == FMT_DXT2:
            buf[84:88] = b"DXT3"
        buf.extend(mip0)
        im = Image.open(io.BytesIO(buf)).convert("RGBA")
        return np.asarray(im, dtype=np.uint8)

    if fmt in (FMT_A8R8G8B8, FMT_X8R8G8B8):
        arr = np.frombuffer(mip0, dtype=np.uint8).reshape((h, w, 4))
        rgba = np.empty_like(arr)
        rgba[..., 0] = arr[..., 2]  # R
        rgba[..., 1] = arr[..., 1]  # G
        rgba[..., 2] = arr[..., 0]  # B
        rgba[..., 3] = arr[..., 3] if fmt == FMT_A8R8G8B8 else 255
        return rgba

    if fmt in (FMT_A8B8G8R8, FMT_X8B8G8R8):
        arr = np.frombuffer(mip0, dtype=np.uint8).reshape((h, w, 4)).copy()
        if fmt == FMT_X8B8G8R8:
            arr[..., 3] = 255
        return arr

    if fmt == FMT_L8:
        g = np.frombuffer(mip0, dtype=np.uint8).reshape((h, w))
        rgba = np.empty((h, w, 4), dtype=np.uint8)
        rgba[..., 0] = g
        rgba[..., 1] = g
        rgba[..., 2] = g
        rgba[..., 3] = 255
        return rgba

    if fmt == FMT_A8:
        a = np.frombuffer(mip0, dtype=np.uint8).reshape((h, w))
        rgba = np.full((h, w, 4), 255, dtype=np.uint8)
        rgba[..., 3] = a
        return rgba

    return None


def _pad_to_4(arr):
    h, w = arr.shape[:2]
    ph = (4 - (h % 4)) % 4
    pw = (4 - (w % 4)) % 4
    if ph or pw:
        arr = np.pad(arr, ((0, ph), (0, pw), (0, 0)), mode="edge")
    return arr


def _rgb_to_565(rgb):
    r = (rgb[..., 0].astype(np.uint16) >> 3) & 0x1F
    g = (rgb[..., 1].astype(np.uint16) >> 2) & 0x3F
    b = (rgb[..., 2].astype(np.uint16) >> 3) & 0x1F
    return (r << 11) | (g << 5) | b


def _565_to_rgb(c):
    r = ((c >> 11) & 0x1F).astype(np.float32)
    g = ((c >> 5) & 0x3F).astype(np.float32)
    b = (c & 0x1F).astype(np.float32)
    r = r * (255.0 / 31.0)
    g = g * (255.0 / 63.0)
    b = b * (255.0 / 31.0)
    return np.stack([r, g, b], axis=-1)


def _pca_endpoints(bf, mask=None):
    """Finds principal-axis endpoints (max_c, min_c) per 4x4 block in vectorized NumPy.

    Unlike per-channel min/max bounding boxes (which turn Red<->Blue borders into Black<->Pink!),
    PCA projection picks the real Red and Blue pixels as DXT1 endpoints.
    """
    n = bf.shape[0]
    if mask is not None:
        w = mask.astype(np.float32)  # (N, 16)
        wsum = np.maximum(w.sum(axis=1, keepdims=True), 1.0)
        mean = (bf * w[:, :, None]).sum(axis=1, keepdims=True) / wsum[:, :, None]
        x = (bf - mean) * w[:, :, None]
    else:
        mean = bf.mean(axis=1, keepdims=True)
        x = bf - mean

    # 3x3 covariance matrix per block: (N, 3, 3)
    cov = np.einsum("nij,nik->njk", x, x)
    # Initialize eigenvector with the column of largest diagonal variance (robust against zero axes)
    diag = np.stack([cov[:, 0, 0], cov[:, 1, 1], cov[:, 2, 2]], axis=1)
    best_col = np.argmax(diag, axis=1)
    v = cov[np.arange(n), :, best_col]
    # 3 power-iteration steps converge tightly to the principal color axis
    for _ in range(3):
        norm = np.sqrt(np.sum(v * v, axis=1, keepdims=True))
        v = np.where(norm > 1e-6, v / np.maximum(norm, 1e-6), np.array([1.0, 1.0, 1.0], dtype=np.float32))
        v = np.einsum("nij,nj->ni", cov, v)

    proj = np.einsum("nij,nj->ni", x, v)  # (N, 16)
    if mask is not None:
        proj_hi = np.where(mask, proj, -1e30)
        proj_lo = np.where(mask, proj, 1e30)
        idx_hi = np.argmax(proj_hi, axis=1)
        idx_lo = np.argmin(proj_lo, axis=1)
        any_op = mask.any(axis=1)
        hi_c = np.where(any_op[:, None], bf[np.arange(n), idx_hi], 0.0)
        lo_c = np.where(any_op[:, None], bf[np.arange(n), idx_lo], 0.0)
    else:
        idx_hi = np.argmax(proj, axis=1)
        idx_lo = np.argmin(proj, axis=1)
        hi_c = bf[np.arange(n), idx_hi]
        lo_c = bf[np.arange(n), idx_lo]
    return np.clip(hi_c + 0.5, 0, 255).astype(np.uint8), np.clip(lo_c + 0.5, 0, 255).astype(np.uint8)


def _encode_dxt1_chunk(blocks, alpha, allow_alpha):
    """Encodes a chunk of (M, 16, 3) uint8 RGB blocks and (M, 16) uint8 alpha into (M, 8) uint8 BC1."""
    n = blocks.shape[0]
    # Identify blocks that need 1-bit transparent mode (any pixel with alpha < 128)
    has_trans = (alpha < 128).any(axis=1) if allow_alpha else np.zeros(n, dtype=bool)
    bf = blocks.astype(np.float32)
    opaque_mask = (alpha >= 128)  # (N, 16)

    max_c, min_c = _pca_endpoints(bf, mask=opaque_mask if np.any(has_trans) else None)

    c_hi = _rgb_to_565(max_c)
    c_lo = _rgb_to_565(min_c)
    hi = np.maximum(c_hi, c_lo)
    lo = np.minimum(c_hi, c_lo)

    # Opaque blocks: c0 >= c1 (4-color mode). Transparent blocks: c0 <= c1 (3-color + transparent idx 3).
    c0_f = np.where(has_trans, lo, hi)
    c1_f = np.where(has_trans, hi, lo)

    p0 = _565_to_rgb(c0_f)
    p1 = _565_to_rgb(c1_f)
    p2_op = (2.0 * p0 + p1) * (1.0 / 3.0)
    p3_op = (p0 + 2.0 * p1) * (1.0 / 3.0)
    p2_tr = 0.5 * (p0 + p1)

    p2 = np.where(has_trans[:, None], p2_tr, p2_op)
    p3 = p3_op  # unused for transparent blocks (index 3 is reserved for alpha < 128)
    pal = np.stack([p0, p1, p2, p3], axis=1)  # (N, 4, 3)

    diff = bf[:, :, None, :] - pal[:, None, :, :]
    dist = diff[..., 0] ** 2 * 3.0 + diff[..., 1] ** 2 * 6.0 + diff[..., 2] ** 2
    # For transparent blocks, prevent opaque pixels from picking index 3
    if np.any(has_trans):
        dist[has_trans, :, 3] = 1e30
    idx = np.argmin(dist, axis=2).astype(np.uint32)
    eq_op = (~has_trans) & (c0_f == c1_f)
    idx[eq_op] = 0
    if np.any(has_trans):
        trans_px = has_trans[:, None] & (~opaque_mask)
        idx[trans_px] = 3

    shifts = (np.arange(16, dtype=np.uint32) * 2)[None, :]
    bits = np.bitwise_or.reduce(idx << shifts, axis=1)

    out = np.empty((n, 8), dtype=np.uint8)
    out[:, 0] = c0_f & 0xFF
    out[:, 1] = (c0_f >> 8) & 0xFF
    out[:, 2] = c1_f & 0xFF
    out[:, 3] = (c1_f >> 8) & 0xFF
    out[:, 4] = bits & 0xFF
    out[:, 5] = (bits >> 8) & 0xFF
    out[:, 6] = (bits >> 16) & 0xFF
    out[:, 7] = (bits >> 24) & 0xFF
    return out


def encode_dxt1_blocks(rgba, allow_alpha=True):
    """Fast vectorized BC1 (DXT1) encoder with PCA color endpoints and 1-bit punch-through alpha."""
    arr = _pad_to_4(rgba)
    h, w = arr.shape[:2]
    bh, bw = h // 4, w // 4
    # (N, 16, 4)
    blocks4 = arr.reshape(bh, 4, bw, 4, 4).transpose(0, 2, 1, 3, 4).reshape(-1, 16, 4)
    n = blocks4.shape[0]
    chunk = 65536  # ~80 MB peak temp RAM per thread (1024x1024) instead of ~1.3 GB on 4096x4096
    if n <= chunk:
        return _encode_dxt1_chunk(blocks4[..., :3], blocks4[..., 3], allow_alpha).tobytes()
    out = np.empty((n, 8), dtype=np.uint8)
    for i in range(0, n, chunk):
        j = min(i + chunk, n)
        out[i:j] = _encode_dxt1_chunk(blocks4[i:j, ..., :3], blocks4[i:j, ..., 3], allow_alpha)
    return out.tobytes()


def encode_dxt5_blocks(rgba):
    """Fast vectorized BC3 (DXT5 / DXT4) encoder: 8-byte interpolated alpha + 8-byte DXT1 color."""
    arr = _pad_to_4(rgba)
    h, w = arr.shape[:2]
    bh, bw = h // 4, w // 4
    ablocks = arr[..., 3].reshape(bh, 4, bw, 4).transpose(0, 2, 1, 3).reshape(-1, 16)
    n = ablocks.shape[0]

    a0 = ablocks.max(axis=1).astype(np.uint16)
    a1 = ablocks.min(axis=1).astype(np.uint16)
    # Force 8-alpha mode (a0 > a1) when possible
    same = (a0 == a1)

    # Build 8-entry alpha palette: [a0, a1, (6a0+a1)/7, (5a0+2a1)/7, ..., (a0+6a1)/7]
    a0f = a0.astype(np.float32)[:, None]
    a1f = a1.astype(np.float32)[:, None]
    pal = np.concatenate([
        a0f,
        a1f,
        (6.0 * a0f + 1.0 * a1f) / 7.0,
        (5.0 * a0f + 2.0 * a1f) / 7.0,
        (4.0 * a0f + 3.0 * a1f) / 7.0,
        (3.0 * a0f + 4.0 * a1f) / 7.0,
        (2.0 * a0f + 5.0 * a1f) / 7.0,
        (1.0 * a0f + 6.0 * a1f) / 7.0,
    ], axis=1)  # (N, 8)

    af = ablocks.astype(np.float32)
    dist = np.abs(af[:, :, None] - pal[:, None, :])
    idx = np.argmin(dist, axis=2).astype(np.uint64)  # (N, 16), values 0..7
    idx[same] = 0

    shifts = (np.arange(16, dtype=np.uint64) * 3)[None, :]
    bits = np.bitwise_or.reduce(idx << shifts, axis=1)

    aout = np.empty((n, 8), dtype=np.uint8)
    aout[:, 0] = a0.astype(np.uint8)
    aout[:, 1] = a1.astype(np.uint8)
    for i in range(6):
        aout[:, 2 + i] = ((bits >> np.uint64(i * 8)) & np.uint64(0xFF)).astype(np.uint8)

    cout = np.frombuffer(encode_dxt1_blocks(rgba, allow_alpha=False), dtype=np.uint8).reshape(n, 8)
    combined = np.concatenate([aout, cout], axis=1)
    return combined.tobytes()


def encode_surface(rgba, fmt):
    """Encodes a single (H, W, 4) uint8 RGBA image into the requested D3DFORMAT bytes."""
    if fmt == FMT_DXT1:
        return encode_dxt1_blocks(rgba)
    if fmt in (FMT_DXT4, FMT_DXT5):
        return encode_dxt5_blocks(rgba)
    if fmt in (FMT_A8R8G8B8, FMT_X8R8G8B8):
        bgra = np.empty_like(rgba)
        bgra[..., 0] = rgba[..., 2]
        bgra[..., 1] = rgba[..., 1]
        bgra[..., 2] = rgba[..., 0]
        bgra[..., 3] = rgba[..., 3] if fmt == FMT_A8R8G8B8 else 255
        return bgra.tobytes()
    if fmt in (FMT_A8B8G8R8, FMT_X8B8G8R8):
        out = rgba.copy()
        if fmt == FMT_X8B8G8R8:
            out[..., 3] = 255
        return out.tobytes()
    if fmt == FMT_L8:
        lum = (0.299 * rgba[..., 0] + 0.587 * rgba[..., 1] + 0.114 * rgba[..., 2]).clip(0, 255).astype(np.uint8)
        return lum.tobytes()
    if fmt == FMT_A8:
        return rgba[..., 3].tobytes()
    # Fallback DXT3/DXT2 -> encode as DXT5 (caller should set header format to FMT_DXT5)
    return encode_dxt5_blocks(rgba)


def renormalize_normal_rgb(rgba):
    """Renormalizes tangent-space normal vectors in RGB channels to unit length."""
    out = rgba.copy()
    v = (out[..., :3].astype(np.float32) / 127.5) - 1.0
    v[..., 2] = np.maximum(v[..., 2], 0.05)  # keep Z pointing outward
    length = np.sqrt(np.sum(v * v, axis=-1, keepdims=True))
    v /= np.maximum(length, 1e-5)
    out[..., :3] = np.clip((v * 0.5 + 0.5) * 255.0 + 0.5, 0, 255).astype(np.uint8)
    return out


def renormalize_normal_ag(rgba):
    """Renormalizes swizzled DXT5nm / DXT4 normal maps (X in Alpha, Y in Green)."""
    out = rgba.copy()
    nx = (out[..., 3].astype(np.float32) / 127.5) - 1.0
    ny = (out[..., 1].astype(np.float32) / 127.5) - 1.0
    mag2 = nx * nx + ny * ny
    over = mag2 > 0.99
    if np.any(over):
        scale = np.sqrt(0.99 / np.maximum(mag2, 1e-5))
        nx = np.where(over, nx * scale, nx)
        ny = np.where(over, ny * scale, ny)
    out[..., 3] = np.clip((nx * 0.5 + 0.5) * 255.0 + 0.5, 0, 255).astype(np.uint8)
    out[..., 1] = np.clip((ny * 0.5 + 0.5) * 255.0 + 0.5, 0, 255).astype(np.uint8)
    return out


_SRGB_TO_LIN = ((np.arange(256, dtype=np.float32) / 255.0) ** 2.2)


def _downsample_2x_linear_rgb(rgb_u8):
    """Gamma-correct (sRGB -> Linear -> 2x2 box -> sRGB) mipmap downsample; prevents darkening at distance."""
    h, w, _ = rgb_u8.shape
    nw, nh = max(1, w // 2), max(1, h // 2)
    lin = _SRGB_TO_LIN[rgb_u8]
    if w >= 2 and h >= 2 and (w % 2 == 0) and (h % 2 == 0):
        lin_ds = lin.reshape(nh, 2, nw, 2, 3).mean(axis=(1, 3))
    else:
        # Fallback for odd/1px dimensions
        ch = []
        for c in range(3):
            im = Image.fromarray(lin[..., c], mode="F").resize((nw, nh), Image.Resampling.BILINEAR)
            ch.append(np.asarray(im, dtype=np.float32))
        lin_ds = np.stack(ch, axis=-1)
    srgb = np.power(np.clip(lin_ds, 0.0, 1.0), 1.0 / 2.2) * 255.0
    return np.clip(srgb + 0.5, 0, 255).astype(np.uint8)


def _downsample_2x_alpha(a_u8):
    h, w = a_u8.shape
    nw, nh = max(1, w // 2), max(1, h // 2)
    if w >= 2 and h >= 2 and (w % 2 == 0) and (h % 2 == 0):
        ds = a_u8.astype(np.float32).reshape(nh, 2, nw, 2).mean(axis=(1, 3))
        return np.clip(ds + 0.5, 0, 255).astype(np.uint8)
    return np.asarray(Image.fromarray(a_u8, mode="L").resize((nw, nh), Image.Resampling.BILINEAR), dtype=np.uint8)


def _cutout_alpha_cap(a_u8):
    """Returns max mip alpha scale cap for cutout textures, or 0.0 for non-cutout (e.g. specular-in-alpha).

    * Thin wire meshes (0.04 <= cov < 0.25): gentle 2.2x cap (stays visible at mid-range, still fades far away).
    * Dense fences & foliage (cov >= 0.25): gentle 1.6x cap (stays crisp at distance without harsh LOD pop).
    """
    frac_zero = float(np.mean(a_u8 < 32))
    frac_one = float(np.mean(a_u8 > 224))
    frac_mid = 1.0 - frac_zero - frac_one
    cov = float(np.mean(a_u8 >= 128))
    if frac_zero <= 0.10 or frac_one <= 0.02 or frac_mid >= 0.62:
        return 0.0
    if cov >= 0.25:
        return 1.60
    if cov >= 0.04:
        return 2.20
    return 0.0


def _match_alpha_coverage(a_u8, target_cov, max_scale=1.60, ref=128.0):
    """Gently preserves mip alpha coverage up to max_scale for fences/meshes without harsh LOD pop."""
    af = a_u8.astype(np.float32)
    cur_cov = float(np.mean(af >= ref))
    if abs(cur_cov - target_cov) < 0.02 or af.max() < 1.0:
        return a_u8
    lo, hi = 0.75, max_scale
    best_s = 1.0
    for _ in range(10):
        mid = 0.5 * (lo + hi)
        cov = float(np.mean(af * mid >= ref))
        best_s = mid
        if cov < target_cov:
            lo = mid
        else:
            hi = mid
    return np.clip(af * best_s + 0.5, 0, 255).astype(np.uint8)


def resize_rgba_independent(rgba, nw, nh, filt):
    """Resizes RGB and Alpha independently so Pillow never premultiplies RGB by alpha (critical for DXT4 specular-in-alpha!)."""
    rgb = np.asarray(Image.fromarray(rgba[..., :3], mode="RGB").resize((nw, nh), filt), dtype=np.uint8)
    a = np.asarray(Image.fromarray(rgba[..., 3], mode="L").resize((nw, nh), filt), dtype=np.uint8)
    out = np.empty((nh, nw, 4), dtype=np.uint8)
    out[..., :3] = rgb
    out[..., 3] = a
    return out


def build_dds_with_mips(rgba, fmt, is_normal=False, is_swizzled_normal=False):
    """Generates full mipmap chain (gamma-correct sRGB + alpha coverage preservation for cutouts) and returns DDS bytes."""
    if fmt in (FMT_DXT2, FMT_DXT3):
        fmt = FMT_DXT5
    h, w = rgba.shape[:2]
    alpha_cap = 0.0 if (is_normal or is_swizzled_normal) else _cutout_alpha_cap(rgba[..., 3])
    target_cov = float(np.mean(rgba[..., 3] >= 128)) if alpha_cap > 0.0 else 0.0

    mips = []
    cur = rgba
    mw, mh = w, h
    while True:
        mips.append(cur)
        if mw == 1 and mh == 1:
            break
        nw, nh = max(1, mw // 2), max(1, mh // 2)
        if is_normal or is_swizzled_normal:
            cur = resize_rgba_independent(cur, nw, nh, Image.Resampling.BILINEAR)
            cur = renormalize_normal_rgb(cur) if is_normal else renormalize_normal_ag(cur)
        else:
            rgb_ds = _downsample_2x_linear_rgb(cur[..., :3])
            a_ds = _downsample_2x_alpha(cur[..., 3])
            if alpha_cap > 0.0 and min(nw, nh) >= 4:
                a_ds = _match_alpha_coverage(a_ds, target_cov, max_scale=alpha_cap)
            nxt = np.empty((nh, nw, 4), dtype=np.uint8)
            nxt[..., :3] = rgb_ds
            nxt[..., 3] = a_ds
            cur = nxt
        mw, mh = nw, nh

    hdr = build_dds_header(w, h, len(mips), fmt)
    chunks = [hdr]
    for m in mips:
        chunks.append(encode_surface(m, fmt))
    return b"".join(chunks)
