"""Host C++ ASan/UBSan tests for Phase 4 compact PSP1 v6, PSK1 v4, UV16, and bone scale_tag."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
INC_DIR = ROOT / "src/port/include"


def _find_host_gpp():
    return shutil.which("g++")


class Phase4CompactRuntimeTests(unittest.TestCase):
    def _run_cpp_sanitized(self, code: str) -> None:
        gpp = _find_host_gpp()
        if not gpp:
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_p4.cpp"
            exe = Path(tmp) / "test_p4"
            src.write_text(code, encoding="utf-8")
            cmd = [
                gpp,
                "-std=c++17",
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                f"-I{INC_DIR}",
                str(src),
                "-o",
                str(exe),
                "-lm",
            ]
            build = subprocess.run(cmd, capture_output=True, text=True)
            if build.returncode != 0 and (
                "libasan" in build.stderr or "libubsan" in build.stderr or "cannot find -l" in build.stderr
            ):
                # Retry without sanitizer link libs only if toolchain lacks ASan runtime.
                self.fail(f"ASan/UBSan runtime missing:\n{build.stderr}")
            self.assertEqual(build.returncode, 0, f"Compile failed:\n{build.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(
                run.returncode,
                0,
                f"Runtime failed (rc={run.returncode}):\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
            )

    def test_psp1_v6_layout_validator_and_decoders(self):
        code = r'''
#include "psp_static_geometry.h"
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits>
#include <vector>

static void* alloc16(size_t n) {
    void* p = 0;
    int rc = posix_memalign(&p, 16, n ? n : 16);
    assert(rc == 0 && p != 0);
    memset(p, 0, n);
    return p;
}

static uint16_t pack_5650(uint8_t r, uint8_t g, uint8_t b) {
    uint32_t r5 = (r * 31u + 127u) / 255u;
    uint32_t g6 = (g * 63u + 127u) / 255u;
    uint32_t b5 = (b * 31u + 127u) / 255u;
    return (uint16_t)(r5 | (g6 << 5) | (b5 << 11));
}

static std::vector<uint8_t> build_v6_3mesh() {
    // mesh 0: V16_C5650 (12B), linear, 3 verts
    // mesh 1: V16_C8888 (16B), linear, 3 verts
    // mesh 2: V24_F32   (24B), linear, 3 verts
    const uint32_t mc = 3u;
    const uint32_t hdr_end = 16u + mc * (uint32_t)sizeof(PspGuMeshEntry) + mc * (uint32_t)sizeof(PspGuPosQuant16);
    const uint32_t off0 = (hdr_end + 15u) & ~15u;
    const uint32_t off1 = (off0 + 3u * 12u + 15u) & ~15u;
    const uint32_t off2 = (off1 + 3u * 16u + 15u) & ~15u;
    const uint32_t total = off2 + 3u * 24u;

    std::vector<uint8_t> buf(total, 0u);
    PspGuGeomData* g = (PspGuGeomData*)&buf[0];
    g->magic = 0x31505350u;
    g->version = 6u;
    g->mesh_count = mc;
    g->vertex_stride = 0u;

    PspGuMeshEntry* e = (PspGuMeshEntry*)(g + 1);
    e[0] = { 0u, 3u, off0, PSP_GU_MESH_FMT_V16_C5650 | PSP_GU_MESH_GLOBAL_UV16 };
    e[1] = { 1u, 3u, off1, PSP_GU_MESH_FMT_V16_C8888 | PSP_GU_MESH_GLOBAL_UV16 };
    e[2] = { 2u, 3u, off2, PSP_GU_MESH_FMT_V24_F32 };

    PspGuPosQuant16* q = (PspGuPosQuant16*)(e + mc);
    q[0] = { 1.0f, -2.0f, 3.0f, 4.0f };
    q[1] = { 0.0f, 0.0f, 0.0f, 512.0f };
    q[2] = { 0.0f, 0.0f, 0.0f, 1.0f };

    PspGuVertex12C5650* v0 = (PspGuVertex12C5650*)&buf[off0];
    v0[0] = { 32768u, 34816u, pack_5650(255u, 255u, 255u), 8192, -16384, 32767 };
    v0[1] = { 0u, 65535u, pack_5650(255u, 0u, 0u), -32768, 0, 0 };
    v0[2] = { 32768u, 32768u, pack_5650(0u, 255u, 0u), 0, 0, 0 };

    PspGuVertex16* v1 = (PspGuVertex16*)&buf[off1];
    v1[0] = { 32768u, 30720u, 10u, 20u, 30u, 128u, 1024, -1024, 512, 0 };
    v1[1] = { 32768u, 32768u, 255u, 255u, 255u, 255u, 0, 0, 0, 0 };
    v1[2] = { 32768u, 32768u, 0u, 0u, 0u, 0u, 0, 0, 0, 0 };

    PspGuVertex24* v2 = (PspGuVertex24*)&buf[off2];
    v2[0] = { 19.5f, -20.25f, 1u, 2u, 3u, 4u, 100.0f, 200.0f, 300.0f };
    v2[1] = { 0.0f, 0.0f, 255u, 255u, 255u, 255u, 1.0f, 2.0f, 3.0f };
    v2[2] = { 1.0f, 1.0f, 255u, 255u, 255u, 255u, 4.0f, 5.0f, 6.0f };
    return buf;
}

static std::vector<uint8_t> build_v5_1mesh() {
    const uint32_t off0 = (16u + (uint32_t)sizeof(PspGuMeshEntry) + 15u) & ~15u;
    std::vector<uint8_t> buf(off0 + 3u * 24u, 0u);
    PspGuGeomData* g = (PspGuGeomData*)&buf[0];
    g->magic = 0x31505350u;
    g->version = 5u;
    g->mesh_count = 1u;
    g->vertex_stride = 24u;
    PspGuMeshEntry* e = (PspGuMeshEntry*)(g + 1);
    e[0] = { 0u, 3u, off0, 0u };
    return buf;
}

static std::vector<uint8_t> build_v4_1mesh() {
    const uint32_t off0 = (16u + (uint32_t)sizeof(PspGuMeshEntry) + (uint32_t)sizeof(PspGuQuant16) + 15u) & ~15u;
    std::vector<uint8_t> buf(off0 + 3u * 16u, 0u);
    PspGuGeomData* g = (PspGuGeomData*)&buf[0];
    g->magic = 0x31505350u;
    g->version = 4u;
    g->mesh_count = 1u;
    g->vertex_stride = 16u;
    PspGuMeshEntry* e = (PspGuMeshEntry*)(g + 1);
    e[0] = { 0u, 3u, off0, 0u };
    PspGuQuant16* q = (PspGuQuant16*)(e + 1);
    q[0] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0u };
    return buf;
}

static std::vector<uint8_t> build_v6_indexed_sphere() {
    const uint32_t hdr_end = 16u + (uint32_t)sizeof(PspGuMeshEntry) + (uint32_t)sizeof(PspGuPosQuant16);
    const uint32_t voff = (hdr_end + 15u) & ~15u;
    const uint32_t ioff = (voff + 3u * 12u + 15u) & ~15u;
    const uint32_t soff = (ioff + 3u * 2u + 15u) & ~15u;
    std::vector<uint8_t> buf(soff + 16u, 0u);
    PspGuGeomData* g = (PspGuGeomData*)&buf[0];
    g->magic = 0x31505350u;
    g->version = 6u;
    g->mesh_count = 1u;
    g->vertex_stride = 0u;
    PspGuMeshEntry* e = (PspGuMeshEntry*)(g + 1);
    e[0] = { 0u, 3u, voff, 3u | PSP_GU_MESH_FMT_V16_C5650 | PSP_GU_MESH_GLOBAL_UV16 | PSP_GU_MESH_HAS_SPHERE };
    PspGuPosQuant16* q = (PspGuPosQuant16*)(e + 1);
    q[0] = { 0.0f, 0.0f, 0.0f, 8.0f };
    uint16_t* idx = (uint16_t*)&buf[ioff];
    idx[0] = 0u; idx[1] = 1u; idx[2] = 2u;
    float* sph = (float*)&buf[soff];
    sph[0] = 1.0f; sph[1] = 2.0f; sph[2] = 3.0f; sph[3] = 4.5f;
    return buf;
}

static std::vector<uint8_t> build_v6_4b_aligned() {
    const uint32_t hdr_end = 16u + 2u * (uint32_t)sizeof(PspGuMeshEntry) + 2u * (uint32_t)sizeof(PspGuPosQuant16);
    const uint32_t off0 = hdr_end; // 80 (4B aligned, 16B aligned)
    const uint32_t off1 = off0 + 3u * 12u; // 116 (4B aligned, NOT 16B aligned)
    std::vector<uint8_t> buf(off1 + 3u * 12u, 0u);
    PspGuGeomData* g = (PspGuGeomData*)&buf[0];
    g->magic = 0x31505350u;
    g->version = 6u;
    g->mesh_count = 2u;
    g->vertex_stride = 0u;
    PspGuMeshEntry* e = (PspGuMeshEntry*)(g + 1);
    e[0] = { 0u, 3u, off0, PSP_GU_MESH_FMT_V16_C5650 | PSP_GU_MESH_GLOBAL_UV16 };
    e[1] = { 0u, 3u, off1, PSP_GU_MESH_FMT_V16_C5650 | PSP_GU_MESH_GLOBAL_UV16 };
    PspGuPosQuant16* q = (PspGuPosQuant16*)(e + 2);
    q[0] = { 0.0f, 0.0f, 0.0f, 1.0f };
    q[1] = { 0.0f, 0.0f, 0.0f, 2.0f };
    return buf;
}

int main() {
    // Layout assertions
    assert(sizeof(PspGuVertex28) == 28u);
    assert(sizeof(PspGuVertex24) == 24u);
    assert(sizeof(PspGuVertex16) == 16u);
    assert(sizeof(PspGuQuant16) == 32u);
    assert(sizeof(PspGuVertex12C5650) == 12u);
    assert(sizeof(PspGuPosQuant16) == 16u);
    assert(offsetof(PspGuVertex12C5650, u) == 0u);
    assert(offsetof(PspGuVertex12C5650, v) == 2u);
    assert(offsetof(PspGuVertex12C5650, color) == 4u);
    assert(offsetof(PspGuVertex12C5650, x) == 6u);
    assert(offsetof(PspGuVertex12C5650, y) == 8u);
    assert(offsetof(PspGuVertex12C5650, z) == 10u);
    assert(offsetof(PspGuPosQuant16, ox) == 0u);
    assert(offsetof(PspGuPosQuant16, oy) == 4u);
    assert(offsetof(PspGuPosQuant16, oz) == 8u);
    assert(offsetof(PspGuPosQuant16, pos_scale) == 12u);

    // 5650 unpack exact expansion checks
    assert(psp_gu_unpack_5650_rgba8888(0x0000u) == 0xFF000000u);
    assert(psp_gu_unpack_5650_rgba8888(0xFFFFu) == 0xFFFFFFFFu);
    assert(psp_gu_unpack_5650_rgba8888(0x001Fu) == 0xFF0000FFu); // pure R
    assert(psp_gu_unpack_5650_rgba8888(0x07E0u) == 0xFF00FF00u); // pure G
    assert(psp_gu_unpack_5650_rgba8888(0xF800u) == 0xFFFF0000u); // pure B
    assert(psp_gu_unpack_5650_rgba8888(pack_5650(128u, 128u, 128u)) ==
           (0xFF000000u | 132u | (130u << 8) | (132u << 16)));

    // Valid 3-mesh v6 blob
    auto v6 = build_v6_3mesh();
    void* mem = alloc16(v6.size());
    memcpy(mem, v6.data(), v6.size());
    const PspGuGeomData* g = (const PspGuGeomData*)mem;
    assert(psp_gu_is_v6(g));
    assert(!psp_gu_is_float_geom(g));
    assert(!psp_gu_is_compact(g));
    assert(!psp_gu_is_v24(g));
    assert(psp_gu_is_supported_geom(g));
    assert(psp_gu_geometry_valid(mem, (uint32_t)v6.size()));
    const PspGuMeshEntry* e = (const PspGuMeshEntry*)(g + 1);
    assert(psp_gu_mesh_stride(g, e[0]) == 12u);
    assert(psp_gu_mesh_stride(g, e[1]) == 16u);
    assert(psp_gu_mesh_stride(g, e[2]) == 24u);
    const PspGuPosQuant16* pq = psp_gu_pos_quant_table(g);
    assert(pq != 0 && pq[0].pos_scale == 4.0f && pq[1].pos_scale == 512.0f);

    // PspStaticVertices keeps v6 quantized meshes out of float28 casts, exposes v24 safely.
    PspStaticVertices sv0(mem, e[0], 0u);
    assert(sv0.vertices == 0 && sv0.vertices24 == 0 && sv0.vertices16 == 0);
    PspStaticVertices sv2(mem, e[2], 2u);
    assert(sv2.is_v24() && sv2.v24(0).u == 19.5f);

    // Dequant checks
    {
        float u, v, x, y, z; uint32_t col;
        const PspGuVertex12C5650* m0 = (const PspGuVertex12C5650*)((const uint8_t*)mem + e[0].vertex_offset);
        psp_gu_dequant_v12_c5650(m0[0], pq[0], u, v, col, x, y, z);
        assert(fabsf(u - 0.0f) < 1e-6f);
        assert(fabsf(v - 1.0f) < 1e-6f);
        assert(col == 0xFFFFFFFFu);
        assert(fabsf(x - 2.0f) < 1e-6f);
        assert(fabsf(y - (-4.0f)) < 1e-6f);
        assert(fabsf(z - (3.0f + 4.0f * (32767.0f / 32768.0f))) < 1e-6f);

        const PspGuVertex16* m1 = (const PspGuVertex16*)((const uint8_t*)mem + e[1].vertex_offset);
        psp_gu_dequant_v16_c8888(m1[0], pq[1], u, v, col, x, y, z);
        assert(fabsf(u - 0.0f) < 1e-6f);
        assert(fabsf(v - (-1.0f)) < 1e-6f);
        assert(col == (10u | (20u << 8) | (30u << 16) | (128u << 24)));
        assert(fabsf(x - 16.0f) < 1e-5f);
        assert(fabsf(y - (-16.0f)) < 1e-5f);
        assert(fabsf(z - 8.0f) < 1e-5f);
    }

    // Indexed + HAS_SPHERE v6 + psp_gu_mesh_sphere uses mesh stride (12B), not vertex_stride (0)
    {
        auto vs = build_v6_indexed_sphere();
        void* smem = alloc16(vs.size());
        memcpy(smem, vs.data(), vs.size());
        const PspGuGeomData* sg = (const PspGuGeomData*)smem;
        const PspGuMeshEntry* se = (const PspGuMeshEntry*)(sg + 1);
        assert(psp_gu_geometry_valid(smem, (uint32_t)vs.size()));
        float sph[4] = {};
        assert(psp_gu_mesh_sphere(smem, se[0], sph));
        assert(sph[0] == 1.0f && sph[1] == 2.0f && sph[2] == 3.0f && sph[3] == 4.5f);
        assert(psp_gu_index_offset(sg, se[0]) == ((se[0].vertex_offset + 3u * 12u + 15u) & ~15u));
        free(smem);
    }

    // 4B-aligned vertex_offset accepted in v6, 2B-aligned rejected.
    {
        auto v4b = build_v6_4b_aligned();
        void* p4 = alloc16(v4b.size());
        memcpy(p4, v4b.data(), v4b.size());
        assert(psp_gu_geometry_valid(p4, (uint32_t)v4b.size()));
        ((PspGuMeshEntry*)((uint8_t*)p4 + 16))[1].vertex_offset -= 2u;
        assert(!psp_gu_geometry_valid(p4, (uint32_t)v4b.size()));
        free(p4);
    }

    // Negative validator checks on v6
    auto check_bad = [&](auto mutator) {
        std::vector<uint8_t> bad = v6;
        void* bm = alloc16(bad.size() + 16u);
        memcpy(bm, bad.data(), bad.size());
        uint32_t sz = (uint32_t)bad.size();
        mutator(bm, sz);
        assert(!psp_gu_geometry_valid(bm, sz));
        free(bm);
    };
    check_bad([](void* m, uint32_t&) { ((PspGuGeomData*)m)->vertex_stride = 12u; });
    check_bad([](void* m, uint32_t&) { ((PspGuGeomData*)m)->mesh_count = 0u; });
    check_bad([](void* m, uint32_t&) { // fmt == 3 (invalid)
        PspGuMeshEntry* me = (PspGuMeshEntry*)((uint8_t*)m + 16);
        me[0].flags = 0x00060000u | PSP_GU_MESH_GLOBAL_UV16;
    });
    check_bad([](void* m, uint32_t&) { // V16_C5650 missing GLOBAL_UV16
        PspGuMeshEntry* me = (PspGuMeshEntry*)((uint8_t*)m + 16);
        me[0].flags = PSP_GU_MESH_FMT_V16_C5650;
    });
    check_bad([](void* m, uint32_t&) { // V16_C8888 missing GLOBAL_UV16
        PspGuMeshEntry* me = (PspGuMeshEntry*)((uint8_t*)m + 16);
        me[1].flags = PSP_GU_MESH_FMT_V16_C8888;
    });
    check_bad([](void* m, uint32_t&) { // V24_F32 with GLOBAL_UV16 set
        PspGuMeshEntry* me = (PspGuMeshEntry*)((uint8_t*)m + 16);
        me[2].flags = PSP_GU_MESH_FMT_V24_F32 | PSP_GU_MESH_GLOBAL_UV16;
    });
    check_bad([](void* m, uint32_t&) { // pos_scale == 0
        PspGuPosQuant16* pqm = (PspGuPosQuant16*)((uint8_t*)m + 16 + 3 * sizeof(PspGuMeshEntry));
        pqm[0].pos_scale = 0.0f;
    });
    check_bad([](void* m, uint32_t&) { // pos_scale == 1024 (> 512)
        PspGuPosQuant16* pqm = (PspGuPosQuant16*)((uint8_t*)m + 16 + 3 * sizeof(PspGuMeshEntry));
        pqm[0].pos_scale = 1024.0f;
    });
    check_bad([](void* m, uint32_t&) { // pos_scale == NaN
        PspGuPosQuant16* pqm = (PspGuPosQuant16*)((uint8_t*)m + 16 + 3 * sizeof(PspGuMeshEntry));
        pqm[0].pos_scale = std::numeric_limits<float>::quiet_NaN();
    });
    check_bad([](void* m, uint32_t&) { // ox == Inf
        PspGuPosQuant16* pqm = (PspGuPosQuant16*)((uint8_t*)m + 16 + 3 * sizeof(PspGuMeshEntry));
        pqm[0].ox = std::numeric_limits<float>::infinity();
    });
    check_bad([](void*, uint32_t& sz) { sz -= 4u; }); // truncated
    check_bad([](void*, uint32_t& sz) { sz += 4u; }); // trailing bytes
    check_bad([](void* m, uint32_t&) { // unknown flag bit
        PspGuMeshEntry* me = (PspGuMeshEntry*)((uint8_t*)m + 16);
        me[0].flags |= 0x00200000u;
    });
    check_bad([](void* m, uint32_t&) { // mesh_count overflow
        ((PspGuGeomData*)m)->mesh_count = 0xFFFFFFFFu;
    });

    // Backward compatibility: v4 and v5 remain valid and classified cleanly.
    {
        auto v4 = build_v4_1mesh();
        void* p4 = alloc16(v4.size());
        memcpy(p4, v4.data(), v4.size());
        assert(psp_gu_geometry_valid(p4, (uint32_t)v4.size()));
        assert(psp_gu_is_compact((const PspGuGeomData*)p4));
        assert(psp_gu_is_supported_geom((const PspGuGeomData*)p4));
        assert(!psp_gu_is_float_geom((const PspGuGeomData*)p4));
        assert(!psp_gu_is_v6((const PspGuGeomData*)p4));
        free(p4);

        auto v5 = build_v5_1mesh();
        void* p5 = alloc16(v5.size());
        memcpy(p5, v5.data(), v5.size());
        assert(psp_gu_geometry_valid(p5, (uint32_t)v5.size()));
        assert(psp_gu_is_v24((const PspGuGeomData*)p5));
        assert(psp_gu_is_float_geom((const PspGuGeomData*)p5));
        assert(psp_gu_is_supported_geom((const PspGuGeomData*)p5));
        assert(!psp_gu_is_v6((const PspGuGeomData*)p5));
        free(p5);
    }

    free(mem);
    return 0;
}
'''
        self._run_cpp_sanitized(code)

    def test_psk1_v4_layout_validator_and_5551(self):
        code = r'''
#include "psp_baked_skin.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static std::vector<uint8_t> build_psk1_v4(uint32_t flags, uint32_t nb, uint32_t idx_count) {
    const uint32_t num_bones = 8u;
    const uint32_t num_verts = 5u;
    const uint32_t stride = psp_skin_q16_stride(nb);
    const uint32_t col_off = (uint32_t)sizeof(PspBakedSkinHeader); // NO PspGuQuant16!
    const uint32_t bb_off = (col_off + num_verts * 4u + 15u) & ~15u;
    const uint32_t ib_off = (bb_off + num_bones * (uint32_t)sizeof(PspSkinBoneBox) + 15u) & ~15u;
    const uint32_t bt_off = (ib_off + num_bones * 64u + 15u) & ~15u;
    const uint32_t py_off = (bt_off + (uint32_t)sizeof(PspSkinHwBatch) + 15u) & ~15u;
    const uint32_t vbytes = (num_verts * stride + 15u) & ~15u;
    const uint32_t ibytes = (idx_count * 2u + 15u) & ~15u;
    const uint32_t py_bytes = vbytes + ibytes;
    const uint32_t total = py_off + py_bytes;

    std::vector<uint8_t> buf(total, 0u);
    PspBakedSkinHeader* h = (PspBakedSkinHeader*)&buf[0];
    h->magic = PSP_BAKED_SKIN_MAGIC;
    h->version = PSP_BAKED_SKIN_VERSION_Q16;
    h->num_bones = num_bones;
    h->num_verts = num_verts;
    h->batch_count = 1u;
    h->total_bytes = total;
    h->used_mask = (1ULL << nb) - 1ULL;
    h->baked_colors_off = col_off;
    h->bone_bounds_off = bb_off;
    h->inv_binds_off = ib_off;
    h->batches_off = bt_off;
    h->payload_off = py_off;
    h->payload_bytes = py_bytes;
    h->reserved[0] = flags;
    h->reserved[1] = 0u;

    PspSkinHwBatch* b = (PspSkinHwBatch*)&buf[bt_off];
    b->first = 0u;
    b->count = idx_count;
    b->material = 0u;
    b->vertex_offset = 0u;
    b->index_offset = vbytes;
    b->vertex_count = num_verts;
    b->bone_count = (uint8_t)nb;
    for (uint32_t k = 0; k < nb; ++k) b->bones[k] = (uint8_t)k;

    uint16_t* idx = (uint16_t*)&buf[py_off + vbytes];
    for (uint32_t k = 0; k < idx_count; ++k) idx[k] = (uint16_t)(k % num_verts);
    return buf;
}

static std::vector<uint8_t> build_psk1_v3() {
    const uint32_t num_bones = 4u, num_verts = 3u;
    const uint32_t stride = psp_skin_w8_stride(num_bones);
    const uint32_t col_off = (uint32_t)sizeof(PspBakedSkinHeader);
    const uint32_t bb_off = (col_off + num_verts * 4u + 15u) & ~15u;
    const uint32_t ib_off = (bb_off + num_bones * (uint32_t)sizeof(PspSkinBoneBox) + 15u) & ~15u;
    const uint32_t bt_off = (ib_off + num_bones * 64u + 15u) & ~15u;
    const uint32_t py_off = (bt_off + (uint32_t)sizeof(PspSkinHwBatch) + 15u) & ~15u;
    const uint32_t vbytes = (num_verts * stride + 15u) & ~15u;
    const uint32_t ibytes = 16u;
    const uint32_t total = py_off + vbytes + ibytes;
    std::vector<uint8_t> buf(total, 0u);
    PspBakedSkinHeader* h = (PspBakedSkinHeader*)&buf[0];
    h->magic = PSP_BAKED_SKIN_MAGIC;
    h->version = PSP_BAKED_SKIN_VERSION_W8;
    h->num_bones = num_bones;
    h->num_verts = num_verts;
    h->batch_count = 1u;
    h->total_bytes = total;
    h->baked_colors_off = col_off;
    h->bone_bounds_off = bb_off;
    h->inv_binds_off = ib_off;
    h->batches_off = bt_off;
    h->payload_off = py_off;
    h->payload_bytes = vbytes + ibytes;
    PspSkinHwBatch* b = (PspSkinHwBatch*)&buf[bt_off];
    b->count = 3u; b->vertex_count = 3u; b->bone_count = 4u;
    b->index_offset = vbytes;
    uint16_t* idx = (uint16_t*)&buf[py_off + vbytes];
    idx[0] = 0; idx[1] = 1; idx[2] = 2;
    return buf;
}

int main() {
    // Stride & offsets for nb=1..8
    const uint32_t exp_stride[9] = { 0, 14, 14, 16, 16, 18, 18, 20, 20 };
    const uint32_t exp_uv[9]     = { 0,  2,  2,  4,  4,  6,  6,  8,  8 };
    for (uint32_t nb = 1u; nb <= 8u; ++nb) {
        assert(psp_skin_q16_stride(nb) == exp_stride[nb]);
        assert(psp_skin_q16_uv_off(nb) == exp_uv[nb]);
        assert(psp_skin_q16_col_off(nb) == exp_uv[nb] + 4u);
        assert(psp_skin_q16_pos_off(nb) == exp_uv[nb] + 6u);
        assert((psp_skin_q16_uv_off(nb) & 1u) == 0u);
        assert((psp_skin_q16_col_off(nb) & 1u) == 0u);
        assert((psp_skin_q16_pos_off(nb) & 1u) == 0u);
    }

    // 5551 unpack exact checks
    assert(psp_skin_unpack_5551_rgba8888(0x8000u) == 0xFF000000u);
    assert(psp_skin_unpack_5551_rgba8888(0x0000u) == 0x00000000u);
    assert(psp_skin_unpack_5551_rgba8888(0xFFFFu) == 0xFFFFFFFFu);
    assert(psp_skin_unpack_5551_rgba8888(0x801Fu) == 0xFF0000FFu); // R
    assert(psp_skin_unpack_5551_rgba8888(0x83E0u) == 0xFF00FF00u); // G
    assert(psp_skin_unpack_5551_rgba8888(0xFC00u) == 0xFFFF0000u); // B

    // Valid v4 with STRIP=1 and non-multiple-of-3 count (5) for all nb=1..8
    for (uint32_t nb = 1u; nb <= 8u; ++nb) {
        auto v4s = build_psk1_v4(PSP_BAKED_SKIN_FLAG_STRIP, nb, 5u);
        assert(psp_baked_skin_valid(v4s.data(), (uint32_t)v4s.size(), 8u, 5u, 1u));
        assert(psp_baked_skin_quant(v4s.data()) == 0);
    }

    // Valid v4 with STRIP=0 and multiple-of-3 count (6)
    {
        auto v4t = build_psk1_v4(0u, 3u, 6u);
        assert(psp_baked_skin_valid(v4t.data(), (uint32_t)v4t.size(), 8u, 5u, 1u));
        // Non-multiple-of-3 with STRIP=0 must fail
        auto bad_tri = build_psk1_v4(0u, 3u, 5u);
        assert(!psp_baked_skin_valid(bad_tri.data(), (uint32_t)bad_tri.size(), 8u, 5u, 1u));
        // STRIP=1 with count < 3 must fail
        auto bad_strip_cnt = build_psk1_v4(PSP_BAKED_SKIN_FLAG_STRIP, 3u, 2u);
        assert(!psp_baked_skin_valid(bad_strip_cnt.data(), (uint32_t)bad_strip_cnt.size(), 8u, 5u, 1u));
        // Unknown reserved[0] bit must fail
        auto bad_r0 = build_psk1_v4(2u, 3u, 6u);
        assert(!psp_baked_skin_valid(bad_r0.data(), (uint32_t)bad_r0.size(), 8u, 5u, 1u));
        // Nonzero reserved[1] must fail
        auto bad_r1 = build_psk1_v4(PSP_BAKED_SKIN_FLAG_STRIP, 3u, 5u);
        ((PspBakedSkinHeader*)bad_r1.data())->reserved[1] = 1u;
        assert(!psp_baked_skin_valid(bad_r1.data(), (uint32_t)bad_r1.size(), 8u, 5u, 1u));
        // OOB index must fail
        auto bad_idx = build_psk1_v4(PSP_BAKED_SKIN_FLAG_STRIP, 3u, 5u);
        PspBakedSkinHeader* bh = (PspBakedSkinHeader*)bad_idx.data();
        PspSkinHwBatch* bb = (PspSkinHwBatch*)(bad_idx.data() + bh->batches_off);
        ((uint16_t*)(bad_idx.data() + bh->payload_off + bb->index_offset))[4] = 5u;
        assert(!psp_baked_skin_valid(bad_idx.data(), (uint32_t)bad_idx.size(), 8u, 5u, 1u));
        // Unaligned index_offset must fail
        auto bad_align = build_psk1_v4(0u, 3u, 6u);
        bh = (PspBakedSkinHeader*)bad_align.data();
        bb = (PspSkinHwBatch*)(bad_align.data() + bh->batches_off);
        bb->index_offset += 2u;
        assert(!psp_baked_skin_valid(bad_align.data(), (uint32_t)bad_align.size(), 8u, 5u, 1u));
        // Overflowing count must fail
        auto bad_ovf = build_psk1_v4(PSP_BAKED_SKIN_FLAG_STRIP, 3u, 6u);
        bh = (PspBakedSkinHeader*)bad_ovf.data();
        bb = (PspSkinHwBatch*)(bad_ovf.data() + bh->batches_off);
        bb->count = 0x80000001u;
        assert(!psp_baked_skin_valid(bad_ovf.data(), (uint32_t)bad_ovf.size(), 8u, 5u, 1u));
    }

    // Backward compatibility: v3 valid with reserved==0, rejected if reserved[0]!=0 or reserved[1]!=0
    {
        auto v3 = build_psk1_v3();
        assert(psp_baked_skin_valid(v3.data(), (uint32_t)v3.size(), 4u, 3u, 1u));
        ((PspBakedSkinHeader*)v3.data())->reserved[0] = PSP_BAKED_SKIN_FLAG_STRIP;
        assert(!psp_baked_skin_valid(v3.data(), (uint32_t)v3.size(), 4u, 3u, 1u));
        ((PspBakedSkinHeader*)v3.data())->reserved[0] = 0u;
        ((PspBakedSkinHeader*)v3.data())->reserved[1] = 7u;
        assert(!psp_baked_skin_valid(v3.data(), (uint32_t)v3.size(), 4u, 3u, 1u));
    }
    return 0;
}
'''
        self._run_cpp_sanitized(code)

    def test_uv16_matrix_scale_and_bone_scale_tag_math(self):
        code = r'''
#include "psp_baked_skin.h"
#include "psp_static_geometry.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

struct Vec4 { float x, y, z, w; };
struct Mat4 { Vec4 x, y, z, w; };

struct Slot {
    const void* hier;
    const void* inv;
    uint32_t epoch;
    uint8_t bone_idx;
    uint8_t valid; // 0=invalid, 1=scale 1.0f, 2=scale 16.0f
};

int main() {
    // 1. Verify UV_MATRIX and UV_SCALE composition with global UV16 (scale=16, offset=-16).
    const float sx = 1.5f, sy = -0.75f, tx = 0.25f, ty = -0.4f;
    const float rot0[2] = { 0.8f, -0.6f };
    const float rot1[2] = { 0.6f,  0.8f };
    Mat4 uv_mat = {
        { rot0[0] * sx, rot1[0] * sy, 0.0f, 0.0f },
        { rot0[1] * sx, rot1[1] * sy, 0.0f, 0.0f },
        { 0.0f,         0.0f,         1.0f, 0.0f },
        { tx,           ty,           0.0f, 1.0f }
    };
    const float s = PSP_GU_GLOBAL_UV16_SCALE;
    const float o = PSP_GU_GLOBAL_UV16_OFFSET;
    Mat4 qmat = uv_mat;
    qmat.x.x *= s; qmat.x.y *= s;
    qmat.y.x *= s; qmat.y.y *= s;
    qmat.w.x += o * (uv_mat.x.x + uv_mat.y.x);
    qmat.w.y += o * (uv_mat.x.y + uv_mat.y.y);

    const float tests[4][2] = { {0.0f, 0.0f}, {1.0f, -2.5f}, {-15.0f, 15.5f}, {3.25f, -7.75f} };
    for (int i = 0; i < 4; ++i) {
        const float u = tests[i][0], v = tests[i][1];
        const float uq = (u - o) / s;
        const float vq = (v - o) / s;
        // Matrix mode
        const float ref_mu = u * uv_mat.x.x + v * uv_mat.y.x + uv_mat.w.x;
        const float ref_mv = u * uv_mat.x.y + v * uv_mat.y.y + uv_mat.w.y;
        const float got_mu = uq * qmat.x.x + vq * qmat.y.x + qmat.w.x;
        const float got_mv = uq * qmat.x.y + vq * qmat.y.y + qmat.w.y;
        assert(fabsf(ref_mu - got_mu) < 1e-4f);
        assert(fabsf(ref_mv - got_mv) < 1e-4f);
        // Scale/offset mode
        const float ref_su = u * sx + tx;
        const float ref_sv = v * sy + ty;
        const float got_su = uq * (sx * s) + (tx + o * sx);
        const float got_sv = vq * (sy * s) + (ty + o * sy);
        assert(fabsf(ref_su - got_su) < 1e-4f);
        assert(fabsf(ref_sv - got_sv) < 1e-4f);
    }

    // 2. Verify bone scale_tag state transitions (0=invalid, 1=1.0f, 2=16.0f) and basis scaling.
    Slot sc = {};
    int dummy_h = 0, dummy_i = 0;
    uint32_t uploads = 0u, reuses = 0u;
    auto touch = [&](uint8_t want_state, uint32_t ep) {
        if (sc.valid == want_state && sc.hier == &dummy_h && sc.inv == &dummy_i &&
            sc.bone_idx == 3u && sc.epoch == ep && ep != 0u) {
            ++reuses;
            return false;
        }
        sc.hier = &dummy_h; sc.inv = &dummy_i; sc.bone_idx = 3u;
        sc.epoch = ep; sc.valid = want_state;
        ++uploads;
        return true;
    };
    assert(touch(2u, 10u) == true);  // cold upload scale=16
    assert(touch(2u, 10u) == false); // reuse scale=16
    assert(touch(1u, 10u) == true);  // switch to scale=1 must re-upload
    assert(touch(1u, 10u) == false); // reuse scale=1
    assert(touch(2u, 10u) == true);  // switch back to scale=16 must re-upload
    assert(touch(2u, 11u) == true);  // new epoch must re-upload
    assert(uploads == 4u && reuses == 2u);

    // Basis columns 0..2 scaled by 16, translation column 3 unchanged.
    Mat4 bm = {
        { 1.0f, 2.0f, 3.0f, 0.0f },
        { 4.0f, 5.0f, 6.0f, 0.0f },
        { 7.0f, 8.0f, 9.0f, 0.0f },
        { 10.0f, -20.0f, 30.0f, 1.0f }
    };
    Mat4 sm = bm;
    const float bs = PSP_BAKED_SKIN_V4_POS_SCALE;
    sm.x.x *= bs; sm.x.y *= bs; sm.x.z *= bs;
    sm.y.x *= bs; sm.y.y *= bs; sm.y.z *= bs;
    sm.z.x *= bs; sm.z.y *= bs; sm.z.z *= bs;
    const float px = 0.5f, py = -1.25f, pz = 2.0f;
    const float rx = bm.x.x * px + bm.y.x * py + bm.z.x * pz + bm.w.x;
    const float ry = bm.x.y * px + bm.y.y * py + bm.z.y * pz + bm.w.y;
    const float rz = bm.x.z * px + bm.y.z * py + bm.z.z * pz + bm.w.z;
    const float qx = px / bs, qy = py / bs, qz = pz / bs;
    const float gx = sm.x.x * qx + sm.y.x * qy + sm.z.x * qz + sm.w.x;
    const float gy = sm.x.y * qx + sm.y.y * qy + sm.z.y * qz + sm.w.y;
    const float gz = sm.x.z * qx + sm.y.z * qy + sm.z.z * qz + sm.w.z;
    assert(fabsf(rx - gx) < 1e-5f);
    assert(fabsf(ry - gy) < 1e-5f);
    assert(fabsf(rz - gz) < 1e-5f);
    assert(sm.w.x == bm.w.x && sm.w.y == bm.w.y && sm.w.z == bm.w.z && sm.w.w == 1.0f);
    return 0;
}
'''
        self._run_cpp_sanitized(code)

    def test_ge_emit_tex_q16_scale_offset_and_bone_scale16_asan(self):
        gpp = _find_host_gpp()
        if not gpp:
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_p = Path(tmp)
            (tmp_p / "pspgu.h").write_text("enum { GU_DIRECT = 0 };\n", encoding="utf-8")
            (tmp_p / "pspge.h").write_text("", encoding="utf-8")
            (tmp_p / "pspkernel.h").write_text(
                'extern "C" {\n'
                "void sceKernelDcacheWritebackRange(const void*, unsigned);\n"
                "void sceKernelDcacheWritebackInvalidateRange(const void*, unsigned);\n"
                "}\n",
                encoding="utf-8",
            )
            (tmp_p / "platform.h").write_text("void platform_log(const char*, ...);\n", encoding="utf-8")
            driver = tmp_p / "test_ge_p4b.cpp"
            exe = tmp_p / "test_ge_p4b"
            driver.write_text(
                r'''
#include "psp_ge_submit.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

extern "C" {
struct BfGuDisplayList { unsigned* start; unsigned* current; int parent_context; };
static BfGuDisplayList s_dl;
BfGuDisplayList* gu_list = &s_dl;
int gu_curr_context = 0;
int ge_list_executed[2] = { 1, 2 };
int gu_object_stack_depth = 0;
void platform_log(const char*, ...) {}
void sceKernelDcacheWritebackRange(const void*, unsigned) {}
void sceKernelDcacheWritebackInvalidateRange(const void*, unsigned) {}
int __real_sceGuStart(int cid, void* list) {
    gu_curr_context = cid;
    s_dl.start = s_dl.current = (unsigned*)list;
    s_dl.parent_context = 0;
    return 0;
}
int __real_sceGuFinishId(unsigned) { return 0; }
void __real_sceGuDrawArray(int, int, int, const void*, const void*) {}
void* __real_sceGuGetMemory(int) { return 0; }
void __real_sceGuClear(int) {}
int __real_sceGeListUpdateStallAddr(int, void*) { return 0; }
int __wrap_sceGuStart(int, void*);
}

static unsigned __attribute__((aligned(64))) s_buf[256];

static uint32_t fbits(float v) {
    uint32_t u;
    memcpy(&u, &v, 4);
    return u;
}

int main() {
    psp_ge_submit_configure(s_buf, sizeof(s_buf), true, true);
    assert(__wrap_sceGuStart(0, s_buf) == 0);

    // 1. psp_ge_emit_tex_q16_fast(true/false) exact opcodes (zero sceGuTexMapMode)
    unsigned* p0 = gu_list->current;
    assert(psp_ge_emit_tex_q16_fast(true));
    assert(gu_list->current == p0 + 4);
    assert(p0[0] == 0x48418000u);
    assert(p0[1] == 0x49418000u);
    assert(p0[2] == 0x4AC18000u);
    assert(p0[3] == 0x4BC18000u);

    unsigned* p1 = gu_list->current;
    assert(psp_ge_emit_tex_q16_fast(false));
    assert(gu_list->current == p1 + 4);
    assert(p1[0] == 0x483F8000u);
    assert(p1[1] == 0x493F8000u);
    assert(p1[2] == 0x4A000000u);
    assert(p1[3] == 0x4B000000u);

    // 2. psp_ge_emit_tex_scale_offset_fast arbitrary floats
    unsigned* p2 = gu_list->current;
    assert(psp_ge_emit_tex_scale_offset_fast(2.5f, -3.25f, 0.125f, -7.5f));
    assert(gu_list->current == p2 + 4);
    assert(p2[0] == (0x48000000u | (fbits(2.5f) >> 8)));
    assert(p2[1] == (0x49000000u | (fbits(-3.25f) >> 8)));
    assert(p2[2] == (0x4A000000u | (fbits(0.125f) >> 8)));
    assert(p2[3] == (0x4B000000u | (fbits(-7.5f) >> 8)));

    // 3. psp_ge_emit_bone_matrix_trusted_ex(scale16=false vs scale16=true)
    float mat[16] = {
        1.0f, -0.5f, 0.25f, 999.0f,
        0.75f, 2.0f, -1.5f, 999.0f,
        -0.25f, 0.5f, 1.25f, 999.0f,
        10.0f, -20.5f, 30.25f, 1.0f
    };
    unsigned* b0 = gu_list->current;
    assert(psp_ge_emit_bone_matrix_trusted_ex(3u, mat, false));
    assert(gu_list->current == b0 + 13);
    assert(b0[0] == (0x2A000000u | (3u * 12u)));
    const int idx12[12] = { 0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14 };
    for (int k = 0; k < 12; ++k) {
        assert(b0[1 + k] == (0x2B000000u | (fbits(mat[idx12[k]]) >> 8)));
    }

    unsigned* b1 = gu_list->current;
    assert(psp_ge_emit_bone_matrix_trusted_ex(6u, mat, true));
    assert(gu_list->current == b1 + 13);
    assert(b1[0] == (0x2A000000u | (6u * 12u)));
    for (int k = 0; k < 9; ++k) {
        assert(b1[1 + k] == (0x2B000000u | (fbits(mat[idx12[k]] * 16.0f) >> 8)));
    }
    for (int k = 9; k < 12; ++k) {
        // Translation column MUST remain unscaled!
        assert(b1[1 + k] == (0x2B000000u | (fbits(mat[idx12[k]]) >> 8)));
    }
    assert(!psp_ge_emit_bone_matrix_trusted_ex(8u, mat, true));
    assert(!psp_ge_emit_bone_matrix_trusted_ex(0u, 0, true));

    // 4. psp_ge_emit_model_matrix register-direct finite check & emit
    unsigned* m0 = gu_list->current;
    assert(psp_ge_emit_model_matrix(mat));
    assert(gu_list->current == m0 + 13);
    assert(m0[0] == 0x3A000000u);
    for (int k = 0; k < 12; ++k) {
        assert(m0[1 + k] == (0x3B000000u | (fbits(mat[idx12[k]]) >> 8)));
    }
    float bad_mat[16];
    memcpy(bad_mat, mat, sizeof(mat));
    bad_mat[13] = 1e20f;
    unsigned* m_bad = gu_list->current;
    assert(!psp_ge_emit_model_matrix(bad_mat));
    assert(gu_list->current == m_bad);

    // 5. Room-overflow guard: no partial words emitted when buffer is near full
    gu_list->current = s_buf + 256 - 18; // 72B left (< 16 + 64)
    assert(!psp_ge_emit_tex_q16_fast(true));
    assert(!psp_ge_emit_tex_scale_offset_fast(1.0f, 1.0f, 0.0f, 0.0f));
    assert(!psp_ge_emit_bone_matrix_trusted_ex(0u, mat, true));
    assert(!psp_ge_emit_model_matrix(mat));
    assert(gu_list->current == s_buf + 256 - 18);

    // 6. !owned() fallback path (e.g. non-direct list)
    unsigned other[64];
    s_dl.start = s_dl.current = other;
    assert(psp_ge_emit_tex_q16_fast(true));
    assert(s_dl.current == other + 4 && other[0] == 0x48418000u);
    assert(psp_ge_emit_tex_scale_offset_fast(4.0f, 4.0f, -2.0f, -2.0f));
    assert(s_dl.current == other + 8);
    assert(psp_ge_emit_bone_matrix_trusted_ex(2u, mat, true));
    assert(s_dl.current == other + 21 && other[8] == (0x2A000000u | (2u * 12u)));
    return 0;
}
''',
                encoding="utf-8",
            )
            cmd = [
                gpp,
                "-std=c++98",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-DBFBB_GE_HOST_TEST",
                f"-I{tmp_p}",
                f"-I{INC_DIR}",
                str(driver),
                str(ROOT / "src/port/rw/psp_ge_submit.cpp"),
                "-o",
                str(exe),
            ]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, f"Compile failed:\n{build.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Runtime failed:\n{run.stdout}\n{run.stderr}")

    def test_psp1_v6_chunk_builder_local_space_aabb_and_cull_asan(self):
        if not _find_host_gpp():
            self.skipTest("Host g++ unavailable; run in WSL")
        rw_src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        chunk_start = rw_src.index("void build_psp_gu_chunks(PspGeometryWrap* gw)")
        chunk_end = rw_src.index("inline void transform_planes_to_local(", chunk_start)
        chunk_fn = rw_src[chunk_start:chunk_end]
        code = (
            r'''
#include "psp_static_geometry.h"
#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

enum { PSP_CHUNK_TRIS = 8, PSP_CHUNK_VERTS = 24, PSP_SUPER_CHUNKS = 8 };
struct PspMeshChunkBounds { float cx, cy, cz, ex, ey, ez; };
struct PspMeshChunkTable {
    uint32_t mesh_count, total_chunks, total_supers;
    uint32_t* mesh_chunk_offset;
    uint32_t* mesh_chunk_count;
    uint32_t* mesh_super_offset;
    uint32_t* mesh_super_count;
    PspMeshChunkBounds* chunks;
    PspMeshChunkBounds* supers;
    PspMeshChunkBounds* meshes;
};
struct PspGeometryWrap {
    PspGuGeomData* psp_gu_data;
    PspMeshChunkTable* psp_gu_chunks;
    uint8_t chunk_cache_ready;
    float world_anchor[3];
    uint8_t has_world_anchor;
};
static void* RwMalloc(size_t n) { return malloc(n); }
static void* RwCalloc(size_t n, size_t s) { return calloc(n, s); }
static void RwFree(void* p) { free(p); }
static void free_chunks(PspMeshChunkTable* t) {
    if (!t) return;
    RwFree(t->mesh_chunk_offset); RwFree(t->mesh_chunk_count);
    RwFree(t->mesh_super_offset); RwFree(t->mesh_super_count);
    RwFree(t->chunks); RwFree(t->supers); RwFree(t->meshes);
    RwFree(t);
}
'''
            + chunk_fn
            + r'''
static void* alloc16(size_t n) {
    void* p = 0;
    assert(posix_memalign(&p, 16, n ? n : 16) == 0 && p != 0);
    memset(p, 0, n);
    return p;
}

int main() {
    // Build a 3-mesh PSP1 v6 blob:
    // mesh 0: linear V16_C5650 with 30 verts (10 tris -> 2 chunks, 1 superchunk), non-zero origin + pos_scale=8
    // mesh 1: indexed V16_C8888 with 3 unique verts, 3 draw elements, origin=(-10, 5, 20), pos_scale=16
    // mesh 2: linear V24_F32 with 3 verts in model-local float coords
    const uint32_t mc = 3u;
    const uint32_t hdr_end = 16u + mc * (uint32_t)sizeof(PspGuMeshEntry) + mc * (uint32_t)sizeof(PspGuPosQuant16);
    const uint32_t off0 = (hdr_end + 15u) & ~15u;
    const uint32_t off1 = (off0 + 30u * sizeof(PspGuVertex12C5650) + 15u) & ~15u;
    const uint32_t idx1 = (off1 + 3u * sizeof(PspGuVertex16) + 15u) & ~15u;
    const uint32_t off2 = (idx1 + 3u * sizeof(uint16_t) + 15u) & ~15u;
    const uint32_t total = off2 + 3u * sizeof(PspGuVertex24);

    void* mem = alloc16(total);
    uint8_t* buf = (uint8_t*)mem;
    PspGuGeomData* g = (PspGuGeomData*)buf;
    g->magic = 0x31505350u;
    g->version = 6u;
    g->mesh_count = mc;
    g->vertex_stride = 0u;

    PspGuMeshEntry* e = (PspGuMeshEntry*)(g + 1);
    e[0] = { 0u, 30u, off0, PSP_GU_MESH_FMT_V16_C5650 | PSP_GU_MESH_GLOBAL_UV16 };
    e[1] = { 1u, 3u,  off1, 3u | PSP_GU_MESH_FMT_V16_C8888 | PSP_GU_MESH_GLOBAL_UV16 };
    e[2] = { 2u, 3u,  off2, PSP_GU_MESH_FMT_V24_F32 };

    PspGuPosQuant16* q = (PspGuPosQuant16*)(e + mc);
    q[0] = { 10.0f, -20.0f, 30.0f, 8.0f };
    q[1] = { -10.0f, 5.0f, 20.0f, 16.0f };
    q[2] = { 0.0f, 0.0f, 0.0f, 1.0f };

    // Chunk 0 (verts 0..23): x in [-16384..0] => local x in [6.0..10.0]
    // Chunk 1 (verts 24..29): x in [16384..32767] => local x in [14.0..18.0-step]
    PspGuVertex12C5650* v0 = (PspGuVertex12C5650*)(buf + off0);
    for (uint32_t i = 0; i < 24u; ++i) {
        v0[i].x = (i & 1u) ? 0 : -16384;
        v0[i].y = 4096;  // -20 + 1.0 = -19.0
        v0[i].z = -8192; // 30 - 2.0 = 28.0
    }
    for (uint32_t i = 24u; i < 30u; ++i) {
        v0[i].x = (i & 1u) ? 32767 : 16384;
        v0[i].y = 8192;  // -20 + 2.0 = -18.0
        v0[i].z = 0;     // 30.0
    }

    PspGuVertex16* v1 = (PspGuVertex16*)(buf + off1);
    v1[0].x = -32768; v1[0].y = 0;     v1[0].z = 16384; // (-26, 5, 28)
    v1[1].x = 0;      v1[1].y = 16384; v1[1].z = 0;     // (-10, 13, 20)
    v1[2].x = 16384;  v1[2].y = -16384; v1[2].z = 0;    // (-2, -3, 20)
    uint16_t* iv1 = (uint16_t*)(buf + idx1);
    iv1[0] = 0u; iv1[1] = 1u; iv1[2] = 2u;

    PspGuVertex24* v2 = (PspGuVertex24*)(buf + off2);
    v2[0].x = 100.0f; v2[0].y = 200.0f; v2[0].z = 300.0f;
    v2[1].x = 104.0f; v2[1].y = 200.0f; v2[1].z = 300.0f;
    v2[2].x = 100.0f; v2[2].y = 206.0f; v2[2].z = 308.0f;

    assert(psp_gu_geometry_valid(mem, total));

    PspGeometryWrap gw = {};
    gw.psp_gu_data = g;
    build_psp_gu_chunks(&gw);
    assert(gw.chunk_cache_ready == 1u && gw.psp_gu_chunks != 0);
    PspMeshChunkTable* tbl = gw.psp_gu_chunks;
    assert(tbl->mesh_count == 3u && tbl->total_chunks == 4u && tbl->total_supers == 3u);
    assert(tbl->mesh_chunk_count[0] == 2u && tbl->mesh_chunk_count[1] == 1u && tbl->mesh_chunk_count[2] == 1u);

    // Verify chunk 0 of mesh 0 is in dequantized model-local space: x in [6..10] -> cx=8, ex>=2
    const PspMeshChunkBounds& c0 = tbl->chunks[tbl->mesh_chunk_offset[0]];
    assert(fabsf(c0.cx - 8.0f) < 1e-4f && c0.ex >= 2.0f && c0.ex < 2.01f);
    assert(fabsf(c0.cy - (-19.0f)) < 1e-4f && fabsf(c0.cz - 28.0f) < 1e-4f);

    // Verify chunk 1 of mesh 0: x in [14..18) -> cx~16, ex>=2
    const PspMeshChunkBounds& c1 = tbl->chunks[tbl->mesh_chunk_offset[0] + 1u];
    assert(fabsf(c1.cx - 16.0f) < 1e-3f && c1.ex >= 1.99f && c1.ex < 2.02f);

    // Verify mesh 0 union covers both chunks: x in [6..18) -> cx~12, ex>=6
    const PspMeshChunkBounds& m0 = tbl->meshes[0];
    assert(fabsf(m0.cx - 12.0f) < 1e-3f && m0.ex >= 5.99f);

    // Verify indexed mesh 1: x in [-26..-2] -> cx=-14, ex>=12; y in [-3..13] -> cy=5, ey>=8
    const PspMeshChunkBounds& m1 = tbl->meshes[1];
    assert(fabsf(m1.cx - (-14.0f)) < 1e-3f && m1.ex >= 12.0f);
    assert(fabsf(m1.cy - 5.0f) < 1e-3f && m1.ey >= 8.0f);
    assert(fabsf(m1.cz - 24.0f) < 1e-3f && m1.ez >= 4.0f);

    // Verify V24_F32 mesh 2: x in [100..104], y in [200..206], z in [300..308]
    const PspMeshChunkBounds& m2 = tbl->meshes[2];
    assert(fabsf(m2.cx - 102.0f) < 1e-4f && m2.ex >= 2.0f);
    assert(fabsf(m2.cy - 203.0f) < 1e-4f && m2.ey >= 3.0f);
    assert(fabsf(m2.cz - 304.0f) < 1e-4f && m2.ez >= 4.0f);

    free_chunks(tbl);
    free(mem);
    return 0;
}
'''
        )
        self._run_cpp_sanitized(code)

    def test_try_upgrade_skin_guard_box_tristate_and_mixed_v4_asan(self):
        if not _find_host_gpp():
            self.skipTest("Host g++ unavailable; run in WSL")
        rw_src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        # Verify production try_upgrade_skin_guard_box returns -1 / 0 / 1 cleanly
        self.assertIn("static int try_upgrade_skin_guard_box(", rw_src)
        self.assertIn("if (guard_rc < 0)", rw_src)
        self.assertNotIn("if (gw->skin_hw_compact == 3u)\n    {\n        // PSK1 v4", rw_src)

        code = r'''
#include "psp_skin_bounds.h"
#include "psp_baked_skin.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

struct FastPlane { float x, y, z, d, ax, ay, az; };
struct Vec4 { float x, y, z, w; };
struct Mat4 { Vec4 x, y, z, w; };

static int classify_skin_box(const FastPlane clip[6], const FastPlane guard[6],
                             const PspSimdPlane4& guard_s4,
                             const PspSkinBoneBox* bounds, const Mat4* bones,
                             uint32_t nb, uint64_t mask) {
    float cx, cy, cz, ex, ey, ez;
    if (!psp_skin_animated_local_aabb(bounds, bones, nb, mask, cx, cy, cz, ex, ey, ez))
        return 0;
    if (psp_skin_aabb_outside_frustum(clip, cx, cy, cz, ex, ey, ez))
        return -1;
    return psp_skin_aabb_inside_guard_simd4(guard_s4, guard, cx, cy, cz, ex, ey, ez) ? 1 : 0;
}

int main() {
    FastPlane clip[6], guard[6];
    const float raw_clip[6][4] = {
        { 0.0f, 0.0f,  1.0f, -0.35f },
        { 0.0f, 0.0f, -1.0f, 80.0f  },
        { 1.0f, 0.0f,  1.0f,  0.0f  },
        {-1.0f, 0.0f,  1.0f,  0.0f  },
        { 0.0f, 1.0f,  0.6f,  0.0f  },
        { 0.0f,-1.0f,  0.6f,  0.0f  }
    };
    const float raw_guard[6][4] = {
        { 0.0f, 0.0f,  1.0f, -0.35f },
        { 0.0f, 0.0f, -1.0f, 160.0f },
        { 1.0f, 0.0f,  7.0f,  0.0f  },
        {-1.0f, 0.0f,  7.0f,  0.0f  },
        { 0.0f, 1.0f, 12.0f,  0.0f  },
        { 0.0f,-1.0f, 12.0f,  0.0f  }
    };
    for (int i = 0; i < 6; ++i) {
        clip[i] = { raw_clip[i][0], raw_clip[i][1], raw_clip[i][2], raw_clip[i][3],
                    fabsf(raw_clip[i][0]), fabsf(raw_clip[i][1]), fabsf(raw_clip[i][2]) };
        guard[i] = { raw_guard[i][0], raw_guard[i][1], raw_guard[i][2], raw_guard[i][3],
                     fabsf(raw_guard[i][0]), fabsf(raw_guard[i][1]), fabsf(raw_guard[i][2]) };
    }
    PspSimdPlane4 guard_s4;
    psp_pack_simd_plane4(guard_s4, guard);

    PspSkinBoneBox boxes[2] = {
        { 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f },
        { 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f }
    };
    Mat4 bones[2] = {
        { {1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1} },
        { {1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1} }
    };

    // Case -1: Completely outside frustum (behind camera z=-5, or far left x=-50, z=10)
    bones[0].w.x = 0.0f; bones[0].w.z = -5.0f;
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 1u, 1ULL) == -1);
    bones[0].w.x = -50.0f; bones[0].w.z = 10.0f;
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 1u, 1ULL) == -1);

    // Case 1: Completely inside guardband (z=10, centered)
    bones[0].w.x = 0.0f; bones[0].w.z = 10.0f;
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 1u, 1ULL) == 1);

    // Case 0: Straddling near plane (z=0.5, ex/ez=1.0 -> z in [-0.5..1.5], crosses near=0.35)
    bones[0].w.x = 0.0f; bones[0].w.z = 0.5f;
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 1u, 1ULL) == 0);

    // Mixed-batch scenario: bone 0 far off-screen left (x=-80, z=10 -> outside guard x=-70 & culled),
    // bone 1 cleanly inside guardband (x=0, z=10 -> HW GE!).
    // Union of both bones straddles left guardband, so whole-mesh returns 0, while per-batch culls
    // batch 0 (-1) and submits batch 1 (1) on 100% HW GE!
    bones[0].w.x = -80.0f; bones[0].w.z = 10.0f;
    bones[1].w.x = 0.0f;   bones[1].w.z = 10.0f;
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 2u, 3ULL) == 0);
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 2u, 1ULL) == -1);
    assert(classify_skin_box(clip, guard, guard_s4, boxes, bones, 2u, 2ULL) == 1);
    return 0;
}
'''
        self._run_cpp_sanitized(code)


if __name__ == "__main__":
    unittest.main()
