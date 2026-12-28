"""Verify safe Allegrex VFPU math contract, host fallback parity, and global bone-slot cache."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VfpuMathTests(unittest.TestCase):
    def test_vfpu_header_has_no_hazard_instructions(self):
        src = (ROOT / "src/port/include/psp_vfpu.h").read_text(encoding="utf-8")
        # Strip C/C++ comments before checking inline asm mnemonics.
        stripped = re.sub(r"//.*", "", src)
        stripped = re.sub(r"/\*.*?\*/", "", stripped, flags=re.S)
        for forbidden in ("ulv.q", "lvl.q", "lvr.q", "usv.q", "vcmp", "mfvc"):
            self.assertNotIn(forbidden, stripped, f"Forbidden VFPU hazard mnemonic: {forbidden}")
        self.assertIn("vmmul.q M200, M000, M100", stripped)
        self.assertIn("vzero.t R003", stripped)
        self.assertIn("vone.s S033", stripped)
        self.assertIn("vzero.t R103", stripped)
        self.assertIn("vone.s S133", stripped)

    def test_vfpu_host_fallback_and_simd4_cull_parity_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        rw_src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        cull_start = rw_src.index("inline int classify_chunk_fast(")
        cull_end = rw_src.index("// Recorder for dual-pass UV-animated")
        cull_code = rw_src[cull_start:cull_end]
        code = r'''
#include "psp_vfpu.h"
#include "psp_skin_bounds.h"
#include "psp_scratchpad.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

int g_psp_vfpu_enabled = 0;
struct PspFastPlane { float x, y, z, d, ax, ay, az; };
struct PspMeshChunkBounds { float cx, cy, cz, ex, ey, ez; };
static PspFastPlane s_fast_guard_planes[6];

''' + cull_code + r'''

static uint32_t rng = 0xCAFEBABEu;
static float frand(float lo, float hi) {
    rng = rng * 1664525u + 1013904223u;
    return lo + (hi - lo) * ((float)(rng >> 8) / 16777216.0f);
}

static void ref_xmat4x3_mul(float out[16], const float a[16], const float b[16]) {
    float vx = a[12] * b[0] + a[13] * b[4] + a[14] * b[8] + b[12];
    float vy = a[12] * b[1] + a[13] * b[5] + a[14] * b[9] + b[13];
    float vz = a[12] * b[2] + a[13] * b[6] + a[14] * b[10] + b[14];
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c]
                           + a[r * 4 + 1] * b[1 * 4 + c]
                           + a[r * 4 + 2] * b[2 * 4 + c];
        }
    }
    out[12] = vx; out[13] = vy; out[14] = vz;
}

int main() {
    assert(sizeof(PspScratchpadRam) <= PSP_SCRATCHPAD_BYTES);
    assert((offsetof(PspScratchpadRam, simd_clip) & 15u) == 0u);
    assert((offsetof(PspScratchpadRam, simd_guard) & 15u) == 0u);
    assert((offsetof(PspScratchpadRam, simd_local_clip) & 15u) == 0u);
    assert((offsetof(PspScratchpadRam, simd_local_guard) & 15u) == 0u);

    // Verify row-vector xMat4x3Mul scalar helper including aliasing and NaN flags words.
    for (int i = 0; i < 1000; ++i) {
        float a[16], b[16], got[16], ref[16];
        for (int k = 0; k < 16; ++k) {
            a[k] = frand(-10.0f, 10.0f);
            b[k] = frand(-10.0f, 10.0f);
            got[k] = 0.0f;
            ref[k] = 0.0f;
        }
        const uint32_t nan_bits = 0x7FC01234u;
        memcpy(&a[3], &nan_bits, 4); memcpy(&a[7], &nan_bits, 4);
        memcpy(&a[11], &nan_bits, 4); memcpy(&a[15], &nan_bits, 4);
        memcpy(&got[3], &nan_bits, 4);
        ref_xmat4x3_mul(ref, a, b);
        psp_scalar_xmat4x3_mul(got, a, b);
        for (int k = 0; k < 16; ++k) {
            if ((k & 3) == 3) continue;
            assert(fabsf(got[k] - ref[k]) < 1e-4f);
        }
        uint32_t flag_check = 0;
        memcpy(&flag_check, &got[3], 4);
        assert(flag_check == nan_bits);
    }

    // Verify 4-plane SoA classify_chunk_fast_simd4 & is_chunk_outside_masked_simd4 parity.
    PspFastPlane clip[6], guard[6];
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
        clip[i].x = raw_clip[i][0]; clip[i].y = raw_clip[i][1]; clip[i].z = raw_clip[i][2]; clip[i].d = raw_clip[i][3];
        clip[i].ax = fabsf(clip[i].x); clip[i].ay = fabsf(clip[i].y); clip[i].az = fabsf(clip[i].z);
        guard[i].x = raw_guard[i][0]; guard[i].y = raw_guard[i][1]; guard[i].z = raw_guard[i][2]; guard[i].d = raw_guard[i][3];
        guard[i].ax = fabsf(guard[i].x); guard[i].ay = fabsf(guard[i].y); guard[i].az = fabsf(guard[i].z);
        s_fast_guard_planes[i] = guard[i];
    }
    PspSimdPlane4 clip_s4, guard_s4;
    psp_pack_simd_plane4(clip_s4, clip);
    psp_pack_simd_plane4(guard_s4, guard);

    PspChunkTestCtx ctx = { &clip_s4, clip, guard };
    for (int i = 0; i < 10000; ++i) {
        float cx = frand(-40.0f, 40.0f), cy = frand(-25.0f, 25.0f), cz = frand(-10.0f, 100.0f);
        float ex = frand(0.0f, 12.0f), ey = frand(0.0f, 12.0f), ez = frand(0.0f, 12.0f);
        PspMeshChunkBounds b = { cx, cy, cz, ex, ey, ez };
        unsigned c1 = 0, g1 = 0;
        int r1 = classify_chunk_fast(clip, guard, cx, cy, cz, ex, ey, ez, c1, g1);
        int r2_pk = classify_chunk_fast_simd4_packed(&ctx, &b);
        int r2 = r2_pk < 0 ? -1 : (((r2_pk >> 8) & 0x3Fu) == 0u ? 1 : 0);
        assert(r1 == r2);
        if (r1 >= 0) assert(c1 == ((unsigned)r2_pk & 0x3Fu) && g1 == (((unsigned)r2_pk >> 8) & 0x3Fu));

        unsigned mask = (unsigned)(i & 0x3F);
        // Valid parent mask invariant: any plane violated by a child must be set in its parent.
        // Also verify that even with arbitrary masks, VFPU never falsely culls a frustum-visible box.
        unsigned valid_mask = (r1 >= 0) ? (mask | c1) : mask;
        unsigned pm_g = (valid_mask & 0x3Du);
        unsigned cm1 = 0, gm1 = 0;
        int m1 = classify_chunk_masked(clip, guard, cx, cy, cz, ex, ey, ez, valid_mask, pm_g, cm1, gm1);
        int m2_pk = classify_chunk_masked_packed(&ctx, &b, valid_mask | (pm_g << 8));
        int m2 = m2_pk < 0 ? -1 : (((m2_pk >> 8) & 0x3Fu) == 0u ? 1 : 0);
        if (r1 >= 0) {
            assert(m1 == m2 && m2 >= 0);
            assert(cm1 == ((unsigned)m2_pk & 0x3Fu) && gm1 == (((unsigned)m2_pk >> 8) & 0x3Fu));
        } else if (m2 >= 0) {
            assert(m1 == m2 && cm1 == ((unsigned)m2_pk & 0x3Fu) && gm1 == (((unsigned)m2_pk >> 8) & 0x3Fu));
        }

        bool out1 = is_chunk_outside_masked(clip, cx, cy, cz, ex, ey, ez, valid_mask);
        bool out2 = is_chunk_outside_masked_simd4_packed(&ctx, &b, valid_mask);
        if (r1 >= 0) assert(!out1 && !out2);
        else if (!out2) assert(!out1);

        assert(psp_skin_aabb_inside_guard(guard, cx, cy, cz, ex, ey, ez) ==
               psp_skin_aabb_inside_guard_simd4(guard_s4, guard, cx, cy, cz, ex, ey, ez));
    }
    // Verify 8-chunk batch classifier parity with valid superchunk->child parent masks.
    for (int trial = 0; trial < 256; ++trial) {
        PspMeshChunkBounds batch[8];
        int16_t out[8];
        float uminx = 1e9f, uminy = 1e9f, uminz = 1e9f;
        float umaxx = -1e9f, umaxy = -1e9f, umaxz = -1e9f;
        float pcx = frand(-30.0f, 30.0f), pcy = frand(-20.0f, 20.0f), pcz = frand(-5.0f, 95.0f);
        for (int k = 0; k < 8; ++k) {
            batch[k].cx = pcx + frand(-6.0f, 6.0f); batch[k].cy = pcy + frand(-6.0f, 6.0f); batch[k].cz = pcz + frand(-6.0f, 6.0f);
            batch[k].ex = frand(0.1f, 3.0f);        batch[k].ey = frand(0.1f, 3.0f);        batch[k].ez = frand(0.1f, 3.0f);
            if (batch[k].cx - batch[k].ex < uminx) uminx = batch[k].cx - batch[k].ex;
            if (batch[k].cy - batch[k].ey < uminy) uminy = batch[k].cy - batch[k].ey;
            if (batch[k].cz - batch[k].ez < uminz) uminz = batch[k].cz - batch[k].ez;
            if (batch[k].cx + batch[k].ex > umaxx) umaxx = batch[k].cx + batch[k].ex;
            if (batch[k].cy + batch[k].ey > umaxy) umaxy = batch[k].cy + batch[k].ey;
            if (batch[k].cz + batch[k].ez > umaxz) umaxz = batch[k].cz + batch[k].ez;
        }
        PspMeshChunkBounds parent = {
            0.5f * (uminx + umaxx), 0.5f * (uminy + umaxy), 0.5f * (uminz + umaxz),
            0.5f * (umaxx - uminx), 0.5f * (umaxy - uminy), 0.5f * (umaxz - uminz)
        };
        int pres = classify_chunk_fast_simd4_packed(&ctx, &parent);
        if (pres < 0) continue;
        unsigned p_cm = (unsigned)pres & 0x3Fu;
        unsigned p_gm = ((unsigned)pres >> 8) & 0x3Fu;
        classify_child_chunks_batch(&ctx, batch, 8u, (unsigned)pres, out);
        for (int k = 0; k < 8; ++k) {
            unsigned cm1 = 0, gm1 = 0;
            int m1 = classify_chunk_masked(clip, guard, batch[k].cx, batch[k].cy, batch[k].cz,
                                           batch[k].ex, batch[k].ey, batch[k].ez, p_cm, p_gm, cm1, gm1);
            int m2 = out[k] < 0 ? -1 : (((out[k] >> 8) & 0x3Fu) == 0u ? 1 : 0);
            assert(m1 == m2);
            if (m1 >= 0) assert(cm1 == ((unsigned)out[k] & 0x3Fu) && gm1 == (((unsigned)out[k] >> 8) & 0x3Fu));
        }
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "test_vfpu.cpp"
            exe = Path(tmp) / "test_vfpu"
            cpp.write_text(code, encoding="utf-8")
            p = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)

    def test_global_bone_slot_cache_cross_atomic_and_invalidation_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        rw_src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        start = rw_src.index("struct PspGuBoneSlotCache")
        end = rw_src.index("// Cross-frame bone matrix cache")
        up_start = rw_src.index("static __attribute__((noinline)) void upload_gu_bone_slot_miss(")
        up_end = rw_src.index("\nstruct PspAsyncGeSyncFn", up_start)
        cache_code = rw_src[start:end] + "\n" + rw_src[up_start:up_end]
        code = r'''
#include "psp_hw_safety.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
static const float PSP_BAKED_SKIN_V4_POS_SCALE = 16.0f;
struct RwMatrix { float m[16]; };
struct ScePspFVector4 { float x, y, z, w; };
struct ScePspFMatrix4 { ScePspFVector4 x, y, z, w; };
struct Stats { unsigned skin_bone_uploads, skin_bone_reuses; } s_cur_stats = {};
static unsigned gu_calls = 0;
static float gu_last_val[8] = {};
static bool gu_last_scale16[8] = {};
bool psp_ge_emit_bone_matrix_trusted_ex(unsigned slot, const float* mat16, bool scale16) {
    assert(slot < 8);
    assert(psp_ge_matrix_is_finite_raw(mat16));
    gu_calls++;
    gu_last_val[slot] = mat16[12];
    gu_last_scale16[slot] = scale16;
    return true;
}
bool psp_ge_emit_bone_matrix_trusted(unsigned slot, const float* mat16) {
    return psp_ge_emit_bone_matrix_trusted_ex(slot, mat16, false);
}
bool psp_ge_emit_bone_batch_trusted(const uint8_t* slots, const float* const* mats, unsigned count) {
    assert(count <= 8);
    for (unsigned i = 0; i < count; ++i) {
        if (!psp_ge_emit_bone_matrix_trusted(slots[i], mats[i])) return false;
    }
    return true;
}
''' + cache_code + r'''
int main() {
    RwMatrix hierA[4] = {}, hierB[4] = {}, invA[4] = {};
    ScePspFMatrix4 mats[4] = {};
    for (int i = 0; i < 4; ++i) mats[i].w.x = (float)(10 + i);
    invalidate_gu_bone_slots();
    bump_bone_mat_epoch(0); bump_bone_mat_epoch(1); bump_bone_mat_epoch(2);

    // First atomic uploads slots 0, 1, 2
    upload_gu_bone_slot(0, 0, hierA, invA, true, &mats[0]);
    upload_gu_bone_slot(1, 1, hierA, invA, true, &mats[1]);
    upload_gu_bone_slot(2, 2, hierA, invA, true, &mats[2]);
    assert(gu_calls == 3 && s_cur_stats.skin_bone_uploads == 3 && s_cur_stats.skin_bone_reuses == 0);

    // Sibling sub-atomic sharing (hierA, invA) hits all 3 slots!
    upload_gu_bone_slot(0, 0, hierA, invA, true, &mats[0]);
    upload_gu_bone_slot(1, 1, hierA, invA, true, &mats[1]);
    upload_gu_bone_slot(2, 2, hierA, invA, true, &mats[2]);
    assert(gu_calls == 3 && s_cur_stats.skin_bone_reuses == 3);

    // Recomputing bone 1 invalidates only slot 1
    mats[1].w.x = 99.0f;
    bump_bone_mat_epoch(1);
    upload_gu_bone_slot(0, 0, hierA, invA, true, &mats[0]);
    upload_gu_bone_slot(1, 1, hierA, invA, true, &mats[1]);
    assert(gu_calls == 4 && gu_last_val[1] == 99.0f && s_cur_stats.skin_bone_reuses == 4);

    // Switching hierarchy misses
    upload_gu_bone_slot(0, 0, hierB, invA, true, &mats[0]);
    assert(gu_calls == 5);

    // bake_model_ltm (allow_reuse=false) forces upload and clears slot validity
    upload_gu_bone_slot(0, 0, hierB, invA, false, &mats[0]);
    assert(gu_calls == 6);
    upload_gu_bone_slot(0, 0, hierB, invA, true, &mats[0]);
    assert(gu_calls == 7);

    // Mid-frame flush invalidates all slots
    invalidate_gu_bone_slots();
    upload_gu_bone_slot(0, 0, hierB, invA, true, &mats[0]);
    assert(gu_calls == 8 && !gu_last_scale16[0]);

    // Switching want_state between 1 (f32/w8) and 2 (q16 scale16) re-uploads and caches independently
    upload_gu_bone_slot(0, 0, hierB, invA, true, &mats[0], 2u);
    assert(gu_calls == 9 && gu_last_scale16[0]);
    upload_gu_bone_slot(0, 0, hierB, invA, true, &mats[0], 2u);
    assert(gu_calls == 9);
    upload_gu_bone_slot(0, 0, hierB, invA, true, &mats[0], 1u);
    assert(gu_calls == 10 && !gu_last_scale16[0]);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "test_bone_cache.cpp"
            exe = Path(tmp) / "test_bone_cache"
            cpp.write_text(code, encoding="utf-8")
            p = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)


if __name__ == "__main__":
    unittest.main()
