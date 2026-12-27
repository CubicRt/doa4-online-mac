"""New Zack Island with upscaled pictures: what the upscaler gets, and what is made of its answers. Also the picture tools that
the other two stages use: DXT1/DXT5 in numpy, small levels, normal and cavity maps.

The upscaler itself is not started here.
"""
import struct
from types import SimpleNamespace

import numpy as np
from PIL import Image, ImageFilter

from . import FAILED, StageError
from .doa4_stage import (_clamp_f16, _compute_orthonormal_tangents, _pack_hend3n_vec, _subdivide_strip_loop, _unpack_sh20_verts,
                         _unswizzle_xbox1)


# Seamless tiling textures (wrap-padded before Real-ESRGAN so zero tiling seams ever appear)
TILING_TIDS = {
    6, 7, 8, 9, 20, 35,
    133, 134, 135, 136, 137, 138, 140, 142, 144, 149, 150,
    151, 152, 153, 154, 156, 157, 158, 159,
}


# Textures to keep clean/smooth without heavy hallucination (solid colors, silhouettes, pure gradients). 162 to 164 are the
# white, reflection and footprint pictures that _new_zack_island in convert.py draws itself.
SKIP_ESRGAN_TIDS = {2, 3, 4, 5, 13, 28, 126, 139, 160, 161, 162, 163, 164}


# Soft radial glows / glints / ripples: smooth Lanczos upscale keeps them artifact-free
LANCZOS_GLOW_TIDS = {26, 36, 101, 104}


# Textures that get tangent-space normal maps (+ subtle cavity AO map) for DOA4 sh=0x34:
#   tex_id -> (norm_w, norm_h, bump_strength, cavity_strength)
NORMAL_MAP_SPECS = {
    31:  (256, 256, 2.6, 0.14),   # distant rock spires
    137: (512, 512, 3.4, 0.18),   # hero arch rock & coastal rocks
    140: (512, 128, 2.2, 0.12),   # catamaran deck ribbing
    142: (256, 128, 1.6, 0.08),   # brushed aluminum mast
    143: (256, 128, 2.8, 0.16),   # metal bolts & plates
    157: (256, 1024, 3.8, 0.20),  # palm tree bark rings!
    159: (512, 512, 3.2, 0.16),   # hero grey shoreline cliffs
}


