"""Tests for compact PSP GE hardware skinning (GU_WEIGHT_8BIT + 16-bit UV/XYZ) and PSK1 v2."""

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


class TestCompactSkin(unittest.TestCase):
    def test_layout_matches_ge_alignment(self) -> None:
        expected = {
            1: (2, 8, 12, 20),
            2: (2, 8, 12, 20),
            3: (4, 8, 12, 20),
            4: (4, 8, 12, 20),
            5: (6, 12, 16, 24),
            6: (6, 12, 16, 24),
            7: (8, 12, 16, 24),
            8: (8, 12, 16, 24),
        }
        for nb, exp in expected.items():
            self.assertEqual(pg._skin_compact_layout(nb), exp)

    def test_weight_quantization_sums_to_128(self) -> None:
        cases = [
            [1.0],
            [0.0, 1.0, 0.0],
            [0.333333, 0.333333, 0.333334],
            [0.125, 0.125, 0.125, 0.125, 0.125, 0.125, 0.125, 0.125],
            [0.7, 0.2, 0.07, 0.03],
            [0.0, 0.0, 0.0],
        ]
        for w in cases:
            q = pg._quantize_weights_u8(w)
            self.assertEqual(len(q), len(w))
            self.assertEqual(sum(q), 128)
            self.assertTrue(all(0 <= x <= 128 for x in q))

    def test_cpp_compact_skin_and_psk1_v2_asan(self) -> None:
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ unavailable")

        # Build a realistic 10-bone PSK1 v2 chunk in Python and validate with C++ ASan/UBSan
        num_bones = 10
        inv_mats = bytearray()
        for _ in range(num_bones):
            inv_mats.extend(struct.pack(
                "<3fI3fI3fI3fI",
                1.0, 0.0, 0.0, 0,
                0.0, 1.0, 0.0, 0,
                0.0, 0.0, 1.0, 0,
                0.0, 0.0, 0.0, 0,
            ))
        verts = [(float(i) * 0.3 - 1.5, float(i % 3) * 0.4 + 0.5, -0.25 + 0.1 * i) for i in range(12)]
        uvs = [(float(i) * 0.25 - 0.5, float(i % 4) * 0.5) for i in range(12)]
        cols = [(255, 220, 180, 255)] * 12
        nrms = [(0.0, 1.0, 0.0)] * 12
        vidx = [(i % num_bones, (i + 1) % num_bones, 0, 0) for i in range(12)]
        vwgt = [(0.75, 0.25, 0.0, 0.0) for _ in range(12)]
        tris = [(0, 1, 2, 0), (3, 4, 5, 0), (6, 7, 8, 0), (9, 10, 11, 0)]

        psk_v2 = pg._build_psp_baked_skin_chunk(
            num_bones=num_bones,
            inv_matrices=bytes(inv_mats),
            verts=verts,
            uvs=uvs,
            colors=cols,
            normals=nrms,
            geom_flags=0x28,
            has_prelit=True,
            has_normals=True,
            vert_indices=vidx,
            vert_weights=vwgt,
            all_tris=tris,
            mat_alphas=[255],
            version=pg.RW_DEFAULT_VERSION,
            compact=True,
        )
        self.assertIsNotNone(psk_v2)
        psk_raw = psk_v2[12:]
        self.assertEqual(struct.unpack_from("<I", psk_raw, 4)[0], pg.PSP_BAKED_SKIN_VERSION_COMPACT)

        cpp_src = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include "psp_baked_skin.h"

