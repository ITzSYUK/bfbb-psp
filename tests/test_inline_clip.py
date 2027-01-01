"""Differential ASan/UBSan tests comparing psp_inline_clip.h against reference bf_clip_triangles_masked."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InlineClipTests(unittest.TestCase):
    def test_inline_psp1_and_bf_clippers_match_reference_under_sanitizers(self):
        if not shutil.which("g++") or not shutil.which("gcc"):
            self.skipTest("Host GCC/G++ unavailable; run in WSL")
        code = r'''
#include "psp_inline_clip.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned rng = 0x5EED1234u;
static float randf(float lo, float hi) {
    rng = rng * 1664525u + 1013904223u;
    return lo + (hi - lo) * ((float)(rng >> 8) / 16777216.0f);
}

static unsigned outcode_bf(const BfPlane planes[6], unsigned mask, const BfVertex& v) {
    unsigned r = 0;
    for (unsigned p = 0; p < 6; ++p) {
        if ((mask & (1u << p)) && (planes[p].x * v.x + planes[p].y * v.y + planes[p].z * v.z + planes[p].d) < 0.0f)
            r |= (1u << p);
    }
    return r;
}

static void assert_verts_match(const BfVertex* a, int na, const BfVertex* b, size_t nb) {
    assert(na >= 0 && (size_t)na == nb);
    for (int i = 0; i < na; ++i) {
        assert(fabsf(a[i].x - b[i].x) <= 1e-6f);
        assert(fabsf(a[i].y - b[i].y) <= 1e-6f);
        assert(fabsf(a[i].z - b[i].z) <= 1e-6f);
        assert(fabsf(a[i].u - b[i].u) <= 1e-6f);
        assert(fabsf(a[i].v - b[i].v) <= 1e-6f);
        assert(a[i].color == b[i].color);
    }
}

int main() {
    BfPlane planes[6];
    float eye[3] = {1.5f, -2.0f, 3.0f};
    bf_camera_planes(planes, eye, 0.35f, -0.15f, 1.2f, 0.8f, 0.35f, 200.0f);

    const unsigned masks[] = {0x00u, 0x01u, 0x04u, 0x08u, 0x10u, 0x20u, 0x05u, 0x1Du, 0x3Du, 0x3Fu};
    for (unsigned mi = 0; mi < sizeof(masks) / sizeof(masks[0]); ++mi) {
        const unsigned mask = masks[mi];
        for (int trial = 0; trial < 1500; ++trial) {
            PspGuVertex28 sv[3];
            BfVertex bv[3];
            for (int k = 0; k < 3; ++k) {
                sv[k].u = randf(-2.0f, 2.0f);
                sv[k].v = randf(-2.0f, 2.0f);
                sv[k].r = (uint8_t)(rng & 0xFFu);
                sv[k].g = (uint8_t)((rng >> 8) & 0xFFu);
                sv[k].b = (uint8_t)((rng >> 16) & 0xFFu);
                sv[k].a = (uint8_t)((rng >> 24) & 0xFFu);
                sv[k].nx = 0; sv[k].ny = 127; sv[k].nz = 0; sv[k].pad = 0;
                // Bias coordinates around eye & frustum planes to hit clipping paths heavily
                sv[k].x = eye[0] + randf(-8.0f, 8.0f);
                sv[k].y = eye[1] + randf(-8.0f, 8.0f);
                sv[k].z = eye[2] + randf(-8.0f, 8.0f);
                psp_copy_psp1_to_bf(sv[k], bv[k]);
            }

            // Reference
            BfVertex ref_out[32];
            BfClipStats stats;
            int ref_n = bf_clip_triangles_masked(planes, mask, bv, 3, ref_out, 32, &stats);
            assert(ref_n >= 0);

            // 1. Direct PspGuVertex28 masked clipper using exact triangle outcode
            unsigned tmask = outcode_bf(planes, mask, bv[0]) | outcode_bf(planes, mask, bv[1]) | outcode_bf(planes, mask, bv[2]);
            unsigned all_out = outcode_bf(planes, mask, bv[0]) & outcode_bf(planes, mask, bv[1]) & outcode_bf(planes, mask, bv[2]);
            BfVertex psp1_out[32];
            uint32_t psp1_clipped = 0;
            size_t psp1_n = 0;
            if (!all_out) {
                psp1_n = psp_clip_psp1_tri_masked_to_bf(planes, tmask, sv[0], sv[1], sv[2], psp1_out, 32, psp1_clipped);
            }
            assert_verts_match(ref_out, ref_n, psp1_out, psp1_n);

            // 2. Direct PspGuVertex28 masked clipper with full mask (early outcode/reject inside)
            BfVertex psp1_full_out[32];
            uint32_t full_clipped = 0;
            size_t full_n = psp_clip_psp1_tri_masked_to_bf(planes, mask, sv[0], sv[1], sv[2], psp1_full_out, 32, full_clipped);
            assert_verts_match(ref_out, ref_n, psp1_full_out, full_n);

            // 3. Inline BfVertex batch clipper
            BfVertex bf_out[32];
            uint32_t bf_clipped = 0;
            int bf_n = psp_clip_bf_triangles_masked_inline(planes, mask, bv, 3, bf_out, 32, bf_clipped);
            assert_verts_match(ref_out, ref_n, bf_out, (size_t)bf_n);
            assert(bf_clipped == stats.clipped);
        }
    }

    // Batch capacity error check in inline BfVertex clipper
    BfVertex batch[12];
    for (int i = 0; i < 12; ++i) {
        batch[i].x = eye[0] + (i % 3); batch[i].y = eye[1] + (i / 3); batch[i].z = eye[2] + 5.0f;
        batch[i].u = 0.0f; batch[i].v = 0.0f; batch[i].color = 0xFFFFFFFFu;
    }
    BfVertex small_out[6];
    uint32_t c = 0;
    assert(psp_clip_bf_triangles_masked_inline(planes, 0x3Du, batch, 12, small_out, 6, c) == -1);
    puts("inline clip passed");
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            vc_obj = d / "view_clip.o"
            r_c = subprocess.run(
                ["gcc", "-std=c99", "-O2", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-c", str(ROOT / "src/core/view_clip.c"), "-I", str(ROOT / "src/core"), "-o", str(vc_obj)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_c.returncode, 0, r_c.stderr)
            exe = d / "test_inline_clip"
            src_cpp = d / "test_inline_clip.cpp"
            src_cpp.write_text(code, encoding="utf-8")
            r_cpp = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-I", str(ROOT / "src/core"), "-I", str(ROOT / "src/port/include"),
                 str(src_cpp), str(vc_obj), "-lm", "-o", str(exe)],
                capture_output=True, text=True, errors="replace",
            )
            self.assertEqual(r_cpp.returncode, 0, r_cpp.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, errors="replace")
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn("inline clip passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
