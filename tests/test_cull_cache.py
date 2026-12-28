"""Per-epoch iModelCull -> iModelRender cache: C++98 ASan/UBSan verification."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CullCacheTests(unittest.TestCase):
    def test_cull_cache_cpp98_asan(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        code = r'''
#include "psp_cull_cache.h"
#include <assert.h>
#include <stdint.h>

int main()
{
    PspModelCullCache cache = {};
    int cam1 = 1, cam2 = 2;
    int m1 = 10, m2 = 20;
    int mat1 = 100, mat2 = 200;

    PspCullCacheSphere s1 = { 1.0f, 2.0f, 3.0f, 4.5f };
    PspCullCacheSphere out_s = { 0, 0, 0, 0 };
    int out_r = -1;

    // 1. Cold miss + store + hit
    assert(!cache.lookup(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, out_r, out_s));
    assert(cache.lookup_pre_cls(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f) == -1);
    cache.store(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, PSP_CULL_INSIDE, s1);

    assert(cache.lookup(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, out_r, out_s));
    assert(out_r == PSP_CULL_INSIDE);
    assert(out_s.cx == 1.0f && out_s.cy == 2.0f && out_s.cz == 3.0f && out_s.r == 4.5f);
    assert(cache.lookup_pre_cls(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f) == 1);

    // 2. Scale / matrix change (e.g. xModelRenderSingle Scale.x) must miss!
    assert(!cache.lookup(1, &cam1, &m1, &mat1, 2.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, out_r, out_s));
    assert(cache.lookup_pre_cls(1, &cam1, &m1, &mat1, 2.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f) == -1);
    assert(!cache.lookup(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.1f, 6.0f, 7.0f, out_r, out_s));

    // 3. Camera change must miss!
    assert(!cache.lookup(1, &cam2, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, out_r, out_s));

    // 4. BOUNDARY -> pre_cls == 0 + restores cached world sphere, OUTSIDE -> pre_cls == -1
    PspCullCacheSphere s2 = { 10.0f, 0.0f, 0.0f, 2.0f };
    PspCullCacheSphere restored = { 0, 0, 0, 0 };
    cache.store(1, &cam1, &m2, &mat2, 1.0f, 1.0f, 1.0f, 10.0f, 0.0f, 0.0f, PSP_CULL_BOUNDARY, s2);
    assert(cache.lookup_pre_cls(1, &cam1, &m2, &mat2, 1.0f, 1.0f, 1.0f, 10.0f, 0.0f, 0.0f, &restored) == 0);
    assert(restored.cx == 10.0f && restored.cy == 0.0f && restored.cz == 0.0f && restored.r == 2.0f);

    cache.store(1, &cam1, &m2, &mat2, 1.0f, 1.0f, 1.0f, 10.0f, 0.0f, 0.0f, PSP_CULL_OUTSIDE, s2);
    assert(cache.lookup(1, &cam1, &m2, &mat2, 1.0f, 1.0f, 1.0f, 10.0f, 0.0f, 0.0f, out_r, out_s));
    assert(out_r == PSP_CULL_OUTSIDE);
    assert(cache.lookup_pre_cls(1, &cam1, &m2, &mat2, 1.0f, 1.0f, 1.0f, 10.0f, 0.0f, 0.0f) == -1);

    // 5. Epoch bump invalidates in O(1), and wraparound (< active_epoch) clears stale tags
    assert(!cache.lookup(2, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, out_r, out_s));
    assert(cache.lookup_pre_cls(2, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f) == -1);
    cache.store(5, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, PSP_CULL_INSIDE, s1);
    assert(cache.lookup_pre_cls(5, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f) == 1);
    assert(!cache.lookup(1, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f, out_r, out_s));
    assert(cache.lookup_pre_cls(5, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 5.0f, 6.0f, 7.0f) == -1);

    // 6. Epoch 0 is always ignored (uninitialized / no camera)
    cache.store(0, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 0, 0, 0, PSP_CULL_INSIDE, s1);
    assert(!cache.lookup(0, &cam1, &m1, &mat1, 1.0f, 1.0f, 1.0f, 0, 0, 0, out_r, out_s));

    // 7. 32-bit hash_rot3x3: -0.0f normalization, rotation sensitivity, hashed lookup/store, 512-slot capacity
    uint32_t h_pos0 = PspModelCullCache::hash_rot3x3(1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    uint32_t h_neg0 = PspModelCullCache::hash_rot3x3(1.0f, 1.0f, 1.0f, -0.0f, -0.0f, -0.0f, -0.0f, -0.0f, -0.0f);
    uint32_t h_rot  = PspModelCullCache::hash_rot3x3(0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, -1.0f, 0.0f);
    assert(h_pos0 == h_neg0);
    assert(h_pos0 != h_rot);
    assert(PspModelCullCache::kSlots == 512);
    cache.store_hashed(7, &cam1, &m1, &mat1, h_rot, 3.0f, 4.0f, 5.0f, PSP_CULL_INSIDE, s1);
    assert(cache.lookup_hashed(7, &cam1, &m1, &mat1, h_rot, 3.0f, 4.0f, 5.0f, out_r, out_s));
    assert(out_r == PSP_CULL_INSIDE);
    assert(!cache.lookup_hashed(7, &cam1, &m1, &mat1, h_pos0, 3.0f, 4.0f, 5.0f, out_r, out_s));

    // Fill >256 visible instances sharing a model with 64-byte RwMatrix-stride transforms:
    // 512-slot 2-way cache (256 sets) must retain 100% of 320 instances with zero evictions.
    struct FakeMat { float v[16]; };
    FakeMat mats_arr[320];
    for (int i = 0; i < 320; ++i)
    {
        mats_arr[i].v[0] = (float)i;
        PspCullCacheSphere sp = { (float)i, 0.0f, 0.0f, 1.0f };
        cache.store_hashed(8, &cam1, &m1, &mats_arr[i], h_pos0, (float)i, 0.0f, 0.0f, PSP_CULL_INSIDE, sp);
    }
    int retained = 0;
    for (int i = 0; i < 320; ++i)
    {
        if (cache.lookup_hashed(8, &cam1, &m1, &mats_arr[i], h_pos0, (float)i, 0.0f, 0.0f, out_r, out_s))
            ++retained;
    }
    assert(retained == 320);

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / 'test_cull_cache.cpp'
            bin_path = Path(tmp) / 'test_cull_cache'
            src_path.write_text(code, encoding='utf-8')
            cmd = [
                'g++', '-std=c++98', '-O2', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined',
                f'-I{ROOT / "src/port/include"}',
                str(src_path), '-o', str(bin_path),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, msg=res.stderr + res.stdout)
            run = subprocess.run([str(bin_path)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, msg=run.stderr + run.stdout)


if __name__ == '__main__':
    unittest.main()
