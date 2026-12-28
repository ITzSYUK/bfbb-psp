#ifndef BFBB_PSP_VRAM_CACHE_H
#define BFBB_PSP_VRAM_CACHE_H

#include <stdint.h>
#include <string.h>

// Bounded, GE-fence-safe LRU block cache for PSP EDRAM texture memory.
// Blocks touched in the active display list (active_fence == fence_epoch) are
// never evicted or overwritten until on_ge_sync() confirms GE finished reading.
struct PspVramCache
{
    enum { kMaxBlocks = 1024, kMinSplitRemainder = 64 };

    struct Block
    {
        uint32_t offset;
        uint32_t size;
        void** owner_slot;
        uint32_t active_fence;
        uint32_t lru_tick;
        bool used;
    };

    Block blocks[kMaxBlocks];
    uint32_t block_count;
    uint32_t budget;
    uint32_t used_bytes;
    uint32_t peak_used_bytes;
    uint32_t fence_epoch;
    uint32_t lru_clock;
    uint32_t failed_request_size;
    uint64_t evictions;
    uint64_t avoided_searches;

    uint32_t bump_lru()
    {
        ++lru_clock;
        if (lru_clock == 0u)
        {
            for (uint32_t i = 0; i < block_count; ++i) blocks[i].lru_tick = 0u;
            lru_clock = 1u;
        }
        return lru_clock;
    }

    void reset(uint32_t initial_budget)
    {
        invalidate_all();
        budget = initial_budget & ~15u;
        used_bytes = 0;
        peak_used_bytes = 0;
        fence_epoch = 1u;
        lru_clock = 0;
        evictions = 0;
        avoided_searches = 0;
        if (budget > 0)
        {
            block_count = 1u;
            blocks[0].offset = 0;
            blocks[0].size = budget;
            blocks[0].owner_slot = NULL;
            blocks[0].active_fence = 0;
            blocks[0].lru_tick = 0;
            blocks[0].used = false;
        }
        else
        {
            block_count = 0;
        }
    }

    void invalidate_all()
    {
        failed_request_size = 0;
        for (uint32_t i = 0; i < block_count; ++i)
        {
            if (blocks[i].used && blocks[i].owner_slot)
            {
                *blocks[i].owner_slot = NULL;
            }
        }
        used_bytes = 0;
        if (budget > 0)
        {
            block_count = 1u;
            blocks[0].offset = 0;
            blocks[0].size = budget;
            blocks[0].owner_slot = NULL;
            blocks[0].active_fence = fence_epoch;
            blocks[0].lru_tick = 0;
            blocks[0].used = false;
        }
        else
        {
            block_count = 0;
        }
    }

    void coalesce_free()
    {
        if (block_count <= 1u) return;
        uint32_t dst = 0;
        for (uint32_t src = 1u; src < block_count; ++src)
        {
            Block& cur = blocks[dst];
            const Block& nxt = blocks[src];
            if (!cur.used && !nxt.used &&
                cur.active_fence != fence_epoch && nxt.active_fence != fence_epoch)
            {
                cur.size += nxt.size;
                if (nxt.active_fence > cur.active_fence) cur.active_fence = nxt.active_fence;
            }
            else
            {
                ++dst;
                if (dst != src) blocks[dst] = nxt;
            }
        }
        block_count = dst + 1u;
    }

    void on_ge_sync()
    {
        failed_request_size = 0;
        ++fence_epoch;
        if (fence_epoch == 0u)
        {
            for (uint32_t i = 0; i < block_count; ++i) blocks[i].active_fence = 0u;
            fence_epoch = 1u;
        }
        coalesce_free();
    }

