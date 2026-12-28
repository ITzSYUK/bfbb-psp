#ifndef BFBB_PSP_RENDER_PROFILE_H
#define BFBB_PSP_RENDER_PROFILE_H

#include <stdint.h>

enum PspSkinProfileStage { PSP_SKIN_SETUP, PSP_SKIN_BONES, PSP_SKIN_TINT,
                           PSP_SKIN_VERTICES, PSP_SKIN_SUBMIT, PSP_SKIN_STAGE_COUNT };
enum PspSkinProfilePath { PSP_SKIN_CPU, PSP_SKIN_GE, PSP_SKIN_REUSE };

struct PspSkinProfileStats
{
    uint32_t sampled, calls;
    uint32_t stage_us[PSP_SKIN_STAGE_COUNT];
    uint32_t path_us[3], path_calls[3];
    uint32_t total_us, wait_us;
    uint32_t worst_us, worst_vertices, worst_path, worst_flags;
};

// Only sampled diagnostic frames read extra timestamps. Timings are inclusive
// wall time; wait_us reports mid-frame GE blocking inside these scopes separately.
class PspSkinProfileScope
{
    PspSkinProfileStats* stats;
    uint64_t (*clock_us)();
    uint64_t start, last;
    uint32_t wait_start, vertices, flags, path, stage;
    const uint32_t* wait_counter;

public:
    PspSkinProfileScope(PspSkinProfileStats* out, uint64_t (*clock)(), uint64_t now,
                        const uint32_t* waits, uint32_t count)
        : stats(out), clock_us(clock), start(now), last(now),
          wait_start(out ? *waits : 0), vertices(count), flags(0),
          path(PSP_SKIN_CPU), stage(PSP_SKIN_SETUP), wait_counter(waits) {}

    void next(uint32_t next_stage)
    {
        if (!stats) return;
        uint64_t now = clock_us();
        stats->stage_us[stage] += (uint32_t)(now - last);
        last = now;
        stage = next_stage;
    }
    void route(uint32_t next_path, uint32_t reasons)
    {
        path = next_path;
        flags = reasons;
    }
    ~PspSkinProfileScope()
    {
        if (!stats) return;
        uint64_t now = clock_us();
        stats->stage_us[stage] += (uint32_t)(now - last);
        uint32_t elapsed = (uint32_t)(now - start);
        stats->total_us += elapsed;
        stats->wait_us += *wait_counter - wait_start;
        stats->path_us[path] += elapsed;
        ++stats->path_calls[path];
        ++stats->calls;
        if (elapsed > stats->worst_us)
        {
            stats->worst_us = elapsed;
            stats->worst_vertices = vertices;
            stats->worst_path = path;
            stats->worst_flags = flags;
        }
    }

private:
    PspSkinProfileScope(const PspSkinProfileScope&);
    PspSkinProfileScope& operator=(const PspSkinProfileScope&);
};

#endif
