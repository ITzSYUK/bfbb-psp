"""Offline merger of provably static decorative SIMP props ("PSB1", chunk 0x00505354).

Analyzes the full HIP LINK/GRUP graph and HOP/BOOT asset tables to identify SIMP
entities that:
  - are visible at reset (flags & 1), non-animated (animListID absent from ANIM/ALST/ATBL),
  - have zero incoming or outgoing LINKs (including paramWidgetAssetID/chkAssetID),
  - do not belong to any GRUP,
  - have no special flags (moreFlags & 0x28 == 0, sflags & 0x1C == 0),
  - have positive scale, opaque seeThru (>= 0.99), and direct non-skinned opaque MODL
    whose textures are opaque (no alpha blending order dependency).

All triangles of qualifying SIMPs are transformed into world space using the exact
xMat3x3Euler(ang) * scale + pos formula from xMath3.cpp / xEnt.cpp, grouped by
(32x32m spatial cell, material/texture), Morton-sorted, and packed as PSP1 v3
meshes with offline WorldStrip tables into a single PSB1 extension chunk attached
to the scene's first JSP RpClump.

Original SIMP assets in scene.HIP stay 100% untouched (IDs, collision, xGrid, CCOL).
At runtime, zEntSimpleObj_MgrInit skips adding merged SIMP IDs to sMgrList while
still calling xEntUpdate(..., 0.0f) for collision/grid registration, and iEnvRender
draws the merged world-space PSB1 batches in the static world pass.
"""

from __future__ import annotations

import math
import struct
from collections import defaultdict

try:
    from . import ps2_geometry as pg
    from . import ps2_texture as pt
    from .rw_stream import children, sections, single
except ImportError:
    import ps2_geometry as pg
    import ps2_texture as pt
    from rw_stream import children, sections, single

PSP_SIMP_BATCH_CHUNK = 0x00505354
PSP_SIMP_BATCH_MAGIC = b"PSB1"
PSP_SIMP_BATCH_VERSION = 1
PSP_SIMP_FLAG_DOUBLE_SIDED = 1
PSP_SIMP_FLAG_HAS_TEXTURE = 2
PSP_SIMP_FLAG_ALPHA_CUTOUT = 4

# xEvent.h constants for provably render-inert CollisionOff-only GRUP detection
_EVENT_COLLISION_OFF = 84
_EVENT_SCENE_BEGIN = 87

# Textures with special depth bias / glow / water / edge-transition semantics that must never
# be merged as cutout batches even when PIPT == 0.
_CUTOUT_BLACKLIST_SUBSTRS = (
    "glow",
    "beam",
    "water",
    "caustic",
    "edgetrans",
    "shady_sign",
    "frozen",
    "start_line",
    "trans",
    "shadow",
    "glass",
    "window",
)

# xStrHash("trailer_hitch")
_TRAILER_HITCH_HASH = 0x0B0FA1E5  # also checked dynamically by name


def _xstr_hash(s: str) -> int:
    h = 0
    for ch in s.encode("ascii"):
        c = ch - 32 if 97 <= ch <= 122 else ch
        h = (c + h * 131) & 0xFFFFFFFF
    return h


_TRAILER_HITCH_ID = _xstr_hash("trailer_hitch")


def _xmat3x3_euler(yaw: float, pitch: float, roll: float):
    """Exact mirror of external/bfbb-zcanann/src/SB/Core/x/xMath3.cpp::xMat3x3Euler."""
    sy, cy = math.sin(yaw), math.cos(yaw)
    sp, cp = math.sin(pitch), math.cos(pitch)
    sr, cr = math.sin(roll), math.cos(roll)
    rx = (cy * cr) + (sr * (sy * sp))
    ry = cp * sr
    rz = (-sy * cr) + (sr * (cy * sp))
    ux = (-cy * sr) + (cr * (sy * sp))
    uy = cp * cr
    uz = (sy * sr) + (cr * (cy * sp))
    ax = sy * cp
    ay = -sp
    az = cy * cp
    return (rx, ry, rz), (ux, uy, uz), (ax, ay, az)


