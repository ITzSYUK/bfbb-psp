"""Unit tests for the Russian localization pack (RLOC v1) and runtime header parser."""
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

import build_ru_loc  # noqa: E402


HOST_TEST_CPP = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "psp_localization.h"

int main(int argc, char** argv)
{
    assert(argc == 2);
    FILE* f = fopen(argv[1], "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    assert(sz > 36);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf((size_t)sz);
    assert(fread(buf.data(), 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    PspLocBundle b;
    assert(b.parse(buf.data(), buf.size()));
    assert(b.text_count == 4u);
    assert(b.en_text_count == 2u);
    assert(b.font_count == 2u);

    uint32_t out_sz = 0;
    // Global entry (scene_id == 0) matches any scene
    const void* t1 = b.find_text(0x4D4E5533u /* 'MNU3' */, 0x0044A0A8u, &out_sz);
    assert(t1 != NULL);
    uint32_t len1 = 0;
    memcpy(&len1, t1, 4);
    assert(len1 == 3u);
    assert(out_sz == 8u);
    const char* s1 = (const char*)t1 + 4;
    // "Нет" in CP1251: 0xCD 0xE5 0xF2
    assert((uint8_t)s1[0] == 0xCDu && (uint8_t)s1[1] == 0xE5u && (uint8_t)s1[2] == 0xF2u && s1[3] == 0);

    // Same asset_id in different scenes (GL01 vs DB02) must return distinct scene-specific strings!
    const void* t_gl01 = b.find_text(0x474C3031u /* 'GL01' */, 0xC13B55DCu, &out_sz);
    const void* t_db02 = b.find_text(0x44423032u /* 'DB02' */, 0xC13B55DCu, &out_sz);
    const void* t_hb02 = b.find_text(0x48423032u /* 'HB02' */, 0xC13B55DCu, &out_sz);
    assert(t_gl01 != NULL && t_db02 != NULL && t_hb02 == NULL);
    assert(strcmp((const char*)t_gl01 + 4, "{sound:LLGL015}GL01") == 0);
    assert(strcmp((const char*)t_db02 + 4, "{sound:LLDB006_c}DB02") == 0);

    const void* t2 = b.find_text(0x48423032u, 0x12345678u, &out_sz);
    assert(t2 != NULL);
    assert(b.find_text(0x48423032u, 0x99999999u, &out_sz) == NULL);

    // Verify EN PSP overrides (PS2 -> PSP / Memory Stick)
    const void* e1 = b.find_en_text(0x4D4E5533u, 0x7A338125u, &out_sz);
    assert(e1 != NULL);
    assert(strcmp((const char*)e1 + 4, "Memory Stick") == 0);
    const void* e2 = b.find_en_text(0x4D4E5533u, 0x93A6C17Fu, &out_sz);
    assert(e2 != NULL);
    assert(strcmp((const char*)e2 + 4, "PSP") == 0);
    assert(b.find_en_text(0x4D4E5533u, 0x0044A0A8u, &out_sz) == NULL);

    const uint8_t* clut = NULL;
    const uint8_t* pix = NULL;
    const PspLocFontEntry* f1 = b.find_font(PSP_LOC_FONT1_SB_TEX_ID, &clut, &pix);
    assert(f1 != NULL && f1->width == 256 && f1->height == 256 && f1->depth == 4 && clut != NULL && pix != NULL);
    const PspLocFontEntry* fsb = b.find_font(PSP_LOC_FONT_SB_TEX_ID, &clut, &pix);
    assert(fsb != NULL && fsb->width == 256 && fsb->height == 512 && fsb->depth == 4 && clut != NULL && pix != NULL);

    // Corrupting a byte must fail CRC32 validation.
    buf[buf.size() - 1] ^= 0x01u;
    PspLocBundle bad;
    assert(!bad.parse(buf.data(), buf.size()));

    uint8_t extra1[64], extra2[96];
    assert(psp_loc_font1_extra_charset(extra1, sizeof(extra1)) == 37u);
    assert(psp_loc_font_sb_extra_charset(extra2, sizeof(extra2)) == 70u);

    puts("psp_localization host test OK");
    return 0;
}
'''


class LocalizationTests(unittest.TestCase):
    def test_vitco_decode_and_tag_restore(self) -> None:
        raw = b"{RED=0}{BLUE=0}{GREEN=0.2}C\xe8AH\xf4\xfcO\xfc: {RESET:COLOR}"
        dec = build_ru_loc.decode_vitco_raw(raw)
        self.assertEqual(dec, "{RED=0}{BLUE=0}{GREEN=0.2}СПАНЧБОБ: {RESET:COLOR}")
        en = "{red=0}{blue=0}{green=0.2}SpongeBob: {reset:color}"
        restored = build_ru_loc.restore_tag_casing(en, dec)
        norm = build_ru_loc.normalize_sentence_case(restored, en)
        self.assertEqual(norm, "{red=0}{blue=0}{green=0.2}СпанчБоб: {reset:color}")

    def test_pack_and_cpp_parser_roundtrip(self) -> None:
        entries = [
            {"id": "0044A0A8", "scene": "", "en": "No", "ru": "Нет"},
            {"id": "12345678", "scene": "", "en": "Hello", "ru": "{i:keyword}Привет, СпанчБоб!{reset:c}"},
            {"id": "C13B55DC", "scene": "GL01", "en": "{sound:LLGL015}Thanks", "ru": "{sound:LLGL015}GL01"},
            {"id": "C13B55DC", "scene": "DB02", "en": "{sound:LLDB006_c}Gym", "ru": "{sound:LLDB006_c}DB02"},
        ]
        fonts = [
            {
                "name": "font_sb",
                "tex_id": build_ru_loc.FONT_SB_TEX_ID,
                "width": 256,
                "height": 512,
                "depth": 4,
                "flags": 1,
                "clut": bytes(64),
                "pixels": bytes(256 * 512 // 2),
            },
            {
                "name": "font1_sb",
                "tex_id": build_ru_loc.FONT1_SB_TEX_ID,
                "width": 256,
                "height": 256,
                "depth": 4,
                "flags": 1,
                "clut": bytes(64),
                "pixels": bytes(256 * 256 // 2),
            },
        ]
        en_overrides = {
            "7A338125": "Memory Stick",
            "93A6C17F": "PSP",
        }
        blob = build_ru_loc.pack_rloc(entries, fonts, en_overrides=en_overrides)
        magic, ver, tc, _to, ec = struct.unpack_from("<4sIIII", blob, 0)
        self.assertEqual(magic, b"RLOC")
        self.assertEqual(ver, 3)
        self.assertEqual(tc, 4)
        self.assertEqual(ec, 2)

        gxx = shutil.which("g++")
        if not gxx:
            self.skipTest("host g++ not available")
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            bin_path = tdp / "test_ru.bin"
            bin_path.write_bytes(blob)
            cpp_path = tdp / "test_loc.cpp"
            cpp_path.write_text(HOST_TEST_CPP, encoding="utf-8")
            exe_path = tdp / "test_loc"
            subprocess.check_call(
                [gxx, "-std=c++11", "-Wall", "-Wextra", "-I", str(ROOT / "src" / "port" / "include"), str(cpp_path), "-o", str(exe_path)]
            )
            out = subprocess.check_output([str(exe_path), str(bin_path)], text=True)
            self.assertIn("psp_localization host test OK", out)


if __name__ == "__main__":
    unittest.main()
