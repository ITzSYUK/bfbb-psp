"""Regression tests for offline converter fixes (used CLUT alpha, dead skin PSP1, used_bones sync)."""

from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import convert_hip_psp as chp
import hip
import ps2_geometry as pg
import ps2_iso
import ps2_texture as pt
import rw_stream as rws


def _make_fake_ps2_rwtx(
    name: str,
    width: int,
    height: int,
    depth: int,
    pixels_linear: bytes,
    clut_ps2_rgba: list[tuple[int, int, int, int]],
) -> bytes:
    """Build a minimal valid unswizzled PS2 Sky2 RWTX blob for decode_ps2_rwtx()."""
    # Unswizzled: dpsm != 0 in BITBLTBUF (offset 0x10 inside dat)
    px_hdr = bytearray(0x50)
    struct.pack_into("<Q", px_hdr, 0x10, 0x13 << 56)  # PSMT8 / non-zero dpsm => unswizzled
    pixel_size = 0x50 + len(pixels_linear)

    count = 256 if depth == 8 else 16
    entries = [0] * count
    for i in range(count):
        r, g, b, a = clut_ps2_rgba[i] if i < len(clut_ps2_rgba) else (0, 0, 0, 128)
        entries[i] = r | (g << 8) | (b << 16) | (a << 24)
    if count == 256:
        # Apply CSM1 swap so decode_ps2_clut un-swaps back to original order
        for i in range(256):
            if (i & 0x18) == 0x10:
                j = i ^ 0x18
                entries[i], entries[j] = entries[j], entries[i]
    pal_raw = bytes(0x50) + struct.pack(f"<{count}I", *entries)
    palette_size = len(pal_raw)
    dat = bytes(px_hdr) + pixels_linear + pal_raw

    hdr = struct.pack(
        "<3IHHQIIQQ4I",
        width,
        height,
        depth,
        0,
        2,  # StreamRasterExt version 2
        0,
        0,
        0,
        0,
        0,
        pixel_size,
        palette_size,
        pixel_size + palette_size,
        0,
    )
    ver = pt.RW_DEFAULT_VERSION
    raster_struct = pt._rw_chunk(0x01, pt._rw_chunk(0x01, hdr, ver) + pt._rw_chunk(0x01, dat, ver), ver)
    tex_hdr = pt._rw_chunk(0x01, struct.pack("<2I", 0x00325350, 0x1102), ver)
    name_s = pt._rw_chunk(0x02, name.encode("ascii") + b"\0", ver)
    mask_s = pt._rw_chunk(0x02, b"\0", ver)
    tex_native = pt._rw_chunk(0x15, tex_hdr + name_s + mask_s + raster_struct + pt._rw_chunk(0x03, b"", ver), ver)
    txd_struct = pt._rw_chunk(0x01, struct.pack("<2H", 1, 0x0002), ver)
    return pt._rw_chunk(0x16, txd_struct + tex_native + pt._rw_chunk(0x03, b"", ver), ver)


