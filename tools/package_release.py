#!/usr/bin/env python3
"""Package a clean self-contained BFBB PSP Builder release ZIP (zero game assets/SDKs)."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]

MINIMAL_CONVERTER_FILES = (
    "tools/web_builder.py",
    "tools/convert_hip_psp.py",
    "tools/convert_fmv_psp.py",
    "tools/hip.py",
    "tools/ps2_iso.py",
    "tools/ps2_geometry.py",
    "tools/ps2_texture.py",
    "tools/psp_pvs.py",
    "tools/psp_simp_batch.py",
    "tools/rw_stream.py",
)

WEB_ASSETS = (
    "tools/web_builder/index.html",
    "tools/web_builder/style.css",
    "tools/web_builder/app.js",
)

LAUNCHERS = (
    "Start-BFBB-Builder.bat",
    "Start-BFBB-Builder.sh",
    "Start-BFBB-Builder.command",
)

LEGAL_FILES = (
    "LICENSE",
    "THIRD_PARTY_NOTICES.md",
)

FORBIDDEN_SUFFIXES = {".iso", ".gcm", ".dol", ".hip", ".hop", ".pmj", ".pss", ".bik", ".elf", ".prx", ".o", ".a"}
FORBIDDEN_PARTS = {"rwsdk", "dolphin", "bink", "external", "iso", "reports", "archive", ".agents"}

QUICK_README_TXT = """BFBB PSP Builder — Quick Start
==============================

1. Run the launcher for your OS:
   - Windows: double-click Start-BFBB-Builder.bat
   - Linux:   ./Start-BFBB-Builder.sh
   - macOS:   ./Start-BFBB-Builder.command
2. In your browser (EN / RU), select your own PS2 USA ISO (SLUS-20680)
   and an output folder (or a connected PSP drive).
3. Click "Build PSP Port", then copy the output folder to:
   ms0:/PSP/GAME/BFBB_PSP/
4. Enable ARK "Use Extra Memory" on PSP and launch from XMB!

Legal Notice:
No game assets, ISOs, or proprietary SDKs are included in this archive.
See LICENSE and THIRD_PARTY_NOTICES.md for full attribution.
"""


def _assert_clean_arcname(arcname: str) -> None:
    p = Path(arcname)
    if p.suffix.lower() in FORBIDDEN_SUFFIXES:
        raise ValueError(f"Refusing to package forbidden file type: {arcname}")
    for part in p.parts:
        if part.lower() in FORBIDDEN_PARTS:
            raise ValueError(f"Refusing to package forbidden path segment '{part}': {arcname}")


def build_release_zip(
    *,
    output_zip: Path,
    root: Path = ROOT,
    eboot: Path | None = None,
    python_embed: Path | None = None,
    ffmpeg_bin: Path | None = None,
) -> list[str]:
    """Assemble release archive and return list of packed arcnames."""
    output_zip = Path(output_zip).resolve()
    output_zip.parent.mkdir(parents=True, exist_ok=True)
    packed: list[str] = []

    with zipfile.ZipFile(output_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        def add_file(src: Path, arcname: str, *, executable: bool = False) -> None:
            arcname = arcname.replace("\\", "/")
            _assert_clean_arcname(arcname)
            info = zipfile.ZipInfo.from_file(src, arcname=arcname)
            if executable:
                info.external_attr = (0o100755 & 0xFFFF) << 16
            zf.writestr(info, src.read_bytes(), compress_type=zipfile.ZIP_DEFLATED)
            packed.append(arcname)

        for rel in (*MINIMAL_CONVERTER_FILES, *WEB_ASSETS):
            src = root / rel
            if not src.is_file():
                raise FileNotFoundError(f"Required release file missing: {src}")
            add_file(src, rel)

        for rel in LAUNCHERS:
            src = root / rel
            if not src.is_file():
                raise FileNotFoundError(f"Launcher missing: {src}")
            add_file(src, rel, executable=rel.endswith((".sh", ".command")))

        for rel in LEGAL_FILES:
            src = root / rel
            if src.is_file():
                add_file(src, rel)

        zf.writestr("README.txt", QUICK_README_TXT.encode("utf-8"))
        packed.append("README.txt")

        eboot_src = eboot
        if eboot_src is None:
            for cand in (
                root / "prebuilt" / "EBOOT.PBP",
                root / "build" / "psp" / "port" / "release" / "EBOOT.PBP",
            ):
                if cand.is_file():
                    eboot_src = cand
                    break
        if eboot_src is not None and eboot_src.is_file():
            add_file(eboot_src, "prebuilt/EBOOT.PBP")
            bi = eboot_src.parent / "build-info.json"
            if bi.is_file():
                add_file(bi, "prebuilt/build-info.json")

        if python_embed is not None:
            if not python_embed.is_dir():
                raise FileNotFoundError(f"--python-embed directory not found: {python_embed}")
            for item in sorted(python_embed.rglob("*")):
                if item.is_file():
                    rel = item.relative_to(python_embed).as_posix()
                    add_file(item, f"python-embed/{rel}")

        if ffmpeg_bin is not None:
            if not ffmpeg_bin.is_file():
                raise FileNotFoundError(f"--ffmpeg file not found: {ffmpeg_bin}")
            add_file(ffmpeg_bin, f"bin/{ffmpeg_bin.name}", executable=not ffmpeg_bin.name.lower().endswith(".exe"))

    return packed


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", default="1.0.0", help="Release version string")
    parser.add_argument("--tag", default="portable", help="Package tag (e.g. win64, source-kit)")
    parser.add_argument("--output", type=Path, default=None, help="Explicit output .zip path")
    parser.add_argument("--eboot", type=Path, default=None, help="Optional EBOOT.PBP to bundle as prebuilt/EBOOT.PBP")
    parser.add_argument("--python-embed", type=Path, default=None, help="Optional portable Python directory")
    parser.add_argument("--ffmpeg", type=Path, default=None, help="Optional ffmpeg binary to bundle in bin/")
    args = parser.parse_args(argv)

    out_zip = args.output or (ROOT / "build" / "release" / f"bfbb-psp-release-{args.version}-{args.tag}.zip")
    packed = build_release_zip(
        output_zip=out_zip,
        root=ROOT,
        eboot=args.eboot,
        python_embed=args.python_embed,
        ffmpeg_bin=args.ffmpeg,
    )
    print(f"Packaged {len(packed)} files -> {out_zip} ({out_zip.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
