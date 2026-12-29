"""PS2 RenderWare 3.5 MODL / JSP converter -> PSP-ready RW3.5 + pre-aligned GU vertex buffers.

- Uninstances PS2 native VIF/DMA geometries (flags & 0x01000000, including JSP level
  clumps and skinned NPC models with DMAref weights) into standard little-endian RW3.5
  RpGeometry + 0x50E BinMesh (preserving exact strip vertex order so xJSP_MultiStreamRead
  and CCOL collision triangles map 1:1!) + standard 0x116 RpSkin.
- Appends a 16-byte-aligned PSP GU mesh extension (chunk 0x00505351, magic "PSP1") to
  every geometry containing ready-to-draw GU_TEXTURE_32BITF | GU_COLOR_8888 |
  GU_NORMAL_8BIT | GU_VERTEX_32BITF vertex arrays per material mesh.
"""

from __future__ import annotations

import math
import struct

try:
    from .hip import FormatError
    from .rw_stream import children, sections, single, unpack
except ImportError:
    from hip import FormatError
    from rw_stream import children, sections, single, unpack

RW_DEFAULT_VERSION = 0x1400FFFF
PSP_GU_GEOM_CHUNK = 0x00505351  # Custom extension chunk ID ("PSP1")
PSP_GU_GEOM_MAGIC = b"PSP1"
PSP_GU_VERSION_V6 = 6
PSP_GU_V6_MAX_POS_SCALE = 32.0
PSP_BAKED_SKIN_CHUNK = 0x00505352  # Custom extension chunk ID ("PSK1")
PSP_BAKED_SKIN_MAGIC = b"PSK1"
PSP_BAKED_SKIN_VERSION = 1
PSP_BAKED_SKIN_VERSION_COMPACT = 2
PSP_BAKED_SKIN_VERSION_W8 = 3
PSP_BAKED_SKIN_VERSION_Q16 = 4
PSP_BAKED_SKIN_FLAG_STRIP = 0x0001
PSP_BAKED_SKIN_V4_POS_SCALE = 16.0
PSP_BAKED_SKIN_V4_MAX_VERTS = 8192
PSP_GU_GLOBAL_UV16_SCALE = 16.0
PSP_GU_GLOBAL_UV16_OFFSET = -16.0
PSP_SKIN_MIN_WEIGHT = 0.002
PSP_GU_MESH_UNIQUE_MASK = 0x0001FFFF
PSP_GU_MESH_FMT_MASK = 0x000E0000
PSP_GU_MESH_FMT_V16_C5650 = 0x00000000
PSP_GU_MESH_FMT_V16_C8888 = 0x00020000
PSP_GU_MESH_FMT_V24_F32 = 0x00040000
PSP_GU_MESH_GLOBAL_UV16 = 0x00100000
PSP_GU_MESH_HAS_SPHERE = 0x40000000
PSP_GU_MESH_HAS_STRIP = 0x80000000
PSP_STRIP_BLOCK = 24

# GU vertex layout (v1-v3): float u, v (8B) | u8 r,g,b,a (4B) | s8 nx,ny,nz,pad (4B) | float x,y,z (12B) = 28B
PSP_GU_VERTEX_FMT = "<2f4B3bb3f"
PSP_GU_VERTEX_SIZE = struct.calcsize(PSP_GU_VERTEX_FMT)  # 28 bytes
# Unquantized 24B GU vertex layout (v5 / v6 fallback): float u, v (8B) | u8 r,g,b,a (4B) | float x,y,z (12B) = 24B
PSP_GU_VERTEX24_FMT = "<2f4B3f"
PSP_GU_VERTEX24_SIZE = struct.calcsize(PSP_GU_VERTEX24_FMT)  # 24 bytes
# Compact GU vertex layout (v4 / v6 V16_C8888): u16 u, v (4B) | u8 r,g,b,a (4B) | s16 x,y,z,pad (8B) = 16B
PSP_GU_VERTEX16_FMT = "<2H4B4h"
PSP_GU_VERTEX16_SIZE = struct.calcsize(PSP_GU_VERTEX16_FMT)  # 16 bytes
# Compact GU vertex layout (v6 V16_C5650): u16 u, v, color5650 (6B) | s16 x,y,z (6B) = 12B
PSP_GU_VERTEX12_C5650_FMT = "<3H3h"
PSP_GU_VERTEX12_C5650_SIZE = struct.calcsize(PSP_GU_VERTEX12_C5650_FMT)  # 12 bytes
PSP_GU_QUANT16_FMT = "<7fI"
PSP_GU_QUANT16_SIZE = struct.calcsize(PSP_GU_QUANT16_FMT)  # 32 bytes
PSP_GU_POS_QUANT16_FMT = "<4f"
PSP_GU_POS_QUANT16_SIZE = struct.calcsize(PSP_GU_POS_QUANT16_FMT)  # 16 bytes
GEOMETRY_STATS = (
    "std_geoms",
    "native_geoms",
    "skinned_geoms",
    "repaired_degenerate_normals",
    "baked_skins",
    "skin_trimmed_tris",
    "skipped_skin_psp1",
    "compact_v4_geoms",
    "static_v5_geoms",
    "jsp_degen_tris_removed",
    "psp1_v6_blobs",
    "psp1_v6_c5650_meshes",
    "psp1_v6_c8888_meshes",
    "psp1_v6_v24_meshes",
    "psp1_v6_fallback_v5",
    "psk1_v4_blobs",
    "psk1_v4_stripped_batches",
    "psk1_v4_fallback_skipped",
    "psk1_v3_fallback_blobs",
    "skin_decimated_tris",
)


def _repair_degenerate_normals(verts, normals, tris) -> list[int]:
    """Repair exporter NaNs only on vertices with no nondegenerate incident face.

    GY01/cin_slick contains collapsed faces with 0/0 normals. Keep positions,
    indices and all valid normals intact; never accept an invalid visible face.
    """
    invalid = {i for i, normal in enumerate(normals) if not all(math.isfinite(v) for v in normal)}
    if not invalid:
        return []
    for v2, v1, _mat, v3 in tris:
        indices = (v1, v2, v3)
        if any(i >= len(verts) for i in indices):
            raise FormatError("Индекс треугольника выходит за num_verts")
        if invalid.isdisjoint(indices):
            continue
        a, b, c = (verts[i] for i in indices)
        ab = tuple(b[i] - a[i] for i in range(3))
        ac = tuple(c[i] - a[i] for i in range(3))
        cross = (ab[1]*ac[2] - ab[2]*ac[1], ab[2]*ac[0] - ab[0]*ac[2], ab[0]*ac[1] - ab[1]*ac[0])
        if any(component != 0.0 for component in cross):
            raise FormatError("NaN/Inf в нормали невырожденного треугольника")
    repaired = sorted(invalid)
    for i in repaired:
        normals[i] = (0.0, 1.0, 0.0)
    return repaired


def _align16(v: int) -> int:
    return (v + 15) & ~15


def _rw_chunk(kind: int, payload: bytes, version: int = RW_DEFAULT_VERSION) -> bytes:
    return struct.pack("<3I", kind, len(payload), version) + payload


def _check_finite_vec3(v: tuple[float, float, float]) -> None:
    if not all(math.isfinite(x) and abs(x) <= 3.4028234e38 for x in v):
        raise FormatError("NaN/Inf в координатах вершины")


def _clamp_s8(val: float) -> int:
    iv = int(round(val * 127.0))
    return -127 if iv < -127 else (127 if iv > 127 else iv)


def _compute_bounding_sphere(verts: list[tuple[float, float, float]]) -> tuple[float, float, float, float]:
    if not verts:
        return (0.0, 0.0, 0.0, 0.0)
    minx = min(v[0] for v in verts)
    maxx = max(v[0] for v in verts)
    miny = min(v[1] for v in verts)
    maxy = max(v[1] for v in verts)
    minz = min(v[2] for v in verts)
    maxz = max(v[2] for v in verts)
    cx = 0.5 * (minx + maxx)
    cy = 0.5 * (miny + maxy)
    cz = 0.5 * (minz + maxz)
    r2 = 0.0
    for x, y, z in verts:
        d2 = (x - cx) ** 2 + (y - cy) ** 2 + (z - cz) ** 2
        if d2 > r2:
            r2 = d2
    return (cx, cy, cz, math.sqrt(r2))


def decode_vif_mesh(mesh_data: bytes, is_tristrip: bool) -> dict:
    """Decode one PS2 RW3.5 VIF/DMA mesh packet into strip-ordered vertex attributes."""
    n = len(mesh_data)
    pos = 0
    batches: list[list[tuple]] = []

    def parse_vif_stream(buf: bytes, cur_batch: list[tuple]) -> None:
        p = 0
        blen = len(buf)
        while p + 4 <= blen:
            w = struct.unpack_from("<I", buf, p)[0]
            p += 4
            cmd = (w >> 24) & 0x7F
            num = (w >> 16) & 0xFF
            imm = w & 0xFFFF
            if (cmd & 0x60) == 0x60:  # VIF_UNPACK
                vn = (cmd >> 2) & 3
                vl = cmd & 3
                unsgn = (w >> 14) & 1
                addr = imm & 0x3FF
                comp_bits = (32, 16, 8, 16)[vl]
                elem_bytes = (vn + 1) * comp_bits // 8
                cnt = num if num != 0 else 256
                payload_bytes = cnt * elem_bytes
                if p + payload_bytes > blen:
                    raise FormatError("VIF_UNPACK выходит за границы DMA-пакета")
                raw = buf[p : p + payload_bytes]
                p += (payload_bytes + 3) & ~3
                cur_batch.append((vn, vl, unsgn, addr, cnt, raw, False))
            elif cmd in (0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x10, 0x11, 0x13, 0x14, 0x15, 0x17):
                if cmd in (0x14, 0x15, 0x17) and cur_batch:
                    batches.append(list(cur_batch))
                    cur_batch.clear()
            elif cmd == 0x20:  # STMASK
                p += 4
            elif cmd in (0x30, 0x31):  # STROW / STCOL
                p += 16
            elif cmd in (0x50, 0x51):  # DIRECT / DIRECTHL
                p += (imm if imm else 65536) * 16
            elif cmd == 0x4A:  # MPG
                p += (num if num else 256) * 8
            else:
                raise FormatError(f"Неизвестная VIF-команда {cmd:#x} (word={w:#010x})")

    cur_batch: list[tuple] = []
    while pos + 16 <= n:
        tag0, tag1 = struct.unpack_from("<2I", mesh_data, pos)
        dma_id = (tag0 >> 28) & 7
        qwc = tag0 & 0xFFFF
        if dma_id == 1:  # DMAcnt
            end_pos = pos + 16 + qwc * 16
            if end_pos > n:
                raise FormatError("DMAcnt выходит за границы mesh-пакета")
            parse_vif_stream(mesh_data[pos + 8 : end_pos], cur_batch)
            pos = end_pos
        elif dma_id == 3:  # DMAref (skin weights)
            _w2, w3 = struct.unpack_from("<2I", mesh_data, pos + 8)
            ref_off = tag1 * 16
            ref_end = ref_off + qwc * 16
            if ref_end > n:
                raise FormatError("DMAref выходит за границы mesh-пакета")
            if ((w3 >> 24) & 0x60) == 0x60:
                cmd = (w3 >> 24) & 0x7F
                vn = (cmd >> 2) & 3
                vl = cmd & 3
                unsgn = (w3 >> 14) & 1
                addr = w3 & 0x3FF
                num = (w3 >> 16) & 0xFF
                cnt = num if num != 0 else 256
                comp_bits = (32, 16, 8, 16)[vl]
                elem_bytes = (vn + 1) * comp_bits // 8
                if cnt * elem_bytes > qwc * 16:
                    raise FormatError("DMAref UNPACK превышает размер блока")
                cur_batch.append((vn, vl, unsgn, addr, cnt, mesh_data[ref_off : ref_off + cnt * elem_bytes], True))
            else:
                parse_vif_stream(mesh_data[pos + 8 : pos + 16], cur_batch)
            pos += 16
        elif dma_id == 6:  # DMAret
            end_pos = pos + 16 + qwc * 16
            if end_pos > n:
                raise FormatError("DMAret выходит за границы mesh-пакета")
            parse_vif_stream(mesh_data[pos + 8 : end_pos], cur_batch)
            pos = end_pos
            break
        else:
            raise FormatError(f"Неизвестный DMA-тег {tag0:#010x} по смещению {pos}")

    if cur_batch:
        batches.append(cur_batch)

    overlap = 2 if is_tristrip else 0
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    colors: list[tuple[int, int, int, int]] = []
    normals: list[tuple[float, float, float]] = []
    adcs: list[int] = []
    skin_indices: list[tuple[int, int, int, int]] = []
    skin_weights: list[tuple[float, float, float, float]] = []
    has_skin_weights = False
    has_uv = False
    has_color = False
    has_normal = False

    for bi, batch in enumerate(batches):
        b_pos = b_uv = b_col = b_nrm = b_adc = b_sidx = b_swgt = None
        for vn, vl, unsgn, _addr, cnt, raw, is_ref in batch:
            if is_ref and vn == 3 and vl == 0 and b_swgt is None:
                # PS2 RW skin weights packed in 4x u32: float weight (& ~0x3FF) | (boneIdx+1)<<2
                b_sidx = []
                b_swgt = []
                for i in range(cnt):
                    ws = struct.unpack_from("<4I", raw, i * 16)
                    bi_list = []
                    bw_list = []
                    for word in ws:
                        wf = struct.unpack("<f", struct.pack("<I", word & ~0x3FF))[0]
                        if not math.isfinite(wf):
                            wf = 0.0
                        bidx = (word & 0x3FF) >> 2
                        if bidx > 0:
                            bidx -= 1
                        if wf == 0.0:
                            bidx = 0
                        bi_list.append(bidx & 0xFF)
                        bw_list.append(wf)
                    b_sidx.append(tuple(bi_list))
                    b_swgt.append(tuple(bw_list))
                has_skin_weights = True
            elif not is_ref and vn == 2 and vl == 0 and b_pos is None:  # V3_32 XYZ
                b_pos = [struct.unpack_from("<3f", raw, i * 12) for i in range(cnt)]
                b_adc = [0] * cnt
            elif not is_ref and vn == 3 and vl == 0 and b_pos is None:  # V4_32 XYZW + ADC
                b_pos = []
                b_adc = []
                for i in range(cnt):
                    x, y, z, wbits = struct.unpack_from("<3fI", raw, i * 16)
                    b_pos.append((x, y, z))
                    b_adc.append(1 if (wbits & 0x8000) else 0)
            elif not is_ref and vn == 1 and vl == 0 and b_uv is None:  # V2_32 UV
                b_uv = [struct.unpack_from("<2f", raw, i * 8) for i in range(cnt)]
                has_uv = True
            elif not is_ref and vn == 1 and vl == 1 and b_uv is None:  # V2_16 UV
                b_uv = [(u / 4096.0, v / 4096.0) for u, v in (struct.unpack_from("<2h", raw, i * 4) for i in range(cnt))]
                has_uv = True
            elif not is_ref and vn == 3 and vl == 2 and b_col is None:  # V4_8 RGBA
                b_col = [struct.unpack_from("<4B", raw, i * 4) for i in range(cnt)]
                has_color = True
            elif not is_ref and vn == 2 and vl == 2 and b_nrm is None:  # V3_8 Normal
                b_nrm = [tuple(c / 127.0 for c in struct.unpack_from("<3b", raw, i * 3)) for i in range(cnt)]
                has_normal = True

        if b_pos is None:
            continue
        for v in b_pos:
            _check_finite_vec3(v)
        start_i = overlap if bi > 0 else 0
        cnt = len(b_pos)
        positions.extend(b_pos[start_i:])
        adcs.extend(b_adc[start_i:])
        uvs.extend((b_uv if b_uv and len(b_uv) == cnt else [(0.0, 0.0)] * cnt)[start_i:])
        colors.extend((b_col if b_col and len(b_col) == cnt else [(255, 255, 255, 255)] * cnt)[start_i:])
        normals.extend((b_nrm if b_nrm and len(b_nrm) == cnt else [(0.0, 1.0, 0.0)] * cnt)[start_i:])
        if b_sidx is not None and b_swgt is not None and len(b_sidx) == cnt:
            skin_indices.extend(b_sidx[start_i:])
            skin_weights.extend(b_swgt[start_i:])
        else:
            skin_indices.extend([(0, 0, 0, 0)] * (cnt - start_i))
            skin_weights.extend([(1.0, 0.0, 0.0, 0.0)] * (cnt - start_i))

    return {
        "positions": positions,
        "uvs": uvs,
        "colors": colors,
        "normals": normals,
        "adcs": adcs,
        "skin_indices": skin_indices,
        "skin_weights": skin_weights,
        "has_skin_weights": has_skin_weights,
        "has_uv": has_uv,
        "has_color": has_color,
        "has_normal": has_normal,
    }


def _strip_to_triangles(indices: list[int], adcs: list[int] | None, mat_idx: int) -> list[tuple[int, int, int, int]]:
    tris: list[tuple[int, int, int, int]] = []
    for i in range(2, len(indices)):
        if adcs is not None and adcs[i]:
            continue
        if i % 2 == 0:
            a, b, c = indices[i - 2], indices[i - 1], indices[i]
        else:
            a, b, c = indices[i - 1], indices[i - 2], indices[i]
        if a != b and b != c and a != c:
            tris.append((a, b, c, mat_idx))
    return tris


def build_ordered_strip_block(indices: list[int] | tuple[int, ...]) -> list[int]:
    """Exact bit-for-bit Python equivalent of psp_ordered_strip_block() in psp_ordered_strip.h."""
    out: list[int] = []
    for i in range(0, len(indices), 3):
        t0, t1, t2 = indices[i], indices[i + 1], indices[i + 2]
        n = len(out)
        if n >= 2:
            a, b = out[n - 2], out[n - 1]
            if (n - 2) & 1:
                a, b = b, a
            if t0 == a and t1 == b:
                out.append(t2)
                continue
            if t1 == a and t2 == b:
                out.append(t0)
                continue
            if t2 == a and t0 == b:
                out.append(t1)
                continue
            odd = n & 1
            out.append(out[n - 1])
            out.append(t0)
            if odd:
                out.append(t0)
        out.append(t0)
        out.append(t1)
        out.append(t2)
    if len(out) & 1:
        out.append(out[-1])
    return out


def build_ordered_strip_mesh(indices: list[int] | tuple[int, ...]) -> tuple[list[int], list[int]]:
    """Exact bit-for-bit Python equivalent of psp_ordered_strip_mesh() in psp_ordered_strip.h.

    Returns (offsets, elements) where len(offsets) == ceil(len(indices)/24) + 1.
    """
    elements: list[int] = []
    offsets: list[int] = []
    count = len(indices)
    for i in range(0, count, PSP_STRIP_BLOCK):
        block = build_ordered_strip_block(indices[i : i + PSP_STRIP_BLOCK])
        if i:
            elements.append(elements[-1])
            elements.append(block[0])
        offsets.append(len(elements))
        elements.extend(block)
    offsets.append(len(elements) + 2)
    return offsets, elements


def build_optimized_world_strip_mesh(
    indices: list[int] | tuple[int, ...],
) -> tuple[list[int], list[int], list[int]]:
    """Build strip-reordered 8-triangle blocks compatible with psp_ordered_strip.h / PSP1 v3/v5.

    Reorders triangles globally along greedy strip adjacency, then strips each 8-triangle
    PSP_STRIP_BLOCK (24 indices) with 1-index swap-turn strips so chunk_bounds[bi], CPU clipping,
    and PSP GE GU_TRIANGLE_STRIP draw the exact same directed triangle multiset per block.
    """
    n_idx = len(indices)
    if n_idx < 3 or (n_idx % 3) != 0:
        offs, elems = build_ordered_strip_mesh(indices)
        return list(indices), offs, elems

    orig_tris = [
        (indices[i], indices[i + 1], indices[i + 2])
        for i in range(0, n_idx, 3)
        if indices[i] != indices[i + 1]
        and indices[i + 1] != indices[i + 2]
        and indices[i + 2] != indices[i]
    ]
    if len(orig_tris) * 3 != n_idx or not orig_tris:
        offs, elems = build_ordered_strip_mesh(indices)
        return list(indices), offs, elems

    global_strip = build_skin_triangle_strip(orig_tris)
    from collections import Counter

    ordered_tris: list[tuple[int, int, int]] = []
    for k in range(len(global_strip) - 2):
        a, b, c = global_strip[k], global_strip[k + 1], global_strip[k + 2]
        if k & 1:
            b, c = c, b
        if a != b and b != c and c != a:
            ordered_tris.append((a, b, c))
    if Counter(_canonical_directed_tri(*t) for t in ordered_tris) != Counter(
        _canonical_directed_tri(*t) for t in orig_tris
    ):
        raise RuntimeError("Optimized world strip global reorder winding mismatch")

    reordered_indices = [v for tri in ordered_tris for v in tri]
    elements: list[int] = []
    offsets: list[int] = []
    block_tris_n = PSP_STRIP_BLOCK // 3
    for bi in range(0, len(ordered_tris), block_tris_n):
        blk_tris = ordered_tris[bi : bi + block_tris_n]
        blk_src = [v for tri in blk_tris for v in tri]
        cand_ordered = build_ordered_strip_block(blk_src)
        cand_greedy = build_skin_triangle_strip(blk_tris)
        if len(cand_greedy) & 1:
            cand_greedy.append(cand_greedy[-1])
        block = cand_greedy if len(cand_greedy) < len(cand_ordered) else cand_ordered
        if Counter(_canonical_directed_tri(a, b, c) for a, b, c, _ in _strip_to_triangles(block, None, 0)) != Counter(
            _canonical_directed_tri(*t) for t in blk_tris
        ):
            raise RuntimeError("Optimized world strip block winding mismatch")
        if bi:
            elements.append(elements[-1])
            elements.append(block[0])
        offsets.append(len(elements))
        elements.extend(block)
    offsets.append(len(elements) + 2)
    return reordered_indices, offsets, elements


