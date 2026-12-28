#ifndef BFBB_PSP_ASYNC_PRESENT_H
#define BFBB_PSP_ASYNC_PRESENT_H

#include <stdint.h>

// Asynchronous CPU/GE frame presentation state machine (Phase 3 Step 3.2).
//
// In async mode, RwCameraShowRaster() closes the GE display list with sceGuFinish()
// and returns immediately without blocking on sceGuSync() or sceDisplayWaitVblankStart().
// While the GE finishes drawing the tail of frame N in the background, the main CPU
// immediately runs frame N+1's upd + plyr + cam (~8-10 ms, touching no GE/VRAM buffers).
// Before frame N+1 opens its GE list in psp_gu_camera_begin_update(), finish_present()
// syncs the already-completed GE (~0 us wait), waits for VBlank, and swaps buffers.
//
// Two separate pending bits keep resource destruction safe without stalling on VBlank:
//   - ge_pending   : GE may still read frame N's display list, scratch buffers, or VRAM.
//                    Cleared by sync_ge_only() before any raster/VRAM/geometry free.
//   - swap_pending : Frame N has been finished on GE but not yet presented via swap.
//                    Cleared by finish_present() before next frame's BeginUpdate,
//                    screenshot readback, scene transition, or duplicate ShowRaster.

struct PspAsyncPresentState
{
    bool enabled;
    bool ge_pending;
    bool swap_pending;
    uint32_t async_presents;
    uint32_t early_ge_syncs;

    void reset(bool enable_async)
    {
        enabled = enable_async;
        ge_pending = false;
        swap_pending = false;
        async_presents = 0u;
        early_ge_syncs = 0u;
    }

    template <typename SyncFn>
    void sync_ge_only(SyncFn sync_fn, bool is_early_barrier)
    {
        if (!ge_pending) return;
        sync_fn();
        ge_pending = false;
        if (is_early_barrier) ++early_ge_syncs;
    }

    template <typename SyncFn, typename SwapFn>
    void finish_present(SyncFn sync_fn, SwapFn swap_fn)
    {
        if (ge_pending)
        {
            sync_fn();
            ge_pending = false;
        }
        if (swap_pending)
        {
            swap_fn();
            swap_pending = false;
        }
    }

    // Called at RwCameraShowRaster():
    //   - list_was_open: true iff a GE list was open and closed with sceGuFinish() now.
    //   - Returns true iff caller deferred sync+swap (async mode); false if caller ran them inline.
    template <typename SyncFn, typename SwapFn>
    bool on_show_raster(bool list_was_open, SyncFn sync_fn, SwapFn swap_fn)
    {
        // If a previous frame was still waiting to swap (e.g. duplicate ShowRaster
        // without BeginUpdate), flush it cleanly before handling this call.
        if (ge_pending || swap_pending)
        {
            finish_present(sync_fn, swap_fn);
        }
        if (enabled && list_was_open)
        {
            ge_pending = true;
            swap_pending = true;
            ++async_presents;
            return true;
        }
        if (list_was_open)
        {
            sync_fn();
        }
        swap_fn();
        return false;
    }
};

// Triple-buffer swap ring (Phase 3 Step 3.3, default ON; opt-out via triple-buffer-off.txt).
// Three 512x272x2 color buffers (0, 272 KiB, 544 KiB) + 272 KiB Z = 1088 KiB,
// leaving 960 KiB for EDRAM VramCache.
// After GE completes drawing into `draw_idx`, queues it via SETBUF_NEXTFRAME:
//   - If >=1 VBlank has elapsed since the previous queue (vcount != last_present_vcount),
//     buffer `(draw_idx + 1) % 3` is guaranteed no longer scanned out -> ZERO VBlank wait,
//     eliminating the 33.4 ms -> 50.0 ms (20 FPS) VSync cliff.
//   - If 0 VBlanks elapsed (fast <16.6 ms frame), waits 1 VBlank so the LCD finishes
//     switching off `(draw_idx + 1) % 3` before drawing into it (tear-free 60 FPS cap).
struct PspTripleBufferState
{
    bool enabled;
    bool has_presented;
    uint32_t draw_idx;
    uint32_t last_disp_idx;
    uint32_t last_present_vcount;
    uint32_t no_wait_swaps;
    uint32_t vblank_waits;

    void reset(bool enable_tb, uint32_t initial_vcount)
    {
        enabled = enable_tb;
        has_presented = false;
        draw_idx = 0u;
        last_disp_idx = 1u;
        last_present_vcount = initial_vcount;
        no_wait_swaps = 0u;
        vblank_waits = 0u;
    }

    template <typename GetVcountFn, typename WaitVblankFn, typename SetFbFn>
    uint32_t swap(GetVcountFn get_vcount, WaitVblankFn wait_vblank, SetFbFn set_fb,
                  uint32_t min_vblanks = 1u)
    {
        if (min_vblanks < 1u) min_vblanks = 1u;
        const uint32_t finished_idx = draw_idx;
        const uint32_t next_idx = (draw_idx + 1u) % 3u;
        uint32_t vc = get_vcount();
        if (has_presented)
        {
            uint32_t waited = 0u;
            while ((uint32_t)(vc - last_present_vcount) < min_vblanks)
            {
                wait_vblank();
                vc = get_vcount();
                ++vblank_waits;
                ++waited;
                if (waited >= min_vblanks + 2u) break;
            }
            if (waited == 0u) ++no_wait_swaps;
        }
        else
        {
            ++no_wait_swaps;
        }
        set_fb(finished_idx);
        last_disp_idx = finished_idx;
        last_present_vcount = vc;
        has_presented = true;
        draw_idx = next_idx;
        return next_idx;
    }
};

#endif // BFBB_PSP_ASYNC_PRESENT_H
