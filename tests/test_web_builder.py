"""Unit & API integration tests for BFBB PSP Builder (tools/web_builder.py)."""
from __future__ import annotations

import errno
import json
from pathlib import Path
import shutil
import struct
import tempfile
import threading
import time
import unittest
from unittest import mock
import urllib.error
import urllib.request
import zipfile

from tools import convert_fmv_psp, package_release, web_builder

ROOT = Path(__file__).resolve().parents[1]


def _worker_fast_for_cache_test(job: dict) -> tuple[str, dict]:
    """Top-level picklable worker that writes deterministic output for cache tests."""
    out_path = Path(job["out_path"])
    rel = str(job["rel"])
    payload = f"CACHED-TEST:{rel}:strip={job['conv_kw'].get('strip_sram')}".encode("utf-8")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(payload)
    import hashlib as _hl
    stats = {
        "source_bytes": int(job["size"]),
        "output_bytes": len(payload),
        "sha256": _hl.sha256(payload).hexdigest(),
        "output_mtime_ns": out_path.stat().st_mtime_ns,
    }
    if job.get("cache_key"):
        stats["cache_key"] = job["cache_key"]
    return rel, stats


def _worker_fmv_fast_for_cache_test(job: dict) -> tuple[str, dict]:
    dst = Path(job["dst"])
    payload = f"PMJ1-TEST:{dst.name}".encode("utf-8")
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(payload)
    import hashlib as _hl
    info = {
        "frames": 12,
        "total_bytes": len(payload),
        "output_mtime_ns": dst.stat().st_mtime_ns,
        "sha256": _hl.sha256(payload).hexdigest(),
    }
    if job.get("cache_key"):
        info["cache_key"] = job["cache_key"]
    return dst.name, info


def _worker_slow_for_cancel_test(job: dict) -> tuple[str, dict]:
    """Top-level picklable worker that blocks for 20s to test immediate pool abort."""
    time.sleep(20.0)
    return str(job["rel"]), {"source_bytes": 4, "output_bytes": 4, "sha256": "0"}


def _worker_disconnect_for_test(job: dict) -> tuple[str, dict]:
    """Top-level picklable worker simulating USB drive removal mid-conversion."""
    out_path = Path(job["out_path"])
    rel = str(job["rel"])
    if rel == "BOOT.HIP":
        # Simulate sudden removal of destination directory/drive and I/O failure.
        shutil.rmtree(out_path.parent, ignore_errors=True)
        raise FileNotFoundError(errno.ENOENT, "The system cannot find the path specified", str(out_path))
    time.sleep(20.0)
    return rel, {"source_bytes": 4, "output_bytes": 4, "sha256": "0"}


