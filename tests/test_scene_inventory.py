from pathlib import Path
import tempfile
import unittest

import struct


def _hip_block(tag, payload=b""):
    return struct.pack(">4sI", tag, len(payload)) + payload + (b"\0" if len(payload) & 1 else b"")


def synthetic_hip(*, refs=(0x12345678,), aid=0x12345678, size=3, offset=None,
                  count=1, version=2, duplicate=False, debug=b""):
    pack = _hip_block(b"PACK", _hip_block(b"PVER", struct.pack(">3I", version, 1, 1)) +
                      _hip_block(b"PCNT", struct.pack(">5I", count, 1, 0, 0, 0)))

    def dictionary(location):
        asset = _hip_block(b"AHDR", struct.pack(">6I", aid, 0x54455354, location, size, 1, 0) + debug)
        assets = asset * (2 if duplicate else 1)
        layer = _hip_block(b"LHDR", struct.pack(">2I", 0, len(refs)) +
                           b"".join(struct.pack(">I", ref) for ref in refs))
        return _hip_block(b"DICT", _hip_block(b"ATOC", assets) + _hip_block(b"LTOC", layer))

    prefix = _hip_block(b"HIPA") + pack + dictionary(0)
    location = len(prefix) + 16 if offset is None else offset
    return _hip_block(b"HIPA") + pack + dictionary(location) + _hip_block(b"STRM", _hip_block(b"DPAK", b"abc"))

from tools.scene_inventory import inventory


class SceneInventoryTests(unittest.TestCase):
    def test_inventory_repeatable_and_variants_preserved(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "files"
            (root / "hb").mkdir(parents=True)
            (root / "hb/hb02.HIP").write_bytes(synthetic_hip())
            second = synthetic_hip().replace(b"abc\0", b"xyz\0")
            (root / "hb/hb02.HOP").write_bytes(second)
            output = Path(directory) / "reports"
            result = inventory(root, "HB02", output)
            self.assertEqual(result["scene_id_hex"], "48423032")
            self.assertEqual(result["scene_table_entries"], 2)
            self.assertEqual(len(result["conflicting_ids"]), 1)
            self.assertEqual(len(result["conflicting_ids"][0]["variants"]), 2)
            before = (output / "scene-manifest.json").read_bytes()
            self.assertEqual(inventory(root, "HB02", output), result)
            self.assertEqual((output / "scene-manifest.json").read_bytes(), before)

    def test_invalid_scene_and_missing_packages(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for scene in ("../a", "HB02"):
                with self.subTest(scene=scene), self.assertRaises(ValueError):
                    inventory(root, scene, root / "report")


if __name__ == "__main__":
    unittest.main()
