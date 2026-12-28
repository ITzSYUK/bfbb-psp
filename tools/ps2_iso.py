"""Bounded ISO9660 reader for PlayStation 2 BFBB discs (SLUS-20680)."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
from pathlib import Path
import struct

try:
    from .hip import FormatError
except ImportError:
    from hip import FormatError

SECTOR_SIZE = 2048


@dataclass(frozen=True)
class IsoEntry:
    path: str
    lba: int
    size: int


def read_iso_index(iso_path: Path) -> dict[str, IsoEntry]:
    """Parse ISO9660 directory tree and return UPPERCASE POSIX path -> IsoEntry."""
    iso_path = Path(iso_path)
    file_size = iso_path.stat().st_size
    if file_size < 17 * SECTOR_SIZE:
        raise FormatError("PS2 ISO слишком мал для Primary Volume Descriptor")

    with iso_path.open("rb") as stream:
        stream.seek(16 * SECTOR_SIZE)
        pvd = stream.read(SECTOR_SIZE)
        if len(pvd) != SECTOR_SIZE or pvd[0:6] != b"\x01CD001":
            raise FormatError("Отсутствует ISO9660 Primary Volume Descriptor (CD001)")
        root_lba = struct.unpack_from("<I", pvd, 158)[0]
        root_size = struct.unpack_from("<I", pvd, 166)[0]
        if root_lba * SECTOR_SIZE + root_size > file_size:
            raise FormatError("Корневой каталог ISO9660 выходит за границы образа")

        entries: dict[str, IsoEntry] = {}
        visited_dirs: set[tuple[int, int]] = set()

        def walk(lba: int, size: int, prefix: str, depth: int) -> None:
            if depth > 16:
                raise FormatError("Слишком глубокая иерархия каталогов ISO9660")
            key = (lba, size)
            if key in visited_dirs:
                raise FormatError("Цикл каталогов в ISO9660")
            visited_dirs.add(key)
            if lba * SECTOR_SIZE + size > file_size:
                raise FormatError("Каталог ISO9660 выходит за границы образа")
            stream.seek(lba * SECTOR_SIZE)
            data = stream.read(size)
            pos = 0
            while pos < len(data):
                rec_len = data[pos]
                if rec_len == 0:
                    pos = ((pos // SECTOR_SIZE) + 1) * SECTOR_SIZE
                    continue
                if rec_len < 34 or pos + rec_len > len(data):
                    raise FormatError("Некорректная длина записи ISO9660")
                flba = struct.unpack_from("<I", data, pos + 2)[0]
                fsize = struct.unpack_from("<I", data, pos + 10)[0]
                flags = data[pos + 25]
                nlen = data[pos + 32]
                if 33 + nlen > rec_len:
                    raise FormatError("Имя записи ISO9660 выходит за пределы записи")
                raw_name = data[pos + 33 : pos + 33 + nlen]
                pos += rec_len
                if raw_name in (b"\x00", b"\x01"):
                    continue
                name = raw_name.decode("ascii", errors="strict").split(";", 1)[0]
                if not name or "/" in name or "\\" in name or name in (".", ".."):
                    raise FormatError(f"Недопустимое имя файла ISO9660: {name!r}")
                rel = f"{prefix}/{name}" if prefix else name
                if flags & 2:
                    walk(flba, fsize, rel, depth + 1)
                else:
                    if flba * SECTOR_SIZE + fsize > file_size:
                        raise FormatError(f"Файл ISO9660 {rel} выходит за границы образа")
                    entries[rel.upper()] = IsoEntry(rel.upper(), flba, fsize)

        walk(root_lba, root_size, "", 0)
        return entries


def read_iso_file(iso_path: Path, index: dict[str, IsoEntry], rel_path: str) -> bytes:
    """Read a single file from an ISO9660 image by case-insensitive relative path."""
    key = rel_path.replace("\\", "/").lstrip("/").upper()
    if key not in index:
        raise FileNotFoundError(f"Файл {rel_path!r} не найден в PS2 ISO")
    entry = index[key]
    with Path(iso_path).open("rb") as stream:
        stream.seek(entry.lba * SECTOR_SIZE)
        data = stream.read(entry.size)
    if len(data) != entry.size:
        raise FormatError(f"Неполное чтение {rel_path!r} из PS2 ISO")
    return data


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with Path(path).open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()
