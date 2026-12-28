#pragma once

// Throttle + visibility gate for BC05 Prawn's Jumbotron closeup RTT camera.
// Rendering prawn_bind.dff (6 skinned atomics, 55 bones, 3536 tris) into an
// EDRAM RTT + synchronous sceGuCopyImage/sceGuSync every frame inside uloop
// costs ~7-8 ms/frame even when the boss is hidden or no screen is in view.
struct PspPrawnRttThrottle
{
    const void* owner;
    unsigned frame_counter;
    bool initialized;
    bool last_model_visible;

    void reset()
    {
        owner = 0;
        frame_counter = 0u;
        initialized = false;
        last_model_visible = false;
    }

    bool should_update(const void* cur_owner, bool model_visible, bool any_screen_in_view)
    {
        if (!initialized || owner != cur_owner)
        {
            owner = cur_owner;
            frame_counter = 0u;
            initialized = true;
            last_model_visible = model_visible;
            return true;
        }
        if (!model_visible)
        {
            if (last_model_visible)
            {
                last_model_visible = false;
                frame_counter = 0u;
                return true; // render one cleared frame when boss vanishes
            }
            return false;
        }
        if (!last_model_visible)
        {
            last_model_visible = true;
            frame_counter = 0u;
            return true; // refresh immediately when boss reappears
        }
        ++frame_counter;
        const unsigned interval = any_screen_in_view ? 4u : 16u;
        return (frame_counter % interval) == 0u;
    }
};
