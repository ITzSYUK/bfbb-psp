#ifndef PSP_WOOD_MIPS_H
#define PSP_WOOD_MIPS_H

#include <stdint.h>
#include <string.h>

enum { PSP_WOOD_SIZE = 128, PSP_WOOD_MIP_COUNT = 3,
       PSP_WOOD_MIP_BYTES = 64 * 64 + 32 * 32 };

inline bool psp_wood_mip_texture(const char* name)
{
    return strncmp(name, "wood top_gl_pier", 32) == 0 ||
           strncmp(name, "surface_wood_light_ver2", 32) == 0 ||
           strncmp(name, "wood_board_Nails_singleV3", 32) == 0 ||
           strncmp(name, "wood_board_with_Nails_single.RW", 32) == 0;
}

inline unsigned psp_swizzled_t8_offset(unsigned width, unsigned x, unsigned y)
{
    return (y & ~7u) * width + (x & ~15u) * 8u + (y & 7u) * 16u + (x & 15u);
}

// These PS2 wood textures use GS alpha 127 and 128, converted to 253/255.
// Only normalize a texture if every sampled entry is effectively opaque.
inline bool psp_make_wood_palette_opaque(uint8_t* palette, const uint8_t* pixels)
{
    for (unsigned i = 0; i < PSP_WOOD_SIZE * PSP_WOOD_SIZE; ++i)
        if (palette[4u * pixels[i] + 3u] < 253u) return false;
    for (unsigned i = 0; i < 256; ++i)
        if (palette[4u * i + 3u] >= 253u) palette[4u * i + 3u] = 255u;
    return true;
}

// All levels share the original CLUT. Each 2x2 footprint is averaged in RGB,
// then mapped to the nearest opaque palette color. Level zero is untouched.
inline void psp_build_wood_mips(uint8_t* pixels, const uint8_t* palette)
{
    for (unsigned source_width = PSP_WOOD_SIZE; source_width > 32; source_width >>= 1)
    {
        const unsigned width = source_width >> 1;
        uint8_t* next = pixels + source_width * source_width;
        for (unsigned y = 0; y < width; ++y)
        {
            for (unsigned x = 0; x < width; ++x)
            {
                const unsigned offset = psp_swizzled_t8_offset(source_width, 2 * x, 2 * y);
                const uint8_t* a = palette + 4 * pixels[offset];
                const uint8_t* b = palette + 4 * pixels[offset + 1];
                const uint8_t* c = palette + 4 * pixels[offset + 16];
                const uint8_t* d = palette + 4 * pixels[offset + 17];
                const int red   = (a[0] + b[0] + c[0] + d[0] + 2) >> 2;
                const int green = (a[1] + b[1] + c[1] + d[1] + 2) >> 2;
                const int blue  = (a[2] + b[2] + c[2] + d[2] + 2) >> 2;
                unsigned best = pixels[offset];
                int error = 3 * 256 * 256;
                for (unsigned i = 0; i < 256; ++i)
                {
                    const uint8_t* entry = palette + 4 * i;
                    if (entry[3] != 255) continue;
                    const int dr = red - entry[0], dg = green - entry[1], db = blue - entry[2];
                    const int distance = dr*dr + dg*dg + db*db;
                    if (distance < error) { error = distance; best = i; }
                    if (!distance) break;
                }
                next[psp_swizzled_t8_offset(width, x, y)] = (uint8_t)best;
            }
        }
        pixels = next;
    }
}

#endif
