"""Tests for PSP1 v4 (16-byte quantized GU_VERTEX_16BIT + GU_TEXTURE_16BIT static geometry)."""

from __future__ import annotations

import math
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


def _pack_v28(u: float, v: float, rgba: tuple[int, int, int, int], xyz: tuple[float, float, float]) -> bytes:
    return struct.pack(pg.PSP_GU_VERTEX_FMT, u, v, rgba[0], rgba[1], rgba[2], rgba[3], 0, 127, 0, 0, xyz[0], xyz[1], xyz[2])


class TestCompactStaticGeometry(unittest.TestCase):
    def test_world_grid_shared_edge_bit_identical(self) -> None:
        # Two adjacent world JSP meshes with different bounding centers sharing an edge.
        shared_a = (41.3712, 2.1384, -18.6291)
        shared_b = (48.9123, 2.1384, -12.0042)
        m1 = b"".join([
            _pack_v28(-2.25, 0.5, (255, 255, 255, 255), shared_a),
            _pack_v28(1.75, -1.25, (200, 180, 160, 255), shared_b),
            _pack_v28(0.0, 2.5, (128, 128, 128, 255), (12.0, 0.0, -40.0)),
        ])
        m2 = b"".join([
            _pack_v28(0.25, 0.75, (255, 255, 255, 255), shared_a),
            _pack_v28(3.5, 4.25, (200, 180, 160, 255), shared_b),
            _pack_v28(2.0, -3.5, (90, 100, 110, 255), (95.0, 6.0, 25.0)),
        ])
        c1 = pg._build_psp_gu_geom_chunk_from_packed([(0, m1)], pg.RW_DEFAULT_VERSION, indexed=True, compact=True, world_grid=True)[12:]
        c2 = pg._build_psp_gu_geom_chunk_from_packed([(0, m2)], pg.RW_DEFAULT_VERSION, indexed=True, compact=True, world_grid=True)[12:]

        # Decode both back to world float coordinates and verify bit-exact shared vertices
        _, u1 = pg.unpack_psp1_mesh_to_v28(c1, 4, 16, 0)
        _, u2 = pg.unpack_psp1_mesh_to_v28(c2, 4, 16, 0)
        for vi, orig in ((0, shared_a), (1, shared_b)):
            xyz1 = struct.unpack_from("<3f", u1, vi * 28 + 16)
            xyz2 = struct.unpack_from("<3f", u2, vi * 28 + 16)
            self.assertEqual(xyz1, xyz2, f"Shared boundary vertex {vi} diverged across adjacent JSP meshes")
            for a, b in zip(xyz1, orig):
                self.assertLessEqual(abs(a - b), 1.0 / 512.0 + 1e-6)

    def test_negative_and_wide_uv_accuracy(self) -> None:
        uvs = [(-17.345, -0.875), (29.999, 47.412), (0.0, 1.0)]
        pts = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]
        raw = b"".join(_pack_v28(u, v, (255, 128, 64, 255), p) for (u, v), p in zip(uvs, pts))
        blob = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, raw)], pg.RW_DEFAULT_VERSION, indexed=True, compact=True, world_grid=False
        )[12:]
        magic, ver, mc, stride = struct.unpack_from("<4s3I", blob, 0)
        self.assertEqual((magic, ver, mc, stride), (b"PSP1", 4, 1, 16))
        _, unp = pg.unpack_psp1_mesh_to_v28(blob, ver, stride, 0)
        for i, (eu, ev) in enumerate(uvs):
            du, dv = struct.unpack_from("<2f", unp, i * 28)
            self.assertLessEqual(abs(du - eu), 0.002)
            self.assertLessEqual(abs(dv - ev), 0.002)

    def test_all_black_prelit_offline_baking(self) -> None:
        cols = [(0, 0, 0, 255), (0, 0, 0, 180)]
        nrms = [(0.0, 1.0, 0.0), (0.0, -1.0, 0.0)]
        baked = pg._bake_all_black_prelit_colors(cols, nrms, 0x38, True, True, False)
        # Normal (0,1,0) -> d=0.82 -> intensity=0.58+0.42*0.82=0.9244 -> lit=236
        self.assertEqual(baked[0], (236, 236, 236, 255))
        # Normal (0,-1,0) -> d=0 -> intensity=0.58 -> lit=148, alpha preserved
        self.assertEqual(baked[1], (148, 148, 148, 180))
        # Non-black prelit is left untouched
        nonblack = [(10, 20, 30, 255)]
        self.assertEqual(pg._bake_all_black_prelit_colors(nonblack, nrms[:1], 0x38, True, True, False), nonblack)

    def test_cpp_validator_and_offline_strip_asan(self) -> None:
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ unavailable")

        # Build a realistic 16-tri grid with offline strips + merged sphere in PSP1 v4
        tris = []
        verts = []
        uvs = []
        cols = []
        nrms = []
        for y in range(4):
            for x in range(4):
                verts.append((float(x) * 2.0 + 10.25, 0.5, float(y) * 2.0 - 5.75))
                uvs.append((x * 0.5 - 1.25, y * 0.5 + 0.25))
                cols.append((255, 240, 220, 255))
                nrms.append((0.0, 1.0, 0.0))
        for y in range(3):
            for x in range(3):
                i0 = y * 4 + x
                i1 = i0 + 1
                i2 = i0 + 4
                i3 = i2 + 1
                tris.append((i0, i2, i1))
                tris.append((i1, i2, i3))

        raw_chunk = pg._build_psp_gu_geom_chunk(
            verts, uvs, cols, nrms, [(0, tris)], pg.RW_DEFAULT_VERSION,
            indexed=True, offline_strips=True, compact=True, world_grid=True,
        )[12:]
        # Also test with merged_sphere attached
        exp = pg.unpack_psp1_mesh_to_v28(raw_chunk, 4, 16, 0)[1]
        sph_chunk = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, exp)], pg.RW_DEFAULT_VERSION, indexed=True, offline_strips=True,
            merged_sphere=(13.25, 0.5, -2.75, 5.0), compact=True, world_grid=True,
        )[12:]

        cpp_src = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include "psp_static_geometry.h"
