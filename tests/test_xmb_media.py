"""Unit tests for PSP XMB media generation, PSMF0014 mux/demux, and EBOOT.PBP packaging."""

from __future__ import annotations

import pathlib
import struct
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import build_port  # noqa: E402
import build_xmb_media as xmb  # noqa: E402


def _make_minimal_png(width: int, height: int, bit_depth: int = 8, color_type: int = 6) -> bytes:
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + struct.pack(">I", len(ihdr))
        + b"IHDR"
        + ihdr
        + b"\x00\x00\x00\x00"
        + b"\x00\x00\x00\x00IEND\xaeB`\x82"
    )


def _make_minimal_sfo(title: str) -> bytes:
    key = b"TITLE\x00"
    val = title.encode("utf-8") + b"\x00"
    key_off = 20 + 16
    data_off = key_off + ((len(key) + 3) & ~3)
    entry = struct.pack("<HHIII", 0, 0x0204, len(val), len(val), 0)
    hdr = b"\x00PSF" + struct.pack("<IIII", 0x00000101, key_off, data_off, 1)
    pad = b"\x00" * (data_off - key_off - len(key))
    return hdr + entry + key + pad + val


def _make_minimal_elf() -> bytes:
    elf = bytearray(64)
    elf[:6] = b"\x7fELF\x01\x01"
    struct.pack_into("<H", elf, 18, 8)  # EM_MIPS
    return bytes(elf)


def _pack_pbp(sections: list[bytes]) -> bytes:
    assert len(sections) == 8
    offsets: list[int] = []
    cur = 40
    for sec in sections:
        offsets.append(cur)
        cur += len(sec)
    return b"\x00PBP" + struct.pack("<I", 0x00010000) + struct.pack("<8I", *offsets) + b"".join(sections)


class XmbMediaTests(unittest.TestCase):
    def test_validate_xmb_png_dimensions(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp) / "PIC1.PNG"
            p.write_bytes(_make_minimal_png(480, 272))
            info = xmb.validate_xmb_png(p, 480, 272)
            self.assertEqual((info["width"], info["height"]), (480, 272))

            bad = pathlib.Path(tmp) / "BAD.PNG"
            bad.write_bytes(_make_minimal_png(100, 100))
            with self.assertRaises(ValueError):
                xmb.validate_xmb_png(bad, 480, 272)

    def test_psmf_mux_demux_roundtrip(self):
        # Synthetic Annex-B access units: AUD + IDR slice, followed by AUD + non-IDR P slices
        idr_au = b"\x00\x00\x00\x01\x09\x10\x00\x00\x00\x01\x65" + b"\xaa" * 120
        p_au = b"\x00\x00\x00\x01\x09\x30\x00\x00\x00\x01\x41" + b"\xbb" * 80
        aus = [(idr_au, True)] + [(p_au, False)] * 19 + [(idr_au, True)] + [(p_au, False)] * 9

        with tempfile.TemporaryDirectory() as tmp:
            pmf = pathlib.Path(tmp) / "ICON1.PMF"
            size, nchunks = xmb.mux_psmf(aus, pmf)
            self.assertEqual(nchunks, 2)
            self.assertEqual(size, pmf.stat().st_size)
            self.assertEqual((size - 0x800) % 2048, 0)

            rep = xmb.validate_icon1_pmf(pmf)
            self.assertEqual(rep["aus"], len(aus))
            self.assertEqual(rep["chunks"], 2)
            self.assertLess(rep["max_pts_gap_s"], 0.7)

            _, _, es, _ = xmb.demux_psmf(pmf.read_bytes())
            got = xmb.split_aus(es, drop_sei_types=(), drop_nal_types=())
            self.assertEqual([a for a, _ in got], [a for a, _ in aus])

    def test_verify_pbp_and_elf_with_xmb_and_sfo_title(self):
        sfo = _make_minimal_sfo("Spongebob Squarepants BFBB")
        self.assertEqual(build_port.read_sfo_title(sfo), "Spongebob Squarepants BFBB")

        icon0 = _make_minimal_png(144, 80)
        pic1 = _make_minimal_png(480, 272)
        prx = b"~PSP" + b"\x00" * 64

        idr_au = b"\x00\x00\x00\x01\x09\x10\x00\x00\x00\x01\x65" + b"\x55" * 64
        with tempfile.TemporaryDirectory() as tmp:
            t = pathlib.Path(tmp)
            xmb_dir = t / "xmb"
            xmb_dir.mkdir()
            (xmb_dir / "ICON0.PNG").write_bytes(icon0)
            (xmb_dir / "PIC1.PNG").write_bytes(pic1)
            xmb.mux_psmf([(idr_au, True)], xmb_dir / "ICON1.PMF")
            icon1 = (xmb_dir / "ICON1.PMF").read_bytes()

            out = t / "out"
            out.mkdir()
            (out / "PARAM.SFO").write_bytes(sfo)
            (out / "bfbb-port.prx").write_bytes(prx)
            (out / "bfbb-port.elf").write_bytes(_make_minimal_elf())
            (out / "EBOOT.PBP").write_bytes(_pack_pbp([sfo, icon0, icon1, b"", pic1, b"", prx, b""]))

            res = build_port.verify_pbp_and_elf(out, "bfbb-port", xmb_dir=xmb_dir)
            self.assertEqual(res["sfo_title"], "Spongebob Squarepants BFBB")
            self.assertEqual(res["xmb_sections"]["ICON0.PNG"], len(icon0))
            self.assertEqual(res["xmb_sections"]["ICON1.PMF"], len(icon1))
            self.assertEqual(res["xmb_sections"]["PIC1.PNG"], len(pic1))

    def test_private_xmb_and_built_eboot_if_present(self):
        xmb_dir = ROOT / "data" / "private" / "xmb"
        if not xmb_dir.is_dir():
            self.skipTest("data/private/xmb not present in this environment")
        rep = xmb.verify_xmb_dir(xmb_dir)
        self.assertIn("ICON0.PNG", rep)
        self.assertIn("PIC1.PNG", rep)
        self.assertIn("ICON1.PMF", rep)
        out_dir = ROOT / "build" / "psp" / "port" / "release"
        if (out_dir / "EBOOT.PBP").is_file():
            res = build_port.verify_pbp_and_elf(out_dir, "bfbb-port", xmb_dir=xmb_dir)
            self.assertEqual(res["sfo_title"], "Spongebob Squarepants BFBB")
            self.assertIn("ICON1.PMF", res["xmb_sections"])


if __name__ == "__main__":
    unittest.main()
