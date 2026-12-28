"""Verify that the generated T8 chain smooths subpixel seams without touching level zero."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class WoodMipTests(unittest.TestCase):
    def test_swizzled_chain_retains_base_pixels_and_opaque_palette(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable")
        code = r'''
#include "psp_wood_mips.h"
#include <assert.h>
#include <string.h>

int main()
{
    uint8_t palette[1024] = {};
    for (unsigned i = 0; i < 256; ++i)
    {
        palette[4*i] = palette[4*i+1] = palette[4*i+2] = i;
        palette[4*i+3] = 255;
    }
    palette[4*128+3] = 0; // A transparent exact match must be skipped.
    palette[4*255+3] = 253;
    uint8_t image[128*128 + PSP_WOOD_MIP_BYTES];
    uint8_t ordered[128*128] = {};
    assert(psp_wood_mip_texture("wood top_gl_pier"));
    assert(!psp_wood_mip_texture("jf_sky_flowers"));
    for (unsigned y = 0; y < 128; ++y)
        for (unsigned x = 0; x < 128; ++x)
            ordered[psp_swizzled_t8_offset(128, x, y)] = ((x + y) & 1u) ? 255 : 0;
    memcpy(image, ordered, sizeof(ordered));
    image[0] = 128;
    assert(!psp_make_wood_palette_opaque(palette, image));
    assert(palette[4*255+3] == 253);
    image[0] = ordered[0];
    assert(psp_make_wood_palette_opaque(palette, image));
    assert(palette[4*255+3] == 255 && palette[4*128+3] == 0);
    psp_build_wood_mips(image, palette);
    assert(memcmp(image, ordered, sizeof(ordered)) == 0);
    for (unsigned i = sizeof(ordered); i < sizeof(image); ++i) assert(image[i] == 127);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wood_mips"
            subprocess.run(
                ["g++", "-std=c++98", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                 "-I", ROOT / "src/port/include", "-x", "c++", "-", "-o", exe],
                input=code, text=True, check=True,
            )
            subprocess.run([exe], check=True)
