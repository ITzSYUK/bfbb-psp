#ifndef PSP_HW_SAFETY_H
#define PSP_HW_SAFETY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Hardware safety helpers for PSP-3000 / ARK5 (Section 6 of PSP_NATIVE_FPS_PLAN.md).
// Header-only and host-testable under ASan/UBSan.

enum
{
    PSP_MS_IO_MAX_CHUNK = 64u * 1024u,
    PSP_DCACHE_LINE_BYTES = 64u,
    PSP_POWER_RING_CAP = 16u,
    PSP_POWER_RING_MASK = PSP_POWER_RING_CAP - 1u,
    PSP_POWER_RESUMING_FALLBACK_US = 2000000u
};

// Fast bitwise check for a 4x4 matrix uploaded to PSP GE (sceGuSetMatrix / sceGuBoneMatrix).
// Rejects NaN, Inf, and magnitudes >= 2^24 (which can stall or corrupt real PSP GE hardware).
static inline bool psp_ge_matrix_is_finite_raw(const float* m)
{
    if (!m) return false;
    uint32_t bad = 0u;
    for (int i = 0; i < 16; ++i)
    {
        uint32_t bits = 0u;
        memcpy(&bits, &m[i], sizeof(bits));
        const uint32_t exp = (bits >> 23) & 0xFFu;
        // exp >= (127 + 24) = 151 covers >= 2^24, Inf (255), and NaN (255).
        bad |= (exp >= (127u + 24u)) ? 1u : 0u;
    }
    return bad == 0u;
}

static inline size_t psp_ms_next_chunk_size(size_t remaining)
{
    return remaining > (size_t)PSP_MS_IO_MAX_CHUNK ? (size_t)PSP_MS_IO_MAX_CHUNK : remaining;
}

static inline void psp_align_dcache_range(uintptr_t addr, size_t size,
                                          uintptr_t* aligned_addr, size_t* aligned_size)
{
    if (!aligned_addr || !aligned_size) return;
    if (size == 0u)
    {
        *aligned_addr = addr & ~(uintptr_t)(PSP_DCACHE_LINE_BYTES - 1u);
        *aligned_size = 0u;
        return;
    }
    const uintptr_t mask = (uintptr_t)(PSP_DCACHE_LINE_BYTES - 1u);
    const uintptr_t start = addr & ~mask;
    const uintptr_t end = (addr + size + mask) & ~mask;
    *aligned_addr = start;
    *aligned_size = (size_t)(end - start);
}

struct PspPowerEvent
{
    uint32_t flags;
    uint32_t gen;
};

struct PspPowerState
{
    volatile uint32_t suspended;
    volatile uint32_t resuming;
    volatile uint32_t resume_generation;
    volatile uint32_t fallback_resumes;
    volatile uint64_t resuming_since_us;
    volatile uint32_t head;
    volatile uint32_t tail;
    PspPowerEvent ring[PSP_POWER_RING_CAP];
};

static inline void psp_power_state_init(PspPowerState* st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

// Callback-safe (4 KiB stack, zero locks/I/O/snprintf).
static inline void psp_power_state_on_callback(PspPowerState* st, uint32_t flags,
                                               uint32_t suspend_mask, uint32_t resuming_bit,
                                               uint32_t resume_complete_bit, uint64_t now_us)
{
    if (!st) return;
    if (flags & suspend_mask)
    {
        st->suspended = 1u;
        st->resuming = 0u;
    }
    if (flags & resuming_bit)
    {
        st->resuming = 1u;
        st->resuming_since_us = now_us;
    }
    if (flags & resume_complete_bit)
    {
        st->resume_generation = st->resume_generation + 1u;
        st->suspended = 0u;
        st->resuming = 0u;
    }
    const uint32_t h = st->head;
    if ((h - st->tail) < PSP_POWER_RING_CAP)
    {
        st->ring[h & PSP_POWER_RING_MASK].flags = flags;
        st->ring[h & PSP_POWER_RING_MASK].gen = st->resume_generation;
        st->head = h + 1u;
    }
}

// Poll 2-second fallback if firmware delivered RESUMING without RESUME_COMPLETE.
static inline void psp_power_state_poll_fallback(PspPowerState* st, uint64_t now_us)
{
    if (!st) return;
    if (st->suspended && st->resuming)
    {
        const uint64_t since = st->resuming_since_us;
        if (now_us >= since && (now_us - since) >= (uint64_t)PSP_POWER_RESUMING_FALLBACK_US)
        {
            st->resume_generation = st->resume_generation + 1u;
            st->fallback_resumes = st->fallback_resumes + 1u;
            st->suspended = 0u;
            st->resuming = 0u;
        }
    }
}

static inline bool psp_power_state_pop_event(PspPowerState* st, PspPowerEvent* out)
{
    if (!st || !out) return false;
    const uint32_t t = st->tail;
    if (t == st->head) return false;
    *out = st->ring[t & PSP_POWER_RING_MASK];
    st->tail = t + 1u;
    return true;
}

#endif
