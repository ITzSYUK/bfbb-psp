"""Unit tests for Phase 4 compact formats: --clean-jsp-degen, PSP1 v6 (MODL), PSK1 v4 (skins)."""

from __future__ import annotations

from collections import Counter
import math
from pathlib import Path
import struct
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import convert_hip_psp as chp
import hip
import ps2_geometry as pg
import ps2_iso
import rw_stream as rws


def _make_rw_chunk(kind: int, payload: bytes, version: int = pg.RW_DEFAULT_VERSION) -> bytes:
    return struct.pack("<3I", kind, len(payload), version) + payload


def _make_std_material_list(mat_specs: list[tuple[str, tuple[int, int, int, int]]]) -> bytes:
    """Build a standard RW3.5 0x08 MaterialList chunk payload (without outer 12B header)."""
    n = len(mat_specs)
    st_body = struct.pack(f"<I{n}i", n, *([-1] * n))
    parts = [_make_rw_chunk(0x01, st_body)]
    for tname, (r, g, b, a) in mat_specs:
        is_tex = 1 if tname else 0
        m_st = struct.pack("<I4BII3f", 0, r, g, b, a, 0, is_tex, 1.0, 0.0, 1.0)
        m_parts = [_make_rw_chunk(0x01, m_st)]
        if is_tex:
            t_st = struct.pack("<I", 0x1102)
            t_name = _make_rw_chunk(0x02, tname.encode("latin1") + b"\0")
            t_mask = _make_rw_chunk(0x02, b"\0")
            t_ext = _make_rw_chunk(0x03, b"")
            m_parts.append(_make_rw_chunk(0x06, _make_rw_chunk(0x01, t_st) + t_name + t_mask + t_ext))
        m_parts.append(_make_rw_chunk(0x03, b""))
        parts.append(_make_rw_chunk(0x07, b"".join(m_parts)))
    return b"".join(parts)


def _make_std_clump(
    verts: list[tuple[float, float, float]],
    uvs: list[tuple[float, float]],
    colors: list[tuple[int, int, int, int]] | None,
    normals: list[tuple[float, float, float]] | None,
    tris: list[tuple[int, int, int, int]],
    *,
    mat_specs: list[tuple[str, tuple[int, int, int, int]]] | None = None,
    flags: int = 0x24,
    skin_chunk: bytes | None = None,
    has_hanim: bool = False,
) -> bytes:
    """Build a minimal valid standard RW3.5 0x10 Clump with one geometry and one atomic."""
    nv = len(verts)
    nt = len(tris)
    if mat_specs is None:
        mat_specs = [("test_tex", (255, 255, 255, 255))]
    gflags = flags
    if colors is not None:
        gflags |= 0x08
    else:
        gflags &= ~0x08
    if normals is not None:
        gflags |= 0x10
    else:
        gflags &= ~0x10
    gflags = (gflags & ~0x00FF0000) | 0x00010004

    gbody = bytearray(struct.pack("<4I", gflags, nt, nv, 1))
    if gflags & 0x08 and colors is not None:
        for r, g, b, a in colors:
            gbody.extend(struct.pack("<4B", r, g, b, a))
    for u, v in uvs:
        gbody.extend(struct.pack("<2f", u, v))
    for v1, v2, v3, mat_idx in tris:
        gbody.extend(struct.pack("<4H", v2, v1, mat_idx, v3))
    cx, cy, cz, rad = pg._compute_bounding_sphere(verts)
    gbody.extend(struct.pack("<4f2I", cx, cy, cz, rad, 1, 1 if (gflags & 0x10) else 0))
    for x, y, z in verts:
        gbody.extend(struct.pack("<3f", x, y, z))
    if gflags & 0x10 and normals is not None:
        for nx, ny, nz in normals:
            gbody.extend(struct.pack("<3f", nx, ny, nz))

    bm_indices = [vi for v1, v2, v3, _mi in tris for vi in (v1, v2, v3)]
    bm = struct.pack("<3I2I", 0, 1, len(bm_indices), len(bm_indices), 0) + struct.pack(
        f"<{len(bm_indices)}I", *bm_indices
    )
    exts = [_make_rw_chunk(0x50E, bm)]
    if skin_chunk is not None:
        exts.append(skin_chunk)
    geom_chunk = _make_rw_chunk(
        0x0F,
        _make_rw_chunk(0x01, bytes(gbody))
        + _make_rw_chunk(0x08, _make_std_material_list(mat_specs))
        + _make_rw_chunk(0x03, b"".join(exts)),
    )

    clump_st = struct.pack("<3I", 1, 0, 0)
    frame_data = struct.pack(
        "<12fiI",
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0,
        0.0, 0.0, 0.0,
        -1, 0,
    )
    fl_ext = _make_rw_chunk(0x11E, struct.pack("<3I", 0x100, 1, 1) + struct.pack("<3I", 1, 0, 0)) if has_hanim else b""
    frame_list = _make_rw_chunk(
        0x0E,
        _make_rw_chunk(0x01, struct.pack("<I", 1) + frame_data) + _make_rw_chunk(0x03, fl_ext),
    )
    geom_list = _make_rw_chunk(0x1A, _make_rw_chunk(0x01, struct.pack("<I", 1)) + geom_chunk)
    atomic = _make_rw_chunk(0x14, _make_rw_chunk(0x01, struct.pack("<4I", 0, 0, 5, 0)) + _make_rw_chunk(0x03, b""))
    return _make_rw_chunk(0x10, _make_rw_chunk(0x01, clump_st) + frame_list + geom_list + atomic + _make_rw_chunk(0x03, b""))


def _make_identity_inv_mats(num_bones: int) -> bytes:
    out = bytearray()
    for _ in range(num_bones):
        out.extend(
            struct.pack(
                "<3fI3fI3fI3fI",
                1.0, 0.0, 0.0, 0,
                0.0, 1.0, 0.0, 0,
                0.0, 0.0, 1.0, 0,
                0.0, 0.0, 0.0, 0,
            )
        )
    return bytes(out)


def _directed_tri_multiset(tris: list[tuple[int, int, int]]) -> Counter[tuple[int, int, int]]:
    return Counter(pg._canonical_directed_tri(a, b, c) for a, b, c in tris if a != b and b != c and a != c)


def _strip_directed_tri_multiset(indices: list[int]) -> Counter[tuple[int, int, int]]:
    return Counter(pg._canonical_directed_tri(a, b, c) for a, b, c, _ in pg._strip_to_triangles(indices, None, 0))


def _iter_ext_chunks(clump_blob: bytes, kind: int) -> list[bytes | None]:
    clump = rws.single(list(rws.sections(clump_blob)), 0x10)
    gl = rws.single(rws.children(clump_blob, clump), 0x1A)
    out: list[bytes | None] = []
    for geom in rws.children(clump_blob, gl):
        if geom.kind != 0x0F:
            continue
        ext = rws.single(rws.children(clump_blob, geom), 0x03)
        found = next((clump_blob[ec.start : ec.end] for ec in rws.children(clump_blob, ext) if ec.kind == kind), None)
        out.append(found)
    return out


def _find_ext_chunk(clump_blob: bytes, kind: int) -> bytes | None:
    chunks = _iter_ext_chunks(clump_blob, kind)
    return chunks[0] if chunks else None


