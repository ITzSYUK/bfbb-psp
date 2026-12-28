#!/usr/bin/env python3
"""Discover PS2 scene pairs, convert with the common converter, smoke in PPSSPP.

Converted game assets stay in data/private. Reports retain the binary, logs and
local evidence references. Loading is not evidence of PSP hardware acceptance.
"""
from __future__ import annotations

import argparse
from datetime import datetime
import hashlib
import json
import math
from pathlib import Path
import re
import shutil
import subprocess
import sys

try:
    from . import convert_hip_psp as converter, ps2_iso
except ImportError:
    import convert_hip_psp as converter
    import ps2_iso

ROOT = Path(__file__).resolve().parents[1]
SHARED = ["FONT.HIP", "BOOT.HIP", "PLAT.HIP", "MN/MNU3.HIP", "MN/MNU3.HOP",
          "MN/MNU4.HIP", "MN/MNU5.HIP", "SP/SPSB.HOP", "SP/SPPA.HOP", "SP/SPSC.HOP"]


def discover_scenes(index: dict) -> list[str]:
    """Include unusual scene IDs; exclude menu and character packages explicitly."""
    return sorted(path[3:7] for path in index
                  if re.fullmatch(r"[A-Z0-9]{2}/[A-Z0-9]{4}\.HIP", path)
                  and path[:2] not in ("MN", "SP")
                  and path[3:5] == path[:2] and path[:-3] + "HOP" in index)


def scene_archives(scene: str) -> list[str]:
    if not re.fullmatch(r"[A-Z0-9]{4}", scene):
        raise ValueError(f"Invalid scene ID: {scene}")
    return [f"{scene[:2]}/{scene}.{ext}" for ext in ("HIP", "HOP")]


