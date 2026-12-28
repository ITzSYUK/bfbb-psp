#ifndef PSP_DUPLOTRON_TIMING_H
#define PSP_DUPLOTRON_TIMING_H

// Keep retail's 60-Hz tick units, with fractional ticks just like Jelly anger.
// Bits 0..3 report crossed warning thresholds; bit 4 reports the explosion.
static inline unsigned psp_duplotron_countdown(float& ticks, float dt)
{
    if (!(dt > 0.0f) || !(ticks > 0.0f)) return 0;
    float next = ticks - 60.0f * dt;
    if (next < 0.0001f) next = 0.0f;
    const float warning[] = {120.0f, 60.0f, 30.0f, 15.0f};
    unsigned events = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (ticks >= warning[i] && next < warning[i]) events |= 1u << i;
    if (next == 0.0f) events |= 0x10;
    ticks = next;
    return events;
}

#endif