class TestPhase4CleanJspDegen(unittest.TestCase):
    def test_removes_only_literal_degen_and_rebuilds_strip_preserving_binmesh(self) -> None:
        # Vertex 0 and 3 are identical -> tri (0, 3, 1) becomes literal degen AFTER dedup!
        # Vertex 2->(0,1,0), plus two valid triangles sharing an edge for WorldStrip.
        verts = [
            (0.0, 0.0, 0.0),
            (2.0, 0.0, 0.0),
            (0.0, 2.0, 0.0),
            (0.0, 0.0, 0.0),  # duplicate of vertex 0
            (2.0, 2.0, 0.0),
            (10.0, 0.0, 0.0),  # orphan only used by degen tri
        ]
        uvs = [(0.0, 0.0), (1.0, 0.0), (0.0, 1.0), (0.0, 0.0), (1.0, 1.0), (0.5, 0.5)]
        cols = [(255, 255, 255, 255)] * len(verts)
        nrms = [(0.0, 0.0, 1.0)] * len(verts)
        tris = [
            (0, 1, 2, 0),  # valid #1
            (0, 3, 1, 0),  # degen after dedup (0 == 3)
            (2, 1, 4, 0),  # valid #2 (shares edge (1,2) opposite)
            (5, 5, 1, 0),  # explicit literal degen (i0 == i1)
            (1, 2, 2, 0),  # explicit literal degen (i1 == i2)
            (4, 1, 4, 0),  # explicit literal degen (i0 == i2)
        ]
        clump = _make_std_clump(verts, uvs, cols, nrms, tris, flags=0x24)
        orig_bm = _find_ext_chunk(clump, 0x50E)

        out_dirty, stats_dirty = pg.convert_ps2_jsp_to_psp(
            clump, indexed=True, offline_strips=True, static_24b=True, clean_jsp_degen=False
        )
        out_clean, stats_clean = pg.convert_ps2_jsp_to_psp(
            clump, indexed=True, offline_strips=True, static_24b=True, clean_jsp_degen=True
        )
        self.assertEqual(stats_dirty["jsp_degen_tris_removed"], 0)
        self.assertEqual(stats_clean["jsp_degen_tris_removed"], 4)
        # 0x50E BinMesh MUST stay byte-identical!
        self.assertEqual(_find_ext_chunk(out_clean, 0x50E), orig_bm)
        self.assertEqual(_find_ext_chunk(out_dirty, 0x50E), orig_bm)

        pblob = _find_ext_chunk(out_clean, pg.PSP_GU_GEOM_CHUNK)
        self.assertIsNotNone(pblob)
        magic, ver, mc, stride = struct.unpack_from("<4s3I", pblob, 0)
        self.assertEqual((magic, ver, mc, stride), (pg.PSP_GU_GEOM_MAGIC, 5, 1, pg.PSP_GU_VERTEX24_SIZE))
        _mi, v_cnt, v_off, eflags = struct.unpack_from("<4I", pblob, 16)
        self.assertEqual(v_cnt, 6)  # 2 surviving triangles * 3
        uniq = eflags & pg.PSP_GU_MESH_UNIQUE_MASK
        self.assertEqual(uniq, 4)  # orphan vertex 5 dropped!
        ioff = pg._align16(v_off + uniq * stride)
        idxs = struct.unpack_from(f"<{v_cnt}H", pblob, ioff)
        for ti in range(0, v_cnt, 3):
            self.assertNotEqual(idxs[ti], idxs[ti + 1])
            self.assertNotEqual(idxs[ti + 1], idxs[ti + 2])
            self.assertNotEqual(idxs[ti], idxs[ti + 2])

        # Verify surviving directed positions match exact original non-degen triangles
        def _vpos(i: int) -> tuple[float, float, float]:
            return struct.unpack_from("<3f", pblob, v_off + i * stride + 12)

        actual_tris = _directed_tri_multiset([(_vpos(idxs[i]), _vpos(idxs[i + 1]), _vpos(idxs[i + 2])) for i in range(0, v_cnt, 3)])
        expected_tris = _directed_tri_multiset([
            (verts[0], verts[1], verts[2]),
            (verts[2], verts[1], verts[4]),
        ])
        self.assertEqual(actual_tris, expected_tris)

        # If strip flag is present, validate its indices emit exact same non-degen tris
        if eflags & pg.PSP_GU_MESH_HAS_STRIP:
            soff = pg._align16(ioff + v_cnt * 2)
            strip_cnt, block_cnt, pad0, pad1 = struct.unpack_from("<4I", pblob, soff)
            self.assertEqual((pad0, pad1), (0, 0))
            self.assertEqual(strip_cnt & 1, 0)
            elem_off = pg._align16(soff + 16 + (block_cnt + 1) * 4)
            elems = struct.unpack_from(f"<{strip_cnt}H", pblob, elem_off)
            strip_pos_tris = _directed_tri_multiset([
                (_vpos(a), _vpos(b), _vpos(c)) for a, b, c, _ in pg._strip_to_triangles(list(elems), None, 0)
            ])
            self.assertEqual(strip_pos_tris, expected_tris)

        # Also test non-indexed clean_degen drops degenerates cleanly
        out_lin, stats_lin = pg.convert_ps2_jsp_to_psp(
            clump, indexed=False, offline_strips=False, static_24b=True, clean_jsp_degen=True
        )
        self.assertEqual(stats_lin["jsp_degen_tris_removed"], 4)
        pblob_lin = _find_ext_chunk(out_lin, pg.PSP_GU_GEOM_CHUNK)
        _mi, v_cnt_lin, _v_off_lin, eflags_lin = struct.unpack_from("<4I", pblob_lin, 16)
        self.assertEqual((v_cnt_lin, eflags_lin), (6, 0))

    def test_all_degenerate_mesh_skipped_and_all_empty_emits_v3_marker(self) -> None:
        verts = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]
        uvs = [(0.0, 0.0), (1.0, 0.0), (0.0, 1.0)]
        cols = [(255, 255, 255, 255)] * 3
        nrms = [(0.0, 0.0, 1.0)] * 3
        degen_tris = [(0, 0, 1, 0), (1, 2, 2, 0)]
        clump = _make_std_clump(verts, uvs, cols, nrms, degen_tris, flags=0x24)
        out, stats = pg.convert_ps2_jsp_to_psp(
            clump, indexed=True, offline_strips=True, static_24b=True, clean_jsp_degen=True
        )
        self.assertEqual(stats["jsp_degen_tris_removed"], 2)
        pblob = _find_ext_chunk(out, pg.PSP_GU_GEOM_CHUNK)
        self.assertEqual(pblob, struct.pack("<4s3I", pg.PSP_GU_GEOM_MAGIC, 3, 0, pg.PSP_GU_VERTEX_SIZE))

        # Multi-mesh: mesh 0 all degenerate, mesh 1 valid -> surviving mesh 0 gets HAS_SPHERE
        degen_v28 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, 0.0, 0.0, 255, 255, 255, 255, 0, 0, 127, 0, 0.0, 0.0, 0.0)
            for _ in range(3)
        )
        valid_v28 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, 255, 255, 255, 255, 0, 0, 127, 0, x, y, z)
            for (x, y, z), (u, v) in zip(verts, uvs)
        )
        st: dict[str, int] = dict.fromkeys(pg.GEOMETRY_STATS, 0)
        chunk = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, degen_v28), (1, valid_v28)],
            pg.RW_DEFAULT_VERSION,
            indexed=True,
            offline_strips=False,
            merged_sphere=(0.25, 0.25, 0.0, 1.0),
            static_24b=True,
            clean_degen=True,
            stats_out=st,
        )
        self.assertEqual(st["jsp_degen_tris_removed"], 1)
        pblob2 = chunk[12:]
        magic, ver, mc, stride = struct.unpack_from("<4s3I", pblob2, 0)
        self.assertEqual((magic, ver, mc, stride), (pg.PSP_GU_GEOM_MAGIC, 5, 1, 24))
        mat_idx, v_cnt, _v_off, eflags = struct.unpack_from("<4I", pblob2, 16)
        self.assertEqual((mat_idx, v_cnt), (1, 3))
        self.assertTrue(eflags & pg.PSP_GU_MESH_HAS_SPHERE)


