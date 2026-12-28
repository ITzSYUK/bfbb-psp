"""Read-only HIP/HOP table inspection; no game asset decoding.

Layout reference: bfbbdecomp xhipio.cpp / xpkrsvc.cpp at the commit in sources.lock.json.
Archive integers are big-endian, regardless of the platform of the asset payload.
"""

from collections import Counter
from dataclasses import dataclass
import hashlib
import mmap
from pathlib import Path
import struct


class FormatError(ValueError):
    pass


def links(asset,start):
    data=asset['data']
    if len(data)<8 or start<8 or len(data)!=start+data[5]*32:
        raise FormatError('Invalid event link extent')
    return [struct.unpack_from('>2H7I',data,start+i*32) for i in range(data[5])]


@dataclass(frozen=True)
class Chunk:
    tag: bytes
    start: int
    end: int


def chunks(data, start, end):
    """HIPLBlockEnter/Exit round odd payloads up to two bytes."""
    if not 0 <= start <= end <= len(data):
        raise FormatError("Диапазон контейнера выходит за границы файла")
    while start < end:
        if end - start < 8:
            raise FormatError(f"Оборванный заголовок блока по адресу {start}")
        tag, size = struct.unpack_from(">4sI", data, start)
        payload = start + 8
        stop = payload + size
        padded = stop + (size & 1)
        if stop > end or padded > end:
            raise FormatError(f"Блок {tag!r} выходит за границы контейнера")
        yield Chunk(tag, payload, stop)
        start = padded


def words(data, chunk, count, offset=0):
    if offset < 0 or count < 0 or offset + count * 4 > chunk.end - chunk.start:
        raise FormatError(f"Недостаточно полей в {chunk.tag!r}")
    return struct.unpack_from(f">{count}I", data, chunk.start + offset)


def fourcc(raw):
    return raw.decode("ascii", errors="backslashreplace")


def hip_string(data, start, end):
    if not 0 <= start < end <= len(data):
        raise FormatError("Строка HIP выходит за границы блока")
    stop = data.find(b"\0", start, end)
    if stop < 0 or stop - start > 4096:
        raise FormatError("Незавершённая или слишком длинная строка HIP")
    following = stop + 1 + ((stop + 1 - start) & 1)
    if following > end:
        raise FormatError("Отсутствует выравнивание строки HIP")
    return data[start:stop].decode("utf-8", errors="backslashreplace"), following


def inspect_data(data):
    if len(data) < 8 or data[:4] != b"HIPA":
        raise FormatError("Ожидался HIP/HOP с первым блоком HIPA")
    top = list(chunks(data, 0, len(data)))
    if top[0].end != top[0].start:
        raise FormatError("Неподдерживаемый непустой блок HIPA")
    groups = {}
    for item in top:
        if item.tag in groups:
            raise FormatError(f"Повторный корневой блок {item.tag!r}")
        groups[item.tag] = item
    if not {b"PACK", b"DICT", b"STRM"} <= groups.keys():
        raise FormatError("Отсутствует PACK, DICT или STRM")
    pack = groups[b"PACK"]
    metadata = {}
    for item in chunks(data, pack.start, pack.end):
        if item.tag in metadata:
            raise FormatError(f"Повторный блок PACK/{item.tag!r}")
        metadata[item.tag] = item
    if not {b"PVER", b"PCNT"} <= metadata.keys():
        raise FormatError("Отсутствует PVER или PCNT")
    pver = words(data, metadata[b"PVER"], 2)
    if pver[0] not in (2, 3):
        raise FormatError(f"Непроверенная версия HIP: {pver[0]}")
    asset_count, layer_count, _, _, _ = words(data, metadata[b"PCNT"], 5)
    assets = {}
    layers = []
    dictionary = groups[b"DICT"]
    seen_tables = set()
    for table in chunks(data, dictionary.start, dictionary.end):
        if table.tag not in (b"ATOC", b"LTOC"):
            continue
        if table.tag in seen_tables:
            raise FormatError(f"Повторная таблица {table.tag!r}")
        seen_tables.add(table.tag)
        for item in chunks(data, table.start, table.end):
            if table.tag == b"ATOC" and item.tag == b"AHDR":
                aid, kind, offset, size, padding, flags = words(data, item, 6)
                if aid in assets:
                    raise FormatError(f"Повторный ID ресурса {aid:08X}")
                assets[aid] = {
                    "id": f"{aid:08X}", "type": fourcc(struct.pack(">I", kind)),
                    "offset": offset, "size": size, "padding": padding, "flags": flags,
                }
                debug_seen = False
                for debug in chunks(data, item.start + 24, item.end):
                    if debug.tag != b"ADBG":
                        continue
                    if debug_seen:
                        raise FormatError("Повторный ADBG")
                    debug_seen = True
                    alignment, = words(data, debug, 1)
                    name, following = hip_string(data, debug.start + 4, debug.end)
                    source, following = hip_string(data, following, debug.end)
                    if following + 4 != debug.end:
                        raise FormatError("Некорректный размер ADBG/checksum")
                    assets[aid].update(debug_name=name, debug_source=source, alignment=alignment,
                                       source_checksum=struct.unpack_from(">I", data, following)[0])
            elif table.tag == b"LTOC" and item.tag == b"LHDR":
                kind, count = words(data, item, 2)
                refs = words(data, item, count, 8)
                list(chunks(data, item.start + 8 + count * 4, item.end))
                layers.append({"type": kind, "assets": [f"{aid:08X}" for aid in refs]})
    if len(assets) != asset_count or len(layers) != layer_count:
        raise FormatError("Число ресурсов/слоёв не совпадает с PCNT")
    if seen_tables != {b"ATOC", b"LTOC"}:
        raise FormatError("Отсутствует таблица ATOC или LTOC")
    stream = groups[b"STRM"]
    ranges = [(item.start, item.end) for item in chunks(data, stream.start, stream.end)
              if item.tag == b"DPAK"]
    for asset in assets.values():
        start, size = asset["offset"], asset["size"]
        if size and not any(begin <= start and start + size <= end for begin, end in ranges):
            raise FormatError(f"Ресурс {asset['id']} выходит за границы DPAK")
        if size:
            asset["sha256"] = hashlib.sha256(memoryview(data)[start:start + size]).hexdigest()
        else:
            asset["sha256"] = hashlib.sha256(b"").hexdigest()
    known = {item["id"] for item in assets.values()}
    for layer in layers:
        missing = set(layer["assets"]) - known
        if missing:
            raise FormatError(f"Слой ссылается на отсутствующие ID: {sorted(missing)}")
    return {
        "schema": 1, "kind": "hip-table-inventory", "byte_order": "big",
        "hip_version": pver[0], "client_version": pver[1], "file_size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "asset_count": len(assets), "layer_count": len(layers),
        "payload_bytes": sum(item["size"] for item in assets.values()),
        "types": dict(sorted(Counter(item["type"] for item in assets.values()).items())),
        "assets": [assets[aid] for aid in sorted(assets)], "layers": layers,
        "limitations": ["Asset payloads are not decoded or converted.",
                        "Layer references are checked; object/event dependencies are not resolved.",
                        "Platform, region and game revision are not inferred from the filename."],
    }


def inspect_file(path):
    with Path(path).open("rb") as stream:
        if stream.seek(0, 2) == 0:
            raise FormatError("Пустой архив")
        stream.seek(0)
        with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            return inspect_data(data)
