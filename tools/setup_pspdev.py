"""Install the approved, pinned Linux PSPDEV archive inside this project only."""

import argparse
import hashlib
import json
from pathlib import Path
import sys
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
VERSION = "v20261001"
ARCHIVE = "pspdev-ubuntu-latest-x86_64.tar.gz"
URL = f"https://github.com/pspdev/pspdev/releases/download/{VERSION}/{ARCHIVE}"
SHA256 = "a86efe624e770005290919617859e9df24bd8fcd3e364f4587f23ec7364b0acd"


def main():
    parser = argparse.ArgumentParser(description="Локальная установка закреплённого PSPDEV после согласования")
    parser.add_argument("--install", action="store_true", required=True)
    parser.parse_args()
    if not sys.platform.startswith("linux"):
        raise SystemExit("Запустите установку в существующей Ubuntu/WSL, см. README.md")
    directory = ROOT / "external" / "toolchains" / VERSION
    directory.mkdir(parents=True, exist_ok=True)
    archive = directory / ARCHIVE
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        try:
            print(f"Downloading {URL}", flush=True)
            with urllib.request.urlopen(URL, timeout=60) as response, partial.open("wb") as output:
                while block := response.read(1024 * 1024):
                    output.write(block)
            partial.replace(archive)
        finally:
            partial.unlink(missing_ok=True)
    with archive.open("rb") as stream:
        actual = hashlib.file_digest(stream, "sha256").hexdigest()
    if actual != SHA256:
        raise SystemExit(f"SHA-256 mismatch: expected {SHA256}, got {actual}; archive not extracted")
    destination = directory / "pspdev"
    receipt = directory / "installation.json"
    if destination.exists() and not receipt.exists():
        raise SystemExit("Обнаружена незавершённая установка: проверьте её вручную; файлы не изменены")
    if not destination.exists():
        print("SHA-256 verified; extracting into project", flush=True)
        with tarfile.open(archive) as source:
            members = source.getmembers()
            if any(not Path(member.name).parts or Path(member.name).parts[0] != "pspdev"
                   or ".." in Path(member.name).parts or Path(member.name).is_absolute()
                   for member in members):
                raise SystemExit("Unexpected archive paths; extraction refused")
            source.extractall(directory, members=members, filter="data")
        receipt.write_text(json.dumps({"release": VERSION, "archive_url": URL, "sha256": SHA256},
                                      indent=2) + "\n", encoding="utf-8")
    # Make and PSPSDK split include paths on spaces. Only this temporary alias is outside the project.
    alias = Path("/tmp/bfbb-pspdev-v20261001")
    if alias.is_symlink():
        if alias.resolve() != destination.resolve():
            raise SystemExit(f"Alias already points to another directory: {alias}")
    elif alias.exists():
        raise SystemExit(f"Alias occupied: {alias}")
    else:
        alias.symlink_to(destination, target_is_directory=True)
    print(f"Ready: {destination}\nFor this shell only: export PSPDEV={alias}\n"
          'export PATH="$PSPDEV/bin:$PATH"', flush=True)


if __name__ == "__main__":
    main()