#include "psp_ordered_strip.h"

static std::vector<uint8_t> load_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> v((size_t)sz);
    if (sz > 0 && fread(v.data(), 1, (size_t)sz, f) != (size_t)sz) v.clear();
    fclose(f);
    return v;
}

int main(int argc, char** argv) {
    if (argc < 3) return 10;
    auto b1 = load_file(argv[1]);
    auto b2 = load_file(argv[2]);
    // Allocate 16B aligned copies
    auto check_aligned = [](const std::vector<uint8_t>& src, bool expect_sphere) -> int {
        void* mem = nullptr;
        if (posix_memalign(&mem, 16, src.size()) != 0 || !mem) return 11;
        memcpy(mem, src.data(), src.size());
        bool ok = psp_gu_geometry_valid(mem, (uint32_t)src.size());
        if (!ok) { free(mem); return 12; }
        const PspGuGeomData* g = (const PspGuGeomData*)mem;
        if (!psp_gu_is_compact(g) || !psp_gu_is_supported_geom(g)) { free(mem); return 13; }
        const PspGuMeshEntry* e = (const PspGuMeshEntry*)(g + 1);
        PspStaticVertices sv(mem, e[0], 0);
        if (!sv.is_compact() || !sv.quant || !sv.indices) { free(mem); return 14; }
        PspOrderedStripMesh sm;
        if (!psp_gu_offline_strip_mesh(mem, e[0], sm)) { free(mem); return 15; }
        const uint16_t* elems = nullptr;
        unsigned len = 0;
        if (!psp_ordered_strip_range(&sm, 0, e[0].vertex_count, elems, len) || len >= e[0].vertex_count) {
            free(mem); return 16;
        }
        float sph[4] = {0, 0, 0, 0};
        bool has_s = psp_gu_mesh_sphere(mem, e[0], sph);
        if (has_s != expect_sphere) { free(mem); return 17; }
        if (expect_sphere && fabsf(sph[3] - 5.0f) > 1e-4f) { free(mem); return 18; }

        // Corrupt quant pos_scale -> must fail validation
        PspGuQuant16* q = (PspGuQuant16*)((uint8_t*)mem + 16 + g->mesh_count * 16);
        q[0].pos_scale = 0.0f;
        if (psp_gu_geometry_valid(mem, (uint32_t)src.size())) { free(mem); return 19; }
        q[0].pos_scale = 128.0f;
        // Corrupt vertex_stride -> must fail validation
        ((PspGuGeomData*)mem)->vertex_stride = 28;
        if (psp_gu_geometry_valid(mem, (uint32_t)src.size())) { free(mem); return 20; }
        free(mem);
        return 0;
    };
    int r1 = check_aligned(b1, false);
    if (r1) return r1;
    int r2 = check_aligned(b2, true);
    if (r2) return r2 + 100;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            f1 = tdp / "m1.bin"
            f2 = tdp / "m2.bin"
            f1.write_bytes(raw_chunk)
            f2.write_bytes(sph_chunk)
            src = tdp / "test_v4.cpp"
            exe = tdp / "test_v4"
            src.write_text(cpp_src, encoding="utf-8")
            cmd = [
                compiler, "-std=c++11", "-O2", "-Wall", "-Wextra",
                "-fsanitize=address,undefined",
                f"-I{ROOT / 'src' / 'port' / 'include'}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe), str(f1), str(f2)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"ASan binary failed (rc={run.returncode}):\n{run.stderr}")

    def test_static_24b_v5_exact_and_asan(self) -> None:
        # Build a 4x4 grid as PSP1 v5 (24-byte float32 without normals) + offline strips + sphere
        verts = []
        uvs = []
        cols = []
        nrms = []
        tris = []
        for y in range(4):
            for x in range(4):
                verts.append((float(x) * 2.123456 - 312.75, 0.375, float(y) * 2.654321 + 199.125))
                uvs.append((x * 0.333333 - 4.125, y * 0.777777 + 2.5))
                cols.append((255, 220, 180, 255))
                nrms.append((0.0, 1.0, 0.0))
        for y in range(3):
            for x in range(3):
                i0 = y * 4 + x
                i1 = i0 + 1
                i2 = i0 + 4
                i3 = i2 + 1
                tris.append((i0, i2, i1))
                tris.append((i1, i2, i3))

        v5_chunk = pg._build_psp_gu_geom_chunk(
            verts, uvs, cols, nrms, [(0, tris)], pg.RW_DEFAULT_VERSION,
            indexed=True, offline_strips=True, static_24b=True,
        )[12:]
        magic, ver, mc, stride = struct.unpack_from("<4s3I", v5_chunk, 0)
        self.assertEqual((magic, ver, mc, stride), (b"PSP1", 5, 1, 24))

        # Round-trip unpack must preserve bit-exact float32 UV/XYZ (zero quantization error!)
        mat_idx, exp = pg.unpack_psp1_mesh_to_v28(v5_chunk, ver, stride, 0)
        self.assertEqual(mat_idx, 0)
        self.assertEqual(len(exp), len(tris) * 3 * 28)
        for ti, (a, b, c) in enumerate(tris):
            for k, vi in enumerate((a, b, c)):
                u, v, r, g, bl, al, _nx, _ny, _nz, _p, x, y, z = struct.unpack_from(
                    pg.PSP_GU_VERTEX_FMT, exp, (ti * 3 + k) * 28
                )
                self.assertEqual(struct.pack("<f", u), struct.pack("<f", uvs[vi][0]))
                self.assertEqual(struct.pack("<f", v), struct.pack("<f", uvs[vi][1]))
                self.assertEqual(struct.pack("<f", x), struct.pack("<f", verts[vi][0]))
                self.assertEqual(struct.pack("<f", y), struct.pack("<f", verts[vi][1]))
                self.assertEqual(struct.pack("<f", z), struct.pack("<f", verts[vi][2]))
                self.assertEqual((r, g, bl, al), cols[vi])

        v5_sph = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, exp)], pg.RW_DEFAULT_VERSION, indexed=True, offline_strips=True,
            merged_sphere=(-309.5, 0.375, 203.0, 9.0), static_24b=True,
        )[12:]

        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ unavailable")

        cpp_src = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include "psp_static_geometry.h"
