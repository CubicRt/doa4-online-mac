"""Frozen Peaks (both levels) with upscaled pictures: what the upscaler gets, and what is made of its answers."""
import struct
from types import SimpleNamespace

import numpy as np
from PIL import Image

from . import hd_bc as bhd
from .doa4_stage import (_clamp_f16, _compute_orthonormal_tangents, _pack_hend3n_vec, _subdivide_strip_loop, _unpack_sh20_verts,
                         _unswizzle_xbox1)


# Textures that stay 1024px wide/tall (hero floors, primary cliffs, icicle walls, skies)
GL1_HERO_1024 = {129, 130, 132, 133, 138, 149, 152, 159}
GL2_HERO_1024 = {129, 130, 137, 142, 160, 165}

# Seamless tiling textures (wrap-padded before Real-ESRGAN so zero tiling seams ever appear)
GL1_TILING = {129, 131, 132, 135, 138, 139, 140, 141, 143, 144, 145, 146, 147, 148, 149, 150, 151, 152, 153, 155, 156, 157}
GL2_TILING = {129, 130, 131, 132, 133, 134, 137, 138, 139, 140, 142, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166}

# Soft shadow decals / flat solid colors: skip heavy Real-ESRGAN hallucination
GL1_SKIP = {101, 102, 103, 104, 113, 114, 128, 160, 162}
GL2_SKIP = {144}
GL2_LANCZOS = {100}

# Tangent-space normal map specs (bump_strength, cavity_strength, max_dim)
# Applied to sh=0x20 glacial cliffs, boulders, icicle walls, and cave rock via native DOA4 sh=0x34!
GL1_NORMAL_SPECS = {
    130: (3.2, 0.16, 384),  # snow-topped boulders
    132: (3.4, 0.18, 256),  # dark cliff walls
    133: (3.2, 0.16, 256),  # snowy alpine crag
    134: (3.0, 0.15, 256),  # cliff face B
    136: (3.0, 0.15, 256),  # mossy snow boulder A
    137: (3.0, 0.15, 256),  # mossy snow boulder B
    138: (3.4, 0.18, 256),  # rocky tundra cliff
    140: (2.8, 0.14, 256),  # stone ledge
    149: (3.2, 0.14, 384),  # frozen waterfall / icicle wall
    150: (3.0, 0.16, 256),  # alpine peak rock
    152: (3.2, 0.16, 256),  # distant rocky ridge
    153: (2.6, 0.12, 256),  # icicle column wall
    156: (2.8, 0.12, 256),  # vertical ice wall
}
GL2_NORMAL_SPECS = {
    129: (3.0, 0.12, 256),  # hero breakable blue ice crystal shafts (smooth snowy base -> crisp ice facets!)
    131: (3.4, 0.18, 256),  # dark cave cliff A
    132: (3.2, 0.16, 256),  # dark cave cliff B
    135: (3.2, 0.16, 256),  # snow boulder
    136: (3.2, 0.16, 256),  # alpine rock crag
    142: (3.4, 0.18, 384),  # main Blue Cave rock+icicle cliff
    157: (2.8, 0.14, 256),  # sculpted ice cavern wall A
    158: (3.2, 0.16, 256),  # rock+icicle cave arch
    159: (2.8, 0.14, 256),  # vertical icicle drapes
    160: (3.0, 0.14, 384),  # dense blue-ice stalactite wall
    162: (2.8, 0.14, 256),  # ice wall transition
    163: (3.2, 0.16, 256),  # upper cave rock
    165: (3.2, 0.15, 384),  # hero frozen waterfall wall
    166: (3.0, 0.14, 256),  # ice-rock seam wall
}


