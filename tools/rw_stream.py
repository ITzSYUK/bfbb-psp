"""Bounded RenderWare stream framing. Chunk headers are little-endian."""

from dataclasses import dataclass
import math
import struct

try:
    from .hip import FormatError
except ImportError:
    from hip import FormatError


@dataclass(frozen=True)
class Section:
    kind: int
    start: int
    end: int
    version: int


def sections(data, start=0, end=None):
    end = len(data) if end is None else end
    if not 0 <= start <= end <= len(data):
        raise FormatError("Границы RenderWare-контейнера")
    while start < end:
        if end - start < 12:
            raise FormatError("Оборванный заголовок RenderWare")
        kind, size, version = struct.unpack_from("<3I", data, start)
        stop = start + 12 + size
        if stop > end:
            raise FormatError(f"RenderWare {kind:08X} выходит за границы")
        yield Section(kind, start + 12, stop, version)
        start = stop


def children(data, parent):
    return list(sections(data, parent.start, parent.end))


def single(items, kind):
    found = [item for item in items if item.kind == kind]
    if len(found) != 1:
        raise FormatError(f"Ожидалась одна секция RenderWare {kind:08X}, найдено {len(found)}")
    return found[0]


def unpack(data, fmt, offset=0, end=None):
    end = len(data) if end is None else end
    if offset < 0 or offset + struct.calcsize(fmt) > end or end > len(data):
        raise FormatError("Недостаточно данных бинарной структуры")
    result = struct.unpack_from(fmt, data, offset)
    if any(isinstance(value, float) and not math.isfinite(value) for value in result):
        raise FormatError("NaN/Inf в геометрии")
    return result


def name32(data, offset, end):
    if offset + 32 > end:
        raise FormatError("Оборванное имя native texture")
    value = data[offset:offset + 32]
    if b"\0" not in value:
        raise FormatError("Имя native texture без терминатора")
    return value.split(b"\0", 1)[0].decode("ascii", errors="strict")