def _pack_expanded_v28_to_v16(
    expanded: bytes, *, world_grid: bool = False
) -> tuple[bytes, tuple[float, float, float, float, float, float, float, int]] | None:
    """Quantize expanded 28-byte PspGuVertex28 stream into 16-byte PspGuVertex16 + PspGuQuant16.

    Returns (v16_bytes, (ox, oy, oz, pos_scale, u_off, v_off, uv_scale, 0)) or None if out of range.
    World-space meshes (world_grid=True) snap (ox,oy,oz) to integer meters and power-of-2 pos_scale
    >= 128.0 (shared 1/256 m grid) so adjacent JSP meshes share identical boundary coordinates.
    """
    v_cnt = len(expanded) // PSP_GU_VERTEX_SIZE
    if v_cnt == 0:
        return b"", (0.0, 0.0, 0.0, 128.0 if world_grid else 1.0, 0.0, 0.0, 1.0, 0)

    minx = miny = minz = 1e30
    maxx = maxy = maxz = -1e30
    minu = minv = 1e30
    maxu = maxv = -1e30
    unpacked: list[tuple[float, float, int, int, int, int, float, float, float]] = []
    unpack_from = struct.unpack_from
    isfinite = math.isfinite
    for off in range(0, len(expanded), PSP_GU_VERTEX_SIZE):
        u, v, r, g, b, a, _nx, _ny, _nz, _pad, x, y, z = unpack_from(PSP_GU_VERTEX_FMT, expanded, off)
        if not (isfinite(u) and isfinite(v) and isfinite(x) and isfinite(y) and isfinite(z)):
            return None
        unpacked.append((u, v, r, g, b, a, x, y, z))
        if x < minx: minx = x
        if x > maxx: maxx = x
        if y < miny: miny = y
        if y > maxy: maxy = y
        if z < minz: minz = z
        if z > maxz: maxz = z
        if u < minu: minu = u
        if u > maxu: maxu = u
        if v < minv: minv = v
        if v > maxv: maxv = v

    ox = float(round(0.5 * (minx + maxx)))
    oy = float(round(0.5 * (miny + maxy)))
    oz = float(round(0.5 * (minz + maxz)))
    half_span = max(
        abs(minx - ox), abs(maxx - ox),
        abs(miny - oy), abs(maxy - oy),
        abs(minz - oz), abs(maxz - oz),
    )
    pos_scale = 128.0 if world_grid else 0.5
    while half_span > pos_scale * (32767.0 / 32768.0):
        pos_scale *= 2.0
        if pos_scale > 1024.0:
            return None

    u_off = float(math.floor(minu))
    v_off = float(math.floor(minv))
    uv_span = max(maxu - u_off, maxv - v_off)
    uv_scale = 1.0
    while uv_span > uv_scale * (65535.0 / 32768.0):
        uv_scale *= 2.0
        if uv_scale > 128.0:
            return None

    pos_inv = 32768.0 / pos_scale
    uv_inv = 32768.0 / uv_scale
    out = bytearray(v_cnt * PSP_GU_VERTEX16_SIZE)
    pack_into = struct.pack_into
    for i, (u, v, r, g, b, a, x, y, z) in enumerate(unpacked):
        uq = int(round((u - u_off) * uv_inv))
        if uq < 0: uq = 0
        elif uq > 65535: uq = 65535
        vq = int(round((v - v_off) * uv_inv))
        if vq < 0: vq = 0
        elif vq > 65535: vq = 65535
        xq = int(round((x - ox) * pos_inv))
        if xq < -32768: xq = -32768
        elif xq > 32767: xq = 32767
        yq = int(round((y - oy) * pos_inv))
        if yq < -32768: yq = -32768
        elif yq > 32767: yq = 32767
        zq = int(round((z - oz) * pos_inv))
        if zq < -32768: zq = -32768
        elif zq > 32767: zq = 32767
        pack_into(PSP_GU_VERTEX16_FMT, out, i * PSP_GU_VERTEX16_SIZE, uq, vq, r, g, b, a, xq, yq, zq, 0)

    return bytes(out), (ox, oy, oz, pos_scale, u_off, v_off, uv_scale, 0)


def _f32(val: float) -> float:
    return struct.unpack("<f", struct.pack("<f", val))[0]


def _clamp_int(val: int, lo: int, hi: int) -> int:
    return lo if val < lo else (hi if val > hi else val)


def _pack_color5650(r: int, g: int, b: int) -> int:
    r5 = (r * 31 + 127) // 255
    g6 = (g * 63 + 127) // 255
    b5 = (b * 31 + 127) // 255
    return r5 | (g6 << 5) | (b5 << 11)


def _pack_color5551_gray(lum: int) -> int:
    q5 = (lum * 31 + 127) // 255
    return q5 | (q5 << 5) | (q5 << 10) | 0x8000


def _pack_global_uv16(u: float, v: float) -> tuple[int, int]:
    # Shared by PSP1 v6 and PSK1 v4: scale=16.0, offset=-16.0 -> (u + 16.0) * 2048.0
    uq = _clamp_int(round((u - PSP_GU_GLOBAL_UV16_OFFSET) * (32768.0 / PSP_GU_GLOBAL_UV16_SCALE)), 0, 65535)
    vq = _clamp_int(round((v - PSP_GU_GLOBAL_UV16_OFFSET) * (32768.0 / PSP_GU_GLOBAL_UV16_SCALE)), 0, 65535)
    return uq, vq


def _v28_mesh_exceeds_v6_pos_limit(expanded: bytes) -> bool:
    """Return True if a mesh's finite positions require pos_scale > PSP_GU_V6_MAX_POS_SCALE."""
    minx = miny = minz = 1e30
    maxx = maxy = maxz = -1e30
    limit = PSP_GU_V6_MAX_POS_SCALE * (32767.0 / 32768.0)
    unpack_from = struct.unpack_from
    isfinite = math.isfinite
    for off in range(0, len(expanded), PSP_GU_VERTEX_SIZE):
        x, y, z = unpack_from("<3f", expanded, off + 16)
        if not (isfinite(x) and isfinite(y) and isfinite(z)):
            return False
        if x < minx: minx = x
        if x > maxx: maxx = x
        if y < miny: miny = y
        if y > maxy: maxy = y
        if z < minz: minz = z
        if z > maxz: maxz = z
    if minx > maxx:
        return False
    if max(abs(minx), abs(maxx), abs(miny), abs(maxy), abs(minz), abs(maxz)) <= 0.5:
        return False
    ox = _f32(0.5 * (minx + maxx))
    oy = _f32(0.5 * (miny + maxy))
    oz = _f32(0.5 * (minz + maxz))
    half_span = max(
        abs(minx - ox), abs(maxx - ox),
        abs(miny - oy), abs(maxy - oy),
        abs(minz - oz), abs(maxz - oz),
    )
    return half_span > limit


def _pack_expanded_v28_to_v6_mesh(
    expanded: bytes,
) -> tuple[int, bytes, tuple[float, float, float, float]]:
    """Pack one expanded 28B static MODL mesh for PSP1 v6 (linear, no indices).

    Returns (fmt_flags, vertex_bytes, (ox, oy, oz, pos_scale)).
    Falls back to V24_F32 (no GLOBAL_UV16, identity pos quant) if UV/pos/finiteness fail.
    """
    v_cnt = len(expanded) // PSP_GU_VERTEX_SIZE
    if v_cnt == 0:
        return PSP_GU_MESH_FMT_V24_F32, b"", (0.0, 0.0, 0.0, 1.0)

    minx = miny = minz = 1e30
    maxx = maxy = maxz = -1e30
    all_alpha_255 = True
    uv_ok = True
    unpacked: list[tuple[float, float, int, int, int, int, float, float, float]] = []
    unpack_from = struct.unpack_from
    isfinite = math.isfinite
    for off in range(0, len(expanded), PSP_GU_VERTEX_SIZE):
        u, v, r, g, b, a, _nx, _ny, _nz, _pad, x, y, z = unpack_from(PSP_GU_VERTEX_FMT, expanded, off)
        if not (isfinite(u) and isfinite(v) and isfinite(x) and isfinite(y) and isfinite(z)):
            return PSP_GU_MESH_FMT_V24_F32, _pack_expanded_v28_to_v24(expanded), (0.0, 0.0, 0.0, 1.0)
        if u < -16.0 or u >= 16.0 or v < -16.0 or v >= 16.0:
            uv_ok = False
        if a != 255:
            all_alpha_255 = False
        unpacked.append((u, v, r, g, b, a, x, y, z))
        if x < minx: minx = x
        if x > maxx: maxx = x
        if y < miny: miny = y
        if y > maxy: maxy = y
        if z < minz: minz = z
        if z > maxz: maxz = z

    if not uv_ok:
        return PSP_GU_MESH_FMT_V24_F32, _pack_expanded_v28_to_v24(expanded), (0.0, 0.0, 0.0, 1.0)

    if max(abs(minx), abs(maxx), abs(miny), abs(maxy), abs(minz), abs(maxz)) <= 0.5:
        ox = oy = oz = 0.0
    else:
        ox = _f32(0.5 * (minx + maxx))
        oy = _f32(0.5 * (miny + maxy))
        oz = _f32(0.5 * (minz + maxz))
    half_span = max(
        abs(minx - ox), abs(maxx - ox),
        abs(miny - oy), abs(maxy - oy),
        abs(minz - oz), abs(maxz - oz),
    )
    pos_scale = 0.5
    while half_span > pos_scale * (32767.0 / 32768.0):
        pos_scale *= 2.0
        if pos_scale > PSP_GU_V6_MAX_POS_SCALE:
            return PSP_GU_MESH_FMT_V24_F32, _pack_expanded_v28_to_v24(expanded), (0.0, 0.0, 0.0, 1.0)

    pos_inv = 32768.0 / pos_scale
    pack_into = struct.pack_into
    if all_alpha_255:
        out = bytearray(v_cnt * PSP_GU_VERTEX12_C5650_SIZE)
        for i, (u, v, r, g, b, _a, x, y, z) in enumerate(unpacked):
            uq, vq = _pack_global_uv16(u, v)
            col = _pack_color5650(r, g, b)
            xq = _clamp_int(round((x - ox) * pos_inv), -32768, 32767)
            yq = _clamp_int(round((y - oy) * pos_inv), -32768, 32767)
            zq = _clamp_int(round((z - oz) * pos_inv), -32768, 32767)
            pack_into(PSP_GU_VERTEX12_C5650_FMT, out, i * PSP_GU_VERTEX12_C5650_SIZE, uq, vq, col, xq, yq, zq)
        return PSP_GU_MESH_FMT_V16_C5650 | PSP_GU_MESH_GLOBAL_UV16, bytes(out), (ox, oy, oz, pos_scale)

    out = bytearray(v_cnt * PSP_GU_VERTEX16_SIZE)
    for i, (u, v, r, g, b, a, x, y, z) in enumerate(unpacked):
        uq, vq = _pack_global_uv16(u, v)
        xq = _clamp_int(round((x - ox) * pos_inv), -32768, 32767)
        yq = _clamp_int(round((y - oy) * pos_inv), -32768, 32767)
        zq = _clamp_int(round((z - oz) * pos_inv), -32768, 32767)
        pack_into(PSP_GU_VERTEX16_FMT, out, i * PSP_GU_VERTEX16_SIZE, uq, vq, r, g, b, a, xq, yq, zq, 0)
    return PSP_GU_MESH_FMT_V16_C8888 | PSP_GU_MESH_GLOBAL_UV16, bytes(out), (ox, oy, oz, pos_scale)


def _canonical_directed_tri(a: int, b: int, c: int) -> tuple[int, int, int]:
    """Canonical representative preserving triangle winding (cyclic shifts only)."""
    t0 = (a, b, c)
    t1 = (b, c, a)
    t2 = (c, a, b)
    return t0 if (t0 <= t1 and t0 <= t2) else (t1 if t1 <= t2 else t2)


def _strip_third_vertex(tri: tuple[int, int, int], u: int, v: int) -> int:
    a, b, c = tri
    if a == u and b == v:
        return c
    if b == u and c == v:
        return a
    return b


def build_skin_triangle_strip(local_tris: list[tuple[int, int, int]]) -> list[int]:
    """Deterministic degenerate-stitched GU_TRIANGLE_STRIP builder with exact winding equivalence.

    Uses lowest-degree seed selection, lowest-degree neighbor traversal, and 1-index swap turns
    ([..., a, b, c] -> [..., a, b, a, c]) to avoid premature strip termination on curved meshes
    while preserving exact directed winding. Self-verifies that the multiset of directed
    non-degenerate triangles matches local_tris exactly.
    """
    from collections import Counter

    valid_tris = [(a, b, c) for a, b, c in local_tris if a != b and b != c and a != c]
    if not valid_tris:
        return []

    n_tris = len(valid_tris)
    edge_map: dict[tuple[int, int], list[int]] = {}
    for ti, (a, b, c) in enumerate(valid_tris):
        edge_map.setdefault((a, b), []).append(ti)
        edge_map.setdefault((b, c), []).append(ti)
        edge_map.setdefault((c, a), []).append(ti)

    nbrs: list[list[int]] = []
    deg = [0] * n_tris
    for ti, (a, b, c) in enumerate(valid_tris):
        ns: set[int] = set()
        for u, v in ((a, b), (b, c), (c, a)):
            for nb in edge_map.get((v, u), ()):
                if nb != ti:
                    ns.add(nb)
        nl = sorted(ns)
        nbrs.append(nl)
        deg[ti] = len(nl)

    used = [False] * n_tris

    def _peek_unused(u: int, v: int) -> int:
        lst = edge_map.get((u, v))
        if not lst:
            return -1
        best = -1
        best_d = 999
        for ti in lst:
            if not used[ti]:
                d = deg[ti]
                if d < best_d:
                    best_d = d
                    best = ti
        return best

    def _mark_used(ti: int) -> None:
        used[ti] = True
        for nb in nbrs[ti]:
            deg[nb] -= 1

    strips: list[list[int]] = []
    remaining = n_tris
    while remaining > 0:
        seed_ti = -1
        best_key = (999, n_tris)
        for ti in range(n_tris):
            if not used[ti]:
                d = deg[ti]
                key = (4 if d == 0 else d, ti)
                if key < best_key:
                    best_key = key
                    seed_ti = ti
                    if d == 1:
                        break
        _mark_used(seed_ti)
        remaining -= 1
        a, b, c = valid_tris[seed_ti]
        rots = ((a, b, c), (b, c, a), (c, a, b))
        best_rot = rots[0]
        best_score = -1
        for cand in rots:
            nxt = _peek_unused(cand[2], cand[1])
            sc = (10 - min(deg[nxt], 9)) if nxt >= 0 else 0
            if sc > best_score:
                best_score = sc
                best_rot = cand
        st = [best_rot[0], best_rot[1], best_rot[2]]
        while True:
            n = len(st)
            p, q = st[n - 2], st[n - 1]
            # For index n: triangle is (p, q, r) if n is even, else (q, p, r).
            eu, ev = (p, q) if (n & 1) == 0 else (q, p)
            nxt = _peek_unused(eu, ev)
            if nxt >= 0:
                _mark_used(nxt)
                remaining -= 1
                st.append(_strip_third_vertex(valid_tris[nxt], eu, ev))
                continue
            # 1-index swap turn: rewrite [..., a0, b0, c0] -> [..., a0, b0, a0, c0]
            # (adds 1 degen tri, preserves last tri's winding, switches trailing edge to (a0, c0)).
            if n >= 3:
                a0, b0, c0 = st[n - 3], st[n - 2], st[n - 1]
                if a0 != b0 and b0 != c0 and a0 != c0:
                    su, sv = (a0, c0) if ((n + 1) & 1) == 0 else (c0, a0)
                    nxt2 = _peek_unused(su, sv)
                    if nxt2 >= 0:
                        st[n - 1] = a0
                        st.append(c0)
                        _mark_used(nxt2)
                        remaining -= 1
                        st.append(_strip_third_vertex(valid_tris[nxt2], su, sv))
                        continue
            break
        strips.append(st)

    out: list[int] = []
    for st in strips:
        if out:
            a_last = out[-1]
            b_first = st[0]
            if a_last == b_first and (len(out) & 1) == 0:
                out.append(b_first)
            else:
                out.append(a_last)
                out.append(b_first)
            if len(out) & 1:
                out.append(b_first)
        out.extend(st)

    expected = Counter(_canonical_directed_tri(a, b, c) for a, b, c in valid_tris)
    actual = Counter(_canonical_directed_tri(a, b, c) for a, b, c, _ in _strip_to_triangles(out, None, 0))
    if actual != expected:
        raise RuntimeError("PSK1 v4 strip winding mismatch")
    return out