def _extract_modl_static_meshes(
    clump_blob: bytes,
    opaque_tex_names: set[str],
    cutout_tex_names: set[str] | None = None,
) -> list[dict] | None:
    """Extract renderable static opaque meshes from a converted PSP MODL clump.

    Returns list of {tex_name, filter_addr, rgba, expanded, has_tex, all_black_prelit}
    or None if the MODL is ineligible (multi-atomic, skinned, MatFX, translucent, non-identity frame).
    """
    try:
        clump = single(list(sections(clump_blob)), 0x10)
    except Exception:
        return None
    parts = children(clump_blob, clump)
    atomics = [p for p in parts if p.kind == 0x14]
    if len(atomics) != 1:
        return None
    ast = single(children(clump_blob, atomics[0]), 0x01)
    fidx, gidx, aflags, _ = struct.unpack_from("<4I", clump_blob, ast.start)
    if not (aflags & 4):
        return None
    # Check atomic extension for MatFX (0x120) or custom pipeline
    aext = [c for c in children(clump_blob, atomics[0]) if c.kind == 0x03]
    if aext:
        for ec in children(clump_blob, aext[0]):
            if ec.kind in (0x120, 0x134, 0x11F):
                return None

    # Note: for single-atomic non-skinned MODLs, iModelRender() overwrites frame->ltm directly
    # with ent->model->Mat (ignoring any authoring FrameList pose stored in the DFF).

    gl = single(parts, 0x1A)
    geoms = [c for c in children(clump_blob, gl) if c.kind == 0x0F]
    if not (0 <= gidx < len(geoms)):
        return None
    gsec = geoms[gidx]
    gp = children(clump_blob, gsec)
    ginfo = single(gp, 0x01)
    mat_sec = single(gp, 0x08)
    gext = single(gp, 0x03)

    gflags, ntris, nverts, nmorphs = struct.unpack_from("<4I", clump_blob, ginfo.start)
    if nmorphs != 1 or ntris == 0 or nverts == 0:
        return None

    # Reject skinned or special-pipeline geometries
    psp1_sec = None
    for ec in children(clump_blob, gext):
        if ec.kind in (0x116, 0x120, 0x134, pg.PSP_BAKED_SKIN_CHUNK):
            return None
        if ec.kind == pg.PSP_GU_GEOM_CHUNK:
            psp1_sec = ec
    if psp1_sec is None:
        return None

    # Parse all materials in MaterialList (respecting shared material index refs)
    mp = children(clump_blob, mat_sec)
    mst = single(mp, 0x01)
    num_mats = struct.unpack_from("<I", clump_blob, mst.start)[0]
    if num_mats == 0:
        return None
    mat_chunks = [c for c in mp if c.kind == 0x07]
    mats: list[dict] = []
    chunk_cur = 0
    for i in range(num_mats):
        ref = struct.unpack_from("<i", clump_blob, mst.start + 4 + i * 4)[0] if mst.start + 4 + (i + 1) * 4 <= mst.end else -1
        if ref >= 0 and ref < len(mats):
            mats.append(mats[ref])
            continue
        if chunk_cur >= len(mat_chunks):
            return None
        mc = mat_chunks[chunk_cur]
        chunk_cur += 1
        mcp = children(clump_blob, mc)
        # Reject MatFX material extension
        mext = [c for c in mcp if c.kind == 0x03]
        if mext:
            for mec in children(clump_blob, mext[0]):
                if mec.kind == 0x120:
                    return None
        ms = single(mcp, 0x01)
        _, r, g, b, al, _, is_tex = struct.unpack_from("<I4BII", clump_blob, ms.start)
        if al < 255:
            return None  # translucent material -> keep original draw order
        tname = ""
        faddr = 0
        has_tex = False
        if is_tex:
            for tc in mcp:
                if tc.kind == 0x06:
                    tp = children(clump_blob, tc)
                    faddr = struct.unpack_from("<I", clump_blob, single(tp, 0x01).start)[0]
                    strs = [c for c in tp if c.kind == 0x02]
                    if strs:
                        tname = clump_blob[strs[0].start : strs[0].end].split(b"\x00", 1)[0].decode("latin1", "replace")
                    has_tex = bool(tname)
                    break
        is_cutout = False
        if has_tex:
            tl = tname.lower()
            if tl in opaque_tex_names:
                is_cutout = False
            elif cutout_tex_names and tl in cutout_tex_names:
                is_cutout = True
            else:
                return None  # alpha texture or texture outside scene HOP -> skip for 100% safety
        mats.append({"tex_name": tname, "filter_addr": faddr, "rgba": (r, g, b, al), "has_tex": has_tex, "is_cutout": is_cutout})

    # Detect all-black prelit on lit rigid props (exact match to prepare_static_lighting)
    all_black_prelit = False
    if (gflags & 0x20) and (gflags & 0x08):
        pos = ginfo.start + 16
        all_black_prelit = all(
            clump_blob[pos + i * 4] == 0
            and clump_blob[pos + i * 4 + 1] == 0
            and clump_blob[pos + i * 4 + 2] == 0
            for i in range(nverts)
        )

    # Unpack PSP1 meshes (supports v1/v2/v3 28B, v4 16B, v5 24B float, and v6 20B compact)
    pblob = clump_blob[psp1_sec.start : psp1_sec.end]
    magic, pver, mcount, stride = struct.unpack_from("<4s3I", pblob, 0)
    if magic != pg.PSP_GU_GEOM_MAGIC or mcount == 0 or pver not in (1, 2, 3, 4, 5, 6):
        return None
    if pver in (4, 5, 6):
        all_black_prelit = False  # Already baked offline into vertex RGB

    out_meshes: list[dict] = []
    for mi in range(mcount):
        unpacked = pg.unpack_psp1_mesh_to_v28(pblob, pver, stride, mi)
        if unpacked is None:
            return None
        mat_idx, expanded = unpacked
        if mat_idx >= len(mats):
            return None
        if any(expanded[o + 11] < 252 for o in range(0, len(expanded), pg.PSP_GU_VERTEX_SIZE)):
            return None  # vertex-alpha geometry depends on blend draw order
        m = mats[mat_idx]
        out_meshes.append(
            {
                "tex_name": m["tex_name"],
                "filter_addr": m["filter_addr"],
                "rgba": m["rgba"],
                "has_tex": m["has_tex"],
                "is_cutout": m["is_cutout"],
                "expanded": expanded,
                "all_black_prelit": all_black_prelit,
            }
        )
    return out_meshes


