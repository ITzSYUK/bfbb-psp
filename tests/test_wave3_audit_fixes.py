"""Wave 3 audit regression tests (H3-H9, H11-H13, H15, H19-H22 + key MEDIUM)."""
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


class Wave3AuditFixesTests(unittest.TestCase):
    def test_wave3_engine_and_source_guards(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        # H3: xNPCBasic preserves oldmat across substep 2 and reviews substep 2 hits.
        nb_rel = "src/SB/Core/x/xNPCBasic.cpp"
        nb = build_port.normalize_source_text(nb_rel, (SRC_ROOT / nb_rel).read_text(encoding="utf-8"))
        self.assertIn("const xMat4x3 psp_frame_oldmat = frame->oldmat;", nb)
        self.assertIn("frame->oldmat = psp_frame_oldmat;", nb)
        self.assertIn("if (!psp_reviewed || (collis->idx > 0) || ((collis->colls[0].flags & 1) != 0))", nb)

        # H4: active TL_CACHE_COUNT in psp_compat.h is 4 (fits <5 MiB ELF budget while > PS2's 3).
        compat = (ROOT / "src/port/include/psp_compat.h").read_text(encoding="utf-8")
        self.assertIn("#define TL_CACHE_COUNT 4", compat)

        # H5: iModelAnimMatrices pops back to identity NULL when sp == 1.
        imod = (ROOT / "src/port/Core/psp/iModel.cpp").read_text(encoding="utf-8")
        self.assertIn("cur = (sp > 1) ? stack[sp--] : NULL;", imod)
        self.assertIn("fast_cull_mat_equal(mat, s_fast_cull_mat_copy)", imod)

        # H7: xModelRenderSingle checks all material dirty flags, not only tex override.
        xm_rel = "src/SB/Core/x/xModel.cpp"
        xm = build_port.normalize_source_text(xm_rel, (SRC_ROOT / xm_rel).read_text(encoding="utf-8"))
        self.assertIn("!psp_imodel_mat_dirty()", xm)
        self.assertNotIn("!psp_imodel_has_tex_override()", xm)

        # H8: RwCameraGetWorld returns NULL instead of RwFrame*.
        stubs = (ROOT / "src/port/rw/rw_stubs.cpp").read_text(encoding="utf-8")
        self.assertIn("RpWorld* RwCameraGetWorld(const RwCamera*)", stubs)
        self.assertNotIn("return camera ? (RpWorld*)camera->object.object.parent : NULL;", stubs)

        # H11, H13, M3, M4 in rw_gu.cpp.
        rw_gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        self.assertIn("else if (primType == rwPRIMTYPETRIFAN && cnt >= 3)", rw_gu)
        self.assertIn("else if ((primType == rwPRIMTYPELINELIST || primType == rwPRIMTYPEPOLYLINE) && cnt >= 2)", rw_gu)
        self.assertIn("const uint32_t def_blend = (uint32_t)GU_SRC_ALPHA | (((uint32_t)GU_ONE_MINUS_SRC_ALPHA) << 8);", rw_gu)
        self.assertIn("((uintptr_t)fb_addr | 0x40000000u)", rw_gu)
        self.assertIn("sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);\n        s_vram_cache.on_ge_sync();", rw_gu)

        # H15: iFMV skips unread audio payload on pcm_buf == NULL and pauses on suspend.
        ifmv = (ROOT / "src/port/Core/psp/iFMV.cpp").read_text(encoding="utf-8")
        self.assertIn("platform_power_suspended()", ifmv)
        self.assertIn("t_start += platform_time_us() - sleep_t0;", ifmv)
        self.assertIn("uint8_t discard[512];", ifmv)

        # H19 + H20 + M1 in build_port.py.
        bp = (ROOT / "tools/build_port.py").read_text(encoding="utf-8")
        self.assertIn("engine_deps.sha256", bp)
        self.assertIn("existing.unlink()", bp)
        cs_rel = "src/SB/Game/zCutsceneMgr.cpp"
        cs = build_port.normalize_source_text(cs_rel, (SRC_ROOT / cs_rel).read_text(encoding="utf-8"))
        self.assertIn("if (globals.cmgr == t) globals.cmgr = NULL;", cs)

        # H21 + H22 in converter scripts.
        simp = (ROOT / "tools/psp_simp_batch.py").read_text(encoding="utf-8")
        self.assertIn("pver not in (1, 2, 3, 4, 5, 6)", simp)
        self.assertIn("if pver in (4, 5, 6):", simp)
        pg = (ROOT / "tools/ps2_geometry.py").read_text(encoding="utf-8")
        self.assertIn("if pver in (4, 5):", pg)

        # Key MEDIUM fixes.
        ifile = (ROOT / "src/port/Core/psp/iFile.cpp").read_text(encoding="utf-8")
        self.assertIn("const U32 kOpenFlag = 0x100;", ifile)
        icoll = (ROOT / "src/port/Core/psp/iCollide.cpp").read_text(encoding="utf-8")
        self.assertIn("if (coll->flags & 1) coll->dist *= len;", icoll)
        istubs = (ROOT / "src/port/Core/psp/iStubs.cpp").read_text(encoding="utf-8")
        self.assertIn("if (tcount == 0) return;", istubs)
        self.assertIn("if (!(time >= 0.0f)) time = 0.0f;", istubs)
        me = (ROOT / "src/port/Core/psp/psp_me_mist.cpp").read_text(encoding="utf-8")
        self.assertLess(me.index("platform_register_suspend_hook(psp_me_request_stop_async);"),
                        me.index("if (!run_me_selftest())"))

    def test_wave3_cull_baked_skin_portals_and_nan_safety_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include "psp_cull_cache.h"
#include "psp_baked_skin.h"
#include "psp_hb03_portals.h"
#include "psp_occluder_cull.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

int main() {
    // H6: off-diagonal Y rotation (+theta vs -theta) must not alias in PspModelCullCache.
    {
        PspModelCullCache c = {};
        int cam = 1, model = 2, mat = 3;
        PspCullCacheSphere s1 = { 1, 2, 3, 4 };
        c.store(1, &cam, &model, &mat, 0.7f, 1.0f, 0.7f, 0, 0, 0, PSP_CULL_INSIDE, s1,
                0.0f, -0.7f, 0.0f, 0.0f, 0.7f, 0.0f);
        int out_fr = -1;
        PspCullCacheSphere out_s = {};
        assert(c.lookup(1, &cam, &model, &mat, 0.7f, 1.0f, 0.7f, 0, 0, 0, out_fr, out_s,
                        0.0f, -0.7f, 0.0f, 0.0f, 0.7f, 0.0f));
        assert(!c.lookup(1, &cam, &model, &mat, 0.7f, 1.0f, 0.7f, 0, 0, 0, out_fr, out_s,
                         0.0f, 0.7f, 0.0f, 0.0f, -0.7f, 0.0f));
    }

    // H9: large interior sphere (r > 12m) intersecting room box must not be falsely occluded.
    {
        PspHb03Portals p = {};
        assert(p.begin("HB03", -32.6f, 2.0f, 7.0f, true, true));
        assert(!p.occludes_sphere(-32.6f, 2.0f, 7.0f, 18.0f));
        assert(p.occludes_sphere(60.0f, -5.0f, 110.0f, 20.0f));
    }

    // H12: psp_baked_skin_valid rejects out-of-bounds index bidx[k] >= vertex_count.
    {
        unsigned char blob[512];
        memset(blob, 0, sizeof(blob));
        PspBakedSkinHeader* h = (PspBakedSkinHeader*)blob;
        h->magic = PSP_BAKED_SKIN_MAGIC;
        h->version = PSP_BAKED_SKIN_VERSION_W8;
        h->num_bones = 1;
        h->num_verts = 3;
        h->batch_count = 1;
        h->baked_colors_off = sizeof(PspBakedSkinHeader);
        h->bone_bounds_off = (h->baked_colors_off + 16u + 15u) & ~15u;
        h->inv_binds_off = (h->bone_bounds_off + (uint32_t)sizeof(PspSkinBoneBox) + 15u) & ~15u;
        h->batches_off = (h->inv_binds_off + 64u + 15u) & ~15u;
        h->payload_off = (h->batches_off + (uint32_t)sizeof(PspSkinHwBatch) + 15u) & ~15u;
        const uint32_t stride = psp_skin_w8_stride(1u);
        const uint32_t vbytes = 3u * stride;
        const uint32_t idx_off = (vbytes + 15u) & ~15u;
        h->payload_bytes = idx_off + 6u;
        h->total_bytes = h->payload_off + h->payload_bytes;
        assert(h->total_bytes <= sizeof(blob));
        PspSkinHwBatch* b = (PspSkinHwBatch*)(blob + h->batches_off);
        b->count = 3;
        b->vertex_count = 3;
        b->material = 0;
        b->bone_count = 1;
        b->bones[0] = 0;
        b->vertex_offset = 0;
        b->index_offset = idx_off;
        uint16_t* idx = (uint16_t*)(blob + h->payload_off + idx_off);
        idx[0] = 0; idx[1] = 1; idx[2] = 2;
        assert(psp_baked_skin_valid(blob, h->total_bytes, 1, 3, 1));
        idx[2] = 3; // OOB!
        assert(!psp_baked_skin_valid(blob, h->total_bytes, 1, 3, 1));
    }

    // M8: psp_occluder_cull stays conservatively visible on NaN coordinates.
    {
        PspOccluderCull occ = {};
        const PspOccluderQuad q = { -2.0f, 5.0f, 2.0f, 5.0f, 0.0f, 10.0f };
        occ.begin_with_quads(&q, 1, 0.0f, 2.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.35f, true, true, false, false);
        assert(occ.sphere_visible(NAN, 2.0f, 10.0f, 1.0f));
        assert(occ.aabb_visible(NAN, 2.0f, 10.0f, 1.0f, 1.0f, 1.0f));
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "w3.cpp"
            exe = Path(tmp) / "w3"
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


if __name__ == "__main__":
    unittest.main()