def write_json(path: Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(value, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def convert_archive(iso: Path, index: dict, name: str, cache: Path, verify: bool) -> dict:
    raw = ps2_iso.read_iso_file(iso, index, name)
    source_hash = hashlib.sha256(raw).hexdigest()
    dst = cache / name
    manifest_path = cache / (name + ".json")
    if dst.is_file() and manifest_path.is_file():
        saved = json.loads(manifest_path.read_text(encoding="utf-8"))
        if (saved.get("source_sha256") == source_hash
                and saved.get("converter_sha256") == CONVERTER_HASH
                and (not verify or saved.get("determinism_verified") is True)
                and hashlib.sha256(dst.read_bytes()).hexdigest() == saved.get("sha256")):
            return saved
    blob, stats = converter.convert_hip_bytes(raw, strip_sram=True)
    if verify:
        second, _ = converter.convert_hip_bytes(raw, strip_sram=True)
        if blob != second:
            raise ValueError(f"Non-deterministic conversion: {name}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(blob)
    stats.update(source_sha256=source_hash, converter_sha256=CONVERTER_HASH,
                 determinism_verified=verify)
    write_json(manifest_path, stats)
    return stats


def converter_hash() -> str:
    digest = hashlib.sha256()
    digest.update(b"scene-smoke-cache-v2")
    for name in ("convert_hip_psp.py", "ps2_geometry.py", "ps2_texture.py", "hip.py", "rw_stream.py"):
        digest.update((ROOT / "tools" / name).read_bytes())
    return digest.hexdigest()


CONVERTER_HASH = converter_hash()


def inspect_run(report: Path) -> dict:
    """Record observations without claiming that sampled collisions prove traversal."""
    diag = (report / "diagnostic.log").read_text(encoding="utf-8", errors="replace")
    loaded = next((line for line in diag.splitlines() if "Stage 2 scene loaded:" in line), "")
    samples = [line for line in diag.splitlines() if "Stage 3 GU frame=" in line]
    result = {"scene_load": loaded, "frame_samples": samples,
              "screenshot": str(report / "screenshot.png") if (report / "screenshot.png").is_file() else None,
              "memory_probes": [line for line in diag.splitlines() if line.startswith("MemoryProbe:")]}
    result["input_replay_started"] = "InputReplay: start steps=" in diag
    result["input_replay_valid"] = (result["input_replay_started"] and
                                    "InputReplay: invalid" not in diag and
                                    "InputReplay: cancelled" not in diag)
    result["review_flags"] = []
    positions = []
    contacts = []
    for line in samples:
        position = re.search(r"player=\(([^)]+)\)", line)
        if position:
            values = [float(value) for value in position[1].split(",")]
            if len(values) != 3 or not all(math.isfinite(value) for value in values):
                result["review_flags"].append("non-finite or invalid sampled player position")
            else:
                positions.append(values)
        contact = re.search(r"c0=0x([0-9A-F]+)", line)
        if contact:
            contacts.append(int(contact[1], 16))
    result["sampled_positions"] = positions
    result["sampled_contact_flags"] = contacts
    result["control_enabled_sample"] = any("ctrlOff=0x0)" in line for line in samples)
    if not samples:
        result["review_flags"].append("no GU/player/collision samples")
    elif not result["control_enabled_sample"]:
        result["review_flags"].append("control disabled in all samples; extend past intro before movement check")
    if not result["screenshot"]:
        result["review_flags"].append("no screenshot")
    return result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ps2-iso", type=Path, default=converter.DEFAULT_PS2_ISO)
    parser.add_argument("--scenes", nargs="+", help="Default: all discovered scene pairs")
    parser.add_argument("--inventory-only", action="store_true")
    parser.add_argument("--verify-determinism", action="store_true")
    parser.add_argument("--frames", type=int, default=180)
    parser.add_argument("--timeout", type=float, default=90)
    parser.add_argument("--graphics", choices=("software", "directx11", "opengl", "vulkan"), default="software")
    parser.add_argument("--eboot", type=Path, default=ROOT / "build/psp/port/release/EBOOT.PBP")
    parser.add_argument("--input-replay", type=Path, help="Ordinary PSP input CSV; default: neutral input")
    parser.add_argument("--cache-dir", type=Path, default=ROOT / "data/private/stage5-scene-smoke")
    parser.add_argument("--report-dir", type=Path)
    args = parser.parse_args(argv)
    if args.frames < 60 or args.timeout <= 0:
        parser.error("--frames must be >=60 and --timeout positive")
    if args.input_replay is not None and not args.input_replay.is_file():
        parser.error("--input-replay file does not exist")
    index = ps2_iso.read_iso_index(args.ps2_iso)
    discovered = discover_scenes(index)
    scenes = [s.upper() for s in args.scenes] if args.scenes else discovered
    if any(s not in discovered for s in scenes):
        parser.error("Unknown or incomplete scene pair")
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    report = args.report_dir or ROOT / "reports/stage5" / stamp
    report.mkdir(parents=True, exist_ok=False)
    summary = {"schema": 1, "environment": "PC conversion + PPSSPP; not PSP hardware",
               "discovered_scenes": discovered, "requested_scenes": scenes,
               "frames": args.frames, "graphics": args.graphics,
               "limitations": ["No traversal, quests, transitions or hardware acceptance checked.",
                               "Screenshots and collision/player samples require individual review.",
                               "HB00/PG12 are retained as scene candidates, not assumed playable levels.",
                               "SRAM audio stripped; audio playback not tested."], "results": []}
    write_json(report / "summary.json", summary)
    print(f"Scenes ({len(discovered)}): {' '.join(discovered)}", flush=True)
    if args.inventory_only:
        return 0
    if not args.eboot.is_file():
        parser.error("EBOOT does not exist")
    summary["eboot_sha256"] = hashlib.sha256(args.eboot.read_bytes()).hexdigest()
    # Freeze the binary so a separate local build cannot change a batch midway.
    frozen_eboot = report / "EBOOT.PBP"
    shutil.copy2(args.eboot, frozen_eboot)
    build_info = args.eboot.parent / "build-info.json"
    if build_info.is_file():
        shutil.copy2(build_info, report / "build-info.json")
    replay = report / "input-replay.csv"
    if args.input_replay is not None:
        shutil.copy2(args.input_replay, replay)
    else:
        replay.write_text("# loop=0\nduration_us,buttons,stick_x,stick_y\n120000000,0,0,0\n", encoding="utf-8")
    summary["input_replay_sha256"] = hashlib.sha256(replay.read_bytes()).hexdigest()
    cache = args.cache_dir / "archives"
    for name in SHARED:
        convert_archive(args.ps2_iso, index, name, cache, args.verify_determinism)
    ini = ps2_iso.read_iso_file(args.ps2_iso, index, "SB.INI")
    for scene in scenes:
        row = {"scene": scene, "status": "started", "visual_review": "pending",
               "collision_spawn_review": "pending", "playthrough": "not tested"}
        summary["results"].append(row)
        write_json(report / "summary.json", summary)
        print(f"{scene}: converting/loading", flush=True)
        try:
            names = SHARED + scene_archives(scene)
            row["archives"] = {name: convert_archive(args.ps2_iso, index, name, cache, args.verify_determinism)
                               for name in scene_archives(scene)}
            # A separate per-run dataset keeps existing converted_psp and prior runs intact.
            data = args.cache_dir / "runs" / stamp / scene
            data.mkdir(parents=True, exist_ok=False)
            for name in names:
                target = data / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(cache / name, target)
            (data / "SB.INI").write_bytes(converter.patch_sb_ini(ini, boot_scene=scene, show_menu=0))
            cmd = [sys.executable, str(ROOT / "tools/run_port_ppsspp.py"), "--smoke",
                   "--smoke-frames", str(args.frames), "--timeout", str(args.timeout),
                   "--graphics", args.graphics, "--data-dir", str(data),
                   "--boot-scene", scene, "--show-menu", "0", "--eboot", str(frozen_eboot),
                   "--input-replay", str(replay)]
            result = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
            (report / f"{scene}.log").write_text(result.stdout + result.stderr, encoding="utf-8")
            row["returncode"] = result.returncode
            match = re.search(r"^PPSSPP report: (.+)$", result.stdout, re.MULTILINE)
            if match:
                run_path = Path(match[1].strip())
                run = json.loads((run_path / "run.json").read_text(encoding="utf-8"))
                row.update(report=str(run_path), smoke_ok=run["smoke_ok"],
                           memory_cpu_faults=run["memory_cpu_faults"],
                           memory_cpu_fault_count=run.get("memory_cpu_fault_count", len(run["memory_cpu_faults"])),
                           completed_frames=run["completed_frames"],
                           loaded_scenes=run["loaded_scenes"])
                row["eboot_sha256"] = run["eboot_sha256"]
                if row["eboot_sha256"] != summary["eboot_sha256"]:
                    row["smoke_ok"] = False
                row["observations"] = inspect_run(run_path)
                if not row["observations"]["input_replay_valid"]:
                    row["smoke_ok"] = False
            row["status"] = "smoke_pass" if result.returncode == 0 and row.get("smoke_ok") else "smoke_failed"
            if result.returncode == 2 or not match:
                row["status"] = "launch_blocked"
        except (OSError, ValueError, RuntimeError) as error:
            row.update(status="conversion_or_launch_failed", error=str(error))
        write_json(report / "summary.json", summary)
        print(f"{scene}: {row['status']}", flush=True)
        if row["status"] == "launch_blocked":
            print("Launch precondition failed; remaining scenes were not attempted.", flush=True)
            break
    print(f"Summary: {report / 'summary.json'}", flush=True)
    return int(any(row["status"] != "smoke_pass" for row in summary["results"]))


if __name__ == "__main__":
    raise SystemExit(main())