def decimate_skin_tris_safe(
    verts: list[tuple[float, float, float]],
    uvs: list[tuple[float, float]],
    vert_indices: list[tuple[int, int, int, int]],
    vert_weights: list[tuple[float, float, float, float]],
    all_tris: list[tuple[int, int, int, int]],
    *,
    min_tris: int = 850,
    target_ratio: float = 0.58,
) -> tuple[list[tuple[int, int, int, int]], int]:
    """Deterministic seam-preserving QEM edge-collapse decimator for heavy un-LOD'd skins.

    Strictly locks all true UV/normal/material seam vertices and open/non-manifold boundaries,
    requires compatible bone weights and UVs, enforces the manifold link condition (2 common
    neighbors) and smooth normal preservation (dot >= 0.70), and only collapses u -> v using
    v's untouched original attributes so zero cracks, tears, or UV stretching can occur.
    Returns (decimated_tris, removed_count).
    """
    import heapq

    nv = len(verts)
    nt = len(all_tris)
    if nt < min_tris or nv == 0:
        return all_tris, 0

    wmap_raw: list[dict[int, float]] = []
    for i in range(nv):
        d: dict[int, float] = {}
        bi4 = vert_indices[i]
        bw4 = vert_weights[i]
        for k in range(4):
            w = float(bw4[k])
            if w > PSP_SKIN_MIN_WEIGHT:
                b = int(bi4[k])
                d[b] = d.get(b, 0.0) + w
        wmap_raw.append(d)

    # Pre-weld identical (quantized pos, quantized uv, quantized bone weights) so VIF splits
    # are not mistaken for true UV/material seams.
    kmap: dict[tuple, int] = {}
    canon = [0] * nv
    for i in range(nv):
        x, y, z = verts[i]
        u, v = uvs[i] if i < len(uvs) else (0.0, 0.0)
        wk = tuple(sorted((b, round(w * 64.0)) for b, w in wmap_raw[i].items()))
        key = (
            round(x * 1000.0), round(y * 1000.0), round(z * 1000.0),
            round(u * 512.0), round(v * 512.0), wk,
        )
        ci = kmap.get(key)
        if ci is None:
            kmap[key] = i
            ci = i
        canon[i] = ci

    tris: list[list] = []
    for a, b, c, m in all_tris:
        if a >= nv or b >= nv or c >= nv:
            continue
        ca, cb, cc = canon[a], canon[b], canon[c]
        if ca != cb and cb != cc and ca != cc:
            tris.append([ca, cb, cc, m, True])

    if len(tris) < min_tris:
        return all_tris, 0

    used_vs = sorted({v for t in tris for v in t[:3]})
    minx = min(verts[i][0] for i in used_vs)
    maxx = max(verts[i][0] for i in used_vs)
    miny = min(verts[i][1] for i in used_vs)
    maxy = max(verts[i][1] for i in used_vs)
    minz = min(verts[i][2] for i in used_vs)
    maxz = max(verts[i][2] for i in used_vs)
    diag = math.sqrt((maxx - minx) ** 2 + (maxy - miny) ** 2 + (maxz - minz) ** 2)
    if diag <= 1e-5:
        return all_tris, 0
    max_qem = (diag * 0.020) ** 2

    # Lock true position-seam vertices (same 3D pos, different UV or bone weights).
    pos_groups: dict[tuple[int, int, int], list[int]] = {}
    for i in used_vs:
        x, y, z = verts[i]
        pk = (round(x * 1000.0), round(y * 1000.0), round(z * 1000.0))
        pos_groups.setdefault(pk, []).append(i)
    locked = [False] * nv
    for grp in pos_groups.values():
        if len(grp) > 1:
            for vi in grp:
                locked[vi] = True

    dir_edges: dict[tuple[int, int], int] = {}
    edge_mats: dict[tuple[int, int], set[int]] = {}
    v_tris: list[set[int]] = [set() for _ in range(nv)]
    for ti, (a, b, c, m, _) in enumerate(tris):
        v_tris[a].add(ti)
        v_tris[b].add(ti)
        v_tris[c].add(ti)
        for u, v in ((a, b), (b, c), (c, a)):
            dir_edges[(u, v)] = dir_edges.get((u, v), 0) + 1
            ek = (u, v) if u < v else (v, u)
            edge_mats.setdefault(ek, set()).add(m)

    for (u, v), cnt in dir_edges.items():
        if cnt != 1 or dir_edges.get((v, u), 0) != 1:
            locked[u] = True
            locked[v] = True
    for (u, v), ms in edge_mats.items():
        if len(ms) > 1:
            locked[u] = True
            locked[v] = True

    def _weights_compat(u: int, v: int) -> bool:
        du, dv = wmap_raw[u], wmap_raw[v]
        for b in set(du) | set(dv):
            if abs(du.get(b, 0.0) - dv.get(b, 0.0)) > 0.15:
                return False
        return True

    def _tri_plane(a: int, b: int, c: int) -> tuple[float, float, float, float] | None:
        ax, ay, az = verts[a]
        bx, by, bz = verts[b]
        cx, cy, cz = verts[c]
        ux, uy, uz = bx - ax, by - ay, bz - az
        vx, vy, vz = cx - ax, cy - ay, cz - az
        nx = uy * vz - uz * vy
        ny = uz * vx - ux * vz
        nz = ux * vy - uy * vx
        ln = math.sqrt(nx * nx + ny * ny + nz * nz)
        if ln <= 1e-10:
            return None
        nx /= ln
        ny /= ln
        nz /= ln
        return (nx, ny, nz, -(nx * ax + ny * ay + nz * az))

    quadrics = [[0.0] * 10 for _ in range(nv)]
    for a, b, c, _m, _ in tris:
        pl = _tri_plane(a, b, c)
        if pl is None:
            continue
        nx, ny, nz, d = pl
        kp = (nx * nx, nx * ny, nx * nz, nx * d, ny * ny, ny * nz, ny * d, nz * nz, nz * d, d * d)
        for vi in (a, b, c):
            qv = quadrics[vi]
            for j in range(10):
                qv[j] += kp[j]

    def _eval_cost(u: int, v: int) -> float | None:
        if locked[u] or u == v:
            return None
        if not _weights_compat(u, v):
            return None
        if uvs and u < len(uvs) and v < len(uvs):
            if abs(uvs[u][0] - uvs[v][0]) > 0.14 or abs(uvs[u][1] - uvs[v][1]) > 0.14:
                return None
        x, y, z = verts[v]
        qv = quadrics[u]
        qerr = (
            qv[0] * x * x + 2.0 * qv[1] * x * y + 2.0 * qv[2] * x * z + 2.0 * qv[3] * x
            + qv[4] * y * y + 2.0 * qv[5] * y * z + 2.0 * qv[6] * y
            + qv[7] * z * z + 2.0 * qv[8] * z + qv[9]
        )
        if qerr < 0.0:
            qerr = 0.0
        if qerr > max_qem:
            return None
        ux, uy, uz = verts[u]
        return qerr + ((ux - x) ** 2 + (uy - y) ** 2 + (uz - z) ** 2) * 1e-4

    heap: list[tuple[float, int, int, int, int]] = []
    ver_stamp = [0] * nv
    seen_he: set[tuple[int, int]] = set()
    for a, b, c, _m, _ in tris:
        for u, v in ((a, b), (b, a), (b, c), (c, b), (c, a), (a, c)):
            if (u, v) in seen_he:
                continue
            seen_he.add((u, v))
            cost = _eval_cost(u, v)
            if cost is not None:
                heapq.heappush(heap, (cost, u, v, 0, 0))

    initial_cnt = len(tris)
    active_cnt = initial_cnt
    target = int(initial_cnt * target_ratio)
    collapsed_into = list(range(nv))

    while heap and active_cnt > target:
        _cost, u, v, su, sv = heapq.heappop(heap)
        if su != ver_stamp[u] or sv != ver_stamp[v]:
            continue
        if collapsed_into[u] != u or collapsed_into[v] != v or locked[u] or u == v:
            continue
        if not v_tris[u] or not v_tris[v]:
            continue
        nu: set[int] = set()
        for ti in v_tris[u]:
            a, b, c, _, act = tris[ti]
            if act:
                nu.add(a)
                nu.add(b)
                nu.add(c)
        nu.discard(u)
        if v not in nu:
            continue
        nv_set: set[int] = set()
        for ti in v_tris[v]:
            a, b, c, _, act = tris[ti]
            if act:
                nv_set.add(a)
                nv_set.add(b)
                nv_set.add(c)
        nv_set.discard(v)
        if len(nu & nv_set) != 2:
            continue
        ok = True
        for ti in v_tris[u]:
            a, b, c, _, act = tris[ti]
            if not act or v in (a, b, c):
                continue
            p_old = _tri_plane(a, b, c)
            p_new = _tri_plane(v if a == u else a, v if b == u else b, v if c == u else c)
            if p_old is None or p_new is None:
                ok = False
                break
            if (p_old[0] * p_new[0] + p_old[1] * p_new[1] + p_old[2] * p_new[2]) < 0.70:
                ok = False
                break
        if not ok:
            continue

        collapsed_into[u] = v
        ver_stamp[u] += 1
        ver_stamp[v] += 1
        for j in range(10):
            quadrics[v][j] += quadrics[u][j]
        affected = sorted({v} | nu)
        for ti in sorted(v_tris[u]):
            t = tris[ti]
            if not t[4]:
                continue
            if v in (t[0], t[1], t[2]):
                t[4] = False
                active_cnt -= 1
                v_tris[t[0]].discard(ti)
                v_tris[t[1]].discard(ti)
                v_tris[t[2]].discard(ti)
            else:
                if t[0] == u:
                    t[0] = v
                if t[1] == u:
                    t[1] = v
                if t[2] == u:
                    t[2] = v
                v_tris[u].discard(ti)
                v_tris[v].add(ti)
        for av in affected:
            if collapsed_into[av] == av:
                ver_stamp[av] += 1
        for av in affected:
            if collapsed_into[av] != av:
                continue
            nbrs_av: set[int] = set()
            for ti in v_tris[av]:
                a, b, c, _, act = tris[ti]
                if act:
                    nbrs_av.add(a)
                    nbrs_av.add(b)
                    nbrs_av.add(c)
            nbrs_av.discard(av)
            for nb in sorted(nbrs_av):
                c1 = _eval_cost(av, nb)
                if c1 is not None:
                    heapq.heappush(heap, (c1, av, nb, ver_stamp[av], ver_stamp[nb]))
                c2 = _eval_cost(nb, av)
                if c2 is not None:
                    heapq.heappush(heap, (c2, nb, av, ver_stamp[nb], ver_stamp[av]))

    out_tris = [(a, b, c, m) for a, b, c, m, act in tris if act]
    removed = len(all_tris) - len(out_tris)
    if removed <= 0:
        return all_tris, 0
    return out_tris, removed


def _skin_q16_layout(nb: int) -> tuple[int, int, int, int]:
    """Return (uv_off, col_off, pos_off, stride) for PSK1 v4 (14/16/18/20B)."""
    uv_off = (nb + 1) & ~1
    col_off = uv_off + 4
    pos_off = uv_off + 6
    stride = uv_off + 12
    return uv_off, col_off, pos_off, stride


def _unpack_color5650_rgba8888(col: int) -> tuple[int, int, int, int]:
    r5 = col & 0x1F
    g6 = (col >> 5) & 0x3F
    b5 = (col >> 11) & 0x1F
    return ((r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2), 255)


def _pack_expanded_v28_to_v24(expanded: bytes) -> bytes:
    """Drop unused 4-byte 8-bit normals from 28-byte expanded vertices -> 24-byte float32 PspGuVertex24."""
    v_cnt = len(expanded) // PSP_GU_VERTEX_SIZE
    out = bytearray(v_cnt * PSP_GU_VERTEX24_SIZE)
    mv = memoryview(expanded)
    for i in range(v_cnt):
        so = i * PSP_GU_VERTEX_SIZE
        do = i * PSP_GU_VERTEX24_SIZE
        out[do : do + 12] = mv[so : so + 12]
        out[do + 12 : do + 24] = mv[so + 16 : so + 28]
    return bytes(out)


def unpack_psp1_mesh_to_v28(pblob: bytes, pver: int, stride: int, mesh_idx: int) -> tuple[int, bytes] | None:
    """Decode mesh_idx from any PSP1 v1/v2/v3 (28B), v4 (16B), or v5 (24B) blob into (mat_idx, expanded_v28)."""
    magic, _ver, mcount, _st = struct.unpack_from("<4s3I", pblob, 0)
    if magic != PSP_GU_GEOM_MAGIC or mesh_idx >= mcount:
        return None
    mat_idx, v_cnt, v_off, eflags = struct.unpack_from("<4I", pblob, 16 + mesh_idx * 16)
    if v_cnt < 3 or (v_cnt % 3) != 0:
        return None
    unique = eflags & PSP_GU_MESH_UNIQUE_MASK
    if pver == 4 and stride == PSP_GU_VERTEX16_SIZE:
        q_off = 16 + mcount * 16 + mesh_idx * PSP_GU_QUANT16_SIZE
        ox, oy, oz, pos_scale, u_off, v_off_uv, uv_scale, _qf = struct.unpack_from(PSP_GU_QUANT16_FMT, pblob, q_off)
        pos_step = pos_scale / 32768.0
        uv_step = uv_scale / 32768.0
        if unique:
            ioff = _align16(v_off + unique * PSP_GU_VERTEX16_SIZE)
            idxs = struct.unpack_from(f"<{v_cnt}H", pblob, ioff)
        else:
            idxs = range(v_cnt)
        expanded = bytearray(v_cnt * PSP_GU_VERTEX_SIZE)
        for ii, vi in enumerate(idxs):
            uq, vq, r, g, b, a, xq, yq, zq, _pad = struct.unpack_from(
                PSP_GU_VERTEX16_FMT, pblob, v_off + vi * PSP_GU_VERTEX16_SIZE
            )
            struct.pack_into(
                PSP_GU_VERTEX_FMT,
                expanded,
                ii * PSP_GU_VERTEX_SIZE,
                u_off + uq * uv_step,
                v_off_uv + vq * uv_step,
                r,
                g,
                b,
                a,
                0,
                127,
                0,
                0,
                ox + xq * pos_step,
                oy + yq * pos_step,
                oz + zq * pos_step,
            )
        return mat_idx, bytes(expanded)
    if pver == 6 and stride == 0:
        q_base = 16 + mcount * 16
        ox, oy, oz, pos_scale = struct.unpack_from(PSP_GU_POS_QUANT16_FMT, pblob, q_base + mesh_idx * PSP_GU_POS_QUANT16_SIZE)
        fmt = eflags & PSP_GU_MESH_FMT_MASK
        pos_step = pos_scale / 32768.0
        uv_step = PSP_GU_GLOBAL_UV16_SCALE / 32768.0
        expanded = bytearray(v_cnt * PSP_GU_VERTEX_SIZE)
        if fmt == PSP_GU_MESH_FMT_V16_C5650:
            for ii in range(v_cnt):
                uq, vq, col5650, xq, yq, zq = struct.unpack_from(
                    PSP_GU_VERTEX12_C5650_FMT, pblob, v_off + ii * PSP_GU_VERTEX12_C5650_SIZE
                )
                r, g, b, a = _unpack_color5650_rgba8888(col5650)
                struct.pack_into(
                    PSP_GU_VERTEX_FMT,
                    expanded,
                    ii * PSP_GU_VERTEX_SIZE,
                    PSP_GU_GLOBAL_UV16_OFFSET + uq * uv_step,
                    PSP_GU_GLOBAL_UV16_OFFSET + vq * uv_step,
                    r, g, b, a,
                    0, 127, 0, 0,
                    ox + xq * pos_step,
                    oy + yq * pos_step,
                    oz + zq * pos_step,
                )
            return mat_idx, bytes(expanded)
        if fmt == PSP_GU_MESH_FMT_V16_C8888:
            for ii in range(v_cnt):
                uq, vq, r, g, b, a, xq, yq, zq, _pad = struct.unpack_from(
                    PSP_GU_VERTEX16_FMT, pblob, v_off + ii * PSP_GU_VERTEX16_SIZE
                )
                struct.pack_into(
                    PSP_GU_VERTEX_FMT,
                    expanded,
                    ii * PSP_GU_VERTEX_SIZE,
                    PSP_GU_GLOBAL_UV16_OFFSET + uq * uv_step,
                    PSP_GU_GLOBAL_UV16_OFFSET + vq * uv_step,
                    r, g, b, a,
                    0, 127, 0, 0,
                    ox + xq * pos_step,
                    oy + yq * pos_step,
                    oz + zq * pos_step,
                )
            return mat_idx, bytes(expanded)
        if fmt == PSP_GU_MESH_FMT_V24_F32:
            nrm_bytes = struct.pack("<3bb", 0, 127, 0, 0)
            for ii in range(v_cnt):
                src_o = v_off + ii * PSP_GU_VERTEX24_SIZE
                dst_o = ii * PSP_GU_VERTEX_SIZE
                expanded[dst_o : dst_o + 12] = pblob[src_o : src_o + 12]
                expanded[dst_o + 12 : dst_o + 16] = nrm_bytes
                expanded[dst_o + 16 : dst_o + 28] = pblob[src_o + 12 : src_o + 24]
            return mat_idx, bytes(expanded)
        return None
    if pver == 5 and stride == PSP_GU_VERTEX24_SIZE:
        if unique:
            ioff = _align16(v_off + unique * PSP_GU_VERTEX24_SIZE)
            idxs = struct.unpack_from(f"<{v_cnt}H", pblob, ioff)
        else:
            idxs = range(v_cnt)
        expanded = bytearray(v_cnt * PSP_GU_VERTEX_SIZE)
        nrm_bytes = struct.pack("<3bb", 0, 127, 0, 0)
        for ii, vi in enumerate(idxs):
            src_o = v_off + vi * PSP_GU_VERTEX24_SIZE
            dst_o = ii * PSP_GU_VERTEX_SIZE
            expanded[dst_o : dst_o + 12] = pblob[src_o : src_o + 12]
            expanded[dst_o + 12 : dst_o + 16] = nrm_bytes
            expanded[dst_o + 16 : dst_o + 28] = pblob[src_o + 12 : src_o + 24]
        return mat_idx, bytes(expanded)
    if pver in (1, 2, 3) and stride == PSP_GU_VERTEX_SIZE:
        if unique:
            ioff = _align16(v_off + unique * PSP_GU_VERTEX_SIZE)
            idxs = struct.unpack_from(f"<{v_cnt}H", pblob, ioff)
            expanded = bytearray(v_cnt * PSP_GU_VERTEX_SIZE)
            for ii, vi in enumerate(idxs):
                src_o = v_off + vi * PSP_GU_VERTEX_SIZE
                dst_o = ii * PSP_GU_VERTEX_SIZE
                expanded[dst_o : dst_o + PSP_GU_VERTEX_SIZE] = pblob[src_o : src_o + PSP_GU_VERTEX_SIZE]
            return mat_idx, bytes(expanded)
        return mat_idx, pblob[v_off : v_off + v_cnt * PSP_GU_VERTEX_SIZE]
    return None


def _bake_all_black_prelit_colors(
    colors: list[tuple[int, int, int, int]],
    normals: list[tuple[float, float, float]],
    geom_flags: int,
    has_prelit: bool,
    has_normals: bool,
    is_skinned: bool,
) -> list[tuple[int, int, int, int]]:
    """Mirror rw_gu.cpp::prepare_static_lighting offline so PspGuVertex16 needs no normals."""
    if is_skinned or not (geom_flags & 0x20) or not has_prelit or not colors:
        return colors
    if any(r != 0 or g != 0 or b != 0 for r, g, b, _a in colors):
        return colors
    out: list[tuple[int, int, int, int]] = []
    use_nrm = has_normals and bool(geom_flags & 0x10)
    for i, (_r, _g, _b, a) in enumerate(colors):
        intensity = 0.65
        if use_nrm and i < len(normals):
            nx = _clamp_s8(normals[i][0])
            ny = _clamp_s8(normals[i][1])
            nz = _clamp_s8(normals[i][2])
            d = (nx * 0.28 + ny * 0.82 + nz * 0.50) / 127.0
            if d < 0.0:
                d = 0.0
            intensity = 0.58 + 0.42 * d
        lit = min(255, int(intensity * 255.0 + 0.5))
        out.append((lit, lit, lit, a))
    return out


