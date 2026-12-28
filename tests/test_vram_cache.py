"""Verify GE-fence safety, LRU eviction, release, RTT budget shrink, and >64 KiB entries in PspVramCache."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VramCacheTests(unittest.TestCase):
    def test_vram_cache_lru_fence_and_rtt_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include "psp_vram_cache.h"
#include <assert.h>
#include <stdio.h>
#include <vector>

struct Tex { void* vram; uint32_t size; };

static void verify_invariants(const PspVramCache& c) {
    assert(c.block_count > 0 && c.block_count <= PspVramCache::kMaxBlocks);
    uint32_t off = 0, used = 0;
    for (uint32_t i = 0; i < c.block_count; ++i) {
        const PspVramCache::Block& b = c.blocks[i];
        assert(b.offset == off);
        assert((b.size & 15u) == 0 && b.size > 0);
        if (b.used) {
            assert(b.owner_slot && *b.owner_slot);
            used += b.size;
        } else {
            assert(b.owner_slot == NULL);
        }
        off += b.size;
    }
    assert(off == c.budget);
    assert(used == c.used_bytes);
}

int main() {
    static uint8_t edram[1232 * 1024];
    PspVramCache cache = {};
    cache.reset(1232 * 1024);
    verify_invariants(cache);

    // 1. Allocate >64 KiB textures (e.g. 128 KiB and 256 KiB) cleanly.
    Tex big1 = {NULL, 128 * 1024}, big2 = {NULL, 256 * 1024};
    uint32_t o1 = 0, o2 = 0;
    assert(cache.allocate(big1.size, &big1.vram, o1));
    big1.vram = edram + o1;
    assert(cache.allocate(big2.size, &big2.vram, o2));
    big2.vram = edram + o2;
    verify_invariants(cache);

    // 2. Fill the rest of the 1232 KiB cache inside the same fence_epoch.
    std::vector<Tex> items(64);
    for (size_t i = 0; i < items.size(); ++i) {
        items[i].vram = NULL;
        items[i].size = 32 * 1024;
    }
    size_t placed = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        uint32_t off = 0;
        if (cache.allocate(items[i].size, &items[i].vram, off)) {
            items[i].vram = edram + off;
            ++placed;
        }
    }
    assert(placed == 26); // 128 + 256 + 26*32 = 1216 KiB
    // Within the SAME open GE list, active blocks MUST NOT be evicted!
    Tex extra = {NULL, 32 * 1024};
    uint32_t extra_off = 0;
    assert(!cache.allocate(extra.size, &extra.vram, extra_off));
    assert(big1.vram != NULL && big2.vram != NULL);

    // A cached failure must agree with the full search, including when a
    // fenced owner is released, but must not block a smaller request or growth.
    PspVramCache full = {};
    full.reset(256);
    Tex held = {NULL, 160}, spare = {NULL, 96};
    uint32_t off = 0;
    assert(full.allocate(held.size, &held.vram, off));
    held.vram = edram + off;
    assert(!full.allocate(112, &spare.vram, extra_off));
    assert(!full.allocate(128, &spare.vram, extra_off));
    assert(full.avoided_searches == 1);
    full.release_offset(off);
    assert(!full.allocate(128, &spare.vram, extra_off, false));
    assert(full.allocate(spare.size, &spare.vram, extra_off));
    spare.vram = edram + extra_off;
    full.resize_budget(512);
    assert(full.allocate(112, &held.vram, off));
    held.vram = edram + off;
    full.invalidate_all();

    // 3. Advance GE sync; touch big1 so big2 becomes colder, then allocate 256 KiB.
    cache.on_ge_sync();
    cache.touch_offset(o1);
    for (size_t i = 0; i < placed; ++i) cache.touch_offset((uint32_t)((uint8_t*)items[i].vram - edram));
    Tex big3 = {NULL, 192 * 1024};
    uint32_t o3 = 0;
    assert(cache.allocate(big3.size, &big3.vram, o3));
    big3.vram = edram + o3;
    // big2 must have been evicted (coldest LRU), while big1 and items stayed!
    assert(big2.vram == NULL && big1.vram != NULL);
    verify_invariants(cache);

    // 4. Release a block in the same active GE list: slot cannot be reused until on_ge_sync!
    cache.on_ge_sync();
    cache.touch_offset(o3);
    cache.release_offset(o3);
    assert(big3.vram == NULL);
    // Cannot reuse o3's range while active_fence == fence_epoch!
    uint32_t o4 = 0;
    Tex big4 = {NULL, 192 * 1024};
    // Total free might be enough only if o3 is freed; here o3 is blocked until sync:
    uint64_t ev_before = cache.evictions;
    assert(cache.allocate(big4.size, &big4.vram, o4));
    assert(o4 != o3); // forced to evict cold blocks elsewhere rather than overwrite live GE range
    big4.vram = edram + o4;
    assert(cache.evictions > ev_before);
    cache.on_ge_sync(); // now o3 range coalesces and becomes allocatable
    verify_invariants(cache);

    // 5. RTT budget shrink by 128 KiB and restore without full cache flush.
    cache.on_ge_sync();
    cache.resize_budget((1232 - 128) * 1024);
    verify_invariants(cache);
    assert(cache.used_bytes <= (1232 - 128) * 1024);
    cache.resize_budget(1232 * 1024);
    verify_invariants(cache);

    // 6. Stress 2000 random allocations/touches/releases across 200 frames without fragment overflow.
    Tex pool[120] = {};
    unsigned rng = 42;
    for (int f = 0; f < 200; ++f) {
        cache.on_ge_sync();
        for (int k = 0; k < 25; ++k) {
            rng = rng * 1664525u + 1013904223u;
            size_t idx = (rng >> 16) % 120;
            Tex& t = pool[idx];
            if (t.vram) {
                if ((rng & 7u) == 0u) {
                    cache.release_offset((uint32_t)((uint8_t*)t.vram - edram));
                    assert(t.vram == NULL);
                } else {
                    cache.touch_offset((uint32_t)((uint8_t*)t.vram - edram));
                }
            } else {
                t.size = (1u + ((rng >> 8) % 16u)) * 4096u;
                uint32_t off = 0;
                if (cache.allocate(t.size, &t.vram, off)) {
                    t.vram = edram + off;
                }
            }
        }
        verify_invariants(cache);
    }

    cache.invalidate_all();
    for (int i = 0; i < 120; ++i) assert(pool[i].vram == NULL);
    verify_invariants(cache);
    // Invalidate followed by GE sync must leave full budget immediately allocatable.
    cache.on_ge_sync();
    Tex after_reset = {NULL, 128 * 1024};
    uint32_t ar_off = 0;
    assert(cache.allocate(after_reset.size, &after_reset.vram, ar_off));
    after_reset.vram = edram + ar_off;
    // Releasing a non-fenced block clears failed_request_size so freed space is immediately reusable.
    cache.on_ge_sync();
    PspVramCache rel = {};
    rel.reset(256);
    Tex t1 = {NULL, 128}, t2 = {NULL, 128}, t3 = {NULL, 128};
    uint32_t ro1 = 0, ro2 = 0, ro3 = 0;
    assert(rel.allocate(t1.size, &t1.vram, ro1)); t1.vram = edram + ro1;
    rel.on_ge_sync();
    assert(rel.allocate(t2.size, &t2.vram, ro2)); t2.vram = edram + ro2;
    assert(!rel.allocate(200, &t3.vram, ro3));
    assert(rel.failed_request_size == 208);
    rel.release_offset(ro1);
    assert(rel.failed_request_size == 0);
    assert(rel.allocate(t3.size, &t3.vram, ro3)); t3.vram = edram + ro3;
    rel.invalidate_all();
    puts("vram cache passed");
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "vram_cache"
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-I", str(ROOT / "src/port/include"), "-x", "c++", "-", "-o", str(exe)],
                input=code, text=True, capture_output=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], text=True, capture_output=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn("vram cache passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