def _make_synthetic_iso9660(files: dict[str, bytes]) -> bytes:
    """Build a minimal valid ISO9660 image with arbitrary uppercase root/subdir files."""
    sector = 2048
    # Collect directories
    dirs: dict[str, list[tuple[str, bool, int, int]]] = {"": []}
    dir_set: set[str] = {""}
    for raw_path in sorted(files.keys()):
        parts = raw_path.replace("\\", "/").upper().split("/")
        for depth in range(1, len(parts)):
            dpath = "/".join(parts[:depth])
            if dpath not in dir_set:
                parent = "/".join(parts[: depth - 1])
                dirs[parent].append((parts[depth - 1], True, 0, 0))
                dirs[dpath] = []
                dir_set.add(dpath)
        parent = "/".join(parts[:-1])
        dirs[parent].append((parts[-1], False, 0, len(files[raw_path])))

    ordered_dirs = sorted(dir_set, key=lambda d: (d.count("/"), d))
    # Reserve sectors: 0..15 empty, 16 PVD, 17+ dirs, then files.
    next_lba = 17
    dir_lbas: dict[str, int] = {}
    dir_sizes: dict[str, int] = {}

    def entry_len(name_bytes: bytes) -> int:
        ln = 33 + len(name_bytes)
        if ln & 1:
            ln += 1
        return ln

    # Compute directory sizes (assume 1 sector per dir for simplicity, expand if needed)
    for d in ordered_dirs:
        total = entry_len(b"\x00") + entry_len(b"\x01")
        for name, is_dir, _, _ in dirs[d]:
            enc = (name if is_dir else f"{name};1").encode("ascii")
            total += entry_len(enc)
        n_sec = max(1, (total + sector - 1) // sector)
        dir_lbas[d] = next_lba
        dir_sizes[d] = n_sec * sector
        next_lba += n_sec

    file_lbas: dict[str, int] = {}
    for raw_path in sorted(files.keys()):
        key = raw_path.replace("\\", "/").upper()
        file_lbas[key] = next_lba
        n_sec = max(1, (len(files[raw_path]) + sector - 1) // sector)
        next_lba += n_sec

    buf = bytearray(next_lba * sector)

    def make_rec(name_bytes: bytes, lba: int, size: int, is_dir: bool) -> bytes:
        ln = entry_len(name_bytes)
        rec = bytearray(ln)
        rec[0] = ln
        struct.pack_into("<I", rec, 2, lba)
        struct.pack_into(">I", rec, 6, lba)
        struct.pack_into("<I", rec, 10, size)
        struct.pack_into(">I", rec, 14, size)
        rec[25] = 2 if is_dir else 0
        rec[32] = len(name_bytes)
        rec[33 : 33 + len(name_bytes)] = name_bytes
        return bytes(rec)

    # Write PVD at sector 16
    pvd = bytearray(sector)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    struct.pack_into("<I", pvd, 158, dir_lbas[""])
    struct.pack_into(">I", pvd, 162, dir_lbas[""])
    struct.pack_into("<I", pvd, 166, dir_sizes[""])
    struct.pack_into(">I", pvd, 170, dir_sizes[""])
    buf[16 * sector : 17 * sector] = pvd

    # Write directory records
    for d in ordered_dirs:
        parent = "/".join(d.split("/")[:-1]) if "/" in d else ""
        recs = [
            make_rec(b"\x00", dir_lbas[d], dir_sizes[d], True),
            make_rec(b"\x01", dir_lbas[parent], dir_sizes[parent], True),
        ]
        for name, is_dir, _, fsize in dirs[d]:
            child = f"{d}/{name}" if d else name
            if is_dir:
                recs.append(make_rec(name.encode("ascii"), dir_lbas[child], dir_sizes[child], True))
            else:
                enc = f"{name};1".encode("ascii")
                recs.append(make_rec(enc, file_lbas[child], fsize, False))
        off = dir_lbas[d] * sector
        cur = off
        for r in recs:
            if (cur - off) // sector != (cur - off + len(r) - 1) // sector:
                cur = off + (((cur - off) // sector) + 1) * sector
            buf[cur : cur + len(r)] = r
            cur += len(r)

    # Write file payloads
    for raw_path, payload in files.items():
        key = raw_path.replace("\\", "/").upper()
        off = file_lbas[key] * sector
        buf[off : off + len(payload)] = payload

    return bytes(buf)


class WebBuilderUnitTests(unittest.TestCase):
    def test_adaptive_min_matches_header_formula(self):
        self.assertEqual(web_builder.adaptive_min_for(0), 0)
        self.assertEqual(web_builder.adaptive_min_for(60), 40)
        self.assertEqual(web_builder.adaptive_min_for(90), 70)
        self.assertEqual(web_builder.adaptive_min_for(120), 95)
        self.assertEqual(web_builder.adaptive_min_for(150), 120)
        self.assertEqual(web_builder.adaptive_min_for(190), 150)

    def test_production_per_scene_overrides(self):
        psb1_winners = (
            "BB/BB01.HOP", "BB/BB04.HOP", "BC/BC02.HOP",
            "KF/KF01.HOP", "KF/KF02.HOP", "KF/KF05.HOP",
            "RB/RB01.HOP", "RB/RB03.HOP",
            "SM/SM02.HOP", "SM/SM03.HOP", "SM/SM04.HOP",
        )
        psb1_excluded = (
            "KF/KF04.HOP", "SM/SM01.HOP", "HB/HB02.HOP", "HB/HB03.HOP",
            "GY/GY03.HOP", "BB/BB02.HOP", "GY/GY02.HOP", "JF/JF02.HOP",
            "GL/GL03.HOP", "JF/JF03.HOP", "GL/GL01.HOP", "BC/BC03.HOP",
            "BC/BC01.HOP", "BC/BC04.HOP", "JF/JF01.HOP",
        )
        for rel in psb1_winners:
            kw = web_builder.build_archive_conv_kwargs(rel, base_kw=web_builder.BASE_PRODUCTION_CONV_KW)
            self.assertTrue(kw["merge_simp"], f"Expected PSB1 ON for {rel}")
            self.assertTrue(kw["decimate_heavy_skins"])
            # Optimize world strips ON (guarded by texture+vertex opacity), but keep vanilla
            # disabled LOD1s (patrick/mr_krabs/bubble_buddy/plankton @ 1000m) untouched.
            self.assertTrue(kw["optimize_world_strips"])
            self.assertFalse(kw["fix_broken_lodt"])
        for rel in psb1_excluded:
            kw = web_builder.build_archive_conv_kwargs(rel, base_kw=web_builder.BASE_PRODUCTION_CONV_KW)
            self.assertFalse(kw["merge_simp"], f"Expected PSB1 OFF for {rel}")

        for rel in ("GY/GY01.HOP", "B3/B302.HOP", "B3/B303.HOP"):
            kw = web_builder.build_archive_conv_kwargs(rel, base_kw=web_builder.BASE_PRODUCTION_CONV_KW)
            self.assertTrue(kw["fallback_skins_v3"], f"Expected PSK1 v3 fallback ON for {rel}")
        self.assertFalse(
            web_builder.build_archive_conv_kwargs("JF/JF01.HOP", base_kw=web_builder.BASE_PRODUCTION_CONV_KW)["fallback_skins_v3"]
        )
        self.assertTrue(
            web_builder.build_archive_conv_kwargs("BB/BB04.HOP", base_kw=web_builder.BASE_PRODUCTION_CONV_KW)["merge_jsp"]
        )
        self.assertFalse(
            web_builder.build_archive_conv_kwargs("BB/BB01.HOP", base_kw=web_builder.BASE_PRODUCTION_CONV_KW)["merge_jsp"]
        )

    def test_quickmenu_cfg_and_dev_markers_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            # First write in Developer Mode with diagnostics and options ON.
            written_dev = web_builder.write_runtime_configs(
                out,
                dev_mode=True,
                quickmenu={
                    "overlay": "detailed",
                    "corner": "bot-right",
                    "fps_cap": 30,
                    "adaptive": True,
                    "draw_preset": "highp",
                    "draw_distance": 150,
                    "rocket_btn": "select",
                    "rocket_y": "inverted",
                    "stick": "linear",
                    "language": "ru",
                },
                dev_opts={
                    "diagnostics": True,
                    "frames_csv_off": True,
                    "edram_mode": "4mb",
                    "triple_buffer_off": True,
                    "render_profile": True,
                    "frame_effects": True,
                },
            )
            self.assertIn("diagnostics.txt", written_dev)
            self.assertIn("edram.txt", written_dev)
            self.assertTrue((out / "diagnostics.txt").is_file())
            self.assertTrue((out / "triple-buffer-off.txt").is_file())
            cfg = (out / "quickmenu.cfg").read_text(encoding="utf-8")
            self.assertIn("overlay=detailed\n", cfg)
            self.assertIn("corner=bot-right\n", cfg)
            self.assertIn("fps_cap=30\n", cfg)
            self.assertIn("rocket_btn=select\n", cfg)
            self.assertIn("rocket_y=inverted\n", cfg)
            self.assertIn("stick=linear\n", cfg)
            self.assertIn("language=ru\n", cfg)
            self.assertEqual((out / "drawdistance.txt").read_text(encoding="utf-8"), "120-150\n")

            # Now switch back to Player Mode: ALL dev markers must be removed,
            # while Quick Menu settings (including FPS Overlay!) remain intact.
            written_player = web_builder.write_runtime_configs(
                out,
                dev_mode=False,
                quickmenu={
                    "overlay": "compact",
                    "corner": "top-right",
                    "fps_cap": 60,
                    "adaptive": False,
                    "draw_preset": "original",
                    "draw_original": True,
                },
                dev_opts={"diagnostics": True, "triple_buffer_off": True},
            )
            self.assertEqual(written_player, ["quickmenu.cfg", "drawdistance.txt"])
            for marker in web_builder.DEV_MARKER_FILES:
                self.assertFalse((out / marker).exists(), f"stale marker left: {marker}")
            cfg2 = (out / "quickmenu.cfg").read_text(encoding="utf-8")
            self.assertIn("overlay=compact\n", cfg2)
            self.assertIn("corner=top-right\n", cfg2)
            self.assertEqual((out / "drawdistance.txt").read_text(encoding="utf-8"), "original\n")

    def test_inspect_iso_valid_gc_wrong_region(self):
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            # 1. Valid synthetic SLUS_206.80 ISO with all expected archives & FMVs
            files = {"SYSTEM.CNF": b"BOOT2 = cdrom0:\\SLUS_206.80;1\r\n", "SB.INI": b"BOOT=HB00\r\n"}
            for a in web_builder.EXPECTED_ARCHIVES:
                files[a] = b"HIPA"
            for f in web_builder.EXPECTED_FMV_NAMES:
                files[f"FMV/{f}"] = b"PSS"
            good_iso = tdir / "good.iso"
            good_iso.write_bytes(_make_synthetic_iso9660(files))
            res = web_builder.inspect_iso(str(good_iso), root=tdir)
            self.assertTrue(res["valid"], res)
            self.assertEqual(res["serial"], "SLUS_206.80")
            self.assertEqual(res["region_label"], "USA (NTSC)")
            self.assertEqual(res["archive_count"], len(web_builder.EXPECTED_ARCHIVES))
            self.assertEqual(res["fmv_count"], len(web_builder.EXPECTED_FMV_NAMES))
            self.assertEqual(res["expected_fmvs"], 9)

            # 1b. Valid synthetic Europe PAL SLES_519.68 ISO with all 114 archives & 7 .PSP FMVs
            pal_files = {"SYSTEM.CNF": b"BOOT2 = cdrom0:\\SLES_519.68;1\r\nVMODE = PAL\r\n", "SB.INI": b"BOOT=HB00\r\n"}
            for a in web_builder.EXPECTED_ARCHIVES:
                pal_files[a] = b"HIPA"
            for f in web_builder.EXPECTED_PAL_FMV_NAMES:
                pal_files[f"FMV/{f}"] = b"PSP"
            good_pal_iso = tdir / "good_pal.iso"
            good_pal_iso.write_bytes(_make_synthetic_iso9660(pal_files))
            res_good_pal = web_builder.inspect_iso(str(good_pal_iso), root=tdir)
            self.assertTrue(res_good_pal["valid"], res_good_pal)
            self.assertEqual(res_good_pal["serial"], "SLES_519.68")
            self.assertEqual(res_good_pal["region_label"], "Europe (PAL)")
            self.assertEqual(res_good_pal["archive_count"], len(web_builder.EXPECTED_ARCHIVES))
            self.assertEqual(res_good_pal["fmv_count"], len(web_builder.EXPECTED_PAL_FMV_NAMES))
            self.assertEqual(res_good_pal["expected_fmvs"], 7)

            # 2. GameCube ISO detection
            gc_hdr = bytearray(0x40)
            gc_hdr[0:6] = b"GQPE78"
            gc_hdr[0x1C:0x20] = b"\xc2\x33\x9f\x3d"
            gc_iso = tdir / "gc.iso"
            gc_iso.write_bytes(bytes(gc_hdr))
            res_gc = web_builder.inspect_iso(str(gc_iso), root=tdir)
            self.assertFalse(res_gc["valid"])
            self.assertEqual(res_gc["error_code"], "wrong_platform_gc")

            # 3. Wrong PS2 region (PAL SLES_518.14)
            pal_iso = tdir / "pal.iso"
            pal_iso.write_bytes(_make_synthetic_iso9660({"SYSTEM.CNF": b"BOOT2 = cdrom0:\\SLES_518.14;1\r\n"}))
            res_pal = web_builder.inspect_iso(str(pal_iso), root=tdir)
            self.assertFalse(res_pal["valid"])
            self.assertEqual(res_pal["error_code"], "wrong_region")

    def test_validate_output_dir_guards(self):
        with self.assertRaises(ValueError):
            web_builder.validate_output_dir("", update_only=False)
        with self.assertRaises(ValueError):
            web_builder.validate_output_dir("E:/PSP/SAVEDATA/BFBBPSP", update_only=False)
        with tempfile.TemporaryDirectory() as tmp:
            root_drive = Path(tmp).anchor
            with self.assertRaises(ValueError):
                web_builder.validate_output_dir(root_drive, update_only=False)
            empty_dir = Path(tmp) / "empty"
            empty_dir.mkdir()
            with self.assertRaises(ValueError):
                web_builder.validate_output_dir(str(empty_dir), update_only=True)

    def test_http_server_csrf_info_and_update_only_flow(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_root = Path(tmp) / "app"
            prebuilt = fake_root / "prebuilt"
            prebuilt.mkdir(parents=True)
            (prebuilt / "EBOOT.PBP").write_bytes(b"\x00PBP-TEST")
            (prebuilt / "build-info.json").write_text(json.dumps({"title": "BFBB Test"}), encoding="utf-8")

            game_dir = Path(tmp) / "BFBB_PSP"
            game_dir.mkdir()
            (game_dir / "BOOT.HIP").write_bytes(b"KEEP-ME")
            (game_dir / "diagnostics.txt").write_text("1\n", encoding="utf-8")

            server, token, _mgr = web_builder.make_server(host="127.0.0.1", port=0, root=fake_root)
            port = server.server_address[1]
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                base = f"http://127.0.0.1:{port}"
                html = urllib.request.urlopen(f"{base}/").read().decode("utf-8")
                self.assertIn(token, html)
                self.assertNotIn("__BFBB_CSRF_TOKEN__", html)

                info = json.loads(urllib.request.urlopen(f"{base}/api/info").read().decode("utf-8"))
                self.assertTrue(info["eboot_available"])
                self.assertEqual(info["expected_archives"], 114)
                self.assertEqual(info["expected_fmvs"], 9)

                # POST without CSRF token must be rejected with 403.
                req_bad = urllib.request.Request(
                    f"{base}/api/cancel",
                    data=b"{}",
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                with self.assertRaises(urllib.error.HTTPError) as ctx:
                    urllib.request.urlopen(req_bad)
                self.assertEqual(ctx.exception.code, 403)
                ctx.exception.close()

                # Update-only Player Mode build: updates EBOOT & Quick Menu, strips diagnostics.txt, keeps BOOT.HIP.
                req_upd = urllib.request.Request(
                    f"{base}/api/build",
                    data=json.dumps(
                        {
                            "output_dir": str(game_dir),
                            "update_only": True,
                            "dev_mode": False,
                            "quickmenu": {"overlay": "compact", "corner": "top-right", "fps_cap": 30},
                        }
                    ).encode("utf-8"),
                    headers={"Content-Type": "application/json", "X-BFBB-Token": token},
                    method="POST",
                )
                with urllib.request.urlopen(req_upd) as resp:
                    self.assertEqual(resp.status, 202)

                # Poll status until finished.
                st = {}
                for _ in range(40):
                    st = json.loads(urllib.request.urlopen(f"{base}/api/status").read().decode("utf-8"))
                    if not st["running"]:
                        break
                    threading.Event().wait(0.05)

                self.assertEqual(st["status"], "done", st)
                self.assertEqual((game_dir / "EBOOT.PBP").read_bytes(), b"\x00PBP-TEST")
                self.assertEqual((game_dir / "BOOT.HIP").read_bytes(), b"KEEP-ME")
                self.assertFalse((game_dir / "diagnostics.txt").exists())
                self.assertIn("overlay=compact\n", (game_dir / "quickmenu.cfg").read_text(encoding="utf-8"))
            finally:
                server.shutdown()
                server.server_close()

    def test_missing_eboot_returns_clear_error_code(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_root = Path(tmp) / "src_only"
            fake_root.mkdir()
            out_dir = Path(tmp) / "out_should_not_exist"

            server, token, _mgr = web_builder.make_server(host="127.0.0.1", port=0, root=fake_root)
            port = server.server_address[1]
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                base = f"http://127.0.0.1:{port}"
                info = json.loads(urllib.request.urlopen(f"{base}/api/info").read().decode("utf-8"))
                self.assertFalse(info["eboot_available"])

                req = urllib.request.Request(
                    f"{base}/api/build",
                    data=json.dumps({"output_dir": str(out_dir), "iso_path": "dummy.iso"}).encode("utf-8"),
                    headers={"Content-Type": "application/json", "X-BFBB-Token": token},
                    method="POST",
                )
                with urllib.request.urlopen(req) as resp:
                    self.assertEqual(resp.status, 202)

                st = {}
                for _ in range(40):
                    st = json.loads(urllib.request.urlopen(f"{base}/api/status").read().decode("utf-8"))
                    if not st["running"]:
                        break
                    threading.Event().wait(0.05)

                self.assertEqual(st["status"], "error", st)
                self.assertEqual(st["error_code"], "missing_eboot")
                self.assertIn("GitHub Releases", st["error"] or "")
                self.assertFalse(out_dir.exists())
            finally:
                server.shutdown()
                server.server_close()

    def test_package_release_zip_clean_contents(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_eboot = Path(tmp) / "EBOOT.PBP"
            fake_eboot.write_bytes(b"\x00PBP-RELEASE")
            out_zip = Path(tmp) / "release.zip"
            packed = package_release.build_release_zip(output_zip=out_zip, root=ROOT, eboot=fake_eboot)
            self.assertIn("Start-BFBB-Builder.bat", packed)
            self.assertIn("Start-BFBB-Builder.sh", packed)
            self.assertIn("Start-BFBB-Builder.command", packed)
            self.assertIn("tools/web_builder.py", packed)
            self.assertIn("tools/web_builder/index.html", packed)
            self.assertIn("prebuilt/EBOOT.PBP", packed)
            with zipfile.ZipFile(out_zip, "r") as zf:
                names = zf.namelist()
                for name in names:
                    low = name.lower()
                    self.assertFalse(low.endswith((".iso", ".hip", ".hop", ".pmj", ".pss")))
                    self.assertNotIn("agents.md", low)
                    self.assertNotIn("plan.md", low)
                    self.assertNotIn("rwsdk/", low)
                    self.assertNotIn("dolphin/", low)
                    self.assertNotIn("bink/", low)

            with self.assertRaises(ValueError):
                package_release._assert_clean_arcname("data/HB02.HIP")

    def test_package_release_zip_win64_bundle(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            fake_eboot = t / "EBOOT.PBP"
            fake_eboot.write_bytes(b"\x00PBP-RELEASE")
            fake_ru = t / "ru_loc.bin"
            fake_ru.write_bytes(b"RLOC\x03\x00\x00\x00")
            py_dir = t / "py"
            py_dir.mkdir()
            (py_dir / "python.exe").write_bytes(b"MZ")
            (py_dir / "python313._pth").write_text("python313.zip\n.\n", encoding="utf-8")
            ff_dir = t / "ff"
            ff_dir.mkdir()
            ff_exe = ff_dir / "ffmpeg.exe"
            ff_exe.write_bytes(b"MZ-FFMPEG")
            (ff_dir / "FFMPEG-LICENSE.txt").write_text("LGPLv2.1\n", encoding="utf-8")

            out_zip = t / "win64.zip"
            packed = package_release.build_release_zip(
                output_zip=out_zip,
                root=ROOT,
                eboot=fake_eboot,
                ru_loc=fake_ru,
                python_embed=py_dir,
                ffmpeg_bin=ff_exe,
            )
            self.assertIn("prebuilt/ru_loc.bin", packed)
            self.assertIn("python-embed/python.exe", packed)
            self.assertIn("bin/ffmpeg.exe", packed)
            self.assertIn("bin/FFMPEG-LICENSE.txt", packed)
            with zipfile.ZipFile(out_zip, "r") as zf:
                readme = zf.read("README.txt").decode("utf-8")
                self.assertIn("Python and ffmpeg are bundled inside", readme)

    def test_classify_io_error_disconnect_and_disk_full(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            live_dir = t / "out_ok"
            live_dir.mkdir()
            live_iso = t / "game.iso"
            live_iso.write_bytes(b"ISO")
            missing_dir = t / "out_gone"
            missing_iso = t / "iso_gone.iso"

            res_full = web_builder._classify_io_error(
                OSError(errno.ENOSPC, "No space left on device"),
                out_dir=live_dir,
                iso_path=live_iso,
            )
            self.assertIsNotNone(res_full)
            self.assertEqual(res_full[0], "disk_full")

            res_out = web_builder._classify_io_error(
                FileNotFoundError(errno.ENOENT, "No such file or directory"),
                out_dir=missing_dir,
                iso_path=live_iso,
            )
            self.assertIsNotNone(res_out)
            self.assertEqual(res_out[0], "output_drive_disconnected")

            res_iso = web_builder._classify_io_error(
                FileNotFoundError(errno.ENOENT, "No such file or directory"),
                out_dir=live_dir,
                iso_path=missing_iso,
            )
            self.assertIsNotNone(res_iso)
            self.assertEqual(res_iso[0], "iso_disconnected")

    def test_extract_iso9660_fmvs_honors_cancel_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            iso = t / "fmv.iso"
            iso.write_bytes(
                _make_synthetic_iso9660(
                    {"FMV/RWLOGO.PSS": b"A" * 4096, "FMV/SB.PSS": b"B" * 4096}
                )
            )
            calls = 0

            def _cancel_immediately():
                nonlocal calls
                calls += 1
                raise RuntimeError("cancelled-test")

            with self.assertRaisesRegex(RuntimeError, "cancelled-test"):
                convert_fmv_psp._extract_iso9660_fmvs(
                    iso, t / "out", cancel_check=_cancel_immediately
                )
            self.assertGreaterEqual(calls, 1)

    def _make_full_synthetic_env(self, tmp_path: Path) -> tuple[Path, Path, Path]:
        fake_root = tmp_path / "app"
        prebuilt = fake_root / "prebuilt"
        prebuilt.mkdir(parents=True)
        (prebuilt / "EBOOT.PBP").write_bytes(b"\x00PBP-TEST")

        files = {
            "SYSTEM.CNF": b"BOOT2 = cdrom0:\\SLUS_206.80;1\r\n",
            "SB.INI": b"BOOT=HB00\r\nShowMenuOnBoot=1\r\n",
        }
        for a in web_builder.EXPECTED_ARCHIVES:
            files[a] = b"HIPA"
        for f in web_builder.EXPECTED_FMV_NAMES:
            files[f"FMV/{f}"] = b"PSS"
        iso_path = tmp_path / "game.iso"
        iso_path.write_bytes(_make_synthetic_iso9660(files))

        out_dir = tmp_path / "out_psp"
        return fake_root, iso_path, out_dir

    def test_output_disconnect_aborts_pool_immediately(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_root, iso_path, out_dir = self._make_full_synthetic_env(Path(tmp))
            mgr = web_builder.BuildManager(root=fake_root)
            subset = ", ".join(web_builder.EXPECTED_ARCHIVES[:10])
            t0 = time.monotonic()
            with mock.patch.object(
                web_builder, "_convert_archive_worker", _worker_disconnect_for_test
            ):
                mgr.start(
                    {
                        "iso_path": str(iso_path),
                        "output_dir": str(out_dir),
                        "include_fmv": False,
                        "dev_mode": True,
                        "dev_options": {"custom_archives": subset},
                    }
                )
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline:
                    st = mgr.snapshot()
                    if not st["running"]:
                        break
                    time.sleep(0.05)
            elapsed = time.monotonic() - t0
            st = mgr.snapshot()
            self.assertFalse(st["running"], st)
            self.assertEqual(st["status"], "error", st)
            self.assertEqual(st["error_code"], "output_drive_disconnected", st)
            # Must abort immediately rather than waiting 20s per remaining worker task.
            self.assertLess(elapsed, 8.0, f"Pool took too long to abort on disconnect: {elapsed:.2f}s")

    def test_cancel_aborts_active_pool_immediately(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_root, iso_path, out_dir = self._make_full_synthetic_env(Path(tmp))
            mgr = web_builder.BuildManager(root=fake_root)
            subset = ", ".join(web_builder.EXPECTED_ARCHIVES[:10])
            with mock.patch.object(
                web_builder, "_convert_archive_worker", _worker_slow_for_cancel_test
            ):
                mgr.start(
                    {
                        "iso_path": str(iso_path),
                        "output_dir": str(out_dir),
                        "include_fmv": False,
                        "dev_mode": True,
                        "dev_options": {"custom_archives": subset},
                    }
                )
                # Wait until the worker pool is running.
                wait_start = time.monotonic() + 5.0
                while time.monotonic() < wait_start:
                    st = mgr.snapshot()
                    if st["stage"] == "convert":
                        break
                    time.sleep(0.05)
                time.sleep(0.3)
                t_cancel = time.monotonic()
                self.assertTrue(mgr.cancel())
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline:
                    st = mgr.snapshot()
                    if not st["running"]:
                        break
                    time.sleep(0.05)
                cancel_elapsed = time.monotonic() - t_cancel
            st = mgr.snapshot()
            self.assertFalse(st["running"], st)
            self.assertFalse(st["cancelling"], st)
            self.assertEqual(st["status"], "cancelled", st)
            self.assertEqual(st["stage"], "cancelled", st)
            self.assertIsNone(st["error"], st)
            self.assertLess(cancel_elapsed, 6.0, f"Cancel took too long: {cancel_elapsed:.2f}s")

    def test_output_disconnect_detected_while_workers_busy(self):
        """Even if workers are still busy on CPU, losing output_dir stops the pool within ~1-2s."""
        with tempfile.TemporaryDirectory() as tmp:
            fake_root, iso_path, out_dir = self._make_full_synthetic_env(Path(tmp))
            mgr = web_builder.BuildManager(root=fake_root)
            subset = ", ".join(web_builder.EXPECTED_ARCHIVES[:10])
            with mock.patch.object(
                web_builder, "_convert_archive_worker", _worker_slow_for_cancel_test
            ):
                mgr.start(
                    {
                        "iso_path": str(iso_path),
                        "output_dir": str(out_dir),
                        "include_fmv": False,
                        "dev_mode": True,
                        "dev_options": {"custom_archives": subset},
                    }
                )
                wait_start = time.monotonic() + 5.0
                while time.monotonic() < wait_start:
                    if mgr.snapshot()["stage"] == "convert":
                        break
                    time.sleep(0.05)
                # Simulate USB drive disappearing while all workers are busy converting on CPU.
                shutil.rmtree(out_dir, ignore_errors=True)
                t_drop = time.monotonic()
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline:
                    if not mgr.snapshot()["running"]:
                        break
                    time.sleep(0.05)
                drop_elapsed = time.monotonic() - t_drop
            st = mgr.snapshot()
            self.assertFalse(st["running"], st)
            self.assertEqual(st["status"], "error", st)
            self.assertEqual(st["error_code"], "output_drive_disconnected", st)
            self.assertLess(drop_elapsed, 5.0, f"Disconnect detection took too long: {drop_elapsed:.2f}s")

    def test_incremental_cache_reuses_archives_and_fmvs_and_invalidates(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_root, iso_path, out_dir = self._make_full_synthetic_env(Path(tmp))
            mgr = web_builder.BuildManager(root=fake_root)
            subset = "BOOT.HIP, FONT.HIP, PLAT.HIP"

            def run_once(payload: dict) -> dict:
                mgr.start(payload)
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline:
                    st = mgr.snapshot()
                    if not st["running"]:
                        return st
                    time.sleep(0.05)
                self.fail("BuildManager timed out")

            base_payload = {
                "iso_path": str(iso_path),
                "output_dir": str(out_dir),
                "include_fmv": True,
                "dev_mode": True,
                "dev_options": {"custom_archives": subset},
            }

            # 1. Cold build converts 3 archives and 9 FMVs.
            with mock.patch.object(web_builder, "_convert_archive_worker", _worker_fast_for_cache_test), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", _worker_fmv_fast_for_cache_test), \
                 mock.patch.object(web_builder, "find_ffmpeg_optional", return_value="/usr/bin/ffmpeg"):
                st1 = run_once(base_payload)
            self.assertEqual(st1["status"], "done", st1)
            self.assertEqual(st1["summary"]["archives_converted"], 3)
            self.assertEqual(st1["summary"]["archives_cached"], 0)
            self.assertEqual(st1["summary"]["fmvs_converted"], 9)
            self.assertEqual(st1["summary"]["fmvs_cached"], 0)

            # 2. Warm rebuild reuses ALL 3 archives and ALL 9 FMVs without invoking workers or ffmpeg.
            with mock.patch.object(web_builder, "_convert_archive_worker", side_effect=AssertionError("archive worker should not run")), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", side_effect=AssertionError("fmv worker should not run")), \
                 mock.patch.object(web_builder, "find_ffmpeg_optional", return_value=None):
                st2 = run_once(base_payload)
            self.assertEqual(st2["status"], "done", st2)
            self.assertEqual(st2["summary"]["archives_converted"], 3)
            self.assertEqual(st2["summary"]["archives_cached"], 3)
            self.assertEqual(st2["summary"]["fmvs_converted"], 9)
            self.assertEqual(st2["summary"]["fmvs_cached"], 9)

            # 2b. Touching FMV mtime (FAT32 2s drift) still hits FMV cache via SHA-256;
            # partial 1-archive rebuild preserves manifest cache entries for the other archives.
            one_fmv = next((out_dir / "FMV").glob("*.pmj"))
            import os as _os
            _os.utime(one_fmv, (one_fmv.stat().st_atime, one_fmv.stat().st_mtime - 60))
            partial_payload = json.loads(json.dumps(base_payload))
            partial_payload["dev_options"]["custom_archives"] = "BOOT.HIP"
            partial_payload["include_fmv"] = False
            with mock.patch.object(web_builder, "_convert_archive_worker", side_effect=AssertionError("archive worker should not run")):
                st2b = run_once(partial_payload)
            self.assertEqual(st2b["status"], "done", st2b)
            self.assertEqual(st2b["summary"]["archives_cached"], 1)

            # Full subset again: all 3 archives & all 9 FMVs (including touched mtime) still cached!
            with mock.patch.object(web_builder, "_convert_archive_worker", side_effect=AssertionError("archive worker should not run")), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", side_effect=AssertionError("fmv worker should not run")):
                st2c = run_once(base_payload)
            self.assertEqual(st2c["status"], "done", st2c)
            self.assertEqual(st2c["summary"]["archives_cached"], 3)
            self.assertEqual(st2c["summary"]["fmvs_cached"], 9)

            # 3. Deleting 1 archive re-converts only that 1 archive while keeping the other 2 + 9 FMVs cached.
            (out_dir / "FONT.HIP").unlink()
            with mock.patch.object(web_builder, "_convert_archive_worker", _worker_fast_for_cache_test), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", side_effect=AssertionError("fmv worker should not run")):
                st3 = run_once(base_payload)
            self.assertEqual(st3["status"], "done", st3)
            self.assertEqual(st3["summary"]["archives_cached"], 2)
            self.assertEqual(st3["summary"]["fmvs_cached"], 9)
            self.assertTrue((out_dir / "FONT.HIP").is_file())

            # 4. Changing a single archive's converter flags or converter code_sig invalidates cache automatically.
            strip_payload = json.loads(json.dumps(base_payload))
            strip_payload["dev_options"]["strip_sram"] = True
            with mock.patch.object(web_builder, "_convert_archive_worker", _worker_fast_for_cache_test), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", side_effect=AssertionError("fmv worker should not run")):
                st_flags = run_once(strip_payload)
            self.assertEqual(st_flags["status"], "done", st_flags)
            self.assertEqual(st_flags["summary"]["archives_cached"], 0)
            self.assertEqual(st_flags["summary"]["fmvs_cached"], 9)

            with mock.patch.object(web_builder, "_converter_code_sig", return_value="deadbeef00000001"), \
                 mock.patch.object(web_builder, "_convert_archive_worker", _worker_fast_for_cache_test), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", _worker_fmv_fast_for_cache_test), \
                 mock.patch.object(web_builder, "find_ffmpeg_optional", return_value="/usr/bin/ffmpeg"):
                st_code = run_once(strip_payload)
            self.assertEqual(st_code["status"], "done", st_code)
            self.assertEqual(st_code["summary"]["archives_cached"], 0)
            self.assertEqual(st_code["summary"]["fmvs_cached"], 0)

            # 5. force_reconvert bypasses all caches even when nothing changed.
            force_payload = json.loads(json.dumps(base_payload))
            force_payload["dev_options"]["force_reconvert"] = True
            with mock.patch.object(web_builder, "_convert_archive_worker", _worker_fast_for_cache_test), \
                 mock.patch.object(web_builder, "_convert_fmv_worker", _worker_fmv_fast_for_cache_test), \
                 mock.patch.object(web_builder, "find_ffmpeg_optional", return_value="/usr/bin/ffmpeg"):
                st4 = run_once(force_payload)
            self.assertEqual(st4["status"], "done", st4)
            self.assertEqual(st4["summary"]["archives_cached"], 0)
            self.assertEqual(st4["summary"]["fmvs_cached"], 0)

    def test_posix_launchers_have_lf_and_executable_zip_mode(self):
        for rel in ("Start-BFBB-Builder.sh", "Start-BFBB-Builder.command"):
            raw = (ROOT / rel).read_bytes()
            self.assertNotIn(b"\r", raw, f"{rel} must use LF line endings for Linux/macOS")
            self.assertTrue(raw.startswith(b"#!/usr/bin/env sh\n"))

        with tempfile.TemporaryDirectory() as tmp:
            fake_eboot = Path(tmp) / "EBOOT.PBP"
            fake_eboot.write_bytes(b"\x00PBP-RELEASE")
            out_zip = Path(tmp) / "release.zip"
            package_release.build_release_zip(output_zip=out_zip, root=ROOT, eboot=fake_eboot)
            with zipfile.ZipFile(out_zip, "r") as zf:
                for rel in ("Start-BFBB-Builder.sh", "Start-BFBB-Builder.command"):
                    self.assertNotIn(b"\r", zf.read(rel))
                    mode = (zf.getinfo(rel).external_attr >> 16) & 0o777
                    self.assertEqual(mode, 0o755, f"{rel} should be 0755 in release zip")


if __name__ == "__main__":
    unittest.main()
