"""Regression checks for truthful batch smoke results; no game data required."""
import unittest
import base64
from pathlib import Path
import tempfile
from unittest.mock import patch

from tools.run_port_ppsspp import assess_smoke, cleanup_game_dir, stage_data_dir, stop_wsl_emulator
from tools.scene_smoke import discover_scenes, scene_archives, inspect_run


class SceneSmokeTests(unittest.TestCase):
    def diagnostic(self, scene="JF02"):
        return (f"Stage 2 scene loaded: scene={scene} base=12\n"
                f"Stage 2 autoexit: zGameLoop completed 180 frames cleanly on {scene} (gu_frames=200)\n"
                "shutdown; tracked_live=0 peak=20\n")

    def test_discovery_preserves_special_scenes_and_requires_pairs(self):
        index = dict.fromkeys(["HB/HB00.HIP", "HB/HB00.HOP", "PG/PG12.HIP", "PG/PG12.HOP",
                              "MN/MNU3.HIP", "MN/MNU3.HOP", "SP/SPPA.HIP", "SP/SPPA.HOP",
                              "JF/JF02.HIP", "JF/JF03.HOP", "BB/JF04.HIP", "BB/JF04.HOP"])
        self.assertEqual(discover_scenes(index), ["HB00", "PG12"])
        self.assertEqual(scene_archives("B201"), ["B2/B201.HIP", "B2/B201.HOP"])
        with self.assertRaises(ValueError):
            scene_archives("../x")

    def test_exact_scene_and_clean_loop_required(self):
        self.assertTrue(assess_smoke(self.diagnostic(), "", has_data=True, expected_scene="JF02")["smoke_ok"])
        self.assertFalse(assess_smoke(self.diagnostic("HB02"), "", has_data=True, expected_scene="JF02")["smoke_ok"])
        self.assertFalse(assess_smoke(self.diagnostic().replace("tracked_live=0", "tracked_live=1"), "", has_data=True)["smoke_ok"])
        self.assertFalse(assess_smoke("", "", has_data=True)["smoke_ok"])

    def test_ignored_memfault_still_fails(self):
        for error in ("E[MEMMAP]: MemFault: PC=123", "Invalid read at 00000000", "JIT error: invalid opcode",
                      "E[CPU]: Illegal instruction", "E[JIT]: Unexpected branch"):
            with self.subTest(error=error):
                result = assess_smoke(self.diagnostic(), error, has_data=True)
                self.assertFalse(result["smoke_ok"])
                self.assertEqual(result["memory_cpu_faults"], [error])

    def test_linked_route_requires_exact_order_and_final_scene(self):
        diag = "Stage 2 scene loaded: scene=HB01 base=12\n" + self.diagnostic("JF01")
        self.assertTrue(assess_smoke(diag, "", has_data=True,
                                    expected_scenes=["HB01", "JF01"])["smoke_ok"])
        for order in (["JF01", "HB01"], ["HB01", "JF01", "HB01"], ["JF01"]):
            self.assertFalse(assess_smoke(diag, "", has_data=True, expected_scenes=order)["smoke_ok"])
        wrong_final = diag.replace("cleanly on JF01", "cleanly on HB01")
        self.assertFalse(assess_smoke(wrong_final, "", has_data=True,
                                     expected_scenes=["HB01", "JF01"])["smoke_ok"])
        self.assertFalse(assess_smoke(diag, "MemFault", has_data=True,
                                     expected_scenes=["HB01", "JF01"])["smoke_ok"])

    def test_known_loader_noise_does_not_mask_good_run(self):
        result = assess_smoke(self.diagnostic(), "E[LOADER]: Trying to relocate non-loaded section (null)", has_data=True)
        self.assertTrue(result["smoke_ok"])
        fallback = "zMain reached boot.HIP load\nshutdown; tracked_live=0 peak=0"
        self.assertTrue(assess_smoke(fallback, "", has_data=False)["smoke_ok"])

    def test_wsl_shutdown_targets_own_game_and_quotes_paths(self):
        with patch("tools.run_port_ppsspp.subprocess.run") as run:
            stop_wsl_emulator("C:\\emulator's dir\\PPSSPPWindows64.exe", "C:\\game space\\EBOOT.PBP")
        command = run.call_args.args[0]
        script = base64.b64decode(command[-1]).decode("utf-16-le")
        self.assertIn("$_.ExecutablePath -eq 'C:\\emulator''s dir\\PPSSPPWindows64.exe'", script)
        self.assertIn("$_.CommandLine.Contains('C:\\game space\\EBOOT.PBP')", script)
        self.assertIn("Stop-Process -Id $_.ProcessId", script)

    def test_running_check_only_matches_selected_portable_executable(self):
        from tools.run_port_ppsspp import emulator_is_running
        for count in (b"0\r\n", b"1\r\n"):
            with patch("tools.run_port_ppsspp.subprocess.run") as run:
                run.return_value.stdout = count
                self.assertEqual(emulator_is_running("C:\\own copy's dir\\PPSSPPWindows64.exe", wsl=True),
                                 count.startswith(b"1"))
                script = base64.b64decode(run.call_args.args[0][-1]).decode("utf-16-le")
                self.assertIn("$_.ExecutablePath -eq 'C:\\own copy''s dir\\PPSSPPWindows64.exe'", script)
                self.assertNotIn("Stop-Process", script)

    def test_fault_count_not_hidden_by_bounded_examples(self):
        result = assess_smoke(self.diagnostic(), "MemFault\n" * 30, has_data=True)
        self.assertEqual(result["memory_cpu_fault_count"], 30)
        self.assertEqual(len(result["memory_cpu_faults"]), 20)
        self.assertFalse(result["smoke_ok"])

    def test_short_intro_is_flagged_for_manual_followup(self):
        with tempfile.TemporaryDirectory() as directory:
            report = Path(directory)
            (report / "diagnostic.log").write_text(self.diagnostic() +
                "Stage 3 GU frame=140 scene=JF02 coll(ctrlOff=0x8002) player=(1,2,3)\n", encoding="utf-8")
            result = inspect_run(report)
            self.assertEqual(len(result["frame_samples"]), 1)
            self.assertEqual(len(result["review_flags"]), 2)
            self.assertIsNone(result["screenshot"])

    def test_samples_preserve_contacts_and_reject_nan_positions(self):
        with tempfile.TemporaryDirectory() as directory:
            report = Path(directory)
            (report / "diagnostic.log").write_text(
                "Stage 3 GU frame=140 coll(c0=0x1F01 ctrlOff=0x0) player=(1.0,2.5,-3.0)\n"
                "Stage 3 GU frame=150 coll(c0=0x0 ctrlOff=0x0) player=(nan,0,0)\n", encoding="utf-8")
            result = inspect_run(report)
            self.assertEqual(result["sampled_positions"], [[1.0, 2.5, -3.0]])
            self.assertEqual(result["sampled_contact_flags"], [0x1F01, 0])
            self.assertTrue(result["control_enabled_sample"])
            self.assertIn("non-finite or invalid sampled player position", result["review_flags"])

    def test_stage_data_dir_hardlinks_assets_and_copies_sb_ini(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            src = root / "src"
            dst = root / "dst"
            (src / "HB").mkdir(parents=True)
            (src / "SB.INI").write_bytes(b"BOOT=HB01\n")
            (src / "BOOT.HIP").write_bytes(b"HIPDATA")
            (src / "HB" / "HB01.HOP").write_bytes(b"HOPDATA")
            (src / "manifest.json").write_text("{}", encoding="utf-8")

            staged = stage_data_dir(src, dst)
            self.assertEqual(staged, ["BOOT.HIP", "HB/HB01.HOP", "SB.INI"])
            self.assertFalse((dst / "manifest.json").exists())

            # Immutable archives share the same inode when hardlinks succeed.
            self.assertEqual((src / "BOOT.HIP").stat().st_ino, (dst / "BOOT.HIP").stat().st_ino)
            self.assertEqual((src / "HB" / "HB01.HOP").stat().st_ino, (dst / "HB" / "HB01.HOP").stat().st_ino)

            # SB.INI is always copied so per-run patching never mutates the source dataset.
            self.assertNotEqual((src / "SB.INI").stat().st_ino, (dst / "SB.INI").stat().st_ino)
            (dst / "SB.INI").write_bytes(b"BOOT=JF01\n")
            self.assertEqual((src / "SB.INI").read_bytes(), b"BOOT=HB01\n")

            # Fallback to copy if os.link raises OSError (e.g. cross-device staging).
            dst_copy = root / "dst_copy"
            with patch("tools.run_port_ppsspp.os.link", side_effect=OSError("EXDEV")):
                staged_copy = stage_data_dir(src, dst_copy)
            self.assertEqual(staged_copy, ["BOOT.HIP", "HB/HB01.HOP", "SB.INI"])
            self.assertNotEqual((src / "BOOT.HIP").stat().st_ino, (dst_copy / "BOOT.HIP").stat().st_ino)
            self.assertEqual((dst_copy / "BOOT.HIP").read_bytes(), b"HIPDATA")

    def test_cleanup_game_dir_retries_and_guards_prefix(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            keep = root / "BFBB_HB02"
            keep.mkdir()
            (keep / "EBOOT.PBP").write_bytes(b"x")
            self.assertFalse(cleanup_game_dir(keep, retries=1, delay=0.0))
            self.assertTrue(keep.exists())

            temp_game = root / "port-release-20261223-000000-000000"
            temp_game.mkdir()
            (temp_game / "EBOOT.PBP").write_bytes(b"x")
            real_rmtree = __import__("shutil").rmtree
            calls = {"n": 0}

            def flaky_rmtree(path):
                calls["n"] += 1
                if calls["n"] < 3:
                    raise PermissionError("locked")
                real_rmtree(path)

            with patch("tools.run_port_ppsspp.shutil.rmtree", side_effect=flaky_rmtree):
                self.assertTrue(cleanup_game_dir(temp_game, retries=4, delay=0.0))
            self.assertEqual(calls["n"], 3)
            self.assertFalse(temp_game.exists())


if __name__ == "__main__":
    unittest.main()
