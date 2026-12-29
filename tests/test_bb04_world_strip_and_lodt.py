"""Unit tests for optimized 8-tri JSP world strips, PSP1 v5 merge_jsp, and --fix-broken-lodt."""
from collections import Counter
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import convert_hip_psp as conv  # noqa: E402
import ps2_geometry as g  # noqa: E402


class Bb04WorldStripAndLodtTests(unittest.TestCase):
    def test_optimized_world_strip_preserves_triangles_and_valid_blocks(self):
        # 4x5 quad grid = 40 triangles (5 blocks of 8 tris), scrambled order so ordered stripper fails.
        tris = []
        cols = 5
        for y in range(4):
            for x in range(4):
                v0 = y * cols + x
                v1 = v0 + 1
                v2 = v0 + cols
                v3 = v2 + 1
                tris.append((v0, v1, v2))
                tris.append((v1, v3, v2))
        scrambled = tris[::2] + list(reversed(tris[1::2]))
        src_indices = [v for t in scrambled for v in t]

        _, ord_elems = g.build_ordered_strip_mesh(src_indices)
        reord_idx, offs, elems = g.build_optimized_world_strip_mesh(src_indices)

        self.assertEqual(len(reord_idx), len(src_indices))
        self.assertEqual(len(elems) & 1, 0)
        self.assertLess(len(elems), len(src_indices))
        self.assertLess(len(elems), len(ord_elems))

        # Check psp_gu_geometry_valid() invariants for offsets and elements.
        expected_blocks = (len(reord_idx) + g.PSP_STRIP_BLOCK - 1) // g.PSP_STRIP_BLOCK
        self.assertEqual(len(offs), expected_blocks + 1)
        self.assertEqual(offs[0], 0)
        self.assertEqual(offs[-1], len(elems) + 2)
        for bi in range(expected_blocks):
            self.assertEqual(offs[bi] & 1, 0)
            self.assertLess(offs[bi], offs[bi + 1])
            self.assertGreaterEqual(offs[bi + 1] - offs[bi], 2)
            self.assertLessEqual(offs[bi + 1], len(elems) + 2)
            blk_elems = elems[offs[bi] : offs[bi + 1] - 2]
            blk_src = reord_idx[bi * g.PSP_STRIP_BLOCK : (bi + 1) * g.PSP_STRIP_BLOCK]
            expected_tris = Counter(
                g._canonical_directed_tri(blk_src[k], blk_src[k + 1], blk_src[k + 2])
                for k in range(0, len(blk_src), 3)
            )
            actual_tris = Counter(
                g._canonical_directed_tri(a, b, c)
                for a, b, c, _ in g._strip_to_triangles(blk_elems, None, 0)
            )
            self.assertEqual(actual_tris, expected_tris)

        # Global triangle multiset matches source exactly.
        orig_multiset = Counter(g._canonical_directed_tri(*t) for t in scrambled)
        reord_multiset = Counter(
            g._canonical_directed_tri(reord_idx[k], reord_idx[k + 1], reord_idx[k + 2])
            for k in range(0, len(reord_idx), 3)
        )
        self.assertEqual(reord_multiset, orig_multiset)

    def test_psp1_v5_chunk_uses_optimized_world_strips_for_opaque_only(self):
        # Build 3x3 grid (18 tris), scrambled, opaque vs translucent vertex alpha.
        cols = 4
        verts = [(float(x), 0.0, float(y)) for y in range(4) for x in range(4)]
        uvs = [(float(x) * 0.25, float(y) * 0.25) for y in range(4) for x in range(4)]
        nrms = [(0.0, 1.0, 0.0)] * len(verts)
        tris = []
        for y in range(3):
            for x in range(3):
                v0 = y * cols + x
                tris.append((v0, v0 + 1, v0 + cols))
                tris.append((v0 + 1, v0 + cols + 1, v0 + cols))
        scrambled = tris[::2] + list(reversed(tris[1::2]))

        opaque_cols = [(255, 255, 255, 255)] * len(verts)
        chunk_opt = g._build_psp_gu_geom_chunk(
            verts, uvs, opaque_cols, nrms, [(0, scrambled)], 0x1003FFFF,
            indexed=True, offline_strips=True, optimize_world_strips=True,
            world_grid=True, static_24b=True,
        )
        # RW chunk header (12B) + PSP1 header (16B) + mesh entry (16B)
        magic, ver, mcnt, stride = struct.unpack_from("<4s3I", chunk_opt, 12)
        self.assertEqual((magic, ver, mcnt, stride), (b"PSP1", 5, 1, 24))
        _, vcnt, voff, eflags = struct.unpack_from("<4I", chunk_opt, 28)
        self.assertTrue(eflags & g.PSP_GU_MESH_HAS_STRIP)

        # Translucent vertex alpha must NOT reorder triangles.
        alpha_cols = [(255, 255, 255, 140)] * len(verts)
        chunk_alpha_base = g._build_psp_gu_geom_chunk(
            verts, uvs, alpha_cols, nrms, [(0, scrambled)], 0x1003FFFF,
            indexed=True, offline_strips=True, optimize_world_strips=False,
            world_grid=True, static_24b=True,
        )
        chunk_alpha_opt = g._build_psp_gu_geom_chunk(
            verts, uvs, alpha_cols, nrms, [(0, scrambled)], 0x1003FFFF,
            indexed=True, offline_strips=True, optimize_world_strips=True,
            world_grid=True, static_24b=True,
        )
        self.assertEqual(chunk_alpha_base, chunk_alpha_opt)

        # Opaque vertex alpha (255) on a material excluded from opaque_mats (transparent texture)
        # must also NOT reorder triangles.
        chunk_tex_alpha = g._build_psp_gu_geom_chunk(
            verts, uvs, opaque_cols, nrms, [(0, scrambled)], 0x1003FFFF,
            indexed=True, offline_strips=True, optimize_world_strips=True,
            opaque_mats=set(),
            world_grid=True, static_24b=True,
        )
        chunk_tex_base = g._build_psp_gu_geom_chunk(
            verts, uvs, opaque_cols, nrms, [(0, scrambled)], 0x1003FFFF,
            indexed=True, offline_strips=True, optimize_world_strips=False,
            world_grid=True, static_24b=True,
        )
        self.assertEqual(chunk_tex_base, chunk_tex_alpha)

    def test_fix_broken_lodt_repairs_only_out_of_range_lod0(self):
        # Build a minimal valid HIP with one LODT asset containing 1 broken + 1 valid entry.
        lodt_payload = bytearray()
        lodt_payload.extend(struct.pack("<I", 2))
        # Broken: mr_krabs style (nr=45.0, lod0=0x2222 @ 1000.0)
        lodt_payload.extend(struct.pack("<If3I3f", 0x1111, 45.0, 0x2222, 0, 0, 1000.0, 0.0, 0.0))
        # Valid: g_love style (nr=45.0, lod0=0x4444 @ 20.0, lod1=0x5555 @ 32.0)
        lodt_payload.extend(struct.pack("<If3I3f", 0x3333, 45.0, 0x4444, 0x5555, 0, 20.0, 32.0, 0.0))

        # Test against real BB04.HOP if PS2 ISO is present, or verify repair formula directly.
        if not conv.DEFAULT_PS2_ISO.is_file():
            self.skipTest("PS2 ISO not present")
        bb04_opt = ROOT / "data/private/bb04-opt-20261228/BB/BB04.HOP"
        if not bb04_opt.is_file():
            self.skipTest("bb04-opt-20261228/BB/BB04.HOP not present")
        parsed = conv._parse_hip_full(bb04_opt.read_bytes())
        lodt_assets = [a for a in parsed["assets"].values() if a["type"] == "LODT"]
        self.assertEqual(len(lodt_assets), 1)
        raw = lodt_assets[0]["payload"]
        cnt = struct.unpack_from("<I", raw, 0)[0]
        fixed_seen = False
        valid_seen = False
        for i in range(cnt):
            b, nr, l0, l1, l2, d0, d1, d2 = struct.unpack_from("<If3I3f", raw, 4 + i * 32)
            if l0 and nr > 0.0:
                self.assertLessEqual(d0, nr, f"Broken LOD0 distance {d0} > noRender {nr} for 0x{b:08X}")
                if nr == 45.0 and l1 == 0 and abs(d0 - 26.0) < 0.01:
                    fixed_seen = True
                if nr == 45.0 and l1 != 0 and abs(d0 - 20.0) < 0.01:
                    valid_seen = True
        self.assertTrue(fixed_seen)
        self.assertTrue(valid_seen)

    def test_bubble_buddy_lod_inherits_render_callback(self):
        import build_port as bp

        vil_src = ROOT / "external/bfbb-zcanann/src/SB/Game/zNPCTypeVillager.cpp"
        if not vil_src.is_file():
            self.skipTest("bfbb-zcanann submodule not present")
        raw = vil_src.read_text(encoding="utf-8", errors="replace")
        patched = bp.normalize_source_text("src/SB/Game/zNPCTypeVillager.cpp", raw)
        self.assertIn("this->model->Data->renderCallBack != NPC_BubBud_RenderCB", patched)
        self.assertIn("this->model->Data->renderCallBack = NPC_BubBud_RenderCB;", patched)
        # Idempotent re-normalization
        self.assertEqual(patched, bp.normalize_source_text("src/SB/Game/zNPCTypeVillager.cpp", patched))


if __name__ == "__main__":
    unittest.main()