def _transform_expanded_mesh(
    expanded: bytes,
    right: tuple[float, float, float],
    up: tuple[float, float, float],
    at: tuple[float, float, float],
    pos: tuple[float, float, float],
    rgb_mult: tuple[float, float, float],
    all_black_prelit: bool,
) -> bytes:
    """Transform 28-byte PSP1 vertices into world space (positions, normals, and tint)."""
    stride = pg.PSP_GU_VERTEX_SIZE
    nv = len(expanded) // stride
    out = bytearray(nv * stride)
    rx, ry, rz = right
    ux, uy, uz = up
    ax, ay, az = at
    tx, ty, tz = pos
    mr, mg, mb = rgb_mult
    # Normalize basis vectors for normal transform (inverse-transpose for non-uniform scale)
    sx2 = rx * rx + ry * ry + rz * rz
    sy2 = ux * ux + uy * uy + uz * uz
    sz2 = ax * ax + ay * ay + az * az
    inv_sx = 1.0 / sx2 if sx2 > 1e-8 else 1.0
    inv_sy = 1.0 / sy2 if sy2 > 1e-8 else 1.0
    inv_sz = 1.0 / sz2 if sz2 > 1e-8 else 1.0
    nrx, nry, nrz = rx * inv_sx, ry * inv_sx, rz * inv_sx
    nux, nuy, nuz = ux * inv_sy, uy * inv_sy, uz * inv_sy
    nax, nay, naz = ax * inv_sz, ay * inv_sz, az * inv_sz

    do_tint = abs(mr - 1.0) > 1e-3 or abs(mg - 1.0) > 1e-3 or abs(mb - 1.0) > 1e-3
    for i in range(nv):
        off = i * stride
        u, v, r, g, b, a, nx_s, ny_s, nz_s, pad, px, py, pz = struct.unpack_from(pg.PSP_GU_VERTEX_FMT, expanded, off)
        wx = px * rx + py * ux + pz * ax + tx
        wy = px * ry + py * uy + pz * ay + ty
        wz = px * rz + py * uz + pz * az + tz

        # Transform normal to world space
        fnx = nx_s / 127.0
        fny = ny_s / 127.0
        fnz = nz_s / 127.0
        wnx = fnx * nrx + fny * nux + fnz * nax
        wny = fnx * nry + fny * nuy + fnz * nay
        wnz = fnx * nrz + fny * nuz + fnz * naz
        nlen = math.sqrt(wnx * wnx + wny * wny + wnz * wnz)
        if nlen > 1e-6:
            inv_l = 1.0 / nlen
            wnx *= inv_l
            wny *= inv_l
            wnz *= inv_l
        else:
            wnx, wny, wnz = 0.0, 1.0, 0.0

        if all_black_prelit:
            d = wnx * 0.28 + wny * 0.82 + wnz * 0.50
            if d < 0.0:
                d = 0.0
            lit = min(255, int((0.58 + 0.42 * d) * 255.0 + 0.5))
            r = g = b = lit
        if do_tint:
            r = min(255, max(0, int(r * mr + 0.5)))
            g = min(255, max(0, int(g * mg + 0.5)))
            b = min(255, max(0, int(b * mb + 0.5)))

        struct.pack_into(
            pg.PSP_GU_VERTEX_FMT,
            out,
            off,
            u,
            v,
            r,
            g,
            b,
            a,
            pg._clamp_s8(wnx),
            pg._clamp_s8(wny),
            pg._clamp_s8(wnz),
            0,
            wx,
            wy,
            wz,
        )
    return bytes(out)


