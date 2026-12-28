"""Inventory a scene and explicitly supplied shared packages, without converting assets."""

import argparse
from collections import defaultdict
from pathlib import Path
import re
import sys

import json
import os
import tempfile


def write_report(result, output=None, inputs=()):
    text = json.dumps(result, ensure_ascii=False, indent=2, sort_keys=True) + "\n"
    if output is None:
        print(text, end="")
        return
    destination = Path(output).resolve()
    if destination in {Path(item).resolve() for item in inputs}:
        raise ValueError("Report cannot overwrite an input file")
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                         dir=destination.parent, delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(text)
        os.replace(temporary, destination)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)

if __package__:
    from .hip import inspect_file
else:
    from hip import inspect_file


def inventory(root, scene, output):
    if not re.fullmatch(r"[A-Z0-9]{4}", scene):
        raise ValueError("scene ID должен содержать четыре символа A–Z/0–9")
    root, output = Path(root).resolve(), Path(output).resolve()
    paths = [root / scene[:2].lower() / f"{scene.lower()}.{extension}" for extension in ("HIP", "HOP")]
    shared = [root / name for name in ("boot.HIP", "font.HIP", "font2.HIP", "sp/spsb.HIP", "sp/spsb.HOP")]
    if not all(path.is_file() for path in paths):
        raise ValueError("Отсутствует обязательная пара HIP/HOP выбранной сцены")
    packages, by_id, inputs = [], defaultdict(list), []
    for path in paths + [path for path in shared if path.is_file()]:
        report = inspect_file(path)
        relative = path.relative_to(root).as_posix()
        packages.append({"path": relative, "sha256": report["sha256"],
                         "file_bytes": report["file_size"], "payload_bytes": report["payload_bytes"],
                         "asset_count": report["asset_count"], "types": report["types"]})
        for asset in report["assets"]:
            by_id[asset["id"]].append({"package": relative, **asset})
        inputs.append(path)
        write_report(report, output / (relative.replace("/", "_") + ".json"), [path])
    conflicts = []
    for aid, candidates in sorted(by_id.items()):
        variants = {(item["type"], item["sha256"]) for item in candidates}
        if len(variants) > 1:
            conflicts.append({"id": aid, "variants": candidates})
    scene_assets = [item for candidates in by_id.values() for item in candidates
                    if item["package"] in [path.relative_to(root).as_posix() for path in paths]]
    result = {"schema": 1, "scene_id": scene, "scene_id_hex": scene.encode("ascii").hex().upper(),
              "packages": packages, "unique_ids": len(by_id),
              "scene_table_entries": len(scene_assets), "conflicting_ids": conflicts,
              "scene_resources": sorted(scene_assets, key=lambda item: (item["type"], item["id"])),
              "limitations": ["Shared packages are candidates, not a proven complete dependency closure.",
                              "Conflicting IDs require original loading/override order; no winner is selected.",
                              "Object/event, geometry/material and animation references are not decoded.",
                              "File and payload sizes are not PSP runtime RAM measurements."]}
    write_report(result, output / "scene-manifest.json", inputs)
    return result


def main():
    parser = argparse.ArgumentParser(description="Инвентарь сцены и доступных общих пакетов BFBB")
    parser.add_argument("root", type=Path, help="Каталог files после извлечения ISO")
    parser.add_argument("--scene", default="HB02")
    parser.add_argument("--output-dir", required=True, type=Path)
    args = parser.parse_args()
    try:
        result = inventory(args.root, args.scene.upper(), args.output_dir)
        print(f"{result['scene_id']}: пакетов {len(result['packages'])}, "
              f"записей сцены {result['scene_table_entries']}, конфликтующих ID {len(result['conflicting_ids'])}")
        return 0
    except (OSError, ValueError) as error:
        print(f"Ошибка: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
