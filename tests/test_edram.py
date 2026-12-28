"""Verify 2 MiB / 4 MiB eDRAM layout invariants, config parsing, alias/D-cache self-test, and VramCache >512 blocks."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class EdramTests(unittest.TestCase):
    def test_edram_layout_selftest_and_vram_capacity_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include "psp_edram.h"
#include "psp_vram_cache.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <vector>

struct FakeBarrier { void operator()() const {} };

struct FakeCacheOps {
    uint8_t* phys;
    uint8_t* cached_mirror;
    size_t len;
    bool broken_wb;
    bool broken_inv;
    void wb(void* ptr, unsigned bytes) const {
        if (broken_wb) return;
        size_t off = (size_t)((uint8_t*)ptr - cached_mirror);
        assert(off + bytes <= len);
        memcpy(phys + off, cached_mirror + off, bytes);
    }
    void inv(void* ptr, unsigned bytes) const {
        if (broken_inv) return;
        size_t off = (size_t)((uint8_t*)ptr - cached_mirror);
        assert(off + bytes <= len);
        memcpy(cached_mirror + off, phys + off, bytes);
    }
};

struct WbFn { FakeCacheOps* ops; void operator()(void* p, unsigned b) const { ops->wb(p, b); } };
struct InvFn { FakeCacheOps* ops; void operator()(void* p, unsigned b) const { ops->inv(p, b); } };

int main() {
    // 1. Config parsing (case-insensitive, comments, A/B tokens).
    PspEdramConfig cfg;
    psp_edram_default_config(&cfg);
    assert(cfg.mode == PSP_EDRAM_MODE_AUTO && cfg.want_list && cfg.want_clip &&
           cfg.want_im && cfg.want_vram && !cfg.clip_uncached);

    psp_edram_parse_config("# comment\n4MB no-im clip-uncached\n", &cfg);
    assert(cfg.mode == PSP_EDRAM_MODE_4M && cfg.want_list && cfg.want_clip &&
           !cfg.want_im && cfg.want_vram && cfg.clip_uncached);

    psp_edram_parse_config("2, no-list; vram=0, im=1 clip-uncached=0", &cfg);
    assert(cfg.mode == PSP_EDRAM_MODE_2M && !cfg.want_list && cfg.want_clip &&
           cfg.want_im && !cfg.want_vram && !cfg.clip_uncached);

    psp_edram_parse_config("auto list=1 clip=1 im=1 vram=1", &cfg);
    assert(cfg.mode == PSP_EDRAM_MODE_AUTO && cfg.want_list && cfg.want_clip &&
           cfg.want_im && cfg.want_vram);

    // 2. Exact legacy 2 MiB layout parity (DoubleBuffer & TripleBuffer).
    PspEdramLayout l;
    psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, false, &cfg, &l);
    assert(psp_edram_layout_is_valid(&l));
    assert(!l.active_4m && l.edram_bytes == PSP_EDRAM_2M_BYTES);
    assert(l.fb_bytes == 816u * 1024u && l.depth_offset == 544u * 1024u);
    assert(l.rtt_offset == 1920u * 1024u && l.rtt_bytes == 128u * 1024u && l.rtt_overlaps_vram);
    assert(l.vram_offset == 816u * 1024u && l.vram_bytes == 1232u * 1024u);
    assert(l.list_bytes == 0u && l.clip_bytes == 0u && l.im_bytes == 0u);

    psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, true, &cfg, &l);
    assert(psp_edram_layout_is_valid(&l));
    assert(!l.active_4m && l.fb_bytes == 1088u * 1024u && l.depth_offset == 816u * 1024u);
    assert(l.vram_offset == 1088u * 1024u && l.vram_bytes == 960u * 1024u);

    // Mode=2 forces 2 MiB even when 4 MiB hardware is reported.
    cfg.mode = PSP_EDRAM_MODE_2M;
    psp_edram_compute_layout(PSP_EDRAM_4M_BYTES, true, &cfg, &l);
    assert(psp_edram_layout_is_valid(&l) && !l.active_4m && l.vram_bytes == 960u * 1024u);

    // 3. Disjoint 4 MiB layouts across ALL 32 A/B combinations x Double/Triple buffer.
    cfg.mode = PSP_EDRAM_MODE_AUTO;
    for (int tb = 0; tb <= 1; ++tb) {
        for (int mask = 0; mask < 32; ++mask) {
            cfg.want_list = (uint8_t)((mask >> 0) & 1);
            cfg.want_clip = (uint8_t)((mask >> 1) & 1);
            cfg.want_im   = (uint8_t)((mask >> 2) & 1);
            cfg.want_vram = (uint8_t)((mask >> 3) & 1);
            cfg.clip_uncached = (uint8_t)((mask >> 4) & 1);
            psp_edram_compute_layout(PSP_EDRAM_4M_BYTES, tb != 0, &cfg, &l);
            assert(psp_edram_layout_is_valid(&l));
            assert(l.active_4m && !l.rtt_overlaps_vram);
            assert(l.clip_uncached == (uint8_t)(cfg.want_clip && cfg.clip_uncached));
            assert(!psp_edram_ranges_overlap(l.rtt_offset, l.rtt_bytes, l.vram_offset, l.vram_bytes));
            if (cfg.want_list) assert(l.list_bytes == 256u * 1024u);
            if (cfg.want_clip) assert(l.clip_bytes == 768u * 1024u);
            if (cfg.want_im)   assert(l.im_bytes == 96u * 1024u);
            if (!cfg.want_vram) {
                const uint32_t expected_cap = (tb ? 960u : 1232u) * 1024u;
                assert(l.vram_bytes == expected_cap);
            }
        }
    }

    // Check exact TripleBuffer all-on 4 MiB numbers.
    psp_edram_default_config(&cfg);
    psp_edram_compute_layout(PSP_EDRAM_4M_BYTES, true, &cfg, &l);
    assert(l.fb_bytes == 1088u * 1024u);
    assert(l.rtt_offset == 1088u * 1024u && l.rtt_bytes == 128u * 1024u);
    assert(l.list_offset == 1216u * 1024u && l.list_bytes == 256u * 1024u);
    assert(l.clip_offset == 1472u * 1024u && l.clip_bytes == 768u * 1024u);
    assert(l.im_offset == 2240u * 1024u && l.im_bytes == 96u * 1024u);
    assert(l.vram_offset == 2336u * 1024u && l.vram_bytes == 1760u * 1024u);

    // DoubleBuffer all-on 4 MiB: 2032 KiB VramCache.
    psp_edram_compute_layout(PSP_EDRAM_4M_BYTES, false, &cfg, &l);
    assert(l.vram_offset == 2064u * 1024u && l.vram_bytes == 2032u * 1024u);

    // Layout validator rejects overlapping RTT/VramCache in 4 MiB mode.
    PspEdramLayout bad = l;
    bad.rtt_offset = bad.vram_offset;
    assert(!psp_edram_layout_is_valid(&bad));

    // 4. Alias/mirror + D-cache coherency self-test and exact word restore.
    size_t n_off = 0;
    const uint32_t* offs = psp_edram_test_offsets(&n_off);
    assert(n_off >= 8);
    std::vector<uint8_t> phys4m(PSP_EDRAM_4M_BYTES, 0x5Du);
    std::vector<uint8_t> cached_hi(PSP_EDRAM_2M_BYTES, 0x5Du);
    for (size_t i = 0; i < n_off; ++i) {
        uint32_t lo_val = 0x11220000u + (uint32_t)i;
        uint32_t hi_val = 0x33440000u + (uint32_t)i;
        memcpy(&phys4m[offs[i]], &lo_val, 4);
        memcpy(&phys4m[PSP_EDRAM_2M_BYTES + offs[i]], &hi_val, 4);
        memcpy(&cached_hi[offs[i]], &hi_val, 4);
    }
    std::vector<uint8_t> snap = phys4m;

    FakeCacheOps ops = { phys4m.data() + PSP_EDRAM_2M_BYTES, cached_hi.data(), PSP_EDRAM_2M_BYTES, false, false };
    WbFn wb = { &ops };
    InvFn inv = { &ops };
    const char* fail = NULL;
    assert(psp_edram_self_test_upper_2m(
        (volatile uint32_t*)phys4m.data(),
        (volatile uint32_t*)(phys4m.data() + PSP_EDRAM_2M_BYTES),
        (volatile uint32_t*)cached_hi.data(),
        FakeBarrier(), wb, inv, offs, n_off, &fail) == 1);
    assert(memcmp(phys4m.data(), snap.data(), PSP_EDRAM_4M_BYTES) == 0);

    // Mirrored 2 MiB (PSP-1000 / alias): lo and hi point to the same 2 MiB array -> MUST FAIL and restore!
    std::vector<uint8_t> phys2m(PSP_EDRAM_2M_BYTES, 0x77u);
    std::vector<uint8_t> snap2m = phys2m;
    fail = NULL;
    assert(psp_edram_self_test_upper_2m(
        (volatile uint32_t*)phys2m.data(),
        (volatile uint32_t*)phys2m.data(),
        NULL,
        FakeBarrier(), wb, inv, offs, n_off, &fail) == 0);
    assert(fail != NULL && strcmp(fail, "alias_mirror_detected") == 0);
    assert(memcmp(phys2m.data(), snap2m.data(), PSP_EDRAM_2M_BYTES) == 0);

    // Broken D-cache writeback -> MUST FAIL with dcache_coherency_mismatch!
    ops.broken_wb = true;
    fail = NULL;
    assert(psp_edram_self_test_upper_2m(
        (volatile uint32_t*)phys4m.data(),
        (volatile uint32_t*)(phys4m.data() + PSP_EDRAM_2M_BYTES),
        (volatile uint32_t*)cached_hi.data(),
        FakeBarrier(), wb, inv, offs, n_off, &fail) == 0);
    assert(fail != NULL && strcmp(fail, "dcache_coherency_mismatch") == 0);
    assert(memcmp(phys4m.data(), snap.data(), PSP_EDRAM_4M_BYTES) == 0);
    ops.broken_wb = false;

    // Broken D-cache invalidate -> MUST FAIL with dcache_coherency_mismatch and restore!
    ops.broken_inv = true;
    fail = NULL;
    assert(psp_edram_self_test_upper_2m(
        (volatile uint32_t*)phys4m.data(),
        (volatile uint32_t*)(phys4m.data() + PSP_EDRAM_2M_BYTES),
        (volatile uint32_t*)cached_hi.data(),
        FakeBarrier(), wb, inv, offs, n_off, &fail) == 0);
    assert(fail != NULL && strcmp(fail, "dcache_coherency_mismatch") == 0);
    assert(memcmp(phys4m.data(), snap.data(), PSP_EDRAM_4M_BYTES) == 0);
    ops.broken_inv = false;

    // 5. Kernel fn pointer validation rejects stub error codes & misaligned/user addrs.
    assert(!psp_edram_is_valid_kernel_fn(0u));
    assert(!psp_edram_is_valid_kernel_fn(0x8002013Au));
    assert(!psp_edram_is_valid_kernel_fn(0x80000104u));
    assert(!psp_edram_is_valid_kernel_fn(0x08900000u));
    assert(!psp_edram_is_valid_kernel_fn(0x88012342u));
    assert(psp_edram_is_valid_kernel_fn(0x88012340u));
    assert(psp_edram_is_valid_kernel_fn(0xA8100000u));

    // 6. PspVramCache supports >512 small blocks in expanded 4 MiB budget (1760 KiB).
    assert(PspVramCache::kMaxBlocks >= 1024);
    PspVramCache vc = {};
    vc.reset(1760u * 1024u);
    std::vector<void*> owners(700, NULL);
    for (size_t i = 0; i < owners.size(); ++i) {
        uint32_t off = 0u;
        assert(vc.allocate(2048u, &owners[i], off));
        owners[i] = phys4m.data() + off;
        uint16_t hint = 0xFFFFu;
        vc.touch_offset_hint(off, hint);
        assert(hint != 0xFFFFu);
    }
    assert(vc.block_count == 701u && vc.used_bytes == 700u * 2048u);
    vc.on_ge_sync();
    vc.invalidate_all();
    assert(vc.used_bytes == 0u);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "test_edram.cpp"
            exe = Path(tmp) / "test_edram"
            cpp.write_text(code, encoding="utf-8")
            p = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)


if __name__ == "__main__":
    unittest.main()