def _build_psp_gu_geom_chunk_from_packed(
    packed_meshes: list[tuple[int, bytes]],
    version: int,
    *,
    indexed: bool = False,
    offline_strips: bool = False,
    optimize_world_strips: bool = False,
    opaque_mats: set[int] | None = None,
    merged_sphere: tuple[float, float, float, float] | None = None,
    compact: bool = False,
    world_grid: bool = False,
    static_24b: bool = False,
    compact_v6: bool = False,
    clean_degen: bool = False,
    stats_out: dict | None = None,
) -> bytes:
    """Build 0x00505351 ("PSP1") extension from pre-packed 28-byte expanded vertex arrays.

    When compact=True, emits PSP1 v4 (16-byte PspGuVertex16 + PspGuQuant16[mesh_count]).
    When compact_v6=True (and not world_grid), emits PSP1 v6 (linear per-mesh 12B/16B/24B
    + PspGuPosQuant16[mesh_count]), falling back to PSP1 v5 if all meshes use V24_F32.
    When static_24b=True (and not compact/v6), emits PSP1 v5 (24-byte float32 PspGuVertex24
    without unused normals, zero quantization, zero seams, shared world GU_MODEL).
    """
    if compact_v6 and not world_grid:
        nonempty = [(mi, ev) for mi, ev in packed_meshes if ev]
        if not nonempty:
            return _build_empty_merged_psp1_chunk(version)
        # Keep large MODLs (skyboxes, domes, giant alpha/effect meshes) in PSP1 v5 so they
        # retain PspGuChunk culling and fast -O2 v24 rendering (no v6 CPU fallback penalty).
        if any(_v28_mesh_exceeds_v6_pos_limit(ev) for _mi, ev in nonempty):
            if stats_out is not None:
                stats_out["psp1_v6_fallback_v5"] += 1
            return _build_psp_gu_geom_chunk_from_packed(
                nonempty,
                version,
                indexed=False,
                offline_strips=False,
                merged_sphere=merged_sphere,
                compact=False,
                world_grid=False,
                static_24b=True,
                compact_v6=False,
                clean_degen=False,
                stats_out=stats_out,
            )
        v6_entries: list[tuple[int, int, bytes, tuple[float, float, float, float]]] = []
        any_compact = False
        c5650_cnt = c8888_cnt = v24_cnt = 0
        for mat_idx, expanded_v28 in nonempty:
            fmt_flags, vbytes, qtuple = _pack_expanded_v28_to_v6_mesh(expanded_v28)
            fmt_kind = fmt_flags & PSP_GU_MESH_FMT_MASK
            if fmt_kind == PSP_GU_MESH_FMT_V16_C5650:
                any_compact = True
                c5650_cnt += 1
            elif fmt_kind == PSP_GU_MESH_FMT_V16_C8888:
                any_compact = True
                c8888_cnt += 1
            else:
                v24_cnt += 1
            v6_entries.append((mat_idx, fmt_flags, vbytes, qtuple))
        if not v6_entries:
            return _build_empty_merged_psp1_chunk(version)
        if not any_compact:
            if stats_out is not None:
                stats_out["psp1_v6_fallback_v5"] += 1
            return _build_psp_gu_geom_chunk_from_packed(
                [(mi, ev) for mi, ev in packed_meshes if ev],
                version,
                indexed=False,
                offline_strips=False,
                merged_sphere=merged_sphere,
                compact=False,
                world_grid=False,
                static_24b=True,
                compact_v6=False,
                clean_degen=False,
                stats_out=stats_out,
            )
        mesh_count = len(v6_entries)
        header_and_table = 16 + mesh_count * 16 + mesh_count * PSP_GU_POS_QUANT16_SIZE
        buf = bytearray(header_and_table)
        struct.pack_into("<4s3I", buf, 0, PSP_GU_GEOM_MAGIC, PSP_GU_VERSION_V6, mesh_count, 0)
        quant_base = 16 + mesh_count * 16
        for mi, (mat_idx, fmt_flags, vbytes, qtuple) in enumerate(v6_entries):
            struct.pack_into(PSP_GU_POS_QUANT16_FMT, buf, quant_base + mi * PSP_GU_POS_QUANT16_SIZE, *qtuple)
            pad = _align16(len(buf)) - len(buf)
            if pad:
                buf.extend(b"\0" * pad)
            v_off = len(buf)
            fmt_kind = fmt_flags & PSP_GU_MESH_FMT_MASK
            if fmt_kind == PSP_GU_MESH_FMT_V16_C5650:
                vsize = PSP_GU_VERTEX12_C5650_SIZE
            elif fmt_kind == PSP_GU_MESH_FMT_V16_C8888:
                vsize = PSP_GU_VERTEX16_SIZE
            else:
                vsize = PSP_GU_VERTEX24_SIZE
            v_cnt = len(vbytes) // vsize
            entry_flags = fmt_flags  # linear: (entry_flags & 0x0001FFFF) == 0
            attach_sphere = (merged_sphere is not None) and (mi == 0)
            if attach_sphere:
                entry_flags |= PSP_GU_MESH_HAS_SPHERE
            struct.pack_into("<4I", buf, 16 + mi * 16, mat_idx, v_cnt, v_off, entry_flags)
            buf.extend(vbytes)
            if attach_sphere and merged_sphere is not None:
                buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
                buf.extend(struct.pack("<4f", *merged_sphere))
        if stats_out is not None:
            stats_out["psp1_v6_blobs"] += 1
            stats_out["psp1_v6_c5650_meshes"] += c5650_cnt
            stats_out["psp1_v6_c8888_meshes"] += c8888_cnt
            stats_out["psp1_v6_v24_meshes"] += v24_cnt
        return _rw_chunk(PSP_GU_GEOM_CHUNK, bytes(buf), version)

    v16_meshes: list[tuple[int, bytes, tuple[float, float, float, float, float, float, float, int]]] | None = None
    if compact and packed_meshes:
        cand: list[tuple[int, bytes, tuple[float, float, float, float, float, float, float, int]]] = []
        ok_compact = True
        for mat_idx, expanded in packed_meshes:
            qres = _pack_expanded_v28_to_v16(expanded, world_grid=world_grid)
            if qres is None:
                ok_compact = False
                break
            cand.append((mat_idx, qres[0], qres[1]))
        if ok_compact:
            v16_meshes = cand

    if v16_meshes is not None:
        psp1_ver = 4
        vsize = PSP_GU_VERTEX16_SIZE
        mesh_count = len(v16_meshes)
        header_and_table = 16 + mesh_count * 16 + mesh_count * PSP_GU_QUANT16_SIZE
        buf = bytearray(header_and_table)
        struct.pack_into("<4s3I", buf, 0, PSP_GU_GEOM_MAGIC, psp1_ver, mesh_count, vsize)
        quant_base = 16 + mesh_count * 16
        for mi, (mat_idx, expanded16, qtuple) in enumerate(v16_meshes):
            struct.pack_into(PSP_GU_QUANT16_FMT, buf, quant_base + mi * PSP_GU_QUANT16_SIZE, *qtuple)
            pad = _align16(len(buf)) - len(buf)
            if pad:
                buf.extend(b"\0" * pad)
            v_off = len(buf)
            v_cnt = len(expanded16) // vsize
            unique: dict[bytes, int] = {}
            indices: list[int] = []
            for off in range(0, len(expanded16), vsize):
                vertex = expanded16[off : off + vsize]
                idx = unique.get(vertex)
                if idx is None:
                    idx = len(unique)
                    unique[vertex] = idx
                indices.append(idx)
            unique_count = len(unique)
            use_indices = (
                0 < unique_count <= 65536
                and _align16(unique_count * vsize) + v_cnt * 2 < len(expanded16)
            )
            entry_flags = unique_count if use_indices else 0
            strip_offsets: list[int] | None = None
            strip_elements: list[int] | None = None
            if offline_strips and use_indices and v_cnt >= 3 and (v_cnt % 3) == 0:
                offs, elems = build_ordered_strip_mesh(indices)
                if 0 < len(elems) < v_cnt and (len(elems) & 1) == 0:
                    strip_offsets = offs
                    strip_elements = elems
                    entry_flags |= PSP_GU_MESH_HAS_STRIP
            attach_sphere = (merged_sphere is not None) and (mi == 0)
            if attach_sphere:
                entry_flags |= PSP_GU_MESH_HAS_SPHERE

            struct.pack_into("<4I", buf, 16 + mi * 16, mat_idx, v_cnt, v_off, entry_flags)
            if use_indices:
                buf.extend(b"".join(unique))
                buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
                buf.extend(struct.pack(f"<{v_cnt}H", *indices))
            else:
                buf.extend(expanded16)
            if strip_offsets is not None and strip_elements is not None:
                buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
                block_count = (v_cnt + PSP_STRIP_BLOCK - 1) // PSP_STRIP_BLOCK
                buf.extend(struct.pack("<4I", len(strip_elements), block_count, 0, 0))
                buf.extend(struct.pack(f"<{len(strip_offsets)}I", *strip_offsets))
                buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
                buf.extend(struct.pack(f"<{len(strip_elements)}H", *strip_elements))
            if attach_sphere and merged_sphere is not None:
                buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
                buf.extend(struct.pack("<4f", *merged_sphere))
        return _rw_chunk(PSP_GU_GEOM_CHUNK, bytes(buf), version)

    use_v5 = static_24b
    use_v3 = offline_strips or (merged_sphere is not None)
    psp1_ver = 5 if use_v5 else (3 if use_v3 else (2 if indexed else 1))
    vsize = PSP_GU_VERTEX24_SIZE if use_v5 else PSP_GU_VERTEX_SIZE
    prepared_meshes: list[tuple[int, bytes, dict[bytes, int], list[int]]] = []
    degen_removed = 0
    for mat_idx, expanded_v28 in packed_meshes:
        expanded = _pack_expanded_v28_to_v24(expanded_v28) if use_v5 else expanded_v28
        unique: dict[bytes, int] = {}
        indices: list[int] = []
        if indexed or use_v3 or clean_degen:
            for off in range(0, len(expanded), vsize):
                vertex = expanded[off : off + vsize]
                idx = unique.get(vertex)
                if idx is None:
                    idx = len(unique)
                    unique[vertex] = idx
                indices.append(idx)
        if clean_degen:
            kept_tris: list[tuple[int, int, int]] = []
            for ti in range(0, len(indices) - 2, 3):
                i0, i1, i2 = indices[ti], indices[ti + 1], indices[ti + 2]
                if i0 == i1 or i1 == i2 or i0 == i2:
                    degen_removed += 1
                    continue
                kept_tris.append((i0, i1, i2))
            if not kept_tris:
                continue
            if len(kept_tris) * 3 != len(indices):
                old_verts = list(unique.keys())
                new_unique: dict[bytes, int] = {}
                new_indices: list[int] = []
                new_expanded = bytearray(len(kept_tris) * 3 * vsize)
                dst = 0
                for i0, i1, i2 in kept_tris:
                    for oi in (i0, i1, i2):
                        vb = old_verts[oi]
                        new_expanded[dst : dst + vsize] = vb
                        dst += vsize
                        ni = new_unique.get(vb)
                        if ni is None:
                            ni = len(new_unique)
                            new_unique[vb] = ni
                        new_indices.append(ni)
                expanded = bytes(new_expanded)
                unique = new_unique
                indices = new_indices
        prepared_meshes.append((mat_idx, expanded, unique, indices))

    if stats_out is not None and degen_removed:
        stats_out["jsp_degen_tris_removed"] += degen_removed

    if clean_degen and not prepared_meshes:
        return _build_empty_merged_psp1_chunk(version)

    mesh_count = len(prepared_meshes)
    header_and_table = 16 + mesh_count * 16
    buf = bytearray(header_and_table)
    struct.pack_into("<4s3I", buf, 0, PSP_GU_GEOM_MAGIC, psp1_ver, mesh_count, vsize)

    for mi, (mat_idx, expanded, unique, indices) in enumerate(prepared_meshes):
        pad = _align16(len(buf)) - len(buf)
        if pad:
            buf.extend(b"\0" * pad)
        v_off = len(buf)
        v_cnt = len(expanded) // vsize
        unique_count = len(unique)
        use_indices = (
            (indexed or use_v3)
            and 0 < unique_count <= 65536
            and _align16(unique_count * vsize) + v_cnt * 2 < len(expanded)
        )
        entry_flags = unique_count if use_indices else 0
        strip_offsets = None
        strip_elements = None
        if offline_strips and use_indices and v_cnt >= 3 and (v_cnt % 3) == 0:
            offs, elems = build_ordered_strip_mesh(indices)
            best_offs = offs if (0 < len(elems) < v_cnt and (len(elems) & 1) == 0) else None
            best_elems = elems if best_offs is not None else None
            if optimize_world_strips and world_grid and (opaque_mats is None or mat_idx in opaque_mats):
                # Reorder only opaque meshes (all vertex alpha == 255 and opaque material/texture)
                # so transparent draw order stays untouched.
                all_opaque = all(vb[11] == 255 for vb in unique)
                if all_opaque:
                    opt_indices, opt_offs, opt_elems = build_optimized_world_strip_mesh(indices)
                    if (
                        0 < len(opt_elems) < v_cnt
                        and (len(opt_elems) & 1) == 0
                        and (best_elems is None or len(opt_elems) < len(best_elems))
                    ):
                        indices = opt_indices
                        best_offs = opt_offs
                        best_elems = opt_elems
            if best_offs is not None and best_elems is not None:
                strip_offsets = best_offs
                strip_elements = best_elems
                entry_flags |= PSP_GU_MESH_HAS_STRIP
        attach_sphere = (merged_sphere is not None) and (mi == 0)
        if attach_sphere:
            entry_flags |= PSP_GU_MESH_HAS_SPHERE

        struct.pack_into("<4I", buf, 16 + mi * 16, mat_idx, v_cnt, v_off, entry_flags)
        if use_indices:
            buf.extend(b"".join(unique))
            buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
            buf.extend(struct.pack(f"<{v_cnt}H", *indices))
        else:
            buf.extend(expanded)
        if strip_offsets is not None and strip_elements is not None:
            buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
            block_count = (v_cnt + PSP_STRIP_BLOCK - 1) // PSP_STRIP_BLOCK
            buf.extend(struct.pack("<4I", len(strip_elements), block_count, 0, 0))
            buf.extend(struct.pack(f"<{len(strip_offsets)}I", *strip_offsets))
            buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
            buf.extend(struct.pack(f"<{len(strip_elements)}H", *strip_elements))
        if attach_sphere and merged_sphere is not None:
            buf.extend(b"\0" * (_align16(len(buf)) - len(buf)))
            buf.extend(struct.pack("<4f", *merged_sphere))
    return _rw_chunk(PSP_GU_GEOM_CHUNK, bytes(buf), version)


def _build_empty_merged_psp1_chunk(version: int) -> bytes:
    """Build 16-byte PSP1 v3 marker (mesh_count=0) for a JSP peer merged into a lead atomic."""
    return _rw_chunk(PSP_GU_GEOM_CHUNK, struct.pack("<4s3I", PSP_GU_GEOM_MAGIC, 3, 0, PSP_GU_VERTEX_SIZE), version)


def _build_psp_gu_geom_chunk(
    verts: list[tuple[float, float, float]],
    uvs: list[tuple[float, float]],
    colors: list[tuple[int, int, int, int]],
    normals: list[tuple[float, float, float]],
    mesh_draws: list[tuple[int, list[tuple[int, int, int]]]],
    version: int,
    *,
    indexed: bool = False,
    offline_strips: bool = False,
    optimize_world_strips: bool = False,
    opaque_mats: set[int] | None = None,
    compact: bool = False,
    world_grid: bool = False,
    static_24b: bool = False,
    compact_v6: bool = False,
    clean_degen: bool = False,
    stats_out: dict | None = None,
) -> bytes:
    """Build 0x00505351 ("PSP1") extension: pre-aligned GU triangle-list vertex arrays per material."""
    # Header/table stay 16B each. v2 flags=unique count (0=expanded fallback);
    # v3 optionally appends 16B-aligned offline ordered strips and/or merged sphere;
    # v4 uses 16-byte quantized PspGuVertex16 + PspGuQuant16[mesh_count];
    # v6 uses linear per-mesh 12B/16B/24B + PspGuPosQuant16[mesh_count].
    packed_meshes: list[tuple[int, bytes]] = []
    for mat_idx, tri_list in mesh_draws:
        expanded = bytearray()
        for a, b, c in tri_list:
            for vi in (a, b, c):
                u, v = uvs[vi]
                r, g, bl, al = colors[vi]
                nx, ny, nz = normals[vi]
                x, y, z = verts[vi]
                expanded.extend(
                    struct.pack(
                        PSP_GU_VERTEX_FMT,
                        u,
                        v,
                        r,
                        g,
                        bl,
                        al,
                        _clamp_s8(nx),
                        _clamp_s8(ny),
                        _clamp_s8(nz),
                        0,
                        x,
                        y,
                        z,
                    )
                )
        packed_meshes.append((mat_idx, bytes(expanded)))
    return _build_psp_gu_geom_chunk_from_packed(
        packed_meshes,
        version,
        indexed=indexed,
        offline_strips=offline_strips,
        optimize_world_strips=optimize_world_strips,
        opaque_mats=opaque_mats,
        compact=compact,
        world_grid=world_grid,
        static_24b=static_24b,
        compact_v6=compact_v6,
        clean_degen=clean_degen,
        stats_out=stats_out,
    )


def _decode_ps2_native_skin(skin_bytes: bytes) -> dict:
    """Parse PS2 native 0x116 RpSkin extension (matching librw ps2skin.cpp)."""
    st = single(list(sections(skin_bytes)), 0x01)
    plat = struct.unpack_from("<I", skin_bytes, st.start)[0]
    if plat != 4:
        raise FormatError(f"Native skin не PS2 (platform={plat})")
    num_bones, num_used, num_weights, _res = struct.unpack_from("<4B", skin_bytes, st.start + 4)
    pos = st.start + 8
    old_format = num_used == 0
    if old_format:
        used_bones = list(range(num_bones))
        num_used = num_bones
        num_weights = 4
    else:
        used_bones = list(struct.unpack_from(f"<{num_used}B", skin_bytes, pos))
        pos += num_used
    inv_size = num_bones * 64
    if pos + inv_size > st.end:
        raise FormatError("Inverse bind matrices выходят за границы PS2 native skin")
    inv_matrices = skin_bytes[pos : pos + inv_size]
    return {
        "num_bones": num_bones,
        "num_used": num_used,
        "num_weights": num_weights,
        "used_bones": used_bones,
        "inv_matrices": inv_matrices,
    }


def _encode_standard_skin(
    skin_info: dict,
    vert_indices: list[tuple[int, int, int, int]],
    vert_weights: list[tuple[float, float, float, float]],
    version: int,
) -> bytes:
    """Build standard little-endian RW3.5 0x116 RpSkin chunk."""
    num_bones = skin_info["num_bones"]
    used_bones = skin_info["used_bones"]
    num_weights = skin_info["num_weights"]
    out = bytearray()
    out.extend(struct.pack("<4B", num_bones, len(used_bones), num_weights, 0))
    out.extend(bytes(used_bones))
    for idx4 in vert_indices:
        out.extend(struct.pack("<4B", *idx4))
    for w4 in vert_weights:
        out.extend(struct.pack("<4f", *w4))
    out.extend(skin_info["inv_matrices"])
    # No skin split data (3 x u32 zeros)
    out.extend(struct.pack("<3I", 0, 0, 0))
    return _rw_chunk(0x116, bytes(out), version)


def _decode_standard_skin(payload: bytes, num_verts: int) -> tuple[dict, list[tuple[int, int, int, int]], list[tuple[float, float, float, float]]] | None:
    """Decode standard little-endian RW3.5 0x116 RpSkin chunk."""
    if len(payload) < 4:
        return None
    num_bones, num_used, num_weights, _pad = struct.unpack_from("<4B", payload, 0)
    if num_bones == 0 or num_bones > 64:
        return None
    off = 4
    if off + num_used > len(payload):
        return None
    used_bones = list(payload[off : off + num_used])
    off += num_used
    need = num_verts * 20 + num_bones * 64
    if off + need > len(payload):
        return None
    vert_indices = [struct.unpack_from("<4B", payload, off + i * 4) for i in range(num_verts)]
    off += num_verts * 4
    vert_weights = [struct.unpack_from("<4f", payload, off + i * 16) for i in range(num_verts)]
    off += num_verts * 16
    inv_matrices = payload[off : off + num_bones * 64]
    skin_info = {
        "num_bones": num_bones,
        "num_used": num_used,
        "num_weights": num_weights,
        "used_bones": used_bones,
        "inv_matrices": inv_matrices,
    }
    return skin_info, vert_indices, vert_weights


def _extract_material_alphas(data: bytes, mat_sec) -> list[int]:
    """Return alpha [0..255] for each material slot in a 0x08 MaterialList."""
    mp = children(data, mat_sec)
    st = single(mp, 0x01)
    num_mats = struct.unpack_from("<I", data, st.start)[0]
    mat_chunks = [c for c in mp if c.kind == 0x07]
    alphas: list[int] = []
    chunk_cursor = 0
    for i in range(num_mats):
        ref = struct.unpack_from("<i", data, st.start + 4 + i * 4)[0] if st.start + 4 + (i + 1) * 4 <= st.end else -1
        if ref >= 0 and ref < len(alphas):
            alphas.append(alphas[ref])
        elif chunk_cursor < len(mat_chunks):
            mc = mat_chunks[chunk_cursor]
            chunk_cursor += 1
            ms = single(children(data, mc), 0x01)
            _, _r, _g, _b, al = struct.unpack_from("<I4B", data, ms.start)
            alphas.append(al)
        else:
            alphas.append(255)
    return alphas


def _extract_material_tex_names(data: bytes, mat_sec) -> list[str]:
    """Return texture names for each material slot in a 0x08 MaterialList."""
    mp = children(data, mat_sec)
    st = single(mp, 0x01)
    num_mats = struct.unpack_from("<I", data, st.start)[0]
    mat_chunks = [c for c in mp if c.kind == 0x07]
    names: list[str] = []
    chunk_cursor = 0
    for i in range(num_mats):
        ref = struct.unpack_from("<i", data, st.start + 4 + i * 4)[0] if st.start + 4 + (i + 1) * 4 <= st.end else -1
        if 0 <= ref < len(names):
            names.append(names[ref])
        elif chunk_cursor < len(mat_chunks):
            mc = mat_chunks[chunk_cursor]
            chunk_cursor += 1
            mcp = children(data, mc)
            ms = single(mcp, 0x01)
            tname = ""
            if ms.end - ms.start >= 16:
                is_tex = struct.unpack_from("<I", data, ms.start + 12)[0]
                if is_tex:
                    for tc in mcp:
                        if tc.kind == 0x06:
                            strs = [c for c in children(data, tc) if c.kind == 0x02]
                            if strs:
                                tname = data[strs[0].start : strs[0].end].split(b"\x00", 1)[0].decode("latin1", "replace")
                            break
            names.append(tname)
        else:
            names.append("")
    return names


def _sanitize_skin_weights_for_hwskin(
    num_bones: int,
    vert_indices: list[tuple[int, int, int, int]],
    vert_weights: list[tuple[float, float, float, float]],
    all_tris: list[tuple[int, int, int, int]],
) -> tuple[list[tuple[int, int, int, int]], list[tuple[float, float, float, float]], int]:
    """Drop export noise (<0.002) and trim rare >8-bone triangles to <=8 bones for 100% GE hwskin.

    Returns (clean_indices, clean_weights, trimmed_tri_count).
    """
    if num_bones <= 0 or num_bones > 64:
        return vert_indices, vert_weights, 0
    nv = len(vert_indices)
    # Per-vertex mutable list of [bone, weight] sorted descending by weight
    vpairs: list[list[list]] = []
    vmasks: list[int] = [0] * nv
    for vi in range(nv):
        bi4 = vert_indices[vi]
        bw4 = vert_weights[vi]
        accum: dict[int, float] = {}
        for k in range(4):
            w = float(bw4[k])
            if w <= PSP_SKIN_MIN_WEIGHT:
                continue
            b = int(bi4[k])
            if b < 0 or b >= num_bones:
                b = 0
            accum[b] = accum.get(b, 0.0) + w
        if not accum:
            b0 = int(bi4[0]) if 0 <= int(bi4[0]) < num_bones else 0
            pairs = [[b0, 1.0]]
        else:
            pairs = sorted(([b, w] for b, w in accum.items()), key=lambda p: (-p[1], p[0]))[:4]
            s = sum(p[1] for p in pairs)
            if s > 0.0:
                inv = 1.0 / s
                for p in pairs:
                    p[1] *= inv
        vpairs.append(pairs)
        m = 0
        for b, _w in pairs:
            m |= 1 << b
        vmasks[vi] = m

    trimmed = 0
    for a, b, c, _mi in all_tris:
        if a >= nv or b >= nv or c >= nv:
            continue
        tri_mask = vmasks[a] | vmasks[b] | vmasks[c]
        if tri_mask.bit_count() <= 8:
            continue
        trimmed += 1
        tri_verts = (a, b, c)
        # Drop the smallest secondary weight on one vertex until the triangle uses <=8 bones.
        while (vmasks[a] | vmasks[b] | vmasks[c]).bit_count() > 8:
            # Count how many of the 3 vertices reference each bone
            bcount: dict[int, int] = {}
            for vi in tri_verts:
                for bn, _w in vpairs[vi]:
                    bcount[bn] = bcount.get(bn, 0) + 1
            best_cand = None
            for vi in tri_verts:
                if len(vpairs[vi]) <= 1:
                    continue
                for pi, (bn, w) in enumerate(vpairs[vi]):
                    # Prefer dropping a bone unique to 1 vertex of the triangle (guaranteed -1 bone)
                    # and with the smallest weight.
                    score = (0 if bcount.get(bn, 0) == 1 else 1, w, vi, pi)
                    if best_cand is None or score < best_cand[0]:
                        best_cand = (score, vi, pi)
            if best_cand is None:
                break
            _, vi, pi = best_cand
            del vpairs[vi][pi]
            s = sum(p[1] for p in vpairs[vi])
            if s > 0.0:
                inv = 1.0 / s
                for p in vpairs[vi]:
                    p[1] *= inv
            m = 0
            for bn, _w in vpairs[vi]:
                m |= 1 << bn
            vmasks[vi] = m

    out_idx: list[tuple[int, int, int, int]] = []
    out_wgt: list[tuple[float, float, float, float]] = []
    for pairs in vpairs:
        idx4 = [0, 0, 0, 0]
        wgt4 = [0.0, 0.0, 0.0, 0.0]
        for k, (bn, w) in enumerate(pairs[:4]):
            idx4[k] = bn
            wgt4[k] = w
        out_idx.append((idx4[0], idx4[1], idx4[2], idx4[3]))
        out_wgt.append((wgt4[0], wgt4[1], wgt4[2], wgt4[3]))
    return out_idx, out_wgt, trimmed


def _stabilize_palette_py(bones: list[int], prev: list[int]) -> list[int]:
    """Mirror psp_skin_stabilize_palette: keep matching bones in their previous GE slots."""
    count = len(bones)
    ordered = [-1] * count
    used = [False] * count
    for slot in range(min(count, len(prev))):
        pb = prev[slot]
        for i in range(count):
            if not used[i] and bones[i] == pb:
                ordered[slot] = pb
                used[i] = True
                break
    for slot in range(count):
        if ordered[slot] != -1:
            continue
        for i in range(count):
            if not used[i]:
                ordered[slot] = bones[i]
                used[i] = True
                break
    return ordered


