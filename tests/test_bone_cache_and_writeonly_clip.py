"""ASan/UBSan & contract tests for exact bone cache, NPC throttle safety, and write-only s_clip_buf."""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC_ROOT = ROOT / "external" / "bfbb-zcanann"
sys.path.insert(0, str(ROOT / "tools"))
import build_port  # noqa: E402


class TestBoneCacheAndWriteOnlyClip(unittest.TestCase):
    def test_bone_cache_and_update_lod_safety_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "psp_bone_cache.h"
#include "psp_update_lod.h"

struct Vec3 { float x, y, z; };
struct RwMat { Vec3 right; uint32_t flags; Vec3 up; uint32_t pad1; Vec3 at; uint32_t pad2; Vec3 pos; uint32_t pad3; };
struct PspMat { float m[16]; };

static RwMat make_rw(float base) {
    RwMat r;
    memset(&r, 0, sizeof(r));
    r.right.x = 1.0f + base; r.up.y = 1.0f; r.at.z = 1.0f;
    r.pos.x = base * 2.0f; r.pos.y = base * 3.0f; r.pos.z = base * 4.0f;
    return r;
}

static PspMat make_psp(float base) {
    PspMat p;
    for (int i = 0; i < 16; ++i) p.m[i] = base + (float)i * 0.1f;
    return p;
}

int main() {
    // 1. Exact bone cache tests (16 slots x <=12 bones, 13.25 KiB < 16 KiB L1 D-cache)
    assert(PSP_BONE_CACHE_SLOTS == 16u && PSP_BONE_CACHE_MAX_BONES == 12u);
    PspBoneCacheSlot<PspMat> slots_arr[PSP_BONE_CACHE_SLOTS];
    assert(sizeof(slots_arr) < 16384u);
    PspBoneCacheSlot<PspMat>& slot = slots_arr[0];
    memset(&slot, 0, sizeof(slot));
    RwMat hier[12];
    PspMat out[12];
    int inv_dummy = 0;
    for (int i = 0; i < 12; ++i) {
        hier[i] = make_rw((float)i);
        out[i] = make_psp((float)i);
    }
    const uint64_t mask_all = (1ULL << 12) - 1ULL;
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, mask_all) == 0ULL);

    psp_bone_cache_store_bones(slot, hier, &inv_dummy, 12u, 0u, 7u, mask_all, out);
    assert(slot.epoch == 7u);
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, mask_all) == mask_all);

    // -0.0f canonicalizes to +0.0f; non-float flags/pad changes also still match.
    hier[0].pos.x = -0.0f;
    hier[7].flags = 0xDEADBEEFu;
    hier[7].pad3 = 0x12345678u;
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, mask_all) == mask_all);

    // Mutating ANY non-root bone (e.g. bone 9 while root bone 0 stays unchanged) MUST miss that bone!
    hier[9].pos.y += 0.001f;
    uint64_t matched = psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, mask_all);
    assert(matched == (mask_all & ~(1ULL << 9)));
    assert(matched != mask_all);

    // Sub-mask that excludes mutated bone 9 still hits cleanly.
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, (1ULL << 0) | (1ULL << 10)) ==
           ((1ULL << 0) | (1ULL << 10)));

    // Updating just bone 9 refreshes epoch and restores full hit.
    out[9] = make_psp(99.0f);
    psp_bone_cache_store_bones(slot, hier, &inv_dummy, 12u, 0u, 8u, (1ULL << 9), out);
    assert(slot.epoch == 8u);
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, mask_all) == mask_all);
    assert(slot.mats[9].m[0] == 99.0f);

    // Wrap-gen mismatch and >12 bones must miss safely.
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 1u, mask_all) == 0ULL);
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 13u, 0u, mask_all) == 0ULL);

    // Different inv pointer resets slot mask.
    int inv_other = 1;
    psp_bone_cache_store_bones(slot, hier, &inv_other, 12u, 0u, 9u, 1ULL, out);
    assert(slot.mask == 1ULL);
    assert(psp_bone_cache_match_mask(slot, hier, &inv_dummy, 12u, 0u, 1ULL) == 0ULL);
    assert(psp_bone_cache_match_mask(slot, hier, &inv_other, 12u, 0u, mask_all) == 1ULL);

    // 2. Boss scene ID gates & vertical-velocity NPC safety
    const uint32_t boss_ids[] = {
        0x42313031u, 0x42323031u, 0x42333031u, 0x42333032u,
        0x42333033u, 0x42433035u, 0x4A463034u, 0x47593034u
    };
    for (int i = 0; i < 8; ++i) assert(psp_is_boss_scene_id(boss_ids[i]));
    assert(!psp_is_boss_scene_id(0x48423031u)); // 'HB01'
    assert(!psp_is_boss_scene_id(0x4A463031u)); // 'JF01'
    assert(!psp_is_boss_scene_id(0x42423031u)); // 'BB01'
    assert(!psp_is_boss_scene_id(0x474C3031u)); // 'GL01'
    assert(!psp_is_boss_scene_id(0x52423031u)); // 'RB01'

    assert(!psp_npc_is_vertically_moving(0.0f, 0.0f));
    assert(!psp_npc_is_vertically_moving(0.1f, -0.2f));
    assert(psp_npc_is_vertically_moving(-0.3f, 0.0f));
    assert(psp_npc_is_vertically_moving(0.0f, -1.5f));
    assert(psp_npc_is_vertically_moving(0.8f, 0.0f));
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "bc_test.cpp"
            exe = Path(tmp) / "bc_test"
            src.write_text(code, encoding="utf-8")
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", f"-I{ROOT / 'src/port/include'}",
                 str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_writeonly_clip_and_boss_gates_in_source(self) -> None:
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        rw_src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        # No read-modify-write shift back from s_clip_buf anywhere in rw_gu.cpp!
        self.assertNotIn("psp_shift_verts_cam_rel(", rw_src)
        self.assertIn("s_clip_cam_stage", rw_src)
        self.assertIn("lookup_bone_lru_exact(", rw_src)
        self.assertIn("store_bone_lru_exact(", rw_src)
        self.assertIn("build_bones_local_batch(", rw_src)
        self.assertIn("flush_ptank_fast_batch(", rw_src)
        self.assertIn("build_bones_local_slow_cold(", rw_src)
        self.assertIn("psp_ge_matrix4x3_is_finite_inline(", rw_src)
        self.assertIn("psp_gu_draw_world_shadow_tris(", rw_src)
        self.assertIn("if (elapsed_sec > 0.050f || zcam_fly != 0) return 0;", rw_src)

        zui_raw = (SRC_ROOT / "src/SB/Game/zUI.cpp").read_text(encoding="utf-8")
        zui_out = build_port.normalize_source_text("src/SB/Game/zUI.cpp", zui_raw)
        self.assertIn("__builtin_prefetch(sSorted[i + 4], 0, 0);", zui_out)

        zsc_raw = (SRC_ROOT / "src/SB/Game/zScene.cpp").read_text(encoding="utf-8")
        zsc_out = build_port.normalize_source_text("src/SB/Game/zScene.cpp", zsc_raw)
        self.assertIn('#include "psp_update_lod.h"', zsc_out)
        self.assertIn("!zcam_fly && !psp_is_boss_scene_id(s->sceneID)", zsc_out)
        self.assertIn("psp_npc_is_vertically_moving(nent->frame->vel.y, nent->frame->oldvel.y)", zsc_out)
        self.assertNotIn("(nent->pflags & 0x4) && nent->frame != NULL", zsc_out)


if __name__ == "__main__":
    unittest.main()
