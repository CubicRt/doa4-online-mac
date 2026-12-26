"""The Aquarium with upscaled pictures: what the upscaler gets, and what is made of its answers."""
import struct
from types import SimpleNamespace

import numpy as np
from PIL import Image, ImageFilter

from . import hd_bc as bhd
from .doa4_stage import (_clamp_f16, _compute_orthonormal_tangents, _compute_smooth_normals_from_sh04, _pack_hend3n_vec,
                         _unpack_sh20_verts, _unswizzle_xbox1)


# Hero large textures allowed up to 1024px wide (sharks, whale, big reef, coral, carpet)
SEA_HERO_1024 = {36, 37, 62, 63, 80, 84, 98, 99, 106, 107, 113, 122}

# Seamless tiling textures (wrap-padded before Real-ESRGAN so zero seams ever appear)
SEA_TILING = {33, 34, 40, 79, 80, 81, 84, 85, 86, 87, 88, 90, 113, 115, 116, 118, 119, 120, 121, 122, 123}

# Flat solid colors / tiny un-textured masks: skip Real-ESRGAN
SEA_SKIP = {41, 45, 60, 66, 77, 78, 83, 89, 91, 114, 117}

# Soft radial glows / light cones / bubbles / jellyfish: smooth 2x-4x Lanczos keeps them silky artifact-free
SEA_LANCZOS = {32, 42, 43, 44, 46, 47, 48, 74}

# Tangent-space normal map specs (bump_strength, cavity_strength, max_dim) for DOA4 sh=0x34:
SEA_NORMAL_SPECS = {
    80:  (2.8, 0.14, 256),  # aquarium marble/stone walkway tiles
    81:  (2.4, 0.12, 256),  # brushed greenish-steel deck panels
    122: (3.6, 0.18, 256),  # underwater seafloor reef boulders
}