    void resize_budget(uint32_t new_budget)
    {
        new_budget &= ~15u;
        if (new_budget == budget) return;
        failed_request_size = 0;
        if (new_budget > budget)
        {
            uint32_t add = new_budget - budget;
            if (block_count > 0 && !blocks[block_count - 1u].used &&
                blocks[block_count - 1u].active_fence != fence_epoch)
            {
                blocks[block_count - 1u].size += add;
            }
            else if (block_count < kMaxBlocks)
            {
                Block& tail = blocks[block_count++];
                tail.offset = budget;
                tail.size = add;
                tail.owner_slot = NULL;
                tail.active_fence = 0u;
                tail.lru_tick = 0u;
                tail.used = false;
            }
            else
            {
                return;
            }
            budget = new_budget;
            return;
        }

        while (block_count > 0)
        {
            Block& last = blocks[block_count - 1u];
            if (last.offset >= new_budget)
            {
                if (last.used)
                {
                    if (last.owner_slot) *last.owner_slot = NULL;
                    used_bytes -= last.size;
                    ++evictions;
                }
                --block_count;
                continue;
            }
            if (last.offset + last.size > new_budget)
            {
                if (last.used)
                {
                    if (last.owner_slot) *last.owner_slot = NULL;
                    used_bytes -= last.size;
                    ++evictions;
                    last.used = false;
                    last.owner_slot = NULL;
                }
                last.size = new_budget - last.offset;
            }
            break;
        }
        budget = new_budget;
    }

    int find_block_by_offset(uint32_t off) const
    {
        uint32_t lo = 0, hi = block_count;
        while (lo < hi)
        {
            uint32_t mid = lo + ((hi - lo) >> 1);
            if (blocks[mid].offset == off) return (int)mid;
            if (blocks[mid].offset < off) lo = mid + 1u;
            else hi = mid;
        }
        return -1;
    }

    void touch_offset(uint32_t off)
    {
        int idx = find_block_by_offset(off);
        if (idx >= 0 && blocks[idx].used)
        {
            blocks[idx].active_fence = fence_epoch;
            blocks[idx].lru_tick = bump_lru();
        }
    }

    void touch_offset_hint(uint32_t off, uint16_t& idx_hint)
    {
        uint32_t idx = (uint32_t)idx_hint;
        if (idx >= block_count || blocks[idx].offset != off)
        {
            int found = find_block_by_offset(off);
            if (found < 0)
            {
                idx_hint = 0xFFFFu;
                return;
            }
            idx = (uint32_t)found;
            idx_hint = (uint16_t)idx;
        }
        if (blocks[idx].used)
        {
            blocks[idx].active_fence = fence_epoch;
            blocks[idx].lru_tick = bump_lru();
        }
    }

    void release_offset(uint32_t off)
    {
        int idx = find_block_by_offset(off);
        if (idx < 0) return;
        Block& b = blocks[idx];
        if (b.used)
        {
            if (b.owner_slot) *b.owner_slot = NULL;
            used_bytes -= b.size;
            b.used = false;
            b.owner_slot = NULL;
        }
        if (b.active_fence != fence_epoch)
        {
            failed_request_size = 0;
            coalesce_free();
        }
    }

