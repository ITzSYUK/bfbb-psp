"""Verify PspAsyncPresentState transitions and safety barriers under ASan/UBSan."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AsyncPresentTests(unittest.TestCase):
    def test_async_present_state_machine_and_barriers_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        code = r'''
#include "psp_async_present.h"
#include <assert.h>

struct Log {
    int syncs;
    int swaps;
    int last_op; // 1=sync, 2=swap
};
static Log g_log = { 0, 0, 0 };

struct SyncFn {
    void operator()() const {
        g_log.syncs++;
        g_log.last_op = 1;
    }
};
struct SwapFn {
    void operator()() const {
        assert(g_log.last_op == 1 || g_log.syncs > 0);
        g_log.swaps++;
        g_log.last_op = 2;
    }
};

struct TbEnv {
    uint32_t vcount;
    uint32_t waits;
    uint32_t last_fb;
    uint32_t active_scanout;
};
static TbEnv g_tb = { 100u, 0u, 1u, 1u };
struct GetVc { uint32_t operator()() const { return g_tb.vcount; } };
struct WaitVb {
    void operator()() const {
        g_tb.waits++;
        g_tb.vcount++;
        g_tb.active_scanout = g_tb.last_fb;
    }
};
struct SetFb {
    void operator()(uint32_t idx) const {
        g_tb.last_fb = idx;
    }
};

int main() {
    PspAsyncPresentState st;
    SyncFn sync_fn;
    SwapFn swap_fn;

    // 1. Async mode: ShowRaster defers sync+swap until next BeginUpdate.
    st.reset(true);
    assert(st.on_show_raster(true, sync_fn, swap_fn) == true);
    assert(st.ge_pending && st.swap_pending && st.async_presents == 1u);
    assert(g_log.syncs == 0 && g_log.swaps == 0);

    // Next frame BeginUpdate flushes sync then swap in order.
    st.finish_present(sync_fn, swap_fn);
    assert(!st.ge_pending && !st.swap_pending);
    assert(g_log.syncs == 1 && g_log.swaps == 1 && g_log.last_op == 2);

    // Idempotent second finish_present does nothing.
    st.finish_present(sync_fn, swap_fn);
    assert(g_log.syncs == 1 && g_log.swaps == 1);

    // 2. Resource destruction during upd(N+1) syncs GE early WITHOUT swapping display.
    assert(st.on_show_raster(true, sync_fn, swap_fn) == true);
    st.sync_ge_only(sync_fn, true);
    assert(!st.ge_pending && st.swap_pending && st.early_ge_syncs == 1u);
    assert(g_log.syncs == 2 && g_log.swaps == 1);

    // Repeat sync_ge_only is a no-op; subsequent finish_present only swaps (no double sync).
    st.sync_ge_only(sync_fn, true);
    assert(g_log.syncs == 2 && st.early_ge_syncs == 1u);
    st.finish_present(sync_fn, swap_fn);
    assert(!st.swap_pending && g_log.syncs == 2 && g_log.swaps == 2);

    // 3. Duplicate ShowRaster without BeginUpdate flushes prior frame cleanly before swapping.
    assert(st.on_show_raster(true, sync_fn, swap_fn) == true);
    assert(st.on_show_raster(false, sync_fn, swap_fn) == false);
    assert(!st.ge_pending && !st.swap_pending);
    assert(g_log.syncs == 3 && g_log.swaps == 4);

    // 4. Sync fallback mode (async-present-off.txt): ShowRaster runs sync + swap inline.
    g_log.syncs = g_log.swaps = g_log.last_op = 0;
    st.reset(false);
    assert(st.on_show_raster(true, sync_fn, swap_fn) == false);
    assert(!st.ge_pending && !st.swap_pending && st.async_presents == 0u);
    assert(g_log.syncs == 1 && g_log.swaps == 1);

    // 5. Triple-buffer ring: zero VBlank wait when vcount advanced (>=16.6ms),
    //    1 VBlank wait when vcount unchanged (<16.6ms fast frame, prevents tearing).
    PspTripleBufferState tb;
    tb.reset(true, g_tb.vcount);
    // Frame 0 finishes (draw=0): first present needs no wait, queues 0, next draw=1.
    uint32_t nxt = tb.swap(GetVc(), WaitVb(), SetFb());
    assert(nxt == 1u && g_tb.last_fb == 0u && tb.no_wait_swaps == 1u && tb.vblank_waits == 0u);
    // Slow frame (~34ms -> 2 VBlanks elapsed): LCD already moved to 0, 1 is finished, next draw=2 without wait!
    g_tb.vcount += 2u;
    g_tb.active_scanout = g_tb.last_fb;
    nxt = tb.swap(GetVc(), WaitVb(), SetFb());
    assert(nxt == 2u && g_tb.last_fb == 1u && nxt != g_tb.active_scanout && nxt != g_tb.last_fb);
    assert(tb.no_wait_swaps == 2u && tb.vblank_waits == 0u);
    // Fast frame (<16ms -> vcount unchanged): must wait 1 VBlank so LCD switches off buffer 0 before we draw into 0!
    nxt = tb.swap(GetVc(), WaitVb(), SetFb());
    assert(nxt == 0u && g_tb.last_fb == 2u && g_tb.waits == 1u && tb.vblank_waits == 1u);
    assert(nxt != g_tb.active_scanout && nxt != g_tb.last_fb);

    // 6. 30 FPS cap (min_vblanks=2): fast frame waits 2 VBlanks, 1-VBlank frame waits 1, >=2-VBlank frame waits 0.
    g_tb.waits = 0u;
    tb.reset(true, g_tb.vcount);
    // Initial present needs no wait.
    nxt = tb.swap(GetVc(), WaitVb(), SetFb(), 2u);
    assert(nxt == 1u && g_tb.waits == 0u && tb.no_wait_swaps == 1u);
    // Fast frame (0 VBlanks elapsed): waits 2 VBlanks -> steady 30 FPS.
    nxt = tb.swap(GetVc(), WaitVb(), SetFb(), 2u);
    assert(nxt == 2u && g_tb.waits == 2u && tb.vblank_waits == 2u);
    // Medium frame (1 VBlank elapsed ~20ms): waits 1 VBlank -> steady 30 FPS.
    g_tb.vcount += 1u;
    nxt = tb.swap(GetVc(), WaitVb(), SetFb(), 2u);
    assert(nxt == 0u && g_tb.waits == 3u && tb.vblank_waits == 3u);
    // Heavy frame (2 VBlanks elapsed ~34ms): 0 waits (no 20 FPS VSync cliff!).
    g_tb.vcount += 2u;
    nxt = tb.swap(GetVc(), WaitVb(), SetFb(), 2u);
    assert(nxt == 1u && g_tb.waits == 3u && tb.no_wait_swaps == 2u);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = Path(tmp) / "test_async.cpp"
            exe = Path(tmp) / "test_async"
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
