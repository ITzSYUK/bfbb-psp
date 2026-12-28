#ifndef BFBB_PSP_FRAME_TIMING_H
#define BFBB_PSP_FRAME_TIMING_H

#include <stdint.h>

// Update + render wall time, excluding measured GE and VBlank blocking.
// This is elapsed preparation time, not a scheduler CPU utilization counter.
static inline uint64_t psp_frame_cpu_us(uint64_t start, uint64_t end,
                                      uint32_t gpu_wait, uint32_t vblank_wait)
{
    const uint64_t elapsed = end >= start ? end - start : 0;
    const uint64_t waits = (uint64_t)gpu_wait + vblank_wait;
    return elapsed > waits ? elapsed - waits : 0;
}

#endif
