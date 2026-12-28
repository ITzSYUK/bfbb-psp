"""Wave A P1 reliability & optimization regression tests (Python + C++ ASan/UBSan)."""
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


class WaveAFixesTests(unittest.TestCase):
    def test_wave_a_engine_patches_applied_and_effective(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        # 1. SLEEPY_03 fix: no standing-NPC || dt > 0.055f doubling, symmetric psp_phys_dt, single review.
        nb_rel = "src/SB/Core/x/xNPCBasic.cpp"
        nb = build_port.normalize_source_text(nb_rel, (SRC_ROOT / nb_rel).read_text(encoding="utf-8"))
        self.assertIn("psp_grav_substep", nb)
        self.assertNotIn("dt > 0.055f", nb)
        self.assertIn("xEntMove(thisEnt, xscn, psp_phys_dt);", nb)
        self.assertIn("xFFXApply(this, xscn, psp_phys_dt);", nb)
        self.assertIn("bool psp_reviewed = false;", nb)
        self.assertEqual(build_port.normalize_source_text(nb_rel, nb), nb)

        # 2. zScene.cpp: only falling gravity NPCs bypass throttle, elapsedSec passed to mode check.
        zs_rel = "src/SB/Game/zScene.cpp"
        zs = build_port.normalize_source_text(zs_rel, (SRC_ROOT / zs_rel).read_text(encoding="utf-8"))
        self.assertIn("psp_npc_falling", zs)
        self.assertNotIn("!(nent->pflags & 0x4)", zs)
        self.assertIn("nent->isCulled ? 1 : 0, elapsedSec);", zs)

        # 3. xHudModel.cpp & xHudUnitMeter.cpp: previously silent diff_lines=0 patches now apply!
        for rel, expected in (
            ("src/SB/Core/x/xHudModel.cpp", "void model_widget::render()\n    {\n        if (!visible() || rc.a <= (0.5f / 255.0f))"),
            ("src/SB/Core/x/xHudUnitMeter.cpp", "if (!widget::visible() || this->rc.a <= (0.5f / 255.0f))\n    {\n        return;\n    }\n    render_context unitrc"),
        ):
            raw = (SRC_ROOT / rel).read_text(encoding="utf-8")
            cooked = build_port.normalize_source_text(rel, raw)
            self.assertNotEqual(cooked, raw, f"Patch had zero effect on {rel}")
            self.assertIn(expected.replace("\n", "\r\n") if "\r\n" in cooked else expected, cooked)
            self.assertEqual(build_port.normalize_source_text(rel, cooked), cooked)

        # 4. xJSP.cpp wires psp_env_on_jsp_destroy(jsp).
        jsp_rel = "src/SB/Core/x/xJSP.cpp"
        jsp = build_port.normalize_source_text(jsp_rel, (SRC_ROOT / jsp_rel).read_text(encoding="utf-8"))
        self.assertIn("psp_env_on_jsp_destroy(jsp);", jsp)
        self.assertEqual(build_port.normalize_source_text(jsp_rel, jsp), jsp)

        # 5. xModelBucket.cpp culls invisible minst->Alpha * alphaFade <= 0.015f except rwBLENDONE
        #    and custom renderCallBack (e.g. xFXShinyRender/xFXBubbleRender in cutscenes like B1_ending).
        mb_rel = "src/SB/Core/x/xModelBucket.cpp"
        mb = build_port.normalize_source_text(mb_rel, (SRC_ROOT / mb_rel).read_text(encoding="utf-8"))
        self.assertIn("minst->Alpha * alphaFade <= 0.015f", mb)
        self.assertIn("(!model->renderCallBack || model->renderCallBack == AtomicDefaultRenderCallBack)", mb)
        self.assertIn("(!bucket->Data || !bucket->Data->renderCallBack || bucket->Data->renderCallBack == AtomicDefaultRenderCallBack)", mb)

        # 5b. iModel.cpp preserves original material alpha/color/texture across nested calls
        #     (such as xFXShinyRender's 255 -> 0 -> 255 passes) before iModelResetMaterial.
        imodel_src = (ROOT / "src/port/Core/psp/iModel.cpp").read_text(encoding="utf-8")
        self.assertIn("if (s_mat_idx < kMaxSavedMaterials && !(s_mat_flags & 0x1U))", imodel_src)
        self.assertIn("if (s_mat_idx < kMaxSavedMaterials && !(s_mat_flags & 0x2U))", imodel_src)
        self.assertIn("if (s_mat_idx < kMaxSavedMaterials && !(s_mat_flags & 0x4U))", imodel_src)

        # 6. iFile.cpp worker priority MUST stay above user_main (0x20 -> 0x1C) so
        #    xhipio polling loops during HIP/HOP loading cannot starve bfbb_file.
        ifile_src = (ROOT / "src/port/Core/psp/iFile.cpp").read_text(encoding="utf-8")
        self.assertIn('"bfbb_file", file_worker, 0x1C,', ifile_src)

        # 7. iAudio.cpp protects ME resume while me_hold_requested (iFMVPlay).
        iaudio_src = (ROOT / "src/port/Core/psp/iAudio.cpp").read_text(encoding="utf-8")
        self.assertIn("if (!me_hold_requested)", iaudio_src)
        self.assertIn("v.data_immutable = 1u;", iaudio_src)

    def test_quick_menu_save_failure_backoff_and_retry_cap_asan(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include "psp_quick_menu.h"
#include <assert.h>

int main() {
    PspQuickMenuState qm;
    qm.init(60.0f, 80.0f);
    uint64_t t = 1000000ULL;
    bool draw_changed = false;
    qm.apply_preset(1, t, &draw_changed);
    assert(qm.dirty_draw && qm.should_flush_save(t + 400000ULL, false));

    // 1st failure -> 2.0s backoff (400ms debounce + 1.6s shift)
    qm.mark_saved(t + 400000ULL, false, false);
    assert(qm.dirty_draw && qm.save_fail_count == 1u);
    assert(!qm.should_flush_save(t + 2399999ULL, false));
    assert(qm.should_flush_save(t + 2400000ULL, false));

    // 2nd failure -> another 2.0s backoff
    qm.mark_saved(t + 2400000ULL, false, false);
    assert(qm.dirty_draw && qm.save_fail_count == 2u);
    assert(!qm.should_flush_save(t + 4399999ULL, false));
    assert(qm.should_flush_save(t + 4400000ULL, false));

    // 3rd failure -> stops retrying until user edits again
    qm.mark_saved(t + 4400000ULL, false, false);
    assert(!qm.dirty_draw && qm.save_fail_count == 3u);
    assert(!qm.should_flush_save(t + 10000000ULL, false));

    // User edits again -> resets fail count and retries normally
    qm.apply_preset(2, t + 10000000ULL, &draw_changed);
    assert(qm.dirty_draw && qm.save_fail_count == 0u);
    assert(qm.should_flush_save(t + 10400000ULL, false));
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "qm_backoff.cpp"
            exe = Path(tmp) / "qm_backoff"
            cpp.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [compiler, "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", f"-I{ROOT / 'src/port/include'}",
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_ishadow_simple_128_lru_eviction_preserves_budget_asan(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host g++ unavailable; run in WSL")
        ishadow = (ROOT / "src/port/Core/psp/iShadow.cpp").read_text(encoding="utf-8")
        fn_state = ishadow[ishadow.index("SimpleCache* simple_state("):ishadow.index("bool refresh_projection(")]
        code = r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>

struct xShadowSimpleCache { int tag; };
struct xEnt {};
struct xMat4x3 {};
struct SimpleCache {
    xShadowSimpleCache* cache;
    unsigned frame;
    bool active;
    bool pending, selected;
    unsigned requested;
    xEnt* last_receiver;
    bool has_receiver_mat;
    xMat4x3 last_receiver_mat;
};
static SimpleCache simple[128];
static xShadowSimpleCache* simple_keys[128];
static unsigned simple_count = 0;
static unsigned frame = 1;
''' + fn_state + r'''
int main() {
    xShadowSimpleCache caches[160];
    for (int i = 0; i < 160; ++i) caches[i].tag = i;

    // Fill all 128 slots
    for (int i = 0; i < 128; ++i) {
        ++frame;
        SimpleCache* s = simple_state(&caches[i], true);
        assert(s != NULL && s->cache == &caches[i] && s->active);
    }
    assert(simple_count == 128u);

    // Mark slot 42 inactive and older than slot 77 (also inactive)
    simple[42].active = false;
    simple[42].frame = 5;
    simple[77].active = false;
    simple[77].frame = 50;

    ++frame;
    SimpleCache* evicted = simple_state(&caches[128], true);
    assert(evicted != NULL);
    assert(evicted == &simple[42]); // oldest inactive evicted first
    assert(simple_keys[42] == &caches[128] && evicted->active);

    // Next insertion evicts the remaining inactive slot 77
    ++frame;
    SimpleCache* evicted2 = simple_state(&caches[129], true);
    assert(evicted2 == &simple[77]);

    // When all 128 are active, evicts oldest active slot (never returns NULL!)
    for (int i = 130; i < 160; ++i) {
        ++frame;
        SimpleCache* s = simple_state(&caches[i], true);
        assert(s != NULL && s->cache == &caches[i]);
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "shadow_lru.cpp"
            exe = Path(tmp) / "shadow_lru"
            cpp.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [compiler, "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_icollide_parallel_wall_merge_preserves_floor_and_cbmaxcs_asan(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host g++ unavailable; run in WSL")
        src = (ROOT / "src/port/Core/psp/iCollide.cpp").read_text(encoding="utf-8")
        # Extract the exact wall-merge block from SphereHitsEnv to verify our production logic!
        block_start = src.index("    if (SQR(tohit.y) > SQR(tohit.x) + SQR(tohit.z))")
        block_end = src.index("    if (sector != NULL) colls[idx].oid", block_start)
        prod_block = src[block_start:block_end]

        code = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stddef.h>

typedef float F32;
typedef uint8_t U8;
typedef uint32_t U32;
#define FLOAT_MAX 1e38f
static inline F32 SQR(F32 x) { return x * x; }
struct xVec3 { F32 x, y, z; };
struct RpCollisionTriangle { xVec3 normal; };
struct xCollis { U32 flags; F32 dist; xVec3 hdng, norm, tohit, depen; };
static inline F32 xVec3Dot(const xVec3* a, const xVec3* b) { return a->x*b->x + a->y*b->y + a->z*b->z; }
static inline void xVec3Copy(xVec3* d, const xVec3* s) { *d = *s; }
static inline void xVec3SMul(xVec3* d, const xVec3* s, F32 k) { d->x = s->x*k; d->y = s->y*k; d->z = s->z*k; }
static inline void xVec3SMulBy(xVec3* d, F32 k) { d->x *= k; d->y *= k; d->z *= k; }

static xCollis colls[4];
static U8 FLOOR = 0xFF, OTHER = 0xFF, NEXT2 = 0xFF, cbnumcs = 0, cbmaxcs = 3;
static F32 radius = 1.0f;

static RpCollisionTriangle* record_hit(xVec3 tohit, F32 dist, RpCollisionTriangle* tri) {
    U8 idx = 0;
    xVec3 hdng = {};
''' + prod_block + r'''
    return tri;
}

int main() {
    // Scenario 1: OTHER=0 (wall A), NEXT2=1 (wall B), FLOOR=2 (floor), then closer wall C
    // parallel to BOTH A and B (dot > 0.7071). Previously cbnumcs-- clobbered colls[2] (FLOOR)!
    for (int i = 0; i < 4; ++i) { colls[i] = xCollis(); colls[i].dist = FLOAT_MAX; }
    colls[0].flags = 0x200;
    FLOOR = OTHER = NEXT2 = 0xFF; cbnumcs = 0; cbmaxcs = 3;
    RpCollisionTriangle t_wall = {{ 1.0f, 0.0f, 0.0f }};
    RpCollisionTriangle t_floor = {{ 0.0f, 1.0f, 0.0f }};

    // Wall A at +40 deg from +X (dist=0.9)
    record_hit({ 0.6894f, 0.0f, 0.5785f }, 0.9f, &t_wall);
    assert(OTHER == 0 && cbnumcs == 1);
    // Wall B at -40 deg from +X (dot with A = cos(80)=0.173 < 0.7071, dist=0.95)
    record_hit({ 0.7277f, 0.0f, -0.6106f }, 0.95f, &t_wall);
    assert(OTHER == 0 && NEXT2 == 1 && cbnumcs == 2);
    // Floor hit (dist=0.5, tohit.y < 0)
    record_hit({ 0.0f, -0.5f, 0.0f }, 0.5f, &t_floor);
    assert(FLOOR == 2 && cbnumcs == 3);
    assert((colls[FLOOR].flags & 1u) && fabsf(colls[FLOOR].dist - 0.5f) < 1e-5f);

    // Wall C at 0 deg (+X, dist=0.4): dot with A = cos(40)=0.766 > 0.7071, dot with B = 0.766 > 0.7071!
    record_hit({ 0.4f, 0.0f, 0.0f }, 0.4f, &t_wall);
    assert(cbnumcs == 2 && NEXT2 == 0xFF);
    assert(FLOOR < cbnumcs && OTHER < cbnumcs && FLOOR != OTHER);
    // FLOOR MUST still be intact with dist=0.5 and norm.y=1.0!
    assert((colls[FLOOR].flags & 1u) != 0);
    assert(fabsf(colls[FLOOR].dist - 0.5f) < 1e-5f);
    assert(fabsf(colls[FLOOR].norm.y - 1.0f) < 1e-5f);
    // Merged wall MUST be in OTHER with dist=0.4!
    assert((colls[OTHER].flags & 1u) != 0);
    assert(fabsf(colls[OTHER].dist - 0.4f) < 1e-5f);
    // Slot 2 (beyond cbnumcs) must be cleared!
    assert((colls[2].flags & 1u) == 0);

    // Scenario 2: cbmaxcs = 1 must never overflow cbnumcs beyond 1
    for (int i = 0; i < 4; ++i) { colls[i] = xCollis(); colls[i].dist = FLOAT_MAX; }
    FLOOR = OTHER = NEXT2 = 0xFF; cbnumcs = 0; cbmaxcs = 1;
    record_hit({ 0.0f, -0.5f, 0.0f }, 0.5f, &t_floor);
    assert(cbnumcs == 1 && FLOOR == 0);
    record_hit({ 0.4f, 0.0f, 0.0f }, 0.4f, &t_wall);
    assert(cbnumcs == 1);
    assert((colls[1].flags & 1u) == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "collide_floor.cpp"
            exe = Path(tmp) / "collide_floor"
            cpp.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [compiler, "-std=c++11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_ge_bone_slot_not_marked_valid_when_list_full_asan(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host g++ unavailable; run in WSL")
        src = (ROOT / "src/port/rw/psp_ge_submit.cpp").read_text(encoding="utf-8")
        self.assertIn("if (__builtin_expect(!room(52u + kFinishReserveBytes), 0)) { s.errors++; s.rejected++; return false; }", src)
        self.assertNotIn("return true; }", src[src.index("psp_ge_emit_model_matrix"):src.index("if (__builtin_expect(owned(), 1))", src.index("psp_ge_emit_model_matrix")) + 120])
        rw_src = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        self.assertIn("const bool emitted = psp_ge_emit_bone_matrix_trusted_ex(slot, &mat->x.x, want_state == 2u);", rw_src)
        self.assertIn("if (emitted && allow_reuse && hier && inv && ep != 0u)", rw_src)


if __name__ == "__main__":
    unittest.main()
