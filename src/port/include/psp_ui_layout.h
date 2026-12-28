#pragma once

namespace psp_ui
{
enum
{
    design_width = 640,
    design_height = 480,
    screen_width = 480,
    screen_height = 272
};

// Layout uses the full screen. Glyphs and icon widths use the vertical scale
// so that their pixels keep the proportions authored on the 640x480 canvas.
const float uniform_scale_x =
    (float)screen_height * design_width / (screen_width * design_height);

inline void fit_sprite_width(float& x, float& width)
{
    const float fitted_width = width * uniform_scale_x;
    x += (width - fitted_width) * 0.5f;
    width = fitted_width;
}

void projection_window(float& x, float& y);
bool pause_shows_inventory();
}