def make_aquarium_env_map(size=256):
    """Luminous underwater aquarium cyan-caustic & dark teal steel sphere environment reflection map
    for DOA4 sh=0x0C (makes all 13 aquarium perimeter pillars, arches, & glass mullions gleam!)."""
    y = np.linspace(0.0, 1.0, size, dtype=np.float32)[:, None]
    x = np.linspace(0.0, 1.0, size, dtype=np.float32)[None, :]
    # Upper hemisphere: bright underwater sunlit turquoise-cyan skylight + shimmering caustic bands
    # Lower hemisphere: deep marine indigo-teal tank bounce
    top_t = np.clip(1.0 - y * 1.65, 0.0, 1.0)
    r = 0.08 + 0.34 * (top_t ** 1.6)
    g = 0.24 + 0.56 * (top_t ** 1.1)
    b = 0.36 + 0.58 * (top_t ** 0.9)
    # Shimmering underwater caustic ripple band near upper skylight
    caustic = (
        np.exp(-((y - 0.26) / 0.14) ** 2)
        * (0.5 + 0.5 * np.sin(x * 6.28318 * 3.0 + 0.5) * np.cos(x * 6.28318 * 5.0 - 0.3))
        * 0.28
    )
    # Crisp bright underwater skylight hotspot
    spot = np.exp(-((x - 0.42) ** 2 + (y - 0.20) ** 2) / 0.012) * 0.42
    r = np.clip(r + caustic * 0.75 + spot * 0.85, 0.0, 1.0)
    g = np.clip(g + caustic * 1.05 + spot * 1.00, 0.0, 1.0)
    b = np.clip(b + caustic * 1.15 + spot * 1.05, 0.0, 1.0)
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(r * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(g * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(b * 255.0).astype(np.uint8)
    out[:, :, 3] = 104  # crisp glossy metal/glass reflection strength
    return out


def make_seafloor_sand_detail(size=512):
    """Seamless underwater seafloor sand & wave-ripple micro-detail map for SEA tex 121 (sh=0x22)."""
    rng = np.random.default_rng(20261225)
    fy = np.fft.fftfreq(size)[:, None]
    fx = np.fft.fftfreq(size)[None, :]
    fr = np.sqrt(fx * fx + fy * fy)

    def band(f_lo, f_hi, seed):
        r = np.random.default_rng(4000 + seed)
        phase = np.exp(2j * np.pi * r.random((size, size)))
        w = np.exp(-0.5 * ((fr - 0.5 * (f_lo + f_hi)) / max(1e-4, 0.35 * (f_hi - f_lo))) ** 2)
        w[0, 0] = 0.0
        v = np.fft.ifft2(phase * w).real
        return v / (np.std(v) + 1e-6)

    fine = band(0.14, 0.40, 1)
    ripple_w = np.exp(-0.5 * ((fx / 0.014) ** 2 + ((np.abs(fy) - 0.042) / 0.018) ** 2))
    ripple_w[0, 0] = 0.0
    rip = np.fft.ifft2(np.exp(2j * np.pi * rng.random((size, size))) * ripple_w).real
    rip = rip / (np.std(rip) + 1e-6)

    val = 0.960 + 0.036 * fine + 0.032 * rip
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(np.clip(val * 0.96, 0.78, 1.0) * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(np.clip(val * 0.99, 0.80, 1.0) * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(np.clip(val * 1.01, 0.82, 1.0) * 255.0).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def plan(made):
    """`sent`: name -> picture for the upscaler; the rest is what _pack needs to put the answers back."""
    textures = made.textures
    used_tids = sorted({m[3]['tex0'] for m in made.meshes if m[3]['tex0'] < len(textures)})
    # Animated 30Hz flipbooks: use temporally coherent 2x Lanczos + crisp unsharp mask (zero frame-to-frame flicker!)
    # tex 76 is in neither of the game's two orders; it is treated like them.
    flipbooks = {*made.tables['CausticSeq1'].tolist(), *made.tables['CausticSeq2'].tolist(), 76}
    decoded = {}
    pad_info = {}
    sent = {}
    for tid in used_tids:
        if tid >= len(textures):
            continue
        fmt, w, h, data = textures[tid]
        if isinstance(data, list) or w < 16 or h < 16:
            continue
        rgba = bhd.decode_doa2u_tex(fmt, w, h, data, _unswizzle_xbox1)
        decoded[tid] = (fmt, w, h, rgba)
        if tid in SEA_SKIP or tid in SEA_LANCZOS or tid in flipbooks:
            continue

        cap = 1024 if tid in SEA_HERO_1024 else 512
        tw = min(cap, w * 4)
        th = min(cap, h * 4)
        tw = 1 << int(round(np.log2(max(16, tw))))
        th = 1 << int(round(np.log2(max(16, th))))

        # Detect true alpha (DXT5/DXT3 OR DXT1 1-bit punch-through cutouts like coral/kelp/fish!)
        has_alpha = (fmt in (0x0E, 0x0F)) or (int(rgba[:, :, 3].min()) < 250)
        work_rgb = bhd._inpaint_alpha_rgb(rgba) if has_alpha else rgba[:, :, :3]
        if tid in SEA_TILING:
            px = min(32, max(8, w // 4))
            py = min(32, max(8, h // 4))
            padded_rgb = np.pad(work_rgb, ((py, py), (px, px), (0, 0)), mode='wrap')
            sent[f'tex_{tid:03d}_rgb'] = Image.fromarray(padded_rgb, 'RGB')
            if has_alpha:
                padded_a = np.pad(rgba[:, :, 3], ((py, py), (px, px)), mode='wrap')
                sent[f'tex_{tid:03d}_a'] = Image.fromarray(padded_a, 'L')
            pad_info[tid] = (px, py, tw, th, has_alpha)
        else:
            sent[f'tex_{tid:03d}_rgb'] = Image.fromarray(work_rgb, 'RGB')
            if has_alpha:
                sent[f'tex_{tid:03d}_a'] = Image.fromarray(rgba[:, :, 3], 'L')
            pad_info[tid] = (0, 0, tw, th, has_alpha)
    return SimpleNamespace(sent=sent, decoded=decoded, pad_info=pad_info, flipbooks=flipbooks)


def _pack(p, pictures):
    """The stage's new pictures, its normal and cavity maps and its two made pictures, from a plan and the finished pictures."""
    sent, decoded, pad_info, flipbooks = p.sent, p.decoded, p.pad_info, p.flipbooks
    hd_tex_overrides = {}
    hd_rgba_map = {}
    for tid, (fmt, w, h, rgba) in decoded.items():
        if tid in SEA_SKIP:
            continue
        if tid in flipbooks:
            # Temporally coherent 2x Lanczos + crisp unsharp mask for 30Hz caustic & water-surface flipbooks!
            tw, th = min(256, w * 2), min(256, h * 2)
            im = Image.fromarray(rgba, 'RGBA').resize((tw, th), Image.Resampling.LANCZOS)
            rgb_s = im.convert('RGB').filter(ImageFilter.UnsharpMask(radius=1.2, percent=115, threshold=2))
            up = np.dstack([np.array(rgb_s, dtype=np.uint8), np.array(im.getchannel('A'), dtype=np.uint8)])
            hd_tex_overrides[tid] = bhd.encode_rgba_mips(up, fmt, max_mips=2)
            continue
        if tid in SEA_LANCZOS:
            tw, th = min(256, w * 4), min(256, h * 4)
            up = np.array(Image.fromarray(rgba, 'RGBA').resize((tw, th), Image.Resampling.LANCZOS), dtype=np.uint8)
            hd_tex_overrides[tid] = bhd.encode_rgba_mips(up, fmt, max_mips=2)
            continue

        done = bhd.finished_picture(pictures, sent, tid)
        if done is None:
            continue
        px, py, tw, th, has_alpha = pad_info[tid]
        rgb_up = np.array(done[0].convert('RGB'), dtype=np.uint8)
        if px or py:
            rgb_up = rgb_up[py * 4 : py * 4 + h * 4, px * 4 : px * 4 + w * 4]
        if rgb_up.shape[1] != tw or rgb_up.shape[0] != th:
            rgb_up = np.array(Image.fromarray(rgb_up, 'RGB').resize((tw, th), Image.Resampling.LANCZOS), dtype=np.uint8)

        if has_alpha:
            a_up = np.array(done[1].convert('L'), dtype=np.uint8)
            if px or py:
                a_up = a_up[py * 4 : py * 4 + h * 4, px * 4 : px * 4 + w * 4]
            if a_up.shape[1] != tw or a_up.shape[0] != th:
                a_up = np.array(Image.fromarray(a_up, 'L').resize((tw, th), Image.Resampling.LANCZOS), dtype=np.uint8)
            final_rgba = np.dstack([rgb_up, a_up])
        else:
            final_rgba = np.dstack([rgb_up, np.full((th, tw), 255, dtype=np.uint8)])

        hd_rgba_map[tid] = final_rgba
        # CRITICAL: DXT1 1-bit punch-through cutouts (coral, kelp, fish) have real alpha!
        # Encode cutouts with alpha as DXT5 (0x0F) so alpha-test edges stay silky-clean without losing alpha!
        enc_fmt = 0x0F if (has_alpha and fmt == 0x0C) else fmt
        hd_tex_overrides[tid] = bhd.encode_rgba_mips(final_rgba, enc_fmt, max_mips=4)

    # Generate PBR Normal Maps + Cavity Maps for sh=0x34 aquarium stone walkways, steel panels & seafloor boulders
    normal_maps = {}
    for tid, (bstr, cstr, max_dim) in SEA_NORMAL_SPECS.items():
        if tid not in hd_rgba_map:
            continue
        src_rgba = hd_rgba_map[tid]
        sh_, sw_ = src_rgba.shape[:2]
        nw = 256 if sw_ >= sh_ else 128
        nh = 256 if sh_ >= sw_ else 128
        norm_rgba, cav_rgba = bhd.generate_normal_and_cavity_maps(
            src_rgba, nw, nh, bump_strength=bstr, cavity_strength=cstr, tile=(tid in SEA_TILING)
        )
        norm_tex = bhd.encode_rgba_mips(norm_rgba, 0x06, max_mips=3)
        cav_tex = bhd.encode_rgba_mips(cav_rgba, 0x0C, max_mips=3)
        normal_maps[tid] = (norm_tex, cav_tex)

    aquarium_env_tex = bhd.encode_rgba_mips(make_aquarium_env_map(256), 0x0F, max_mips=2)
    seafloor_detail_tex = bhd.encode_rgba_mips(make_seafloor_sand_detail(512), 0x0C, max_mips=4)

    pack = {
        'hd_tex_overrides': hd_tex_overrides,
        'normal_maps': normal_maps,
        'aquarium_env_tex': aquarium_env_tex,
        'seafloor_detail_tex': seafloor_detail_tex,
    }
    return pack


def remaster(made, pictures, log):
    """Upgrade Aquarium (stage_SEA) to DOA4 Xbox 360 HD quality:
    1. Replace all static Aquarium textures + ALL 18 fish species, 3 sharks, whale, octopus & coral/kelp
       cutouts with GPU 4x Real-ESRGAN upscaled + X360 mipmap chains (and temporally coherent 2x Lanczos+unsharp
       for all 63 30Hz caustic & water-surface flipbook frames so zero frame-to-frame shimmer).
    2. Upgrade perimeter steel pillars, tunnel arches, glass mullions & dome (tex 77/82/120, sh=0x20) to
       native DOA4 sh=0x0C (underwater cyan-caustic sphere environment reflections).
    3. Upgrade marble walkways & steel deck panels (tex 80/81, sh=0x20) and seafloor reef boulders
       (tex 122, uniform-white sh=0x04) to native DOA4 sh=0x34 (tangent-space normal map + cavity AO + specular).
    4. Upgrade seafloor ocean sand (tex 121, uniform-white sh=0x04) to native DOA4 sh=0x22 (sand-ripple micro-detail).
    5. Preserve all spotlight-baked sh=0x04 arena meshes (red carpet tex 84, tunnel glows) & exact vertex-count
       APV swimmer morph meshes (sharks, whale, octopus, chains)."""
    textures, merged_meshes = made.textures, made.meshes
    pack = _pack(plan(made), pictures)

    replaced = 0
    for tid, hd_tex in pack['hd_tex_overrides'].items():
        if tid < len(textures):
            textures[tid] = hd_tex
            replaced += 1

    norm_tex_ids = {}
    for base_tid, (norm_tex, cav_tex) in sorted(pack['normal_maps'].items()):
        n_id = len(textures); textures.append(norm_tex)
        c_id = len(textures); textures.append(cav_tex)
        norm_tex_ids[base_tid] = (n_id, c_id)

    aquarium_env_tid = len(textures); textures.append(pack['aquarium_env_tex'])
    seafloor_detail_tid = len(textures); textures.append(pack['seafloor_detail_tex'])

    upgraded_0c = upgraded_34 = upgraded_22 = 0
    new_meshes = []
    for vb, nv, idxs, mat in merged_meshes:
        sh = mat.get('shader', 0x04)
        t0 = mat.get('tex0', -1)
        tag = mat.get('custom_tag', 0)
        is_dyn = bool(mat.get('dedicated_vb')) or (tag >= 0xD2F90000)

        # A. Perimeter steel pillars, arches, glass mullions & dome (tex 77, 82, 120 on sh=0x20) -> DOA4 sh=0x0C!
        if sh == 0x20 and t0 in (77, 82, 120) and not is_dyn:
            verts = _unpack_sh20_verts(vb, nv)
            vb24 = bytearray(nv * 24)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI4e', vb24, vi * 24, x, y, z, _pack_hend3n_vec(nx, ny, nz), uf, vf, uf, vf)
            nmat = dict(mat)
            nmat['shader'] = 0x0C
            nmat['tex1'] = aquarium_env_tid
            nmat['lit'] = {
                'diff': (0.90, 0.98, 1.00),
                'spec': (0.76, 0.88, 0.94),
                'amb':  (0.76, 0.88, 0.94),
                'shin': 50.0,
            }
            new_meshes.append((bytes(vb24), nv, idxs, nmat))
            upgraded_0c += 1
            continue

        # B. Marble walkway & steel deck panels (tex 80, 81 on sh=0x20) -> DOA4 sh=0x34 Tangent-Space Normal Map!
        if sh == 0x20 and t0 in norm_tex_ids and not is_dyn:
            verts = _unpack_sh20_verts(vb, nv)
            tangs = _compute_orthonormal_tangents(verts, idxs)
            vb32 = bytearray(nv * 32)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI6eI', vb32, vi * 32, x, y, z, _pack_hend3n_vec(nx, ny, nz),
                                 uf, vf, uf, vf, uf, vf, tangs[vi])
            n_tid, c_tid = norm_tex_ids[t0]
            nmat = dict(mat)
            nmat['shader'] = 0x34
            nmat['tex1'] = c_tid
            nmat['tex2'] = n_tid
            nmat['lit'] = {
                'diff': (0.94, 1.00, 1.04),
                'spec': (0.64, 0.72, 0.78),
                'amb':  (0.84, 0.92, 0.98),
                'shin': 36.0,
            }
            new_meshes.append((bytes(vb32), nv, idxs, nmat))
            upgraded_34 += 1
            continue

        # C. Seafloor reef boulders (tex 122, uniform-white opaque sh=0x04) -> smooth normals + DOA4 sh=0x34!
        if sh == 0x04 and t0 == 122 and t0 in norm_tex_ids and mat.get('alpha_mode', 0) == 0 and not is_dyn:
            verts = _compute_smooth_normals_from_sh04(vb, nv, idxs)
            tangs = _compute_orthonormal_tangents(verts, idxs)
            vb32 = bytearray(nv * 32)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI6eI', vb32, vi * 32, x, y, z, _pack_hend3n_vec(nx, ny, nz),
                                 uf, vf, uf, vf, uf, vf, tangs[vi])
            n_tid, c_tid = norm_tex_ids[t0]
            nmat = dict(mat)
            nmat['shader'] = 0x34
            nmat['tex1'] = c_tid
            nmat['tex2'] = n_tid
            nmat['lit'] = {
                'diff': (0.92, 1.02, 1.08),
                'spec': (0.45, 0.55, 0.62),
                'amb':  (0.86, 0.98, 1.06),
                'shin': 24.0,
            }
            new_meshes.append((bytes(vb32), nv, idxs, nmat))
            upgraded_34 += 1
            continue

        # D. Seafloor ocean sand (tex 121, uniform-white opaque sh=0x04) -> smooth normals + DOA4 sh=0x22!
        if sh == 0x04 and t0 == 121 and mat.get('alpha_mode', 0) == 0 and not is_dyn:
            verts = _compute_smooth_normals_from_sh04(vb, nv, idxs)
            vb24 = bytearray(nv * 24)
            detail_scale = 5.0
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                struct.pack_into('>3fI4e', vb24, vi * 24, x, y, z, _pack_hend3n_vec(nx, ny, nz),
                                 _clamp_f16(u), _clamp_f16(v),
                                 _clamp_f16(u * detail_scale), _clamp_f16(v * detail_scale))
            nmat = dict(mat)
            nmat['shader'] = 0x22
            nmat['tex1'] = seafloor_detail_tid
            nmat['lit'] = {
                'diff': (0.94, 1.02, 1.06),
                'spec': (0.32, 0.38, 0.42),
                'amb':  (0.88, 0.96, 1.02),
                'shin': 16.0,
            }
            new_meshes.append((bytes(vb24), nv, idxs, nmat))
            upgraded_22 += 1
            continue

        new_meshes.append((vb, nv, idxs, mat))

    merged_meshes[:] = new_meshes
    log(f"  [SEA HD Remaster] {replaced} upscaled textures (+mips), +{len(norm_tex_ids)*2+2} PBR maps; "
          f"sh=0x0C arch/env={upgraded_0c}, sh=0x34 normal={upgraded_34}, sh=0x22 sand={upgraded_22}")