def _cluster_skin_material_tris(
    tris: list[tuple[int, int, int]], vmasks: list[int], prev_mask: int
) -> tuple[list[tuple[int, int, int]], int]:
    """Offline greedy <=8-bone clustering for one opaque material (minimizes GE batches & uploads)."""
    if len(tris) < 3:
        m = 0
        for a, b, c in tris:
            m |= vmasks[a] | vmasks[b] | vmasks[c]
        return list(tris), m
    tmasks = [vmasks[a] | vmasks[b] | vmasks[c] for a, b, c in tris]
    n = len(tris)
    # Fast check: if all triangles already fit in 8 bones, keep original order
    union_all = 0
    for tm in tmasks:
        union_all |= tm
    if union_all.bit_count() <= 8:
        return list(tris), union_all

    assigned = [False] * n
    groups: list[tuple[int, list[int]]] = []
    remaining = n
    # Sort indices by descending bone count for tighter packing
    by_size = sorted(range(n), key=lambda i: (-tmasks[i].bit_count(), i))
    while remaining > 0:
        seed = -1
        for i in by_size:
            if not assigned[i]:
                seed = i
                break
        if seed < 0:
            break
        gmask = tmasks[seed]
        glist = [seed]
        assigned[seed] = True
        remaining -= 1
        # First pass: absorb all triangles whose bones are already a subset of gmask
        # Second pass: greedily absorb triangles adding the fewest new bones while <= 8
        changed = True
        while changed and remaining > 0:
            changed = False
            # Subset pass
            for i in range(n):
                if not assigned[i] and (tmasks[i] & ~gmask) == 0:
                    assigned[i] = True
                    glist.append(i)
                    remaining -= 1
                    changed = True
            if gmask.bit_count() == 8 or remaining == 0:
                break
            best_i = -1
            best_key = None
            for i in range(n):
                if assigned[i]:
                    continue
                u = gmask | tmasks[i]
                uc = u.bit_count()
                if uc > 8:
                    continue
                added = uc - gmask.bit_count()
                overlap = (gmask & tmasks[i]).bit_count()
                key = (added, -overlap, i)
                if best_key is None or key < best_key:
                    best_key = key
                    best_i = i
            if best_i >= 0:
                assigned[best_i] = True
                glist.append(best_i)
                gmask |= tmasks[best_i]
                remaining -= 1
                changed = True
        glist.sort()
        groups.append((gmask, glist))

    # Order groups to maximize palette overlap with previous batch (minimizing sceGuBoneMatrix)
    gused = [False] * len(groups)
    ordered_tris: list[tuple[int, int, int]] = []
    cur_mask = prev_mask
    for _ in range(len(groups)):
        best_g = -1
        best_score = None
        for gi, (gm, _gl) in enumerate(groups):
            if gused[gi]:
                continue
            ov = (gm & cur_mask).bit_count() if cur_mask else 0
            score = (-ov, gi)
            if best_score is None or score < best_score:
                best_score = score
                best_g = gi
        gused[best_g] = True
        gm, gl = groups[best_g]
        cur_mask = gm
        for ti in gl:
            ordered_tris.append(tris[ti])
    return ordered_tris, cur_mask


def _skin_compact_layout(nb: int) -> tuple[int, int, int, int]:
    """Return (uv_off, col_off, pos_off, stride) matching psp_skin_compact.h."""
    uv_off = (nb + 1) & ~1
    col_off = (uv_off + 4 + 3) & ~3
    pos_off = col_off + 4
    stride = pos_off + 8
    return uv_off, col_off, pos_off, stride


def _quantize_weights_u8(wslots: list[float]) -> list[int]:
    """Quantize float weights to uint8 (128 == 1.0f) with exact sum == 128."""
    nb = len(wslots)
    tot = sum(w for w in wslots if w > 0.0)
    if tot <= 1e-6:
        return [128] + [0] * (nb - 1)
    scale = 128.0 / tot
    q = []
    frac = []
    for w in wslots:
        val = (w * scale) if w > 0.0 else 0.0
        qi = min(128, max(0, int(val + 0.5)))
        q.append(qi)
        frac.append(val - qi)
    s = sum(q)
    while s < 128:
        best = max((i for i in range(nb) if q[i] < 128), key=lambda i: frac[i])
        q[best] += 1
        frac[best] -= 1.0
        s += 1
    while s > 128:
        best = min((i for i in range(nb) if q[i] > 0), key=lambda i: frac[i])
        q[best] -= 1
        frac[best] += 1.0
        s -= 1
    return q


def _compute_skin_quant(
    verts: list[tuple[float, float, float]], uvs: list[tuple[float, float]]
) -> tuple[float, float, float, float, float, float, float, int] | None:
    if not verts:
        return None
    minx = miny = minz = 1e30
    maxx = maxy = maxz = -1e30
    for x, y, z in verts:
        if not (math.isfinite(x) and math.isfinite(y) and math.isfinite(z)):
            return None
        if x < minx: minx = x
        if x > maxx: maxx = x
        if y < miny: miny = y
        if y > maxy: maxy = y
        if z < minz: minz = z
        if z > maxz: maxz = z
    minu = minv = 1e30
    maxu = maxv = -1e30
    if uvs:
        for u, v in uvs:
            if not (math.isfinite(u) and math.isfinite(v)):
                return None
            if u < minu: minu = u
            if u > maxu: maxu = u
            if v < minv: minv = v
            if v > maxv: maxv = v
    else:
        minu = minv = maxu = maxv = 0.0
    ox = float(round(0.5 * (minx + maxx)))
    oy = float(round(0.5 * (miny + maxy)))
    oz = float(round(0.5 * (minz + maxz)))
    half_span = max(
        abs(minx - ox), abs(maxx - ox),
        abs(miny - oy), abs(maxy - oy),
        abs(minz - oz), abs(maxz - oz),
    )
    pos_scale = 0.5
    while half_span > pos_scale * (32767.0 / 32768.0):
        pos_scale *= 2.0
        if pos_scale > 1024.0:
            return None
    u_off = float(math.floor(minu))
    v_off = float(math.floor(minv))
    uv_span = max(maxu - u_off, maxv - v_off)
    uv_scale = 1.0
    while uv_span > uv_scale * (65535.0 / 32768.0):
        uv_scale *= 2.0
        if uv_scale > 128.0:
            return None
    return (ox, oy, oz, pos_scale, u_off, v_off, uv_scale, 0)


def _build_psp_baked_skin_chunk(
    *,
    num_bones: int,
    inv_matrices: bytes,
    verts: list[tuple[float, float, float]],
    uvs: list[tuple[float, float]],
    colors: list[tuple[int, int, int, int]],
    normals: list[tuple[float, float, float]],
    geom_flags: int,
    has_prelit: bool,
    has_normals: bool,
    vert_indices: list[tuple[int, int, int, int]],
    vert_weights: list[tuple[float, float, float, float]],
    all_tris: list[tuple[int, int, int, int]],
    mat_alphas: list[int],
    version: int,
    compact: bool = False,
    skin_w8: bool = False,
    skin_q16: bool = False,
    skin_strips: bool = True,
    decimate_heavy_skins: bool = False,
    stats_out: dict | None = None,
) -> bytes | None:
    """Build 0x00505352 ("PSK1") offline-baked hardware skinning extension."""
    if skin_q16 and (compact or skin_w8):
        raise ValueError("skin_q16 (PSK1 v4) is mutually exclusive with compact (v2) and skin_w8 (v3)")

    def _v4_skip() -> None:
        if skin_q16 and stats_out is not None:
            stats_out["psk1_v4_fallback_skipped"] += 1

    nv = len(verts)
    num_mats = len(mat_alphas)
    if num_bones <= 0 or num_bones > 64 or nv == 0 or nv > 65535 or num_mats == 0 or not all_tris:
        _v4_skip()
        return None
    if len(inv_matrices) < num_bones * 64:
        _v4_skip()
        return None

    use_v4 = bool(skin_q16)
    if use_v4:
        if has_prelit or (geom_flags & 0x08) or nv > PSP_BAKED_SKIN_V4_MAX_VERTS:
            _v4_skip()
            return None
        pos_limit = PSP_BAKED_SKIN_V4_POS_SCALE * (32767.0 / 32768.0)
        for i in range(nv):
            px, py, pz = verts[i]
            if not (math.isfinite(px) and math.isfinite(py) and math.isfinite(pz)):
                _v4_skip()
                return None
            if abs(px) > pos_limit or abs(py) > pos_limit or abs(pz) > pos_limit:
                _v4_skip()
                return None
            u, v = uvs[i] if i < len(uvs) else (0.0, 0.0)
            if not (math.isfinite(u) and math.isfinite(v)):
                _v4_skip()
                return None
            if u < -16.0 or u >= 16.0 or v < -16.0 or v >= 16.0:
                _v4_skip()
                return None

    # 1. Bake vertex colors (exact match to rw_gu.cpp::build_skin_cache)
    use_dyn_light = (geom_flags & 0x20) != 0  # rpGEOMETRYLIGHT
    baked_colors = bytearray(nv * 4)
    baked_u32: list[int] = [0] * nv
    for i in range(nv):
        if has_prelit and i < len(colors):
            cr, cg, cb, ca = colors[i]
        else:
            cr, cg, cb, ca = 255, 255, 255, 255
        if use_dyn_light:
            ndotl = 0.65
            if has_normals and i < len(normals):
                nx, ny, nz = normals[i]
                d = nx * 0.28 + ny * 0.82 + nz * 0.50
                if d < 0.0:
                    d = 0.0
                ndotl = 0.58 + 0.42 * d
            lit = min(255, int(ndotl * 255.0 + 0.5))
            if has_prelit:
                cr = min(255, cr + lit)
                cg = min(255, cg + lit)
                cb = min(255, cb + lit)
            else:
                cr = cg = cb = lit
        word = (cr & 0xFF) | ((cg & 0xFF) << 8) | ((cb & 0xFF) << 16) | ((ca & 0xFF) << 24)
        baked_u32[i] = word
        struct.pack_into("<I", baked_colors, i * 4, word)

    # 2. Compute vertex bone masks and exact per-bone bind-pose AABBs (psp_skin_compute_bone_bounds)
    vmasks = [0] * nv
    bmin = [[1e30, 1e30, 1e30] for _ in range(num_bones)]
    bmax = [[-1e30, -1e30, -1e30] for _ in range(num_bones)]
    bused = [False] * num_bones
    for vi in range(nv):
        px, py, pz = verts[vi]
        bi4 = vert_indices[vi]
        bw4 = vert_weights[vi]
        m = 0
        any_w = False
        for k in range(4):
            w = float(bw4[k])
            if w <= PSP_SKIN_MIN_WEIGHT:
                continue
            b = int(bi4[k])
            if b < 0 or b >= num_bones:
                b = 0
            m |= 1 << b
            any_w = True
            if px < bmin[b][0]: bmin[b][0] = px
            if py < bmin[b][1]: bmin[b][1] = py
            if pz < bmin[b][2]: bmin[b][2] = pz
            if px > bmax[b][0]: bmax[b][0] = px
            if py > bmax[b][1]: bmax[b][1] = py
            if pz > bmax[b][2]: bmax[b][2] = pz
            bused[b] = True
        if not any_w:
            m = 1
            if px < bmin[0][0]: bmin[0][0] = px
            if py < bmin[0][1]: bmin[0][1] = py
            if pz < bmin[0][2]: bmin[0][2] = pz
            if px > bmax[0][0]: bmax[0][0] = px
            if py > bmax[0][1]: bmax[0][1] = py
            if pz > bmax[0][2]: bmax[0][2] = pz
            bused[0] = True
        vmasks[vi] = m

    bone_bounds_buf = bytearray(num_bones * 24)
    for b in range(num_bones):
        if bused[b]:
            cx = 0.5 * (bmin[b][0] + bmax[b][0])
            cy = 0.5 * (bmin[b][1] + bmax[b][1])
            cz = 0.5 * (bmin[b][2] + bmax[b][2])
            ex = 0.5 * (bmax[b][0] - bmin[b][0])
            ey = 0.5 * (bmax[b][1] - bmin[b][1])
            ez = 0.5 * (bmax[b][2] - bmin[b][2])
            struct.pack_into("<6f", bone_bounds_buf, b * 24, cx, cy, cz, ex, ey, ez)
        else:
            struct.pack_into("<6f", bone_bounds_buf, b * 24, 0.0, 0.0, 0.0, -1.0, 0.0, 0.0)

    # 3. Preconvert inverse bind matrices to ScePspFMatrix4 (rwmat_to_psp)
    inv_binds_buf = bytearray(num_bones * 64)
    for b in range(num_bones):
        # RwMatrix: right(3f), flags(I), up(3f), pad1(I), at(3f), pad2(I), pos(3f), pad3(I)
        rx, ry, rz, _, ux, uy, uz, _, ax, ay, az, _, px, py, pz, _ = struct.unpack_from(
            "<3fI3fI3fI3fI", inv_matrices, b * 64
        )
        struct.pack_into(
            "<16f",
            inv_binds_buf,
            b * 64,
            rx, ry, rz, 0.0,
            ux, uy, uz, 0.0,
            ax, ay, az, 0.0,
            px, py, pz, 1.0,
        )

    if decimate_heavy_skins and all_tris:
        dec_tris, dec_removed = decimate_skin_tris_safe(
            verts, uvs, vert_indices, vert_weights, all_tris
        )
        if dec_removed > 0:
            all_tris = dec_tris
            if stats_out is not None:
                stats_out["skin_decimated_tris"] += dec_removed

    # 4. Group triangles by material, cluster opaque materials into <=8-bone runs, plan & pack batches
    by_mat: list[list[tuple[int, int, int]]] = [[] for _ in range(num_mats)]
    for a, b, c, mi in all_tris:
        if a >= nv or b >= nv or c >= nv:
            continue
        m_idx = mi if num_mats > 1 else 0
        if 0 <= m_idx < num_mats:
            by_mat[m_idx].append((a, b, c))

    # Plan batches per material
    planned: list[dict] = []
    prev_mask = 0
    for mi in range(num_mats):
        mtris = by_mat[mi]
        if not mtris:
            continue
        if mat_alphas[mi] >= 255:
            mtris, prev_mask = _cluster_skin_material_tris(mtris, vmasks, prev_mask)
        # Split into consecutive <=8-bone batches
        cur_tris: list[tuple[int, int, int]] = []
        cur_mask = 0
        for tri in mtris:
            tm = vmasks[tri[0]] | vmasks[tri[1]] | vmasks[tri[2]]
            if tm.bit_count() > 8:
                _v4_skip()
                return None  # safety fallback
            if cur_tris and (cur_mask | tm).bit_count() > 8:
                bones = [b for b in range(num_bones) if (cur_mask >> b) & 1]
                planned.append({"material": mi, "bones": bones, "tris": cur_tris})
                cur_tris = [tri]
                cur_mask = tm
            else:
                cur_tris.append(tri)
                cur_mask |= tm
        if cur_tris:
            bones = [b for b in range(num_bones) if (cur_mask >> b) & 1]
            planned.append({"material": mi, "bones": bones, "tris": cur_tris})

    if not planned or len(planned) > 4096:
        _v4_skip()
        return None

    # Stabilize palettes across consecutive batches to maximize GE bone slot reuse
    for bi in range(1, len(planned)):
        planned[bi]["bones"] = _stabilize_palette_py(planned[bi]["bones"], planned[bi - 1]["bones"])

    # 5. Pack immutable GE payload (aligned vertices + uint16 indices per batch)
    use_v3 = bool(skin_w8) and not use_v4
    skin_quant = _compute_skin_quant(verts, uvs) if (compact and not use_v3 and not use_v4) else None
    use_v2 = skin_quant is not None
    if use_v2:
        q_ox, q_oy, q_oz, q_ps, q_uo, q_vo, q_uvs, _qf = skin_quant
        pos_inv = 32768.0 / q_ps
        uv_inv = 32768.0 / q_uvs
    v4_pos_inv = 32768.0 / PSP_BAKED_SKIN_V4_POS_SCALE
    v4_emit_strips = use_v4 and bool(skin_strips)
    payload = bytearray()
    batches_buf = bytearray()
    used_mask = 0
    first_cursor = 0
    stripped_batches = 0
    for binfo in planned:
        bones = binfo["bones"]
        bc = len(bones)
        for bn in bones:
            used_mask |= 1 << bn
        bone_slot = {bn: slot for slot, bn in enumerate(bones)}
        tris = binfo["tris"]
        remap: dict[int, int] = {}
        unique_verts: list[int] = []
        local_tris: list[tuple[int, int, int]] = []
        flat_idx: list[int] = []
        for a, b, c in tris:
            lt: list[int] = []
            for vi in (a, b, c):
                lv = remap.get(vi)
                if lv is None:
                    lv = len(unique_verts)
                    remap[vi] = lv
                    unique_verts.append(vi)
                lt.append(lv)
                flat_idx.append(lv)
            local_tris.append((lt[0], lt[1], lt[2]))
        vcount = len(unique_verts)
        if vcount == 0 or vcount > 65535:
            _v4_skip()
            return None

        v_off = len(payload)
        if use_v4:
            uv_off, col_off, pos_off, stride = _skin_q16_layout(bc)
        elif use_v2:
            uv_off, col_off, pos_off, stride = _skin_compact_layout(bc)
        elif use_v3:
            tail_off = (bc + 3) & ~3
            stride = tail_off + 24
        else:
            stride = 24 + bc * 4
        vbuf = bytearray(vcount * stride)
        for lv, vi in enumerate(unique_verts):
            bi4 = vert_indices[vi]
            bw4 = vert_weights[vi]
            wslots = [0.0] * bc
            wsum = 0.0
            dropped = 0.0
            for k in range(4):
                wk = float(bw4[k])
                if wk <= PSP_SKIN_MIN_WEIGHT:
                    if wk > 0.0:
                        dropped += wk
                    continue
                bn = int(bi4[k])
                if bn < 0 or bn >= num_bones:
                    bn = 0
                sl = bone_slot.get(bn)
                if sl is not None:
                    wslots[sl] += wk
                wsum += wk
            if wsum < 0.001:
                sl0 = bone_slot.get(0, 0)
                wslots[sl0] = 1.0
            elif dropped > 0.0:
                scale = (wsum + dropped) / wsum
                wslots = [w * scale for w in wslots]
            off = lv * stride
            u, v = uvs[vi] if vi < len(uvs) else (0.0, 0.0)
            px, py, pz = verts[vi]
            if use_v4:
                wq = _quantize_weights_u8(wslots)
                vbuf[off : off + bc] = bytes(wq)
                uq, vq = _pack_global_uv16(u, v)
                col5551 = _pack_color5551_gray(baked_u32[vi] & 0xFF)
                xq = _clamp_int(round(px * v4_pos_inv), -32768, 32767)
                yq = _clamp_int(round(py * v4_pos_inv), -32768, 32767)
                zq = _clamp_int(round(pz * v4_pos_inv), -32768, 32767)
                struct.pack_into("<2H", vbuf, off + uv_off, uq, vq)
                struct.pack_into("<H", vbuf, off + col_off, col5551)
                struct.pack_into("<3h", vbuf, off + pos_off, xq, yq, zq)
            elif use_v2:
                wq = _quantize_weights_u8(wslots)
                vbuf[off : off + bc] = bytes(wq)
                uq = min(65535, max(0, int(round((u - q_uo) * uv_inv))))
                vq = min(65535, max(0, int(round((v - q_vo) * uv_inv))))
                xq = min(32767, max(-32768, int(round((px - q_ox) * pos_inv))))
                yq = min(32767, max(-32768, int(round((py - q_oy) * pos_inv))))
                zq = min(32767, max(-32768, int(round((pz - q_oz) * pos_inv))))
                struct.pack_into("<2H", vbuf, off + uv_off, uq, vq)
                struct.pack_into("<I", vbuf, off + col_off, baked_u32[vi])
                struct.pack_into("<4h", vbuf, off + pos_off, xq, yq, zq, 0)
            elif use_v3:
                wq = _quantize_weights_u8(wslots)
                vbuf[off : off + bc] = bytes(wq)
                struct.pack_into("<2fI3f", vbuf, off + tail_off, u, v, baked_u32[vi], px, py, pz)
            else:
                struct.pack_into(f"<{bc}f", vbuf, off, *wslots)
                struct.pack_into("<2fI3f", vbuf, off + bc * 4, u, v, baked_u32[vi], px, py, pz)

        # For PSK1 v4, deduplicate bit-for-bit identical packed vertices (merges PS2 VIF
        # packet boundary duplicates -> smaller vertex buffer + dramatically longer strips).
        if use_v4 and vcount > 3:
            dedup_map: dict[bytes, int] = {}
            dedup_remap = [0] * vcount
            dedup_vbuf = bytearray()
            for lv in range(vcount):
                vb = bytes(vbuf[lv * stride : (lv + 1) * stride])
                di = dedup_map.get(vb)
                if di is None:
                    di = len(dedup_map)
                    dedup_map[vb] = di
                    dedup_vbuf.extend(vb)
                dedup_remap[lv] = di
            if len(dedup_map) < vcount:
                vbuf = dedup_vbuf
                vcount = len(dedup_map)
                local_tris = [
                    (dedup_remap[a], dedup_remap[b], dedup_remap[c])
                    for a, b, c in local_tris
                ]
                flat_idx = [dedup_remap[ix] for ix in flat_idx]

        if v4_emit_strips:
            strip_idx = build_skin_triangle_strip(local_tris)
            if len(strip_idx) < 3:
                _v4_skip()
                return None
            out_indices = strip_idx
            stripped_batches += 1
        else:
            out_indices = flat_idx
        icount = len(out_indices)
        local_idx = struct.pack(f"<{icount}H", *out_indices)

        payload.extend(vbuf)
        if len(payload) & 15:
            payload.extend(b"\0" * (16 - (len(payload) & 15)))
        i_off = len(payload)
        payload.extend(local_idx)
        if len(payload) & 15:
            payload.extend(b"\0" * (16 - (len(payload) & 15)))
        if len(payload) > 512 * 1024:
            _v4_skip()
            return None

        b8 = bones + [0] * (8 - bc)
        batches_buf.extend(
            struct.pack(
                "<6I9B3x",
                first_cursor,
                icount,
                binfo["material"],
                v_off,
                i_off,
                vcount,
                bc,
                *b8,
            )
        )
        first_cursor += icount

    # 6. Assemble 16-byte-aligned PSK1 block (v1/v3/v4: 64B header; v2: 64B header + 32B PspGuQuant16)
    hdr_size = 64 + (PSP_GU_QUANT16_SIZE if use_v2 else 0)
    baked_colors_off = _align16(hdr_size)
    bone_bounds_off = _align16(baked_colors_off + len(baked_colors))
    inv_binds_off = _align16(bone_bounds_off + len(bone_bounds_buf))
    batches_off = _align16(inv_binds_off + len(inv_binds_buf))
    payload_off = _align16(batches_off + len(batches_buf))
    total_bytes = _align16(payload_off + len(payload))
    if total_bytes > 768 * 1024:
        _v4_skip()
        return None

    psk_ver = (
        PSP_BAKED_SKIN_VERSION_Q16
        if use_v4
        else (
            PSP_BAKED_SKIN_VERSION_COMPACT
            if use_v2
            else (PSP_BAKED_SKIN_VERSION_W8 if use_v3 else PSP_BAKED_SKIN_VERSION)
        )
    )
    reserved0 = PSP_BAKED_SKIN_FLAG_STRIP if v4_emit_strips else 0

    blob = bytearray(total_bytes)
    struct.pack_into(
        "<6IQ8I",
        blob,
        0,
        struct.unpack("<I", PSP_BAKED_SKIN_MAGIC)[0],
        psk_ver,
        num_bones,
        nv,
        len(planned),
        total_bytes,
        used_mask,
        baked_colors_off,
        bone_bounds_off,
        inv_binds_off,
        batches_off,
        payload_off,
        len(payload),
        reserved0,
        0,
    )
    if use_v2 and skin_quant is not None:
        struct.pack_into(PSP_GU_QUANT16_FMT, blob, 64, *skin_quant)
    blob[baked_colors_off : baked_colors_off + len(baked_colors)] = baked_colors
    blob[bone_bounds_off : bone_bounds_off + len(bone_bounds_buf)] = bone_bounds_buf
    blob[inv_binds_off : inv_binds_off + len(inv_binds_buf)] = inv_binds_buf
    blob[batches_off : batches_off + len(batches_buf)] = batches_buf
    blob[payload_off : payload_off + len(payload)] = payload
    if use_v4 and stats_out is not None:
        stats_out["psk1_v4_blobs"] += 1
        stats_out["psk1_v4_stripped_batches"] += stripped_batches
    return _rw_chunk(PSP_BAKED_SKIN_CHUNK, bytes(blob), version)


