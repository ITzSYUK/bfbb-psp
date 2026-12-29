#!/usr/bin/env python3
"""BFBB PSP Builder — zero-dependency local web converter (PS2 SLUS-20680 ISO -> PSP).

Uses only the Python 3.10+ standard library (ThreadingHTTPServer bound to 127.0.0.1,
per-session CSRF token, native OS file/folder pickers, parallel HIP/HOP + FMV conversion,
read-only PSP drive detection, Player / Developer / Update-only modes).
"""

from __future__ import annotations

import argparse
from concurrent.futures import ProcessPoolExecutor, FIRST_COMPLETED, wait
import ctypes
from datetime import datetime
import errno
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import mimetypes
import os
from pathlib import Path
import queue
import re
import secrets
import shutil
import signal
import stat
import string
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any
from urllib.parse import urlparse
import webbrowser

ROOT = Path(__file__).resolve().parents[1]
TOOLS_DIR = Path(__file__).resolve().parent
STATIC_DIR = TOOLS_DIR / "web_builder"

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import convert_fmv_psp  # noqa: E402
import convert_hip_psp  # noqa: E402
import ps2_iso  # noqa: E402
from hip import FormatError  # noqa: E402

APP_VERSION = "1.0.0"
MIN_FREE_BYTES = int(1.2 * 1024 * 1024 * 1024)  # 1.2 GiB recommended

EXPECTED_ARCHIVES = tuple(convert_hip_psp.ALL_ARCHIVES)
EXPECTED_FMV_NAMES = tuple(sorted(convert_fmv_psp.PS2_FMV_NAME_MAP.keys()))
EXPECTED_PAL_FMV_NAMES = tuple(sorted(convert_fmv_psp.PS2_PAL_FMV_NAME_MAP.keys()))

SUPPORTED_PS2_RELEASES: dict[str, dict[str, Any]] = {
    "SLUS_206.80": {
        "label": "USA (NTSC)",
        "source_platform": "PS2 SLUS-20680",
        "expected_fmvs": EXPECTED_FMV_NAMES,
    },
    "SLES_519.68": {
        "label": "Europe (PAL)",
        "source_platform": "PS2 SLES-51968",
        "expected_fmvs": EXPECTED_PAL_FMV_NAMES,
    },
}

DRAW_MIN = 40.0
DRAW_MAX = 250.0
DRAW_PRESETS = {
    "low": 60,
    "medium": 90,
    "high": 120,
    "highp": 150,
    "ultra": 190,
    "ultrap": 230,
    "original": 0,
}

VALID_OVERLAYS = {"off", "compact", "detailed"}
VALID_CORNERS = {"top-left", "top-right", "bot-left", "bot-right"}
VALID_FPS_CAPS = {30, 60}
VALID_ROCKET_BTNS = {"d-down", "d-up", "select", "l"}
VALID_ROCKET_Y = {"normal", "inverted"}
VALID_STICKS = {"soft", "linear"}
VALID_LANGUAGES = {"en", "ru"}
VALID_EDRAM_MODES = {"auto", "4mb", "2mb"}

DEV_MARKER_FILES = (
    "diagnostics.txt",
    "frames-csv-off.txt",
    "edram.txt",
    "triple-buffer.txt",
    "triple-buffer-off.txt",
    "renderprofile.txt",
    "frame-effects.txt",
)

# Production flags proven on PSP-3000 / ARK5 hardware across full playthrough.
BASE_PRODUCTION_CONV_KW: dict[str, Any] = {
    "rgba32_mode": "compact",
    "offline_world_strips": True,
    "offline_mips": True,
    "compact_t4": True,
    "static_24b": True,
    "sanitize_skins": True,
    "clean_jsp_degen": True,
    "compact_modl_v6": True,
    "compact_skins_v4": True,
    "decimate_heavy_skins": True,
    "optimize_world_strips": True,
    "fix_broken_lodt": False,
    "strip_sram": False,
    "indexed_jsp": False,
    "merge_jsp": False,
    "regroup_jsp": False,
    "offline_pvs": False,
    "offline_skins": False,
    "offline_skins_w8": False,
    "fallback_skins_v3": False,
    "no_skin_strips": False,
    "merge_simp": False,
    "compact_verts": False,
}