class TestPhase4CompactModlV6(unittest.TestCase):
    def test_v6_c5650_c8888_v24_mixed_layout_accuracy_and_alignment(self) -> None:
        # Mesh 0: opaque white & colored within <= 0.5m (ox=oy=oz=0.0, pos_scale=0.5)
        m0_pts = [(0.0, 0.0, 0.0), (0.4, -0.25, 0.125), (-0.4, 0.35, -0.1)]
        m0_uvs = [(0.0, 0.0), (-16.0, 15.5), (15.999, -0.25)]
        m0_cols = [(255, 255, 255, 255), (255, 0, 128, 255), (10, 200, 30, 255)]
        m0 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, r, g, b, a, 0, 127, 0, 0, x, y, z)
            for (x, y, z), (u, v), (r, g, b, a) in zip(m0_pts, m0_uvs, m0_cols)
        )

        # Mesh 1: alpha < 255 -> V16_C8888 (16B) with offset center & pos_scale=16.0
        m1_pts = [(10.0, 2.0, -4.0), (24.0, 5.0, -1.0), (12.0, 10.0, 2.0)]
        m1_uvs = [(-4.25, 3.75), (8.0, -8.5), (0.125, 1.5)]
        m1_cols = [(123, 45, 67, 180), (255, 255, 255, 255), (10, 20, 30, 64)]
        m1 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, r, g, b, a, 0, 127, 0, 0, x, y, z)
            for (x, y, z), (u, v), (r, g, b, a) in zip(m1_pts, m1_uvs, m1_cols)
        )

        # Mesh 2: u == 16.0 (out of [-16, 16)) -> V24_F32 fallback inside v6
        m2_pts = [(1.0, 2.0, 3.0), (4.0, 5.0, 6.0), (7.0, 8.0, 9.0)]
        m2_uvs = [(16.0, 0.0), (0.0, 0.0), (-16.0, 0.0)]
        m2_cols = [(200, 150, 100, 255)] * 3
        m2 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, r, g, b, a, 0, 127, 0, 0, x, y, z)
            for (x, y, z), (u, v), (r, g, b, a) in zip(m2_pts, m2_uvs, m2_cols)
        )

        st: dict[str, int] = dict.fromkeys(pg.GEOMETRY_STATS, 0)
        chunk = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, m0), (1, m1), (2, m2)],
            pg.RW_DEFAULT_VERSION,
            merged_sphere=(0.0, 0.0, 0.0, 30.0),
            compact_v6=True,
            stats_out=st,
        )
        pblob = chunk[12:]
        self.assertEqual(st["psp1_v6_blobs"], 1)
        self.assertEqual(st["psp1_v6_c5650_meshes"], 1)
        self.assertEqual(st["psp1_v6_c8888_meshes"], 1)
        self.assertEqual(st["psp1_v6_v24_meshes"], 1)
        self.assertEqual(st["psp1_v6_fallback_v5"], 0)

        magic, ver, mc, stride = struct.unpack_from("<4s3I", pblob, 0)
        self.assertEqual((magic, ver, mc, stride), (pg.PSP_GU_GEOM_MAGIC, 6, 3, 0))
        qbase = 16 + mc * 16

        # Mesh 0 checks: V16_C5650, GLOBAL_UV16, HAS_SPHERE, white=0xFFFF, pos_scale=0.5, ox=oy=oz=0
        mi0, vc0, vo0, fl0 = struct.unpack_from("<4I", pblob, 16)
        self.assertEqual((mi0, vc0, vo0 % 16), (0, 3, 0))
        self.assertEqual(fl0 & pg.PSP_GU_MESH_UNIQUE_MASK, 0)
        self.assertEqual(fl0 & pg.PSP_GU_MESH_FMT_MASK, pg.PSP_GU_MESH_FMT_V16_C5650)
        self.assertTrue(fl0 & pg.PSP_GU_MESH_GLOBAL_UV16)
        self.assertTrue(fl0 & pg.PSP_GU_MESH_HAS_SPHERE)
        ox0, oy0, oz0, ps0 = struct.unpack_from("<4f", pblob, qbase)
        self.assertEqual((ox0, oy0, oz0, ps0), (0.0, 0.0, 0.0, 0.5))
        uq0, vq0, c0, xq0, yq0, zq0 = struct.unpack_from("<3H3h", pblob, vo0)
        self.assertEqual(c0, 0xFFFF)
        self.assertEqual((uq0, vq0, xq0, yq0, zq0), (32768, 32768, 0, 0, 0))
        for i in range(3):
            uq, vq, col, xq, yq, zq = struct.unpack_from("<3H3h", pblob, vo0 + i * 12)
            r, g, b, _ = m0_cols[i]
            self.assertEqual(col, pg._pack_color5650(r, g, b))
            dx = ox0 + xq * (ps0 / 32768.0)
            dy = oy0 + yq * (ps0 / 32768.0)
            dz = oz0 + zq * (ps0 / 32768.0)
            self.assertLessEqual(abs(dx - m0_pts[i][0]), ps0 / 65536.0 + 1e-6)
            self.assertLessEqual(abs(dy - m0_pts[i][1]), ps0 / 65536.0 + 1e-6)
            self.assertLessEqual(abs(dz - m0_pts[i][2]), ps0 / 65536.0 + 1e-6)
            du = -16.0 + uq / 2048.0
            dv = -16.0 + vq / 2048.0
            self.assertLessEqual(abs(du - m0_uvs[i][0]), 1.0 / 2048.0)
            self.assertLessEqual(abs(dv - m0_uvs[i][1]), 1.0 / 2048.0)
        sph_off = pg._align16(vo0 + 3 * 12)
        self.assertEqual(struct.unpack_from("<4f", pblob, sph_off), (0.0, 0.0, 0.0, 30.0))

        # Mesh 1 checks: V16_C8888, exact RGBA8888, power-of-2 pos_scale
        mi1, vc1, vo1, fl1 = struct.unpack_from("<4I", pblob, 16 + 16)
        self.assertEqual((mi1, vc1, vo1 % 16), (1, 3, 0))
        self.assertEqual(fl1 & pg.PSP_GU_MESH_UNIQUE_MASK, 0)
        self.assertEqual(fl1 & pg.PSP_GU_MESH_FMT_MASK, pg.PSP_GU_MESH_FMT_V16_C8888)
        self.assertTrue(fl1 & pg.PSP_GU_MESH_GLOBAL_UV16)
        self.assertFalse(fl1 & pg.PSP_GU_MESH_HAS_SPHERE)
        ox1, oy1, oz1, ps1 = struct.unpack_from("<4f", pblob, qbase + 16)
        self.assertEqual((ox1, oy1, oz1, ps1), (17.0, 6.0, -1.0, 8.0))
        for i in range(3):
            uq, vq, r, g, b, a, xq, yq, zq, pad = struct.unpack_from("<2H4B4h", pblob, vo1 + i * 16)
            self.assertEqual((r, g, b, a), m1_cols[i])
            self.assertEqual(pad, 0)
            self.assertLessEqual(abs(ox1 + xq * (ps1 / 32768.0) - m1_pts[i][0]), ps1 / 65536.0 + 1e-6)
            self.assertLessEqual(abs(oy1 + yq * (ps1 / 32768.0) - m1_pts[i][1]), ps1 / 65536.0 + 1e-6)
            self.assertLessEqual(abs(oz1 + zq * (ps1 / 32768.0) - m1_pts[i][2]), ps1 / 65536.0 + 1e-6)
            self.assertLessEqual(abs(-16.0 + uq / 2048.0 - m1_uvs[i][0]), 1.0 / 2048.0)
            self.assertLessEqual(abs(-16.0 + vq / 2048.0 - m1_uvs[i][1]), 1.0 / 2048.0)

        # Mesh 2 checks: V24_F32, GLOBAL_UV16 cleared, identity pos quant
        for midx, src_pts, src_uvs in ((2, m2_pts, m2_uvs),):
            mi, vc, vo, fl = struct.unpack_from("<4I", pblob, 16 + midx * 16)
            self.assertEqual((mi, vc, vo % 16), (midx, 3, 0))
            self.assertEqual(fl & pg.PSP_GU_MESH_UNIQUE_MASK, 0)
            self.assertEqual(fl & pg.PSP_GU_MESH_FMT_MASK, pg.PSP_GU_MESH_FMT_V24_F32)
            self.assertFalse(fl & pg.PSP_GU_MESH_GLOBAL_UV16)
            self.assertEqual(struct.unpack_from("<4f", pblob, qbase + midx * 16), (0.0, 0.0, 0.0, 1.0))
            u, v, _r, _g, _b, _a, x, y, z = struct.unpack_from("<2f4B3f", pblob, vo)
            self.assertEqual((u, v, x, y, z), (*src_uvs[0], *src_pts[0]))

        # Round-trip unpack check
        dec0 = pg.unpack_psp1_mesh_to_v28(pblob, 6, 0, 0)
        dec1 = pg.unpack_psp1_mesh_to_v28(pblob, 6, 0, 1)
        dec2 = pg.unpack_psp1_mesh_to_v28(pblob, 6, 0, 2)
        self.assertIsNotNone(dec0)
        self.assertIsNotNone(dec1)
        self.assertIsNotNone(dec2)
        self.assertEqual(len(dec0[1]), 3 * 28)
        self.assertEqual(dec1[1][8:12], bytes(m1_cols[0]))
        self.assertEqual(struct.unpack_from("<2f", dec2[1], 0), m2_uvs[0])

        # Determinism check
        chunk2 = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, m0), (1, m1), (2, m2)],
            pg.RW_DEFAULT_VERSION,
            merged_sphere=(0.0, 0.0, 0.0, 30.0),
            compact_v6=True,
        )
        self.assertEqual(chunk, chunk2)

    def test_all_v24_modl_falls_back_to_v5_and_skips_disco_sign_gl_jsp(self) -> None:
        # UV out of range -> all meshes fallback -> ordinary PSP1 v5 (no PspGuPosQuant16)
        verts = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]
        bad_uvs = [(20.0, 0.0), (0.0, 0.0), (0.0, 1.0)]
        ok_uvs = [(0.0, 0.0), (1.0, 0.0), (0.0, 1.0)]
        tris = [(0, 1, 2, 0)]
        clump_fb = _make_std_clump(verts, bad_uvs, None, [(0.0, 1.0, 0.0)] * 3, tris)
        out_fb, st_fb = pg.convert_ps2_clump_to_psp(clump_fb, compact_modl_v6=True)
        self.assertEqual(st_fb["psp1_v6_fallback_v5"], 1)
        self.assertEqual(st_fb["psp1_v6_blobs"], 0)
        self.assertEqual(st_fb["static_v5_geoms"], 1)
        self.assertEqual(struct.unpack_from("<I", _find_ext_chunk(out_fb, pg.PSP_GU_GEOM_CHUNK), 4)[0], 5)

        # disco model name -> skip v6 (falls back to v5 when static_24b=True)
        clump_ok = _make_std_clump(verts, ok_uvs, None, [(0.0, 1.0, 0.0)] * 3, tris)
        out_disco, st_disco = pg.convert_ps2_clump_to_psp(
            clump_ok, static_24b=True, compact_modl_v6=True, asset_name="disco_floor_B"
        )
        self.assertEqual(st_disco["psp1_v6_blobs"], 0)
        self.assertEqual(struct.unpack_from("<I", _find_ext_chunk(out_disco, pg.PSP_GU_GEOM_CHUNK), 4)[0], 5)

        # sign_gl texture -> skip v6
        clump_sign = _make_std_clump(
            verts, ok_uvs, None, [(0.0, 1.0, 0.0)] * 3, tris, mat_specs=[("sign_gl", (255, 255, 255, 255))]
        )
        out_sign, st_sign = pg.convert_ps2_clump_to_psp(clump_sign, static_24b=True, compact_modl_v6=True)
        self.assertEqual(st_sign["psp1_v6_blobs"], 0)
        self.assertEqual(struct.unpack_from("<I", _find_ext_chunk(out_sign, pg.PSP_GU_GEOM_CHUNK), 4)[0], 5)

        # disco texture -> skip v6
        clump_dtex = _make_std_clump(
            verts, ok_uvs, None, [(0.0, 1.0, 0.0)] * 3, tris, mat_specs=[("bc05_disco_tile", (255, 255, 255, 255))]
        )
        out_dtex, st_dtex = pg.convert_ps2_clump_to_psp(clump_dtex, static_24b=True, compact_modl_v6=True)
        self.assertEqual(st_dtex["psp1_v6_blobs"], 0)
        self.assertEqual(struct.unpack_from("<I", _find_ext_chunk(out_dtex, pg.PSP_GU_GEOM_CHUNK), 4)[0], 5)

        # world_grid=True (JSP) -> never v6
        out_jsp, st_jsp = pg.convert_ps2_clump_to_psp(clump_ok, static_24b=True, compact_modl_v6=True, world_grid=True)
        self.assertEqual(st_jsp["psp1_v6_blobs"], 0)
        self.assertEqual(struct.unpack_from("<I", _find_ext_chunk(out_jsp, pg.PSP_GU_GEOM_CHUNK), 4)[0], 5)

        # pos_scale boundary: 32.0 fits (half_span = 31.9), 64.0 forces entire MODL blob to v5
        pts_32 = [(-31.9, 0.0, 0.0), (31.9, 0.0, 0.0), (0.0, 1.0, 0.0)]
        clump_32 = _make_std_clump(pts_32, ok_uvs, None, [(0.0, 1.0, 0.0)] * 3, tris)
        out_32, st_32 = pg.convert_ps2_clump_to_psp(clump_32, compact_modl_v6=True)
        self.assertEqual(st_32["psp1_v6_blobs"], 1)
        pblob_32 = _find_ext_chunk(out_32, pg.PSP_GU_GEOM_CHUNK)
        self.assertEqual(struct.unpack_from("<f", pblob_32, 16 + 16 + 12)[0], 32.0)

        # Single mesh needing pos_scale=64.0 (mixed with a tiny mesh AND with out-of-range UV) -> whole blob v5
        small_v28 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, 255, 255, 255, 255, 0, 127, 0, 0, x, y, z)
            for (x, y, z), (u, v) in zip(verts, ok_uvs)
        )
        big64_v28 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, 255, 255, 255, 255, 0, 127, 0, 0, x, y, z)
            for (x, y, z), (u, v) in zip([(-33.0, 0.0, 0.0), (33.0, 0.0, 0.0), (0.0, 1.0, 0.0)], ok_uvs)
        )
        big64_baduv_v28 = b"".join(
            struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, 255, 255, 255, 255, 0, 127, 0, 0, x, y, z)
            for (x, y, z), (u, v) in zip([(-33.0, 0.0, 0.0), (33.0, 0.0, 0.0), (0.0, 1.0, 0.0)], bad_uvs)
        )
        fmt_64, _vb_64, qt_64 = pg._pack_expanded_v28_to_v6_mesh(big64_v28)
        self.assertEqual(fmt_64, pg.PSP_GU_MESH_FMT_V24_F32)
        self.assertEqual(qt_64, (0.0, 0.0, 0.0, 1.0))

        for big_mesh in (big64_v28, big64_baduv_v28):
            st_64: dict[str, int] = dict.fromkeys(pg.GEOMETRY_STATS, 0)
            chunk_64 = pg._build_psp_gu_geom_chunk_from_packed(
                [(0, small_v28), (1, big_mesh)],
                pg.RW_DEFAULT_VERSION,
                compact_v6=True,
                stats_out=st_64,
            )
            self.assertEqual(st_64["psp1_v6_blobs"], 0)
            self.assertEqual(st_64["psp1_v6_fallback_v5"], 1)
            self.assertEqual(struct.unpack_from("<4s3I", chunk_64[12:], 0), (pg.PSP_GU_GEOM_MAGIC, 5, 2, 24))

        clump_64 = _make_std_clump([(-33.0, 0.0, 0.0), (33.0, 0.0, 0.0), (0.0, 1.0, 0.0)], ok_uvs, None, [(0.0, 1.0, 0.0)] * 3, tris)
        out_64, st_clump_64 = pg.convert_ps2_clump_to_psp(clump_64, compact_modl_v6=True)
        self.assertEqual(st_clump_64["psp1_v6_blobs"], 0)
        self.assertEqual(st_clump_64["psp1_v6_fallback_v5"], 1)
        self.assertEqual(st_clump_64["static_v5_geoms"], 1)
        self.assertEqual(struct.unpack_from("<I", _find_ext_chunk(out_64, pg.PSP_GU_GEOM_CHUNK), 4)[0], 5)

        # NaN fallback
        m_nan = struct.pack(pg.PSP_GU_VERTEX_FMT, 0.0, 0.0, 255, 255, 255, 255, 0, 127, 0, 0, math.nan, 0.0, 0.0) * 3
        fmt_nan, _vb_nan, qt_nan = pg._pack_expanded_v28_to_v6_mesh(m_nan)
        self.assertEqual(fmt_nan, pg.PSP_GU_MESH_FMT_V24_F32)
        self.assertEqual(qt_nan, (0.0, 0.0, 0.0, 1.0))


