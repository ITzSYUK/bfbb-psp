"""Tests for T8->T4 palette compaction, swizzled T4 mipmaps, and in-VRAM mipmap chains."""

from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import ps2_texture as pt


class TestCompactT4Mips(unittest.TestCase):
    def _make_decoded_t8(
        self, name: str, w: int, h: int, clut_rgb: list[tuple[int, int, int, int]], pixels: bytes
    ) -> dict:
        clut = bytearray(256 * 4)
        for i in range(256):
            r, g, b, a = clut_rgb[i] if i < len(clut_rgb) else (0, 0, 0, 255)
            struct.pack_into("<4B", clut, i * 4, r, g, b, a)
        has_alpha = any(clut[i * 4 + 3] < 255 for i in range(256))
        return {
            "name": name,
            "mask": "",
            "width": w,
            "height": h,
            "depth": 8,
            "raster_format": 0,
            "filter_addressing": 0x1102,
            "rw_version": pt.RW_DEFAULT_VERSION,
            "clut": bytes(clut),
            "linear": pixels,
            "has_alpha": has_alpha,
        }

    def test_lossless_and_low_rmse_t8_to_t4_with_mips(self) -> None:
        # 128x128 gradient with 32 smooth shades -> low RMSE -> compacts to T4 with 3 swizzled mip levels
        clut_rgb = [(i * 4, 80 + i * 2, 40 + i, 255) for i in range(32)]
        px = bytes((x // 4) % 32 for _y in range(128) for x in range(128))
        dec = self._make_decoded_t8("sand_rock_wall", 128, 128, clut_rgb, px)

        out1 = pt.encode_psp_rwtx(dec, offline_mips=True, compact_t4=True)
        out2 = pt.encode_psp_rwtx(dec, offline_mips=True, compact_t4=True)
        self.assertEqual(out1, out2)  # strict determinism
        meta = pt.inspect_psp_rwtx(out1)
        self.assertEqual(meta["gu_psm"], pt.GU_PSM_T4)
        self.assertEqual(meta["clut_count"], 16)
        self.assertTrue(meta["swizzled"])
        self.assertEqual(meta["mip_count"], 3)
        # 128x128/2 (8192) + 64x64/2 (2048) + 32x32/2 (512) = 10752 bytes
        self.assertEqual(meta["pixel_bytes"], 10752)

    def test_high_variance_and_alpha_and_ui_stay_t8(self) -> None:
        # 256 wildly different colors -> RMSE >> 7 -> must stay T8
        clut_rgb = [((i * 73) & 255, (i * 151) & 255, (i * 211) & 255, 255) for i in range(256)]
        px = bytes(i & 255 for i in range(128 * 128))
        dec_noisy = self._make_decoded_t8("rainbow_noisy", 128, 128, clut_rgb, px)
        meta_noisy = pt.inspect_psp_rwtx(pt.encode_psp_rwtx(dec_noisy, offline_mips=True, compact_t4=True))
        self.assertEqual(meta_noisy["gu_psm"], pt.GU_PSM_T8)

        # Alpha texture -> must stay T8
        clut_alpha = [(i * 4, i * 4, i * 4, 128 if i == 0 else 255) for i in range(16)]
        px_small = bytes(i & 15 for i in range(64 * 64))
        dec_alpha = self._make_decoded_t8("foliage_leaf", 64, 64, clut_alpha, px_small)
        meta_alpha = pt.inspect_psp_rwtx(pt.encode_psp_rwtx(dec_alpha, offline_mips=True, compact_t4=True))
        self.assertEqual(meta_alpha["gu_psm"], pt.GU_PSM_T8)

        # UI/font excluded texture -> must stay T8
        clut_ui = [(i * 16, i * 16, i * 16, 255) for i in range(16)]
        dec_ui = self._make_decoded_t8("ui_hud_meter", 64, 64, clut_ui, px_small)
        meta_ui = pt.inspect_psp_rwtx(pt.encode_psp_rwtx(dec_ui, offline_mips=True, compact_t4=True))
        self.assertEqual(meta_ui["gu_psm"], pt.GU_PSM_T8)

    def test_cpp_t4_mipmap_chain_and_vram_bytes_asan(self) -> None:
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ unavailable")
        cpp_src = r"""
#include <assert.h>
#include "psp_mipmaps.h"
int main() {
    // T4 swizzled mip chain sizes (32x8 px min block)
    assert(psp_t4_mip_chain_bytes(128, 128, 3) == 8192u + 2048u + 512u);
    assert(psp_t4_mip_chain_bytes(64, 64, 2) == 2048u + 512u);
    assert(psp_t4_mip_chain_bytes(64, 64, 3) == 0u); // 16x16 < 32x8
    assert(psp_t4_mip_chain_bytes(32, 32, 2) == 0u);
    assert(psp_t4_mip_chain_bytes(128, 64, 3) == 4096u + 1024u + 256u);

    // Level-0 bytes for T4 and T8 (used when mipmap-mode=off or fallback)
    assert(psp_mipmap_level0_bytes(128, 128, 3, 4u, 10752u) == 8192u);
    assert(psp_mipmap_level0_bytes(128, 128, 3, 5u, 21504u) == 16384u);

    // Full chain bytes when max_mip > 0 vs level-0 when max_mip == 0
    assert(psp_mipmap_vram_chain_bytes(128, 128, 3, 2, 4u, 10752u) == 10752u);
    assert(psp_mipmap_vram_chain_bytes(128, 128, 3, 0, 4u, 10752u) == 8192u);
    assert(psp_mipmap_vram_chain_bytes(128, 128, 3, 2, 5u, 21504u) == 21504u);
    assert(psp_mipmap_vram_chain_bytes(128, 128, 3, 0, 5u, 21504u) == 16384u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "t4_mip.cpp"
            exe = Path(td) / "t4_mip"
            src.write_text(cpp_src, encoding="utf-8")
            res = subprocess.run(
                [compiler, "-std=c++11", "-O2", "-Wall", "-Wextra", "-fsanitize=address,undefined",
                 f"-I{ROOT / 'src' / 'port' / 'include'}", str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