def _sync_skin_used_bones(
    skin_info: dict,
    vert_indices: list[tuple[int, int, int, int]],
    vert_weights: list[tuple[float, float, float, float]],
) -> None:
    """Keep 0x116 RpSkin used_bones synchronized after weight sanitization/trimming."""
    num_bones = skin_info["num_bones"]
    actual = sorted(
        {
            idx4[k]
            for idx4, w4 in zip(vert_indices, vert_weights)
            for k in range(4)
            if w4[k] > 0.0 and 0 <= idx4[k] < num_bones
        }
    )
    if actual:
        skin_info["used_bones"] = actual
        skin_info["num_used"] = len(actual)


def _clump_has_hanim(blob: bytes, parts: list) -> bool:
    """Return True if a Clump's 0x0E FrameList contains at least one 0x11E RpHAnim hierarchy."""
    for part in parts:
        if part.kind != 0x0E:
            continue
        for fchild in children(blob, part):
            if fchild.kind != 0x03:
                continue
            for ext in children(blob, fchild):
                if ext.kind == 0x11E and ext.end - ext.start >= 12:
                    num_nodes = struct.unpack_from("<I", blob, ext.start + 8)[0]
                    if num_nodes > 0:
                        return True
    return False


def _convert_geometry_chunk(
    data: bytes,
    geom_sec,
    stats: dict,
    *,
    indexed: bool = False,
    offline_strips: bool = False,
    optimize_world_strips: bool = False,
    opaque_tex_names: set[str] | None = None,
    offline_skins: bool = False,
    offline_skins_w8: bool = False,
    compact_skins_v4: bool = False,
    fallback_skin_w8: bool = False,
    no_skin_strips: bool = False,
    decimate_heavy_skins: bool = False,
    sanitize_skins: bool = False,
    compact_verts: bool = False,
    static_24b: bool = False,
    compact_modl_v6: bool = False,
    clean_degen: bool = False,
    world_grid: bool = False,
    clump_has_hanim: bool = False,
    asset_name: str = "",
) -> bytes:
    """Convert one 0x0F RpGeometry chunk: uninstance PS2 native VIF + attach PSP1 GU chunk."""
    if compact_skins_v4 and (offline_skins or offline_skins_w8):
        raise ValueError("compact_skins_v4 is mutually exclusive with offline_skins and offline_skins_w8")
    gp = children(data, geom_sec)
    info = single(gp, 0x01)
    mat_sec = single(gp, 0x08)
    ext_sec = single(gp, 0x03)
    ver = geom_sec.version
    need_world_opaque_mats = optimize_world_strips and world_grid and opaque_tex_names is not None
    mat_tex_names = (
        _extract_material_tex_names(data, mat_sec)
        if ((compact_modl_v6 and not world_grid) or need_world_opaque_mats)
        else []
    )
    world_opaque_mats: set[int] | None = None
    if need_world_opaque_mats:
        mat_alphas_opt = _extract_material_alphas(data, mat_sec)
        world_opaque_mats = {
            mi
            for mi, tn in enumerate(mat_tex_names)
            if (mi >= len(mat_alphas_opt) or mat_alphas_opt[mi] == 255)
            and not _jsp_texture_unsafe_for_merge(tn, opaque_tex_names)
        }
    skip_v6_for_geom = (
        ("disco" in asset_name.lower())
        or any(tn.lower() == "sign_gl" or "disco" in tn.lower() for tn in mat_tex_names)
    )

    flags, num_tris, num_verts, num_morphs = unpack(data, "<4I", info.start, info.end)
    if num_morphs < 1:
        raise FormatError(f"Ожидался хотя бы 1 morph target, найдено {num_morphs}")
    ext_children = children(data, ext_sec)

    if flags & 0x01000000:
        if num_morphs != 1:
            raise FormatError(f"Ожидался 1 morph target для PS2 native geometry, найдено {num_morphs}")
        # Native PS2 VIF geometry -> uninstance to standard RW3.5 + BinMesh + PSP1 GU
        stats["native_geoms"] += 1
        bm = single(ext_children, 0x50E)
        nd = single(ext_children, 0x510)
        bm_flags, bm_meshes, bm_total = unpack(data, "<3I", bm.start, bm.end)
        is_strip = bm_flags == 1

        # Note: RW3.5 PS2 0x510 struct header length field can over-report padded size;
        # read platform + per-mesh blocks directly from nd.start + 12 bounded by nd.end.
        pos = nd.start + 12
        if pos + 4 > nd.end:
            raise FormatError("Оборванная секция PS2 NativeData (0x510)")
        plat = struct.unpack_from("<I", data, pos)[0]
        if plat != 4:
            raise FormatError(f"NativeData не PS2 (platform={plat})")
        pos += 4

        all_verts: list[tuple[float, float, float]] = []
        all_uvs: list[tuple[float, float]] = []
        all_cols: list[tuple[int, int, int, int]] = []
        all_nrms: list[tuple[float, float, float]] = []
        all_sidx: list[tuple[int, int, int, int]] = []
        all_swgt: list[tuple[float, float, float, float]] = []
        binmesh_meshes: list[tuple[int, list[int]]] = []
        all_tris: list[tuple[int, int, int, int]] = []
        mesh_draws: list[tuple[int, list[tuple[int, int, int]]]] = []
        any_uv = False
        any_col = False
        any_nrm = False
        any_skin = False

        for mi in range(bm_meshes):
            expected_idx, mat_idx = unpack(data, "<2I", bm.start + 12 + mi * 8, bm.end)
            if pos + 8 > nd.end:
                raise FormatError("Оборванный заголовок mesh в PS2 NativeData")
            dsz, _norefs = struct.unpack_from("<2I", data, pos)
            pos += 8
            if pos + dsz > nd.end:
                raise FormatError("Данные mesh выходят за границы PS2 NativeData")
            decoded = decode_vif_mesh(data[pos : pos + dsz], is_strip)
            pos += dsz

            m_pts = decoded["positions"]
            if len(m_pts) != expected_idx:
                raise FormatError(f"Число вершин VIF ({len(m_pts)}) != BinMesh ({expected_idx})")

            base_v = len(all_verts)
            m_indices = list(range(base_v, base_v + len(m_pts)))
            all_verts.extend(m_pts)
            all_uvs.extend(decoded["uvs"])
            all_cols.extend(decoded["colors"])
            all_nrms.extend(decoded["normals"])
            all_sidx.extend(decoded["skin_indices"])
            all_swgt.extend(decoded["skin_weights"])
            any_uv = any_uv or decoded["has_uv"]
            any_col = any_col or decoded["has_color"]
            any_nrm = any_nrm or decoded["has_normal"]
            any_skin = any_skin or decoded["has_skin_weights"]
            binmesh_meshes.append((mat_idx, m_indices))

            if is_strip:
                mtris = _strip_to_triangles(m_indices, decoded["adcs"], mat_idx)
            else:
                mtris = [
                    (m_indices[i], m_indices[i + 1], m_indices[i + 2], mat_idx)
                    for i in range(0, len(m_indices) - 2, 3)
                ]
            all_tris.extend(mtris)
            mesh_draws.append((mat_idx, [(a, b, c) for a, b, c, _ in mtris]))

        nv = len(all_verts)
        nt = len(all_tris)
        if nv > 65535:
            raise FormatError(f"Слишком много вершин после uninstance ({nv} > 65535)")

        # Build clean standard RW3.5 flags (clear NATIVE 0x01000000)
        new_flags = flags & ~0x01000000
        if any_col:
            new_flags |= 0x08  # rpGEOMETRYPRELIT
        else:
            new_flags &= ~0x08
        if any_nrm:
            new_flags |= 0x10  # rpGEOMETRYNORMALS
        else:
            new_flags &= ~0x10
        if any_uv:
            new_flags = (new_flags & ~0x00FF0000) | 0x00010004  # 1 UV set + TEXTURED
        else:
            new_flags &= ~(0x00FF0000 | 0x04 | 0x80)

        # Standard RW3.5 geometry struct body
        gbody = bytearray()
        gbody.extend(struct.pack("<4I", new_flags, nt, nv, 1))
        if new_flags & 0x08:
            for r, g, b, a in all_cols:
                gbody.extend(struct.pack("<4B", r, g, b, a))
        if any_uv:
            for u, v in all_uvs:
                gbody.extend(struct.pack("<2f", u, v))
        for a, b, c, mat_idx in all_tris:
            # RW3.5 RpTriangle stream layout: v2, v1, matId, v3 (see gc_geometry.py & librw)
            gbody.extend(struct.pack("<4H", b, a, mat_idx, c))
        cx, cy, cz, rad = _compute_bounding_sphere(all_verts)
        gbody.extend(struct.pack("<4f2I", cx, cy, cz, rad, 1, 1 if (new_flags & 0x10) else 0))
        for x, y, z in all_verts:
            gbody.extend(struct.pack("<3f", x, y, z))
        if new_flags & 0x10:
            for nx, ny, nz in all_nrms:
                gbody.extend(struct.pack("<3f", nx, ny, nz))

        # Build standard 0x50E BinMesh chunk (preserving exact strip indices for xJSP / CCOL!)
        bm_out = bytearray()
        bm_out.extend(struct.pack("<3I", bm_flags, len(binmesh_meshes), bm_total))
        for mat_idx, m_indices in binmesh_meshes:
            bm_out.extend(struct.pack("<2I", len(m_indices), mat_idx))
            bm_out.extend(struct.pack(f"<{len(m_indices)}I", *m_indices))

        # Rebuild extensions: new BinMesh + converted standard Skin (if any) + other extensions (drop 0x510 NativeData) + PSP1 GU (+ optional PSK1)
        new_exts = [_rw_chunk(0x50E, bytes(bm_out), ver)]
        baked_skin_chunk: bytes | None = None
        for ec in ext_children:
            if ec.kind in (0x50E, 0x510, 0x134, PSP_GU_GEOM_CHUNK, PSP_BAKED_SKIN_CHUNK):
                continue
            if ec.kind == 0x116:
                skin_info = _decode_ps2_native_skin(data[ec.start : ec.end])
                if not any_skin and skin_info["num_used"] == 1:
                    rigid_bone = skin_info["used_bones"][0]
                    all_sidx = [(rigid_bone, 0, 0, 0)] * nv
                    all_swgt = [(1.0, 0.0, 0.0, 0.0)] * nv
                if sanitize_skins or offline_skins or offline_skins_w8 or compact_skins_v4:
                    all_sidx, all_swgt, trimmed = _sanitize_skin_weights_for_hwskin(
                        skin_info["num_bones"], all_sidx, all_swgt, all_tris
                    )
                    _sync_skin_used_bones(skin_info, all_sidx, all_swgt)
                    stats["skin_trimmed_tris"] += trimmed
                if offline_skins or offline_skins_w8 or compact_skins_v4:
                    mat_alphas = _extract_material_alphas(data, mat_sec)
                    baked_skin_chunk = _build_psp_baked_skin_chunk(
                        num_bones=skin_info["num_bones"],
                        inv_matrices=skin_info["inv_matrices"],
                        verts=all_verts,
                        uvs=all_uvs,
                        colors=all_cols,
                        normals=all_nrms,
                        geom_flags=new_flags,
                        has_prelit=(new_flags & 0x08) != 0,
                        has_normals=(new_flags & 0x10) != 0,
                        vert_indices=all_sidx,
                        vert_weights=all_swgt,
                        all_tris=all_tris,
                        mat_alphas=mat_alphas,
                        version=ec.version,
                        compact=compact_verts and not compact_skins_v4,
                        skin_w8=offline_skins_w8,
                        skin_q16=compact_skins_v4,
                        skin_strips=not no_skin_strips,
                        decimate_heavy_skins=decimate_heavy_skins,
                        stats_out=stats,
                    )
                    if baked_skin_chunk is None and compact_skins_v4 and fallback_skin_w8:
                        baked_skin_chunk = _build_psp_baked_skin_chunk(
                            num_bones=skin_info["num_bones"],
                            inv_matrices=skin_info["inv_matrices"],
                            verts=all_verts,
                            uvs=all_uvs,
                            colors=all_cols,
                            normals=all_nrms,
                            geom_flags=new_flags,
                            has_prelit=(new_flags & 0x08) != 0,
                            has_normals=(new_flags & 0x10) != 0,
                            vert_indices=all_sidx,
                            vert_weights=all_swgt,
                            all_tris=all_tris,
                            mat_alphas=mat_alphas,
                            version=ec.version,
                            compact=False,
                            skin_w8=True,
                            skin_q16=False,
                            skin_strips=False,
                            decimate_heavy_skins=decimate_heavy_skins,
                            stats_out=stats,
                        )
                        if baked_skin_chunk is not None:
                            stats["psk1_v3_fallback_blobs"] += 1
                    if baked_skin_chunk is not None:
                        stats["baked_skins"] += 1
                new_exts.append(_encode_standard_skin(skin_info, all_sidx, all_swgt, ec.version))
                stats["skinned_geoms"] += 1
            else:
                new_exts.append(_rw_chunk(ec.kind, data[ec.start : ec.end], ec.version))
        is_skinned = any(ec.kind == 0x116 for ec in ext_children)
        if is_skinned and clump_has_hanim and baked_skin_chunk is not None:
            # Skinned clumps with RpHAnim + baked PSK1 always render through render_skinned_atomic
            # and never touch PSP1; omitting dead PSP1 v1 saves ~67 MiB across archives and load RAM.
            stats["skipped_skin_psp1"] += 1
        else:
            use_v6 = compact_modl_v6 and not world_grid and not is_skinned and not skip_v6_for_geom
            use_compact = compact_verts and not is_skinned and not use_v6
            use_v24 = static_24b and not use_compact and not is_skinned and not use_v6
            gu_cols = _bake_all_black_prelit_colors(
                all_cols, all_nrms, new_flags, (new_flags & 0x08) != 0, (new_flags & 0x10) != 0, is_skinned
            ) if (use_compact or use_v24 or use_v6) else all_cols
            psp1_chunk = _build_psp_gu_geom_chunk(
                all_verts, all_uvs, gu_cols, all_nrms, mesh_draws, ver,
                indexed=(indexed or use_compact) and not is_skinned and not use_v6,
                offline_strips=offline_strips and not is_skinned and not use_v6,
                optimize_world_strips=optimize_world_strips and world_grid and not is_skinned and not use_v6,
                opaque_mats=world_opaque_mats,
                compact=use_compact,
                world_grid=world_grid,
                static_24b=use_v24,
                compact_v6=use_v6,
                clean_degen=clean_degen and world_grid and not is_skinned,
                stats_out=stats,
            )
            if len(psp1_chunk) >= 28:
                emitted_ver = struct.unpack_from("<I", psp1_chunk, 16)[0]
                if emitted_ver == 4:
                    stats["compact_v4_geoms"] += 1
                elif emitted_ver == 5:
                    stats["static_v5_geoms"] += 1
            new_exts.append(psp1_chunk)
        if baked_skin_chunk is not None:
            new_exts.append(baked_skin_chunk)

        mat_raw = _rw_chunk(0x08, data[mat_sec.start : mat_sec.end], mat_sec.version)
        ext_raw = _rw_chunk(0x03, b"".join(new_exts), ext_sec.version)
        return _rw_chunk(0x0F, _rw_chunk(0x01, bytes(gbody), info.version) + mat_raw + ext_raw, ver)

    # Standard little-endian RW3.5 geometry -> validate & append PSP1 GU extension
    stats["std_geoms"] += 1
    pos = info.start + 16
    colors = [(255, 255, 255, 255)] * num_verts
    if flags & 0x08:
        colors = [unpack(data, "<4B", pos + i * 4, info.end) for i in range(num_verts)]
        pos += num_verts * 4
    num_uv_sets = (flags >> 16) & 0xFF
    if num_uv_sets == 0 and (flags & 0x80):
        num_uv_sets = 2
    elif num_uv_sets == 0 and (flags & 0x04):
        num_uv_sets = 1
    uvs = [(0.0, 0.0)] * num_verts
    if num_uv_sets > 0:
        uvs = [unpack(data, "<2f", pos + i * 8, info.end) for i in range(num_verts)]
        pos += num_uv_sets * num_verts * 8
    tris = [unpack(data, "<4H", pos + i * 8, info.end) for i in range(num_tris)]
    pos += num_tris * 8
    sphere = unpack(data, "<4f2I", pos, info.end)
    pos += 24
    has_verts, has_norms = sphere[4], sphere[5]
    verts = [(0.0, 0.0, 0.0)] * num_verts
    if has_verts:
        verts = [unpack(data, "<3f", pos + i * 12, info.end) for i in range(num_verts)]
        pos += num_verts * 12
    normals = [(0.0, 1.0, 0.0)] * num_verts
    repaired_normals = []
    normal_pos = pos
    if has_norms:
        if pos + num_verts * 12 > info.end:
            raise FormatError("Оборванные нормали геометрии")
        normals = [struct.unpack_from("<3f", data, pos + i * 12) for i in range(num_verts)]
        repaired_normals = _repair_degenerate_normals(verts, normals, tris)
        stats["repaired_degenerate_normals"] += len(repaired_normals)
        pos += num_verts * 12

    # Group triangles by material index for PSP1 GU draw batches
    by_mat: dict[int, list[tuple[int, int, int]]] = {}
    for v2, v1, mat_idx, v3 in tris:
        if v1 >= num_verts or v2 >= num_verts or v3 >= num_verts:
            raise FormatError("Индекс треугольника выходит за num_verts")
        by_mat.setdefault(mat_idx, []).append((v1, v2, v3))
    mesh_draws = [(m, tlist) for m, tlist in sorted(by_mat.items()) if tlist]

    new_exts = []
    baked_skin_chunk: bytes | None = None
    is_skinned = False
    for ec in ext_children:
        if ec.kind in (PSP_GU_GEOM_CHUNK, PSP_BAKED_SKIN_CHUNK):
            continue
        if ec.kind == 0x116:
            is_skinned = True
            stats["skinned_geoms"] += 1
            if sanitize_skins or offline_skins or offline_skins_w8 or compact_skins_v4:
                decoded = _decode_standard_skin(data[ec.start : ec.end], num_verts)
                if decoded is not None:
                    skin_info, std_sidx, std_swgt = decoded
                    std_all_tris = [(v1, v2, v3, mat_idx) for (v2, v1, mat_idx, v3) in tris]
                    std_sidx, std_swgt, trimmed = _sanitize_skin_weights_for_hwskin(
                        skin_info["num_bones"], std_sidx, std_swgt, std_all_tris
                    )
                    _sync_skin_used_bones(skin_info, std_sidx, std_swgt)
                    stats["skin_trimmed_tris"] += trimmed
                    if offline_skins or offline_skins_w8 or compact_skins_v4:
                        mat_alphas = _extract_material_alphas(data, mat_sec)
                        baked_skin_chunk = _build_psp_baked_skin_chunk(
                            num_bones=skin_info["num_bones"],
                            inv_matrices=skin_info["inv_matrices"],
                            verts=verts,
                            uvs=uvs,
                            colors=colors,
                            normals=normals,
                            geom_flags=flags,
                            has_prelit=(flags & 0x08) != 0,
                            has_normals=bool(has_norms),
                            vert_indices=std_sidx,
                            vert_weights=std_swgt,
                            all_tris=std_all_tris,
                            mat_alphas=mat_alphas,
                            version=ec.version,
                            compact=compact_verts and not compact_skins_v4,
                            skin_w8=offline_skins_w8,
                            skin_q16=compact_skins_v4,
                            skin_strips=not no_skin_strips,
                            decimate_heavy_skins=decimate_heavy_skins,
                            stats_out=stats,
                        )
                        if baked_skin_chunk is None and compact_skins_v4 and fallback_skin_w8:
                            baked_skin_chunk = _build_psp_baked_skin_chunk(
                                num_bones=skin_info["num_bones"],
                                inv_matrices=skin_info["inv_matrices"],
                                verts=verts,
                                uvs=uvs,
                                colors=colors,
                                normals=normals,
                                geom_flags=flags,
                                has_prelit=(flags & 0x08) != 0,
                                has_normals=bool(has_norms),
                                vert_indices=std_sidx,
                                vert_weights=std_swgt,
                                all_tris=std_all_tris,
                                mat_alphas=mat_alphas,
                                version=ec.version,
                                compact=False,
                                skin_w8=True,
                                skin_q16=False,
                                skin_strips=False,
                                decimate_heavy_skins=decimate_heavy_skins,
                                stats_out=stats,
                            )
                            if baked_skin_chunk is not None:
                                stats["psk1_v3_fallback_blobs"] += 1
                        if baked_skin_chunk is not None:
                            stats["baked_skins"] += 1
                    new_exts.append(_encode_standard_skin(skin_info, std_sidx, std_swgt, ec.version))
                    continue
        new_exts.append(_rw_chunk(ec.kind, data[ec.start : ec.end], ec.version))
    if is_skinned and clump_has_hanim and baked_skin_chunk is not None:
        stats["skipped_skin_psp1"] += 1
    else:
        use_v6 = compact_modl_v6 and not world_grid and not is_skinned and not skip_v6_for_geom
        use_compact = compact_verts and not is_skinned and not use_v6
        use_v24 = static_24b and not use_compact and not is_skinned and not use_v6
        gu_cols = _bake_all_black_prelit_colors(
            colors, normals, flags, (flags & 0x08) != 0, bool(has_norms), is_skinned
        ) if (use_compact or use_v24 or use_v6) else colors
        psp1_chunk = _build_psp_gu_geom_chunk(
            verts, uvs, gu_cols, normals, mesh_draws, ver,
            indexed=(indexed or use_compact) and not is_skinned and not use_v6,
            offline_strips=offline_strips and not is_skinned and not use_v6,
            optimize_world_strips=optimize_world_strips and world_grid and not is_skinned and not use_v6,
            opaque_mats=world_opaque_mats,
            compact=use_compact,
            world_grid=world_grid,
            static_24b=use_v24,
            compact_v6=use_v6,
            clean_degen=clean_degen and world_grid and not is_skinned,
            stats_out=stats,
        )
        if len(psp1_chunk) >= 28:
            emitted_ver = struct.unpack_from("<I", psp1_chunk, 16)[0]
            if emitted_ver == 4:
                stats["compact_v4_geoms"] += 1
            elif emitted_ver == 5:
                stats["static_v5_geoms"] += 1
        new_exts.append(psp1_chunk)
    if baked_skin_chunk is not None:
        new_exts.append(baked_skin_chunk)

    info_body = bytearray(data[info.start : info.end])
    for i in repaired_normals:
        struct.pack_into("<3f", info_body, normal_pos - info.start + i * 12, *normals[i])
    info_raw = _rw_chunk(0x01, bytes(info_body), info.version)
    mat_raw = _rw_chunk(0x08, data[mat_sec.start : mat_sec.end], mat_sec.version)
    ext_raw = _rw_chunk(0x03, b"".join(new_exts), ext_sec.version)
    return _rw_chunk(0x0F, info_raw + mat_raw + ext_raw, ver)