#include "psp_ordered_strip.h"
#include "psp_inline_clip.h"

static std::vector<uint8_t> load_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> v((size_t)sz);
    if (sz > 0 && fread(v.data(), 1, (size_t)sz, f) != (size_t)sz) v.clear();
    fclose(f);
    return v;
}

int main(int argc, char** argv) {
    if (argc < 3) return 10;
    static_assert(sizeof(PspGuVertex24) == sizeof(BfVertex), "PspGuVertex24 must match BfVertex");
    auto b1 = load_file(argv[1]);
    auto b2 = load_file(argv[2]);
    auto check_v5 = [](const std::vector<uint8_t>& src, bool expect_sphere) -> int {
        void* mem = nullptr;
        if (posix_memalign(&mem, 16, src.size()) != 0 || !mem) return 11;
        memcpy(mem, src.data(), src.size());
        if (!psp_gu_geometry_valid(mem, (uint32_t)src.size())) { free(mem); return 12; }
        const PspGuGeomData* g = (const PspGuGeomData*)mem;
        if (!psp_gu_is_v24(g) || !psp_gu_is_float_geom(g) || !psp_gu_is_supported_geom(g) || psp_gu_is_compact(g)) {
            free(mem); return 13;
        }
        const PspGuMeshEntry* e = (const PspGuMeshEntry*)(g + 1);
        PspStaticVertices sv(mem, e[0], 0);
        if (!sv.is_v24() || sv.is_compact() || !sv.indices) { free(mem); return 14; }
        PspOrderedStripMesh sm;
        if (!psp_gu_offline_strip_mesh(mem, e[0], sm)) { free(mem); return 15; }
        const uint16_t* elems = nullptr;
        unsigned len = 0;
        if (!psp_ordered_strip_range(&sm, 0, e[0].vertex_count, elems, len) || len >= e[0].vertex_count) {
            free(mem); return 16;
        }
        BfVertex bf;
        const PspGuVertex24& v0 = sv.v24(0);
        psp_copy_psp1_to_bf(v0, bf);
        if (bf.u != v0.u || bf.v != v0.v || bf.x != v0.x || bf.y != v0.y || bf.z != v0.z) {
            free(mem); return 17;
        }
        // Clip a v24 triangle against a bisecting plane
        BfPlane planes[6] = {};
        planes[0] = { 1.0f, 0.0f, 0.0f, 311.5f };
        BfVertex out[12];
        uint32_t clipped = 0;
        size_t emitted = psp_clip_psp1_tri_masked_to_bf(planes, 1u, sv.v24(0), sv.v24(1), sv.v24(2), out, 12, clipped);
        if (emitted < 3u || clipped != 1u) { free(mem); return 18; }
        float sph[4] = {0, 0, 0, 0};
        if (psp_gu_mesh_sphere(mem, e[0], sph) != expect_sphere) { free(mem); return 19; }
        if (expect_sphere && fabsf(sph[3] - 9.0f) > 1e-4f) { free(mem); return 20; }
        // Corrupt stride must fail validation
        ((PspGuGeomData*)mem)->vertex_stride = 28;
        if (psp_gu_geometry_valid(mem, (uint32_t)src.size())) { free(mem); return 21; }
        free(mem);
        return 0;
    };
    int r1 = check_v5(b1, false);
    if (r1) return r1;
    int r2 = check_v5(b2, true);
    if (r2) return r2 + 100;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            f1 = tdp / "v5_1.bin"
            f2 = tdp / "v5_2.bin"
            f1.write_bytes(v5_chunk)
            f2.write_bytes(v5_sph)
            src = tdp / "test_v5.cpp"
            exe = tdp / "test_v5"
            src.write_text(cpp_src, encoding="utf-8")
            cmd = [
                compiler, "-std=c++11", "-O2", "-Wall", "-Wextra",
                "-fsanitize=address,undefined",
                f"-I{ROOT / 'src' / 'port' / 'include'}",
                f"-I{ROOT / 'src' / 'core'}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe), str(f1), str(f2)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"ASan binary failed (rc={run.returncode}):\n{run.stderr}")

    def test_static_24b_v5_non_indexed_linear_modl_and_asan(self) -> None:
        # MODL props with static_24b=True and indexed=False MUST stay linear (flags==0, no GU_INDEX_16BIT),
        # because PSP GE lacks a post-transform vertex cache and indexed triangle lists without strips stall DDR.
        verts = [(0.0, 0.0, 0.0), (1.5, 0.0, 0.0), (0.0, 2.0, 0.0), (1.5, 2.0, 0.0)]
        uvs = [(0.0, 0.0), (1.0, 0.0), (0.0, 1.0), (1.0, 1.0)]
        cols = [(255, 255, 255, 255), (200, 210, 220, 255), (180, 190, 200, 255), (160, 170, 180, 255)]
        nrms = [(0.0, 0.0, 1.0)] * 4
        tris = [(0, 1, 2), (1, 3, 2)]

        v5_linear = pg._build_psp_gu_geom_chunk(
            verts, uvs, cols, nrms, [(0, tris)], pg.RW_DEFAULT_VERSION,
            indexed=False, offline_strips=False, static_24b=True,
        )[12:]
        magic, ver, mc, stride = struct.unpack_from("<4s3I", v5_linear, 0)
        self.assertEqual((magic, ver, mc, stride), (b"PSP1", 5, 1, 24))
        mat_idx, vcnt, voff, flags = struct.unpack_from("<4I", v5_linear, 16)
        self.assertEqual(mat_idx, 0)
        self.assertEqual(vcnt, 6)
        self.assertEqual(flags, 0, "Non-indexed MODL PSP1 v5 must emit flags=0 (linear, no GU_INDEX_16BIT)")
        self.assertEqual(len(v5_linear), voff + vcnt * 24)

        # Packed path must also preserve linear non-indexed layout when indexed=False
        _, exp = pg.unpack_psp1_mesh_to_v28(v5_linear, ver, stride, 0)
        self.assertEqual(len(exp), 6 * 28)
        v5_linear2 = pg._build_psp_gu_geom_chunk_from_packed(
            [(0, exp)], pg.RW_DEFAULT_VERSION, indexed=False, offline_strips=False, static_24b=True,
        )[12:]
        self.assertEqual(v5_linear2, v5_linear)

        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ unavailable")

        cpp_src = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "psp_static_geometry.h"

int main(int argc, char** argv) {
    if (argc < 2) return 10;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 11;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> src((size_t)sz);
    if (sz <= 0 || fread(src.data(), 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return 12; }
    fclose(f);
    void* mem = nullptr;
    if (posix_memalign(&mem, 16, src.size()) != 0 || !mem) return 13;
    memcpy(mem, src.data(), src.size());
    if (!psp_gu_geometry_valid(mem, (uint32_t)src.size())) { free(mem); return 14; }
    const PspGuGeomData* g = (const PspGuGeomData*)mem;
    const PspGuMeshEntry* e = (const PspGuMeshEntry*)(g + 1);
    if (!psp_gu_is_v24(g) || e[0].flags != 0u) { free(mem); return 15; }
    PspStaticVertices sv(mem, e[0], 0);
    if (!sv.is_v24() || sv.indices != nullptr) { free(mem); return 16; }
    if (sv.v24(1).x != 1.5f || sv.v24(4).y != 2.0f) { free(mem); return 17; }
    free(mem);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            f1 = tdp / "v5_lin.bin"
            f1.write_bytes(v5_linear)
            src = tdp / "test_v5_lin.cpp"
            exe = tdp / "test_v5_lin"
            src.write_text(cpp_src, encoding="utf-8")
            cmd = [
                compiler, "-std=c++11", "-O2", "-Wall", "-Wextra",
                "-fsanitize=address,undefined",
                f"-I{ROOT / 'src' / 'port' / 'include'}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe), str(f1)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"ASan binary failed (rc={run.returncode}):\n{run.stderr}")


if __name__ == "__main__":
    unittest.main()