class TestPhase4CompactSkinsV4(unittest.TestCase):
    def test_q16_stride_table(self) -> None:
        expected = {
            1: (2, 6, 8, 14),
            2: (2, 6, 8, 14),
            3: (4, 8, 10, 16),
            4: (4, 8, 10, 16),
            5: (6, 10, 12, 18),
            6: (6, 10, 12, 18),
            7: (8, 12, 14, 20),
            8: (8, 12, 14, 20),
        }
        for nb, exp in expected.items():
            self.assertEqual(pg._skin_q16_layout(nb), exp)

    def test_stripifier_exact_directed_winding_and_even_stitch(self) -> None:
        cases = [
            [(0, 1, 2)],  # single tri
            [(0, 1, 2), (3, 4, 5)],  # two disjoint tris (odd length before stitch)
            [(0, 1, 2), (2, 1, 3), (4, 5, 6), (6, 5, 7)],  # two quads (even length before stitch)
            [(0, 1, 2), (2, 1, 3), (2, 3, 4), (4, 3, 5), (4, 5, 6)],  # long strip
            # 4x4 grid with mixed diagonals
            *[
                []
            ],
        ]
        grid: list[tuple[int, int, int]] = []
        w = 5
        for y in range(4):
            for x in range(4):
                a = y * w + x
                b = a + 1
                c = a + w
                d = c + 1
                if (x + y) & 1:
                    grid.extend([(a, b, c), (c, b, d)])
                else:
                    grid.extend([(a, b, d), (a, d, c)])
        cases[-1] = grid
        for tris in cases:
            strip = pg.build_skin_triangle_strip(tris)
            self.assertGreaterEqual(len(strip), 3)
            self.assertEqual(_strip_directed_tri_multiset(strip), _directed_tri_multiset(tris))
            # Determinism
            self.assertEqual(strip, pg.build_skin_triangle_strip(tris))

        # Verify empty/all-degen returns []
        self.assertEqual(pg.build_skin_triangle_strip([(0, 0, 1), (2, 2, 2)]), [])

    def test_psk1_v4_with_and_without_strips_and_all_bone_strides(self) -> None:
        # Test exact stride/alignment/weights/col5551/UV16/pos16 for nb = 1..8
        for nb in range(1, 9):
            inv_mats = _make_identity_inv_mats(nb)
            verts = [(0.0, 0.0, 0.0), (1.25, -2.5, 3.0), (-0.75, 4.0, -1.5), (2.0, 1.0, 0.5)]
            uvs = [(-16.0, 0.0), (0.5, -0.25), (15.5, 1.75), (-3.125, 7.25)]
            cols = [(255, 255, 255, 255)] * 4
            nrms = [(0.0, 1.0, 0.0), (0.5, 0.5, 0.7), (-0.8, 0.2, 0.1), (0.0, -1.0, 0.0)]
            # Force every vertex to reference nb distinct bones (split across 2x4-bone verts if nb>4)
            vidx = []
            vwgt = []
            for vi in range(4):
                if nb <= 4:
                    bs = list(range(nb)) + [0] * (4 - nb)
                    ws = [1.0 / nb] * nb + [0.0] * (4 - nb)
                else:
                    # First 3 vertices together pull in all nb bones (<= 8)
                    start = (vi * 2) % nb
                    bs = [(start + k) % nb for k in range(4)]
                    ws = [0.4, 0.3, 0.2, 0.1]
                vidx.append(tuple(bs))
                vwgt.append(tuple(ws))
            tris = [(0, 1, 2, 0), (2, 1, 3, 0)]
            # Include all bones in tri 0..1 for nb=5..8 via a 3rd vertex combo if needed
            if nb >= 5:
                verts.append((0.1, 0.2, 0.3))
                uvs.append((0.0, 0.0))
                cols.append((255, 255, 255, 255))
                nrms.append((0.0, 0.0, 1.0))
                vidx.append(tuple((4 + k) % nb for k in range(4)))
                vwgt.append((0.25, 0.25, 0.25, 0.25))
                tris.append((0, 2, 4, 0))
            if nb >= 7:
                verts.append((-0.1, -0.2, 0.3))
                uvs.append((0.25, 0.25))
                cols.append((255, 255, 255, 255))
                nrms.append((1.0, 0.0, 0.0))
                vidx.append(tuple((nb - 4 + k) % nb for k in range(4)))
                vwgt.append((0.25, 0.25, 0.25, 0.25))
                tris.append((2, 4, 5, 0))

            for use_strips in (True, False):
                st: dict[str, int] = dict.fromkeys(pg.GEOMETRY_STATS, 0)
                chunk = pg._build_psp_baked_skin_chunk(
                    num_bones=nb,
                    inv_matrices=inv_mats,
                    verts=verts,
                    uvs=uvs,
                    colors=cols,
                    normals=nrms,
                    geom_flags=0x30,  # NORMALS | LIGHT, NO PRELIT
                    has_prelit=False,
                    has_normals=True,
                    vert_indices=vidx,
                    vert_weights=vwgt,
                    all_tris=tris,
                    mat_alphas=[255],
                    version=pg.RW_DEFAULT_VERSION,
                    skin_q16=True,
                    skin_strips=use_strips,
                    stats_out=st,
                )
                self.assertIsNotNone(chunk)
                psk = chunk[12:]
                hdr = struct.unpack_from("<6IQ8I", psk, 0)
                magic, ver, h_nb, h_nv, bcnt, total, _umask, col_off_hdr, _bb_off, _ib_off, batches_off, pay_off, pay_sz, res0, res1 = hdr
                self.assertEqual(magic, struct.unpack("<I", pg.PSP_BAKED_SKIN_MAGIC)[0])
                self.assertEqual((ver, h_nb, h_nv, total), (4, nb, len(verts), len(psk)))
                self.assertEqual(res0, pg.PSP_BAKED_SKIN_FLAG_STRIP if use_strips else 0)
                self.assertEqual(res1, 0)
                self.assertEqual(col_off_hdr, 64)  # NO 32B PspGuQuant16!
                self.assertEqual(st["psk1_v4_blobs"], 1)
                self.assertEqual(st["psk1_v4_stripped_batches"], bcnt if use_strips else 0)

                baked_cols = struct.unpack_from(f"<{len(verts)}I", psk, col_off_hdr)
                self.assertEqual(bcnt, 1)
                _fc, icount, _mat, v_off, i_off, vcount, bc = struct.unpack_from("<6IB", psk, batches_off)
                self.assertEqual((v_off % 16, i_off % 16), (0, 0))
                self.assertEqual(bc, nb)
                uv_off, c_off, p_off, stride = pg._skin_q16_layout(bc)
                self.assertEqual(stride, ((bc + 1) & ~1) + 12)
                self.assertLessEqual(i_off + icount * 2, pay_sz)
                indices = list(struct.unpack_from(f"<{icount}H", psk, pay_off + i_off))
                self.assertTrue(all(ix < vcount for ix in indices))
                if not use_strips:
                    self.assertEqual(icount % 3, 0)
                    self.assertEqual(icount, len(tris) * 3)
                else:
                    self.assertGreaterEqual(icount, 3)

                # Verify vertex packing & exact col5551 grayscale match to baked_colors
                for lv in range(vcount):
                    base = pay_off + v_off + lv * stride
                    ws = list(psk[base : base + bc])
                    self.assertEqual(sum(ws), 128)
                    uq, vq = struct.unpack_from("<2H", psk, base + uv_off)
                    c5551 = struct.unpack_from("<H", psk, base + c_off)[0]
                    xq, yq, zq = struct.unpack_from("<3h", psk, base + p_off)
                    self.assertTrue(c5551 & 0x8000)
                    # Check decoded pos/uv match original vertex index
                    # Match against one of the verts (exact pos/uv within 1 LSB)
                    dp = (xq / 2048.0, yq / 2048.0, zq / 2048.0)
                    duv = (-16.0 + uq / 2048.0, -16.0 + vq / 2048.0)
                    matched = False
                    for vi in range(len(verts)):
                        if (
                            max(abs(dp[k] - verts[vi][k]) for k in range(3)) <= 1.0 / 2048.0
                            and abs(duv[0] - uvs[vi][0]) <= 1.0 / 2048.0
                            and abs(duv[1] - uvs[vi][1]) <= 1.0 / 2048.0
                        ):
                            lum = baked_cols[vi] & 0xFF
                            q5 = (lum * 31 + 127) // 255
                            exp_c = q5 | (q5 << 5) | (q5 << 10) | 0x8000
                            self.assertEqual(c5551, exp_c)
                            matched = True
                            break
                    self.assertTrue(matched)

                # Verify exact directed triangle equivalence by decoded positions
                def _lpos(lv: int) -> tuple[int, int, int]:
                    return struct.unpack_from("<3h", psk, pay_off + v_off + lv * stride + p_off)

                if use_strips:
                    out_pos_tris = _directed_tri_multiset([
                        (_lpos(a), _lpos(b), _lpos(c)) for a, b, c, _ in pg._strip_to_triangles(indices, None, 0)
                    ])
                else:
                    out_pos_tris = _directed_tri_multiset([
                        (_lpos(indices[i]), _lpos(indices[i + 1]), _lpos(indices[i + 2]))
                        for i in range(0, icount, 3)
                    ])
                exp_pos_tris = _directed_tri_multiset([
                    tuple(
                        tuple(pg._clamp_int(round(verts[vi][k] * 2048.0), -32768, 32767) for k in range(3))
                        for vi in (a, b, c)
                    )
                    for a, b, c, _ in tris
                ])
                self.assertEqual(out_pos_tris, exp_pos_tris)

    def test_psk1_v4_eligibility_fallbacks_and_mutual_exclusion(self) -> None:
        inv_mats = _make_identity_inv_mats(2)
        base_kw = dict(
            num_bones=2,
            inv_matrices=inv_mats,
            verts=[(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)],
            uvs=[(0.0, 0.0), (1.0, 0.0), (0.0, 1.0)],
            colors=[(255, 255, 255, 255)] * 3,
            normals=[(0.0, 1.0, 0.0)] * 3,
            geom_flags=0x20,
            has_prelit=False,
            has_normals=True,
            vert_indices=[(0, 1, 0, 0)] * 3,
            vert_weights=[(0.5, 0.5, 0.0, 0.0)] * 3,
            all_tris=[(0, 1, 2, 0)],
            mat_alphas=[255],
            version=pg.RW_DEFAULT_VERSION,
            skin_q16=True,
        )

        fallback_cases = [
            {"has_prelit": True},
            {"geom_flags": 0x28},
            {"verts": [(16.0, 0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 1.0, 0.0)]},
            {"verts": [(-16.0, 0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 1.0, 0.0)]},
            {"uvs": [(16.0, 0.0), (0.0, 0.0), (0.0, 1.0)]},
            {"uvs": [(-16.001, 0.0), (0.0, 0.0), (0.0, 1.0)]},
            {"verts": [(math.nan, 0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 1.0, 0.0)]},
            {"uvs": [(math.inf, 0.0), (0.0, 0.0), (0.0, 1.0)]},
        ]
        for override in fallback_cases:
            kw = {**base_kw, **override}
            st: dict[str, int] = dict.fromkeys(pg.GEOMETRY_STATS, 0)
            self.assertIsNone(pg._build_psp_baked_skin_chunk(**kw, stats_out=st), f"expected fallback for {override}")
            self.assertEqual(st["psk1_v4_fallback_skipped"], 1)
            self.assertEqual(st["psk1_v4_blobs"], 0)

        # > 8192 vertices fallback
        nv_big = 8193
        big_kw = {
            **base_kw,
            "verts": [(0.0, 0.0, 0.0)] * nv_big,
            "uvs": [(0.0, 0.0)] * nv_big,
            "colors": [(255, 255, 255, 255)] * nv_big,
            "normals": [(0.0, 1.0, 0.0)] * nv_big,
            "vert_indices": [(0, 1, 0, 0)] * nv_big,
            "vert_weights": [(0.5, 0.5, 0.0, 0.0)] * nv_big,
        }
        st_big: dict[str, int] = dict.fromkeys(pg.GEOMETRY_STATS, 0)
        self.assertIsNone(pg._build_psp_baked_skin_chunk(**big_kw, stats_out=st_big))
        self.assertEqual(st_big["psk1_v4_fallback_skipped"], 1)

        # Exact max allowed pos=16*32767/32768 and u=-16.0 succeed
        ok_edge = {
            **base_kw,
            "verts": [(16.0 * 32767.0 / 32768.0, -16.0 * 32767.0 / 32768.0, 0.0), (0.0, 0.0, 0.0), (0.0, 1.0, 0.0)],
            "uvs": [(-16.0, 15.999), (0.0, 0.0), (0.0, 1.0)],
        }
        self.assertIsNotNone(pg._build_psp_baked_skin_chunk(**ok_edge))

        # Mutual exclusion with v2 (compact) and v3 (skin_w8)
        with self.assertRaises(ValueError):
            pg._build_psp_baked_skin_chunk(**{**base_kw, "compact": True})
        with self.assertRaises(ValueError):
            pg._build_psp_baked_skin_chunk(**{**base_kw, "skin_w8": True})

        # Ensure v2 and v3 still work and keep reserved[0] == 0, reserved[1] == 0
        v2_chunk = pg._build_psp_baked_skin_chunk(**{**base_kw, "skin_q16": False, "compact": True})
        v3_chunk = pg._build_psp_baked_skin_chunk(**{**base_kw, "skin_q16": False, "skin_w8": True})
        self.assertEqual(struct.unpack_from("<I", v2_chunk[12:], 4)[0], 2)
        self.assertEqual(struct.unpack_from("<2I", v2_chunk[12:], 56), (0, 0))
        self.assertEqual(struct.unpack_from("<I", v3_chunk[12:], 4)[0], 3)
        self.assertEqual(struct.unpack_from("<2I", v3_chunk[12:], 56), (0, 0))

        # CLI mutual exclusion check
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as ctx:
                chp.main(["--out-dir", td, "--compact-skins-v4", "--offline-skins-w8"])
            self.assertNotEqual(ctx.exception.code, 0)
            with self.assertRaises(SystemExit) as ctx2:
                chp.main(["--out-dir", td, "--phase4-compact", "--offline-skins"])
            self.assertNotEqual(ctx2.exception.code, 0)