struct Vec4 { float x, y, z, w; };
struct Mat4 { Vec4 x, y, z, w; };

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
    if (argc < 2) return 10;
    // 1. Verify layout & alignment for nb=1..8 (compact 16-bit and W8+float32)
    const uint32_t exp_stride[9] = {0, 20, 20, 20, 20, 24, 24, 24, 24};
    const uint32_t exp_w8_tail[9] = {0, 4, 4, 4, 4, 8, 8, 8, 8};
    const uint32_t exp_w8_stride[9] = {0, 28, 28, 28, 28, 32, 32, 32, 32};
    for (uint32_t nb = 1; nb <= 8; ++nb) {
        if (psp_skin_compact_stride(nb) != exp_stride[nb]) return 11;
        if ((psp_skin_compact_uv_off(nb) & 1u) != 0u) return 12;
        if ((psp_skin_compact_col_off(nb) & 3u) != 0u) return 13;
        if ((psp_skin_compact_pos_off(nb) & 3u) != 0u) return 14;
        if (psp_skin_w8_tail_off(nb) != exp_w8_tail[nb]) return 24;
        if ((psp_skin_w8_tail_off(nb) & 3u) != 0u) return 25;
        if (psp_skin_w8_stride(nb) != exp_w8_stride[nb]) return 26;
    }

    // 2. Verify quantized bone matrix + quantized vertex equivalence
    const float pts[6] = { -1.23f, 2.45f, -0.67f,  3.12f, -0.88f, 1.91f };
    const float uvs[4] = { -0.75f, 1.25f,  2.50f, -1.50f };
    PspGuQuant16 q;
    if (!psp_skin_compute_quant(pts, 3, uvs, 2, 2, q)) return 15;

    Mat4 bm0 = { {0.8f, 0.6f, 0.0f, 0}, {-0.6f, 0.8f, 0.0f, 0}, {0.0f, 0.0f, 1.0f, 0}, {5.0f, -2.0f, 3.0f, 1.0f} };
    Mat4 bm1 = { {1.0f, 0.0f, 0.0f, 0}, {0.0f, 0.0f, 1.0f, 0}, {0.0f, -1.0f, 0.0f, 0}, {-1.0f, 4.0f, 2.0f, 1.0f} };
    Mat4 qm0, qm1;
    psp_skin_quantize_bone_mat(bm0, q, qm0);
    psp_skin_quantize_bone_mat(bm1, q, qm1);

    float wf[3] = { 0.625f, 0.375f, 0.0f };
    uint8_t vbuf[24];
    psp_skin_pack_compact_vert(vbuf, 3, wf, uvs[0], uvs[1], 0xAABBCCDDu, pts[0], pts[1], pts[2], q);
    if ((int)vbuf[0] + (int)vbuf[1] + (int)vbuf[2] != 128) return 16;

    const int16_t* pos = (const int16_t*)(vbuf + psp_skin_compact_pos_off(3));
    const float qx = pos[0] / 32768.0f, qy = pos[1] / 32768.0f, qz = pos[2] / 32768.0f;
    const float w0 = vbuf[0] / 128.0f, w1 = vbuf[1] / 128.0f;

    auto mul = [](const Mat4& m, float x, float y, float z, float out[3]) {
        out[0] = m.x.x * x + m.y.x * y + m.z.x * z + m.w.x;
        out[1] = m.x.y * x + m.y.y * y + m.z.y * z + m.w.y;
        out[2] = m.x.z * x + m.y.z * y + m.z.z * z + m.w.z;
    };
    float ref0[3], ref1[3], got0[3], got1[3];
    mul(bm0, pts[0], pts[1], pts[2], ref0);
    mul(bm1, pts[0], pts[1], pts[2], ref1);
    mul(qm0, qx, qy, qz, got0);
    mul(qm1, qx, qy, qz, got1);
    for (int k = 0; k < 3; ++k) {
        float r = wf[0] * ref0[k] + wf[1] * ref1[k];
        float g = w0 * got0[k] + w1 * got1[k];
        if (fabsf(r - g) > 0.002f) return 17 + k;
    }

    // 3. Validate Python-generated PSK1 v2 binary blob
    auto raw = load_file(argv[1]);
    void* mem = nullptr;
    if (posix_memalign(&mem, 16, raw.size()) != 0 || !mem) return 20;
    memcpy(mem, raw.data(), raw.size());
    if (!psp_baked_skin_valid(mem, (uint32_t)raw.size(), 10, 12, 1)) { free(mem); return 21; }
    const PspGuQuant16* bq = psp_baked_skin_quant(mem);
    if (!bq || bq->pos_scale <= 0.0f || bq->uv_scale <= 0.0f) { free(mem); return 22; }
    // Corrupt quant -> must fail
    PspGuQuant16* mq = (PspGuQuant16*)((uint8_t*)mem + sizeof(PspBakedSkinHeader));
    mq->uv_scale = -1.0f;
    if (psp_baked_skin_valid(mem, (uint32_t)raw.size(), 10, 12, 1)) { free(mem); return 23; }
    free(mem);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            f_psk = tdp / "psk_v2.bin"
            f_psk.write_bytes(psk_raw)
            src = tdp / "test_skin.cpp"
            exe = tdp / "test_skin"
            src.write_text(cpp_src, encoding="utf-8")
            cmd = [
                compiler, "-std=c++11", "-O2", "-Wall", "-Wextra",
                "-fsanitize=address,undefined",
                f"-I{ROOT / 'src' / 'port' / 'include'}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe), str(f_psk)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"ASan test failed (rc={run.returncode}):\n{run.stderr}")


if __name__ == "__main__":
    unittest.main()