def make_snow_microsparkle_detail(size=512):
    """Seamless crystalline alpine snow micro-grain + wind-drift detail map for GL1 sh=0x22 layer[1].
    Centered bright (~0.975) with subtle crisp diamond snow-crystal glints so snow stays luminous."""
    rng = np.random.default_rng(20261223)
    fy = np.fft.fftfreq(size)[:, None]
    fx = np.fft.fftfreq(size)[None, :]
    fr = np.sqrt(fx * fx + fy * fy)

    def band(f_lo, f_hi, seed):
        r = np.random.default_rng(2000 + seed)
        phase = np.exp(2j * np.pi * r.random((size, size)))
        w = np.exp(-0.5 * ((fr - 0.5 * (f_lo + f_hi)) / max(1e-4, 0.35 * (f_hi - f_lo))) ** 2)
        w[0, 0] = 0.0
        v = np.fft.ifft2(phase * w).real
        return v / (np.std(v) + 1e-6)

    fine = band(0.16, 0.44, 1)
    med = band(0.035, 0.13, 2)
    # Wind-scoured snow sastrugi ripples
    drift_w = np.exp(-0.5 * ((fx / 0.018) ** 2 + ((np.abs(fy) - 0.032) / 0.016) ** 2))
    drift_w[0, 0] = 0.0
    drift = np.fft.ifft2(np.exp(2j * np.pi * rng.random((size, size))) * drift_w).real
    drift = drift / (np.std(drift) + 1e-6)

    # Crisp crystalline ice-flake sparkles (~2.2% of pixels)
    glints = (rng.random((size, size)) > 0.978).astype(np.float32) * 0.075

    val = 0.968 + 0.030 * fine + 0.022 * med + 0.020 * drift + glints
    # Crisp glacial cool-white tint (very faint ice-blue in micro-troughs)
    r = np.clip(val * 0.992, 0.82, 1.0)
    g = np.clip(val * 0.998, 0.84, 1.0)
    b = np.clip(val * 1.008, 0.87, 1.0)
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(r * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(g * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(b * 255.0).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def make_ice_floor_detail(size=512):
    """Seamless frosted & micro-scratched glacial ice cavern floor detail map for GL2 sh=0x22 layer[1]."""
    rng = np.random.default_rng(20261224)
    fy = np.fft.fftfreq(size)[:, None]
    fx = np.fft.fftfreq(size)[None, :]
    fr = np.sqrt(fx * fx + fy * fy)

    def band(f_lo, f_hi, seed):
        r = np.random.default_rng(3000 + seed)
        phase = np.exp(2j * np.pi * r.random((size, size)))
        w = np.exp(-0.5 * ((fr - 0.5 * (f_lo + f_hi)) / max(1e-4, 0.35 * (f_hi - f_lo))) ** 2)
        w[0, 0] = 0.0
        v = np.fft.ifft2(phase * w).real
        return v / (np.std(v) + 1e-6)

    frost = band(0.10, 0.32, 1)
    veins_a = band(0.025, 0.075, 2)
    veins_b = band(0.035, 0.095, 3)
    # Sharp bright hairline frost cracks where veins cross zero!
    cracks = np.exp(-((veins_a * 4.2) ** 2)) * 0.055 + np.exp(-((veins_b * 5.0) ** 2)) * 0.045
    val = 0.945 + 0.034 * frost + cracks
    r = np.clip(val * 0.965, 0.78, 1.0)
    g = np.clip(val * 0.995, 0.82, 1.0)
    b = np.clip(val * 1.025, 0.86, 1.0)
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(r * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(g * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(b * 255.0).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def make_glacial_env_map(size=256):
    """Crisp Blue Cave glacial ice / alpine sky sphere environment reflection map for DOA4 sh=0x0C
    (gives GL2's 5 hero ice crystals & glacial ice pool authentic Xbox 360 specular ice sheen!)."""
    y = np.linspace(0.0, 1.0, size, dtype=np.float32)[:, None]
    x = np.linspace(0.0, 1.0, size, dtype=np.float32)[None, :]
    # Upper: cool cerulean-ice skylight -> lower: deep icy blue cavern bounce (never blows out snowy crystal bases!)
    r = 0.24 + 0.36 * np.exp(-((y - 0.18) / 0.24) ** 2) - 0.14 * np.clip((y - 0.55) * 2.0, 0.0, 1.0)
    g = 0.48 + 0.28 * np.exp(-((y - 0.22) / 0.28) ** 2) - 0.10 * np.clip((y - 0.60) * 1.8, 0.0, 1.0)
    b = 0.74 + 0.18 * np.exp(-((y - 0.25) / 0.35) ** 2)
    # Two crisp icy skylight highlights (upper cave opening + frozen bounce)
    s1 = np.exp(-((x - 0.36) ** 2 + (y - 0.24) ** 2) / 0.008) * 0.42
    s2 = np.exp(-((x - 0.72) ** 2 + (y - 0.38) ** 2) / 0.012) * 0.24
    r = np.clip(r + s1 + s2, 0.0, 1.0)
    g = np.clip(g + s1 * 1.02 + s2 * 1.04, 0.0, 1.0)
    b = np.clip(b + s1 * 1.05 + s2 * 1.08, 0.0, 1.0)
    # Subtle alpha ~56/255 gives glassy blue crystal sheen while keeping the snowy base seamless with the collar!
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[:, :, 0] = np.round(r * 255.0).astype(np.uint8)
    out[:, :, 1] = np.round(g * 255.0).astype(np.uint8)
    out[:, :, 2] = np.round(b * 255.0).astype(np.uint8)
    out[:, :, 3] = 56
    return out


def plan(made):
    """`sent`: name -> picture for the upscaler; the rest is what _pack needs to put the answers back."""
    dedup_tex, (map1, map2) = made.textures, made.maps
    used_dedup_tids = sorted({m[3]['tex0'] for m in made.meshes if m[3]['tex0'] < len(dedup_tex)})
    # Map deduplicated texture indices back to hero/tiling/skip/normal metadata
    hero_dedup = {map1[t] for t in GL1_HERO_1024 if t < len(map1)} | {map2[t] for t in GL2_HERO_1024 if t < len(map2)}
    tiling_dedup = {map1[t] for t in GL1_TILING if t < len(map1)} | {map2[t] for t in GL2_TILING if t < len(map2)}
    skip_dedup = {map1[t] for t in GL1_SKIP if t < len(map1)} | {map2[t] for t in GL2_SKIP if t < len(map2)}
    lanczos_dedup = {map2[t] for t in GL2_LANCZOS if t < len(map2)}
    # Never skip a texture that is ALSO used as a real non-skip texture in the other tier
    skip_dedup -= (hero_dedup | tiling_dedup)

    normal_dedup = {}  # dedup_tid -> (bstr, cstr, max_dim)
    for t, spec in GL1_NORMAL_SPECS.items():
        if t < len(map1):
            normal_dedup[map1[t]] = spec
    for t, spec in GL2_NORMAL_SPECS.items():
        if t < len(map2):
            prev = normal_dedup.get(map2[t])
            if prev is None or spec[2] > prev[2]:
                normal_dedup[map2[t]] = spec

    decoded = {}
    pad_info = {}
    sent = {}
    for tid in used_dedup_tids:
        fmt, w, h, data = dedup_tex[tid]
        if isinstance(data, list) or w < 16 or h < 16:
            continue
        # Only upscale real XPR0 stage textures (skip procedural white/snowflake/breath/footprint/flare)
        if w == 512 and h == 512 and fmt == 0x06:
            # White rabbit (pdg01) 512x512 BGRA atlas -> crisp 2x Real-ESRGAN to 1024x1024?
            # Actually pdg01 is already linear BGRA (not Xbox1 swizzled!), skip swizzled decode here.
            continue
        rgba = bhd.decode_doa2u_tex(fmt, w, h, data, _unswizzle_xbox1)
        decoded[tid] = (fmt, w, h, rgba)
        if tid in skip_dedup or tid in lanczos_dedup:
            continue

        cap = 1024 if tid in hero_dedup else 512
        tw = min(cap, max(w * 2, min(cap, w * 4)))
        th = min(cap, max(h * 2, min(cap, h * 4)))
        # Keep power-of-two dimensions cleanly
        tw = 1 << int(round(np.log2(max(16, tw))))
        th = 1 << int(round(np.log2(max(16, th))))

        has_alpha = (fmt in (0x0E, 0x0F)) or (fmt == 0x06 and int(rgba[:, :, 3].min()) < 250)
        work_rgb = bhd._inpaint_alpha_rgb(rgba) if has_alpha else rgba[:, :, :3]
        if tid in tiling_dedup:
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
    return SimpleNamespace(sent=sent, decoded=decoded, pad_info=pad_info, skip_dedup=skip_dedup, lanczos_dedup=lanczos_dedup,
                           tiling_dedup=tiling_dedup, normal_dedup=normal_dedup)


def _pack(p, pictures, cryst_tid):
    """The stage's new pictures, its normal and cavity maps and its three made pictures, from a plan and the finished
    pictures. `cryst_tid`: the picture of the big ice crystals."""
    sent, decoded, pad_info = p.sent, p.decoded, p.pad_info
    skip_dedup, lanczos_dedup, tiling_dedup, normal_dedup = p.skip_dedup, p.lanczos_dedup, p.tiling_dedup, p.normal_dedup
    hd_tex_overrides = {}
    hd_rgba_map = {}
    for tid, (fmt, w, h, rgba) in decoded.items():
        if tid in skip_dedup:
            continue
        if tid in lanczos_dedup:
            tw, th = min(512, w * 2), min(512, h * 2)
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
        # Sky textures (0x06 opaque) encode compactly as DXT1 (0x0C) at 1024x512 -> crisp & 4x smaller!
        enc_fmt = 0x0C if (fmt == 0x06 and not has_alpha and tw >= 256) else fmt
        hd_tex_overrides[tid] = bhd.encode_rgba_mips(final_rgba, enc_fmt, max_mips=4)

    # Generate PBR Normal Maps + Cavity Maps for sh=0x34 alpine cliffs, boulders, & icicle walls
    normal_maps = {}
    for tid, (bstr, cstr, max_dim) in normal_dedup.items():
        if tid not in hd_rgba_map:
            continue
        src_rgba = hd_rgba_map[tid]
        sh_, sw_ = src_rgba.shape[:2]
        # Keep power-of-two aspect ratio capped at max_dim (256 or 512)
        nw = 256 if max_dim <= 256 else (512 if sw_ >= sh_ else 256)
        nh = 256 if max_dim <= 256 else (512 if sh_ >= sw_ else 256)
        if sw_ > sh_ * 1.5:
            nw, nh = min(512, max(256, nw)), 256
        elif sh_ > sw_ * 1.5:
            nw, nh = 256, min(512, max(256, nh))
        norm_rgba, cav_rgba = bhd.generate_normal_and_cavity_maps(
            src_rgba, nw, nh, bump_strength=bstr, cavity_strength=cstr, tile=(tid in tiling_dedup)
        )
        norm_tex = bhd.encode_rgba_mips(norm_rgba, 0x06, max_mips=3)
        cav_tex = bhd.encode_rgba_mips(cav_rgba, 0x0C, max_mips=3)
        normal_maps[tid] = (norm_tex, cav_tex)

    # Generate crisp ice-facet normal map for GL2 tex 129 whose bump smoothly fades to flat (128,128,255)
    # across the snowy bottom 24% so the crystal base melts seamlessly into the tex 99 snow collar!
    done = bhd.finished_picture(pictures, sent, cryst_tid)
    if done is not None:
        rgb = np.array(done[0].convert('RGB'), dtype=np.uint8)
        src_rgba = np.dstack([rgb, np.full(rgb.shape[:2], 255, dtype=np.uint8)])
    else:
        src_rgba = decoded[cryst_tid][3]
    norm_rgba, cav_rgba = bhd.generate_normal_and_cavity_maps(
        src_rgba, 128, 256, bump_strength=3.0, cavity_strength=0.12, tile=False
    )
    nh = norm_rgba.shape[0]
    # Taper bottom 24% (y from 0.76..1.0) smoothly to flat neutral normal + white cavity
    y_t = np.linspace(0.0, 1.0, nh, dtype=np.float32)[:, None, None]
    snow_w = np.clip((y_t - 0.74) / 0.16, 0.0, 1.0)
    flat_n = np.array([[[128.0, 128.0, 255.0, 255.0]]], dtype=np.float32)
    flat_c = np.array([[[255.0, 255.0, 255.0, 255.0]]], dtype=np.float32)
    norm_rgba = np.round(norm_rgba.astype(np.float32) * (1.0 - snow_w) + flat_n * snow_w).astype(np.uint8)
    cav_rgba = np.round(cav_rgba.astype(np.float32) * (1.0 - snow_w) + flat_c * snow_w).astype(np.uint8)
    normal_maps[cryst_tid] = (
        bhd.encode_rgba_mips(norm_rgba, 0x06, max_mips=3),
        bhd.encode_rgba_mips(cav_rgba, 0x0C, max_mips=3),
    )

    snow_detail_tex = bhd.encode_rgba_mips(make_snow_microsparkle_detail(512), 0x0C, max_mips=4)
    ice_detail_tex = bhd.encode_rgba_mips(make_ice_floor_detail(512), 0x0C, max_mips=4)
    glacial_env_tex = bhd.encode_rgba_mips(make_glacial_env_map(256), 0x0F, max_mips=2)

    pack = {
        'hd_tex_overrides': hd_tex_overrides,
        'normal_maps': normal_maps,
        'snow_detail_tex': snow_detail_tex,
        'ice_detail_tex': ice_detail_tex,
        'glacial_env_tex': glacial_env_tex,
    }
    return pack


def remaster(made, pictures, log):
    """Upgrade Frozen Peaks (dual-tier GL1 Upper + GL2 Lower) to DOA4 Xbox 360 HD quality:
    1. Replace all used GL1+GL2 textures with GPU Real-ESRGAN upscaled + full X360 mipmap chains.
    2. Upgrade GL1 deformable snow floor (tex 129) & GL2 ice/snow floors (tex 137/130) to DOA4 sh=0x22
       (crystalline snow micro-sparkle / frosted ice detail + LIVE FIGHTER SHADOWS).
    3. Upgrade glacial cliffs, boulders, icicle walls & cave arches to native DOA4 sh=0x34
       (tangent-space ARGB8888 normal maps + subtle cavity AO + specular + TANG0).
    4. Upgrade GL2's 5 hero breakable ice crystals (tex 129/127) & GL1 ice pool (tex 158) to DOA4 sh=0x0C
       (glossy glacial cavern/alpine sky sphere environment reflection map).
    5. Apply crease-preserving Loop subdivision to GL1's destructible snowman (obj[152], 0xD2F80001)."""
    dedup_tex, combined_meshes, (map1, map2) = made.textures, made.meshes, made.maps
    pack = _pack(plan(made), pictures, map2[129])

    replaced = 0
    for tid, hd_tex in pack['hd_tex_overrides'].items():
        if tid < len(dedup_tex):
            dedup_tex[tid] = hd_tex
            replaced += 1

    norm_tex_ids = {}
    for base_tid, (norm_tex, cav_tex) in sorted(pack['normal_maps'].items()):
        n_id = len(dedup_tex); dedup_tex.append(norm_tex)
        c_id = len(dedup_tex); dedup_tex.append(cav_tex)
        norm_tex_ids[base_tid] = (n_id, c_id)

    snow_detail_tid = len(dedup_tex); dedup_tex.append(pack['snow_detail_tex'])
    ice_detail_tid  = len(dedup_tex); dedup_tex.append(pack['ice_detail_tex'])
    glacial_env_tid = len(dedup_tex); dedup_tex.append(pack['glacial_env_tex'])

    gl1_snow_tids = {map1[129], map1[139], map1[151]}
    gl2_ice_floor_tids = {map2[137]}
    gl2_snow_floor_tids = {map2[130]}
    gl2_crystal_shaft_tid = map2[129]
    gl2_crystal_collar_tid = map2[99]
    gl2_crystal_env_tids = {map2[127]}
    gl1_ice_env_tids = {map1[158]}

    upgraded_22 = upgraded_34 = upgraded_0c = subdivided_static = 0
    new_meshes = []
    for vb, nv, idxs, mat in combined_meshes:
        sh = mat.get('shader', 0x04)
        t0 = mat.get('tex0', -1)
        tier = mat.get('tier', 0)
        tag = mat.get('custom_tag', 0)

        # A. GL1 destructible snowman (tag=0xD2F80001, sh=0x20): crease-preserving Loop subdivision for round snowballs!
        if sh == 0x20 and tag == 0xD2F80001 and nv < 1500 and not mat.get('dedicated_vb'):
            verts = _unpack_sh20_verts(vb, nv)
            verts, cur_idxs = _subdivide_strip_loop(verts, idxs, smooth_strength=0.78)
            nv_new = len(verts)
            vb20 = bytearray(nv_new * 20)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                struct.pack_into('>3fI2e', vb20, vi * 20, x, y, z, _pack_hend3n_vec(nx, ny, nz), _clamp_f16(u), _clamp_f16(v))
            new_meshes.append((bytes(vb20), nv_new, cur_idxs, mat))
            subdivided_static += 1
            continue

        # B. GL1 deformable snow floor & GL2 glacial ice/snow floors -> DOA4 sh=0x22 (micro-detail + LIVE SHADOWS!)
        is_gl1_snow = (sh == 0x20 and tier == 1 and t0 in gl1_snow_tids and tag != 0xD2F80001)
        is_gl2_ice  = (sh == 0x20 and tier == 2 and t0 in gl2_ice_floor_tids)
        is_gl2_snow = (sh == 0x20 and tier == 2 and t0 in gl2_snow_floor_tids)
        if is_gl1_snow or is_gl2_ice or is_gl2_snow:
            has_sentinel = (tag == 0xD2F90019)
            vb24 = bytearray(nv * 24)
            detail_scale = 5.5 if is_gl1_snow else (4.5 if is_gl2_ice else 5.0)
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
            nmat['tex1'] = ice_detail_tid if is_gl2_ice else snow_detail_tid
            if is_gl1_snow:
                nmat['lit'] = {'diff': (1.03, 1.06, 1.10), 'spec': (0.18, 0.21, 0.25), 'amb': (1.02, 1.06, 1.11), 'shin': 14.0}
            elif is_gl2_ice:
                nmat['lit'] = {'diff': (0.98, 1.04, 1.10), 'spec': (0.64, 0.72, 0.80), 'amb': (0.90, 0.98, 1.06), 'shin': 34.0}
            else:
                nmat['lit'] = {'diff': (0.96, 1.00, 1.05), 'spec': (0.34, 0.40, 0.46), 'amb': (0.90, 0.96, 1.04), 'shin': 16.0}
            new_meshes.append((bytes(vb24), nv, idxs, nmat))
            upgraded_22 += 1
            continue

        # C. GL2 hero breakable ice crystals (tex 129/127) & GL1 ice pool (tex 158) -> DOA4 sh=0x0C Glacial Env Reflection!
        if sh == 0x20 and ((tier == 2 and t0 in gl2_crystal_env_tids) or (tier == 1 and t0 in gl1_ice_env_tids)) and not mat.get('dedicated_vb'):
            verts = _unpack_sh20_verts(vb, nv)
            vb24 = bytearray(nv * 24)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI4e', vb24, vi * 24, x, y, z, _pack_hend3n_vec(nx, ny, nz), uf, vf, uf, vf)
            nmat = dict(mat)
            nmat['shader'] = 0x0C
            nmat['tex1'] = glacial_env_tid
            nmat['lit'] = {
                'diff': (0.78, 0.85, 0.92),
                'spec': (0.56, 0.65, 0.75),
                'amb':  (0.72, 0.80, 0.88),
                'shin': 42.0,
            }
            new_meshes.append((bytes(vb24), nv, idxs, nmat))
            upgraded_0c += 1
            continue

        # D. Glacial cliffs, boulders, icicle walls & cave rock -> DOA4 sh=0x34 Tangent-Space Normal Map!
        if sh == 0x20 and t0 in norm_tex_ids and not mat.get('dedicated_vb'):
            verts = _unpack_sh20_verts(vb, nv)
            tangs = _compute_orthonormal_tangents(verts, idxs)
            vb32 = bytearray(nv * 32)
            for vi, (x, y, z, nx, ny, nz, u, v) in enumerate(verts):
                npk = _pack_hend3n_vec(nx, ny, nz)
                uf, vf = _clamp_f16(u), _clamp_f16(v)
                struct.pack_into('>3fI6eI', vb32, vi * 32, x, y, z, npk, uf, vf, uf, vf, uf, vf, tangs[vi])
            n_tid, c_tid = norm_tex_ids[t0]
            nmat = dict(mat)
            nmat['shader'] = 0x34
            nmat['tex1'] = c_tid
            nmat['tex2'] = n_tid
            if tier == 2 and t0 == gl2_crystal_shaft_tid:
                # Match GL2 crystal shaft snow-base luminance identically to tex 99 snow collar!
                nmat['lit'] = {'diff': (0.94, 1.00, 1.06), 'spec': (0.64, 0.72, 0.82), 'amb': (0.86, 0.94, 1.02), 'shin': 36.0}
            elif tier == 2:
                nmat['lit'] = {'diff': (0.96, 1.02, 1.08), 'spec': (0.56, 0.64, 0.74), 'amb': (0.84, 0.94, 1.04), 'shin': 28.0}
            else:
                # Match GL1 sh=0x22 snow-plateau luminance so snowy boulder outcrops blend seamlessly with surrounding snow!
                nmat['lit'] = {'diff': (0.90, 0.93, 0.97), 'spec': (0.34, 0.38, 0.44), 'amb': (0.85, 0.89, 0.95), 'shin': 22.0}
            new_meshes.append((bytes(vb32), nv, idxs, nmat))
            upgraded_34 += 1
            continue

        # E. GL2 crystal snow base collar (tex 99, sh=0x20 alpha_mode=2): match exact diffuse/ambient to crystal shaft (tex 129)!
        if sh == 0x20 and tier == 2 and t0 == gl2_crystal_collar_tid:
            nmat = dict(mat)
            nmat['lit'] = {'diff': (0.94, 1.00, 1.06), 'spec': (0.24, 0.28, 0.34), 'amb': (0.86, 0.94, 1.02), 'shin': 16.0}
            new_meshes.append((vb, nv, idxs, nmat))
            continue

        new_meshes.append((vb, nv, idxs, mat))

    combined_meshes[:] = new_meshes
    log(f"  [GL HD Remaster] {replaced} Real-ESRGAN textures (+mips), +{len(norm_tex_ids)*2+3} PBR maps; "
          f"sh=0x22 snow/ice={upgraded_22}, sh=0x34 normal={upgraded_34}, sh=0x0C ice_env={upgraded_0c}, "
          f"subdivided_snowman={subdivided_static}")