    bool allocate(uint32_t req_bytes, void** owner_slot, uint32_t& out_offset,
                  bool remember_no_space = true)
    {
        uint32_t aligned = (req_bytes + 15u) & ~15u;
        if (aligned == 0u || aligned > budget || !owner_slot) return false;
        if (remember_no_space && failed_request_size && aligned >= failed_request_size)
        {
            ++avoided_searches;
            return false;
        }

        // 1. Best-fit among free blocks not referenced by the current open GE list.
        int best_free = -1;
        uint32_t best_size = ~0u;
        for (uint32_t i = 0; i < block_count; ++i)
        {
            const Block& b = blocks[i];
            if (!b.used && b.active_fence != fence_epoch && b.size >= aligned)
            {
                if (best_free < 0 || b.size < best_size)
                {
                    best_free = (int)i;
                    best_size = b.size;
                    if (b.size == aligned) break;
                }
            }
        }

        uint32_t target_idx = 0;
        if (best_free >= 0)
        {
            target_idx = (uint32_t)best_free;
        }
        else
        {
            // 2. Evict contiguous cold window (no blocks with active_fence == fence_epoch)
            // having minimum max(lru_tick), tie-breaking on evicted live bytes and span.
            int best_l = -1;
            int best_r = -1;
            uint32_t best_max_lru = ~0u;
            uint32_t best_evict_bytes = ~0u;
            uint32_t best_span = ~0u;

            uint32_t l = 0;
            while (l < block_count)
            {
                if (blocks[l].active_fence == fence_epoch) { ++l; continue; }
                uint32_t span = 0;
                uint32_t ev_bytes = 0;
                uint32_t max_lru = 0u;
                uint32_t r = l;
                bool blocked = false;
                while (r < block_count && span < aligned)
                {
                    if (blocks[r].active_fence == fence_epoch) { blocked = true; break; }
                    span += blocks[r].size;
                    if (blocks[r].used)
                    {
                        ev_bytes += blocks[r].size;
                        if (blocks[r].lru_tick > max_lru) max_lru = blocks[r].lru_tick;
                    }
                    ++r;
                }
                if (blocked)
                {
                    l = r + 1u;
                    continue;
                }
                if (span >= aligned)
                {
                    if (best_l < 0 || max_lru < best_max_lru ||
                        (max_lru == best_max_lru && (ev_bytes < best_evict_bytes ||
                         (ev_bytes == best_evict_bytes && span < best_span))))
                    {
                        best_l = (int)l;
                        best_r = (int)(r - 1u);
                        best_max_lru = max_lru;
                        best_evict_bytes = ev_bytes;
                        best_span = span;
                    }
                }
                ++l;
            }
            if (best_l < 0)
            {
                // Touched spans stay fenced, even if their owners are released.
                // Until the next sync or budget change, no larger span can appear.
                if (remember_no_space) failed_request_size = aligned;
                return false;
            }

            for (int k = best_l; k <= best_r; ++k)
            {
                if (blocks[k].used)
                {
                    if (blocks[k].owner_slot) *blocks[k].owner_slot = NULL;
                    used_bytes -= blocks[k].size;
                    ++evictions;
                }
            }
            target_idx = (uint32_t)best_l;
            blocks[target_idx].size = best_span;
            blocks[target_idx].used = false;
            blocks[target_idx].owner_slot = NULL;
            blocks[target_idx].active_fence = 0u;
            blocks[target_idx].lru_tick = 0u;
            uint32_t removed = (uint32_t)(best_r - best_l);
            if (removed > 0 && (uint32_t)best_r + 1u < block_count)
            {
                memmove(&blocks[target_idx + 1u], &blocks[best_r + 1],
                        (size_t)(block_count - (uint32_t)best_r - 1u) * sizeof(Block));
            }
            block_count -= removed;
        }

        Block& b = blocks[target_idx];
        uint32_t rem = b.size - aligned;
        if (rem >= kMinSplitRemainder && block_count < kMaxBlocks)
        {
            if (target_idx + 1u < block_count)
            {
                memmove(&blocks[target_idx + 2u], &blocks[target_idx + 1u],
                        (size_t)(block_count - target_idx - 1u) * sizeof(Block));
            }
            ++block_count;
            Block& split = blocks[target_idx + 1u];
            split.offset = blocks[target_idx].offset + aligned;
            split.size = rem;
            split.owner_slot = NULL;
            split.active_fence = 0u;
            split.lru_tick = 0u;
            split.used = false;
            blocks[target_idx].size = aligned;
        }

        Block& alloc_blk = blocks[target_idx];
        alloc_blk.used = true;
        alloc_blk.owner_slot = owner_slot;
        alloc_blk.active_fence = fence_epoch;
        alloc_blk.lru_tick = bump_lru();
        used_bytes += alloc_blk.size;
        if (used_bytes > peak_used_bytes) peak_used_bytes = used_bytes;
        out_offset = alloc_blk.offset;
        return true;
    }
};

#endif