class TestConverterFixes(unittest.TestCase):
    def test_unused_clut_alpha_does_not_block_t4_or_mips(self) -> None:
        # T8 texture where pixels only reference slots 0..15 (opaque, PS2 alpha=128),
        # while unused slot 200 has PS2 alpha=0.
        clut = [(i * 8, 64 + i * 4, 32 + i * 2, 128) for i in range(16)]
        clut += [(0, 0, 0, 0)] * (256 - 16)
        pixels = bytes((x // 8) & 15 for _y in range(128) for x in range(128))
        ps2_blob = _make_fake_ps2_rwtx("sand_unused_alpha", 128, 128, 8, pixels, clut)

        dec = pt.decode_ps2_rwtx(ps2_blob)
        self.assertFalse(dec["has_alpha"], "Unused CLUT slots with alpha=0 must not mark texture transparent")

        psp_blob, meta = pt.convert_ps2_rwtx_to_psp(ps2_blob, offline_mips=True, compact_t4=True)
        self.assertEqual(meta["gu_psm"], pt.GU_PSM_T4)
        self.assertEqual(meta["mip_count"], 3)
        self.assertTrue(pt.psp_rwtx_is_opaque(psp_blob, meta))

        # Now actually use slot 200 (alpha=0) in one pixel -> must stay T8 without mips
        px_alpha = bytearray(pixels)
        px_alpha[17] = 200
        ps2_blob_alpha = _make_fake_ps2_rwtx("sand_used_alpha", 128, 128, 8, bytes(px_alpha), clut)
        dec_a = pt.decode_ps2_rwtx(ps2_blob_alpha)
        self.assertTrue(dec_a["has_alpha"])
        psp_blob_a, meta_a = pt.convert_ps2_rwtx_to_psp(ps2_blob_alpha, offline_mips=True, compact_t4=True)
        self.assertEqual(meta_a["gu_psm"], pt.GU_PSM_T8)
        self.assertEqual(meta_a["mip_count"], 1)
        self.assertFalse(pt.psp_rwtx_is_opaque(psp_blob_a, meta_a))

    def test_unused_t4_clut_alpha_allows_offline_mips(self) -> None:
        # T4 texture where pixels only use nibbles 0..7 (opaque), while unused nibble 15 has alpha=0
        clut = [(i * 16, i * 16, i * 16, 128) for i in range(8)] + [(0, 0, 0, 0)] * 8
        unpacked = bytes((x // 8) & 7 for _y in range(64) for x in range(64))
        packed = pt._pack_nibbles_linear(unpacked)
        ps2_blob = _make_fake_ps2_rwtx("rock_t4_unused_alpha", 64, 64, 4, packed, clut)

        dec = pt.decode_ps2_rwtx(ps2_blob)
        self.assertFalse(dec["has_alpha"])
        psp_blob, meta = pt.convert_ps2_rwtx_to_psp(ps2_blob, offline_mips=True, compact_t4=True)
        self.assertEqual(meta["gu_psm"], pt.GU_PSM_T4)
        self.assertEqual(meta["mip_count"], 2)
        self.assertTrue(pt.psp_rwtx_is_opaque(psp_blob, meta))

    def test_sync_skin_used_bones_drops_removed_noise_bones(self) -> None:
        skin_info = {"num_bones": 6, "num_used": 4, "used_bones": [0, 1, 2, 5]}
        sidx = [(0, 2, 0, 0), (2, 0, 0, 0)]
        swgt = [(0.75, 0.25, 0.0, 0.0), (1.0, 0.0, 0.0, 0.0)]
        pg._sync_skin_used_bones(skin_info, sidx, swgt)
        self.assertEqual(skin_info["used_bones"], [0, 2])
        self.assertEqual(skin_info["num_used"], 2)

    def test_rw_stream_skips_dead_psp1_on_hanim_skinned_clumps(self) -> None:
        src = (ROOT / "src" / "port" / "rw" / "rw_stream.cpp").read_text(encoding="utf-8")
        self.assertIn("bool clump_has_hanim = false;", src)
        self.assertIn("read_geometry_chunk(stream, item_end, clump_has_hanim)", src)
        self.assertIn("if (!(clump_has_hanim && gw->skin))", src)
        self.assertIn("if (clump_has_hanim && gw->skin && gw->psp_gu_data)", src)

    @unittest.skipUnless(chp.DEFAULT_PS2_ISO.is_file(), "PS2 SLUS-20680 ISO not present locally")
    def test_real_jf01_skips_dead_skin_psp1_preserves_lassoguide_and_syncs_used_bones(self) -> None:
        index = ps2_iso.read_iso_index(chp.DEFAULT_PS2_ISO)
        raw = ps2_iso.read_iso_file(chp.DEFAULT_PS2_ISO, index, "JF/JF01.HOP")
        out, stats = chp.convert_hip_bytes(
            raw,
            strip_sram=True,
            offline_world_strips=True,
            offline_mips=True,
            compact_t4=True,
            static_24b=True,
            sanitize_skins=True,
            offline_skins_w8=True,
            archive_name="JF01.HOP",
        )
        self.assertGreater(stats["geometry"]["skipped_skin_psp1"], 0)
        self.assertEqual(stats["geometry"]["skipped_skin_psp1"], stats["geometry"]["baked_skins"] - 1)

        inv = hip.inspect_data(out)
        lasso_checked = False
        used_bones_mismatches = 0
        for a in inv["assets"]:
            if a["type"] != "MODL":
                continue
            blob = out[a["offset"] : a["offset"] + a["size"]]
            secs = list(rws.sections(blob))
            if not secs or secs[0].kind != 0x10:
                continue
            parts = rws.children(blob, secs[0])
            has_hanim = pg._clump_has_hanim(blob, parts)
            gl = rws.children(blob, rws.single(parts, 0x1A))
            for g in [p for p in gl if p.kind == 0x0F]:
                gp = rws.children(blob, g)
                nv = struct.unpack_from("<I", blob, rws.single(gp, 1).start + 8)[0]
                ext = rws.children(blob, rws.single(gp, 3))
                kinds = {e.kind: e for e in ext}
                if 0x116 in kinds:
                    if has_hanim and pg.PSP_BAKED_SKIN_CHUNK in kinds:
                        self.assertNotIn(
                            pg.PSP_GU_GEOM_CHUNK,
                            kinds,
                            f"{a.get('debug_name')} should omit dead PSP1 when RpHAnim + PSK1 present",
                        )
                    elif a.get("debug_name") == "LassoGuide_ham_lassoed01.dff":
                        lasso_checked = True
                        self.assertIn(pg.PSP_GU_GEOM_CHUNK, kinds)
                    dec = pg._decode_standard_skin(blob[kinds[0x116].start : kinds[0x116].end], nv)
                    if dec is not None:
                        si, sidx, swgt = dec
                        actual = sorted(
                            {idx4[k] for idx4, w4 in zip(sidx, swgt) for k in range(4) if w4[k] > 0.0}
                        )
                        if actual and sorted(set(si["used_bones"])) != actual:
                            used_bones_mismatches += 1
        self.assertTrue(lasso_checked, "Expected LassoGuide_ham_lassoed01.dff in JF01.HOP")
        self.assertEqual(used_bones_mismatches, 0)


if __name__ == "__main__":
    unittest.main()
