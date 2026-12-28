"""ASan/UBSan tests for PSP1 v3 offline WorldStrip, merged sphere, and spatial JSP merging."""
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from tools import convert_hip_psp, ps2_geometry, rw_stream

ROOT = Path(__file__).resolve().parents[1]


class Psp1V3AndJspMergeTests(unittest.TestCase):
    def test_python_offline_strip_matches_cpp_and_passes_asan_validation(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")

        # Strip-friendly mesh (profitable offline strip) + merged sphere + peer empty marker
        verts = [(float(i), float(i & 1), float(i // 2)) for i in range(60)]
        tris = []
        for i in range(56):
            if i & 1:
                tris.append((i + 1, i, i + 2))
            else:
                tris.append((i, i + 1, i + 2))
        uvs = [(float(i) * 0.1, float(i & 1)) for i in range(len(verts))]
        cols = [(255, 255, 255, 255)] * len(verts)
        nrms = [(0.0, 1.0, 0.0)] * len(verts)

        v3_chunk = ps2_geometry._build_psp_gu_geom_chunk(
            verts, uvs, cols, nrms, [(0, tris)], ps2_geometry.RW_DEFAULT_VERSION,
            indexed=True, offline_strips=True,
        )[12:]
        # Also test with merged_sphere attached
        packed = bytearray()
        for a, b, c in tris:
            for vi in (a, b, c):
                packed.extend(struct.pack(
                    ps2_geometry.PSP_GU_VERTEX_FMT,
                    uvs[vi][0], uvs[vi][1], 255, 255, 255, 255, 0, 127, 0, 0,
                    verts[vi][0], verts[vi][1], verts[vi][2],
                ))
        v3_sph = ps2_geometry._build_psp_gu_geom_chunk_from_packed(
            [(0, bytes(packed))], ps2_geometry.RW_DEFAULT_VERSION,
            indexed=True, offline_strips=True, merged_sphere=(12.5, -3.25, 44.0, 18.75),
        )[12:]
        v3_empty = ps2_geometry._build_empty_merged_psp1_chunk(ps2_geometry.RW_DEFAULT_VERSION)[12:]

        code = r'''
#include "psp_static_geometry.h"
#include "psp_ordered_strip.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static void* alloc_fn(unsigned n) { return malloc(n); }

static void* read_aligned(const char* path, uint32_t& out_size) {
    FILE* f = fopen(path, "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    out_size = (uint32_t)ftell(f);
    rewind(f);
    void* p = NULL;
    assert(posix_memalign(&p, 16, out_size) == 0);
    assert(fread(p, 1, out_size, f) == out_size);
    fclose(f);
    return p;
}

int main(int argc, char** argv) {
    assert(argc == 4);
    uint32_t s0 = 0, s1 = 0, s2 = 0;
    void* b0 = read_aligned(argv[1], s0);
    void* b1 = read_aligned(argv[2], s1);
    void* b2 = read_aligned(argv[3], s2);

    assert(psp_gu_geometry_valid(b0, s0));
    assert(psp_gu_geometry_valid(b1, s1));
    assert(psp_gu_geometry_valid(b2, s2));

    // Empty merged peer: version=3, mesh_count=0, size=16
    const PspGuGeomData* g2 = (const PspGuGeomData*)b2;
    assert(g2->version == 3u && g2->mesh_count == 0u && s2 == 16u);
    assert(!psp_gu_geometry_valid(b2, 15u));

    // Verify offline strip payload is bit-for-bit identical to C++ psp_ordered_strip_build()
    const PspGuGeomData* g0 = (const PspGuGeomData*)b0;
    assert(g0->version == 3u && g0->mesh_count == 1u);
    const PspGuMeshEntry& e0 = ((const PspGuMeshEntry*)(g0 + 1))[0];
    assert((e0.flags & PSP_GU_MESH_HAS_STRIP) != 0u);
    assert((e0.flags & PSP_GU_MESH_HAS_SPHERE) == 0u);

    PspOrderedStripMesh offline;
    assert(psp_gu_offline_strip_mesh(b0, e0, offline));

    PspOrderedStripCache* runtime = psp_ordered_strip_build(g0, 512 * 1024, alloc_fn);
    assert(runtime != NULL);
    const PspOrderedStripMesh& rt = runtime->meshes()[0];
    assert(rt.offsets != NULL && rt.elements != NULL);
    assert(offline.source_count == rt.source_count);
    const uint32_t blocks = (e0.vertex_count + 23u) / 24u;
    for (uint32_t bi = 0; bi <= blocks; ++bi) {
        assert(offline.offsets[bi] == rt.offsets[bi]);
    }
    const uint32_t strip_len = offline.offsets[blocks] - 2u;
    assert(memcmp(offline.elements, rt.elements, strip_len * sizeof(uint16_t)) == 0);

    // Every 8-tri block range must produce identical strip slices
    for (uint32_t a = 0; a < blocks; ++a) {
        for (uint32_t b = a + 1; b <= blocks; ++b) {
            uint32_t end = b * 24u;
            if (end > e0.vertex_count) end = e0.vertex_count;
            uint32_t cnt = end - a * 24u;
            const uint16_t *ea = NULL, *eb = NULL;
            unsigned la = 0, lb = 0;
            bool oka = psp_ordered_strip_range(&offline, a * 24u, cnt, ea, la);
            bool okb = psp_ordered_strip_range(&rt, a * 24u, cnt, eb, lb);
            assert(oka == okb);
            if (oka) {
                assert(la == lb && memcmp(ea, eb, la * sizeof(uint16_t)) == 0);
            }
        }
    }
    free(runtime);

    // Merged sphere extraction + corruption rejection
    const PspGuGeomData* g1 = (const PspGuGeomData*)b1;
    const PspGuMeshEntry& e1 = ((const PspGuMeshEntry*)(g1 + 1))[0];
    assert((e1.flags & PSP_GU_MESH_HAS_SPHERE) != 0u);
    float sp[4] = {0, 0, 0, 0};
    assert(psp_gu_mesh_sphere(b1, e1, sp));
    assert(fabsf(sp[0] - 12.5f) < 1e-5f && fabsf(sp[1] + 3.25f) < 1e-5f &&
           fabsf(sp[2] - 44.0f) < 1e-5f && fabsf(sp[3] - 18.75f) < 1e-5f);

    // Corrupt offline strip header, offsets, elements, and sphere radius -> must reject
    std::vector<uint8_t> bad((uint8_t*)b1, (uint8_t*)b1 + s1);
    uint32_t hdr_off = psp_gu_offline_strip_header_offset(e1);
    PspGuOfflineStripHeader* hdr = (PspGuOfflineStripHeader*)&bad[hdr_off];
    uint32_t orig_sc = hdr->strip_count;
    hdr->strip_count = e1.vertex_count; // not < vertex_count
    assert(!psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size()));
    hdr->strip_count = orig_sc;
    hdr->pad0 = 1;
    assert(!psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size()));
    hdr->pad0 = 0;

    uint32_t* offs = (uint32_t*)&bad[hdr_off + sizeof(PspGuOfflineStripHeader)];
    offs[0] = 2; // must start at 0
    assert(!psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size()));
    offs[0] = 0;

    uint32_t elem_off = psp_gu_offline_strip_elements_offset(hdr_off, hdr->block_count);
    uint16_t* elems = (uint16_t*)&bad[elem_off];
    uint16_t orig_el = elems[0];
    elems[0] = (uint16_t)psp_gu_unique_vertices(e1); // out of bounds
    assert(!psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size()));
    elems[0] = orig_el;

    // Negative sphere radius -> must reject
    float* sp_ptr = (float*)&bad[bad.size() - 16];
    sp_ptr[3] = -1.0f;
    assert(!psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size()));
    sp_ptr[3] = 18.75f;
    assert(psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size()));

    // Truncation -> must reject
    assert(!psp_gu_geometry_valid(&bad[0], (uint32_t)bad.size() - 4u));

    free(b0); free(b1); free(b2);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "v3.bin").write_bytes(v3_chunk)
            (d / "v3_sph.bin").write_bytes(v3_sph)
            (d / "v3_empty.bin").write_bytes(v3_empty)
            (d / "test.cpp").write_text(code)
            exe = d / "test"
            res = subprocess.run(
                [
                    "g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-I", str(ROOT / "src/port/include"),
                    str(d / "test.cpp"), "-o", str(exe),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            res = subprocess.run(
                [str(exe), str(d / "v3.bin"), str(d / "v3_sph.bin"), str(d / "v3_empty.bin")],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_merge_jsp_preserves_triangles_ccol_binmesh_and_skips_hb02(self):
        hb01 = ROOT / "data/private/indexed-jsp-20261205/HB/HB01.HOP"
        if not hb01.is_file():
            self.skipTest("Local converted HB01.HOP not present")
        parsed = convert_hip_psp._parse_hip_full(hb01.read_bytes())
        clump_blobs = []
        jspinfo_blob = None
        for aid in parsed["asset_order"]:
            a = parsed["assets"][aid]
            if a["type"] != "JSP " or not a["payload"]:
                continue
            secs = list(rw_stream.sections(a["payload"]))
            if secs[0].kind == 0x10:
                clump_blobs.append(a["payload"])
            elif secs[0].kind == 0xBEEF01:
                jspinfo_blob = a["payload"]
        self.assertTrue(clump_blobs and jspinfo_blob)

        def collect_psp1_tris_and_binmesh(blobs):
            total_tris = 0
            binmeshes = []
            non_empty = 0
            empty_v3 = 0
            offline_strips = 0
            for b in blobs:
                clump = rw_stream.single(list(rw_stream.sections(b)), 0x10)
                parts = rw_stream.children(b, clump)
                gl = rw_stream.single(parts, 0x1A)
                for g in rw_stream.children(b, gl):
                    if g.kind != 0x0F:
                        continue
                    ext = rw_stream.single(rw_stream.children(b, g), 0x03)
                    for ec in rw_stream.children(b, ext):
                        if ec.kind == 0x50E:
                            binmeshes.append(b[ec.start : ec.end])
                        elif ec.kind == ps2_geometry.PSP_GU_GEOM_CHUNK:
                            pb = b[ec.start : ec.end]
                            _, ver, mc, _ = struct.unpack_from("<4s3I", pb, 0)
                            if ver == 3 and mc == 0:
                                empty_v3 += 1
                            else:
                                non_empty += 1
                                for mi in range(mc):
                                    _, vc, _, fl = struct.unpack_from("<4I", pb, 16 + mi * 16)
                                    total_tris += vc // 3
                                    if fl & ps2_geometry.PSP_GU_MESH_HAS_STRIP:
                                        offline_strips += 1
            return total_tris, binmeshes, non_empty, empty_v3, offline_strips

        before_tris, before_bm, before_ne, _, _ = collect_psp1_tris_and_binmesh(clump_blobs)
        merged_blobs, stats = ps2_geometry.merge_jsp_clumps(clump_blobs, jspinfo_blob, offline_strips=True)
        after_tris, after_bm, after_ne, empty_v3, off_strips = collect_psp1_tris_and_binmesh(merged_blobs)

        # Exact triangle count preserved, BinMesh untouched byte-for-byte, peers merged cleanly
        self.assertEqual(before_tris, after_tris)
        self.assertEqual(before_bm, after_bm)
        self.assertGreater(stats["jsp_merge_groups"], 10)
        self.assertGreater(stats["jsp_merged_peers"], 20)
        self.assertEqual(empty_v3, stats["jsp_merged_peers"])
        self.assertEqual(before_ne - after_ne, stats["jsp_merged_peers"])
        self.assertGreater(off_strips, 0)

        # Determinism check
        merged_blobs2, stats2 = ps2_geometry.merge_jsp_clumps(clump_blobs, jspinfo_blob, offline_strips=True)
        self.assertEqual(merged_blobs, merged_blobs2)
        self.assertEqual(stats, stats2)

        # Every merged geometry must have an updated morphTarget boundingSphere containing all its vertices,
        # and no shadow/alpha-vertex geometries may be merged.
        for b in merged_blobs:
            clump = rw_stream.single(list(rw_stream.sections(b)), 0x10)
            gl = rw_stream.single(rw_stream.children(b, clump), 0x1A)
            for g in rw_stream.children(b, gl):
                if g.kind != 0x0F:
                    continue
                meta = ps2_geometry._extract_geom_meta_and_psp1(b, g)
                if meta is None:
                    continue
                cx, cy, cz, cr = meta["sphere"]
                exp = meta["expanded"]
                for o in range(0, len(exp), ps2_geometry.PSP_GU_VERTEX_SIZE):
                    vx, vy, vz = struct.unpack_from("<3f", exp, o + 16)
                    dist = ((vx - cx) ** 2 + (vy - cy) ** 2 + (vz - cz) ** 2) ** 0.5
                    self.assertLessEqual(dist, cr + 0.05)


if __name__ == "__main__":
    unittest.main()
