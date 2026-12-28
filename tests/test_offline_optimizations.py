"""Tests for all 4 offline conversion optimizations (RWTX mips, PSK1 skin, PVS1, PSB1 SIMP)."""

from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import ps2_geometry as pg
import ps2_texture as pt
import psp_pvs
import psp_simp_batch


class OfflineOptimizationsTests(unittest.TestCase):
    def test_offline_mips_and_alpha_normalization(self) -> None:
        self.assertEqual(pt._scale_ps2_alpha(127), 255)
        self.assertEqual(pt._scale_ps2_alpha(128), 255)
        self.assertLess(pt._scale_ps2_alpha(64), 200)

        # Build an opaque 64x64 T8 texture with a 2-color checkerboard
        clut = bytearray(256 * 4)
        clut[0:4] = bytes((200, 100, 50, 255))
        clut[4:8] = bytes((100, 200, 50, 255))
        clut[8:12] = bytes((156, 156, 50, 255))
        for i in range(3, 256):
            clut[i * 4 : i * 4 + 4] = bytes((i, i, i, 255))
        linear = bytes(((x + y) & 1) for y in range(64) for x in range(64))
        dec = {
            "name": "sand_ground_01",
            "mask": "",
            "width": 64,
            "height": 64,
            "depth": 8,
            "raster_format": 0xA504,
            "filter_addressing": 0x1101,
            "rw_version": 0x1400FFFF,
            "clut": bytes(clut),
            "linear": linear,
            "has_alpha": False,
        }
        blob = pt.encode_psp_rwtx(dec, offline_mips=True)
        meta = pt.inspect_psp_rwtx(blob)
        self.assertEqual(meta["mip_count"], 3)
        self.assertTrue(meta["swizzled"])

        # Excluded UI texture must remain mip_count=1
        dec_ui = dict(dec, name="ui_button_ok")
        meta_ui = pt.inspect_psp_rwtx(pt.encode_psp_rwtx(dec_ui, offline_mips=True))
        self.assertEqual(meta_ui["mip_count"], 1)

    def test_skin_sanitize_trims_9_bone_triangle_and_bakes_psk1(self) -> None:
        # Construct 1 triangle whose 3 vertices use 9 distinct bones (3 bones each, w3 = 0.01 on v2)
        num_bones = 12
        verts = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]
        uvs = [(0.0, 0.0), (1.0, 0.0), (0.0, 1.0)]
        cols = [(255, 255, 255, 255)] * 3
        nrms = [(0.0, 0.0, 1.0)] * 3
        sidx = [(0, 1, 2, 0), (3, 4, 5, 0), (6, 7, 8, 9)]
        swgt = [
            (0.5, 0.3, 0.2, 0.0),
            (0.5, 0.3, 0.2, 0.0),
            (0.6, 0.35, 0.049, 0.001),  # 0.001 noise + 0.049 smallest real weight
        ]
        tris = [(0, 1, 2, 0)]
        cidx, cwgt, trimmed = pg._sanitize_skin_weights_for_hwskin(num_bones, sidx, swgt, tris)
        self.assertEqual(trimmed, 1)
        # Verify triangle now uses <= 8 bones and weights sum to 1.0
        used = set()
        for vi in range(3):
            self.assertAlmostEqual(sum(cwgt[vi]), 1.0, places=5)
            for k in range(4):
                if cwgt[vi][k] > pg.PSP_SKIN_MIN_WEIGHT:
                    used.add(cidx[vi][k])
        self.assertLessEqual(len(used), 8)

        # Build identity inverse bind matrices (12 x 64B)
        inv_mats = b"".join(
            struct.pack("<3fI3fI3fI3fI", 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0)
            for _ in range(num_bones)
        )
        psk_chunk = pg._build_psp_baked_skin_chunk(
            num_bones=num_bones,
            inv_matrices=inv_mats,
            verts=verts,
            uvs=uvs,
            colors=cols,
            normals=nrms,
            geom_flags=0x28,
            has_prelit=True,
            has_normals=True,
            vert_indices=cidx,
            vert_weights=cwgt,
            all_tris=tris,
            mat_alphas=[255],
            version=pg.RW_DEFAULT_VERSION,
        )
        self.assertIsNotNone(psk_chunk)
        psk_payload = psk_chunk[12:]

        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")

        # Validate PSK1, PVS1, and PSB1 headers under ASan/UBSan in C++!
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            (td / "psk1.bin").write_bytes(psk_payload)

            # Build PVS1 using HB01 verified occluders (Chum Bucket wall at x=-3.6..2.6, z=-35.8, y=4.84..15.8)
            quads = psp_pvs.load_verified_occluders()
            self.assertIn("HB01", quads)
            self.assertIn("BB01", quads)
            pvs_chunk, pstats = psp_pvs.build_env_pvs_chunk(
                "HB01",
                4,
                {
                    0: (-0.5, 9.0, -45.0, 0.8),   # tucked right behind Chum Bucket wall
                    1: (-0.5, 10.0, -55.0, 1.0),  # deeper behind Chum Bucket wall
                    2: (-60.0, 7.0, -15.0, 1.0),  # behind rock ridge
                    3: (20.0, 20.0, 20.0, 2.0),   # open sky
                },
                cell_size_xz=8.0,
                cell_size_y=6.0,
            )
            self.assertIsNotNone(pvs_chunk)
            self.assertGreater(pstats["pvs_cells"], 0)
            self.assertGreater(pstats["pvs_culled_pairs"], 0)
            (td / "pvs1.bin").write_bytes(pvs_chunk[12:])

            # Build a minimal valid PSB1 payload
            sample_exp = struct.pack(pg.PSP_GU_VERTEX_FMT, 0.0, 0.0, 255, 255, 255, 255, 0, 127, 0, 0, 0.0, 0.0, 0.0) * 3
            psp1_raw = pg._build_psp_gu_geom_chunk_from_packed(
                [(0, sample_exp)], pg.RW_DEFAULT_VERSION, indexed=True, offline_strips=True, merged_sphere=(0.0, 0.0, 0.0, 2.0)
            )[12:]
            hdr_sz = 32
            ent_off = 32
            ids_off = pg._align16(ent_off + 72)
            p1_off = pg._align16(ids_off + 12)
            tot = pg._align16(p1_off + len(psp1_raw))
            psb = bytearray(tot)
            struct.pack_into("<4s7I", psb, 0, b"PSB1", 1, 1, 3, tot, ent_off, ids_off, 0)
            struct.pack_into("<32sI4B5f3I", psb, ent_off, b"rock_tex".ljust(32, b"\0"), 0x1101, 255, 255, 255, 255, 0.0, 0.0, 0.0, 2.0, 0.0, p1_off, len(psp1_raw), 2)
            struct.pack_into("<3I", psb, ids_off, 0x1000, 0x2000, 0x3000)
            psb[p1_off : p1_off + len(psp1_raw)] = psp1_raw
            (td / "psb1.bin").write_bytes(bytes(psb))

            cpp = td / "test.cpp"
            cpp.write_text(
                r'''
#include "psp_baked_skin.h"
#include "psp_env_pvs.h"
#include "psp_simp_batch.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static void* load_bin(const char* path, uint32_t* out_sz) {
    FILE* f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    void* buf = malloc((size_t)sz);
    assert(buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *out_sz = (uint32_t)sz;
    return buf;
}

int main(int argc, char** argv) {
    assert(argc == 4);
    uint32_t sz = 0;

    // 1. Validate PSK1
    void* psk = load_bin(argv[1], &sz);
    assert(psp_baked_skin_valid(psk, sz, 12, 3, 1));
    assert(!psp_baked_skin_valid(psk, sz, 11, 3, 1));
    assert(!psp_baked_skin_valid(psk, sz - 4, 12, 3, 1));
    free(psk);

    // 2. Validate PVS1
    void* pvs = load_bin(argv[2], &sz);
    assert(psp_env_pvs_valid(pvs, sz));
    assert(!psp_env_pvs_valid(pvs, 16));
    const PspEnvPvsHeader* ph = (const PspEnvPvsHeader*)pvs;
    assert(psp_env_pvs_row(ph, -1e6f, 0.0f, 0.0f) == NULL); // outside grid -> conservative NULL
    const uint32_t* row = psp_env_pvs_row(ph, ph->origin_x + 1.0f, ph->origin_y + 1.0f, ph->origin_z + 1.0f);
    assert(row != NULL);
    free(pvs);

    // 3. Validate PSB1
    void* psb = load_bin(argv[3], &sz);
    assert(psp_simp_batch_valid(psb, sz));
    assert(!psp_simp_batch_valid(psb, sz - 4));
    const PspSimpBatchHeader* sh = (const PspSimpBatchHeader*)psb;
    assert(psp_simp_batch_contains_id(sh, 0x1000u));
    assert(psp_simp_batch_contains_id(sh, 0x2000u));
    assert(psp_simp_batch_contains_id(sh, 0x3000u));
    assert(!psp_simp_batch_contains_id(sh, 0x1500u));
    assert(!psp_simp_batch_contains_id(sh, 0x0000u));
    free(psb);
    return 0;
}
''',
                encoding="utf-8",
            )
            exe = td / "test_bin"
            subprocess.run(
                [
                    "g++",
                    "-std=c++98",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-I",
                    str(ROOT / "src/port/include"),
                    str(cpp),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            subprocess.run(
                [str(exe), str(td / "psk1.bin"), str(td / "pvs1.bin"), str(td / "psb1.bin")],
                check=True,
            )

    def test_simp_batch_accepts_psp1_v6(self) -> None:
        # Build a minimal RW Clump containing a PSP1 v6 (20B compact) opaque mesh
        # and verify psp_simp_batch._extract_modl_static_meshes accepts and unpacks it.
        def rw_chunk(kind: int, payload: bytes, ver: int = pg.RW_DEFAULT_VERSION) -> bytes:
            return struct.pack("<3I", kind, len(payload), ver) + payload

        v0 = struct.pack(pg.PSP_GU_VERTEX_FMT, 0.0, 0.0, 255, 255, 255, 255, 0, 127, 0, 0, 0.0, 0.0, 0.0)
        v1 = struct.pack(pg.PSP_GU_VERTEX_FMT, 1.0, 0.0, 255, 255, 255, 255, 0, 127, 0, 0, 1.0, 0.0, 0.0)
        v2 = struct.pack(pg.PSP_GU_VERTEX_FMT, 0.0, 1.0, 255, 255, 255, 255, 0, 127, 0, 0, 0.0, 1.0, 0.0)
        psp1_chunk = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, v0 + v1 + v2)],
            pg.RW_DEFAULT_VERSION,
            indexed=True,
            offline_strips=True,
            compact_v6=True,
        )
        # Verify it actually encoded version 6 (compact 20B/vert, header[3] is 0/flags)
        magic, pver, mcount, _ = struct.unpack_from("<4s3I", psp1_chunk, 12)
        self.assertEqual(magic, pg.PSP_GU_GEOM_MAGIC)
        self.assertEqual(pver, 6)
        self.assertEqual(mcount, 1)

        # Material list: 1 untextured opaque material
        mat_struct = struct.pack("<I4B2I3f", 0, 255, 255, 255, 255, 0, 0, 1.0, 0.0, 1.0)
        mat = rw_chunk(0x07, rw_chunk(0x01, mat_struct))
        matlist = rw_chunk(0x08, rw_chunk(0x01, struct.pack("<Ii", 1, -1)) + mat)
        geom_struct = struct.pack("<4I", 0x00000018, 1, 3, 1)
        geom_ext = rw_chunk(0x03, psp1_chunk)
        geom = rw_chunk(0x0F, rw_chunk(0x01, geom_struct) + matlist + geom_ext)
        geomlist = rw_chunk(0x1A, rw_chunk(0x01, struct.pack("<I", 1)) + geom)
        atomic = rw_chunk(0x14, rw_chunk(0x01, struct.pack("<4I", 0, 0, 4, 0)))
        clump = rw_chunk(0x10, rw_chunk(0x01, struct.pack("<3I", 1, 0, 0)) + geomlist + atomic)

        meshes = psp_simp_batch._extract_modl_static_meshes(clump, set())
        self.assertIsNotNone(meshes)
        self.assertEqual(len(meshes), 1)
        self.assertEqual(len(meshes[0]["expanded"]), 3 * pg.PSP_GU_VERTEX_SIZE)


if __name__ == "__main__":
    unittest.main()
