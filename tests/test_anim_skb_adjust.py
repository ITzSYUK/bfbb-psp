"""Host ASan/UBSan tests for psp_anim_skb.h (_iAnimSKBExtractTranslate / _iAnimSKBAdjustTranslate)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AnimSkbAdjustTests(unittest.TestCase):
    def test_istubs_wires_adjust_translate(self):
        src = (ROOT / "src/port/Core/psp/iStubs.cpp").read_text(encoding="utf-8")
        self.assertIn('#include "psp_anim_skb.h"', src)
        self.assertIn("psp_anim_skb_adjust_translate<iAnimSKBHeader, iAnimSKBKey>", src)
        self.assertIn("psp_anim_skb_extract_translate<iAnimSKBHeader, iAnimSKBKey, xVec3>", src)

    def test_extract_and_adjust_translate_asan_ubsan(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host g++ unavailable; run in WSL")

        code = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <vector>
#include "psp_anim_skb.h"

struct TestHeader {
    uint32_t Magic;
    uint32_t Flags;
    uint16_t BoneCount;
    uint16_t TimeCount;
    uint32_t KeyCount;
    float Scale[3];
};

struct TestKey {
    uint16_t TimeIndex;
    int16_t Quat[4];
    int16_t Tran[3];
};

struct TestVec3 {
    float x, y, z;
};

static std::vector<uint8_t> build_skb(
    uint16_t bcount,
    const std::vector<float>& times,
    const float scale[3],
    const std::vector<std::vector<TestVec3>>& bone_pos)
{
    // Build a standard BFBB SKB layout: keys grouped per bone for each time sample,
    // followed by times[tcount], followed by offsets[(tcount - 1) * bcount].
    const uint16_t tcount = (uint16_t)times.size();
    const uint32_t kcount = (uint32_t)bcount * (uint32_t)tcount;
    const size_t total = sizeof(TestHeader) + kcount * sizeof(TestKey) +
                         tcount * sizeof(float) + (size_t)(tcount - 1) * bcount * sizeof(uint16_t);
    std::vector<uint8_t> buf(total, 0);
    TestHeader* hdr = (TestHeader*)buf.data();
    hdr->Magic = 0x424B5331u;
    hdr->Flags = 0u;
    hdr->BoneCount = bcount;
    hdr->TimeCount = tcount;
    hdr->KeyCount = kcount;
    hdr->Scale[0] = scale[0];
    hdr->Scale[1] = scale[1];
    hdr->Scale[2] = scale[2];

    TestKey* keys = (TestKey*)(hdr + 1);
    float* tarr = (float*)(keys + kcount);
    uint16_t* offs = (uint16_t*)(tarr + tcount);

    for (uint16_t t = 0; t < tcount; ++t) tarr[t] = times[t];

    // Keys stored contiguously per bone: bone b occupies [b * tcount .. b * tcount + tcount - 1].
    for (uint16_t b = 0; b < bcount; ++b) {
        for (uint16_t t = 0; t < tcount; ++t) {
            TestKey& k = keys[b * tcount + t];
            k.TimeIndex = t;
            k.Quat[3] = 32767;
            const TestVec3& p = bone_pos[b][t];
            k.Tran[0] = psp_anim_skb_clamp_s16(scale[0] > 0.0f ? p.x / scale[0] : 0.0f);
            k.Tran[1] = psp_anim_skb_clamp_s16(scale[1] > 0.0f ? p.y / scale[1] : 0.0f);
            k.Tran[2] = psp_anim_skb_clamp_s16(scale[2] > 0.0f ? p.z / scale[2] : 0.0f);
        }
    }
    for (uint16_t t = 0; t + 1 < tcount; ++t) {
        for (uint16_t b = 0; b < bcount; ++b) {
            offs[t * bcount + b] = (uint16_t)(b * tcount + t);
        }
    }
    return buf;
}

static TestVec3 eval_key(const TestHeader* hdr, uint32_t bone, uint32_t t_idx) {
    const TestKey* keys = (const TestKey*)(hdr + 1);
    const TestKey& k = keys[bone * hdr->TimeCount + t_idx];
    TestVec3 v;
    v.x = hdr->Scale[0] * (float)k.Tran[0];
    v.y = hdr->Scale[1] * (float)k.Tran[1];
    v.z = hdr->Scale[2] * (float)k.Tran[2];
    return v;
}

static void test_ledge_grab_player_init_scenario() {
    // Mirrors zEntPlayer.cpp::PlayerLedgeInit for SpongeBob / Patrick / Sandy:
    // 1) ExtractTranslate pulls pelvis (bone 1) trajectory and zeroes bone 1 keys.
    // 2) AdjustTranslate adds idle pelvis height (+0.78m) back into bone 1 keys.
    //    If AdjustTranslate were a no-op, bone 1 stays at y=0 and player clips into ledge!
    std::vector<float> times = { 0.0f, 0.25f, 0.50f, 0.75f, 1.0f };
    float scale[3] = { 0.0001f, 0.0001f, 0.0001f };
    std::vector<std::vector<TestVec3>> pos(3, std::vector<TestVec3>(5));
    for (int t = 0; t < 5; ++t) {
        float u = (float)t / 4.0f;
        // Bone 0 (root) stays near (0.05, 0.10, -0.02)
        pos[0][t] = { 0.05f, 0.10f, -0.02f };
        // Bone 1 (pelvis) climbs up from y=-0.60 to y=+0.82 and forward z=0.0 to 0.65
        pos[1][t] = { 0.0f, -0.60f + 1.42f * u, 0.65f * u };
        // Bone 2 (head/hand) has its own small local offset
        pos[2][t] = { -0.15f, 0.35f, 0.20f };
    }
    std::vector<uint8_t> blob = build_skb(3, times, scale, pos);
    TestHeader* hdr = (TestHeader*)blob.data();

    TestVec3 tran_table[60];
    int32_t count = psp_anim_skb_extract_translate<TestHeader, TestKey, TestVec3>(hdr, 1, tran_table, 60);
    assert(count == 31); // 0..30 at 30fps over 1.0s
    assert(fabsf(tran_table[0].y - (-0.60f)) < 0.005f);
    assert(fabsf(tran_table[count - 1].y - 0.82f) < 0.005f);
    assert(fabsf(tran_table[count - 1].z - 0.65f) < 0.005f);

    // Bone 1 must be zeroed immediately after extract
    for (uint32_t t = 0; t < 5; ++t) {
        TestVec3 v = eval_key(hdr, 1, t);
        assert(v.x == 0.0f && v.y == 0.0f && v.z == 0.0f);
    }

    // Idle pelvis height exceeds remaining bones' max Y (0.35m), forcing outScale[1] rescale!
    float idle_pelvis[3] = { 0.02f, 0.78f, -0.04f };
    psp_anim_skb_adjust_translate<TestHeader, TestKey>(hdr, 1, idle_pelvis, idle_pelvis);

    for (uint32_t t = 0; t < 5; ++t) {
        TestVec3 b1 = eval_key(hdr, 1, t);
        assert(fabsf(b1.x - 0.02f) < 0.002f);
        assert(fabsf(b1.y - 0.78f) < 0.002f);
        assert(fabsf(b1.z - (-0.04f)) < 0.002f);

        // Other bones must preserve exact world translations after Scale[1] grew!
        TestVec3 b0 = eval_key(hdr, 0, t);
        assert(fabsf(b0.x - 0.05f) < 0.002f);
        assert(fabsf(b0.y - 0.10f) < 0.002f);
        assert(fabsf(b0.z - (-0.02f)) < 0.002f);

        TestVec3 b2 = eval_key(hdr, 2, t);
        assert(fabsf(b2.x - (-0.15f)) < 0.002f);
        assert(fabsf(b2.y - 0.35f) < 0.002f);
        assert(fabsf(b2.z - 0.20f) < 0.002f);
    }
}

static void test_bbash_linear_ramp_and_zero_oldmax_fpu_safety() {
    // 1) PlayerHackFixBbashMiss linear ramp (0.0 -> -0.55) on bone 1 when ALL prior Y keys are 0.
    //    Verifies zero divide-by-zero / NaN / Inf when oldmax[1] == 0.0f!
    std::vector<float> times = { 0.0f, 0.5f, 1.0f };
    float scale[3] = { 0.0001f, 0.0001f, 0.0001f };
    std::vector<std::vector<TestVec3>> pos(2, std::vector<TestVec3>(3));
    for (int t = 0; t < 3; ++t) {
        pos[0][t] = { 0.0f, 0.0f, 0.0f };
        pos[1][t] = { 0.0f, 0.0f, 0.0f };
    }
    std::vector<uint8_t> blob = build_skb(2, times, scale, pos);
    TestHeader* hdr = (TestHeader*)blob.data();

    float start_t[3] = { 0.0f, 0.0f, 0.0f };
    float end_t[3]   = { 0.0f, -0.55f, 0.0f };
    psp_anim_skb_adjust_translate<TestHeader, TestKey>(hdr, 1, start_t, end_t);

    assert(isfinite(hdr->Scale[1]) && hdr->Scale[1] > 0.0f);
    assert(fabsf(eval_key(hdr, 1, 0).y - 0.0f) < 0.002f);
    assert(fabsf(eval_key(hdr, 1, 1).y - (-0.275f)) < 0.002f);
    assert(fabsf(eval_key(hdr, 1, 2).y - (-0.55f)) < 0.002f);
    assert(fabsf(eval_key(hdr, 0, 1).y - 0.0f) < 0.002f);

    // 2) Huge target exceeding 32767 * initial Scale[1] (3.2767m) with zero oldmax
    float big_t[3] = { 0.0f, 10.0f, 0.0f };
    psp_anim_skb_adjust_translate<TestHeader, TestKey>(hdr, 1, big_t, big_t);
    assert(isfinite(hdr->Scale[1]) && hdr->Scale[1] > 0.0f);
    assert(fabsf(eval_key(hdr, 1, 0).y - 10.0f) < 0.01f);
    assert(fabsf(eval_key(hdr, 1, 2).y - 9.45f) < 0.01f);

    // 3) Degenerate times (timelast == timefirst) and null guards
    std::vector<float> flat_times = { 0.5f, 0.5f };
    std::vector<std::vector<TestVec3>> pos2(2, std::vector<TestVec3>(2));
    std::vector<uint8_t> blob2 = build_skb(2, flat_times, scale, pos2);
    TestHeader* hdr2 = (TestHeader*)blob2.data();
    float s2[3] = { 0.0f, 0.5f, 0.0f };
    float e2[3] = { 0.0f, 1.0f, 0.0f };
    psp_anim_skb_adjust_translate<TestHeader, TestKey>(hdr2, 1, s2, e2);
    assert(isfinite(hdr2->Scale[1]));
    assert(fabsf(eval_key(hdr2, 1, 0).y - 0.5f) < 0.005f);

    psp_anim_skb_adjust_translate<TestHeader, TestKey>(NULL, 1, s2, e2);
    psp_anim_skb_adjust_translate<TestHeader, TestKey>(hdr2, 99, s2, e2);
}

int main() {
    test_ledge_grab_player_init_scenario();
    test_bbash_linear_ramp_and_zero_oldmax_fpu_safety();
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_anim_skb_adjust.cpp"
            exe = Path(tmp) / "test_anim_skb_adjust"
            src.write_text(code, encoding="utf-8")
            cmd = [
                compiler, "-std=c++11", "-Wall", "-Wextra", "-Werror",
                "-O2", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                f"-I{ROOT / 'src/port/include'}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
