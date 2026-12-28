"""ASan/UBSan tests for SM04 moving slide tracks (RwFrameGetLTM), DB04/DB02 HW UV-scroll without early_ge_sync, and DB draw distances."""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DbAndSm04FixesTests(unittest.TestCase):
    def test_rwframe_ltm_and_moving_slide_intersection_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")

        code = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

struct RwV3d { float x, y, z; };
struct RwMatrix { RwV3d right; uint32_t f0; RwV3d up; uint32_t f1; RwV3d at; uint32_t f2; RwV3d pos; uint32_t f3; };
struct RwFrame { RwMatrix modelling; RwMatrix ltm; };

static void make_identity(RwMatrix& m) {
    memset(&m, 0, sizeof(m));
    m.right.x = 1.0f; m.up.y = 1.0f; m.at.z = 1.0f;
}

static RwMatrix* sim_RwFrameGetLTM(RwFrame* frame) {
    if (!frame) return NULL;
    return &frame->ltm;
}
static RwFrame* sim_RwFrameUpdateObjects(RwFrame* frame) {
    if (frame) frame->ltm = frame->modelling;
    return frame;
}

int main() {
    RwFrame f;
    memset(&f, 0, sizeof(f));
    make_identity(f.modelling);
    make_identity(f.ltm);

    // Simulate SM04 TRACK01: frame->modelling stays identity, SlideTrackUpdate assigns world matrix directly to ltm.
    const float yaw = 0.535f;
    const float c = cosf(yaw), s = sinf(yaw);
    RwMatrix track_mat;
    make_identity(track_mat);
    track_mat.right.x = c;  track_mat.right.z = -s;
    track_mat.at.x    = s;  track_mat.at.z    = c;
    track_mat.pos.x   = -243.1f;
    track_mat.pos.y   = -64.8f;
    track_mat.pos.z   = 106.8f;

    f.ltm = track_mat;
    RwMatrix* got = sim_RwFrameGetLTM(&f);
    assert(got == &f.ltm);
    assert(fabsf(got->pos.x - (-243.1f)) < 1e-4f);
    assert(fabsf(got->pos.y - (-64.8f)) < 1e-4f);
    assert(fabsf(got->pos.z - 106.8f) < 1e-4f);
    assert(fabsf(got->right.x - c) < 1e-4f);

    // Transform player world position (-243.1, -42.0, 106.8) into local space of TRACK01 via ltm:
    // local Y should land right on sm_col_uv_slope top deck (~ +22.8).
    RwV3d world_p = { -243.1f, -42.0f, 106.8f };
    RwV3d d = { world_p.x - got->pos.x, world_p.y - got->pos.y, world_p.z - got->pos.z };
    RwV3d local_p = {
        d.x * got->right.x + d.y * got->right.y + d.z * got->right.z,
        d.x * got->up.x    + d.y * got->up.y    + d.z * got->up.z,
        d.x * got->at.x    + d.y * got->at.y    + d.z * got->at.z
    };
    assert(fabsf(local_p.x) < 1e-3f && fabsf(local_p.y - 22.8f) < 1e-3f && fabsf(local_p.z) < 1e-3f);

    // iCamera / iLight contract: write modelling then call RwFrameUpdateObjects -> ltm updates.
    f.modelling.pos.x = 12.5f; f.modelling.pos.y = 3.25f; f.modelling.pos.z = -9.0f;
    sim_RwFrameUpdateObjects(&f);
    got = sim_RwFrameGetLTM(&f);
    assert(fabsf(got->pos.x - 12.5f) < 1e-5f && fabsf(got->pos.y - 3.25f) < 1e-5f && fabsf(got->pos.z - (-9.0f)) < 1e-5f);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_ltm.cpp"
            exe = Path(tmp) / "test_ltm"
            src.write_text(code, encoding="utf-8")
            cmd = [
                "g++", "-std=c++11", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                str(src), "-o", str(exe), "-lm",
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, msg=f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, msg=f"Run failed:\n{run.stdout}\n{run.stderr}")

    def test_uva_uniform_uv_scroll_avoids_ge_sync_and_cpu_skin_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")

        code = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

struct RwTexCoords { float u, v; };
struct FakeGeom {
    int numVertices;
    RwTexCoords* texCoords[1];
    void* skin;
    uint8_t skin_cache_ready;
    uint8_t skin_morph_dynamic;
    uint32_t last_lock_mode;
    uint8_t uva_offset_mode;
    uint8_t uva_base_saved;
    float uva_base_uv[3][2];
    float uva_u_off, uva_v_off;
};

static int g_early_syncs = 0;

static void on_lock(FakeGeom* gw, int32_t lockMode) {
    gw->last_lock_mode = (uint32_t)lockMode;
    if ((uint32_t)lockMode == 0x10u && !gw->uva_base_saved &&
        gw->texCoords[0] != NULL && gw->numVertices > 0) {
        const int nv = gw->numVertices;
        const int idx[3] = { 0, nv >> 1, nv - 1 };
        for (int k = 0; k < 3; ++k) {
            gw->uva_base_uv[k][0] = gw->texCoords[0][idx[k]].u;
            gw->uva_base_uv[k][1] = gw->texCoords[0][idx[k]].v;
        }
        gw->uva_base_saved = 1;
    }
}

static void on_unlock(FakeGeom* gw) {
    if (gw->last_lock_mode == 0x10u && gw->uva_base_saved &&
        gw->uva_offset_mode != 2u && !gw->skin_morph_dynamic &&
        gw->texCoords[0] != NULL && gw->numVertices > 0) {
        const int nv = gw->numVertices;
        const int idx[3] = { 0, nv >> 1, nv - 1 };
        const float du0 = gw->texCoords[0][idx[0]].u - gw->uva_base_uv[0][0];
        const float dv0 = gw->texCoords[0][idx[0]].v - gw->uva_base_uv[0][1];
        bool uniform = isfinite(du0) && isfinite(dv0);
        for (int k = 1; uniform && k < 3; ++k) {
            const float duk = gw->texCoords[0][idx[k]].u - gw->uva_base_uv[k][0];
            const float dvk = gw->texCoords[0][idx[k]].v - gw->uva_base_uv[k][1];
            if (fabsf(duk - du0) > 1e-4f || fabsf(dvk - dv0) > 1e-4f) uniform = false;
        }
        if (uniform) {
            gw->uva_offset_mode = 1u;
            gw->uva_u_off = du0;
            gw->uva_v_off = dv0;
            return;
        }
        gw->uva_offset_mode = 2u;
    }
    if (gw->skin_morph_dynamic) return;
    gw->skin_morph_dynamic = 1;
    gw->uva_offset_mode = 0u;
    if (!gw->skin || !gw->skin_cache_ready) return;
    ++g_early_syncs;
}

int main() {
    // 1. Slick shield (skinned) + oil puddle (PSP1 static): 60 frames of UVAModelInfo::Refresh.
    RwTexCoords base_uv[5] = { {0.1f, 0.2f}, {0.3f, 0.4f}, {0.5f, 0.6f}, {0.7f, 0.8f}, {0.9f, 1.0f} };
    RwTexCoords live_uv[5];
    memcpy(live_uv, base_uv, sizeof(base_uv));

    FakeGeom shield;
    memset(&shield, 0, sizeof(shield));
    shield.numVertices = 5;
    shield.texCoords[0] = live_uv;
    shield.skin = (void*)0x1234;
    shield.skin_cache_ready = 1;

    for (int f = 1; f <= 60; ++f) {
        float off_u = fmodf(f * 0.03f, 1.0f);
        float off_v = fmodf(f * -0.7f * (1.0f / 30.0f), 1.0f);
        on_lock(&shield, 0x10);
        for (int i = 0; i < 5; ++i) {
            live_uv[i].u = base_uv[i].u + off_u;
            live_uv[i].v = base_uv[i].v + off_v;
        }
        on_unlock(&shield);
        assert(shield.uva_offset_mode == 1u);
        assert(shield.skin_morph_dynamic == 0u);
        assert(fabsf(shield.uva_u_off - off_u) < 1e-5f);
        assert(fabsf(shield.uva_v_off - off_v) < 1e-5f);
    }
    assert(g_early_syncs == 0);

    // 2. Non-uniform UV edit cleanly degrades to dynamic fallback (1 sync for skinned).
    on_lock(&shield, 0x10);
    live_uv[0].u += 0.25f;
    live_uv[4].u -= 0.15f;
    on_unlock(&shield);
    assert(shield.skin_morph_dynamic == 1u);
    assert(shield.uva_offset_mode == 0u);
    assert(g_early_syncs == 1);

    // 3. Subsequent vertex morph unlocks (e.g. cutscene JDelta) do NOT trigger repeated GE syncs.
    for (int f = 0; f < 30; ++f) {
        on_lock(&shield, 2);
        on_unlock(&shield);
    }
    assert(g_early_syncs == 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_uva.cpp"
            exe = Path(tmp) / "test_uva"
            src.write_text(code, encoding="utf-8")
            cmd = [
                "g++", "-std=c++11", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                str(src), "-o", str(exe), "-lm",
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, msg=f"Compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, msg=f"Run failed:\n{run.stdout}\n{run.stderr}")

    def test_wiring_in_production_sources(self) -> None:
        stubs = (ROOT / "src/port/rw/rw_stubs.cpp").read_text(encoding="utf-8")
        rw_gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        dd = (ROOT / "src/port/include/psp_draw_distance.h").read_text(encoding="utf-8")
        entry = (ROOT / "src/port/psp_entry.cpp").read_text(encoding="utf-8")
        qm = (ROOT / "src/port/rw/psp_quick_menu_gu.cpp").read_text(encoding="utf-8")

        # SM04 moving slide fix: RwFrameGetLTM must NOT clobber frame->ltm with modelling.
        get_ltm = stubs.split("RwMatrix* RwFrameGetLTM(", 1)[1].split("}", 1)[0]
        self.assertNotIn("modelling", get_ltm)
        upd_obj = stubs.split("RwFrame* RwFrameUpdateObjects(", 1)[1].split("}", 1)[0]
        self.assertIn("frame->ltm = frame->modelling", upd_obj)

        # DB04 HW UV-scroll & no per-frame early_ge_sync on RpGeometryUnlock.
        self.assertIn("psp_gu_geometry_on_lock", stubs)
        self.assertIn("void psp_gu_geometry_on_lock", rw_gu)
        on_mod = rw_gu.split("void psp_gu_geometry_on_verts_modified", 1)[1].split("void ", 1)[0]
        self.assertLess(on_mod.index("uva_offset_mode"), on_mod.index("sync_async_ge_early"))
        self.assertLess(on_mod.index("if (gw->skin_morph_dynamic) return;"), on_mod.index("sync_async_ge_early"))

        # DB04 crowd anim LOD, L1-resident 16x12 bone LRU, PTank fast path, skinned zLOD, and robot/pickup shadows.
        self.assertIn("s_last_stats.skinned_draws >= 12u", rw_gu)
        self.assertIn("psp_port_note_anim_throttle_hier", rw_gu)
        self.assertIn("psp_ptank_fast_sincos", rw_gu)
        self.assertIn("static PspBoneLruSlot s_bone_lru[PSP_BONE_LRU_SLOTS];", rw_gu)
        self.assertIn("int psp_gu_is_crowd_mode(void)", rw_gu)
        self.assertIn("int psp_gu_atomic_is_skinned(const void* atomic_ptr)", rw_gu)
        self.assertIn("interval_us <= 85000ULL", entry)

        shad_patch = (ROOT / "tools/port_shadow_patches.py").read_text(encoding="utf-8")
        self.assertIn("ent->simpShadow->flags & 0x8000u", shad_patch)
        self.assertIn("ent->frame->vel.y >= -0.25f", shad_patch)
        bp = (ROOT / "tools/build_port.py").read_text(encoding="utf-8")
        self.assertIn("simpShadow_embedded.flags |= 0x8000u;", bp)
        self.assertIn("if ((flg_move & 2) && !(flg_move & 4))", bp)
        self.assertIn("psp_gu_atomic_is_skinned((*sTableList[i].baseBucket)->OriginalData)", bp)

        # Draw distance defaults: DB01/DB03/DB06 original, DB02 220m.
        for sc in ("DB01", "DB03", "DB06"):
            self.assertIn(f'"{sc}"', dd)
        self.assertIn("psp_draw_distance_scene_default_cap", dd)
        self.assertIn("psp_gu_set_scene_draw_default_cap", entry)
        self.assertIn("psp_gu_set_scene_draw_default_cap(0.0f)", qm)


if __name__ == "__main__":
    unittest.main()
