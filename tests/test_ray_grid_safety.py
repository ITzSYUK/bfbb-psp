"""Regression tests for SpatulaGrabCB ray init, xRayHitsGrid flags/NaN guard, and NaN-safe xGrid clamping."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from tools import build_port

ROOT = Path(__file__).resolve().parents[1]
SRC_ROOT = ROOT / "external" / "bfbb-zcanann"


def _extract_func(source: str, signature: str, next_marker: str) -> str:
    start = source.index(signature)
    end = source.index(next_marker, start)
    return source[start:end]


class RayGridSafetyTests(unittest.TestCase):
    def test_normalize_patches_are_applied_and_idempotent(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        checks = [
            (
                "src/SB/Game/zEntPlayer.cpp",
                ("xRay3 r = {};", "r.min_t = 0.0f;"),
                (),
            ),
            (
                "src/SB/Core/x/xScene.cpp",
                (
                    "if (!grid || !grid->cells || grid->nx <= 0 || grid->nz <= 0)",
                    "!(ln.p1.x > -1e18f && ln.p1.x < 1e18f",
                ),
                ("r->flags |= (XRAY3_USE_MIN | XRAY3_USE_MAX);",),
            ),
            (
                "src/SB/Core/x/xGrid.cpp",
                ("if (!(cgridx >= 0.0f))", "if (!(pgridx >= 0.0f))"),
                (
                    "S32 x = (S32)MIN(grid->nx - 1, MAX(0.0f, cgridx));",
                    "grx = (S32)MIN(grid->nx - 1, MAX(0.0f, pgridx));",
                ),
            ),
            (
                "src/SB/Core/x/xGrid.h",
                ("if (!(x >= 0.0f)) x = 0.0f; else if (x > maxx) x = maxx;",),
                ("index.x = range_limit<U16>((U16)x, 0, grid.nx - 1);",),
            ),
        ]
        for rel, required, forbidden in checks:
            raw = (SRC_ROOT / rel).read_text(encoding="utf-8")
            cooked = build_port.normalize_source_text(rel, raw)
            for token in required:
                self.assertIn(token, cooked, f"Missing expected patch token in {rel}: {token}")
            for token in forbidden:
                self.assertNotIn(token, cooked, f"Unexpected unpatched token in {rel}: {token}")
            if rel != "src/SB/Game/zEntPlayer.cpp":
                self.assertEqual(
                    build_port.normalize_source_text(rel, cooked),
                    cooked,
                    f"normalize_source_text is not idempotent for {rel}",
                )
            else:
                cooked2 = build_port.normalize_source_text(rel, cooked)
                self.assertEqual(cooked2.count("xRay3 r = {};"), 1)
                self.assertEqual(cooked2.count("r.min_t = 0.0f;"), cooked.count("r.min_t = 0.0f;"))

    def test_anchor_drift_raises_instead_of_silently_skipping(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        rel = "src/SB/Core/x/xScene.cpp"
        raw = (SRC_ROOT / rel).read_text(encoding="utf-8")
        broken = raw.replace("r->flags |= (XRAY3_USE_MIN | XRAY3_USE_MAX);", "r->flags |= 0;", 1)
        with self.assertRaisesRegex(ValueError, "xRayHitsGrid header anchor"):
            build_port.normalize_source_text(rel, broken)

        rel_p = "src/SB/Game/zEntPlayer.cpp"
        raw_p = (SRC_ROOT / rel_p).read_text(encoding="utf-8")
        broken_p = raw_p.replace("xRay3 r;", "xRay3 ray_renamed;", 1)
        with self.assertRaisesRegex(ValueError, "SpatulaGrabCB xRay3 anchor"):
            build_port.normalize_source_text(rel_p, broken_p)

    def test_patched_xgrid_and_xrayhitsgrid_nan_and_use_min_safety_asan(self):
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host G++ unavailable; run in WSL")

        xgrid_cpp = build_port.normalize_source_text(
            "src/SB/Core/x/xGrid.cpp",
            (SRC_ROOT / "src/SB/Core/x/xGrid.cpp").read_text(encoding="utf-8"),
        )
        xgrid_h = build_port.normalize_source_text(
            "src/SB/Core/x/xGrid.h",
            (SRC_ROOT / "src/SB/Core/x/xGrid.h").read_text(encoding="utf-8"),
        )
        xscene_cpp = build_port.normalize_source_text(
            "src/SB/Core/x/xScene.cpp",
            (SRC_ROOT / "src/SB/Core/x/xScene.cpp").read_text(encoding="utf-8"),
        )

        fn_get_cell = _extract_func(
            xgrid_cpp,
            "void xGridGetCell(xGrid* grid, F32 x, F32 y, F32 z, S32& grx, S32& grz)",
            "xGridBound* xGridIterFirstCell(",
        )
        fn_get_index = _extract_func(
            xgrid_h[xgrid_h.index("#define XGRID_GET_INDEX_DEFINED"):],
            "grid_index get_grid_index(const xGrid& grid, F32 x, F32 z)",
            "#endif // XGRID_GET_INDEX_DEFINED",
        )
        fn_ray_hits_grid = _extract_func(
            xscene_cpp,
            "void xRayHitsGrid(xGrid* grid, xScene* sc, xRay3* r, xRayEntCallback rentcb, xQCData* qcr,",
            "void xRayHitsTikiLandableEnt(",
        )

        harness = (
            r'''
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <limits>

typedef float F32;
typedef int8_t S8;
typedef int32_t S32;
typedef uint16_t U16;
typedef uint32_t U32;
typedef uint8_t U8;

#define XRAY3_USE_MIN (1 << 10)
#define XRAY3_USE_MAX (1 << 11)

struct xVec3 { F32 x, y, z; };
struct xLine3 { xVec3 p1, p2; };
struct xRay3 { xVec3 origin, dir; F32 min_t, max_t; S32 flags; };
struct xQCData { S8 xmin, ymin, zmin, zmin_dup, xmax, ymax, zmax, zmax_dup; xVec3 min, max; };
struct xBound { U8 pad[64]; xQCData qcd; };
struct xEnt { S32 tag; };
struct xScene { S32 dummy; };
struct xGridBound {
    void* data;
    U16 gx, gz;
    U8 ingrid, oversize, deleted, gpad;
    xGridBound** head;
    xGridBound* next;
};
struct xGrid {
    U8 ingrid_id, pad[3];
    U16 nx, nz;
    F32 minx, minz, maxx, maxz;
    F32 csizex, csizez, inv_csizex, inv_csizez, maxr;
    xGridBound** cells;
    xGridBound* other;
};
struct xGridIterator {
    xGridBound** listhead;
    xGridBound* curcell;
    U32 delfound;
};
struct grid_index { U16 x, z; };
typedef void (*xRayEntCallback)(xScene*, xRay3*, xQCData*, xEnt*, void*);

static inline bool xeq(F32 a, F32 b, F32 tol) {
    F32 d = a - b;
    return (d < 0.0f ? -d : d) <= tol;
}
static inline bool xQuickCullIsects(const xQCData*, const xQCData*) { return true; }

static int g_iter_calls = 0;
static inline xGridBound* xGridIterFirstCell(xGridBound** head, xGridIterator& it) {
    ++g_iter_calls;
    assert(g_iter_calls < 4096);
    if (!head || !*head) {
        it.listhead = NULL;
        it.curcell = NULL;
        it.delfound = 0;
        return NULL;
    }
    it.listhead = head;
    it.curcell = *head;
    it.delfound = 0;
    return it.curcell;
}
static inline xGridBound* xGridIterFirstCell(xGrid* grid, S32 grx, S32 grz, xGridIterator& it) {
    assert(grx >= 0 && grx < grid->nx);
    assert(grz >= 0 && grz < grid->nz);
    return xGridIterFirstCell(grid->cells + grz * grid->nx + grx, it);
}
static inline xGridBound* xGridIterNextCell(xGridIterator& it) {
    if (it.curcell) it.curcell = it.curcell->next;
    return it.curcell;
}
'''
            + "\n"
            + fn_get_cell
            + "\n"
            + fn_get_index
            + "\n"
            + fn_ray_hits_grid
            + "\n"
            + r'''
struct CellEntry {
    xGridBound gb;
    xBound bound;
};

static int g_hits = 0;
static void count_cb(xScene*, xRay3*, xQCData*, xEnt* ent, void*) {
    if (ent) g_hits += ent->tag;
}

int main() {
    const F32 qnan = std::numeric_limits<F32>::quiet_NaN();
    const F32 inf = std::numeric_limits<F32>::infinity();

    xGridBound* cells[16] = {};
    xGrid grid = {};
    grid.nx = 4;
    grid.nz = 4;
    grid.minx = -20.0f;
    grid.minz = -20.0f;
    grid.maxx = 20.0f;
    grid.maxz = 20.0f;
    grid.csizex = 10.0f;
    grid.csizez = 10.0f;
    grid.inv_csizex = 0.1f;
    grid.inv_csizez = 0.1f;
    grid.cells = cells;

    // 1. NaN / Inf / out-of-range coordinates must clamp cleanly into [0, nx-1] / [0, nz-1]
    const F32 bad_vals[] = { qnan, -qnan, inf, -inf, -1e30f, 1e30f, -0.001f, 0.0f, 19.999f, 20.0f };
    for (size_t i = 0; i < sizeof(bad_vals) / sizeof(bad_vals[0]); ++i) {
        for (size_t j = 0; j < sizeof(bad_vals) / sizeof(bad_vals[0]); ++j) {
            S32 gx = -99, gz = -99;
            xGridGetCell(&grid, bad_vals[i], 0.0f, bad_vals[j], gx, gz);
            assert(gx >= 0 && gx < grid.nx);
            assert(gz >= 0 && gz < grid.nz);
            grid_index gi = get_grid_index(grid, bad_vals[i], bad_vals[j]);
            assert(gi.x < grid.nx && gi.z < grid.nz);
        }
    }

    // Specific expected mappings: NaN/-Inf -> 0, +Inf -> nx-1
    {
        S32 gx = -1, gz = -1;
        xGridGetCell(&grid, qnan, 0.0f, -inf, gx, gz);
        assert(gx == 0 && gz == 0);
        xGridGetCell(&grid, inf, 0.0f, 1e20f, gx, gz);
        assert(gx == 3 && gz == 3);
        grid_index gi = get_grid_index(grid, qnan, inf);
        assert(gi.x == 0 && gi.z == 3);
    }

    // Place a test entity in cell (2, 2) covering x in [0, 10], z in [0, 10]
    xEnt ent = { 7 };
    CellEntry entry = {};
    entry.gb.data = &ent;
    cells[2 * grid.nx + 2] = &entry.gb;
    xScene sc = {};
    xQCData qcr = {};

    // 2. SpatulaGrabCB exact regression: flags = XRAY3_USE_MAX only, min_t = NaN garbage!
    {
        xRay3 r = {};
        r.origin = { 1.0f, 0.0f, 1.0f };
        r.dir = { 0.6f, 0.0f, 0.8f };
        r.min_t = qnan;
        r.max_t = 5.0f;
        r.flags = XRAY3_USE_MAX;
        g_hits = 0;
        g_iter_calls = 0;
        xRayHitsGrid(&grid, &sc, &r, count_cb, &qcr, NULL);
        assert(r.flags == XRAY3_USE_MAX);
        assert(g_hits == 7);
        assert(g_iter_calls > 0 && g_iter_calls < 32);
    }

    // 3. Explicit XRAY3_USE_MIN with NaN or Inf must bail out safely without spinning
    {
        xRay3 r = {};
        r.origin = { 1.0f, 0.0f, 1.0f };
        r.dir = { 0.0f, 0.0f, -1.0f };
        r.min_t = qnan;
        r.max_t = 5.0f;
        r.flags = XRAY3_USE_MIN | XRAY3_USE_MAX;
        g_hits = 0;
        g_iter_calls = 0;
        xRayHitsGrid(&grid, &sc, &r, count_cb, &qcr, NULL);
        assert(g_hits == 0 && g_iter_calls == 0);

        r.min_t = inf;
        xRayHitsGrid(&grid, &sc, &r, count_cb, &qcr, NULL);
        assert(g_hits == 0 && g_iter_calls == 0);
    }

    // 4. Empty/null grid must bail out safely
    {
        xGrid empty = {};
        xRay3 r = { { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, 0.0f, 5.0f, XRAY3_USE_MIN | XRAY3_USE_MAX };
        g_hits = 0;
        g_iter_calls = 0;
        xRayHitsGrid(&empty, &sc, &r, count_cb, &qcr, NULL);
        assert(g_hits == 0 && g_iter_calls == 0);
    }

    // 5. Normal XRAY3_USE_MIN | XRAY3_USE_MAX ray with min_t skips start cell and still hits cell (2,2)
    {
        xRay3 r = {};
        r.origin = { -5.0f, 0.0f, -5.0f };
        r.dir = { 0.70710678f, 0.0f, 0.70710678f };
        r.min_t = 8.0f;
        r.max_t = 12.0f;
        r.flags = XRAY3_USE_MIN | XRAY3_USE_MAX;
        g_hits = 0;
        g_iter_calls = 0;
        xRayHitsGrid(&grid, &sc, &r, count_cb, &qcr, NULL);
        assert(g_hits == 7);
    }
    return 0;
}
'''
        )

        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / "ray_grid_safety.cpp"
            exe_path = Path(tmp) / "ray_grid_safety"
            src_path.write_text(harness, encoding="utf-8")
            comp = subprocess.run(
                [
                    compiler,
                    "-std=c++11",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Wno-unused-parameter",
                    "-Wno-unused-variable",
                    "-Wno-unused-but-set-variable",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    str(src_path),
                    "-o",
                    str(exe_path),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stderr)
            res = subprocess.run([str(exe_path)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)


if __name__ == "__main__":
    unittest.main()