def convert_ps2_clump_to_psp(
    blob: bytes,
    *,
    indexed: bool = False,
    offline_strips: bool = False,
    optimize_world_strips: bool = False,
    opaque_tex_names: set[str] | None = None,
    offline_skins: bool = False,
    offline_skins_w8: bool = False,
    compact_skins_v4: bool = False,
    fallback_skin_w8: bool = False,
    no_skin_strips: bool = False,
    decimate_heavy_skins: bool = False,
    sanitize_skins: bool = False,
    compact_verts: bool = False,
    static_24b: bool = False,
    compact_modl_v6: bool = False,
    clean_degen: bool = False,
    world_grid: bool = False,
    asset_name: str = "",
) -> tuple[bytes, dict]:
    """Convert a PS2 RW3.5 Clump (0x10) into a PSP-ready standard RW3.5 Clump with PSP1 GU data."""
    if compact_skins_v4 and (offline_skins or offline_skins_w8):
        raise ValueError("compact_skins_v4 is mutually exclusive with offline_skins and offline_skins_w8")
    clump = single(list(sections(blob)), 0x10)
    parts = children(blob, clump)
    clump_has_hanim = _clump_has_hanim(blob, parts)
    stats = dict.fromkeys(GEOMETRY_STATS, 0)
    rebuilt_parts: list[bytes] = []

    for part in parts:
        if part.kind == 0x1A:  # GeometryList
            gl_parts = children(blob, part)
            gl_rebuilt = []
            for item in gl_parts:
                if item.kind == 0x0F:
                    gl_rebuilt.append(
                        _convert_geometry_chunk(
                            blob,
                            item,
                            stats,
                            indexed=indexed,
                            offline_strips=offline_strips,
                            optimize_world_strips=optimize_world_strips,
                            opaque_tex_names=opaque_tex_names,
                            offline_skins=offline_skins,
                            offline_skins_w8=offline_skins_w8,
                            compact_skins_v4=compact_skins_v4,
                            fallback_skin_w8=fallback_skin_w8,
                            no_skin_strips=no_skin_strips,
                            decimate_heavy_skins=decimate_heavy_skins,
                            sanitize_skins=sanitize_skins,
                            compact_verts=compact_verts,
                            static_24b=static_24b,
                            compact_modl_v6=compact_modl_v6,
                            clean_degen=clean_degen,
                            world_grid=world_grid,
                            clump_has_hanim=clump_has_hanim,
                            asset_name=asset_name,
                        )
                    )
                else:
                    gl_rebuilt.append(_rw_chunk(item.kind, blob[item.start : item.end], item.version))
            rebuilt_parts.append(_rw_chunk(0x1A, b"".join(gl_rebuilt), part.version))
        else:
            rebuilt_parts.append(_rw_chunk(part.kind, blob[part.start : part.end], part.version))

    return _rw_chunk(0x10, b"".join(rebuilt_parts), clump.version), stats


def convert_ps2_jsp_to_psp(
    blob: bytes,
    *,
    indexed: bool = False,
    offline_strips: bool = False,
    optimize_world_strips: bool = False,
    opaque_tex_names: set[str] | None = None,
    compact_verts: bool = False,
    static_24b: bool = False,
    clean_jsp_degen: bool = False,
) -> tuple[bytes, dict]:
    """Convert a PS2 JSP asset: either a 0x10 Clump or a 0xBEEF01/0xBEEF02 JSPINFO payload."""
    secs = list(sections(blob))
    if not secs:
        raise FormatError("Пустой JSP-ассет")
    if secs[0].kind == 0x10:
        return convert_ps2_clump_to_psp(
            blob, indexed=indexed, offline_strips=offline_strips,
            optimize_world_strips=optimize_world_strips,
            opaque_tex_names=opaque_tex_names,
            compact_verts=compact_verts, static_24b=static_24b,
            clean_degen=clean_jsp_degen, world_grid=True,
        )
    if secs[0].kind == 0xBEEF01:
        # Validate little-endian CCOL + JSP0 headers; already native little-endian MIPS!
        ccol = secs[0]
        if blob[ccol.start : ccol.start + 4] != b"CCOL":
            raise FormatError("Ожидалась little-endian сигнатура CCOL в PS2 JSPINFO")
        branches, tris = unpack(blob, "<2I", ccol.start + 4, ccol.end)
        if ccol.end - ccol.start != 12 + branches * 16 + tris * 8:
            raise FormatError("Некорректный размер CCOL в PS2 JSPINFO")
        if len(secs) < 2 or secs[1].kind != 0xBEEF02:
            raise FormatError("Отсутствует секция 0xBEEF02 в PS2 JSPINFO")
        info = secs[1]
        if blob[info.start : info.start + 4] != b"JSP\0":
            raise FormatError("Ожидалась сигнатура JSP\\0 в 0xBEEF02")
        ver, node_count = unpack(blob, "<2I", info.start + 4, info.end)
        if ver != 3 or info.end - info.start != 24 + node_count * 8:
            raise FormatError("Некорректный заголовок 0xBEEF02")
        return blob, {"jspinfo": True, "branches": branches, "triangles": tris, "nodes": node_count}
    raise FormatError(f"Неизвестный корневой чанк JSP: {secs[0].kind:#x}")


def _sphere_union(
    s1: tuple[float, float, float, float], s2: tuple[float, float, float, float]
) -> tuple[float, float, float, float]:
    dx = s2[0] - s1[0]
    dy = s2[1] - s1[1]
    dz = s2[2] - s1[2]
    d = math.sqrt(dx * dx + dy * dy + dz * dz)
    if d + s2[3] <= s1[3]:
        return s1
    if d + s1[3] <= s2[3]:
        return s2
    nr = 0.5 * (d + s1[3] + s2[3])
    t = (nr - s1[3]) / d if d > 1e-6 else 0.5
    return (s1[0] + dx * t, s1[1] + dy * t, s1[2] + dz * t, nr)


def _frame_list_identity_flags(blob: bytes, fl_sec) -> list[bool]:
    fl_struct = single(children(blob, fl_sec), 0x01)
    num_frames = struct.unpack_from("<I", blob, fl_struct.start)[0]
    frames = []
    pos = fl_struct.start + 4
    for _ in range(num_frames):
        vals = struct.unpack_from("<12fiI", blob, pos)
        pos += 56
        is_id = (
            vals[0] == 1.0 and vals[1] == 0.0 and vals[2] == 0.0
            and vals[3] == 0.0 and vals[4] == 1.0 and vals[5] == 0.0
            and vals[6] == 0.0 and vals[7] == 0.0 and vals[8] == 1.0
            and vals[9] == 0.0 and vals[10] == 0.0 and vals[11] == 0.0
        )
        frames.append((is_id, vals[12]))
    out: list[bool] = []
    for i in range(num_frames):
        ok = True
        cur = i
        seen = 0
        while cur >= 0 and cur < num_frames and seen < num_frames:
            is_id, parent = frames[cur]
            if not is_id:
                ok = False
                break
            if parent < 0:
                break
            cur = parent
            seen += 1
        out.append(ok)
    return out


def _extract_material_key(blob: bytes, geom_sec) -> tuple[str, tuple[int, int, int, int], int] | None:
    gp = children(blob, geom_sec)
    mat_sec = single(gp, 0x08)
    mats = [c for c in children(blob, mat_sec) if c.kind == 0x07]
    if len(mats) != 1:
        return None
    mp = children(blob, mats[0])
    ms = single(mp, 0x01)
    _, r, g, bl, al, _, is_tex = struct.unpack_from("<I4BII", blob, ms.start)
    tname = ""
    faddr = 0
    if is_tex:
        for tc in mp:
            if tc.kind == 0x06:
                tp = children(blob, tc)
                faddr = struct.unpack_from("<I", blob, single(tp, 0x01).start)[0]
                strs = [c for c in tp if c.kind == 0x02]
                if strs:
                    tname = blob[strs[0].start : strs[0].end].split(b"\x00", 1)[0].decode("latin1", "replace")
                break
    return (tname, (r, g, bl, al), faddr)


def _extract_geom_meta_and_psp1(blob: bytes, geom_sec):
    gp = children(blob, geom_sec)
    info = single(gp, 0x01)
    ext = single(gp, 0x03)
    flags, ntris, nverts, nmorphs = struct.unpack_from("<4I", blob, info.start)
    if nmorphs != 1:
        return None
    pos = info.start + 16
    all_black_prelit = False
    if flags & 0x08:
        prelit = blob[pos : pos + nverts * 4]
        if flags & 0x20 and nverts > 0:
            all_black_prelit = all(prelit[i] == 0 and prelit[i + 1] == 0 and prelit[i + 2] == 0 for i in range(0, len(prelit), 4))
        pos += nverts * 4
    nuv = (flags >> 16) & 0xFF
    if nuv == 0 and (flags & 0x80):
        nuv = 2
    elif nuv == 0 and (flags & 0x04):
        nuv = 1
    if nuv > 0:
        pos += nuv * nverts * 8
    pos += ntris * 8
    sphere = struct.unpack_from("<4f", blob, pos)
    ext_children = children(blob, ext)
    if any(ec.kind == 0x116 for ec in ext_children):
        return None
    psp1_sec = next((ec for ec in ext_children if ec.kind == PSP_GU_GEOM_CHUNK), None)
    if psp1_sec is None:
        return None
    pblob = blob[psp1_sec.start : psp1_sec.end]
    magic, pver, mc, stride = struct.unpack_from("<4s3I", pblob, 0)
    if magic != PSP_GU_GEOM_MAGIC or mc != 1:
        return None
    if pver in (4, 5):
        all_black_prelit = False  # Already baked offline into vertex RGB
    unpacked = unpack_psp1_mesh_to_v28(pblob, pver, stride, 0)
    if unpacked is None or unpacked[0] != 0:
        return None
    exp_bytes = unpacked[1]
    v_cnt = len(exp_bytes) // PSP_GU_VERTEX_SIZE
    has_vertex_alpha = any(
        exp_bytes[o + 11] < 252 for o in range(0, len(exp_bytes), PSP_GU_VERTEX_SIZE)
    )
    return {
        "sphere": sphere,
        "sphere_off": pos - info.start,
        "all_black_prelit": all_black_prelit,
        "has_vertex_alpha": has_vertex_alpha,
        "expanded": exp_bytes,
        "tris": v_cnt // 3,
        "psp1_version": psp1_sec.version,
    }


JSP_SHADOW_HACK_TEXTURES = frozenset(
    {
        "beach_towel",
        "wood_board_nails_singlev2",
        "wood_board_nails_singlev3",
        "glass_broken",
        "ground_path_alpha",
    }
)


def _jsp_texture_unsafe_for_merge(tex_name: str, opaque_tex_names: set[str] | None) -> bool:
    low = tex_name.lower()
    if low in JSP_SHADOW_HACK_TEXTURES or "shadow" in low or "lightpool" in low:
        return True
    if opaque_tex_names is not None and low and low not in opaque_tex_names:
        return True
    return False


def _replace_clump_psp1_chunks(
    blob: bytes,
    replacements: dict[int, bytes],
    sphere_updates: dict[int, tuple[int, tuple[float, float, float, float]]] | None = None,
) -> bytes:
    """Rebuild a 0x10 Clump replacing the 0x00505351 PSP1 chunk (and optional morph boundingSphere).

    0x08 MaterialList, 0x50E BinMesh, FrameList, and Atomic chunks stay byte-identical.
    """
    if not replacements:
        return blob
    clump = single(list(sections(blob)), 0x10)
    rebuilt_parts: list[bytes] = []
    for part in children(blob, clump):
        if part.kind == 0x1A:
            gl_rebuilt: list[bytes] = []
            gi = 0
            for item in children(blob, part):
                if item.kind == 0x0F:
                    if gi in replacements:
                        gp = children(blob, item)
                        info = single(gp, 0x01)
                        mat_sec = single(gp, 0x08)
                        ext_sec = single(gp, 0x03)
                        info_bytes = blob[info.start : info.end]
                        if sphere_updates and gi in sphere_updates:
                            soff, nsph = sphere_updates[gi]
                            if 0 <= soff and soff + 16 <= len(info_bytes):
                                ib = bytearray(info_bytes)
                                struct.pack_into("<4f", ib, soff, *nsph)
                                info_bytes = bytes(ib)
                        new_exts = [
                            replacements[gi] if ec.kind == PSP_GU_GEOM_CHUNK else _rw_chunk(ec.kind, blob[ec.start : ec.end], ec.version)
                            for ec in children(blob, ext_sec)
                        ]
                        gl_rebuilt.append(
                            _rw_chunk(
                                0x0F,
                                _rw_chunk(0x01, info_bytes, info.version)
                                + _rw_chunk(0x08, blob[mat_sec.start : mat_sec.end], mat_sec.version)
                                + _rw_chunk(0x03, b"".join(new_exts), ext_sec.version),
                                item.version,
                            )
                        )
                    else:
                        gl_rebuilt.append(_rw_chunk(item.kind, blob[item.start : item.end], item.version))
                    gi += 1
                else:
                    gl_rebuilt.append(_rw_chunk(item.kind, blob[item.start : item.end], item.version))
            rebuilt_parts.append(_rw_chunk(0x1A, b"".join(gl_rebuilt), part.version))
        else:
            rebuilt_parts.append(_rw_chunk(part.kind, blob[part.start : part.end], part.version))
    return _rw_chunk(0x10, b"".join(rebuilt_parts), clump.version)


def merge_jsp_clumps(
    clump_blobs: list[bytes],
    jspinfo_blob: bytes,
    *,
    max_radius: float = 28.0,
    max_tris: int = 1200,
    offline_strips: bool = True,
    optimize_world_strips: bool = False,
    opaque_tex_names: set[str] | None = None,
    compact_verts: bool = False,
    static_24b: bool = False,
    clean_degen: bool = False,
) -> tuple[list[bytes], dict]:
    """Spatially merge small opaque PSP1 JSP atomics sharing identical render state/material.

    Preserves 100% of RpClump atomic count, 0x50E BinMesh, CCOL colltree and jspNodeList.
    Lead atomics receive a merged PSP1 v3 buffer (+ offline WorldStrip + merged bounding sphere);
    merged peers receive a 16-byte PSP1 v3 empty marker (mesh_count=0) skipped by iEnvLoad.
    """
    secs = list(sections(jspinfo_blob))
    if len(secs) < 2 or secs[1].kind != 0xBEEF02:
        return list(clump_blobs), {"jsp_merge_groups": 0, "jsp_merged_peers": 0}
    info = secs[1]
    _, node_count = struct.unpack_from("<2I", jspinfo_blob, info.start + 4)
    node_flags = [struct.unpack_from("<2i", jspinfo_blob, info.start + 24 + i * 8)[1] for i in range(node_count)]

    # Build exact runtime atomic order matching RpClumpStreamRead + xJSP_MultiStreamRead prepend semantics.
    ordered_atomics: list[tuple[int, int, int, int, bool]] = []
    clump_geoms: list[list] = []
    for ci, blob in enumerate(clump_blobs):
        clump = single(list(sections(blob)), 0x10)
        parts = children(blob, clump)
        fl_sec = single(parts, 0x0E)
        frame_is_id = _frame_list_identity_flags(blob, fl_sec)
        gl = single(parts, 0x1A)
        geoms = [c for c in children(blob, gl) if c.kind == 0x0F]
        clump_geoms.append(geoms)
        geom_use_count: dict[int, int] = {}
        raw_atomics = []
        for at in parts:
            if at.kind != 0x14:
                continue
            ast = single(children(blob, at), 0x01)
            fidx, gidx, aflags, _ = struct.unpack_from("<4I", blob, ast.start)
            geom_use_count[gidx] = geom_use_count.get(gidx, 0) + 1
            is_id = (0 <= fidx < len(frame_is_id)) and frame_is_id[fidx]
            raw_atomics.append((fidx, gidx, aflags, is_id))
        cur_list = [
            (ci, gidx, aflags, geom_use_count[gidx], is_id)
            for (_fidx, gidx, aflags, is_id) in reversed(raw_atomics)
        ]
        if ci == 0:
            ordered_atomics = cur_list
        else:
            ordered_atomics = cur_list + ordered_atomics

    if len(ordered_atomics) != node_count:
        return list(clump_blobs), {"jsp_merge_groups": 0, "jsp_merged_peers": 0}

    groups: dict[tuple, list[dict]] = {}
    for node_idx, (ci, gidx, aflags, guses, is_id) in enumerate(ordered_atomics):
        nf = node_flags[node_idx]
        if not (aflags & 4) or not is_id or guses != 1:
            continue
        if nf & 2:  # zwrite_off / transparent layer: preserve exact draw order
            continue
        blob = clump_blobs[ci]
        gsec = clump_geoms[ci][gidx]
        mkey = _extract_material_key(blob, gsec)
        if mkey is None or mkey[1][3] < 255 or _jsp_texture_unsafe_for_merge(mkey[0], opaque_tex_names):
            continue
        meta = _extract_geom_meta_and_psp1(blob, gsec)
        if meta is None or meta["has_vertex_alpha"] or meta["sphere"][3] > max_radius or meta["tris"] > max_tris:
            continue
        key = (nf & 6, mkey, meta["all_black_prelit"])
        groups.setdefault(key, []).append(
            {
                "node_idx": node_idx,
                "ci": ci,
                "gidx": gidx,
                "sphere": meta["sphere"],
                "sphere_off": meta["sphere_off"],
                "expanded": meta["expanded"],
                "tris": meta["tris"],
                "psp1_version": meta["psp1_version"],
            }
        )

    replacements_by_clump: list[dict[int, bytes]] = [{} for _ in clump_blobs]
    spheres_by_clump: list[dict[int, tuple[int, tuple[float, float, float, float]]]] = [{} for _ in clump_blobs]
    merge_groups = 0
    merged_peers = 0

    for _key, items in sorted(groups.items(), key=lambda kv: kv[0]):
        if len(items) < 2:
            continue
        items_sorted = sorted(items, key=lambda it: (it["sphere"][3], it["node_idx"]))
        clusters: list[dict] = []
        for it in items_sorted:
            it_uverts = {
                it["expanded"][o : o + PSP_GU_VERTEX_SIZE]
                for o in range(0, len(it["expanded"]), PSP_GU_VERTEX_SIZE)
            }
            best_idx = -1
            best_r = 1e30
            best_sph = None
            for idx, cl in enumerate(clusters):
                if cl["tris"] + it["tris"] > max_tris:
                    continue
                us = _sphere_union(cl["sphere"], it["sphere"])
                if us[3] <= max_radius and us[3] < best_r:
                    if len(cl["uverts"] | it_uverts) <= 65536:
                        best_r = us[3]
                        best_idx = idx
                        best_sph = us
            if best_idx >= 0 and best_sph is not None:
                cl = clusters[best_idx]
                cl["items"].append(it)
                cl["sphere"] = best_sph
                cl["tris"] += it["tris"]
                cl["uverts"].update(it_uverts)
            else:
                clusters.append(
                    {
                        "items": [it],
                        "sphere": it["sphere"],
                        "tris": it["tris"],
                        "uverts": it_uverts,
                    }
                )

        for cl in clusters:
            if len(cl["items"]) < 2:
                continue
            # Keep deterministic node order inside the merged buffer; earliest node is lead.
            members = sorted(cl["items"], key=lambda it: it["node_idx"])
            lead = members[0]
            merged_expanded = b"".join(m["expanded"] for m in members)
            merged_sph = _compute_sphere_from_expanded(merged_expanded)
            lead_chunk = _build_psp_gu_geom_chunk_from_packed(
                [(0, merged_expanded)],
                lead["psp1_version"],
                indexed=True,
                offline_strips=offline_strips,
                optimize_world_strips=optimize_world_strips,
                merged_sphere=merged_sph,
                compact=compact_verts,
                world_grid=True,
                static_24b=static_24b,
                clean_degen=clean_degen,
            )
            replacements_by_clump[lead["ci"]][lead["gidx"]] = lead_chunk
            spheres_by_clump[lead["ci"]][lead["gidx"]] = (lead["sphere_off"], merged_sph)
            for peer in members[1:]:
                replacements_by_clump[peer["ci"]][peer["gidx"]] = _build_empty_merged_psp1_chunk(peer["psp1_version"])
            merge_groups += 1
            merged_peers += len(members) - 1

    new_blobs = [
        _replace_clump_psp1_chunks(blob, repl, sphs)
        for blob, repl, sphs in zip(clump_blobs, replacements_by_clump, spheres_by_clump)
    ]
    return new_blobs, {"jsp_merge_groups": merge_groups, "jsp_merged_peers": merged_peers}


