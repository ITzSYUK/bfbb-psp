"""ASan/UBSan tests for general opaque swizzled T8 3D mipmap generation (psp_mipmaps.h)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MipmapTests(unittest.TestCase):
    def test_t8_mip_plan_filter_and_swizzle_builder_under_sanitizers(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        code = r'''
#include "psp_mipmaps.h"
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static float psp_slope_lod(float z_meters, int max_mip) {
    float level = 1.0f + log2f(PSP_MIP_TEX_SLOPE) + log2f(z_meters) + PSP_MIP_SLOPE_BIAS;
    if (level < 0.0f) return 0.0f;
    if (level > (float)max_mip) return (float)max_mip;
    return level;
}

static void test_slope_lod_curve() {
    // Near/mid foreground (0..11.3m around SpongeBob & signs like Goo Lagoon / Hot Sauce) stays 100% sharp mip 0.
    assert(psp_slope_lod(2.0f, 2) == 0.0f);
    assert(psp_slope_lod(8.0f, 2) == 0.0f);
    assert(psp_slope_lod(11.0f, 2) == 0.0f);
    // Mid-distance smoothly blends mip 0 -> mip 1 (~11.31m .. 22.63m).
    assert(fabsf(psp_slope_lod(16.0f, 2) - 0.5f) < 0.02f);
    assert(fabsf(psp_slope_lod(22.627f, 2) - 1.0f) < 0.02f);
    // Far distance smoothly blends mip 1 -> mip 2 (~22.63m .. 45.25m).
    assert(fabsf(psp_slope_lod(32.0f, 2) - 1.5f) < 0.02f);
    assert(fabsf(psp_slope_lod(45.255f, 2) - 2.0f) < 0.02f);
    assert(psp_slope_lod(80.0f, 2) == 2.0f);
}

static void test_exclusions() {
    assert(psp_mipmap_excluded_name("font_main"));
    assert(psp_mipmap_excluded_name("HUD_health"));
    assert(psp_mipmap_excluded_name("UI_Button_A"));
    assert(psp_mipmap_excluded_name("sky_dome_day"));
    assert(psp_mipmap_excluded_name("shadow_blob"));
    assert(psp_mipmap_excluded_name("shadow_default"));
    assert(psp_mipmap_excluded_name("FX_sparkle"));
    assert(psp_mipmap_excluded_name("bubble_pop"));
    assert(psp_mipmap_excluded_name("MNU3_logo"));
    assert(psp_mipmap_excluded_name("Particle_cloud"));
    assert(psp_mipmap_excluded_name("Particle_cloud_b2"));
    assert(psp_mipmap_excluded_name("ground_day_edgetrans"));
    assert(psp_mipmap_excluded_name("sand_wet_edgetrans"));

    // 3D world, sign and character textures must NOT be excluded
    assert(!psp_mipmap_excluded_name("wood top_gl_pier"));
    assert(!psp_mipmap_excluded_name("surface_sand_wet"));
    assert(!psp_mipmap_excluded_name("grass_jf01"));
    assert(!psp_mipmap_excluded_name("rock_cliff_01"));
    assert(!psp_mipmap_excluded_name("spongebob_body"));
    assert(!psp_mipmap_excluded_name("road_hb01"));
    assert(!psp_mipmap_excluded_name("sm_shady_sign"));
    assert(!psp_mipmap_excluded_name("sign_shadyshoals"));
    assert(!psp_mipmap_excluded_name("Tv_shadshoals"));
    assert(!psp_mipmap_excluded_name("sign_jellyfish"));
    assert(!psp_mipmap_excluded_name("turn_arrow"));
}

static void test_plans() {
    uint32_t mips = 0, extra = 0;

    // 128x128 -> 3 levels (128x128 + 64x64 + 32x32)
    assert(psp_t8_mip_plan(128, 128, mips, extra));
    assert(mips == 3 && extra == 64 * 64 + 32 * 32);
    assert(psp_t8_mip_chain_bytes(128, 128, 3) == 128 * 128 + extra);

    // 256x128 -> 3 levels (256x128 + 128x64 + 64x32)
    assert(psp_t8_mip_plan(256, 128, mips, extra));
    assert(mips == 3 && extra == 128 * 64 + 64 * 32);

    // 64x64 -> 3 levels (64x64 + 32x32 + 16x16)
    assert(psp_t8_mip_plan(64, 64, mips, extra));
    assert(mips == 3 && extra == 32 * 32 + 16 * 16);

    // 64x32 -> 3 levels (64x32 + 32x16 + 16x8)
    assert(psp_t8_mip_plan(64, 32, mips, extra));
    assert(mips == 3 && extra == 32 * 16 + 16 * 8);

    // 32x64 -> 2 levels (32x64 + 16x32; next would be 8x16 < 16 width!)
    assert(psp_t8_mip_plan(32, 64, mips, extra));
    assert(mips == 2 && extra == 16 * 32);
    assert(psp_t8_mip_chain_bytes(32, 64, 2) == 32 * 64 + 16 * 32);
    assert(psp_t8_mip_chain_bytes(32, 64, 3) == 0);

    // Too small or non-pow2 -> rejected
    assert(!psp_t8_mip_plan(32, 32, mips, extra));
    assert(!psp_t8_mip_plan(16, 64, mips, extra));
    assert(!psp_t8_mip_plan(96, 96, mips, extra));
    assert(!psp_t8_mip_plan(0, 128, mips, extra));
}

static void test_builder_and_cache() {
    static PspMipColorCache cache;
    memset(&cache, 0, sizeof(cache));
    // Force epoch wraparound edge case on second texture
    cache.cur_epoch = 65534u;

    uint8_t palette[256 * 4];
    memset(palette, 0, sizeof(palette));
    // Palette entry 0: transparent black (must be ignored by opaque mip builder)
    palette[0] = 0; palette[1] = 0; palette[2] = 0; palette[3] = 0;
    // Entry 1: opaque red (200, 40, 40)
    palette[4] = 200; palette[5] = 40; palette[6] = 40; palette[7] = 255;
    // Entry 2: opaque blue (40, 40, 200)
    palette[8] = 40; palette[9] = 40; palette[10] = 200; palette[11] = 255;
    // Entry 3: opaque midpoint purple (120, 40, 120)
    palette[12] = 120; palette[13] = 40; palette[14] = 120; palette[15] = 255;
    // Entry 4: opaque green (30, 180, 30)
    palette[16] = 30; palette[17] = 180; palette[18] = 30; palette[19] = 255;

    // Test rectangular 64x32 texture: top half checkerboard (1,2 -> avg 3), bottom half solid 4
    uint32_t mips = 0, extra = 0;
    assert(psp_t8_mip_plan(64, 32, mips, extra));
    uint8_t* buf = (uint8_t*)calloc(1, 64 * 32 + extra);
    assert(buf != NULL);

    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            uint8_t v = (y < 16) ? (uint8_t)(((x ^ y) & 1u) ? 2u : 1u) : 4u;
            buf[psp_swizzled_t8_offset(64, x, y)] = v;
        }
    }

    psp_build_t8_swizzled_mips(buf, 64, 32, mips, palette, &cache);

    // Level 1: 32x16
    const uint8_t* mip1 = buf + 64 * 32;
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            uint8_t got = mip1[psp_swizzled_t8_offset(32, x, y)];
            assert(got == (y < 8 ? 3u : 4u));
        }
    }

    // Level 2: 16x8
    const uint8_t* mip2 = mip1 + 32 * 16;
    for (uint32_t y = 0; y < 8; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            uint8_t got = mip2[psp_swizzled_t8_offset(16, x, y)];
            assert(got == (y < 4 ? 3u : 4u));
        }
    }

    // Trigger epoch wraparound (65535 -> 0 -> reset to 1) with different palette
    palette[12] = 0; palette[13] = 0; palette[14] = 0; palette[15] = 0; // disable entry 3
    palette[20] = 120; palette[21] = 40; palette[22] = 120; palette[23] = 255; // entry 5
    psp_build_t8_swizzled_mips(buf, 64, 32, mips, palette, &cache);
    assert(cache.cur_epoch == 1u);
    assert(mip1[psp_swizzled_t8_offset(32, 0, 0)] == 5u);
    assert(mip2[psp_swizzled_t8_offset(16, 0, 0)] == 5u);
    assert(mip2[psp_swizzled_t8_offset(16, 0, 5)] == 4u);

    free(buf);
}

static void test_alpha_premultiplied_builder_and_cache() {
    static PspMipColorCache cache;
    memset(&cache, 0, sizeof(cache));
    cache.cur_epoch = 65534u;

    // 1. Cutout sign test: bright red text next to transparent black (0,0,0,0).
    // Premultiplied RGB averaging must NEVER darken red toward dark red (100,10,10,128).
    uint8_t pal_cutout[256 * 4];
    memset(pal_cutout, 0, sizeof(pal_cutout));
    // Entry 0: transparent black (0,0,0,0)
    // Entry 1: opaque bright red (240,20,20,255)
    pal_cutout[4] = 240; pal_cutout[5] = 20; pal_cutout[6] = 20; pal_cutout[7] = 255;
    // Entry 2: darkened halo trap (120,10,10,128) -- must NOT be picked!
    pal_cutout[8] = 120; pal_cutout[9] = 10; pal_cutout[10] = 10; pal_cutout[11] = 128;
    // Entry 3: clean half-alpha bright red (240,20,20,128) -- MUST be picked!
    pal_cutout[12] = 240; pal_cutout[13] = 20; pal_cutout[14] = 20; pal_cutout[15] = 128;
    // Entry 4: opaque dark trap (120,10,10,255) -- must NOT be picked!
    pal_cutout[16] = 120; pal_cutout[17] = 10; pal_cutout[18] = 10; pal_cutout[19] = 255;

    uint32_t mips = 0, extra = 0;
    assert(psp_t8_mip_plan(64, 32, mips, extra));
    uint8_t* buf = (uint8_t*)calloc(1, 64 * 32 + extra);
    assert(buf != NULL);

    // Top half: 50/50 checkerboard of entry 1 (opaque red) and entry 0 (transparent black).
    // Bottom-left: all transparent black (entry 0). Bottom-right: all opaque red (entry 1).
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            uint8_t v = (y < 16) ? (uint8_t)(((x ^ y) & 1u) ? 1u : 0u)
                                 : (uint8_t)(x < 32 ? 0u : 1u);
            buf[psp_swizzled_t8_offset(64, x, y)] = v;
        }
    }
    psp_build_t8_swizzled_alpha_mips(buf, 64, 32, mips, pal_cutout, &cache);

    const uint8_t* mip1 = buf + 64 * 32;
    const uint8_t* mip2 = mip1 + 32 * 16;
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            uint8_t got = mip1[psp_swizzled_t8_offset(32, x, y)];
            if (y < 8) {
                // Clean premultiplied bright red at half alpha, NOT darkened entry 2!
                assert(got == 3u);
            } else if (x < 16) {
                assert(got == 0u);
            } else {
                assert(got == 1u);
            }
        }
    }
    // Level 2 preserves clean bright red half-alpha in top half, transparent/opaque in bottom
    assert(mip2[psp_swizzled_t8_offset(16, 0, 0)] == 3u);
    assert(mip2[psp_swizzled_t8_offset(16, 0, 5)] == 0u);
    assert(mip2[psp_swizzled_t8_offset(16, 10, 5)] == 1u);

    // 2. Binary cutout palette (ONLY a=0 and a=255): 2/4 opaque preserves coverage (picks a=255),
    //    1/4 opaque becomes transparent (picks a=0), and epoch wraps 65535 -> 1 cleanly.
    uint8_t pal_bin[256 * 4];
    memset(pal_bin, 0, sizeof(pal_bin));
    pal_bin[4] = 220; pal_bin[5] = 220; pal_bin[6] = 40; pal_bin[7] = 255; // opaque yellow
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            uint8_t v = 0u;
            if (y < 16) {
                // 2 of 4 opaque per 2x2 block
                v = ((x ^ y) & 1u) ? 1u : 0u;
            } else {
                // 1 of 4 opaque per 2x2 block
                v = (((x & 1u) == 0u) && ((y & 1u) == 0u)) ? 1u : 0u;
            }
            buf[psp_swizzled_t8_offset(64, x, y)] = v;
        }
    }
    psp_build_t8_swizzled_alpha_mips(buf, 64, 32, mips, pal_bin, &cache);
    assert(cache.cur_epoch == 1u);
    assert(mip1[psp_swizzled_t8_offset(32, 0, 0)] == 1u);  // 2/4 opaque -> coverage preserved
    assert(mip1[psp_swizzled_t8_offset(32, 0, 8)] == 0u);  // 1/4 opaque -> transparent

    // 3. No-cache exact path matches clean half-alpha bright red as well.
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            buf[psp_swizzled_t8_offset(64, x, y)] = ((x ^ y) & 1u) ? 1u : 0u;
        }
    }
    psp_build_t8_swizzled_alpha_mips(buf, 64, 32, mips, pal_cutout, NULL);
    assert(mip1[psp_swizzled_t8_offset(32, 0, 0)] == 3u);
    assert(mip2[psp_swizzled_t8_offset(16, 0, 0)] == 3u);

    free(buf);
}

static void test_mipmap_mode_marker() {
    // Default / empty / invalid strings fall back to trilinear.
    assert(psp_parse_mipmap_mode(NULL) == PSP_MIP_TRILINEAR);
    assert(psp_parse_mipmap_mode("") == PSP_MIP_TRILINEAR);
    assert(psp_parse_mipmap_mode("   \r\n ") == PSP_MIP_TRILINEAR);
    assert(psp_parse_mipmap_mode("trilinear\n") == PSP_MIP_TRILINEAR);
    assert(psp_parse_mipmap_mode("  TRILINEAR \r\n") == PSP_MIP_TRILINEAR);
    assert(psp_parse_mipmap_mode("bilinear extra") == PSP_MIP_TRILINEAR);
    assert(psp_parse_mipmap_mode("unknown") == PSP_MIP_TRILINEAR);

    assert(psp_parse_mipmap_mode("bilinear") == PSP_MIP_BILINEAR);
    assert(psp_parse_mipmap_mode("  BiLiNeAr \r\n") == PSP_MIP_BILINEAR);
    assert(psp_parse_mipmap_mode("\tOFF\n") == PSP_MIP_OFF);
    assert(psp_parse_mipmap_mode("off") == PSP_MIP_OFF);

    assert(strcmp(psp_mipmap_mode_name(PSP_MIP_TRILINEAR), "trilinear") == 0);
    assert(strcmp(psp_mipmap_mode_name(PSP_MIP_BILINEAR), "bilinear") == 0);
    assert(strcmp(psp_mipmap_mode_name(PSP_MIP_OFF), "off") == 0);
    assert(strcmp(psp_mipmap_mode_name(99), "trilinear") == 0);

    assert(psp_mipmap_effective_max_mip(PSP_MIP_TRILINEAR, 3u) == 2);
    assert(psp_mipmap_effective_max_mip(PSP_MIP_BILINEAR, 3u) == 2);
    assert(psp_mipmap_effective_max_mip(PSP_MIP_OFF, 3u) == 0);
    assert(psp_mipmap_effective_max_mip(PSP_MIP_TRILINEAR, 1u) == 0);
    assert(psp_mipmap_effective_max_mip(PSP_MIP_TRILINEAR, 5u) == 0);

    assert(psp_mipmap_min_filter(PSP_MIP_TRILINEAR, 2, 1, 5, 7) == 7);
    assert(psp_mipmap_min_filter(PSP_MIP_BILINEAR, 2, 1, 5, 7) == 5);
    assert(psp_mipmap_min_filter(PSP_MIP_OFF, 2, 1, 5, 7) == 1);
    assert(psp_mipmap_min_filter(PSP_MIP_TRILINEAR, 0, 1, 5, 7) == 1);
    assert(psp_mipmap_min_filter(PSP_MIP_BILINEAR, 0, 1, 5, 7) == 1);

    // Offline-mipped T8 textures still upload only level 0 (width * height) to VRAM even if mipmaps are off.
    assert(psp_mipmap_vram_bytes(128u, 128u, 3u, true, 128u * 128u + 5120u) == 128u * 128u);
    assert(psp_mipmap_vram_bytes(128u, 128u, 1u, true, 128u * 128u) == 128u * 128u);
    assert(psp_mipmap_vram_bytes(128u, 128u, 3u, false, 128u * 64u) == 128u * 64u);
}

int main() {
    test_slope_lod_curve();
    test_exclusions();
    test_plans();
    test_builder_and_cache();
    test_alpha_premultiplied_builder_and_cache();
    test_mipmap_mode_marker();
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_mipmaps.cpp"
            exe = Path(tmp) / "test_mipmaps"
            src.write_text(code, encoding="utf-8")
            cmd = [
                "g++", "-std=c++98", "-Wall", "-Wextra", "-Werror",
                "-O2", "-fsanitize=address,undefined",
                f"-I{ROOT / 'src/port/include'}",
                str(src), "-o", str(exe),
            ]
            subprocess.run(cmd, check=True)
            subprocess.run([str(exe)], check=True)

    def test_rw_stream_invokes_alpha_mip_builder(self):
        rw_stream = (ROOT / "src/port/rw/rw_stream.cpp").read_text(encoding="utf-8")
        self.assertIn("psp_build_t8_swizzled_alpha_mips(", rw_stream)
        self.assertNotIn("if (gen_mips && !rw->has_alpha)", rw_stream)


if __name__ == "__main__":
    unittest.main()
