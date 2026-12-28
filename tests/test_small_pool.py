"""Verify PspSmallPool segregated 4 KiB page allocator under ASan/UBSan."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SmallPoolTests(unittest.TestCase):
    def test_small_pool_stress_and_page_reclamation_asan(self):
        if not shutil.which("gcc"):
            self.skipTest("Host gcc unavailable; run in WSL")
        code = r'''
#define _POSIX_C_SOURCE 200112L
#include "psp_small_pool.h"
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static uint32_t g_rng = 0x12345678u;
static uint32_t next_u32(void) {
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}

typedef struct {
    void *ptr;
    size_t sz;
    uint8_t tag;
    int from_pool;
} LiveRec;

int main(void) {
    void *backing = NULL;
    assert(posix_memalign(&backing, PSP_SMALL_POOL_PAGE_BYTES, PSP_SMALL_POOL_BYTES) == 0);
    PspSmallPool pool;
    psp_small_pool_init(&pool, backing, PSP_SMALL_POOL_BYTES);
    assert(pool.enabled == 1);
    assert(pool.free_page_count == PSP_SMALL_POOL_PAGES);

    /* 1. Simulate 20 scene transitions with shifting size-class profiles:
     *    ensure every page is reclaimed to free_page_count == 384 after each scene. */
    LiveRec recs[4096];
    memset(recs, 0, sizeof(recs));
    for (int scene = 0; scene < 20; ++scene) {
        size_t base_sz = (size_t)32u << (scene % PSP_SMALL_POOL_CLASSES);
        int count = (scene % 2 == 0) ? 1500 : 2500;
        for (int i = 0; i < count; ++i) {
            size_t sz = (i % 5 == 0) ? ((next_u32() % 2032u) + 17u) : base_sz;
            if (sz > PSP_SMALL_POOL_MAX_TOTAL) sz = PSP_SMALL_POOL_MAX_TOTAL;
            void *p = psp_small_pool_alloc(&pool, sz);
            int from_pool = (p != NULL);
            if (!p) p = malloc(sz);
            assert(p != NULL);
            if (from_pool) {
                assert(((uintptr_t)p & 15u) == 0u);
                assert(psp_small_pool_owns(&pool, p));
            }
            uint8_t tag = (uint8_t)((scene * 31 + i) & 0xFF);
            memset(p, tag, sz);
            recs[i].ptr = p;
            recs[i].sz = sz;
            recs[i].tag = tag;
            recs[i].from_pool = from_pool;
        }
        /* Free half in random order, churn again, then verify and free all. */
        for (int i = 0; i < count; i += 2) {
            uint8_t *b = (uint8_t *)recs[i].ptr;
            assert(b[0] == recs[i].tag && b[recs[i].sz - 1] == recs[i].tag);
            if (recs[i].from_pool) assert(psp_small_pool_free(&pool, recs[i].ptr) == 1);
            else free(recs[i].ptr);
            recs[i].ptr = NULL;
        }
        for (int i = 0; i < count; i += 2) {
            size_t sz = (next_u32() % 2048u) + 1u;
            void *p = psp_small_pool_alloc(&pool, sz);
            int from_pool = (p != NULL);
            if (!p) p = malloc(sz);
            assert(p != NULL);
            uint8_t tag = (uint8_t)((scene * 7 + i + 3) & 0xFF);
            memset(p, tag, sz);
            recs[i].ptr = p;
            recs[i].sz = sz;
            recs[i].tag = tag;
            recs[i].from_pool = from_pool;
        }
        for (int i = 0; i < count; ++i) {
            uint8_t *b = (uint8_t *)recs[i].ptr;
            assert(b[0] == recs[i].tag && b[recs[i].sz - 1] == recs[i].tag);
            if (recs[i].from_pool) assert(psp_small_pool_free(&pool, recs[i].ptr) == 1);
            else free(recs[i].ptr);
            recs[i].ptr = NULL;
        }
        assert(pool.live_slots == 0u);
        assert(pool.pages_used == 0u);
        assert(pool.free_page_count == PSP_SMALL_POOL_PAGES);
    }

    /* 2. Exhaust all pool pages with 2048B blocks (2 slots per 4 KiB page) and verify clean fallback. */
    enum { kMaxSlots = (int)(PSP_SMALL_POOL_PAGES * 2u) };
    void *big[kMaxSlots];
    for (int i = 0; i < kMaxSlots; ++i) {
        big[i] = psp_small_pool_alloc(&pool, 2048u);
        assert(big[i] != NULL);
    }
    assert(pool.free_page_count == 0u);
    assert(psp_small_pool_alloc(&pool, 2048u) == NULL);
    assert(pool.alloc_fallbacks >= 1u);
    for (int i = 0; i < kMaxSlots; ++i) {
        assert(psp_small_pool_free(&pool, big[i]) == 1);
    }
    assert(pool.live_slots == 0u && pool.free_page_count == PSP_SMALL_POOL_PAGES);

    /* 3. Non-owned pointer returns 0. */
    void *ext = malloc(64);
    assert(psp_small_pool_free(&pool, ext) == 0);
    free(ext);

    free(backing);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cfile = Path(tmp) / "test_pool.c"
            exe = Path(tmp) / "test_pool"
            cfile.write_text(code, encoding="utf-8")
            p = subprocess.run(
                ["gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/platform/psp"),
                 str(cfile), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)


if __name__ == "__main__":
    unittest.main()