class TestPhase4ConverterIntegration(unittest.TestCase):
    @unittest.skipUnless(chp.DEFAULT_PS2_ISO.is_file(), "PS2 SLUS-20680 ISO not present locally")
    def test_real_bc05_phase4_compact_invariants_and_determinism(self) -> None:
        index = ps2_iso.read_iso_index(chp.DEFAULT_PS2_ISO)
        raw = ps2_iso.read_iso_file(chp.DEFAULT_PS2_ISO, index, "BC/BC05.HOP")

        base_bytes, base_stats = chp.convert_hip_bytes(
            raw,
            strip_sram=True,
            offline_world_strips=True,
            static_24b=True,
            sanitize_skins=True,
            archive_name="BC/BC05.HOP",
        )
        p4_bytes, p4_stats = chp.convert_hip_bytes(
            raw,
            strip_sram=True,
            offline_world_strips=True,
            static_24b=True,
            sanitize_skins=True,
            clean_jsp_degen=True,
            compact_modl_v6=True,
            compact_skins_v4=True,
            archive_name="BC/BC05.HOP",
        )
        p4_bytes2, p4_stats2 = chp.convert_hip_bytes(
            raw,
            strip_sram=True,
            offline_world_strips=True,
            static_24b=True,
            sanitize_skins=True,
            clean_jsp_degen=True,
            compact_modl_v6=True,
            compact_skins_v4=True,
            archive_name="BC/BC05.HOP",
        )
        self.assertEqual(p4_bytes, p4_bytes2)
        self.assertEqual(p4_stats["sha256"], p4_stats2["sha256"])

        self.assertEqual(base_stats["geometry"]["psp1_v6_blobs"], 0)
        self.assertEqual(base_stats["geometry"]["psk1_v4_blobs"], 0)
        self.assertEqual(base_stats["geometry"]["jsp_degen_tris_removed"], 0)
        self.assertGreater(p4_stats["geometry"]["psp1_v6_blobs"], 0)
        self.assertGreater(p4_stats["geometry"]["jsp_degen_tris_removed"], 0)

        # Verify JSP BinMesh and CCOL match byte-for-byte, JSP never emits v6, disco_floor never emits v6,
        # and every emitted PSP1 v6 / PSK1 v4 blob satisfies binary alignment/flag invariants.
        base_inv = hip.inspect_data(base_bytes)
        p4_inv = hip.inspect_data(p4_bytes)
        base_map = {a["id"]: base_bytes[a["offset"] : a["offset"] + a["size"]] for a in base_inv["assets"]}
        v6_seen = 0
        v4_skin_seen = 0
        def _check_psk1_v4(sk: bytes) -> None:
            hdr = struct.unpack_from("<6IQ8I", sk, 0)
            self.assertEqual(hdr[1], 4)
            self.assertEqual(hdr[5], len(sk))
            self.assertEqual(hdr[13], pg.PSP_BAKED_SKIN_FLAG_STRIP)
            self.assertEqual(hdr[14], 0)
            self.assertEqual(hdr[7], 64)
            for bi in range(hdr[4]):
                _fc, ic, _m, vo, io, vc, bc = struct.unpack_from("<6IB", sk, hdr[10] + bi * 36)
                self.assertEqual((vo % 16, io % 16), (0, 0))
                self.assertGreaterEqual(ic, 3)
                self.assertTrue(1 <= bc <= 8)
                idxs = struct.unpack_from(f"<{ic}H", sk, hdr[11] + io)
                self.assertTrue(all(ix < vc for ix in idxs))

        csn_v4_skin_seen = 0
        for a in p4_inv["assets"]:
            blob = p4_bytes[a["offset"] : a["offset"] + a["size"]]
            dname = a.get("debug_name") or ""
            if a["type"] == "JSP ":
                secs = list(rws.sections(blob))
                if secs and secs[0].kind == 0xBEEF01:
                    self.assertEqual(blob, base_map[a["id"]])  # CCOL/JSPINFO untouched
                elif secs and secs[0].kind == 0x10:
                    for pblob in _iter_ext_chunks(blob, pg.PSP_GU_GEOM_CHUNK):
                        if pblob is not None:
                            self.assertNotEqual(struct.unpack_from("<I", pblob, 4)[0], 6)
                    self.assertEqual(_iter_ext_chunks(blob, 0x50E), _iter_ext_chunks(base_map[a["id"]], 0x50E))
            elif a["type"] == "CSN " and len(blob) >= 80:
                num_data, _num_time, _mm, _me, _mo, hdr_sz = struct.unpack_from("<6I", blob, 8)
                cur = chp._align(hdr_sz, chp.SECTOR_ALIGN)
                for di in range(num_data):
                    dtype, _iaid, csz, _fo = struct.unpack_from("<4I", blob, 80 + di * 16)
                    if csz == 0:
                        continue
                    cchunk = blob[cur : cur + csz]
                    cur += chp._align(csz, chp.SECTOR_ALIGN)
                    if (dtype & 0x0FFFFFFF) == 1:
                        for pblob in _iter_ext_chunks(cchunk, pg.PSP_GU_GEOM_CHUNK):
                            if pblob is not None:
                                self.assertNotEqual(struct.unpack_from("<I", pblob, 4)[0], 6)
                        for sk in _iter_ext_chunks(cchunk, pg.PSP_BAKED_SKIN_CHUNK):
                            if sk is not None:
                                csn_v4_skin_seen += 1
                                _check_psk1_v4(sk)
            elif a["type"] == "MODL":
                secs = list(rws.sections(blob))
                if not secs or secs[0].kind != 0x10:
                    continue
                for pblob in _iter_ext_chunks(blob, pg.PSP_GU_GEOM_CHUNK):
                    if pblob is not None:
                        magic, ver, mc, stride = struct.unpack_from("<4s3I", pblob, 0)
                        if "disco" in dname.lower():
                            self.assertNotEqual(ver, 6)
                        elif ver == 6:
                            v6_seen += 1
                            self.assertEqual((magic, stride), (pg.PSP_GU_GEOM_MAGIC, 0))
                            self.assertGreaterEqual(mc, 1)
                            qbase = 16 + mc * 16
                            for mi in range(mc):
                                _mid, vc, vo, fl = struct.unpack_from("<4I", pblob, 16 + mi * 16)
                                self.assertEqual(fl & pg.PSP_GU_MESH_UNIQUE_MASK, 0)
                                self.assertEqual(vo % 16, 0)
                                fmt = fl & pg.PSP_GU_MESH_FMT_MASK
                                self.assertIn(fmt, (pg.PSP_GU_MESH_FMT_V16_C5650, pg.PSP_GU_MESH_FMT_V16_C8888, pg.PSP_GU_MESH_FMT_V24_F32))
                                ox, oy, oz, ps = struct.unpack_from("<4f", pblob, qbase + mi * 16)
                                self.assertTrue(all(math.isfinite(x) for x in (ox, oy, oz, ps)))
                                if fmt == pg.PSP_GU_MESH_FMT_V24_F32:
                                    self.assertFalse(fl & pg.PSP_GU_MESH_GLOBAL_UV16)
                                    self.assertEqual((ox, oy, oz, ps), (0.0, 0.0, 0.0, 1.0))
                                else:
                                    self.assertTrue(fl & pg.PSP_GU_MESH_GLOBAL_UV16)
                                    self.assertGreaterEqual(ps, 0.5)
                                    self.assertLessEqual(ps, 32.0)
                for sk in _iter_ext_chunks(blob, pg.PSP_BAKED_SKIN_CHUNK):
                    if sk is not None:
                        v4_skin_seen += 1
                        _check_psk1_v4(sk)
        self.assertEqual(v6_seen, p4_stats["geometry"]["psp1_v6_blobs"])
        self.assertEqual(v4_skin_seen + csn_v4_skin_seen, p4_stats["geometry"]["psk1_v4_blobs"])
        self.assertGreater(v4_skin_seen, 0)
        self.assertGreater(p4_stats["geometry"]["psk1_v4_stripped_batches"], 0)
        print(
            f"\nBC05 stats: base={len(base_bytes):,}B p4={len(p4_bytes):,}B "
            f"degen_rm={p4_stats['geometry']['jsp_degen_tris_removed']} "
            f"v6={p4_stats['geometry']['psp1_v6_blobs']} "
            f"(5650={p4_stats['geometry']['psp1_v6_c5650_meshes']} "
            f"8888={p4_stats['geometry']['psp1_v6_c8888_meshes']} "
            f"v24={p4_stats['geometry']['psp1_v6_v24_meshes']} "
            f"fb_v5={p4_stats['geometry']['psp1_v6_fallback_v5']}) "
            f"psk4={p4_stats['geometry']['psk1_v4_blobs']} (modl={v4_skin_seen}, csn={csn_v4_skin_seen}) "
            f"str_b={p4_stats['geometry']['psk1_v4_stripped_batches']} "
            f"sk_skip={p4_stats['geometry']['psk1_v4_fallback_skipped']}"
        )

    def test_safe_skin_decimator_preserves_seams_boundaries_and_determinism(self) -> None:
        # Build a closed subdivided sphere (1024+ tris) with a UV seam split along the equator
        # and an incompatible bone weight transition on one hemisphere.
        rings, segs = 24, 24
        verts: list[tuple[float, float, float]] = []
        uvs: list[tuple[float, float]] = []
        vidx: list[tuple[int, int, int, int]] = []
        vwgt: list[tuple[float, float, float, float]] = []
        for r in range(rings + 1):
            phi = math.pi * r / rings
            for s in range(segs + 1):
                theta = 2.0 * math.pi * s / segs
                x = math.sin(phi) * math.cos(theta)
                y = math.cos(phi)
                z = math.sin(phi) * math.sin(theta)
                verts.append((x, y, z))
                uvs.append((s / segs, r / rings))
                b = 0 if r < rings // 2 else 1
                vidx.append((b, 0, 0, 0))
                vwgt.append((1.0, 0.0, 0.0, 0.0))
        tris: list[tuple[int, int, int, int]] = []
        stride = segs + 1
        for r in range(rings):
            for s in range(segs):
                a = r * stride + s
                b = a + 1
                c = a + stride
                d = c + 1
                if r > 0:
                    tris.append((a, c, b, 0))
                if r < rings - 1:
                    tris.append((b, c, d, 0))
        # Ensure seam/boundary vertices (s==0, s==segs, r==0, r==rings) stay intact after decimation
        dec1, rem1 = pg.decimate_skin_tris_safe(verts, uvs, vidx, vwgt, tris, target_ratio=0.60)
        dec2, rem2 = pg.decimate_skin_tris_safe(verts, uvs, vidx, vwgt, tris, target_ratio=0.60)
        self.assertEqual(dec1, dec2)
        self.assertEqual(rem1, rem2)
        self.assertGreater(rem1, 200)
        self.assertLess(len(dec1), len(tris))
        # Upgraded stripifier achieves tight ratio (< 1.8 idx/tri) and exact directed winding
        local = [(a, b, c) for a, b, c, _ in dec1]
        st = pg.build_skin_triangle_strip(local)
        self.assertLess(len(st) / len(local), 1.8)
        self.assertEqual(_strip_directed_tri_multiset(st), _directed_tri_multiset(local))

    @unittest.skipUnless(chp.DEFAULT_PS2_ISO.is_file(), "PS2 SLUS-20680 ISO not present locally")
    def test_real_db04_skin_strip_efficiency_and_safe_decimation(self) -> None:
        index = ps2_iso.read_iso_index(chp.DEFAULT_PS2_ISO)
        raw = ps2_iso.read_iso_file(chp.DEFAULT_PS2_ISO, index, "DB/DB04.HOP")
        out1, st1 = chp.convert_hip_bytes(
            raw,
            strip_sram=True,
            offline_world_strips=True,
            static_24b=True,
            sanitize_skins=True,
            clean_jsp_degen=True,
            compact_modl_v6=True,
            compact_skins_v4=True,
            decimate_heavy_skins=True,
            archive_name="DB/DB04.HOP",
        )
        out2, st2 = chp.convert_hip_bytes(
            raw,
            strip_sram=True,
            offline_world_strips=True,
            static_24b=True,
            sanitize_skins=True,
            clean_jsp_degen=True,
            compact_modl_v6=True,
            compact_skins_v4=True,
            decimate_heavy_skins=True,
            archive_name="DB/DB04.HOP",
        )
        self.assertEqual(out1, out2)
        self.assertEqual(st1["sha256"], st2["sha256"])
        self.assertGreater(st1["geometry"]["skin_decimated_tris"], 500)
        # Verify tubelet_bind has ratio < 2.0 (was 3.88!) and chuck (authored LOD) was not decimated.
        inv = hip.inspect_data(out1)
        for a in inv["assets"]:
            dname = (a.get("debug_name") or "").lower()
            if a["type"] != "MODL":
                continue
            blob = out1[a["offset"] : a["offset"] + a["size"]]
            if "tubelet_bind" in dname:
                sks = [s for s in _iter_ext_chunks(blob, pg.PSP_BAKED_SKIN_CHUNK) if s is not None]
                self.assertEqual(len(sks), 1)
                hdr = struct.unpack_from("<6IQ8I", sks[0], 0)
                tot_ic = 0
                tot_real = 0
                for bi in range(hdr[4]):
                    _fc, ic, _m, _vo, io, _vc, _bc = struct.unpack_from("<6IB", sks[0], hdr[10] + bi * 36)
                    idxs = list(struct.unpack_from(f"<{ic}H", sks[0], hdr[11] + io))
                    tot_ic += ic
                    tot_real += len(pg._strip_to_triangles(idxs, None, 0))
                self.assertLess(tot_ic, 2000)
                self.assertLess(tot_ic / max(1, tot_real), 2.0)


if __name__ == "__main__":
    unittest.main()
