"""Unit tests for the unified PS2 -> PSP HIP/HOP converter and decoders."""

from __future__ import annotations

import hashlib
from pathlib import Path
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import convert_hip_psp
import hip
import ps2_geometry
import ps2_iso
import ps2_texture
import rw_stream


class TestPspSwizzleAndTexture(unittest.TestCase):
    def test_psp_swizzle_roundtrip_t8_t4_5650_8888(self) -> None:
        for row_bytes, h in ((16, 8), (32, 16), (64, 64), (128, 32)):
            linear = bytes((i * 37 + 13) & 0xFF for i in range(row_bytes * h))
            swiz, flag = ps2_texture.psp_swizzle_bytes(linear, row_bytes, h)
            self.assertTrue(flag)
            self.assertEqual(len(swiz), len(linear))
            unswiz = ps2_texture.psp_unswizzle_bytes(swiz, row_bytes, h)
            self.assertEqual(unswiz, linear)

    def test_psp_swizzle_too_small_stays_linear(self) -> None:
        linear = bytes(range(64))
        out, flag = ps2_texture.psp_swizzle_bytes(linear, 8, 8)
        self.assertFalse(flag)
        self.assertEqual(out, linear)

    def test_encode_and_inspect_psp_rwtx_all_modes(self) -> None:
        # T8 paletted
        dec_t8 = {
            "name": "wall_test",
            "mask": "",
            "width": 32,
            "height": 16,
            "depth": 8,
            "raster_format": 0xA504,
            "filter_addressing": 0x1101,
            "rw_version": 0x1400FFFF,
            "clut": bytes(256 * 4),
            "linear": bytes((i * 11) & 0xFF for i in range(32 * 16)),
            "has_alpha": False,
        }
        blob_t8 = ps2_texture.encode_psp_rwtx(dec_t8)
        meta_t8 = ps2_texture.inspect_psp_rwtx(blob_t8)
        self.assertEqual(meta_t8["gu_psm"], ps2_texture.GU_PSM_T8)
        self.assertEqual(meta_t8["name"], "wall_test")
        self.assertTrue(meta_t8["swizzled"])
        self.assertEqual(meta_t8["clut_count"], 256)

        # 32-bit opaque -> compact 5650
        dec_opaque = {
            "name": "opaque32",
            "mask": "",
            "width": 16,
            "height": 16,
            "depth": 32,
            "raster_format": 0x0504,
            "filter_addressing": 0x1101,
            "rw_version": 0x1400FFFF,
            "clut": b"",
            "linear": bytes([200, 100, 50, 255] * (16 * 16)),
            "has_alpha": False,
        }
        meta_5650 = ps2_texture.inspect_psp_rwtx(ps2_texture.encode_psp_rwtx(dec_opaque, rgba32_mode="compact"))
        self.assertEqual(meta_5650["gu_psm"], ps2_texture.GU_PSM_5650)
        self.assertTrue(meta_5650["swizzled"])

        # 32-bit sparse alpha -> compact 4444
        dec_alpha = dict(dec_opaque, name="alpha4", linear=bytes([200, 100, 50, 128] * (16 * 16)), has_alpha=True)
        meta_4444 = ps2_texture.inspect_psp_rwtx(ps2_texture.encode_psp_rwtx(dec_alpha, rgba32_mode="compact"))
        self.assertEqual(meta_4444["gu_psm"], ps2_texture.GU_PSM_4444)

        # 32-bit smooth alpha gradient (>16 distinct alphas) -> 8888 fallback
        grad = bytearray()
        for i in range(16 * 16):
            grad.extend((255, 255, 255, i & 0xFF))
        dec_grad = dict(dec_opaque, name="grad", linear=bytes(grad), has_alpha=True)
        meta_8888 = ps2_texture.inspect_psp_rwtx(ps2_texture.encode_psp_rwtx(dec_grad, rgba32_mode="compact"))
        self.assertEqual(meta_8888["gu_psm"], ps2_texture.GU_PSM_8888)

    def test_corrupt_inputs_rejected(self) -> None:
        # Truncated RWTX
        with self.assertRaises(hip.FormatError):
            ps2_texture.decode_ps2_rwtx(b"\x16\x00\x00\x00\x04\x00")
        # Non-PS2 platform tag in RWTX
        bad_rwtx = ps2_texture._rw_chunk(
            0x16,
            ps2_texture._rw_chunk(0x01, struct.pack("<2H", 1, 0))
            + ps2_texture._rw_chunk(
                0x15,
                ps2_texture._rw_chunk(0x01, struct.pack("<2I", 0xDEADBEEF, 0))
                + ps2_texture._rw_chunk(0x02, b"\0\0\0\0")
                + ps2_texture._rw_chunk(0x02, b"\0\0\0\0")
                + ps2_texture._rw_chunk(0x01, b""),
            ),
        )
        with self.assertRaises(hip.FormatError):
            ps2_texture.decode_ps2_rwtx(bad_rwtx)
        # Corrupt HIP magic
        with self.assertRaises(hip.FormatError):
            convert_hip_psp.convert_hip_bytes(b"NOPE0000")
        # Truncated VIF DMA packet
        with self.assertRaises(hip.FormatError):
            ps2_geometry.decode_vif_mesh(struct.pack("<4I", 0x10000010, 0, 0, 0), True)
        # Non-finite vertex in VIF packet
        nan_xyz = struct.pack("<3f", float("nan"), 0.0, 0.0)
        vif = struct.pack("<4I", 0x60000002, 0, 0x00000000, 0x68018000) + nan_xyz + b"\0" * 4 + struct.pack("<4I", 0x15000000, 0, 0, 0)
        with self.assertRaises(hip.FormatError):
            ps2_geometry.decode_vif_mesh(vif, True)


