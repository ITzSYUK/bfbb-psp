"""GY01 exporter normals: repair collapsed faces, reject invalid visible geometry."""
import struct
import unittest

from tools import ps2_geometry as g, rw_stream as rw, hip, convert_hip_psp as converter, ps2_iso


def clump(vertices, normals):
    body = struct.pack("<4I4H4f2I", 0x12, 1, 3, 1, 1, 0, 0, 2, 0, 0, 0, 1, 1, 1)
    body += b"".join(struct.pack("<3f", *v) for v in vertices + normals)
    geometry = g._rw_chunk(0x0F, g._rw_chunk(1, body) + g._rw_chunk(8, b"") + g._rw_chunk(3, b""))
    return g._rw_chunk(0x10, g._rw_chunk(0x1A, g._rw_chunk(1, struct.pack("<I", 1)) + geometry))


class DegenerateNormalTests(unittest.TestCase):
    def test_repairs_only_bad_normals_and_preserves_indices_positions(self):
        vertices = [(2.0, 3.0, 4.0)] * 3
        normals = [(float("nan"),) * 3, (0.0, 0.0, 1.0), (0.0, 0.0, 1.0)]
        source = clump(vertices, normals)
        out, stats = g.convert_ps2_clump_to_psp(source)
        self.assertEqual(out, g.convert_ps2_clump_to_psp(source)[0])
        self.assertEqual(stats["repaired_degenerate_normals"], 1)
        root = rw.single(list(rw.sections(out)), 0x10)
        geometries = rw.children(out, rw.single(rw.children(out, root), 0x1A))
        geom = rw.single(geometries, 0x0F)
        info = rw.single(rw.children(out, geom), 1)
        self.assertEqual(rw.unpack(out, "<4H", info.start + 16, info.end), (1, 0, 0, 2))
        self.assertEqual(rw.unpack(out, "<9f", info.start + 48, info.end), tuple(x for v in vertices for x in v))
        self.assertEqual(rw.unpack(out, "<9f", info.start + 84, info.end), (0, 1, 0, 0, 0, 1, 0, 0, 1))

    def test_nonfinite_vertex_and_visible_face_normal_still_fail(self):
        vertices = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]
        normals = [(float("inf"), 0.0, 0.0)] + [(0.0, 0.0, 1.0)] * 2
        with self.assertRaisesRegex(hip.FormatError, "невырожденного"):
            g.convert_ps2_clump_to_psp(clump(vertices, normals))
        vertices[0] = (float("nan"), 0.0, 0.0)
        with self.assertRaises(hip.FormatError):
            g.convert_ps2_clump_to_psp(clump(vertices, normals))

    @unittest.skipUnless(converter.DEFAULT_PS2_ISO.is_file(), "Private PS2 ISO unavailable")
    def test_private_gy01_csn_repair_is_deterministic(self):
        iso = converter.DEFAULT_PS2_ISO
        index = ps2_iso.read_iso_index(iso)
        raw = ps2_iso.read_iso_file(iso, index, "GY/GY01.HOP")
        first, stats = converter.convert_hip_bytes(raw, strip_sram=True)
        second, _ = converter.convert_hip_bytes(raw, strip_sram=True)
        self.assertEqual(first, second)
        self.assertEqual(stats["geometry"]["repaired_degenerate_normals"], 4)
        self.assertGreater(stats["geometry"]["csn_models"], 0)


if __name__ == "__main__":
    unittest.main()
