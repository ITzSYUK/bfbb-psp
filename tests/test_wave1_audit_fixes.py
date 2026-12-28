"""Wave 1 audit regression tests (C1-C4, H1-H2, H14, H18)."""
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


class Wave1AuditFixesTests(unittest.TestCase):
    def test_wave1_engine_patches_applied_and_idempotent(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        # C1: vptr (+4B) adjustment on all 4 polymorphic xUpdateCull_SetCB sites.
        for rel, expected in (
            (
                "src/SB/Game/zNPCTypeBossPlankton.cpp",
                "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)this, xUpdateCull_AlwaysTrueCB, NULL);",
            ),
            (
                "src/SB/Game/zNPCTypeVillager.cpp",
                "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)this, xUpdateCull_AlwaysTrueCB, NULL);",
            ),
            (
                "src/SB/Game/zNPCTypeCommon.cpp",
                "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)npc, xUpdateCull_AlwaysTrueCB, NULL);",
            ),
            (
                "src/SB/Game/zNPCTypeCommon.cpp",
                "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)npc, xUpdateCull_DistanceSquaredCB, dist.v);",
            ),
        ):
            raw = (SRC_ROOT / rel).read_text(encoding="utf-8")
            cooked = build_port.normalize_source_text(rel, raw)
            self.assertIn(expected, cooked)
            self.assertEqual(build_port.normalize_source_text(rel, cooked), cooked)

        # C2: zFX.cpp skips RpGeometryCreate, guards preLitLum / texCoords / verts,
        # and delegates the frozen-goo ice overlay to PSP GU depth-biased rendering.
        zfx_rel = "src/SB/Game/zFX.cpp"
        zfx = build_port.normalize_source_text(zfx_rel, (SRC_ROOT / zfx_rel).read_text(encoding="utf-8"))
        self.assertIn("if (0 && geom->preLitLum == NULL)", zfx)
        self.assertIn("if (!geom->morphTarget || !geom->morphTarget->verts) return;", zfx)
        self.assertIn("if (geom->preLitLum) memcpy(orig_colors, geom->preLitLum,", zfx)
        self.assertIn("psp_gu_render_goo_ice_overlay(atomic, g_txtr_gooFrozen, preLitLum, goo->orig_uvs, bytes,", zfx)
        self.assertNotIn("0.02f + a.y", zfx)
        self.assertEqual(build_port.normalize_source_text(zfx_rel, zfx), zfx)

        # C3: xModelAnimCollRefresh bumps anim_coll epoch for xEntDrive and all callers.
        xm_rel = "src/SB/Core/x/xModel.cpp"
        xm = build_port.normalize_source_text(xm_rel, (SRC_ROOT / xm_rel).read_text(encoding="utf-8"))
        self.assertEqual(xm.count("psp_rw_bump_anim_coll_epoch();"), 1)
        xm2 = build_port.normalize_source_text(xm_rel, xm)
        self.assertEqual(xm2.count("psp_rw_bump_anim_coll_epoch();"), 1)

        # H1: xEnt.cpp does not defer xModelEval when BeforeAnimMatrices is set.
        xe_rel = "src/SB/Core/x/xEnt.cpp"
        xe = build_port.normalize_source_text(xe_rel, (SRC_ROOT / xe_rel).read_text(encoding="utf-8"))
        self.assertEqual(xe.count("!ent->model->Anim->BeforeAnimMatrices"), 1)
        self.assertEqual(xe.count("ent->model->Anim->Single->State->BeforeAnimMatrices"), 1)
        xe2 = build_port.normalize_source_text(xe_rel, xe)
        self.assertEqual(xe2.count("!ent->model->Anim->BeforeAnimMatrices"), 1)

    def test_h2_fbmsk_and_rw_stubs_wiring(self):
        istubs = (ROOT / "src/port/Core/psp/iStubs.cpp").read_text(encoding="utf-8")
        self.assertIn("psp_gu_set_fbmsk(abgr);", istubs)
        rw_gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        self.assertIn("void psp_gu_set_fbmsk(uint32_t abgr)", rw_gu)
        self.assertIn("sceGuPixelMask(saved_fbmsk);", rw_gu)
        self.assertIn("sceGuPixelMask(0u);", rw_gu)
        rw_stubs = (ROOT / "src/port/rw/rw_stubs.cpp").read_text(encoding="utf-8")
        self.assertIn("if (numVerts > 0 || numTriangles > 0) return NULL;", rw_stubs)

    def test_h14_fmv_skip_mask_matches_xpad_bits_asan(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        ifmv = (ROOT / "src/port/Core/psp/iFMV.cpp").read_text(encoding="utf-8")
        start = ifmv.index("uint32_t poll_skip_mask(")
        end = ifmv.index("\n}", start) + 2
        fn_src = ifmv[start:end]
        xpad = (SRC_ROOT / "src/SB/Core/x/xPad.h").read_text(encoding="utf-8")
        defines = "\n".join(line for line in xpad.splitlines() if line.startswith("#define XPAD_BUTTON_"))
        fixture = f"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
{defines}
enum {{
    PSP_CTRL_SELECT = 0x0001,
    PSP_CTRL_START = 0x0008,
    PSP_CTRL_TRIANGLE = 0x1000,
    PSP_CTRL_CIRCLE = 0x2000,
    PSP_CTRL_CROSS = 0x4000,
    PSP_CTRL_SQUARE = 0x8000
}};
struct SceCtrlData {{ unsigned int TimeStamp; unsigned int Buttons; unsigned char Lx, Ly, Rsrv[6]; }};
static unsigned int g_btn = 0;
int sceCtrlPeekBufferPositive(SceCtrlData* pad, int) {{ pad->Buttons = g_btn; return 1; }}
{fn_src}
int main() {{
    uint32_t prev = 0;
    g_btn = PSP_CTRL_START;
    assert(poll_skip_mask(prev) == XPAD_BUTTON_START);
    g_btn = 0; assert(poll_skip_mask(prev) == 0u);
    g_btn = PSP_CTRL_CROSS;
    assert(poll_skip_mask(prev) == XPAD_BUTTON_X);
    g_btn = 0; assert(poll_skip_mask(prev) == 0u);
    g_btn = PSP_CTRL_CIRCLE;
    assert(poll_skip_mask(prev) == XPAD_BUTTON_O);
    g_btn = 0; assert(poll_skip_mask(prev) == 0u);
    // Logos pass 0x10000 (Cross), cutscenes pass 0x10001 (Cross | Start).
    g_btn = PSP_CTRL_CROSS;
    assert((poll_skip_mask(prev) & 0x10000u) != 0u);
    g_btn = PSP_CTRL_START;
    assert((poll_skip_mask(prev) & 0x10001u) != 0u);
    assert((poll_skip_mask(prev) & 0x10000u) == 0u);
    return 0;
}}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "fmv_skip.cpp"
            exe = Path(tmp) / "fmv_skip"
            src.write_text(fixture, encoding="utf-8")
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
