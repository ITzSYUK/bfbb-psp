"""Regression and ASan/UBSan logic tests for Boss Robo-Patrick (B201) stage 3 Bubble Bowl hit fix."""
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


class TestBossPatrickBubbleBowlFix(unittest.TestCase):
    def test_build_port_patches_boss_patrick_back_hit(self) -> None:
        if not SRC_ROOT.is_dir():
            self.skipTest("external/bfbb-zcanann not cloned")
        rel = "src/SB/Game/zNPCTypeBossPatrick.cpp"
        raw = (SRC_ROOT / rel).read_text(encoding="utf-8")
        out = build_port.normalize_source_text(rel, raw)
        self.assertIn('#include "xEntBoulder.h"', out)
        self.assertIn(
            "if (toEvent == eEventHit && from && from == globals.player.bubblebowl && to)",
            out,
        )
        self.assertIn("zEntEvent(from, boundEnt->driver, eEventHit, toParam);", out)
        self.assertIn(
            "if (!pspBackHit && dmg_type == DMGTYP_BUBBOWL && !vec_hit && who)",
            out,
        )
        self.assertIn("xVec3 bowlDir = ((xEntBoulder*)who)->vel;", out)
        # Idempotency check: re-running normalize_source_text must not duplicate patches.
        out2 = build_port.normalize_source_text(rel, out)
        self.assertEqual(out2.count("pspBackHit"), out.count("pspBackHit"))
        self.assertEqual(out2.count("boundEnt->driver"), out.count("boundEnt->driver"))

    def test_back_hit_and_bound_forward_logic_asan(self) -> None:
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>

struct Vec3 { float x, y, z; };
static float dot3(const Vec3& a, const Vec3& b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
static float len2(const Vec3& v) { return v.x*v.x + v.y*v.y + v.z*v.z; }
static Vec3 norm3(Vec3 v) {
    float l = sqrtf(len2(v));
    if (l > 1e-6f) { v.x /= l; v.y /= l; v.z /= l; }
    return v;
}

enum DmgType { DMGTYP_SIDE = 1, DMGTYP_CRUISEBUBBLE = 2, DMGTYP_BUBBOWL = 3 };
enum EventId { eEventHit = 58, eEventHit_BubbleBowl = 59 };

struct FakeBoss {
    uint32_t bossFlags;
    Vec3 pos;
    Vec3 at;
    int damageCalls;
};

struct FakeBowl {
    Vec3 vel;
};

struct FakeBoundEnt {
    FakeBoss* driver;
};

static int eval_back_hit(const FakeBoss& boss, const Vec3& playerPos,
                         DmgType dmg_type, const FakeBowl* bowl, const Vec3* vec_hit) {
    Vec3 toHit;
    if (vec_hit) {
        toHit = *vec_hit;
    } else {
        toHit.x = boss.pos.x - playerPos.x;
        toHit.y = boss.pos.y - playerPos.y;
        toHit.z = boss.pos.z - playerPos.z;
    }
    toHit.y = 0.0f;
    toHit = norm3(toHit);

    int pspBackHit = (dot3(toHit, boss.at) > 0.0f) ? 1 : 0;
    if (!pspBackHit && dmg_type == DMGTYP_BUBBOWL && !vec_hit && bowl) {
        Vec3 bowlDir = bowl->vel;
        bowlDir.y = 0.0f;
        if (len2(bowlDir) > 1e-4f) {
            bowlDir = norm3(bowlDir);
            if (dot3(bowlDir, boss.at) > 0.0f) {
                pspBackHit = 1;
            }
        }
    }
    return pspBackHit;
}

static void sim_damage(FakeBoss* boss, const Vec3& playerPos,
                       DmgType dmg_type, const FakeBowl* bowl, const Vec3* vec_hit) {
    boss->damageCalls++;
    if (!(boss->bossFlags & 4u)) return;
    if (eval_back_hit(*boss, playerPos, dmg_type, bowl, vec_hit)) {
        boss->bossFlags |= 8u;
    }
}

static void sim_bound_cb(const FakeBowl* from, const FakeBowl* activeBowl,
                         FakeBoundEnt* to, uint32_t toEvent, const Vec3& playerPos) {
    if (toEvent == eEventHit && from && from == activeBowl && to && to->driver) {
        sim_damage(to->driver, playerPos, DMGTYP_BUBBOWL, from, 0);
    }
}

int main() {
    // Patrick sits dizzy facing +Z (center of arena), back faces -Z (conveyor belt).
    FakeBoss pat = { 4u, { 0.0f, 0.0f, -6.0f }, { 0.0f, 0.0f, 1.0f }, 0 };
    FakeBoundEnt torsoBound = { &pat };

    // 1) Stage 3 conveyor carried SpongeBob ahead of Patrick (z = -3 > -6),
    //    while the Bubble Bowl thrown earlier is flying into Patrick's back (+Z).
    Vec3 playerMovedPast = { 12.0f, 0.0f, -3.0f };
    FakeBowl bowlIntoBack = { { -2.0f, 0.0f, 16.0f } };
    // BoundEventCB ignores duplicate eEventHit_BubbleBowl, forwards eEventHit once.
    sim_bound_cb(&bowlIntoBack, &bowlIntoBack, &torsoBound, eEventHit_BubbleBowl, playerMovedPast);
    assert(pat.damageCalls == 0);
    assert((pat.bossFlags & 8u) == 0u);
    sim_bound_cb(&bowlIntoBack, &bowlIntoBack, &torsoBound, eEventHit, playerMovedPast);
    assert(pat.damageCalls == 1);
    assert((pat.bossFlags & 8u) == 8u);

    // 2) Calling Damage again in the same frame (main NPC sphere also hit) is idempotent.
    sim_damage(&pat, playerMovedPast, DMGTYP_BUBBOWL, &bowlIntoBack, 0);
    assert((pat.bossFlags & 8u) == 8u);

    // 3) Front hit must STILL be rejected (SpongeBob in front, ball flying into face -Z).
    pat.bossFlags = 4u;
    Vec3 playerInFront = { 0.0f, 0.0f, 6.0f };
    FakeBowl bowlIntoFront = { { 0.0f, 0.0f, -16.0f } };
    sim_bound_cb(&bowlIntoFront, &bowlIntoFront, &torsoBound, eEventHit, playerInFront);
    assert((pat.bossFlags & 8u) == 0u);

    // 4) Non-dizzy Patrick (bossFlags & 4 == 0) must NOT take damage even from a back hit.
    pat.bossFlags = 0u;
    sim_bound_cb(&bowlIntoBack, &bowlIntoBack, &torsoBound, eEventHit, playerMovedPast);
    assert((pat.bossFlags & 8u) == 0u);

    // 5) Melee spin from front must STILL be rejected (only DMGTYP_BUBBOWL uses bowl vel).
    pat.bossFlags = 4u;
    sim_damage(&pat, playerInFront, DMGTYP_SIDE, &bowlIntoBack, 0);
    assert((pat.bossFlags & 8u) == 0u);

    // 6) Stationary ball (vel=0) from front must NOT trigger back hit.
    FakeBowl zeroBowl = { { 0.0f, 0.0f, 0.0f } };
    sim_bound_cb(&zeroBowl, &zeroBowl, &torsoBound, eEventHit, playerInFront);
    assert((pat.bossFlags & 8u) == 0u);

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "pat_bowl.cpp"
            exe = Path(tmp) / "pat_bowl"
            src.write_text(code, encoding="utf-8")
            res = subprocess.run(
                [
                    "g++",
                    "-std=c++98",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    str(src),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