def _morton2d_part1by1(n: int) -> int:
    n &= 0xFFFF
    n = (n | (n << 8)) & 0x00FF00FF
    n = (n | (n << 4)) & 0x0F0F0F0F
    n = (n | (n << 2)) & 0x33333333
    n = (n | (n << 1)) & 0x55555555
    return n


def _morton2d(ix: int, iz: int) -> int:
    return (_morton2d_part1by1(iz + 0x8000) << 1) | _morton2d_part1by1(ix + 0x8000)


def _expanded_tri_xyz(expanded: bytes, tri_idx: int) -> tuple[float, float, float]:
    """Centroid of triangle tri_idx in expanded 28-byte PSP1 vertex buffer."""
    base = tri_idx * 3 * PSP_GU_VERTEX_SIZE
    x0, y0, z0 = struct.unpack_from("<3f", expanded, base + 16)
    x1, y1, z1 = struct.unpack_from("<3f", expanded, base + PSP_GU_VERTEX_SIZE + 16)
    x2, y2, z2 = struct.unpack_from("<3f", expanded, base + 2 * PSP_GU_VERTEX_SIZE + 16)
    return ((x0 + x1 + x2) / 3.0, (y0 + y1 + y2) / 3.0, (z0 + z1 + z2) / 3.0)


def _compute_sphere_from_expanded(expanded: bytes) -> tuple[float, float, float, float]:
    nverts = len(expanded) // PSP_GU_VERTEX_SIZE
    if nverts == 0:
        return (0.0, 0.0, 0.0, 0.0)
    pts = [struct.unpack_from("<3f", expanded, i * PSP_GU_VERTEX_SIZE + 16) for i in range(nverts)]
    return _compute_bounding_sphere(pts)


def _sort_expanded_tris_morton(expanded: bytes, step: float = 8.0) -> bytes:
    """Spatially order 84-byte triangles by 2D XZ Morton curve for tight 8-tri chunks & 64-tri superchunks."""
    tri_bytes = 3 * PSP_GU_VERTEX_SIZE
    ntris = len(expanded) // tri_bytes
    if ntris <= 8:
        return expanded
    inv = 1.0 / step
    order = []
    for ti in range(ntris):
        cx, cy, cz = _expanded_tri_xyz(expanded, ti)
        key = (_morton2d(int(math.floor(cx * inv)), int(math.floor(cz * inv))), int(math.floor(cy * inv)), ti)
        order.append((key, ti))
    order.sort(key=lambda kv: kv[0])
    out = bytearray(ntris * tri_bytes)
    for dst_i, (_, src_i) in enumerate(order):
        s = src_i * tri_bytes
        out[dst_i * tri_bytes : (dst_i + 1) * tri_bytes] = expanded[s : s + tri_bytes]
    return bytes(out)


def regroup_jsp_clumps(
    clump_blobs: list[bytes],
    jspinfo_blob: bytes,
    *,
    cell_size: float = 32.0,
    max_tris_per_cell: int = 2000,
    offline_strips: bool = True,
    opaque_tex_names: set[str] | None = None,
    compact_verts: bool = False,
    clean_degen: bool = False,
) -> tuple[list[bytes], dict, dict[int, tuple[float, float, float, float]]]:
    """Offline spatial cell regrouping + Morton chunk sorting for static opaque JSP atomics.

    Unlike merge_jsp_clumps (which skips giant r>28m atomics), this pass splits and
    rebuckets ALL single-material opaque static JSP triangles by (state, material) into
    compact 32x32m spatial cells, collapses excess atomics into 16-byte empty PSP1 v3
    markers, and Morton-sorts remaining large atomics so 8-tri chunks and 64-tri
    superchunks become spatially tight.

    Preserves 100% of RpClump atomic count, 0x50E BinMesh, CCOL colltree, jspNodeList,
    and transparent/zwrite_off draw order.
    Returns (new_clump_blobs, stats_dict, active_node_spheres).
    """
    secs = list(sections(jspinfo_blob))
    if len(secs) < 2 or secs[1].kind != 0xBEEF02:
        return list(clump_blobs), {"jsp_merge_groups": 0, "jsp_merged_peers": 0, "jsp_regrouped_cells": 0, "jsp_morton_sorted": 0}, {}
    info = secs[1]
    _, node_count = struct.unpack_from("<2I", jspinfo_blob, info.start + 4)
    node_flags = [struct.unpack_from("<2i", jspinfo_blob, info.start + 24 + i * 8)[1] for i in range(node_count)]

    ordered_atomics: list[tuple[int, int, int, int, bool]] = []
    clump_geoms: list[list] = []
    for ci, blob in enumerate(clump_blobs):
        clump = single(list(sections(blob)), 0x10)
        parts = children(blob, clump)
        fl_sec = single(parts, 0x0E)
        frame_is_id = _frame_list_identity_flags(blob, fl_sec)
        gl = single(parts, 0x1A)
        geoms = [c for c in children(blob, gl) if c.kind == 0x0F]
        clump_geoms.append(geoms)
        geom_use_count: dict[int, int] = {}
        raw_atomics = []
        for at in parts:
            if at.kind != 0x14:
                continue
            ast = single(children(blob, at), 0x01)
            fidx, gidx, aflags, _ = struct.unpack_from("<4I", blob, ast.start)
            geom_use_count[gidx] = geom_use_count.get(gidx, 0) + 1
            is_id = (0 <= fidx < len(frame_is_id)) and frame_is_id[fidx]
            raw_atomics.append((fidx, gidx, aflags, is_id))
        cur_list = [
            (ci, gidx, aflags, geom_use_count[gidx], is_id)
            for (_fidx, gidx, aflags, is_id) in reversed(raw_atomics)
        ]
        ordered_atomics = cur_list if ci == 0 else cur_list + ordered_atomics

    if len(ordered_atomics) != node_count:
        return list(clump_blobs), {"jsp_merge_groups": 0, "jsp_merged_peers": 0, "jsp_regrouped_cells": 0, "jsp_morton_sorted": 0}, {}

    active_spheres: dict[int, tuple[float, float, float, float]] = {}
    groups: dict[tuple, list[dict]] = {}
    for node_idx, (ci, gidx, aflags, guses, is_id) in enumerate(ordered_atomics):
        nf = node_flags[node_idx]
        if not (aflags & 4):
            continue
        blob = clump_blobs[ci]
        gsec = clump_geoms[ci][gidx]
        meta = _extract_geom_meta_and_psp1(blob, gsec)
        if meta is not None and is_id:
            active_spheres[node_idx] = meta["sphere"]
        if not is_id or guses != 1 or (nf & 2):
            continue
        mkey = _extract_material_key(blob, gsec)
        if mkey is None or mkey[1][3] < 255 or meta is None or meta["has_vertex_alpha"] or _jsp_texture_unsafe_for_merge(mkey[0], opaque_tex_names):
            continue
        key = (nf & 6, mkey, meta["all_black_prelit"])
        groups.setdefault(key, []).append(
            {
                "node_idx": node_idx,
                "ci": ci,
                "gidx": gidx,
                "sphere": meta["sphere"],
                "sphere_off": meta["sphere_off"],
                "expanded": meta["expanded"],
                "tris": meta["tris"],
                "psp1_version": meta["psp1_version"],
            }
        )

    replacements_by_clump: list[dict[int, bytes]] = [{} for _ in clump_blobs]
    spheres_by_clump: list[dict[int, tuple[int, tuple[float, float, float, float]]]] = [{} for _ in clump_blobs]
    merge_groups = 0
    merged_peers = 0
    regrouped_cells = 0
    morton_sorted = 0
    tri_bytes = 3 * PSP_GU_VERTEX_SIZE
    inv_cell = 1.0 / cell_size

    for _key, items in sorted(groups.items(), key=lambda kv: kv[0]):
        slots = sorted(items, key=lambda it: it["node_idx"])
        total_tris = sum(it["tris"] for it in slots)
        if total_tris == 0:
            continue

        # Bucket ALL triangles of this (state, material) group into spatial XZ cells
        cell_map: dict[tuple[int, int], bytearray] = {}
        for it in slots:
            exp = it["expanded"]
            nt = it["tris"]
            for ti in range(nt):
                cx, _cy, cz = _expanded_tri_xyz(exp, ti)
                ck = (int(math.floor(cx * inv_cell)), int(math.floor(cz * inv_cell)))
                buf = cell_map.get(ck)
                if buf is None:
                    buf = bytearray()
                    cell_map[ck] = buf
                s = ti * tri_bytes
                buf.extend(exp[s : s + tri_bytes])

        # Split oversized cells (> max_tris_per_cell) into half-size subcells if extra slots exist
        cells_ordered: list[tuple[int, bytes]] = []
        for (ix, iz), buf in sorted(cell_map.items(), key=lambda kv: (_morton2d(kv[0][0], kv[0][1]), kv[0])):
            nt = len(buf) // tri_bytes
            if nt > max_tris_per_cell and len(slots) > len(cell_map):
                sub_map: dict[tuple[int, int], bytearray] = {}
                inv_sub = 2.0 * inv_cell
                for ti in range(nt):
                    cx, _cy, cz = _expanded_tri_xyz(buf, ti)
                    sk = (int(math.floor(cx * inv_sub)), int(math.floor(cz * inv_sub)))
                    sb = sub_map.setdefault(sk, bytearray())
                    s = ti * tri_bytes
                    sb.extend(buf[s : s + tri_bytes])
                for sk, sb in sorted(sub_map.items(), key=lambda kv: (_morton2d(kv[0][0], kv[0][1]), kv[0])):
                    cells_ordered.append((_morton2d(sk[0], sk[1]), bytes(sb)))
            else:
                cells_ordered.append((_morton2d(ix, iz), bytes(buf)))

        if len(cells_ordered) <= len(slots):
            # Case A: every spatial cell gets its own compact atomic slot; spare slots become empty markers!
            # Also verify unique vertex count <= 65535 per cell.
            bins: list[bytes] = []
            ok_bins = True
            for _mk, cbuf in cells_ordered:
                uverts = {cbuf[o : o + PSP_GU_VERTEX_SIZE] for o in range(0, len(cbuf), PSP_GU_VERTEX_SIZE)}
                if len(uverts) > 65535:
                    ok_bins = False
                    break
                bins.append(_sort_expanded_tris_morton(cbuf))
            if ok_bins and (len(bins) < len(slots) or any(it["sphere"][3] > 28.0 for it in slots)):
                for idx, bin_exp in enumerate(bins):
                    sl = slots[idx]
                    sph = _compute_sphere_from_expanded(bin_exp)
                    replacements_by_clump[sl["ci"]][sl["gidx"]] = _build_psp_gu_geom_chunk_from_packed(
                        [(0, bin_exp)],
                        sl["psp1_version"],
                        indexed=True,
                        offline_strips=offline_strips,
                        merged_sphere=sph,
                        compact=compact_verts,
                        world_grid=True,
                        clean_degen=clean_degen,
                    )
                    spheres_by_clump[sl["ci"]][sl["gidx"]] = (sl["sphere_off"], sph)
                    active_spheres[sl["node_idx"]] = sph
                    regrouped_cells += 1
                for spare in slots[len(bins) :]:
                    replacements_by_clump[spare["ci"]][spare["gidx"]] = _build_empty_merged_psp1_chunk(
                        spare["psp1_version"]
                    )
                    active_spheres.pop(spare["node_idx"], None)
                    merged_peers += 1
                if len(bins) < len(slots):
                    merge_groups += 1
                continue

        # Case B: fewer slots than cells -> partition Morton-ordered cells across available slots
        # (splits overlapping giant atomics into spatially disjoint chunks + Morton-sorts singletons!)
        k = len(slots)
        if k == 1:
            sl = slots[0]
            if sl["tris"] > 16 and sl["sphere"][3] > 16.0:
                sorted_exp = _sort_expanded_tris_morton(sl["expanded"])
                sph = _compute_sphere_from_expanded(sorted_exp)
                replacements_by_clump[sl["ci"]][sl["gidx"]] = _build_psp_gu_geom_chunk_from_packed(
                    [(0, sorted_exp)],
                    sl["psp1_version"],
                    indexed=True,
                    offline_strips=offline_strips,
                    merged_sphere=sph,
                    compact=compact_verts,
                    world_grid=True,
                    clean_degen=clean_degen,
                )
                spheres_by_clump[sl["ci"]][sl["gidx"]] = (sl["sphere_off"], sph)
                active_spheres[sl["node_idx"]] = sph
                morton_sorted += 1
        else:
            # Partition cells_ordered into k contiguous Morton buckets of balanced triangle count
            target = max(1, (total_tris + k - 1) // k)
            buckets: list[bytearray] = [bytearray()]
            cur_tris = 0
            for ci_idx, (_mk, cbuf) in enumerate(cells_ordered):
                nt = len(cbuf) // tri_bytes
                rem_cells = len(cells_ordered) - ci_idx
                rem_slots = k - len(buckets)
                if cur_tris > 0 and rem_slots > 0 and (cur_tris + nt > target or rem_cells <= rem_slots):
                    buckets.append(bytearray())
                    cur_tris = 0
                buckets[-1].extend(cbuf)
                cur_tris += nt
            # Validate unique vert limit <= 65535 for every bucket
            valid_b = True
            sorted_buckets: list[bytes] = []
            for b in buckets:
                if not b:
                    continue
                bb = bytes(b)
                uverts = {bb[o : o + PSP_GU_VERTEX_SIZE] for o in range(0, len(bb), PSP_GU_VERTEX_SIZE)}
                if len(uverts) > 65535:
                    valid_b = False
                    break
                sorted_buckets.append(_sort_expanded_tris_morton(bb))
            if valid_b and len(sorted_buckets) <= k:
                for idx, bin_exp in enumerate(sorted_buckets):
                    sl = slots[idx]
                    sph = _compute_sphere_from_expanded(bin_exp)
                    replacements_by_clump[sl["ci"]][sl["gidx"]] = _build_psp_gu_geom_chunk_from_packed(
                        [(0, bin_exp)],
                        sl["psp1_version"],
                        indexed=True,
                        offline_strips=offline_strips,
                        merged_sphere=sph,
                        compact=compact_verts,
                        world_grid=True,
                        clean_degen=clean_degen,
                    )
                    spheres_by_clump[sl["ci"]][sl["gidx"]] = (sl["sphere_off"], sph)
                    active_spheres[sl["node_idx"]] = sph
                    regrouped_cells += 1
                for spare in slots[len(sorted_buckets) :]:
                    replacements_by_clump[spare["ci"]][spare["gidx"]] = _build_empty_merged_psp1_chunk(
                        spare["psp1_version"]
                    )
                    active_spheres.pop(spare["node_idx"], None)
                    merged_peers += 1
                if len(sorted_buckets) < k:
                    merge_groups += 1

    new_blobs = [
        _replace_clump_psp1_chunks(blob, repl, sphs)
        for blob, repl, sphs in zip(clump_blobs, replacements_by_clump, spheres_by_clump)
    ]
    return new_blobs, {
        "jsp_merge_groups": merge_groups,
        "jsp_merged_peers": merged_peers,
        "jsp_regrouped_cells": regrouped_cells,
        "jsp_morton_sorted": morton_sorted,
    }, active_spheres


def extract_active_jsp_spheres(
    clump_blobs: list[bytes],
    jspinfo_blob: bytes,
) -> dict[int, tuple[float, float, float, float]]:
    """Read current world bounding spheres for all active identity JSP atomics."""
    secs = list(sections(jspinfo_blob))
    if len(secs) < 2 or secs[1].kind != 0xBEEF02:
        return {}
    info = secs[1]
    _, node_count = struct.unpack_from("<2I", jspinfo_blob, info.start + 4)
    ordered_atomics: list[tuple[int, int, int, bool]] = []
    clump_geoms: list[list] = []
    for ci, blob in enumerate(clump_blobs):
        clump = single(list(sections(blob)), 0x10)
        parts = children(blob, clump)
        fl_sec = single(parts, 0x0E)
        frame_is_id = _frame_list_identity_flags(blob, fl_sec)
        gl = single(parts, 0x1A)
        geoms = [c for c in children(blob, gl) if c.kind == 0x0F]
        clump_geoms.append(geoms)
        raw_atomics = []
        for at in parts:
            if at.kind != 0x14:
                continue
            ast = single(children(blob, at), 0x01)
            fidx, gidx, aflags, _ = struct.unpack_from("<4I", blob, ast.start)
            is_id = (0 <= fidx < len(frame_is_id)) and frame_is_id[fidx]
            raw_atomics.append((ci, gidx, aflags, is_id))
        cur_list = list(reversed(raw_atomics))
        ordered_atomics = cur_list if ci == 0 else cur_list + ordered_atomics
    if len(ordered_atomics) != node_count:
        return {}
    out: dict[int, tuple[float, float, float, float]] = {}
    for node_idx, (ci, gidx, aflags, is_id) in enumerate(ordered_atomics):
        if not (aflags & 4) or not is_id:
            continue
        meta = _extract_geom_meta_and_psp1(clump_blobs[ci], clump_geoms[ci][gidx])
        if meta is not None and meta["tris"] > 0:
            out[node_idx] = meta["sphere"]
    return out


def append_clump_extension_chunks(clump_blob: bytes, extra_chunks: list[bytes]) -> bytes:
    """Append custom extension sub-chunks (e.g. PVS1, PSB1) to a 0x10 Clump's trailing 0x03 Extension."""
    extra = [c for c in extra_chunks if c]
    if not extra:
        return clump_blob
    clump = single(list(sections(clump_blob)), 0x10)
    parts = children(clump_blob, clump)
    rebuilt: list[bytes] = []
    appended = False
    for idx, part in enumerate(parts):
        if idx == len(parts) - 1 and part.kind == 0x03:
            rebuilt.append(_rw_chunk(0x03, clump_blob[part.start : part.end] + b"".join(extra), part.version))
            appended = True
        else:
            rebuilt.append(_rw_chunk(part.kind, clump_blob[part.start : part.end], part.version))
    if not appended:
        rebuilt.append(_rw_chunk(0x03, b"".join(extra), clump.version))
    return _rw_chunk(0x10, b"".join(rebuilt), clump.version)
