#!/usr/bin/env python3
"""Launch the native C++ BFBB PSP port EBOOT.PBP in local PPSSPP and archive logs.

Supports interactive mode (default, exits when user presses SELECT/START/HOME or closes PPSSPP)
and --smoke mode (places autoexit.txt alongside EBOOT.PBP, waits for clean shutdown in
diagnostic.log, then closes PPSSPP automatically).

If --data-dir is given (or data/private/converted_psp exists and --no-data is not set),
stages the converted PSP HIP/HOP/INI dataset beside EBOOT.PBP for Stage 2+ verification.
"""

from __future__ import annotations

import argparse
import base64
from datetime import datetime
import hashlib
import json
import math
import os
import re
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[1]
EMULATOR = ROOT / "external/emulators/ppsspp-2.0/app"
DEFAULT_DATA_DIR = ROOT / "data/private/converted_psp"


def assess_smoke(diag: str, emulator: str, *, has_data: bool,
                 expected_scene: str | None = None, expected_scenes: list[str] | None = None) -> dict:
    """Check the requested scene and faults even when PPSSPP ignores bad reads."""
    scenes = re.findall(r"Stage 2 scene loaded: scene=([A-Z0-9]{4})", diag)
    completed = re.findall(r"Stage 2 autoexit: zGameLoop completed (\d+) frames cleanly on ([A-Z0-9]{4})", diag)
    faults = [line for line in emulator.splitlines() if re.search(
        r"E\[(?:CPU|JIT|MEMMAP)\]|MemFault|Invalid (?:read|write)|Jit crash|JIT.*(?:error|failed)|CPU.*(?:exception|invalid address)",
        line, re.IGNORECASE)]
    clean = "shutdown; tracked_live=0 " in diag
    reached = "zMain reached boot.HIP load" in diag
    wanted = [s.upper() for s in expected_scenes] if expected_scenes else None
    scene_ok = bool(scenes) and (scenes == wanted if wanted else expected_scene is None or scenes[0] == expected_scene.upper())
    final_scene = wanted[-1] if wanted else expected_scene.upper() if expected_scene else None
    loop_ok = bool(completed) and (final_scene is None or completed[-1][1] == final_scene)
    return {"loaded_scenes": scenes, "completed_frames": int(completed[-1][0]) if completed else 0,
            "memory_cpu_faults": faults[:20], "memory_cpu_fault_count": len(faults), "stage2_scene_loaded": scene_ok,
            "stage2_gameloop_completed": loop_ok, "application_clean_exit": clean,
            "zmain_reached_boot_hip": reached,
            "smoke_ok": clean and not faults and (scene_ok and loop_ok if has_data else reached)}


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def link_or_copy(src: Path, dst: Path) -> None:
    """Hardlink immutable assets on the same filesystem, falling back to copy."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def stage_data_dir(data_dir: Path, game_dir: Path) -> list[str]:
    staged: list[str] = []
    for p in sorted(data_dir.rglob("*")):
        if not p.is_file():
            continue
        rel = p.relative_to(data_dir)
        name_lower = rel.name.lower()
        if name_lower == "manifest.json":
            continue
        dst = game_dir / rel
        if name_lower == "sb.ini":
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, dst)
        else:
            link_or_copy(p, dst)
        staged.append(rel.as_posix())
    return staged


def cleanup_game_dir(game_dir: Path, *, retries: int = 10, delay: float = 0.25) -> bool:
    """Remove a temporary port-* staging directory, retrying brief Windows handle locks."""
    if not game_dir.exists():
        return True
    if not game_dir.is_dir() or not game_dir.name.startswith("port-"):
        return False
    last_err: OSError | None = None
    for attempt in range(max(1, retries)):
        try:
            shutil.rmtree(game_dir)
            return True
        except FileNotFoundError:
            return True
        except OSError as exc:
            last_err = exc
            if attempt + 1 < retries:
                time.sleep(delay)
    print(f"WARNING: failed to remove temporary game dir {game_dir}: {last_err}", file=sys.stderr)
    return False


def stop_wsl_emulator(executable: str, eboot: str) -> None:
    """WSL terminate() only kills its interop wrapper. Stop our exact Windows game."""
    def ps_string(value: str) -> str:
        return "'" + value.replace("'", "''") + "'"
    script = ("Get-CimInstance Win32_Process -Filter \"Name='PPSSPPWindows64.exe'\" | "
              "Where-Object { $_.ExecutablePath -eq " + ps_string(executable) +
              " -and $_.CommandLine.Contains(" + ps_string(eboot) + ") } | "
              "ForEach-Object { Stop-Process -Id $_.ProcessId -ErrorAction Stop }")
    encoded = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    subprocess.run(["/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe",
                    "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded],
                   capture_output=True, check=True, timeout=20)


def emulator_is_running(executable: str, *, wsl: bool) -> bool:
    # Independent portable copies have independent settings/memsticks. Only
    # refuse another process using this exact executable, never unrelated copies.
    quoted = "'" + executable.replace("'", "''") + "'"
    script = ("@(Get-CimInstance Win32_Process -Filter \"Name='PPSSPPWindows64.exe'\" | "
              "Where-Object { $_.ExecutablePath -eq " + quoted + " }).Count")
    encoded = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    powershell = "/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe" if wsl else "powershell.exe"
    result = subprocess.run([powershell, "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded],
                            capture_output=True, check=True, timeout=20)
    return int(result.stdout.strip() or b"0") > 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("debug", "release"), default="release")
    parser.add_argument("--emulator-dir", type=Path, default=None,
                        help="Independent portable PPSSPP directory (executable, assets and memstick)")
    parser.add_argument("--smoke", action="store_true", help="Automated smoke test with autoexit.txt")
    parser.add_argument("--no-diagnostics", action="store_true",
                        help="Run in Player Mode without diagnostics.txt (verifies 0 log files created)")
    parser.add_argument("--trace-dialogue", action="store_true", help="Log player speech and Talk animation state")
    parser.add_argument("--trace-cutscene", action="store_true", help="Log cutscene time, elapsed time and streaming pauses")
    parser.add_argument("--legacy-cutscene-clock", action="store_true", help="Use the former smoothed game dt for a cutscene clock comparison")
    parser.add_argument("--trace-file-io", action="store_true", help="Log async file completions on the game thread (diagnostic I/O overhead)")
    parser.add_argument("--capture-audio", action="store_true", help="Capture up to 180s of mixed PCM to the local report")
    parser.add_argument("--trace-audio", action="store_true", help="Trace sound requests, mixer eviction and natural completion (diagnostic overhead)")
    parser.add_argument("--profile-render", action="store_true",
                        help="Sample detailed skin stages every 30 GU frames (diagnostic overhead)")
    parser.add_argument("--profile-vram-bypass", action="store_true", help="Profile regular textures from main RAM")
    parser.add_argument("--profile-hide-alpha-bucket", action="store_true", help="Profile without the model alpha draw pass")
    parser.add_argument("--legacy-skin-submit", action="store_true", help="Use expanded eight-weight skin batches for same-EBOOT A/B")
    parser.add_argument("--no-ge-batch", action="store_true", help="Publish GE stall after every draw (same EBOOT)")
    parser.add_argument("--ge-kick", type=str, default=None,
                        help="GE kick policy marker (gekick.txt): finish, after-env, or '<first> [batch]'")
    parser.add_argument("--no-ge-cache", action="store_true", help="Use SDK uncached command-list writes (same EBOOT)")
    parser.add_argument("--no-world-strips", action="store_true", help="Use original static-world triangle lists (same EBOOT)")
    parser.add_argument("--no-room-cull", action="store_true", help="Disable enclosed-room culling (same EBOOT A/B)")
    parser.add_argument("--no-occluder-cull", action="store_true", help="Disable software occluder culling (same EBOOT A/B)")
    parser.add_argument("--env-groups", action=argparse.BooleanOptionalAction, default=None,
                        help="Override grouped frustum/occluder culling of static JSP atomics")
    parser.add_argument("--early-prop-lod", action=argparse.BooleanOptionalAction, default=None,
                        help="Override earlier low-detail LOD selection on distant rigid props")
    parser.add_argument("--subpixel-props", action=argparse.BooleanOptionalAction, default=None,
                        help="Override render-only culling of tiny static props")
    parser.add_argument("--no-vram-retry-cache", action="store_true", help="Repeat failed EDRAM allocation searches (same EBOOT A/B)")
    parser.add_argument("--kitchen-portals", action=argparse.BooleanOptionalAction, default=True,
                        help="Enable HB02 kitchen visibility culling (default: enabled)")
    parser.add_argument("--profile-effects", action="store_true", help="Collect per-frame particle and portal counters")
    parser.add_argument("--indexed-sprites", action=argparse.BooleanOptionalAction, default=True,
                        help="Use indexed submission for GU-safe ordinary particles (default: enabled)")
    parser.add_argument("--shadow-bounds", action=argparse.BooleanOptionalAction, default=True,
                        help="Reject surface triangles outside the shadow footprint (default: enabled)")
    parser.add_argument("--hide-effect", action="append", default=[], choices=("mist", "robot-smoke", "sparkles"),
                        help="Skip rendering one effect while retaining its simulation (repeatable)")
    parser.add_argument("--draw-distance", type=str, default=None,
                        help="World render cap: fixed '80' or adaptive range '60-80' (40..160 units)")
    parser.add_argument("--mipmap-mode", choices=("trilinear", "bilinear", "off"), default=None,
                        help="Diagnostic mipmap mode marker (default: trilinear)")
    parser.add_argument("--no-vram-mips", action="store_true",
                        help="Disable TBP1..2 upload into EDRAM VramCache (keep TBP0-only in VRAM for A/B)")
    parser.add_argument("--no-vfpu", action="store_true",
                        help="Disable safe 16B-aligned Allegrex VFPU math (vfpu-off.txt for A/B)")
    parser.add_argument("--no-async-present", action="store_true",
                        help="Disable async CPU/GE frame presentation overlap (async-present-off.txt for A/B)")
    parser.add_argument("--triple-buffer", action="store_true",
                        help="(Default ON) 3-buffer EDRAM display ring; kept for backward compatibility")
    parser.add_argument("--no-triple-buffer", action="store_true",
                        help="Disable 3-buffer EDRAM display ring (triple-buffer-off.txt for A/B)")
    parser.add_argument("--no-me", action="store_true",
                        help="Disable Media Engine audio offload (me-off.txt for A/B)")
    parser.add_argument("--me-cpu-job", action="store_true",
                        help="Run iAudio ME-job branch on main CPU (me-cpu-job.txt A/B)")
    parser.add_argument("--control-api-port", type=int, default=None,
                        help="Enable the loopback PPSSPP controller API for this session")
    parser.add_argument("--emulated-cpu-mhz", type=int, choices=(333, 383), default=None,
                        help="Override CPU speed in an isolated session config")
    parser.add_argument("--smoke-frames", type=int, default=60, help="Frame count in --smoke mode (default: 60)")
    parser.add_argument("--smoke-seconds", type=int, default=None,
                        help="Exit cleanly after this many emulated seconds (10..3600)")
    parser.add_argument("--input-replay", type=Path, default=None,
                        help="Optional ordinary PSP controller CSV for a reproducible route")
    parser.add_argument("--eboot", type=Path, default=None, help="Explicit baseline EBOOT for comparison")
    parser.add_argument("--timeout", type=float, default=45.0, help="Timeout seconds in --smoke mode")
    parser.add_argument("--data-dir", type=Path, default=None, help="Directory with converted PSP HIP/HOP + SB.INI")
    parser.add_argument("--fmv-dir", type=Path, default=None, help="Optional directory with PMJ1 .pmj files to stage into FMV/")
    parser.add_argument("--ru-loc", type=Path, default=None, help="Optional ru_loc.bin Russian localization bundle to stage beside EBOOT.PBP")
    parser.add_argument("--lang", choices=("en", "ru"), default=None, help="Pre-seed quickmenu.cfg with language=en or language=ru")
    parser.add_argument("--fmv-shot", action="store_true", help="Enable fmvshot.txt to dump one decoded TGA/PNG per played FMV")
    parser.add_argument("--no-data", action="store_true", help="Run without HIP/HOP data (Stage 1 fallback check)")
    parser.add_argument("--graphics", choices=("directx11", "opengl", "vulkan", "software"), default="directx11",
                        help="PPSSPP graphics backend (use 'software' for exact VRAM screenshot readback)")
    parser.add_argument("--boot-scene", default=None, help="Temporarily override BOOT= in staged SB.INI (e.g. HB01, JF01)")
    parser.add_argument("--expect-scenes", nargs="+", help="Require this exact ordered sequence of linked game scenes")
    parser.add_argument("--show-menu", type=int, choices=(0, 1), default=None, help="Temporarily override ShowMenuOnBoot in staged SB.INI")
    parser.add_argument("--keep-game-dir", action="store_true",
                        help="Keep temporary memstick/PSP/GAME/port-* directory after exit for manual inspection")
    args = parser.parse_args(argv)
    if args.draw_distance is not None:
        raw_dd = args.draw_distance.strip()
        m_dd = re.fullmatch(
            r"([+-]?(?:\d+(?:\.\d*)?|\.\d+))(?:\s*(?:-|\.\.|,)\s*([+-]?(?:\d+(?:\.\d*)?|\.\d+)))?",
            raw_dd,
        )
        if not m_dd:
            parser.error("--draw-distance must be a number (e.g. 80) or range (e.g. 60-80) between 40 and 160")
        lo = float(m_dd.group(1))
        hi = float(m_dd.group(2)) if m_dd.group(2) is not None else lo
        if not (math.isfinite(lo) and math.isfinite(hi) and 40.0 <= lo <= hi <= 160.0):
            parser.error("--draw-distance values must satisfy 40 <= min <= max <= 160")
    if args.expect_scenes:
        args.expect_scenes = [s.upper() for s in args.expect_scenes]
        if any(not re.fullmatch(r"[A-Z0-9]{4}", s) for s in args.expect_scenes):
            parser.error("--expect-scenes requires four-character scene IDs")
        if args.boot_scene and args.boot_scene.upper() != args.expect_scenes[0]:
            parser.error("--expect-scenes must start with --boot-scene")
    if args.smoke_seconds is not None:
        if not 10 <= args.smoke_seconds <= 3600:
            parser.error("--smoke-seconds must be 10..3600")
        args.smoke = True
        args.timeout = max(args.timeout, args.smoke_seconds + 45)
    if args.input_replay is not None and not args.input_replay.is_file():
        parser.error("--input-replay file does not exist")
    if args.control_api_port is not None and not 1024 <= args.control_api_port <= 65535:
        parser.error("--control-api-port must be between 1024 and 65535")

    emulator = args.emulator_dir.resolve() if args.emulator_dir else EMULATOR
    executable = emulator / "PPSSPPWindows64.exe"
    source = ROOT / "build" / "psp" / "port" / args.mode
    eboot = source / "EBOOT.PBP"
    if args.eboot is not None:
        eboot = args.eboot.resolve()
        source = eboot.parent
    if not executable.is_file():
        print(f"ERROR: PPSSPP not found at {executable}", file=sys.stderr)
        return 2
    if not eboot.is_file():
        print(f"ERROR: EBOOT.PBP not found at {eboot}. Build first with tools/build_port.py.", file=sys.stderr)
        return 2

    data_dir: Path | None = None
    if not args.no_data:
        cand = args.data_dir if args.data_dir is not None else DEFAULT_DATA_DIR
        if cand.is_dir() and (cand / "BOOT.HIP").is_file():
            data_dir = cand
        elif args.data_dir is not None:
            print(f"ERROR: --data-dir {cand} does not contain BOOT.HIP", file=sys.stderr)
            return 2

    wsl = sys.platform.startswith("linux") and bool(os.environ.get("WSL_DISTRO_NAME"))
    if sys.platform != "win32" and not wsl:
        print("ERROR: PPSSPP launch requires Windows x64 or WSL.", file=sys.stderr)
        return 2

    def win_path(p: Path) -> str:
        return subprocess.check_output(["wslpath", "-w", str(p)], text=True).strip() if wsl else str(p)

    if emulator_is_running(win_path(executable), wsl=wsl):
        print(f"ERROR: This PPSSPP executable is already running: {executable}", file=sys.stderr)
        return 2

    stamp = datetime.now().astimezone().strftime("%Y%m%d-%H%M%S-%f")
    run_id = f"port-{args.mode}-{stamp}"
    report = ROOT / "reports/ppsspp" / run_id
    game = emulator / "memstick/PSP/GAME" / run_id
    game.mkdir(parents=True, exist_ok=False)
    report.mkdir(parents=True, exist_ok=False)

    shutil.copy2(eboot, game / "EBOOT.PBP")
    if (source / "build-info.json").is_file():
        shutil.copy2(source / "build-info.json", game / "build-info.json")
    staged_files: list[str] = []
    if data_dir is not None:
        staged_files = stage_data_dir(data_dir, game)
        if (args.boot_scene or args.show_menu is not None) and (game / "SB.INI").is_file():
            sys.path.insert(0, str(ROOT / "tools"))
            import convert_hip_psp
            raw_ini = (game / "SB.INI").read_bytes()
            (game / "SB.INI").write_bytes(
                convert_hip_psp.patch_sb_ini(raw_ini, boot_scene=args.boot_scene, show_menu=args.show_menu)
            )
    if args.smoke:
        marker = (f"seconds={args.smoke_seconds}\n" if args.smoke_seconds is not None else
                  f"{args.smoke_frames}\n" if args.smoke_frames != 60 else "smoke\n")
        (game / "autoexit.txt").write_text(marker, encoding="utf-8")
    (game / "diagnostics.txt").unlink(missing_ok=True)
    if not args.no_diagnostics:
        (game / "diagnostics.txt").write_text("1\n", encoding="utf-8")
    if args.input_replay is not None:
        shutil.copy2(args.input_replay, game / "input-replay.csv")
    if args.trace_dialogue:
        (game / "dialogtrace.txt").write_text("trace\n", encoding="utf-8")
    (game / "cutscenetrace.txt").unlink(missing_ok=True)
    if args.trace_cutscene:
        (game / "cutscenetrace.txt").write_text("trace\n", encoding="utf-8")
    (game / "cutsceneclock-off.txt").unlink(missing_ok=True)
    if args.legacy_cutscene_clock:
        (game / "cutsceneclock-off.txt").write_text("1\n", encoding="utf-8")
    if args.trace_file_io:
        (game / "filetrace.txt").write_text("trace\n", encoding="utf-8")
    if args.capture_audio:
        (game / "audiocapture.txt").write_text("capture\n", encoding="utf-8")
    (game / "soundtrace.txt").unlink(missing_ok=True)
    if args.trace_audio:
        (game / "soundtrace.txt").write_text("trace\n", encoding="utf-8")
    if args.profile_render or args.profile_vram_bypass or args.profile_hide_alpha_bucket:
        (game / "renderprofile.txt").write_text("profile\n", encoding="utf-8")
    if args.legacy_skin_submit:
        (game / "skinsubmit-off.txt").write_text("1\n", encoding="utf-8")
    (game / "mipmap-mode.txt").unlink(missing_ok=True)
    if args.mipmap_mode is not None:
        (game / "mipmap-mode.txt").write_text(f"{args.mipmap_mode}\n", encoding="utf-8")
    (game / "vram-mips-off.txt").unlink(missing_ok=True)
    if args.no_vram_mips:
        (game / "vram-mips-off.txt").write_text("1\n", encoding="utf-8")
    (game / "vfpu-off.txt").unlink(missing_ok=True)
    if args.no_vfpu:
        (game / "vfpu-off.txt").write_text("1\n", encoding="utf-8")
    (game / "async-present-off.txt").unlink(missing_ok=True)
    if args.no_async_present:
        (game / "async-present-off.txt").write_text("1\n", encoding="utf-8")
    (game / "triple-buffer.txt").unlink(missing_ok=True)
    (game / "triple-buffer-off.txt").unlink(missing_ok=True)
    if args.no_triple_buffer:
        (game / "triple-buffer-off.txt").write_text("1\n", encoding="utf-8")
    (game / "me-off.txt").unlink(missing_ok=True)
    if args.no_me:
        (game / "me-off.txt").write_text("1\n", encoding="utf-8")
    (game / "me-cpu-job.txt").unlink(missing_ok=True)
    if args.me_cpu_job:
        (game / "me-cpu-job.txt").write_text("1\n", encoding="utf-8")
    (game / "fmvshot.txt").unlink(missing_ok=True)
    if args.fmv_shot:
        (game / "fmvshot.txt").write_text("1\n", encoding="utf-8")
    if args.fmv_dir is not None:
        if not args.fmv_dir.is_dir():
            print(f"ERROR: --fmv-dir not found: {args.fmv_dir}", file=sys.stderr)
            return 2
        fmv_dst = game / "FMV"
        fmv_dst.mkdir(parents=True, exist_ok=True)
        for p in sorted(args.fmv_dir.glob("*.pmj")):
            link_or_copy(p, fmv_dst / p.name)
            staged_files.append(f"FMV/{p.name}")
    if args.ru_loc is not None:
        if not args.ru_loc.is_file():
            print(f"ERROR: --ru-loc not found: {args.ru_loc}", file=sys.stderr)
            return 2
        link_or_copy(args.ru_loc, game / "ru_loc.bin")
        staged_files.append("ru_loc.bin")
    if args.lang is not None:
        (game / "quickmenu.cfg").write_text(f"language={args.lang}\n", encoding="utf-8")

    cmd = [
        str(executable),
        "--windowed",
        f"--graphics={args.graphics}",
        f"--log={win_path(report / 'emulator.log')}",
        win_path(game / "EBOOT.PBP"),
    ]
    if args.control_api_port is not None or args.emulated_cpu_mhz is not None or args.input_replay is not None:
        config = ["[General]"]
        if args.control_api_port is not None:
            config += ["RemoteDebuggerOnStartup = True", "RemoteDebuggerLocal = True",
                       f"RemoteISOPort = {args.control_api_port}"]
        if args.emulated_cpu_mhz is not None:
            config += ["[CPU]", f"CPUSpeed = {args.emulated_cpu_mhz}"]
        config_path = report / "session.ini"
        config_path.write_text("\n".join(config) + "\n", encoding="utf-8")
        cmd.insert(1, f"--config={win_path(config_path)}")
    if args.input_replay is not None:
        # Keep PC keyboard/controller input out of unattended comparisons. The
        # physical PSP retains its immediate manual takeover behaviour.
        controls_path = report / "controls.ini"
        controls_path.write_text("[ControlMapping]\n", encoding="utf-8")
        cmd.insert(1, f"--controlconfig={win_path(controls_path)}")

    for marker, enabled in (("gebatch-off.txt", args.no_ge_batch), ("gecache-off.txt", args.no_ge_cache),
                             ("worldstrip-off.txt", args.no_world_strips), ("roomcull-off.txt", args.no_room_cull),
                             ("occludercull-off.txt", args.no_occluder_cull),
                             ("env-groups.txt", args.env_groups is True),
                             ("env-groups-off.txt", args.env_groups is False),
                             ("early-prop-lod.txt", args.early_prop_lod is True),
                             ("early-prop-lod-off.txt", args.early_prop_lod is False),
                             ("subpixel-props.txt", args.subpixel_props is True),
                             ("subpixel-props-off.txt", args.subpixel_props is False),
                             ("profile-vram-bypass.txt", args.profile_vram_bypass),
                             ("profile-hide-alpha-bucket.txt", args.profile_hide_alpha_bucket),
                             ("vram-retry-cache-off.txt", args.no_vram_retry_cache),
                             ("kitchen-portals-off.txt", not args.kitchen_portals),
                             ("frame-effects.txt", args.profile_effects),
                             ("indexed-sprites-off.txt", not args.indexed_sprites),
                             ("shadow-bounds-off.txt", not args.shadow_bounds),
                             ("fx-no-mist.txt", "mist" in args.hide_effect),
                             ("fx-no-robot-smoke.txt", "robot-smoke" in args.hide_effect),
                             ("fx-no-sparkles.txt", "sparkles" in args.hide_effect)):
        (game / marker).unlink(missing_ok=True)
        if enabled:
            (game / marker).write_text("1\n", encoding="utf-8")
    (game / "drawdistance.txt").unlink(missing_ok=True)
    if args.draw_distance is not None:
        (game / "drawdistance.txt").write_text(f"{args.draw_distance.strip()}\n", encoding="utf-8")
    (game / "gekick.txt").unlink(missing_ok=True)
    if args.ge_kick is not None:
        (game / "gekick.txt").write_text(f"{args.ge_kick.strip()}\n", encoding="utf-8")

    emu_dir_name = emulator.parent.name
    emu_version = emu_dir_name.removeprefix("ppsspp-") if emu_dir_name.startswith("ppsspp-") else emu_dir_name
    metadata: dict[str, object] = {
        "environment": "PPSSPP Windows x64; not physical PSP / ARK5",
        "emulator_version": emu_version,
        "mode": args.mode,
        "smoke": args.smoke,
        "diagnostics_enabled": not args.no_diagnostics,
        "dialogue_trace": args.trace_dialogue,
        "cutscene_trace": args.trace_cutscene,
        "legacy_cutscene_clock": args.legacy_cutscene_clock,
        "file_io_trace": args.trace_file_io,
        "audio_capture": args.capture_audio,
        "audio_trace": args.trace_audio,
        "render_profile": args.profile_render or args.profile_vram_bypass or args.profile_hide_alpha_bucket,
        "profile_vram_bypass": args.profile_vram_bypass,
        "profile_hide_alpha_bucket": args.profile_hide_alpha_bucket,
        "skin_submit_optimized": not args.legacy_skin_submit,
        "ge_stall_batching": not args.no_ge_batch,
        "ge_command_cache": not args.no_ge_cache,
        "world_strips": not args.no_world_strips,
        "env_groups": args.env_groups,
        "early_prop_lod": args.early_prop_lod,
        "subpixel_props": args.subpixel_props,
        "vram_retry_cache": not args.no_vram_retry_cache,
        "kitchen_portals": args.kitchen_portals,
        "profile_effects": args.profile_effects,
        "indexed_sprites": args.indexed_sprites,
        "shadow_bounds": args.shadow_bounds,
        "hidden_effects": args.hide_effect,
        "draw_distance": args.draw_distance,
        "ge_kick": args.ge_kick,
        "mipmap_mode": args.mipmap_mode,
        "control_api_port": args.control_api_port,
        "emulated_cpu_mhz": args.emulated_cpu_mhz,
        "input_replay": str(args.input_replay) if args.input_replay else None,
        "smoke_seconds": args.smoke_seconds,
        "data_dir": str(data_dir) if data_dir else None,
        "requested_scene": args.boot_scene,
        "expected_scene_order": args.expect_scenes,
        "staged_files": staged_files,
        "started_at": datetime.now().astimezone().isoformat(),
        "game_directory": str(game),
        "eboot_sha256": sha256(game / "EBOOT.PBP"),
    }

    proc: subprocess.Popen[bytes] | None = None
    diag_path = game / "diagnostic.log"
    created_log_files: list[str] = []
    try:
        proc = subprocess.Popen(cmd, cwd=emulator)
        if args.smoke:
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    break
                if diag_path.is_file():
                    txt = diag_path.read_text(encoding="utf-8", errors="ignore")
                    if "shutdown; tracked_live=" in txt:
                        time.sleep(0.5)
                        break
                time.sleep(0.25)
            if wsl:
                stop_wsl_emulator(win_path(executable), win_path(game / "EBOOT.PBP"))
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5.0)
        else:
            proc.wait()
    finally:
        if proc is not None and proc.poll() is None:
            if wsl:
                try:
                    stop_wsl_emulator(win_path(executable), win_path(game / "EBOOT.PBP"))
                except Exception:
                    pass
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5.0)
        for name in ("diagnostic.log", "diagnostic.prev.log", "frames.csv"):
            if (game / name).is_file():
                created_log_files.append(name)
        for name in ("diagnostic.log", "frames.csv", "build-info.json", "screenshot.tga", "audio-capture.wav"):
            if (game / name).is_file():
                shutil.copy2(game / name, report / name)
        for fmv_tga in sorted(game.glob("fmv_*.tga")):
            shutil.copy2(fmv_tga, report / fmv_tga.name)
        if not args.keep_game_dir:
            cleanup_game_dir(game)

    for tga_path in [report / "screenshot.tga", *sorted(report.glob("fmv_*.tga"))]:
        if tga_path.is_file():
            raw = tga_path.read_bytes()
            if len(raw) >= 18 and raw[2] == 2 and raw[16] == 24:
                w, h = struct.unpack_from("<HH", raw, 12)
                body = raw[18 : 18 + w * h * 3]
                if len(body) == w * h * 3:
                    rows = bytearray()
                    for y in range(h):
                        rows.append(0)
                        off = y * w * 3
                        for x in range(w):
                            i = off + x * 3
                            rows.extend((body[i + 2], body[i + 1], body[i]))
                    def png_chunk(tag: bytes, data: bytes) -> bytes:
                        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
                        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)
                    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
                    png = (
                        b"\x89PNG\r\n\x1a\n"
                        + png_chunk(b"IHDR", ihdr)
                        + png_chunk(b"IDAT", zlib.compress(bytes(rows), 6))
                        + png_chunk(b"IEND", b"")
                    )
                    tga_path.with_suffix(".png").write_bytes(png)

    diag_text = (report / "diagnostic.log").read_text(encoding="utf-8", errors="ignore") if (report / "diagnostic.log").is_file() else ""
    stage1_ok = "zMain reached boot.HIP load" in diag_text
    stage2_scene_ok = "Stage 2 scene loaded: scene=" in diag_text
    stage2_loop_ok = "Stage 2 autoexit: zGameLoop completed" in diag_text
    clean_exit_ok = "shutdown; tracked_live=0 " in diag_text
    emulator_text = (report / "emulator.log").read_text(encoding="utf-8", errors="replace") if (report / "emulator.log").is_file() else ""
    assessment = assess_smoke(diag_text, emulator_text, has_data=data_dir is not None,
                              expected_scene=args.boot_scene, expected_scenes=args.expect_scenes)
    assessment["emulator_log_present"] = (report / "emulator.log").is_file()
    if not assessment["emulator_log_present"]:
        assessment["smoke_ok"] = False
    if data_dir is not None and args.smoke_seconds is None and assessment["completed_frames"] < args.smoke_frames:
        assessment["smoke_ok"] = False

    metadata.update(
        ended_at=datetime.now().astimezone().isoformat(),
        emulator_exit_code=proc.returncode,
        created_log_files=created_log_files,
        zmain_reached_boot_hip=stage1_ok,
        stage2_scene_loaded=stage2_scene_ok,
        stage2_gameloop_completed=stage2_loop_ok,
        application_clean_exit=clean_exit_ok,
    )
    metadata.update(assessment)
    if args.no_diagnostics:
        assessment["smoke_ok"] = (
            not created_log_files
            and not assessment["memory_cpu_faults"]
            and assessment["emulator_log_present"]
        )
        metadata["smoke_ok"] = assessment["smoke_ok"]
    (report / "run.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")

    print(f"PPSSPP report: {report}")
    if data_dir is not None:
        print(f"  Staged data files      : {len(staged_files)} from {data_dir}")
        print(f"  Stage 2 scene loaded   : {assessment['stage2_scene_loaded']}")
        print(f"  Stage 2 zGameLoop OK   : {assessment['stage2_gameloop_completed']}")
    else:
        print(f"  zMain reached boot.HIP : {stage1_ok}")
    print(f"  Clean exit (0 leaks)   : {clean_exit_ok}")
    print(f"  Memory/CPU faults      : {assessment['memory_cpu_fault_count']}")
    if diag_text:
        print("\n--- diagnostic.log ---")
        print(diag_text.strip())
    if args.smoke:
        return 0 if assessment["smoke_ok"] else 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