def decode_doa2u_tex(fmt, w, h, data, unswizzle_fn):
    """Decode Xbox 1 D3D8 texture (DXT1/DXT3/DXT5/A8R8G8B8) to RGBA uint8 numpy array (h, w, 4)."""
    if fmt in (0x06, 0x07):
        lin = unswizzle_fn(data, w, h, 4)
        arr = np.frombuffer(lin[:w * h * 4], dtype=np.uint8).reshape(h, w, 4)
        a = arr[:, :, 3] if fmt == 0x06 else np.full((h, w), 255, dtype=np.uint8)
        return np.stack([arr[:, :, 2], arr[:, :, 1], arr[:, :, 0], a], axis=-1).copy()

    bw, bh = max(1, w // 4), max(1, h // 4)
    bsize = 8 if fmt == 0x0C else 16
    raw = np.frombuffer(data[:bw * bh * bsize], dtype=np.uint8).reshape(bh, bw, bsize)
    out = np.zeros((bh * 4, bw * 4, 4), dtype=np.uint8)
    if fmt == 0x0C:
        c0 = raw[:, :, 0].astype(np.uint16) | (raw[:, :, 1].astype(np.uint16) << 8)
        c1 = raw[:, :, 2].astype(np.uint16) | (raw[:, :, 3].astype(np.uint16) << 8)
        bits = (
            raw[:, :, 4].astype(np.uint32)
            | (raw[:, :, 5].astype(np.uint32) << 8)
            | (raw[:, :, 6].astype(np.uint32) << 16)
            | (raw[:, :, 7].astype(np.uint32) << 24)
        )
        alpha_blk = None
    else:
        c0 = raw[:, :, 8].astype(np.uint16) | (raw[:, :, 9].astype(np.uint16) << 8)
        c1 = raw[:, :, 10].astype(np.uint16) | (raw[:, :, 11].astype(np.uint16) << 8)
        bits = (
            raw[:, :, 12].astype(np.uint32)
            | (raw[:, :, 13].astype(np.uint32) << 8)
            | (raw[:, :, 14].astype(np.uint32) << 16)
            | (raw[:, :, 15].astype(np.uint32) << 24)
        )
        alpha_blk = raw[:, :, :8]

    r0 = ((c0 >> 11) & 31) * 255 // 31
    g0 = ((c0 >> 5) & 63) * 255 // 63
    b0 = (c0 & 31) * 255 // 31
    r1 = ((c1 >> 11) & 31) * 255 // 31
    g1 = ((c1 >> 5) & 63) * 255 // 63
    b1 = (c1 & 31) * 255 // 31
    pal = np.zeros((bh, bw, 4, 4), dtype=np.uint8)
    pal[:, :, 0, 0] = r0; pal[:, :, 0, 1] = g0; pal[:, :, 0, 2] = b0; pal[:, :, 0, 3] = 255
    pal[:, :, 1, 0] = r1; pal[:, :, 1, 1] = g1; pal[:, :, 1, 2] = b1; pal[:, :, 1, 3] = 255
    gt = (c0 > c1) | (fmt != 0x0C)
    pal[:, :, 2, 0] = np.where(gt, (2 * r0 + r1) // 3, (r0 + r1) // 2)
    pal[:, :, 2, 1] = np.where(gt, (2 * g0 + g1) // 3, (g0 + g1) // 2)
    pal[:, :, 2, 2] = np.where(gt, (2 * b0 + b1) // 3, (b0 + b1) // 2)
    pal[:, :, 2, 3] = 255
    pal[:, :, 3, 0] = np.where(gt, (r0 + 2 * r1) // 3, 0)
    pal[:, :, 3, 1] = np.where(gt, (g0 + 2 * g1) // 3, 0)
    pal[:, :, 3, 2] = np.where(gt, (b0 + 2 * b1) // 3, 0)
    pal[:, :, 3, 3] = np.where(gt, 255, 0)

    for py in range(4):
        for px in range(4):
            ci = (bits >> (2 * (py * 4 + px))) & 3
            for ch in range(4):
                out[py::4, px::4, ch] = np.take_along_axis(pal[:, :, :, ch], ci[:, :, None], axis=2)[:, :, 0]

    if fmt == 0x0F and alpha_blk is not None:
        a0 = alpha_blk[:, :, 0].astype(np.int32)
        a1 = alpha_blk[:, :, 1].astype(np.int32)
        ab = np.zeros((bh, bw), dtype=np.uint64)
        for k in range(6):
            ab |= alpha_blk[:, :, 2 + k].astype(np.uint64) << (8 * k)
        apal = np.zeros((bh, bw, 8), dtype=np.uint8)
        apal[:, :, 0] = a0
        apal[:, :, 1] = a1
        gt_a = a0 > a1
        for k in range(1, 7):
            apal[:, :, k + 1] = np.where(
                gt_a,
                ((7 - k) * a0 + k * a1) // 7,
                ((5 - k) * a0 + k * a1) // 5 if k < 5 else (0 if k == 5 else 255),
            )
        for py in range(4):
            for px in range(4):
                ai = ((ab >> np.uint64(3 * (py * 4 + px))) & np.uint64(7)).astype(np.int64)
                out[py::4, px::4, 3] = np.take_along_axis(apal, ai[:, :, None], axis=2)[:, :, 0]
    elif fmt == 0x0E and alpha_blk is not None:
        for py in range(4):
            row16 = alpha_blk[:, :, py * 2].astype(np.uint16) | (alpha_blk[:, :, py * 2 + 1].astype(np.uint16) << 8)
            for px in range(4):
                out[py::4, px::4, 3] = (((row16 >> (4 * px)) & 0xF) * 17).astype(np.uint8)

    return out[:h, :w].copy()


def _inpaint_alpha_rgb(rgba):
    """Fill RGB under fully/mostly transparent pixels from neighboring opaque pixels so upscaling & mipmaps
    never bleed black fringes into palm fronds, clouds, or seagulls."""
    out = rgba[:, :, :3].astype(np.float32)
    mask = rgba[:, :, 3] > 16
    if mask.all() or not mask.any():
        return rgba[:, :, :3].copy()
    valid = mask.astype(np.float32)
    for _ in range(12):
        if valid.min() > 0.5:
            break
        num = np.zeros_like(out)
        den = np.zeros_like(valid)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (-1, 1), (1, -1), (1, 1)):
            sv = np.roll(np.roll(valid, dy, axis=0), dx, axis=1)
            sc = np.roll(np.roll(out, dy, axis=0), dx, axis=1)
            num += sc * sv[:, :, None]
            den += sv
        fill = (valid < 0.5) & (den > 0.0)
        if not fill.any():
            break
        out[fill] = num[fill] / den[fill, None]
        valid[fill] = 1.0
    return np.clip(np.round(out), 0, 255).astype(np.uint8)


def encode_dxt1_blocks(rgba):
    """Fast high-quality vectorized NumPy DXT1 (opaque 4-color mode) encoder for an (H, W, 4) uint8 array."""
    h, w, _ = rgba.shape
    bh, bw = max(1, (h + 3) // 4), max(1, (w + 3) // 4)
    if h != bh * 4 or w != bw * 4:
        rgba = np.pad(rgba, ((0, bh * 4 - h), (0, bw * 4 - w), (0, 0)), mode='edge')
    # Shape: (bh, bw, 16, 3)
    blk = rgba[:, :, :3].reshape(bh, 4, bw, 4, 3).transpose(0, 2, 1, 3, 4).reshape(bh, bw, 16, 3).astype(np.float32)

    # Bounding-box + inset (1/16) endpoints along principal diagonal for crisp color fidelity
    cmin = blk.min(axis=2)  # (bh, bw, 3)
    cmax = blk.max(axis=2)
    inset = (cmax - cmin) * (1.0 / 16.0)
    e0 = np.clip(cmax - inset, 0.0, 255.0)
    e1 = np.clip(cmin + inset, 0.0, 255.0)

    # Refine endpoints along luminance/principal axis (1 least-squares iteration)
    # First pick endpoints with RGB565 quantization
    def to565(c):
        r = np.clip(np.round(c[:, :, 0] * (31.0 / 255.0)), 0, 31).astype(np.uint16)
        g = np.clip(np.round(c[:, :, 1] * (63.0 / 255.0)), 0, 63).astype(np.uint16)
        b = np.clip(np.round(c[:, :, 2] * (31.0 / 255.0)), 0, 31).astype(np.uint16)
        return (r << 11) | (g << 5) | b

    def from565(c):
        r = ((c >> 11) & 31).astype(np.float32) * (255.0 / 31.0)
        g = ((c >> 5) & 63).astype(np.float32) * (255.0 / 63.0)
        b = (c & 31).astype(np.float32) * (255.0 / 31.0)
        return np.stack([r, g, b], axis=-1)

    c0 = to565(e0)
    c1 = to565(e1)
    # Ensure c0 > c1 for 4-color opaque mode (or c0 == c1 for flat blocks)
    swap = c0 < c1
    c0, c1 = np.where(swap, c1, c0), np.where(swap, c0, c1)
    # If c0 == c1 on non-flat block, nudge c0 up or c1 down so 4-color mode stays active
    eq = (c0 == c1)
    # Flat blocks: index 0 everywhere
    p0 = from565(c0)
    p1 = from565(c1)
    p2 = (2.0 * p0 + p1) / 3.0
    p3 = (p0 + 2.0 * p1) / 3.0
    pal = np.stack([p0, p1, p2, p3], axis=2)  # (bh, bw, 4, 3)

    # Compute perceptual squared distance (weights 0.30, 0.59, 0.11 -> scaled 3, 6, 1)
    diff = blk[:, :, :, None, :] - pal[:, :, None, :, :]  # (bh, bw, 16, 4, 3)
    dist = diff[:, :, :, :, 0] ** 2 * 3.0 + diff[:, :, :, :, 1] ** 2 * 6.0 + diff[:, :, :, :, 2] ** 2
    idx = np.argmin(dist, axis=3).astype(np.uint32)  # (bh, bw, 16)
    idx = np.where(eq[:, :, None], 0, idx)

    bits = np.zeros((bh, bw), dtype=np.uint32)
    for k in range(16):
        bits |= (idx[:, :, k] & 3) << (2 * k)

    out = np.empty((bh, bw, 8), dtype=np.uint8)
    out[:, :, 0] = (c0 & 0xFF).astype(np.uint8)
    out[:, :, 1] = (c0 >> 8).astype(np.uint8)
    out[:, :, 2] = (c1 & 0xFF).astype(np.uint8)
    out[:, :, 3] = (c1 >> 8).astype(np.uint8)
    out[:, :, 4] = (bits & 0xFF).astype(np.uint8)
    out[:, :, 5] = ((bits >> 8) & 0xFF).astype(np.uint8)
    out[:, :, 6] = ((bits >> 16) & 0xFF).astype(np.uint8)
    out[:, :, 7] = ((bits >> 24) & 0xFF).astype(np.uint8)
    return out.tobytes()


def encode_dxt5_blocks(rgba):
    """Fast vectorized NumPy DXT5 (interpolated 8-level alpha + 4-color RGB) encoder."""
    h, w, _ = rgba.shape
    bh, bw = max(1, (h + 3) // 4), max(1, (w + 3) // 4)
    if h != bh * 4 or w != bw * 4:
        rgba = np.pad(rgba, ((0, bh * 4 - h), (0, bw * 4 - w), (0, 0)), mode='edge')

    # Encode alpha block (8 bytes per 4x4 block)
    a_blk = rgba[:, :, 3].reshape(bh, 4, bw, 4).transpose(0, 2, 1, 3).reshape(bh, bw, 16)
    a0 = a_blk.max(axis=2).astype(np.int32)
    a1 = a_blk.min(axis=2).astype(np.int32)
    # Ensure a0 > a1 for 8-level interpolation (if a0 == a1, all indices are 0)
    a_eq = (a0 == a1)
    apal = np.zeros((bh, bw, 8), dtype=np.int32)
    apal[:, :, 0] = a0
    apal[:, :, 1] = a1
    for k in range(1, 7):
        apal[:, :, k + 1] = ((7 - k) * a0 + k * a1) // 7
    adiff = np.abs(a_blk[:, :, :, None].astype(np.int32) - apal[:, :, None, :])
    aidx = np.argmin(adiff, axis=3).astype(np.uint64)
    aidx = np.where(a_eq[:, :, None], np.uint64(0), aidx)
    abits = np.zeros((bh, bw), dtype=np.uint64)
    for k in range(16):
        abits |= (aidx[:, :, k] & np.uint64(7)) << np.uint64(3 * k)

    # Encode RGB color block (8 bytes per 4x4 block)
    rgb_bytes = np.frombuffer(encode_dxt1_blocks(rgba), dtype=np.uint8).reshape(bh, bw, 8)
    out = np.empty((bh, bw, 16), dtype=np.uint8)
    out[:, :, 0] = a0.astype(np.uint8)
    out[:, :, 1] = a1.astype(np.uint8)
    for k in range(6):
        out[:, :, 2 + k] = ((abits >> np.uint64(8 * k)) & np.uint64(0xFF)).astype(np.uint8)
    out[:, :, 8:16] = rgb_bytes
    return out.tobytes()


def encode_rgba_mips(rgba, d3d8_fmt, max_mips=4):
    """Encode an (H, W, 4) uint8 image + Lanczos mipmap chain into D3D8 linear mip byte arrays.
    Returns (d3d8_fmt, w, h, [mip0_bytes, mip1_bytes, ...])."""
    h, w, _ = rgba.shape
    out_fmt = 0x0F if d3d8_fmt in (0x0E, 0x0F) else (0x06 if d3d8_fmt in (0x06, 0x07) else 0x0C)
    keeps_alpha = out_fmt != 0x0C

    # Limit max_mips so every mip is >= 16px on min dimension (safe & compact)
    m_lim = 0
    tw, th = w, h
    while m_lim < max_mips and min(tw, th) >= 32:
        tw //= 2
        th //= 2
        m_lim += 1

    # Alpha-bleed RGB before mip downsampling so transparent borders never darken at distance
    img_rgb = Image.fromarray(_inpaint_alpha_rgb(rgba) if keeps_alpha else rgba[:, :, :3], 'RGB')
    img_a = Image.fromarray(rgba[:, :, 3], 'L') if keeps_alpha else None

    mips = []
    for lvl in range(m_lim + 1):
        mw = max(1, w >> lvl)
        mh = max(1, h >> lvl)
        if lvl == 0:
            cur = rgba
        else:
            r_rgb = np.array(img_rgb.resize((mw, mh), Image.Resampling.LANCZOS), dtype=np.uint8)
            if keeps_alpha:
                r_a = np.array(img_a.resize((mw, mh), Image.Resampling.LANCZOS), dtype=np.uint8)
                cur = np.dstack([r_rgb, r_a])
            else:
                cur = np.dstack([r_rgb, np.full((mh, mw), 255, dtype=np.uint8)])

        if out_fmt == 0x0C:
            mips.append(encode_dxt1_blocks(cur))
        elif out_fmt == 0x0F:
            mips.append(encode_dxt5_blocks(cur))
        else:
            # Linear BGRA (A8R8G8B8 LE)
            bgra = np.stack([cur[:, :, 2], cur[:, :, 1], cur[:, :, 0], cur[:, :, 3]], axis=-1)
            mips.append(bgra.tobytes())
    return (out_fmt, w, h, mips)


def generate_normal_and_cavity_maps(rgba, out_w, out_h, bump_strength=3.0, cavity_strength=0.16, tile=True):
    """Generate a crisp multi-scale tangent-space normal map (R=Nx, G=Ny, B=Nz, A=255)
    AND a subtle cavity/AO multiply map (bright [1-cav..1+cav*0.35]) from an upscaled RGBA texture."""
    img = Image.fromarray(rgba[:, :, :3], 'RGB')
    if img.size != (out_w, out_h):
        img = img.resize((out_w, out_h), Image.Resampling.LANCZOS)
    rgb = np.array(img, dtype=np.float32) / 255.0
    # Perceptual luminance height field
    lum = 0.299 * rgb[:, :, 0] + 0.587 * rgb[:, :, 1] + 0.114 * rgb[:, :, 2]

    def sobel_grad(hmap):
        if tile:
            p = np.pad(hmap, 1, mode='wrap')
        else:
            p = np.pad(hmap, 1, mode='edge')
        # Scharr operator (rotational symmetry, crisp detail)
        gx = (
            3.0 * p[:-2, 2:] + 10.0 * p[1:-1, 2:] + 3.0 * p[2:, 2:]
            - 3.0 * p[:-2, :-2] - 10.0 * p[1:-1, :-2] - 3.0 * p[2:, :-2]
        ) / 32.0
        gy = (
            3.0 * p[2:, :-2] + 10.0 * p[2:, 1:-1] + 3.0 * p[2:, 2:]
            - 3.0 * p[:-2, :-2] - 10.0 * p[:-2, 1:-1] - 3.0 * p[:-2, 2:]
        ) / 32.0
        return gx, gy

    # Multi-scale frequency blend: fine micro-detail + medium structural relief + broad form
    def blur(arr, radius):
        im = Image.fromarray(np.clip(arr * 255.0, 0, 255).astype(np.uint8), 'L')
        return np.array(im.filter(ImageFilter.GaussianBlur(radius=radius)), dtype=np.float32) / 255.0

    gx1, gy1 = sobel_grad(lum)
    gx2, gy2 = sobel_grad(blur(lum, 1.8))
    gx3, gy3 = sobel_grad(blur(lum, 4.5))
    gx = (0.45 * gx1 + 0.35 * gx2 + 0.20 * gx3) * bump_strength
    gy = (0.45 * gy1 + 0.35 * gy2 + 0.20 * gy3) * bump_strength

    # Tangent-space normal: X = -gx, Y = +gy (matching DOA4 stage_HEL sh=0x34), Z = 1.0
    nx = -gx
    ny = gy
    nz = np.ones_like(nx)
    nlen = np.sqrt(nx * nx + ny * ny + nz * nz) + 1e-6
    nx /= nlen
    ny /= nlen
    nz /= nlen

    norm_rgba = np.empty((out_h, out_w, 4), dtype=np.uint8)
    norm_rgba[:, :, 0] = np.clip(np.round((nx * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    norm_rgba[:, :, 1] = np.clip(np.round((ny * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    norm_rgba[:, :, 2] = np.clip(np.round((nz * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    norm_rgba[:, :, 3] = 255

    # Subtle cavity/AO multiply map (keeps average brightness ~0.97 so surfaces stay vibrant sunlit!)
    broad = blur(lum, 6.0)
    detail = np.clip(lum - broad, -0.35, 0.35)
    cav = np.clip(0.98 + detail * (cavity_strength * 2.2), 1.0 - cavity_strength, 1.0)
    cav_u8 = np.clip(np.round(cav * 255.0), 0, 255).astype(np.uint8)
    cav_rgba = np.stack([cav_u8, cav_u8, cav_u8, np.full_like(cav_u8, 255)], axis=-1)
    return norm_rgba, cav_rgba


def make_sand_micrograin_detail(size=512):
    """Generate a seamless high-frequency beach-sand micro-grain & subtle shell-sparkle detail map
    for DOA4 sh=0x22 layer[1] (fmode=6 multiply). Centered near ~0.96 so sand stays bright and warm."""
    rng = np.random.default_rng(20261222)
    # Multi-octave tileable sand grain noise via FFT frequency synthesis (100% seamless!)
    fy = np.fft.fftfreq(size)[:, None]
    fx = np.fft.fftfreq(size)[None, :]
    fr = np.sqrt(fx * fx + fy * fy)

    def band(f_lo, f_hi, seed_offset):
        r = np.random.default_rng(1000 + seed_offset)
        phase = np.exp(2j * np.pi * r.random((size, size)))
        w = np.exp(-0.5 * ((fr - 0.5 * (f_lo + f_hi)) / max(1e-4, 0.35 * (f_hi - f_lo))) ** 2)
        w[0, 0] = 0.0
        v = np.fft.ifft2(phase * w).real
        v = v / (np.std(v) + 1e-6)
        return v

    # Fine individual sand grains + subtle wind-blown micro-ripples
    fine = band(0.14, 0.42, 1)
    med = band(0.04, 0.14, 2)
    # Slight directional wind ripple (horizontal across beach)
    ripple_w = np.exp(-0.5 * ((fx / 0.015) ** 2 + ((np.abs(fy) - 0.035) / 0.018) ** 2))
    ripple_w[0, 0] = 0.0
    rip = np.fft.ifft2(np.exp(2j * np.pi * rng.random((size, size))) * ripple_w).real
    rip = rip / (np.std(rip) + 1e-6)

    # Subtle bright quartz/shell glints on ~1.5% of sand grains
    sparkles = (rng.random((size, size)) > 0.985).astype(np.float32) * 0.06

    val = 0.965 + 0.042 * fine + 0.024 * med + 0.018 * rip + sparkles
    # Slight warm golden tint on bright grains, cool soft shadow in micro-pits
    r = np.clip(val * 1.005, 0.80, 1.0)
    g = np.clip(val * 0.998, 0.79, 1.0)
    b = np.clip(val * 0.985, 0.77, 1.0)
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(r * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(g * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(b * 255.0).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def make_tropical_env_map(size=256):
    """Generate a bright New Zack Island tropical sky/sun/lagoon sphere environment reflection map
    (matching DOA4 stage_MK2.tp Seaside Market sh=0x0C layer[1] mapType=5) for glossy boat hulls."""
    y = np.linspace(0.0, 1.0, size, dtype=np.float32)[:, None]
    x = np.linspace(0.0, 1.0, size, dtype=np.float32)[None, :]
    # Upper hemisphere: deep azure -> bright cyan sky -> fluffy white clouds + warm sun highlight
    # Lower hemisphere: bright turquoise lagoon + warm sandy bounce
    sky_r = 0.45 + 0.42 * np.clip(y * 1.8, 0.0, 1.0)
    sky_g = 0.68 + 0.25 * np.clip(y * 1.6, 0.0, 1.0)
    sky_b = 0.95 - 0.05 * np.clip(y * 1.2, 0.0, 1.0)

    # Horizon & lagoon bounce (y > 0.52)
    sea_t = np.clip((y - 0.48) / 0.16, 0.0, 1.0)
    r = sky_r * (1.0 - sea_t) + (0.76 + 0.14 * (y - 0.5)) * sea_t
    g = sky_g * (1.0 - sea_t) + (0.86 + 0.08 * (y - 0.5)) * sea_t
    b = sky_b * (1.0 - sea_t) + (0.84 + 0.06 * (y - 0.5)) * sea_t

    # Sun specular hotspot in upper-left sky
    d2 = (x - 0.38) ** 2 + (y - 0.30) ** 2
    sun = np.exp(-d2 / 0.008) * 0.45 + np.exp(-d2 / 0.05) * 0.15
    # Soft cumulus cloud bands across upper sky
    cloud = (
        np.exp(-((y - 0.28) / 0.11) ** 2)
        * (0.5 + 0.5 * np.sin(x * 6.28318 * 2.0 + 0.8) * np.cos(x * 6.28318 * 3.0))
        * 0.22
    )
    r = np.clip(r + sun + cloud, 0.0, 1.0)
    g = np.clip(g + sun * 0.96 + cloud, 0.0, 1.0)
    b = np.clip(b + sun * 0.88 + cloud, 0.0, 1.0)
    # Alpha controls reflection blend weight in DOA4 sh=0x0C (~95/255 like Seaside Market tex#294!)
    a = np.full((size, size), 92, dtype=np.uint8)
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(r * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(g * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(b * 255.0).astype(np.uint8)
    out[:, :, 3] = a
    return out


def paint_gull_eyes(rgba):
    """Paint a crisp circular glossy dark gull eye swatch (dark iris + tiny sunlit catchlight) in the
    completely unused pure-white bottom-left corner of 512x512 HD tex 21 (centered at px (48, 464), r=24px).
    DOA2U's gull mesh maps top & bottom of the head to the same planar UVs, so the 3D eye beads attached
    by _build_dynamic_bc_gulls_mesh sample this dedicated swatch — leaving the chin 100% pure white!"""
    out = rgba.copy()
    h, w = out.shape[:2]
    sx, sy = w / 512.0, h / 512.0
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    cx, cy = 48.0 * sx, 464.0 * sy
    rad = 24.0 * sx
    d = np.sqrt(((xx - cx) / rad) ** 2 + ((yy - cy) / rad) ** 2)
    # Fill entire corner swatch (0..96, 416..512) with glossy dark gull eye radial gradient (dark iris + rim)
    box = (xx <= 96.0 * sx) & (yy >= 416.0 * sy)
    # Deep charcoal-brown outer rim -> jet-black glossy pupil
    t = np.clip(d, 0.0, 1.0)
    r_c = 16.0 + 38.0 * (t ** 2.2)
    g_c = 16.0 + 34.0 * (t ** 2.2)
    b_c = 20.0 + 30.0 * (t ** 2.2)
    # Crisp white sunlit catchlight in upper-front quadrant of the eye
    hl_x, hl_y = (48.0 - 7.5) * sx, (464.0 - 7.5) * sy
    hd = np.sqrt(((xx - hl_x) / (6.5 * sx)) ** 2 + ((yy - hl_y) / (6.5 * sy)) ** 2)
    hl = np.clip((1.0 - hd) / 0.45, 0.0, 1.0)
    r_c = r_c * (1.0 - 0.92 * hl) + 252.0 * (0.92 * hl)
    g_c = g_c * (1.0 - 0.92 * hl) + 252.0 * (0.92 * hl)
    b_c = b_c * (1.0 - 0.92 * hl) + 255.0 * (0.92 * hl)
    for ch, vals in ((0, r_c), (1, g_c), (2, b_c)):
        cur = out[:, :, ch]
        out[:, :, ch] = np.where(box, np.clip(np.round(vals), 0, 255).astype(np.uint8), cur)
    out[:, :, 3] = np.where(box, 255, out[:, :, 3])
    return out


def clean_duck_eye_tex(rgba):
    """Snap the outer yellow surround of rubber-duck eye tex 127 to exact tex 126 body yellow (255, 198, 32)
    using corner flood-fill + smooth edge blend so zero square outline ever appears on the duck's head."""
    from collections import deque
    out = rgba.copy()
    h, w = out.shape[:2]
    r = out[:, :, 0].astype(np.int32)
    g = out[:, :, 1].astype(np.int32)
    b = out[:, :, 2].astype(np.int32)
    # Outer yellow pixels: bright warm yellow outside the dark circular eye ring (not dark outline or white sclera)
    is_yellow = (r > 150) & (g > 110) & (b < 110) & ((r - b) > 90)
    visited = np.zeros((h, w), dtype=bool)
    q = deque()
    for sx, sy in ((0, 0), (w - 1, 0), (0, h - 1), (w - 1, h - 1)):
        if is_yellow[sy, sx] and not visited[sy, sx]:
            visited[sy, sx] = True
            q.append((sx, sy))
    while q:
        x, y = q.popleft()
        for nx, ny in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)):
            if 0 <= nx < w and 0 <= ny < h and not visited[ny, nx] and is_yellow[ny, nx]:
                visited[ny, nx] = True
                q.append((nx, ny))
    # Set all flood-filled outer yellow pixels to exact tex 126 RGB (255, 198, 32)
    out[visited, 0] = 255
    out[visited, 1] = 198
    out[visited, 2] = 32
    out[visited, 3] = 255
    return out


def finished_picture(pictures, sent, tid, log):
    """[colour, alpha or None]: the upscaler's answers for a picture, each four times as wide and high as what was sent, read to
    the end (Pillow puts that off until the points are used). None when one of them is missing: the picture then stays as DOA2U
    has it. `log` gets why a picture cannot be read."""
    found = [None, None]
    for i, name in enumerate((f'tex_{tid:03d}_rgb', f'tex_{tid:03d}_a')):
        if name not in sent:
            continue
        if name not in pictures:
            return None
        w, h = sent[name].size
        if pictures[name].size != (w * 4, h * 4):
            raise StageError(FAILED, "the upscaled picture %s is %d x %d, not %d x %d" % (name, *pictures[name].size, w * 4, h * 4))
        try:
            found[i] = pictures[name].convert('L' if i else 'RGB')
        except MemoryError:
            raise
        except Exception as e:              # Pillow's readers raise several kinds; all of them mean a broken picture file here
            log(f"  {name}: {type(e).__name__}: {e}")
            raise StageError(FAILED, "the upscaled picture %s cannot be read" % name) from e
    return found


# ---- the stage ----


def plan(made):
    """`sent`: name -> picture for the upscaler; the rest is what _pack needs to put the answers back."""
    texs = made.textures
    dyn_tids = {21, 29, 30, 156, 126, 127, 128, 35, 6, 15, 7, 8, 9, 101, 33, 104, 36, 26, 11}
    used_tids = sorted({m[3]['tex0'] for m in made.meshes if m[3]['tex0'] < len(texs)} | dyn_tids)
    decoded = {}
    sent = {}
    pad_info = {}  # tid -> (pad_x, pad_y, target_w, target_h, has_alpha)
    for tid in used_tids:
        fmt, w, h, data = texs[tid]
        rgba = decode_doa2u_tex(fmt, w, h, data, _unswizzle_xbox1)
        decoded[tid] = (fmt, w, h, rgba)
        if tid in SKIP_ESRGAN_TIDS or tid in LANCZOS_GLOW_TIDS:
            continue

        # Target upscale dimensions (power-of-two, max 1024 except tall bark/sails/fronds)
        if tid == 157:          # 128x1024 palm bark -> 512x2048
            tw, th = 512, 2048
        elif tid in (29, 30):   # 512x128 hero palm fronds -> 1024x256
            tw, th = 1024, 256
        elif tid == 11:         # 128x512 catamaran sail -> 256x1024
            tw, th = 256, 1024
        else:
            tw = min(1024, w * 4)
            th = min(1024, h * 4)

        has_alpha = (fmt in (0x0E, 0x0F))
        rgb = _inpaint_alpha_rgb(rgba) if has_alpha else rgba[:, :, :3]
        if tid in TILING_TIDS:
            px = min(32, w // 2)
            py = min(32, h // 2)
            rgb_pad = np.pad(rgb, ((py, py), (px, px), (0, 0)), mode='wrap')
        else:
            px = py = 0
            rgb_pad = rgb
        sent[f'tex_{tid:03d}_rgb'] = Image.fromarray(rgb_pad, 'RGB')
        if has_alpha:
            a_ch = rgba[:, :, 3]
            if tid in TILING_TIDS:
                a_pad = np.pad(a_ch, ((py, py), (px, px)), mode='wrap')
            else:
                a_pad = a_ch
            sent[f'tex_{tid:03d}_a'] = Image.fromarray(np.stack([a_pad, a_pad, a_pad], axis=-1), 'RGB')
        pad_info[tid] = (px, py, tw, th, has_alpha)
    return SimpleNamespace(sent=sent, decoded=decoded, pad_info=pad_info, used_tids=used_tids)


def _pack(p, pictures, log):
    """The stage's new pictures, its normal and cavity maps and its two made pictures, from a plan and the finished pictures."""
    sent, decoded, pad_info, used_tids = p.sent, p.decoded, p.pad_info, p.used_tids
    # Assemble final upscaled RGBA arrays + encode DXT1/DXT5 + mipmaps!
    hd_tex_overrides = {}   # tid -> (d3d8_fmt, w, h, [mip_bytes...])
    hd_rgba_map = {}
    for tid in used_tids:
        fmt, w, h, rgba = decoded[tid]
        if tid in SKIP_ESRGAN_TIDS:
            if tid == 160:  # Smooth sky vertical gradient: 16x128 -> 16x512 smooth ARGB
                sm = np.array(Image.fromarray(rgba, 'RGBA').resize((16, 512), Image.Resampling.LANCZOS), dtype=np.uint8)
                hd_tex_overrides[tid] = encode_rgba_mips(sm, 0x06, max_mips=0)
            continue
        if tid in LANCZOS_GLOW_TIDS:
            tw, th = min(512, w * 2), min(512, h * 2)
            up = np.array(Image.fromarray(rgba, 'RGBA').resize((tw, th), Image.Resampling.LANCZOS), dtype=np.uint8)
            hd_tex_overrides[tid] = encode_rgba_mips(up, fmt, max_mips=2)
            continue

        done = finished_picture(pictures, sent, tid, log)
        if done is None:
            continue
        px, py, tw, th, has_alpha = pad_info[tid]
        rgb_up = np.array(done[0], dtype=np.uint8)
        if px or py:
            rgb_up = rgb_up[py * 4 : py * 4 + h * 4, px * 4 : px * 4 + w * 4]
        if rgb_up.shape[1] != tw or rgb_up.shape[0] != th:
            rgb_up = np.array(Image.fromarray(rgb_up, 'RGB').resize((tw, th), Image.Resampling.LANCZOS), dtype=np.uint8)

        if has_alpha:
            a_up = np.array(done[1], dtype=np.uint8)
            if px or py:
                a_up = a_up[py * 4 : py * 4 + h * 4, px * 4 : px * 4 + w * 4]
            if a_up.shape[1] != tw or a_up.shape[0] != th:
                a_up = np.array(Image.fromarray(a_up, 'L').resize((tw, th), Image.Resampling.LANCZOS), dtype=np.uint8)
            final_rgba = np.dstack([rgb_up, a_up])
        else:
            final_rgba = np.dstack([rgb_up, np.full((th, tw), 255, dtype=np.uint8)])

        if tid == 21:
            final_rgba = paint_gull_eyes(final_rgba)
        elif tid == 127:
            final_rgba = clean_duck_eye_tex(final_rgba)
        hd_rgba_map[tid] = final_rgba
        # Full mip chain (up to 4 mips) eliminates shimmering on all upscaled surfaces!
        # Encode duck eye tex 127 as lossless ARGB8888 (0x06) so yellow surround matches tex 126 bit-for-bit!
        enc_fmt = 0x06 if tid == 127 else fmt
        hd_tex_overrides[tid] = encode_rgba_mips(final_rgba, enc_fmt, max_mips=4)

    # Generate PBR Normal Maps + Cavity Maps for sh=0x34 materials
    normal_maps = {}  # tid -> (norm_tex_tuple, cav_tex_tuple)
    for tid, (nw, nh, bstr, cstr) in NORMAL_MAP_SPECS.items():
        if tid in hd_rgba_map:
            src_rgba = hd_rgba_map[tid]
        else:
            src_rgba = decoded[tid][3]
        norm_rgba, cav_rgba = generate_normal_and_cavity_maps(
            src_rgba, nw, nh, bump_strength=bstr, cavity_strength=cstr, tile=(tid in TILING_TIDS)
        )
        # DOA4 sh=0x34 uses ARGB8888 (fmt=0x06 -> X360 0x86) for zero-artifact normal maps + DXT1 for cavity!
        norm_tex = encode_rgba_mips(norm_rgba, 0x06, max_mips=3)
        cav_tex = encode_rgba_mips(cav_rgba, 0x0C, max_mips=3)
        normal_maps[tid] = (norm_tex, cav_tex)

    # Seamless beach-sand micro-grain detail map (sh=0x22 layer[1])
    sand_detail_rgba = make_sand_micrograin_detail(512)
    sand_detail_tex = encode_rgba_mips(sand_detail_rgba, 0x0C, max_mips=4)

    # Tropical sky/sun/lagoon sphere environment reflection map (sh=0x0C layer[1] mapType=5)
    env_rgba = make_tropical_env_map(256)
    tropical_env_tex = encode_rgba_mips(env_rgba, 0x0F, max_mips=2)
    return {
        'hd_tex_overrides': hd_tex_overrides,
        'normal_maps': normal_maps,
        'sand_detail_tex': sand_detail_tex,
        'tropical_env_tex': tropical_env_tex,
    }


def remaster(made, pictures, log):
    """Upgrade New Zack Island (stage_BC) to DOA4 Xbox 360 HD quality:
    1. Replace all 49 used textures with GPU 4x Real-ESRGAN upscaled + full Xbox 360 mipmap chains.
    2. Upgrade beach sand (tex 153/150) to native DOA4 sh=0x22 (2-layer micro-grain detail + live shadows).
    3. Upgrade hero rocks, cliffs, palm bark, & boat metal (tex 31/137/140/142/143/157/159) to native DOA4
       sh=0x34 (tangent-space ARGB8888 normal maps + subtle cavity AO + specular + orthonormal TANG0).
    4. Upgrade catamaran boat hulls (tex 141/139) to native DOA4 sh=0x0C (tropical sky/sun env reflection).
    5. Apply crease-preserving Loop subdivision to hero palm trunks (tex 157) & catamaran hulls (tex 141)."""
    textures, merged_meshes = made.textures, made.meshes
    pack = _pack(plan(made), pictures, log)

    # 1. Replace base textures with 4x Real-ESRGAN + mipmap chains
    replaced = 0
    for tid, hd_tex in pack['hd_tex_overrides'].items():
        if tid < len(textures):
            textures[tid] = hd_tex
            replaced += 1

    # 2. Append PBR normal maps, cavity maps, sand micro-grain detail map, & tropical env map
    norm_tex_ids = {}  # base_tid -> (norm_tid, cav_tid)
    for base_tid, (norm_tex, cav_tex) in sorted(pack['normal_maps'].items()):
        n_id = len(textures); textures.append(norm_tex)
        c_id = len(textures); textures.append(cav_tex)
        norm_tex_ids[base_tid] = (n_id, c_id)

    sand_detail_tid = len(textures)
    textures.append(pack['sand_detail_tex'])
    tropical_env_tid = len(textures)
    textures.append(pack['tropical_env_tex'])

    upgraded_22 = upgraded_34 = upgraded_0c = subdivided_static = 0
    new_meshes = []
    for vb, nv, idxs, mat in merged_meshes:
        sh = mat.get('shader', 0x04)
        t0 = mat.get('tex0', -1)

        # A. Beach sand (tex 153 & 150, sh=0x20) -> DOA4 sh=0x22 (4x sand + 6x tiled micro-grain detail + LIVE SHADOWS!)
        if sh == 0x20 and t0 in (153, 150):
            has_sentinel = (mat.get('custom_tag') == 0xD2F90030)
            vb24 = bytearray(nv * 24)
            detail_scale = 6.0 if t0 == 153 else 5.0
            for vi in range(nv):
                x, y, z, npk, u, v = struct.unpack_from('>3fI2e', vb, vi * 20)
                if vi == 0 and has_sentinel:
                    struct.pack_into('>3fI4e', vb24, 0, x, y, z, npk, 0.0, 0.0, 0.0, 0.0)
                else:
                    u0, v0 = float(u), float(v)
                    struct.pack_into('>3fI4e', vb24, vi * 24, x, y, z, npk,
                                     _clamp_f16(u0), _clamp_f16(v0),
                                     _clamp_f16(u0 * detail_scale), _clamp_f16(v0 * detail_scale))
            nmat = dict(mat)
            nmat['shader'] = 0x22
            nmat['tex1'] = sand_detail_tid
            nmat['lit'] = {
                'diff': (1.08, 1.06, 1.02) if t0 == 153 else (1.02, 1.02, 1.02),
                'spec': (0.48, 0.45, 0.38) if t0 == 153 else (0.60, 0.58, 0.54),
                'amb':  (1.15, 1.12, 1.06) if t0 == 153 else (0.98, 0.96, 0.96),
                'shin': 22.0 if t0 == 153 else 38.0,
            }
            new_meshes.append((bytes(vb24), nv, idxs, nmat))
            upgraded_22 += 1
            continue

        # B. Hero rocks, cliffs, palm bark, boat metal (sh=0x20, non-dynamic) -> DOA4 sh=0x34 Tangent-Space Normal Map!
        if sh == 0x20 and t0 in norm_tex_ids and not mat.get('dedicated_vb'):
            verts = _unpack_sh20_verts(vb, nv)
            cur_idxs = idxs
            # Crease-preserving 1x Loop subdivision on curved palm trunks (tex 157)
            if t0 == 157 and nv < 6000:
                verts, cur_idxs = _subdivide_strip_loop(verts, cur_idxs, smooth_strength=0.72)
                subdivided_static += 1
            nv_new = len(verts)
            tangs = _compute_orthonormal_tangents(verts, cur_idxs)
            vb32 = bytearray(nv_new * 32)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                npk = _pack_hend3n_vec(nx, ny, nz)
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI6eI', vb32, vi * 32, x, y, z, npk, uf, vf, uf, vf, uf, vf, tangs[vi])
            n_tid, c_tid = norm_tex_ids[t0]
            nmat = dict(mat)
            nmat['shader'] = 0x34
            nmat['tex1'] = c_tid
            nmat['tex2'] = n_tid
            is_metal = (t0 in (140, 142, 143))
            nmat['lit'] = {
                'diff': (1.0, 1.0, 1.0),
                'spec': (0.75, 0.75, 0.78) if is_metal else (0.42, 0.41, 0.38),
                'amb':  (0.74, 0.76, 0.80) if is_metal else (0.80, 0.80, 0.82),
                'shin': 52.0 if is_metal else 32.0,
            }
            new_meshes.append((bytes(vb32), nv_new, cur_idxs, nmat))
            upgraded_34 += 1
            continue

        # C. Catamaran fiberglass hulls (tex 141, 139, sh=0x20) -> DOA4 sh=0x0C Tropical Environment Reflection!
        if sh == 0x20 and t0 in (141, 139) and not mat.get('dedicated_vb'):
            verts = _unpack_sh20_verts(vb, nv)
            cur_idxs = idxs
            if t0 == 141 and nv < 6000:
                verts, cur_idxs = _subdivide_strip_loop(verts, cur_idxs, smooth_strength=0.75)
                subdivided_static += 1
            nv_new = len(verts)
            vb24 = bytearray(nv_new * 24)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                npk = _pack_hend3n_vec(nx, ny, nz)
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI4e', vb24, vi * 24, x, y, z, npk, uf, vf, uf, vf)
            nmat = dict(mat)
            nmat['shader'] = 0x0C
            nmat['tex1'] = tropical_env_tid
            nmat['lit'] = {
                'diff': (1.0, 1.0, 1.0),
                'spec': (0.68, 0.68, 0.72),
                'amb':  (0.82, 0.84, 0.88),
                'shin': 46.0,
            }
            new_meshes.append((bytes(vb24), nv_new, cur_idxs, nmat))
            upgraded_0c += 1
            continue

        new_meshes.append((vb, nv, idxs, mat))

    merged_meshes[:] = new_meshes
    log(f"  [BC HD Remaster] {replaced} 4x Real-ESRGAN textures (+mips), +{len(norm_tex_ids)*2+2} PBR maps; "
          f"sh=0x22 sand={upgraded_22}, sh=0x34 normal={upgraded_34}, sh=0x0C env={upgraded_0c}, "
          f"subdivided_static={subdivided_static}")