class TestRealPs2ArchiveConversion(unittest.TestCase):
    @unittest.skipUnless(convert_hip_psp.DEFAULT_PS2_ISO.is_file(), "PS2 SLUS-20680 ISO not present locally")
    def test_convert_font_boot_hb02_deterministic_and_valid(self) -> None:
        iso = convert_hip_psp.DEFAULT_PS2_ISO
        index = ps2_iso.read_iso_index(iso)
        for rel in ("FONT.HIP", "BOOT.HIP", "HB/HB02.HIP", "HB/HB02.HOP", "SP/SPSB.HOP"):
            raw = ps2_iso.read_iso_file(iso, index, rel)
            out1, stats1 = convert_hip_psp.convert_hip_bytes(raw)
            inv = hip.inspect_data(out1)
            self.assertEqual(inv["asset_count"], stats1["asset_count"])
            self.assertEqual(inv["layer_count"], stats1["layer_count"])

            # Verify determinism on FONT.HIP and HB/HB02.HIP (fast)
            if rel in ("FONT.HIP", "HB/HB02.HIP"):
                out2, stats2 = convert_hip_psp.convert_hip_bytes(raw)
                self.assertEqual(out1, out2)
                self.assertEqual(stats1["sha256"], stats2["sha256"])

            # Verify every converted RWTX has valid PSP\0 header and every MODL/JSP clump has PSP1 GU data
            for a in inv["assets"]:
                blob = out1[a["offset"] : a["offset"] + a["size"]]
                if a["type"] == "RWTX" and blob:
                    meta = ps2_texture.inspect_psp_rwtx(blob)
                    self.assertLessEqual(meta["width"], 512)
                    self.assertLessEqual(meta["height"], 512)
                elif a["type"] in ("MODL", "JSP ") and blob:
                    secs = list(rw_stream.sections(blob))
                    if secs[0].kind == 0x10:
                        parts = rw_stream.children(blob, secs[0])
                        gl = rw_stream.children(blob, rw_stream.single(parts, 0x1A))
                        for g in [p for p in gl if p.kind == 0x0F]:
                            gp = rw_stream.children(blob, g)
                            flags = struct.unpack_from("<I", blob, rw_stream.single(gp, 1).start)[0]
                            self.assertEqual(flags & 0x01000000, 0, f"{rel} {a.get('debug_name')} still has NATIVE flag")
                            ext = rw_stream.children(blob, rw_stream.single(gp, 3))
                            psp_gu = rw_stream.single(ext, ps2_geometry.PSP_GU_GEOM_CHUNK)
                            self.assertEqual(blob[psp_gu.start : psp_gu.start + 4], ps2_geometry.PSP_GU_GEOM_MAGIC)

    @unittest.skipUnless(convert_hip_psp.DEFAULT_PS2_ISO.is_file(), "PS2 SLUS-20680 ISO not present locally")
    def test_convert_jf01_csn_and_ctoc_models(self) -> None:
        iso = convert_hip_psp.DEFAULT_PS2_ISO
        index = ps2_iso.read_iso_index(iso)
        raw = ps2_iso.read_iso_file(iso, index, "JF/JF01.HOP")
        out, stats = convert_hip_psp.convert_hip_bytes(raw, strip_sram=True)
        self.assertGreaterEqual(stats["geometry"]["csn_count"], 2)
        self.assertGreaterEqual(stats["geometry"]["csn_models"], 4)

        inv = hip.inspect_data(out)
        csn_hdrs: dict[int, bytes] = {}
        ctoc_blob = b""
        for a in inv["assets"]:
            blob = out[a["offset"] : a["offset"] + a["size"]]
            if a["type"] == "CSN ":
                magic, aid, num_data, num_time, max_model, _even, _odd, hdr_size = struct.unpack_from("<8I", blob, 0)
                csn_hdrs[aid] = blob[:hdr_size]
                hskip = convert_hip_psp._align(hdr_size, convert_hip_psp.SECTOR_ALIGN)
                cur = hskip
                for i in range(num_data):
                    dtype, _item_aid, csz, foff = struct.unpack_from("<4I", blob, 80 + i * 16)
                    if csz == 0:
                        continue
                    self.assertEqual(foff, cur)
                    self.assertLessEqual(convert_hip_psp._align(csz, convert_hip_psp.SECTOR_ALIGN), max_model)
                    chunk = blob[cur : cur + csz]
                    if (dtype & 0x0FFFFFFF) == 1:
                        self.assertIn(ps2_geometry.PSP_GU_GEOM_MAGIC, chunk)
                    cur += convert_hip_psp._align(csz, convert_hip_psp.SECTOR_ALIGN)
                time0 = struct.unpack_from("<I", blob, 80 + num_data * 16)[0]
                self.assertEqual(time0, cur)
            elif a["type"] == "CTOC":
                ctoc_blob = blob

        self.assertTrue(ctoc_blob)
        count = struct.unpack_from("<I", ctoc_blob, 0)[0]
        pos = 4
        for _ in range(count):
            aid = struct.unpack_from("<I", ctoc_blob, pos + 4)[0]
            hdr_size = struct.unpack_from("<I", ctoc_blob, pos + 28)[0]
            self.assertIn(aid, csn_hdrs)
            self.assertEqual(ctoc_blob[pos : pos + hdr_size], csn_hdrs[aid])
            pos += hdr_size

    def test_stage5_preset_and_sb_ini_boot_hb00(self) -> None:
        stage5 = set(convert_hip_psp.ARCHIVE_PRESETS["stage5"])
        for req in ("HB/HB00.HIP", "HB/HB00.HOP", "JF/JF02.HIP", "JF/JF02.HOP",
                    "JF/JF03.HIP", "JF/JF03.HOP", "JF/JF04.HIP", "JF/JF04.HOP"):
            self.assertIn(req, stage5)
        patched = convert_hip_psp.patch_sb_ini(
            b"BOOT=HB02\r\nShowMenuOnBoot = 0\r\n", boot_scene="HB00", show_menu=1
        ).decode("utf-8")
        self.assertIn("BOOT=HB00", patched)
        self.assertIn("ShowMenuOnBoot = 1", patched)

    def test_stage5_act1_act2_and_all_presets(self) -> None:
        stage5 = convert_hip_psp.ARCHIVE_PRESETS["stage5"]
        act1 = convert_hip_psp.ARCHIVE_PRESETS["stage5-act1"]
        act2 = convert_hip_psp.ARCHIVE_PRESETS["stage5-act2"]
        all_archives = convert_hip_psp.ARCHIVE_PRESETS["all"]

        # No duplicates and strict nesting: stage5 < stage5-act1 < stage5-act2 < all
        for lst in (act1, act2, all_archives):
            self.assertEqual(len(lst), len(set(lst)))
        self.assertTrue(set(stage5).issubset(act1))
        self.assertTrue(set(act1).issubset(act2))
        self.assertTrue(set(act2).issubset(all_archives))

        # Act 1 adds 10 scenes (20 archives: 26 -> 46); Act 2 adds 15 scenes (30 archives: 46 -> 76)
        self.assertEqual(len(act1), len(stage5) + 20)
        for scene in ("HB04", "HB05", "BB01", "BB02", "BB03", "BB04", "GL01", "GL02", "GL03", "B101"):
            for ext in ("HIP", "HOP"):
                self.assertIn(f"{scene[:2]}/{scene}.{ext}", act1)

        self.assertEqual(len(act2), len(act1) + 30)
        for scene in ("HB06", "HB09", "BC01", "BC02", "BC03", "BC04", "BC05",
                      "RB01", "RB02", "RB03", "SM01", "SM02", "SM03", "SM04", "B201"):
            for ext in ("HIP", "HOP"):
                self.assertIn(f"{scene[:2]}/{scene}.{ext}", act2)

        # Full preset covers all 114 archives (10 shared + 52 scene pairs)
        self.assertEqual(len(all_archives), 114)
        if convert_hip_psp.DEFAULT_PS2_ISO.is_file():
            import scene_smoke
            index = ps2_iso.read_iso_index(convert_hip_psp.DEFAULT_PS2_ISO)
            expected = set(scene_smoke.SHARED)
            for scene in scene_smoke.discover_scenes(index):
                expected.update(scene_smoke.scene_archives(scene))
            self.assertEqual(set(all_archives), expected)


if __name__ == "__main__":
    unittest.main()