def build_simp_batch_chunk(
    hip_parsed: dict,
    hop_parsed: dict,
    converted_hop_payloads: dict[int, bytes],
    *,
    boot_anim_ids: set[int] | None = None,
    boot_opaque_tex_names: set[str] | None = None,
    boot_pipe_flags: dict[int, int] | None = None,
    cell_size: float = 20.0,
    max_tris_per_batch: int = 2000,
    offline_strips: bool = True,
    compact_verts: bool = False,
    compact_v6: bool = False,
    allow_cutout: bool = False,
    version: int = pg.RW_DEFAULT_VERSION,
) -> tuple[bytes | None, dict]:
    """Build optional PSB1 (0x00505354) extension merging provably static decorative SIMPs."""
    # 1. Collect all ANIM/ALST/ATBL IDs across HIP, HOP, and BOOT
    anim_ids: set[int] = set(boot_anim_ids or ())
    for parsed in (hip_parsed, hop_parsed):
        for aid in parsed["asset_order"]:
            if parsed["assets"][aid]["type"] in ("ANIM", "ALST", "ATBL"):
                anim_ids.add(aid)

    # 1b. Collect non-default PIPT PipeFlags (additive/alpha blend, CULL_NONE, ZWRITE_OFF, NO_FOG,
    #     custom lighting, alpha compare). Ignore only alpha sort layer bits 0xF80000.
    nondefault_pipe_models: set[int] = {
        mid for mid, pf in (boot_pipe_flags or {}).items() if (pf & ~0xF80000) != 0
    }
    for parsed in (hop_parsed, hip_parsed):
        for aid in parsed["asset_order"]:
            a = parsed["assets"][aid]
            if a["type"] != "PIPT" or len(a["payload"]) < 4:
                continue
            raw = a["payload"]
            cnt = struct.unpack_from("<I", raw, 0)[0]
            if 4 + cnt * 12 <= len(raw):
                for i in range(cnt):
                    mid, sub_bits, pf = struct.unpack_from("<3I", raw, 4 + i * 12)
                    if (sub_bits & 1) and (pf & ~0xF80000) != 0:
                        nondefault_pipe_models.add(mid)

    # 2. Collect all opaque (and optionally clean alpha-cutout) RWTX texture names in HOP (+ BOOT/PLAT)
    opaque_tex_names: set[str] = set(boot_opaque_tex_names or ())
    cutout_tex_names: set[str] = set()
    for aid in hop_parsed["asset_order"]:
        a = hop_parsed["assets"][aid]
        if a["type"] != "RWTX":
            continue
        blob = converted_hop_payloads.get(aid, b"")
        if not blob:
            continue
        try:
            meta = pt.inspect_psp_rwtx(blob)
        except Exception:
            continue
        tname_l = meta["name"].lower()
        is_op, mid_ratio = pt.psp_rwtx_alpha_stats(blob, meta)
        if is_op:
            opaque_tex_names.add(tname_l)
        elif (
            allow_cutout
            and mid_ratio <= 0.14
            and not any(bad in tname_l for bad in _CUTOUT_BLACKLIST_SUBSTRS)
        ):
            cutout_tex_names.add(tname_l)

    # 3. Collect LODT entries by modelInfoID in HOP (and HIP):
    #    - Models with actual sub-LOD swaps (lodBucket[0..2] != 0) are kept on original LOD path.
    #    - Models with only noRenderDist (lodBucket == 0) CAN be merged safely; we record a
    #      conservative batch max_dist_sq = (max_noRenderDist + 10 + batch_radius)^2.
    lod_has_sub: set[int] = set()
    lod_norender: dict[int, float] = {}
    for parsed in (hop_parsed, hip_parsed):
        for aid in parsed["asset_order"]:
            a = parsed["assets"][aid]
            if a["type"] != "LODT" or len(a["payload"]) < 4:
                continue
            raw = a["payload"]
            cnt = struct.unpack_from("<I", raw, 0)[0]
            # zLODTable entry on disk: baseBucket(4B ID), noRenderDist(4B float), lodBucket[3](12B), lodDist[3](12B) = 32B
            if 4 + cnt * 32 <= len(raw):
                for i in range(cnt):
                    base_id, nr_dist, l0, l1, l2, _d0, _d1, _d2 = struct.unpack_from("<If3I3f", raw, 4 + i * 32)
                    if l0 or l1 or l2:
                        lod_has_sub.add(base_id)
                    elif nr_dist > 0.0 and math.isfinite(nr_dist):
                        lod_norender[base_id] = nr_dist

    # 4. Scan HIP LINK graph and GRUP membership across ALL assets (100% conservative).
    #    Exception: a GRUP that has ZERO external incoming links and whose ONLY own link(s)
    #    are self-targeted SceneBegin(87) -> CollisionOff(84) (e.g. KF02 "NO COLLIDE REF"
    #    with 276 decorative kelp SIMPs) never hides, moves, or modifies rendering.
    referenced_ids: set[int] = set()
    incoming_links: dict[int, list[tuple[int, int, int, int, int]]] = defaultdict(list)
    grup_members_map: dict[int, list[int]] = {}
    grup_own_links: dict[int, list[tuple[int, int, int, int, int]]] = {}
    for aid in hip_parsed["asset_order"]:
        a = hip_parsed["assets"][aid]
        raw = a["payload"]
        at = a["type"]
        if at == "GRUP" and len(raw) >= 12:
            icnt = struct.unpack_from("<H", raw, 8)[0]
            if 12 + icnt * 4 <= len(raw):
                grup_members_map[aid] = [
                    struct.unpack_from("<I", raw, 12 + k * 4)[0] for k in range(icnt)
                ]
            else:
                grup_members_map[aid] = []
            grup_own_links[aid] = []
        if len(raw) >= 8 and struct.unpack_from("<I", raw, 0)[0] == aid:
            link_cnt = raw[5]
            if link_cnt > 0 and link_cnt * 32 <= len(raw) - 8:
                tail = len(raw) - link_cnt * 32
                for k in range(link_cnt):
                    se, de, dst_id, _p0, _p1, _p2, _p3, pw_id, chk_id = struct.unpack_from("<HHI4fII", raw, tail + k * 32)
                    if at == "GRUP":
                        grup_own_links[aid].append((se, de, dst_id, pw_id, chk_id))
                    if dst_id:
                        referenced_ids.add(dst_id)
                        incoming_links[dst_id].append((aid, se, de, pw_id, chk_id))
                    if pw_id:
                        referenced_ids.add(pw_id)
                    if chk_id:
                        referenced_ids.add(chk_id)

    for gid, members in grup_members_map.items():
        inc = incoming_links.get(gid, [])
        own = grup_own_links.get(gid, [])
        is_inert_collision_off_only = (
            len(own) > 0
            and all(
                se == _EVENT_SCENE_BEGIN
                and de == _EVENT_COLLISION_OFF
                and dst_id == gid
                and pw_id == 0
                and chk_id == 0
                for (se, de, dst_id, pw_id, chk_id) in own
            )
            and all(src_aid == gid for (src_aid, _se, _de, _pw, _chk) in inc)
        )
        if not is_inert_collision_off_only:
            referenced_ids.update(members)

    # 5. Cache static MODL extraction
    modl_cache: dict[int, list[dict] | None] = {}

    def get_modl_meshes(mid: int) -> list[dict] | None:
        if mid in modl_cache:
            return modl_cache[mid]
        a = hop_parsed["assets"].get(mid)
        if not a or a["type"] != "MODL":
            modl_cache[mid] = None
            return None
        blob = converted_hop_payloads.get(mid, b"")
        res = (
            _extract_modl_static_meshes(blob, opaque_tex_names, cutout_tex_names if allow_cutout else None)
            if blob
            else None
        )
        modl_cache[mid] = res
        return res

    # 6. Gather qualifying static SIMP instances
    eff_cell_size = min(cell_size, 16.0) if compact_v6 else cell_size
    inv_cell = 1.0 / eff_cell_size
    candidates: list[dict] = []
    for aid in hip_parsed["asset_order"]:
        a = hip_parsed["assets"][aid]
        if a["type"] != "SIMP":
            continue
        raw = a["payload"]
        if len(raw) < 96:
            continue
        ent_id, base_type, link_cnt = struct.unpack_from("<IBB", raw, 0)
        if ent_id != aid or base_type != 0x0B or link_cnt != 0:
            continue
        if aid in referenced_ids:
            continue
        flags, _sub, _pflags, more_flags = struct.unpack_from("<4B", raw, 8)
        if not (flags & 0x01):
            continue
        if more_flags & (0x08 | 0x20):
            continue
        ax, ay, az, px, py, pz, sx, sy, sz = struct.unpack_from("<9f", raw, 20)
        if not all(math.isfinite(v) for v in (ax, ay, az, px, py, pz, sx, sy, sz)):
            continue
        if sx <= 1e-4 or sy <= 1e-4 or sz <= 1e-4:
            continue
        rm, gm, bm, seethru, _sts, mid, anim_id = struct.unpack_from("<5f2I", raw, 56)
        _aspd, _init_anim, _coll_type, sflags = struct.unpack_from("<fIBB", raw, 84)
        if sflags & (0x04 | 0x08 | 0x10):
            continue
        if seethru < 0.99 or not (0.0 <= rm <= 1.05 and 0.0 <= gm <= 1.05 and 0.0 <= bm <= 1.05):
            continue
        if mid == _TRAILER_HITCH_ID:
            continue
        if anim_id != 0 and anim_id in anim_ids:
            continue
        # Skip props with custom PIPT render pipeline flags (additive glow, CULL_NONE, ZWRITE_OFF, NO_FOG, etc.)
        if mid in nondefault_pipe_models:
            continue
        # Skip props with real LOD mesh transitions; allow noRenderDist-only props with conservative max_dist
        if mid in lod_has_sub:
            continue
        nr_dist = lod_norender.get(mid, 0.0)
        meshes = get_modl_meshes(mid)
        if not meshes:
            continue
        # Estimate world-space prop radius to respect psp_prop_default_norender_dist / subpixel_props
        # (prevents tiny distant decorative props from bypassing 38/54m distance culling!)
        max_sc = max(sx, sy, sz)
        local_r = 0.0
        for m in meshes:
            msph = pg._compute_sphere_from_expanded(m["expanded"])
            if msph[3] > local_r:
                local_r = msph[3]
        world_r = local_r * max_sc
        if compact_v6 and world_r > 14.0:
            continue  # Keep giant standalone props out of v6 cell batches (preserves pos_scale <= 32m)
        has_coll = (_coll_type != 0)
        if nr_dist <= 0.0 or nr_dist > 100.0:
            if world_r <= 0.65:
                eff_nr = 38.0
                dist_tier = 0
            elif world_r <= 1.25:
                eff_nr = 54.0
                dist_tier = 1
            elif not has_coll and world_r <= 2.20:
                eff_nr = 66.0
                dist_tier = 2
            else:
                eff_nr = 0.0
                dist_tier = 3
        else:
            if compact_v6:
                # Honor authored zLOD noRenderDist tightly (+4m safety pad) so merged
                # cell batches never draw distant props that the original game culls!
                eff_nr = nr_dist + 4.0
                dist_tier = 0 if eff_nr <= 50.0 else (1 if eff_nr <= 68.0 else (2 if eff_nr <= 90.0 else 3))
            elif world_r <= 1.25:
                eff_nr = max(26.0, nr_dist * 0.75)
                dist_tier = 0 if eff_nr <= 42.0 else 1
            else:
                eff_nr = max(nr_dist * 1.75, nr_dist + 30.0)
                dist_tier = 2 if eff_nr <= 90.0 else 3
        # Build exact world matrix
        r_vec, u_vec, a_vec = _xmat3x3_euler(ax, ay, az)
        r_vec = (r_vec[0] * sx, r_vec[1] * sx, r_vec[2] * sx)
        u_vec = (u_vec[0] * sy, u_vec[1] * sy, u_vec[2] * sy)
        a_vec = (a_vec[0] * sz, a_vec[1] * sz, a_vec[2] * sz)
        cell_key = (int(math.floor(px * inv_cell)), int(math.floor(pz * inv_cell)), dist_tier)
        candidates.append(
            {
                "id": aid,
                "cell": cell_key,
                "meshes": meshes,
                "right": r_vec,
                "up": u_vec,
                "at": a_vec,
                "pos": (px, py, pz),
                "rgb": (rm, gm, bm),
                "nr_dist": eff_nr,
            }
        )

    if len(candidates) < 4:
        return None, {"simp_merged": 0, "simp_batches": 0}

    # Count how many instances share each (cell, mat_key) bucket; only merge SIMPs that
    # genuinely reduce draw calls (at least one bucket has >= 2 instances, and total draws shrink).
    bucket_counts: dict[tuple, int] = defaultdict(int)
    for c in candidates:
        for m in c["meshes"]:
            bkey = (c["cell"], m["tex_name"], m["filter_addr"], m["rgba"], m["has_tex"], m["is_cutout"])
            bucket_counts[bkey] += 1

    # Keep SIMPs whose every mesh joins a multi-instance bucket (or single-mesh SIMPs in shared buckets)
    selected = [
        c for c in candidates
        if all(bucket_counts[(c["cell"], m["tex_name"], m["filter_addr"], m["rgba"], m["has_tex"], m["is_cutout"])] >= 2 for m in c["meshes"])
    ]
    if len(selected) < 4:
        return None, {"simp_merged": 0, "simp_batches": 0}

    # 7. Transform and pack triangles per (cell, material) bucket
    buckets: dict[tuple, bytearray] = defaultdict(bytearray)
    bucket_max_nr: dict[tuple, float] = {}
    for c in selected:
        nr = c["nr_dist"]
        for m in c["meshes"]:
            bkey = (c["cell"], m["tex_name"], m["filter_addr"], m["rgba"], m["has_tex"], m["is_cutout"])
            xformed = _transform_expanded_mesh(
                m["expanded"],
                c["right"],
                c["up"],
                c["at"],
                c["pos"],
                c["rgb"],
                m["all_black_prelit"],
            )
            buckets[bkey].extend(xformed)
            # Track conservative max noRenderDist for this bucket (0.0 = unlimited)
            if bkey not in bucket_max_nr:
                bucket_max_nr[bkey] = nr
            elif bucket_max_nr[bkey] == 0.0 or nr == 0.0:
                bucket_max_nr[bkey] = 0.0
            elif nr > bucket_max_nr[bkey]:
                bucket_max_nr[bkey] = nr

    # Split oversized buckets (> eff_max_tris or > 65535 unique verts)
    eff_max_tris = min(max_tris_per_batch, 1024) if compact_v6 else max_tris_per_batch
    tri_bytes = 3 * pg.PSP_GU_VERTEX_SIZE
    final_batches: list[dict] = []
    # Sort deterministically: opaque first (is_cutout=False), then cutout (is_cutout=True),
    # grouped by material then Morton cell so adjacent draws share textures!
    for bkey, raw_exp in sorted(buckets.items(), key=lambda kv: (kv[0][5], kv[0][1], kv[0][2], kv[0][3], kv[0][0][2], pg._morton2d(kv[0][0][0], kv[0][0][1]))):
        _cell, tname, faddr, rgba, has_tex, is_cutout = bkey
        sorted_exp = bytes(raw_exp)
        ntris = len(sorted_exp) // tri_bytes
        if ntris == 0:
            continue
        # Chunk into <= eff_max_tris pieces
        offset_t = 0
        while offset_t < ntris:
            take = min(eff_max_tris, ntris - offset_t)
            sub = sorted_exp[offset_t * tri_bytes : (offset_t + take) * tri_bytes]
            # Check unique vert cap <= 65535
            while take > 1:
                uverts = {sub[o : o + pg.PSP_GU_VERTEX_SIZE] for o in range(0, len(sub), pg.PSP_GU_VERTEX_SIZE)}
                if len(uverts) <= 65535:
                    break
                take //= 2
                sub = sorted_exp[offset_t * tri_bytes : (offset_t + take) * tri_bytes]
            sph = pg._compute_sphere_from_expanded(sub)
            if compact_v6:
                psp1_chunk = pg._build_psp_gu_geom_chunk_from_packed(
                    [(0, sub)],
                    version,
                    indexed=False,
                    offline_strips=False,
                    merged_sphere=sph,
                    compact=False,
                    world_grid=False,
                    compact_v6=True,
                )
            else:
                psp1_chunk = pg._build_psp_gu_geom_chunk_from_packed(
                    [(0, sub)],
                    version,
                    indexed=True,
                    offline_strips=offline_strips,
                    merged_sphere=sph,
                    compact=compact_verts,
                    world_grid=True,
                )
            # Strip 12-byte RW chunk wrapper to embed raw PspGuGeomData directly
            psp1_raw = psp1_chunk[12:]
            bnr = bucket_max_nr.get(bkey, 0.0)
            if 0.0 < bnr < 180.0:
                eff_d = bnr + sph[3]
                max_dist_sq = eff_d * eff_d
            else:
                max_dist_sq = 0.0
            final_batches.append(
                {
                    "tex_name": tname,
                    "filter_addr": faddr,
                    "rgba": rgba,
                    "has_tex": has_tex,
                    "is_cutout": is_cutout,
                    "sphere": sph,
                    "max_dist_sq": max_dist_sq,
                    "psp1_raw": psp1_raw,
                }
            )
            offset_t += take

    if not final_batches or len(final_batches) >= len(selected) or len(final_batches) > 1024:
        return None, {"simp_merged": 0, "simp_batches": 0}

    merged_ids = sorted({c["id"] for c in selected})
    if len(merged_ids) > 4096:
        return None, {"simp_merged": 0, "simp_batches": 0}

    # 8. Assemble 16-byte-aligned PSB1 blob
    hdr_size = 32
    entries_off = pg._align16(hdr_size)
    entry_size = 72
    ids_off = pg._align16(entries_off + len(final_batches) * entry_size)
    payload_cur = pg._align16(ids_off + len(merged_ids) * 4)

    psp1_offsets: list[int] = []
    for b in final_batches:
        psp1_offsets.append(payload_cur)
        payload_cur = pg._align16(payload_cur + len(b["psp1_raw"]))

    total_bytes = payload_cur
    if total_bytes > 4 * 1024 * 1024:
        return None, {"simp_merged": 0, "simp_batches": 0}

    blob = bytearray(total_bytes)
    struct.pack_into(
        "<4s7I",
        blob,
        0,
        PSP_SIMP_BATCH_MAGIC,
        PSP_SIMP_BATCH_VERSION,
        len(final_batches),
        len(merged_ids),
        total_bytes,
        entries_off,
        ids_off,
        0,
    )
    for idx, b in enumerate(final_batches):
        tname_b = b["tex_name"].encode("ascii", errors="ignore")[:31].ljust(32, b"\0")
        r, g, bl, al = b["rgba"]
        cx, cy, cz, rad = b["sphere"]
        fl = (PSP_SIMP_FLAG_HAS_TEXTURE if b["has_tex"] else 0) | (
            PSP_SIMP_FLAG_ALPHA_CUTOUT if b.get("is_cutout") else 0
        )
        struct.pack_into(
            "<32sI4B5f3I",
            blob,
            entries_off + idx * entry_size,
            tname_b,
            b["filter_addr"],
            r,
            g,
            bl,
            al,
            cx,
            cy,
            cz,
            rad,
            b["max_dist_sq"],
            psp1_offsets[idx],
            len(b["psp1_raw"]),
            fl,
        )
        p_off = psp1_offsets[idx]
        blob[p_off : p_off + len(b["psp1_raw"])] = b["psp1_raw"]

    for idx, mid in enumerate(merged_ids):
        struct.pack_into("<I", blob, ids_off + idx * 4, mid)

    return pg._rw_chunk(PSP_SIMP_BATCH_CHUNK, bytes(blob), version), {
        "simp_merged": len(merged_ids),
        "simp_batches": len(final_batches),
    }
