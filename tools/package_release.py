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

def _make_quick_readme(*, bundled_python: bool, bundled_ffmpeg: bool) -> str:
    extra = []
    if bundled_python and bundled_ffmpeg:
        extra.append("All-in-one Windows x64 package: Python and ffmpeg are bundled inside.")
        extra.append("No extra software installation is required — just run Start-BFBB-Builder.bat.")
    elif bundled_python:
        extra.append("Bundled portable Python included — no Python installation required on Windows.")
    elif bundled_ffmpeg:
        extra.append("Bundled ffmpeg included in bin/ for FMV cutscene conversion.")
    banner = ("\n" + "\n".join(extra) + "\n") if extra else ""
    return (
        "BFBB PSP Builder — Quick Start\n"
        "==============================\n"
        f"{banner}\n"
        "1. Run the launcher for your OS:\n"
        "   - Windows: double-click Start-BFBB-Builder.bat\n"
        "   - Linux:   ./Start-BFBB-Builder.sh\n"
        "   - macOS:   ./Start-BFBB-Builder.command\n"
        "2. In your browser (EN / RU), select your own PS2 ISO (USA SLUS-20680 or Europe PAL SLES-51968)\n"
        "   and an output folder (or a connected PSP drive).\n"
        "3. Click \"Build PSP Port\", then copy the output folder to:\n"
        "   ms0:/PSP/GAME/BFBB_PSP/\n"
        "4. Enable ARK \"Use Extra Memory\" on PSP and launch from XMB!\n"
        "\n"
        "Legal Notice:\n"
        "No game assets, ISOs, or proprietary SDKs are included in this archive.\n"
        "See LICENSE and THIRD_PARTY_NOTICES.md (and bin/FFMPEG-LICENSE.txt if bundled)\n"
        "for full attribution and licenses.\n"
    )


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
    ru_loc: Path | None = None,
    python_embed: Path | None = None,
    ffmpeg_bin: Path | None = None,
) -> list[str]:
    """Assemble release archive and return list of packed arcnames."""
    output_zip = Path(output_zip).resolve()
    output_zip.parent.mkdir(parents=True, exist_ok=True)
    packed: list[str] = []

    with zipfile.ZipFile(output_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        def add_file(src: Path, arcname: str, *, executable: bool = False, normalize_lf: bool = False) -> None:
            arcname = arcname.replace("\\", "/")
            _assert_clean_arcname(arcname)
            info = zipfile.ZipInfo.from_file(src, arcname=arcname)
            if executable:
                info.external_attr = (0o100755 & 0xFFFF) << 16
            data = src.read_bytes()
            if normalize_lf:
                data = data.replace(b"\r\n", b"\n")
            zf.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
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
            is_posix_script = rel.endswith((".sh", ".command"))
            add_file(src, rel, executable=is_posix_script, normalize_lf=is_posix_script)

        for rel in LEGAL_FILES:
            src = root / rel
            if src.is_file():
                add_file(src, rel)

        readme_txt = _make_quick_readme(
            bundled_python=python_embed is not None,
            bundled_ffmpeg=ffmpeg_bin is not None,
        )
        zf.writestr("README.txt", readme_txt.encode("utf-8"))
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

        ru_loc_src = ru_loc
        if ru_loc_src is None and eboot_src is not None:
            cand_ru = eboot_src.parent / "ru_loc.bin"
            if cand_ru.is_file():
                ru_loc_src = cand_ru
        if ru_loc_src is not None:
            if not ru_loc_src.is_file():
                raise FileNotFoundError(f"--ru-loc file not found: {ru_loc_src}")
            add_file(ru_loc_src, "prebuilt/ru_loc.bin")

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
            for lic_name in ("FFMPEG-LICENSE.txt", "LICENSE.txt", "COPYING.LGPLv2.1"):
                lic_path = ffmpeg_bin.parent / lic_name
                if lic_path.is_file():
                    add_file(lic_path, "bin/FFMPEG-LICENSE.txt")
                    break

    return packed


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", default="1.0.0", help="Release version string")
    parser.add_argument("--tag", default="portable", help="Package tag (e.g. win64, source-kit)")
    parser.add_argument("--output", type=Path, default=None, help="Explicit output .zip path")
    parser.add_argument("--eboot", type=Path, default=None, help="Optional EBOOT.PBP to bundle as prebuilt/EBOOT.PBP")
    parser.add_argument("--ru-loc", type=Path, default=None, help="Optional ru_loc.bin to bundle as prebuilt/ru_loc.bin")
    parser.add_argument("--python-embed", type=Path, default=None, help="Optional portable Python directory")
    parser.add_argument("--ffmpeg", type=Path, default=None, help="Optional ffmpeg binary to bundle in bin/")
    args = parser.parse_args(argv)

    out_zip = args.output or (ROOT / "build" / "release" / f"bfbb-psp-release-{args.version}-{args.tag}.zip")
    packed = build_release_zip(
        output_zip=out_zip,
        root=ROOT,
        eboot=args.eboot,
        ru_loc=args.ru_loc,
        python_embed=args.python_embed,
        ffmpeg_bin=args.ffmpeg,
    )
    print(f"Packaged {len(packed)} files -> {out_zip} ({out_zip.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
