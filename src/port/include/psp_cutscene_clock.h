#ifndef BFBB_PSP_CUTSCENE_CLOCK_H
#define BFBB_PSP_CUTSCENE_CLOCK_H
#include <stdint.h>

// The game dt is smoothed and capped for physics. Streamed audio keeps real
// time, so a cutscene needs the elapsed time between its own updates instead.
struct PspCutsceneClock
{
    uint64_t previous;
    unsigned generation;
    bool valid;
    void reset() { valid = false; }
    float step(uint64_t now, unsigned resume_generation)
    {
        const bool continuous = valid && generation == resume_generation && now >= previous;
        const float dt = continuous ? (float)(now - previous) * 1.0e-6f : 0.0f;
        previous = now;
        generation = resume_generation;
        valid = true;
        return dt;
    }
};
#endif