def adaptive_min_for(max_dist: float) -> int:
    """Mirror psp_qm_adaptive_min_for() from src/port/include/psp_quick_menu.h."""
    if max_dist < DRAW_MIN:
        return 0
    drop = (int(max_dist * 0.20 + 2.5) // 5) * 5
    if drop < 20:
        drop = 20
    dmin = int(round(max_dist)) - drop
    return max(int(DRAW_MIN), dmin)


def find_eboot(root: Path = ROOT) -> Path | None:
    """Locate prebuilt EBOOT.PBP in portable release or source build tree."""
    for cand in (
        root / "prebuilt" / "EBOOT.PBP",
        root / "build" / "psp" / "port" / "release" / "EBOOT.PBP",
    ):
        if cand.is_file():
            return cand
    return None


def read_eboot_info(eboot_path: Path | None) -> dict[str, Any] | None:
    if eboot_path is None or not eboot_path.is_file():
        return None
    info: dict[str, Any] = {
        "path": str(eboot_path),
        "bytes": eboot_path.stat().st_size,
    }
    meta_path = eboot_path.parent / "build-info.json"
    if meta_path.is_file():
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
            info["title"] = meta.get("title")
            info["mode"] = meta.get("mode")
            info["engine_tus"] = meta.get("engine_tus")
            info["xmb_media"] = list((meta.get("xmb_media") or {}).keys())
            art = (meta.get("artifacts") or {}).get("EBOOT.PBP") or {}
            if art.get("sha256"):
                info["sha256"] = art["sha256"]
        except (OSError, ValueError):
            pass
    return info


def find_ffmpeg_optional(root: Path = ROOT) -> str | None:
    """Find bundled bin/ffmpeg or system/known ffmpeg binary without raising."""
    for name in ("ffmpeg.exe", "ffmpeg"):
        bundled = root / "bin" / name
        if bundled.is_file():
            return str(bundled)
    try:
        return convert_fmv_psp.find_ffmpeg()
    except RuntimeError:
        return None


def _is_gamecube_image(iso_path: Path) -> str | None:
    try:
        with iso_path.open("rb") as fh:
            hdr = fh.read(0x20)
        if len(hdr) >= 0x20 and hdr[0x1C:0x20] == b"\xc2\x33\x9f\x3d":
            code = hdr[:6].decode("ascii", errors="replace").strip("\x00")
            return code or "UNKNOWN"
    except OSError:
        return None
    return None


def _parse_system_cnf(text: str) -> str | None:
    m = re.search(r"BOOT2\s*=\s*cdrom0:\\([A-Z0-9_.\-]+)", text, flags=re.IGNORECASE)
    if m:
        raw = m.group(1).split(";", 1)[0].upper()
        return raw
    return None


def inspect_iso(iso_path_str: str, root: Path = ROOT) -> dict[str, Any]:
    """Validate selected ISO in <1 s and summarize HIP/HOP + FMV contents."""
    raw = (iso_path_str or "").strip().strip('"')
    eboot = find_eboot(root)
    ffmpeg_path = find_ffmpeg_optional(root)
    base: dict[str, Any] = {
        "valid": False,
        "error_code": None,
        "error": None,
        "path": raw,
        "serial": None,
        "region_label": None,
        "file_size": 0,
        "archive_count": 0,
        "expected_archives": len(EXPECTED_ARCHIVES),
        "missing_archives": [],
        "fmv_count": 0,
        "expected_fmvs": len(EXPECTED_FMV_NAMES),
        "missing_fmvs": [],
        "has_sb_ini": False,
        "ffmpeg_available": ffmpeg_path is not None,
        "ffmpeg_path": ffmpeg_path,
        "eboot_available": eboot is not None,
        "eboot_info": read_eboot_info(eboot),
    }
    if not raw:
        base["error_code"] = "empty_path"
        base["error"] = "No ISO path specified."
        return base

    path = Path(raw).expanduser()
    if not path.is_file():
        base["error_code"] = "not_found"
        base["error"] = f"File not found: {path}"
        return base

    base["path"] = str(path.resolve())
    base["file_size"] = path.stat().st_size

    gc_code = _is_gamecube_image(path)
    if gc_code is not None:
        base["serial"] = gc_code
        base["error_code"] = "wrong_platform_gc"
        base["error"] = (
            f"This is a GameCube disc image ({gc_code}), not a supported PS2 ISO (SLUS-20680 / SLES-51968)."
        )
        return base

    try:
        index = ps2_iso.read_iso_index(path)
    except (FormatError, OSError, ValueError) as exc:
        base["error_code"] = "invalid_iso"
        base["error"] = f"Not a valid ISO9660 PS2 disc image: {exc}"
        return base

    serial: str | None = None
    if "SYSTEM.CNF" in index:
        try:
            cnf_text = ps2_iso.read_iso_file(path, index, "SYSTEM.CNF").decode(
                "ascii", errors="replace"
            )
            serial = _parse_system_cnf(cnf_text)
        except (FormatError, OSError):
            pass
    base["serial"] = serial
    base["has_sb_ini"] = "SB.INI" in index

    release = SUPPORTED_PS2_RELEASES.get(serial or "")
    if release is None:
        if serial is None:
            base["error_code"] = "missing_system_cnf"
            base["error"] = "Could not find PS2 SYSTEM.CNF (expected SLUS_206.80 or SLES_519.68)."
        elif serial.startswith("SLES_") or serial.startswith("SLPM_") or serial.startswith("SLPS_"):
            base["error_code"] = "wrong_region"
            base["error"] = (
                f"Unsupported PS2 region/serial {serial}. Supported releases: USA (SLUS_206.80) and Europe PAL (SLES_519.68)."
            )
        else:
            base["error_code"] = "wrong_game"
            base["error"] = (
                f"Unexpected PS2 serial {serial}. Please select SpongeBob BFBB PS2 (SLUS_206.80 or SLES_519.68)."
            )
        return base

    expected_fmvs = release["expected_fmvs"]
    base["region_label"] = release["label"]
    base["expected_fmvs"] = len(expected_fmvs)

    missing_archives = [a for a in EXPECTED_ARCHIVES if a.upper() not in index]
    present_fmvs = [f for f in expected_fmvs if f"FMV/{f}" in index]
    missing_fmvs = [f for f in expected_fmvs if f"FMV/{f}" not in index]

    base["archive_count"] = len(EXPECTED_ARCHIVES) - len(missing_archives)
    base["missing_archives"] = missing_archives
    base["fmv_count"] = len(present_fmvs)
    base["missing_fmvs"] = missing_fmvs

    if not base["has_sb_ini"] or missing_archives:
        base["error_code"] = "incomplete_iso"
        base["error"] = (
            f"ISO is missing required files (SB.INI={base['has_sb_ini']}, "
            f"missing archives={len(missing_archives)})."
        )
        return base

    base["valid"] = True
    return base


def _windows_volume_label(drive_root: str) -> str:
    try:
        buf = ctypes.create_unicode_buffer(261)
        ok = ctypes.windll.kernel32.GetVolumeInformationW(
            ctypes.c_wchar_p(drive_root), buf, len(buf), None, None, None, None, 0
        )
        return buf.value if ok else ""
    except Exception:
        return ""


def _windows_drive_type(drive_root: str) -> int:
    try:
        return int(ctypes.windll.kernel32.GetDriveTypeW(ctypes.c_wchar_p(drive_root)))
    except Exception:
        return 0


def detect_drives() -> list[dict[str, Any]]:
    """Read-only scan of mounted drives, highlighting PSP Memory Sticks (never writes)."""
    drives: list[dict[str, Any]] = []
    candidates: list[tuple[str, str, bool]] = []

    if os.name == "nt":
        try:
            bitmask = ctypes.windll.kernel32.GetLogicalDrives()
        except Exception:
            bitmask = 0
        for idx, letter in enumerate(string.ascii_uppercase):
            if not (bitmask & (1 << idx)):
                continue
            root = f"{letter}:\\"
            dtype = _windows_drive_type(root)
            if dtype not in (2, 3):  # DRIVE_REMOVABLE=2, DRIVE_FIXED=3
                continue
            label = _windows_volume_label(root)
            candidates.append((root, label, dtype == 2))
    else:
        scan_roots: list[Path] = []
        if sys.platform == "darwin":
            scan_roots.append(Path("/Volumes"))
        else:
            scan_roots.extend([Path("/media"), Path("/mnt")])
            run_media = Path("/run/media")
            if run_media.is_dir():
                for sub in sorted(run_media.iterdir()):
                    if sub.is_dir():
                        scan_roots.append(sub)
        seen: set[str] = set()
        for parent in scan_roots:
            if not parent.is_dir():
                continue
            try:
                children = sorted(parent.iterdir())
            except OSError:
                continue
            for child in children:
                if not child.is_dir():
                    continue
                key = str(child)
                if key in seen:
                    continue
                seen.add(key)
                candidates.append((key, child.name, True))

    for mount, label, removable in candidates:
        mp = Path(mount)
        psp_game = mp / "PSP" / "GAME"
        is_psp = False
        existing_installs: list[str] = []
        try:
            is_psp = psp_game.is_dir()
            if is_psp:
                for entry in sorted(psp_game.iterdir()):
                    if entry.is_dir() and (
                        "BFBB" in entry.name.upper()
                        or (entry / "BOOT.HIP").is_file()
                    ):
                        existing_installs.append(str(entry))
        except OSError:
            continue
        try:
            usage = shutil.disk_usage(mp)
            free_bytes = int(usage.free)
            total_bytes = int(usage.total)
        except OSError:
            free_bytes = 0
            total_bytes = 0
        # Only report removable drives, PSP drives, or fixed drives with low clutter.
        if not is_psp and not removable:
            continue
        suggested = str(psp_game / "BFBB_PSP") if is_psp else str(mp / "BFBB_PSP")
        drives.append(
            {
                "mount": mount,
                "label": label,
                "removable": removable,
                "is_psp": is_psp,
                "suggested_path": existing_installs[0] if existing_installs else suggested,
                "existing_installs": existing_installs,
                "free_bytes": free_bytes,
                "total_bytes": total_bytes,
                "low_space": free_bytes < MIN_FREE_BYTES,
            }
        )

    drives.sort(key=lambda d: (not d["is_psp"], not d["removable"], d["mount"].lower()))
    return drives


def validate_output_dir(out_dir_str: str, *, update_only: bool) -> Path:
    raw = (out_dir_str or "").strip().strip('"')
    if not raw:
        raise ValueError("Output folder is required.")
    path = Path(raw).expanduser().resolve()
    # Refuse bare filesystem root (e.g. C:\ or /).
    if path == path.parent:
        raise ValueError("Please pick a subfolder (for example X:\\PSP\\GAME\\BFBB_PSP), not a drive root.")
    parts_upper = [p.upper() for p in path.parts]
    if "SAVEDATA" in parts_upper:
        raise ValueError("Refusing to write inside PSP/SAVEDATA/.")
    if update_only:
        if not path.is_dir():
            raise ValueError(f"Existing game folder not found for update-only mode: {path}")
        if not (path / "EBOOT.PBP").is_file() and not (path / "BOOT.HIP").is_file():
            raise ValueError("Update-only mode requires an existing BFBB PSP folder (EBOOT.PBP or BOOT.HIP).")
    return path


def build_quickmenu_cfg(opts: dict[str, Any]) -> tuple[str, str]:
    """Return (quickmenu.cfg text, drawdistance.txt text) matching psp_quick_menu.h."""
    overlay = str(opts.get("overlay", "off")).lower()
    if overlay not in VALID_OVERLAYS:
        overlay = "off"
    corner = str(opts.get("corner", "top-left")).lower()
    if corner not in VALID_CORNERS:
        corner = "top-left"
    try:
        fps_cap = int(opts.get("fps_cap", 60))
    except (TypeError, ValueError):
        fps_cap = 60
    if fps_cap not in VALID_FPS_CAPS:
        fps_cap = 60
    rocket_btn = str(opts.get("rocket_btn", "d-down")).lower()
    if rocket_btn not in VALID_ROCKET_BTNS:
        rocket_btn = "d-down"
    rocket_y = str(opts.get("rocket_y", "normal")).lower()
    if rocket_y not in VALID_ROCKET_Y:
        rocket_y = "normal"
    stick = str(opts.get("stick", "soft")).lower()
    if stick not in VALID_STICKS:
        stick = "soft"
    language = str(opts.get("language", "en")).lower()
    if language not in VALID_LANGUAGES:
        language = "en"
    adaptive = bool(opts.get("adaptive", True))

    draw_original = bool(opts.get("draw_original", False))
    preset = str(opts.get("draw_preset", "medium")).lower()
    raw_dist = opts.get("draw_distance")
    if draw_original or preset == "original":
        dist_val = 0
    elif raw_dist is not None:
        try:
            dist_val = int(round(float(raw_dist)))
        except (TypeError, ValueError):
            dist_val = DRAW_PRESETS.get(preset, 90)
        if dist_val <= 0:
            dist_val = 0
        else:
            dist_val = max(int(DRAW_MIN), min(int(DRAW_MAX), dist_val))
    else:
        dist_val = DRAW_PRESETS.get(preset, 90)

    cfg = (
        f"overlay={overlay}\n"
        f"corner={corner}\n"
        f"fps_cap={fps_cap}\n"
        f"adaptive={'on' if adaptive else 'off'}\n"
        f"rocket_btn={rocket_btn}\n"
        f"rocket_y={rocket_y}\n"
        f"stick={stick}\n"
        f"language={language}\n"
    )
    if dist_val <= 0:
        dd_txt = "original\n"
    elif adaptive:
        dmin = adaptive_min_for(float(dist_val))
        dd_txt = f"{dmin}-{dist_val}\n" if dist_val > dmin else f"{dist_val}\n"
    else:
        dd_txt = f"{dist_val}\n"
    return cfg, dd_txt


def write_runtime_configs(
    out_dir: Path,
    *,
    dev_mode: bool,
    quickmenu: dict[str, Any],
    dev_opts: dict[str, Any],
) -> list[str]:
    """Write quickmenu.cfg, drawdistance.txt, and clean/write Developer Mode markers."""
    written: list[str] = []
    out_dir.mkdir(parents=True, exist_ok=True)

    cfg_txt, dd_txt = build_quickmenu_cfg(quickmenu)
    (out_dir / "quickmenu.cfg").write_text(cfg_txt, encoding="utf-8")
    (out_dir / "drawdistance.txt").write_text(dd_txt, encoding="utf-8")
    written.extend(["quickmenu.cfg", "drawdistance.txt"])

    # Always remove stale dev markers first so switching Dev -> Player leaves 0 markers.
    for marker in DEV_MARKER_FILES:
        (out_dir / marker).unlink(missing_ok=True)

    if dev_mode:
        if dev_opts.get("diagnostics", False):
            (out_dir / "diagnostics.txt").write_text("1\n", encoding="utf-8")
            written.append("diagnostics.txt")
        if dev_opts.get("frames_csv_off", False):
            (out_dir / "frames-csv-off.txt").write_text("1\n", encoding="utf-8")
            written.append("frames-csv-off.txt")
        edram_mode = str(dev_opts.get("edram_mode", "auto")).lower()
        if edram_mode in VALID_EDRAM_MODES and edram_mode != "auto":
            (out_dir / "edram.txt").write_text(f"{edram_mode}\n", encoding="utf-8")
            written.append("edram.txt")
        if dev_opts.get("triple_buffer_off", False):
            (out_dir / "triple-buffer-off.txt").write_text("1\n", encoding="utf-8")
            written.append("triple-buffer-off.txt")
        if dev_opts.get("render_profile", False):
            (out_dir / "renderprofile.txt").write_text("profile\n", encoding="utf-8")
            written.append("renderprofile.txt")
        if dev_opts.get("frame_effects", False):
            (out_dir / "frame-effects.txt").write_text("1\n", encoding="utf-8")
            written.append("frame-effects.txt")

    return written


def build_archive_conv_kwargs(
    norm_rel: str,
    *,
    base_kw: dict[str, Any],
) -> dict[str, Any]:
    """Merge base production converter flags with hardware-verified per-scene winners."""
    kw = dict(base_kw)
    for k, v in convert_hip_psp.production_archive_overrides(norm_rel).items():
        if v:
            kw[k] = True
    return kw


def _convert_archive_worker(job: dict[str, Any]) -> tuple[str, dict[str, Any]]:
    """Top-level picklable worker for ProcessPoolExecutor (reads ISO slice directly)."""
    iso_path = Path(job["iso_path"])
    lba = int(job["lba"])
    size = int(job["size"])
    norm_rel = str(job["rel"])
    out_path = Path(job["out_path"])
    conv_kw = dict(job["conv_kw"])
    verify_determinism = bool(job.get("verify_determinism", False))
    comp_lba = job.get("companion_lba")
    comp_size = job.get("companion_size")

    with iso_path.open("rb") as stream:
        stream.seek(lba * ps2_iso.SECTOR_SIZE)
        raw = stream.read(size)
        companion_hip: bytes | None = None
        if comp_lba is not None and comp_size is not None:
            stream.seek(int(comp_lba) * ps2_iso.SECTOR_SIZE)
            companion_hip = stream.read(int(comp_size))
    if len(raw) != size:
        raise FormatError(f"Short read for {norm_rel}: got {len(raw)} of {size} bytes")

    if companion_hip is not None:
        conv_kw["companion_hip_bytes"] = companion_hip
    if job.get("boot_anim_ids") is not None:
        conv_kw["boot_anim_ids"] = job["boot_anim_ids"]
    if job.get("boot_opaque_tex_names") is not None:
        conv_kw["boot_opaque_tex_names"] = job["boot_opaque_tex_names"]
    if job.get("boot_pipe_flags") is not None:
        conv_kw["boot_pipe_flags"] = job["boot_pipe_flags"]

    out_bytes, stats = convert_hip_psp.convert_hip_bytes(raw, archive_name=norm_rel, **conv_kw)
    if verify_determinism:
        out2, stats2 = convert_hip_psp.convert_hip_bytes(raw, archive_name=norm_rel, **conv_kw)
        if out2 != out_bytes or stats2["sha256"] != stats["sha256"]:
            raise RuntimeError(f"Non-deterministic conversion detected for {norm_rel}")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(out_bytes)
    return norm_rel, stats


def _convert_fmv_worker(job: dict[str, Any]) -> tuple[str, dict[str, int]]:
    """Top-level picklable worker converting one extracted .PSS to FMV/*.pmj."""
    if os.name != "nt":
        try:
            os.setpgrp()
        except OSError:
            pass
    src = Path(job["src"])
    dst = Path(job["dst"])
    ffmpeg_bin = str(job["ffmpeg_bin"])
    info = convert_fmv_psp.convert_video_with_ffmpeg(src, dst, ffmpeg=ffmpeg_bin)
    return dst.name, info


_WIN_DISCONNECT_ERRORS = frozenset({2, 3, 15, 21, 55, 433, 1117, 1167, 1617})
_WIN_DISK_FULL_ERRORS = frozenset({39, 112})
_POSIX_DISCONNECT_ERRNOS = frozenset(
    e for e in (
        getattr(errno, "EIO", None),
        getattr(errno, "ENXIO", None),
        getattr(errno, "ENODEV", None),
        getattr(errno, "EROFS", None),
        getattr(errno, "ESTALE", None),
    )
    if e is not None
)


def _check_path_accessible(path: Path, *, expect_dir: bool) -> bool:
    """Return True if path still exists and is accessible on its volume."""
    try:
        st = path.stat()
    except OSError:
        return False
    return stat.S_ISDIR(st.st_mode) if expect_dir else stat.S_ISREG(st.st_mode)


def _classify_io_error(
    exc: BaseException,
    *,
    out_dir: Path | None,
    iso_path: Path | None,
) -> tuple[str, str] | None:
    """Classify USB/drive disconnection or disk-full OSErrors into clear user error codes."""
    if not isinstance(exc, OSError):
        return None
    err_no = getattr(exc, "errno", None)
    win_err = getattr(exc, "winerror", None)
    if err_no == errno.ENOSPC or win_err in _WIN_DISK_FULL_ERRORS:
        return (
            "disk_full",
            f"Destination drive ran out of free space ({out_dir}): {exc}",
        )
    if out_dir is not None and not _check_path_accessible(out_dir, expect_dir=True):
        return (
            "output_drive_disconnected",
            f"Output drive or folder became unavailable ({out_dir}) — "
            f"was the PSP / USB drive disconnected? ({exc})",
        )
    if iso_path is not None and not _check_path_accessible(iso_path, expect_dir=False):
        return (
            "iso_disconnected",
            f"Source PS2 ISO became unavailable ({iso_path}) — "
            f"was the drive disconnected? ({exc})",
        )
    if win_err in _WIN_DISCONNECT_ERRORS or err_no in _POSIX_DISCONNECT_ERRNOS:
        return (
            "output_drive_disconnected",
            f"Storage device I/O error during build ({out_dir or iso_path}): {exc}",
        )
    return None


def _kill_worker_processes(procs: list[Any], *, kill_tree: bool = False) -> None:
    """Force-terminate worker processes (and optionally child trees like ffmpeg) with bounded join."""
    live = []
    for p in procs:
        try:
            if p is not None and p.pid is not None:
                live.append(p)
        except Exception:
            pass
    if not live:
        return

    if os.name == "nt":
        if kill_tree:
            cmd = ["taskkill", "/F", "/T"]
            for p in live:
                cmd.extend(["/PID", str(p.pid)])
            try:
                subprocess.run(
                    cmd,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    timeout=5,
                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                )
            except Exception:
                pass
        for p in live:
            try:
                if p.is_alive():
                    p.kill()
            except Exception:
                pass
    else:
        for p in live:
            if kill_tree:
                try:
                    if os.getpgid(p.pid) == p.pid:
                        os.killpg(p.pid, signal.SIGKILL)
                except Exception:
                    pass
            try:
                if p.is_alive():
                    p.kill()
            except Exception:
                pass

    deadline = time.monotonic() + 1.5
    for p in live:
        rem = deadline - time.monotonic()
        if rem <= 0:
            break
        try:
            p.join(timeout=rem)
        except Exception:
            pass


def _abort_executor(ex: ProcessPoolExecutor, *, kill_tree: bool = False) -> None:
    """Immediately stop a ProcessPoolExecutor without waiting for queued/stuck workers."""
    # Atomically snapshot workers and flip shutdown flags before shutdown() clears ex._processes.
    lock = getattr(ex, "_shutdown_lock", None)
    if lock is not None:
        with lock:
            procs = list((getattr(ex, "_processes", None) or {}).values())
            ex._cancel_pending_futures = True
            ex._shutdown_thread = True
            wakeup = getattr(ex, "_executor_manager_thread_wakeup", None)
            if wakeup is not None:
                try:
                    wakeup.wakeup()
                except Exception:
                    pass
    else:
        procs = list((getattr(ex, "_processes", None) or {}).values())
    try:
        ex.shutdown(wait=False, cancel_futures=True)
    except Exception:
        pass
    _kill_worker_processes(procs, kill_tree=kill_tree)


def parse_custom_archives(raw: str) -> list[str]:
    tokens = [t.strip().replace("\\", "/").lstrip("/").upper() for t in re.split(r"[\s,;]+", raw or "")]
    return [t for t in tokens if t]


def resolve_archive_list(dev_mode: bool, dev_opts: dict[str, Any]) -> tuple[list[str], str]:
    if not dev_mode:
        return list(EXPECTED_ARCHIVES), "all"
    custom = parse_custom_archives(str(dev_opts.get("custom_archives", "")))
    if custom:
        return custom, "custom"
    preset = str(dev_opts.get("preset", "all")).lower()
    if preset not in convert_hip_psp.ARCHIVE_PRESETS:
        preset = "all"
    return list(convert_hip_psp.ARCHIVE_PRESETS[preset]), preset


def _run_native_dialog(kind: str, initial_dir: str = "") -> dict[str, Any]:
    """Open native OS file/folder picker (no multi-GB browser uploads)."""
    init = (initial_dir or "").strip()
    if init and not Path(init).exists():
        init = ""

    if os.name == "nt":
        ps_init = init.replace("'", "''")
        if kind == "iso":
            script = (
                "Add-Type -AssemblyName System.Windows.Forms; "
                "$d = New-Object System.Windows.Forms.OpenFileDialog; "
                "$d.Title = 'Select PS2 BFBB ISO (SLUS-20680 / SLES-51968)'; "
                "$d.Filter = 'PS2 ISO images (*.iso)|*.iso|All files (*.*)|*.*'; "
                "$d.Multiselect = $false; "
                + (f"$d.InitialDirectory = '{ps_init}'; " if ps_init else "")
                + "$owner = New-Object System.Windows.Forms.Form; $owner.TopMost = $true; "
                "if ($d.ShowDialog($owner) -eq [System.Windows.Forms.DialogResult]::OK) { Write-Output $d.FileName }"
            )
        else:
            script = (
                "Add-Type -AssemblyName System.Windows.Forms; "
                "$d = New-Object System.Windows.Forms.FolderBrowserDialog; "
                "$d.Description = 'Select BFBB PSP output folder (e.g. PSP\\GAME\\BFBB_PSP)'; "
                "$d.ShowNewFolderButton = $true; "
                + (f"$d.SelectedPath = '{ps_init}'; " if ps_init else "")
                + "$owner = New-Object System.Windows.Forms.Form; $owner.TopMost = $true; "
                "if ($d.ShowDialog($owner) -eq [System.Windows.Forms.DialogResult]::OK) { Write-Output $d.SelectedPath }"
            )
        res = subprocess.run(
            ["powershell.exe", "-STA", "-NoProfile", "-NonInteractive", "-Command", script],
            capture_output=True,
            text=True,
            timeout=300,
        )
        chosen = (res.stdout or "").strip()
        if res.returncode != 0:
            return {"path": None, "cancelled": False, "unsupported": True, "error": res.stderr.strip()}
        return {"path": chosen or None, "cancelled": not bool(chosen)}

    if sys.platform == "darwin":
        if kind == "iso":
            osa = 'POSIX path of (choose file with prompt "Select PS2 BFBB ISO (SLUS-20680 / SLES-51968)")'
        else:
            osa = 'POSIX path of (choose folder with prompt "Select BFBB PSP output folder")'
        res = subprocess.run(["osascript", "-e", osa], capture_output=True, text=True, timeout=300)
        chosen = (res.stdout or "").strip()
        if res.returncode != 0:
            if "User canceled" in (res.stderr or ""):
                return {"path": None, "cancelled": True}
            return {"path": None, "cancelled": False, "unsupported": True, "error": res.stderr.strip()}
        return {"path": chosen or None, "cancelled": not bool(chosen)}

    if shutil.which("zenity"):
        cmd = ["zenity", "--file-selection"]
        if kind == "iso":
            cmd += ["--title=Select PS2 BFBB ISO (SLUS-20680 / SLES-51968)", "--file-filter=ISO images | *.iso *.ISO"]
        else:
            cmd += ["--directory", "--title=Select BFBB PSP output folder"]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        chosen = (res.stdout or "").strip()
        return {"path": chosen or None, "cancelled": res.returncode != 0}

    if shutil.which("kdialog"):
        if kind == "iso":
            cmd = ["kdialog", "--getopenfilename", init or ".", "*.iso *.ISO | PS2 ISO"]
        else:
            cmd = ["kdialog", "--getexistingdirectory", init or "."]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        chosen = (res.stdout or "").strip()
        return {"path": chosen or None, "cancelled": res.returncode != 0}

    return {"path": None, "cancelled": False, "unsupported": True, "error": "No native file dialog available."}


def _open_folder_native(path: Path) -> bool:
    if not path.exists():
        return False
    try:
        if os.name == "nt":
            os.startfile(str(path))  # type: ignore[attr-defined]
        elif sys.platform == "darwin":
            subprocess.Popen(["open", str(path)])
        else:
            subprocess.Popen(["xdg-open", str(path)])
        return True
    except OSError:
        return False


class BuildManager:
    """Coordinates a single background conversion/update job with SSE progress updates."""

    def __init__(self, root: Path = ROOT) -> None:
        self.root = root
        self._lock = threading.Lock()
        self._pool_lock = threading.Lock()
        self._active_pool: tuple[ProcessPoolExecutor, bool, threading.Event] | None = None
        self._cancel_event = threading.Event()
        self._worker: threading.Thread | None = None
        self._subscribers: list[queue.Queue[dict[str, Any]]] = []
        self._state: dict[str, Any] = self._idle_state()

    @staticmethod
    def _idle_state() -> dict[str, Any]:
        return {
            "running": False,
            "cancelling": False,
            "status": "idle",  # idle | running | done | error | cancelled
            "stage": "idle",
            "progress": 0.0,
            "current_file": "",
            "done_count": 0,
            "total_count": 0,
            "eta_seconds": None,
            "output_dir": "",
            "update_only": False,
            "dev_mode": False,
            "error": None,
            "error_code": None,
            "warnings": [],
            "logs": [],
            "started_at": None,
            "ended_at": None,
            "summary": None,
        }

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return json.loads(json.dumps(self._state))

    def subscribe(self) -> queue.Queue[dict[str, Any]]:
        q: queue.Queue[dict[str, Any]] = queue.Queue(maxsize=64)
        with self._lock:
            self._subscribers.append(q)
            q.put_nowait(json.loads(json.dumps(self._state)))
        return q

    def unsubscribe(self, q: queue.Queue[dict[str, Any]]) -> None:
        with self._lock:
            if q in self._subscribers:
                self._subscribers.remove(q)

    def _emit_locked(self) -> None:
        snap = json.loads(json.dumps(self._state))
        dead: list[queue.Queue[dict[str, Any]]] = []
        for q in self._subscribers:
            try:
                q.put_nowait(snap)
            except queue.Full:
                try:
                    q.get_nowait()
                    q.put_nowait(snap)
                except queue.Empty:
                    dead.append(q)
        for q in dead:
            self._subscribers.remove(q)

    def _update(self, *, log: str | None = None, warning: str | None = None, **fields: Any) -> None:
        with self._lock:
            self._state.update(fields)
            if warning:
                self._state["warnings"].append(warning)
                self._state["logs"].append(f"[WARN] {warning}")
            if log:
                stamp = datetime.now().strftime("%H:%M:%S")
                self._state["logs"].append(f"[{stamp}] {log}")
            if len(self._state["logs"]) > 400:
                self._state["logs"] = self._state["logs"][-400:]
            self._emit_locked()

    def start(self, payload: dict[str, Any]) -> dict[str, Any]:
        with self._lock:
            if self._state["running"]:
                raise RuntimeError("A build job is already running.")
            self._cancel_event.clear()
            self._state = self._idle_state()
            self._state.update(
                running=True,
                status="running",
                stage="validate",
                started_at=datetime.now().astimezone().isoformat(),
                output_dir=str(payload.get("output_dir", "")),
                update_only=bool(payload.get("update_only", False)),
                dev_mode=bool(payload.get("dev_mode", False)),
            )
            self._emit_locked()
            self._worker = threading.Thread(
                target=self._run_job, args=(dict(payload),), daemon=True, name="bfbb-builder-job"
            )
            self._worker.start()
            return json.loads(json.dumps(self._state))

    def _register_pool(
        self, ex: ProcessPoolExecutor, *, kill_tree: bool
    ) -> threading.Event:
        done_evt = threading.Event()
        with self._pool_lock:
            self._active_pool = (ex, kill_tree, done_evt)
        return done_evt

    def _claim_pool(
        self, expected: ProcessPoolExecutor | None = None
    ) -> tuple[ProcessPoolExecutor, bool, threading.Event] | None:
        with self._pool_lock:
            if self._active_pool is None:
                return None
            if expected is not None and self._active_pool[0] is not expected:
                return None
            entry = self._active_pool
            self._active_pool = None
            return entry

    def cancel(self) -> bool:
        with self._lock:
            if not self._state["running"]:
                return False
            already = self._cancel_event.is_set()
            self._cancel_event.set()
            if not already:
                self._state["cancelling"] = True
                self._state["stage"] = "cancelling"
                self._state["logs"].append(
                    f"[{datetime.now().strftime('%H:%M:%S')}] Cancellation requested — stopping workers..."
                )
                self._emit_locked()
        entry = self._claim_pool()
        if entry is not None:
            ex, kill_tree, done_evt = entry

            def _do_abort() -> None:
                try:
                    _abort_executor(ex, kill_tree=kill_tree)
                finally:
                    done_evt.set()

            threading.Thread(
                target=_do_abort, daemon=True, name="bfbb-cancel-abort"
            ).start()
        return True

    def _check_cancel(self) -> None:
        if self._cancel_event.is_set():
            raise _CancelledError()

    def _verify_paths_live(
        self, *, out_dir: Path | None, iso_path: Path | None
    ) -> None:
        if out_dir is not None and not _check_path_accessible(out_dir, expect_dir=True):
            raise _BuildError(
                f"Output drive or folder became unavailable ({out_dir}) — "
                "was the PSP / USB drive disconnected?",
                code="output_drive_disconnected",
            )
        if iso_path is not None and not _check_path_accessible(iso_path, expect_dir=False):
            raise _BuildError(
                f"Source PS2 ISO became unavailable ({iso_path}) — "
                "was the drive disconnected?",
                code="iso_disconnected",
            )

    def _run_job(self, payload: dict[str, Any]) -> None:
        t0 = time.monotonic()
        update_only = bool(payload.get("update_only", False))
        dev_mode = bool(payload.get("dev_mode", False))
        include_fmv = bool(payload.get("include_fmv", True))
        quickmenu = dict(payload.get("quickmenu") or {})
        dev_opts = dict(payload.get("dev_options") or {})
        out_dir: Path | None = None
        iso_path: Path | None = None

        try:
            out_dir = validate_output_dir(str(payload.get("output_dir", "")), update_only=update_only)
            eboot_src = find_eboot(self.root)
            if eboot_src is None:
                raise _BuildError(
                    "You downloaded the source code without EBOOT.PBP — "
                    "download the ready-to-use release archive from GitHub Releases "
                    "(https://github.com/ITzSYUK/bfbb-psp/releases) or build EBOOT.PBP from source.",
                    code="missing_eboot",
                )
            out_dir.mkdir(parents=True, exist_ok=True)

            if update_only:
                self._update(
                    stage="copy",
                    progress=40.0,
                    current_file="EBOOT.PBP",
                    output_dir=str(out_dir),
                    log=f"Update-only mode: updating EBOOT & configs in {out_dir}",
                )
                self._check_cancel()
                shutil.copy2(eboot_src, out_dir / "EBOOT.PBP")
                info_src = eboot_src.parent / "build-info.json"
                if info_src.is_file():
                    shutil.copy2(info_src, out_dir / "build-info.json")
                ru_loc_src = eboot_src.parent / "ru_loc.bin"
                if ru_loc_src.is_file():
                    shutil.copy2(ru_loc_src, out_dir / "ru_loc.bin")
                self._check_cancel()
                self._update(stage="configs", progress=80.0, current_file="quickmenu.cfg")
                written_cfgs = write_runtime_configs(
                    out_dir, dev_mode=dev_mode, quickmenu=quickmenu, dev_opts=dev_opts
                )
                elapsed = round(time.monotonic() - t0, 1)
                self._update(
                    running=False,
                    cancelling=False,
                    status="done",
                    stage="done",
                    progress=100.0,
                    current_file="",
                    eta_seconds=0,
                    ended_at=datetime.now().astimezone().isoformat(),
                    summary={
                        "update_only": True,
                        "output_dir": str(out_dir),
                        "archives_converted": 0,
                        "fmvs_converted": 0,
                        "configs_written": written_cfgs,
                        "elapsed_seconds": elapsed,
                        "dev_mode": dev_mode,
                        "diagnostics_enabled": dev_mode and bool(dev_opts.get("diagnostics", False)),
                    },
                    log=f"Updated EBOOT.PBP + {len(written_cfgs)} config file(s) in {elapsed:.1f}s.",
                )
                return

            # Stage 1: Verify ISO
            iso_str = str(payload.get("iso_path", ""))
            self._update(
                stage="verify",
                progress=2.0,
                current_file=Path(iso_str).name if iso_str else "",
                output_dir=str(out_dir),
                log="Verifying PS2 ISO (SLUS_206.80 / SLES_519.68)...",
            )
            info = inspect_iso(iso_str, root=self.root)
            if not info["valid"]:
                raise ValueError(info["error"] or "Invalid PS2 ISO.")
            iso_path = Path(info["path"])
            index = ps2_iso.read_iso_index(iso_path)
            self._check_cancel()

            archives, preset_name = resolve_archive_list(dev_mode, dev_opts)
            missing = [a for a in archives if a.upper() not in index]
            if missing:
                raise ValueError(f"Requested archive(s) missing in ISO: {', '.join(missing[:8])}")

            has_hb00 = any(a.upper() == "HB/HB00.HIP" for a in archives)
            boot_scene = "HB00" if has_hb00 else "HB02"
            show_menu = 1 if has_hb00 else 0

            conv_kw = dict(BASE_PRODUCTION_CONV_KW)
            if dev_mode:
                if dev_opts.get("strip_sram", False):
                    conv_kw["strip_sram"] = True
                if dev_opts.get("merge_jsp", False):
                    conv_kw["merge_jsp"] = True
            verify_det = dev_mode and bool(dev_opts.get("verify_determinism", False))

            # Stage 2: Convert SB.INI + HIP/HOP archives in parallel
            raw_ini = ps2_iso.read_iso_file(iso_path, index, "SB.INI")
            out_ini = convert_hip_psp.patch_sb_ini(raw_ini, boot_scene=boot_scene, show_menu=show_menu)
            (out_dir / "SB.INI").write_bytes(out_ini)

            release = SUPPORTED_PS2_RELEASES.get(info.get("serial") or "", {})
            manifest: dict[str, Any] = {
                "schema": 1,
                "builder": f"BFBB PSP Builder {APP_VERSION}",
                "source_platform": release.get("source_platform", "PS2 SLUS-20680"),
                "target_platform": "PSP GU",
                "preset": preset_name,
                **{k: v for k, v in conv_kw.items()},
                "files": {
                    "SB.INI": {
                        "source_bytes": len(raw_ini),
                        "output_bytes": len(out_ini),
                        "boot_scene": boot_scene,
                        "show_menu": show_menu,
                    }
                },
            }

            total_arch = len(archives)
            cpu_count = os.cpu_count() or 2
            max_workers = max(1, min(cpu_count - 1 if cpu_count > 2 else cpu_count, 8, total_arch))
            self._update(
                stage="convert",
                progress=5.0,
                done_count=0,
                total_count=total_arch,
                log=(
                    f"Converting {total_arch} HIP/HOP archive(s) (preset={preset_name}, "
                    f"workers={max_workers}, boot={boot_scene}, show_menu={show_menu})..."
                ),
            )

            # Pre-scan BOOT.HIP + PLAT.HIP once when any archive uses PSB1 (--merge-simp).
            per_arch_kws = {
                a.upper(): build_archive_conv_kwargs(a.upper(), base_kw=conv_kw)
                for a in archives
            }
            need_simp_ctx = any(kw.get("merge_simp", False) for kw in per_arch_kws.values())
            need_boot_opaque = any(kw.get("optimize_world_strips", False) for kw in per_arch_kws.values())
            boot_anim_ids: set[int] | None = None
            boot_opaque_tex_names: set[str] | None = None
            boot_pipe_flags: dict[int, int] | None = None
            if need_simp_ctx or need_boot_opaque:
                self._check_cancel()
                if need_simp_ctx:
                    self._update(
                        stage="convert",
                        progress=4.0,
                        current_file="BOOT.HIP / PLAT.HIP",
                        log="Indexing shared BOOT.HIP + PLAT.HIP tables for PSB1 static prop batching...",
                    )
                try:
                    boot_anim_ids, boot_opaque_tex_names, boot_pipe_flags = (
                        convert_hip_psp.collect_boot_simp_context(
                            iso_path, index, rgba32_mode=conv_kw["rgba32_mode"]
                        )
                    )
                except FormatError:
                    if need_simp_ctx:
                        raise
                    boot_anim_ids, boot_opaque_tex_names, boot_pipe_flags = None, None, None
                self._check_cancel()

            jobs = []
            for a in archives:
                norm_rel = a.upper()
                akw = per_arch_kws[norm_rel]
                comp_lba = None
                comp_size = None
                if akw.get("merge_simp", False) and norm_rel.endswith(".HOP"):
                    hip_rel = norm_rel[:-4] + ".HIP"
                    if hip_rel in index:
                        comp_lba = index[hip_rel].lba
                        comp_size = index[hip_rel].size
                jobs.append(
                    {
                        "iso_path": str(iso_path),
                        "lba": index[norm_rel].lba,
                        "size": index[norm_rel].size,
                        "rel": norm_rel,
                        "out_path": str(out_dir / norm_rel),
                        "conv_kw": akw,
                        "verify_determinism": verify_det,
                        "companion_lba": comp_lba,
                        "companion_size": comp_size,
                        "boot_anim_ids": boot_anim_ids if akw.get("merge_simp", False) else None,
                        "boot_opaque_tex_names": (
                            boot_opaque_tex_names
                            if (akw.get("merge_simp", False) or akw.get("optimize_world_strips", False))
                            else None
                        ),
                        "boot_pipe_flags": boot_pipe_flags if akw.get("merge_simp", False) else None,
                    }
                )

            conv_start = time.monotonic()
            done_arch = 0
            # Weight: verify 5%, HIP/HOP 70% (5..75), FMV 18% (75..93), copy+cfg 7% (93..100).
            if max_workers == 1:
                for job in jobs:
                    self._check_cancel()
                    self._verify_paths_live(out_dir=out_dir, iso_path=iso_path)
                    rel, stats = _convert_archive_worker(job)
                    self._check_cancel()
                    manifest["files"][rel] = stats
                    done_arch += 1
                    elapsed_c = time.monotonic() - conv_start
                    rate = done_arch / max(elapsed_c, 0.01)
                    eta = int(round((total_arch - done_arch) / max(rate, 0.001)))
                    pct = 5.0 + 70.0 * (done_arch / max(total_arch, 1))
                    self._update(
                        progress=round(pct, 1),
                        current_file=rel,
                        done_count=done_arch,
                        total_count=total_arch,
                        eta_seconds=eta,
                        log=f"Converted {rel} ({stats['source_bytes']:,} -> {stats['output_bytes']:,} B)",
                    )
            else:
                ex = ProcessPoolExecutor(max_workers=max_workers)
                abort_done = self._register_pool(ex, kill_tree=False)
                completed_ok = False
                cancelled = False
                try:
                    self._check_cancel()
                    job_iter = iter(jobs)
                    pending: dict[Any, str] = {}
                    for _ in range(min(max_workers, len(jobs))):
                        j = next(job_iter)
                        pending[ex.submit(_convert_archive_worker, j)] = j["rel"]
                    last_drive_check = time.monotonic()
                    while pending:
                        if self._cancel_event.is_set():
                            cancelled = True
                            break
                        now = time.monotonic()
                        if now - last_drive_check >= 1.0:
                            last_drive_check = now
                            self._verify_paths_live(out_dir=out_dir, iso_path=iso_path)
                        finished, _ = wait(pending.keys(), timeout=0.25, return_when=FIRST_COMPLETED)
                        for fut in finished:
                            rel_hint = pending.pop(fut)
                            if self._cancel_event.is_set():
                                cancelled = True
                                break
                            rel, stats = fut.result()
                            manifest["files"][rel] = stats
                            done_arch += 1
                            elapsed_c = time.monotonic() - conv_start
                            rate = done_arch / max(elapsed_c, 0.01)
                            eta = int(round((total_arch - done_arch) / max(rate, 0.001)))
                            pct = 5.0 + 70.0 * (done_arch / max(total_arch, 1))
                            self._update(
                                progress=round(pct, 1),
                                current_file=rel_hint,
                                done_count=done_arch,
                                total_count=total_arch,
                                eta_seconds=eta,
                                log=f"Converted {rel} ({stats['source_bytes']:,} -> {stats['output_bytes']:,} B)",
                            )
                            if not self._cancel_event.is_set():
                                nxt = next(job_iter, None)
                                if nxt is not None:
                                    pending[ex.submit(_convert_archive_worker, nxt)] = nxt["rel"]
                        if cancelled:
                            break
                    if not cancelled:
                        completed_ok = True
                finally:
                    claimed = self._claim_pool(ex)
                    if completed_ok:
                        if claimed is not None:
                            try:
                                claimed[0].shutdown(wait=True, cancel_futures=False)
                            finally:
                                claimed[2].set()
                    else:
                        if claimed is not None:
                            try:
                                _abort_executor(claimed[0], kill_tree=claimed[1])
                            finally:
                                claimed[2].set()
                        else:
                            abort_done.wait(timeout=2.0)
                if cancelled:
                    raise _CancelledError()

            self._check_cancel()
            (out_dir / "manifest.json").write_text(
                json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
            )

            # Stage 3: Convert FMV cutscenes (.PSS/.PSP -> FMV/*.pmj)
            fmvs_converted = 0
            self._check_cancel()
            if include_fmv:
                ffmpeg_bin = find_ffmpeg_optional(self.root)
                if not ffmpeg_bin:
                    self._update(
                        stage="fmv",
                        progress=92.0,
                        warning="ffmpeg not found; skipped FMV video conversion (game remains playable).",
                    )
                else:
                    fmv_out_dir = out_dir / "FMV"
                    fmv_out_dir.mkdir(parents=True, exist_ok=True)
                    with tempfile.TemporaryDirectory(
                        prefix="bfbb_fmv_", ignore_cleanup_errors=True
                    ) as tmp_fmv:
                        self._update(
                            stage="fmv",
                            progress=76.0,
                            done_count=0,
                            total_count=int(info.get("expected_fmvs") or len(EXPECTED_FMV_NAMES)),
                            current_file="Extracting FMV videos...",
                            log=f"Extracting FMV videos using ffmpeg ({ffmpeg_bin})...",
                        )
                        extracted = convert_fmv_psp._extract_iso9660_fmvs(
                            iso_path, Path(tmp_fmv), cancel_check=self._check_cancel
                        )
                        self._check_cancel()
                        fmv_jobs = [
                            {
                                "src": str(pss_path),
                                "dst": str(
                                    fmv_out_dir
                                    / convert_fmv_psp.resolve_ps2_fmv_output_name(clean_name)
                                ),
                                "ffmpeg_bin": ffmpeg_bin,
                            }
                            for clean_name, pss_path in sorted(extracted)
                        ]
                        total_fmv = len(fmv_jobs)
                        fmv_workers = max(1, min(3, cpu_count, total_fmv))
                        fmv_start = time.monotonic()
                        ex_f = ProcessPoolExecutor(max_workers=fmv_workers)
                        abort_done_f = self._register_pool(ex_f, kill_tree=True)
                        completed_f = False
                        cancelled_f = False
                        try:
                            self._check_cancel()
                            fmv_iter = iter(fmv_jobs)
                            pending_f: dict[Any, str] = {}
                            for _ in range(min(fmv_workers, len(fmv_jobs))):
                                j = next(fmv_iter)
                                pending_f[ex_f.submit(_convert_fmv_worker, j)] = Path(j["dst"]).name
                            last_drive_check_f = time.monotonic()
                            while pending_f:
                                if self._cancel_event.is_set():
                                    cancelled_f = True
                                    break
                                now_f = time.monotonic()
                                if now_f - last_drive_check_f >= 1.0:
                                    last_drive_check_f = now_f
                                    self._verify_paths_live(out_dir=out_dir, iso_path=None)
                                finished_f, _ = wait(
                                    pending_f.keys(), timeout=0.25, return_when=FIRST_COMPLETED
                                )
                                for fut in finished_f:
                                    out_name = pending_f.pop(fut)
                                    if self._cancel_event.is_set():
                                        cancelled_f = True
                                        break
                                    name_done, finfo = fut.result()
                                    fmvs_converted += 1
                                    el_f = time.monotonic() - fmv_start
                                    rate_f = fmvs_converted / max(el_f, 0.01)
                                    eta_f = int(round((total_fmv - fmvs_converted) / max(rate_f, 0.001)))
                                    pct = 76.0 + 17.0 * (fmvs_converted / max(total_fmv, 1))
                                    self._update(
                                        progress=round(pct, 1),
                                        current_file=f"FMV/{out_name}",
                                        done_count=fmvs_converted,
                                        total_count=total_fmv,
                                        eta_seconds=eta_f,
                                        log=(
                                            f"Encoded FMV/{name_done} ({finfo['frames']} frames, "
                                            f"{finfo['total_bytes'] / (1024 * 1024):.2f} MiB)"
                                        ),
                                    )
                                    if not self._cancel_event.is_set():
                                        nxt_f = next(fmv_iter, None)
                                        if nxt_f is not None:
                                            pending_f[ex_f.submit(_convert_fmv_worker, nxt_f)] = Path(
                                                nxt_f["dst"]
                                            ).name
                                if cancelled_f:
                                    break
                            if not cancelled_f:
                                completed_f = True
                        finally:
                            claimed_f = self._claim_pool(ex_f)
                            if completed_f:
                                if claimed_f is not None:
                                    try:
                                        claimed_f[0].shutdown(wait=True, cancel_futures=False)
                                    finally:
                                        claimed_f[2].set()
                            else:
                                if claimed_f is not None:
                                    try:
                                        _abort_executor(claimed_f[0], kill_tree=claimed_f[1])
                                    finally:
                                        claimed_f[2].set()
                                else:
                                    abort_done_f.wait(timeout=2.0)
                        if cancelled_f:
                            raise _CancelledError()
            else:
                self._update(
                    stage="fmv",
                    progress=92.0,
                    log="FMV conversion skipped by user option.",
                )

            # Stage 4: Copy EBOOT.PBP + build-info.json
            self._check_cancel()
            self._update(
                stage="copy",
                progress=94.0,
                current_file="EBOOT.PBP",
                log=f"Copying EBOOT.PBP from {eboot_src}",
            )
            shutil.copy2(eboot_src, out_dir / "EBOOT.PBP")
            info_src = eboot_src.parent / "build-info.json"
            if info_src.is_file():
                shutil.copy2(info_src, out_dir / "build-info.json")
            ru_loc_src = eboot_src.parent / "ru_loc.bin"
            if ru_loc_src.is_file():
                shutil.copy2(ru_loc_src, out_dir / "ru_loc.bin")

            # Stage 5: Write runtime config files
            self._check_cancel()
            self._update(
                stage="configs",
                progress=97.0,
                current_file="quickmenu.cfg",
                log="Writing runtime configuration files...",
            )
            written_cfgs = write_runtime_configs(
                out_dir, dev_mode=dev_mode, quickmenu=quickmenu, dev_opts=dev_opts
            )

            elapsed = round(time.monotonic() - t0, 1)
            self._update(
                running=False,
                cancelling=False,
                status="done",
                stage="done",
                progress=100.0,
                current_file="",
                eta_seconds=0,
                ended_at=datetime.now().astimezone().isoformat(),
                summary={
                    "update_only": False,
                    "output_dir": str(out_dir),
                    "archives_converted": done_arch,
                    "fmvs_converted": fmvs_converted,
                    "configs_written": written_cfgs,
                    "elapsed_seconds": elapsed,
                    "preset": preset_name,
                    "dev_mode": dev_mode,
                    "diagnostics_enabled": dev_mode and bool(dev_opts.get("diagnostics", False)),
                },
                log=(
                    f"Build complete in {elapsed:.1f}s! "
                    f"Archives: {done_arch}, FMVs: {fmvs_converted}, Configs: {len(written_cfgs)}."
                ),
            )
        except _CancelledError:
            self._update(
                running=False,
                cancelling=False,
                status="cancelled",
                stage="cancelled",
                current_file="",
                eta_seconds=None,
                ended_at=datetime.now().astimezone().isoformat(),
                log="Build cancelled by user.",
            )
        except Exception as exc:
            if self._cancel_event.is_set():
                self._update(
                    running=False,
                    cancelling=False,
                    status="cancelled",
                    stage="cancelled",
                    current_file="",
                    eta_seconds=None,
                    ended_at=datetime.now().astimezone().isoformat(),
                    log="Build cancelled by user.",
                )
                return
            err_code = getattr(exc, "code", None)
            err_msg = str(exc)
            if err_code is None:
                classified = _classify_io_error(exc, out_dir=out_dir, iso_path=iso_path)
                if classified is not None:
                    err_code, err_msg = classified
            self._update(
                running=False,
                cancelling=False,
                status="error",
                stage="error",
                current_file="",
                eta_seconds=None,
                error=err_msg,
                error_code=err_code,
                ended_at=datetime.now().astimezone().isoformat(),
                log=f"ERROR: {err_msg}",
            )


class _CancelledError(Exception):
    pass


class _BuildError(RuntimeError):
    def __init__(self, message: str, *, code: str) -> None:
        super().__init__(message)
        self.code = code


def make_server(
    *,
    host: str = "127.0.0.1",
    port: int = 0,
    root: Path = ROOT,
    static_dir: Path = STATIC_DIR,
    csrf_token: str | None = None,
) -> tuple[ThreadingHTTPServer, str, BuildManager]:
    token = csrf_token or secrets.token_urlsafe(32)
    manager = BuildManager(root=root)

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args: Any) -> None:  # noqa: A002
            return  # Keep terminal clean

        def _allowed_host(self) -> bool:
            host_hdr = (self.headers.get("Host") or "").strip().lower()
            if not host_hdr:
                return True
            allowed_port = self.server.server_address[1]
            return host_hdr in (
                f"127.0.0.1:{allowed_port}",
                f"localhost:{allowed_port}",
                "127.0.0.1",
                "localhost",
            )

        def _check_csrf(self) -> bool:
            got = self.headers.get("X-BFBB-Token") or ""
            return secrets.compare_digest(got, token)

        def _send_json(self, code: int, data: Any) -> None:
            raw = json.dumps(data, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(raw)

        def _read_json(self) -> dict[str, Any]:
            length = int(self.headers.get("Content-Length") or "0")
            if length > 1024 * 1024:
                raise ValueError("Request body too large.")
            body = self.rfile.read(length) if length > 0 else b"{}"
            parsed = json.loads(body.decode("utf-8"))
            if not isinstance(parsed, dict):
                raise ValueError("JSON object expected.")
            return parsed

        def _serve_static(self, rel: str) -> None:
            safe = rel.lstrip("/") or "index.html"
            if ".." in Path(safe).parts:
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "Forbidden"})
                return
            target = (static_dir / safe).resolve()
            if not target.is_file() or static_dir.resolve() not in target.parents:
                self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found"})
                return
            data = target.read_bytes()
            if safe == "index.html":
                text = data.decode("utf-8").replace("__BFBB_CSRF_TOKEN__", token)
                data = text.encode("utf-8")
            ctype = mimetypes.guess_type(str(target))[0] or "application/octet-stream"
            if ctype.startswith("text/") or ctype in ("application/javascript", "application/json"):
                ctype += "; charset=utf-8"
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self) -> None:  # noqa: N802
            if not self._allowed_host():
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "Invalid Host header"})
                return
            parsed = urlparse(self.path)
            path = parsed.path

            if path == "/api/info":
                eboot = find_eboot(root)
                ff = find_ffmpeg_optional(root)
                self._send_json(
                    HTTPStatus.OK,
                    {
                        "version": APP_VERSION,
                        "eboot_available": eboot is not None,
                        "eboot_info": read_eboot_info(eboot),
                        "ffmpeg_available": ff is not None,
                        "ffmpeg_path": ff,
                        "expected_archives": len(EXPECTED_ARCHIVES),
                        "expected_fmvs": len(EXPECTED_FMV_NAMES),
                        "presets": {k: len(v) for k, v in convert_hip_psp.ARCHIVE_PRESETS.items()},
                        "cpu_count": os.cpu_count() or 2,
                        "platform": sys.platform,
                    },
                )
                return

            if path == "/api/drives":
                self._send_json(HTTPStatus.OK, {"drives": detect_drives()})
                return

            if path == "/api/status":
                self._send_json(HTTPStatus.OK, manager.snapshot())
                return

            if path == "/api/events":
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                q = manager.subscribe()
                try:
                    while True:
                        try:
                            event = q.get(timeout=10.0)
                            payload = f"data: {json.dumps(event, ensure_ascii=False)}\n\n".encode("utf-8")
                            self.wfile.write(payload)
                            self.wfile.flush()
                        except queue.Empty:
                            self.wfile.write(b": keepalive\n\n")
                            self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
                finally:
                    manager.unsubscribe(q)
                return

            if path in ("/", "/index.html", "/style.css", "/app.js", "/favicon.ico"):
                if path == "/favicon.ico":
                    self.send_response(HTTPStatus.NO_CONTENT)
                    self.end_headers()
                    return
                self._serve_static("index.html" if path == "/" else path)
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found"})

        def do_POST(self) -> None:  # noqa: N802
            if not self._allowed_host():
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "Invalid Host header"})
                return
            if not self._check_csrf():
                self._send_json(HTTPStatus.FORBIDDEN, {"error": "Invalid CSRF token"})
                return
            parsed = urlparse(self.path)
            path = parsed.path

            try:
                body = self._read_json()
            except ValueError as exc:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
                return

            if path == "/api/pick-iso":
                res = _run_native_dialog("iso", str(body.get("initial_dir", "")))
                self._send_json(HTTPStatus.OK, res)
                return

            if path == "/api/pick-dir":
                res = _run_native_dialog("dir", str(body.get("initial_dir", "")))
                self._send_json(HTTPStatus.OK, res)
                return

            if path == "/api/inspect-iso":
                res = inspect_iso(str(body.get("path", "")), root=root)
                self._send_json(HTTPStatus.OK, res)
                return

            if path == "/api/build":
                try:
                    snap = manager.start(body)
                except RuntimeError as exc:
                    self._send_json(HTTPStatus.CONFLICT, {"error": str(exc)})
                    return
                self._send_json(HTTPStatus.ACCEPTED, snap)
                return

            if path == "/api/cancel":
                ok = manager.cancel()
                self._send_json(HTTPStatus.OK, {"cancelled": ok})
                return

            if path == "/api/open-folder":
                raw_path = str(body.get("path", "")).strip()
                if not raw_path:
                    self._send_json(HTTPStatus.BAD_REQUEST, {"error": "Missing path"})
                    return
                ok = _open_folder_native(Path(raw_path).expanduser().resolve())
                self._send_json(HTTPStatus.OK, {"opened": ok})
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found"})

    server = ThreadingHTTPServer((host, port), Handler)
    server.daemon_threads = True
    return server, token, manager


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="BFBB PSP Builder local web converter")
    parser.add_argument("--port", type=int, default=0, help="Port on 127.0.0.1 (0 = auto free port)")
    parser.add_argument("--no-browser", action="store_true", help="Do not open browser automatically")
    args = parser.parse_args(argv)

    server, _token, _mgr = make_server(host="127.0.0.1", port=args.port)
    actual_port = server.server_address[1]
    url = f"http://127.0.0.1:{actual_port}/"
    print(f"BFBB PSP Builder v{APP_VERSION} running at {url}")
    print("Press Ctrl+C to stop.")
    if not args.no_browser:
        threading.Timer(0.25, lambda: webbrowser.open(url)).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping BFBB PSP Builder...")
    finally:
        _mgr.cancel()
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
