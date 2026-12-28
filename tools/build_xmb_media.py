#!/usr/bin/env python3
"""Build and validate PSP XMB media assets (ICON0.PNG, PIC1.PNG, ICON1.PMF).

Generates hardware-accurate PSP XMB assets for the BFBB PSP port:
  - PIC1.PNG  (480x272 PNG background)
  - ICON0.PNG (144x80 PNG game icon)
  - ICON1.PMF (144x80 29.97 fps H.264 Main@2.1 PSMF0014 animated icon, <500 KB)

PSMF0014 muxer and Sony icon rate/P-STD parameters are adapted from
TotalKommando/psp-media-toolkit (MIT License, hardware-verified on real PSP).

Usage (Windows or WSL):
  python tools/build_xmb_media.py --out-dir data/private/xmb
  python tools/build_xmb_media.py --verify-dir data/private/xmb
"""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import urllib.request
from collections import Counter

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_XMB_DIR = ROOT / "data" / "private" / "xmb"
DEFAULT_PS2_ISO = (
    ROOT
    / "iso"
    / "Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom (USA)"
    / "Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom (USA).iso"
)

# Official BFBB (2003) artwork on SteamGridDB (game_id=38661).
STEAMGRIDDB_PRESETS = {
    "pic1": {
        "spongebob": {
            "url": "https://cdn2.steamgriddb.com/hero/78497f1055352530ee1981d1cdff6f60.png",
            "vf": "scale=-1:272:flags=lanczos,crop=480:272:340:0",
            "desc": "SteamGridDB #82863 (SpongeBob saluting on right, dark-blue gradient on left)",
        },
        "jellyfish": {
            "url": "https://cdn2.steamgriddb.com/hero/90d18e4322b1e1d9d807686efdefef11.png",
            "vf": "scale=-1:272:flags=lanczos,crop=480:272:(iw-480)/2:0",
            "desc": "SteamGridDB #167971 (Jellyfish Fields panorama)",
        },
    },
    "icon0": {
        "left_sb": {
            "url": "https://cdn2.steamgriddb.com/grid/0c739fbc7fedbe48fc798d9097fb1928.png",
            "vf": "crop=866:430:54:0,scale=144:80:flags=lanczos",
            "desc": "SteamGridDB #287728 (SpongeBob left + full BFBB logo right)",
        },
        "right_sb": {
            "url": "https://cdn2.steamgriddb.com/grid/94cb499d81ff2fa97f5f439c5a07124e.png",
            "vf": "crop=860:430:0:0,scale=144:80:flags=lanczos",
            "desc": "SteamGridDB #345609 (BFBB logo left + SpongeBob right)",
        },
    },
}

# PSP XMB specification constants
ICON_W, ICON_H = 144, 80
PIC1_W, PIC1_H = 480, 272
PIC0_W, PIC0_H = 310, 180

# PSMF0014 / Sony ICON1.PMF constants (MIT, adapted from TotalKommando/psp-media-toolkit)
TICKS_PER_FRAME = 3003          # 90 kHz ticks @ 29.97 fps
FIRST_PTS = 90000
PACK_SIZE = 2048
PACK_HDR_SIZE = 14
MUX_RATE = 25000                # units of 50 bytes/s -> 10 Mbps
BUDGET_KB_DEFAULT = 430         # safely below the ~500 KB XMB icon limit
MAX_PMF_BYTES = 512 * 1024
HRD_KBPS = 600                  # Sony icon rate regime (600 kbps / 600 kbit CPB)
SCR_DELAY_TICKS = 76850         # SCR0 = DTS0 - this (CPB prefill time)

SYS_HEADER = bytes.fromhex("000001bb000c80c35180f07fb9e050bde008")
PES_EXT_PSTD = bytes.fromhex("1e6050")
PACK_TAIL = bytes.fromhex("0186a3f8")
STREAM_ENTRY = bytes([
    0xE0, 0x00, 0x20, 0x50, 0, 0, 0, 0, 0, 0, 0, 0,
    ICON_W // 16, ICON_H // 16, 0, 0,
])

KNOWN_FFMPEG_PATHS = (
    pathlib.Path(r"C:\Program Files\File Converter\ffmpeg.exe"),
    pathlib.Path("/mnt/c/Program Files/File Converter/ffmpeg.exe"),
)


def _be16(v: int) -> bytes:
    return struct.pack(">H", v)


def _be32(v: int) -> bytes:
    return struct.pack(">I", v)


def _rd16(b: bytes, o: int) -> int:
    return struct.unpack_from(">H", b, o)[0]


def _rd32(b: bytes, o: int) -> int:
    return struct.unpack_from(">I", b, o)[0]


def find_ffmpeg(explicit: pathlib.Path | None = None) -> str:
    if explicit is not None:
        if not explicit.is_file():
            raise FileNotFoundError(f"ffmpeg not found at {explicit}")
        return str(explicit)
    import shutil
    found = shutil.which("ffmpeg")
    if found:
        return found
    for cand in KNOWN_FFMPEG_PATHS:
        if cand.is_file():
            return str(cand)
    raise FileNotFoundError(
        "ffmpeg not found on PATH or known locations; pass --ffmpeg <path>"
    )


def _to_ffmpeg_path(ffmpeg_bin: str, p: pathlib.Path) -> str:
    if ffmpeg_bin.lower().endswith(".exe") and os.name != "nt":
        return subprocess.check_output(["wslpath", "-w", str(p)], text=True).strip()
    return str(p)


def _run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"Command failed: {' '.join(cmd)}\n{r.stderr[-2000:]}")
    return r


# ---------------------------------------------------------------- PNG helpers

def read_png_dimensions(path: pathlib.Path) -> tuple[int, int, int, int]:
    """Return (width, height, bit_depth, color_type) after validating PNG header."""
    data = path.read_bytes()
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        raise ValueError(f"{path.name}: not a valid PNG file")
    w, h, bit_depth, color_type = struct.unpack_from(">IIBB", data, 16)
    return w, h, bit_depth, color_type


def validate_xmb_png(path: pathlib.Path, expected_w: int, expected_h: int) -> dict[str, int]:
    w, h, bit_depth, color_type = read_png_dimensions(path)
    if (w, h) != (expected_w, expected_h):
        raise ValueError(f"{path.name}: expected {expected_w}x{expected_h}, got {w}x{h}")
    if bit_depth not in (4, 8):
        raise ValueError(f"{path.name}: unsupported PNG bit depth {bit_depth} for PSP XMB")
    return {"width": w, "height": h, "bit_depth": bit_depth, "color_type": color_type, "bytes": path.stat().st_size}


# ---------------------------------------------------------------- H.264 ES parser

class _BitReader:
    def __init__(self, d: bytes):
        self.d = d
        self.p = 0

    def bit(self) -> int:
        v = (self.d[self.p >> 3] >> (7 - (self.p & 7))) & 1
        self.p += 1
        return v

    def bits(self, n: int) -> int:
        v = 0
        for _ in range(n):
            v = (v << 1) | self.bit()
        return v

    def ue(self) -> int:
        z = 0
        while self.bit() == 0:
            z += 1
            if z > 30:
                raise ValueError("bad exp-golomb")
        return (1 << z) - 1 + self.bits(z) if z else 0

    def se(self) -> int:
        k = self.ue()
        return (k + 1) // 2 if k % 2 else -(k // 2)


def _strip_ep3(nal: bytes) -> bytes:
    out, i = bytearray(), 0
    while i < len(nal):
        if i + 2 < len(nal) and nal[i] == 0 and nal[i + 1] == 0 and nal[i + 2] == 3:
            out += nal[i:i + 2]
            i += 3
        else:
            out.append(nal[i])
            i += 1
    return bytes(out)


def split_nals(es: bytes) -> list[tuple[int, bytes]]:
    out: list[tuple[int, bytes]] = []
    starts: list[tuple[int, int]] = []
    i = 0
    n = len(es)
    while True:
        j = es.find(b"\x00\x00\x01", i)
        if j < 0:
            break
        sc = 4 if j > 0 and es[j - 1] == 0 else 3
        starts.append((j - (sc - 3), j + 3))
        i = j + 3
    for k, (st, body) in enumerate(starts):
        end = starts[k + 1][0] if k + 1 < len(starts) else n
        out.append((body - st, es[body:end]))
    return out


def split_aus(
    es: bytes,
    drop_sei_types: tuple[int, ...] = (5,),
    drop_nal_types: tuple[int, ...] = (12,),
) -> list[tuple[bytes, bool]]:
    aus: list[tuple[bytes, bool]] = []
    cur = bytearray()
    cur_idr = False

    def flush() -> None:
        nonlocal cur, cur_idr
        if cur:
            aus.append((bytes(cur), cur_idr))
        cur = bytearray()
        cur_idr = False

    for sclen, nal in split_nals(es):
        if not nal:
            continue
        t = nal[0] & 0x1F
        if t == 9:
            flush()
        if t in drop_nal_types:
            continue
        if t == 6 and len(nal) > 1 and nal[1] in drop_sei_types:
            continue
        cur += (b"\x00\x00\x00\x01" if sclen == 4 else b"\x00\x00\x01") + nal
        if t == 5:
            cur_idr = True
    flush()
    if not aus or not aus[0][1]:
        raise ValueError("Encoded H.264 stream does not start with an IDR access unit")
    return aus


def _hrd(r: _BitReader) -> tuple[int, int]:
    cnt = r.ue() + 1
    brs, cps = r.bits(4), r.bits(4)
    bps = cpb = 0
    for _ in range(cnt):
        bps = (r.ue() + 1) << (6 + brs)
        cpb = (r.ue() + 1) << (4 + cps)
        r.bit()
    r.bits(5)
    r.bits(5)
    r.bits(5)
    r.bits(5)
    return bps, cpb


def parse_sps(nal: bytes) -> dict[str, object]:
    r = _BitReader(_strip_ep3(nal[1:]))
    s: dict[str, object] = {
        "profile": r.bits(8),
        "constraints": r.bits(8),
        "level": r.bits(8),
        "sps_id": r.ue(),
    }
    if s["profile"] in (100, 110, 122, 244, 44, 83, 86, 118, 128):
        if r.ue() == 3:
            r.bit()
        r.ue()
        r.ue()
        r.bit()
        if r.bit():
            raise ValueError("scaling lists unsupported")
    s["log2_max_frame_num"] = r.ue() + 4
    s["poc_type"] = r.ue()
    if s["poc_type"] == 0:
        r.ue()
    elif s["poc_type"] == 1:
        r.bit()
        r.se()
        r.se()
        for _ in range(r.ue()):
            r.se()
    s["ref_frames"] = r.ue()
    r.bit()
    w = (r.ue() + 1) * 16
    hm = r.ue() + 1
    mbs_only = r.bit()
    h = hm * 16 * (2 - mbs_only)
    if not mbs_only:
        r.bit()
    r.bit()
    if r.bit():
        cl, cr, ct, cb = r.ue(), r.ue(), r.ue(), r.ue()
        w, h = w - 2 * (cl + cr), h - 2 * (ct + cb)
    s["size"] = (w, h)
    if r.bit():
        if r.bit() and r.bits(8) == 255:
            r.bits(32)
        if r.bit():
            r.bit()
        if r.bit():
            r.bits(3)
            s["full_range"] = r.bit()
            if r.bit():
                r.bits(24)
        if r.bit():
            r.ue()
            r.ue()
        if r.bit():
            nu, ts = r.bits(32), r.bits(32)
            r.bit()
            s["fps"] = ts / 2.0 / nu
        nal_h = r.bit()
        if nal_h:
            s["hrd_bps"], s["hrd_cpb"] = _hrd(r)
        vcl_h = r.bit()
        if vcl_h:
            _hrd(r)
        if nal_h or vcl_h:
            r.bit()
    return s


def parse_pps(nal: bytes) -> dict[str, int]:
    r = _BitReader(_strip_ep3(nal[1:]))
    return {"pps_id": r.ue(), "sps_id": r.ue(), "cabac": r.bit()}


# ---------------------------------------------------------------- PSMF0014 mux / demux

def _scr_bytes(v27: int) -> bytes:
    base, ext = divmod(v27, 300)
    b = [0] * 6
    b[0] = 0x44 | ((base >> 27) & 0x38) | ((base >> 28) & 0x03)
    b[1] = (base >> 20) & 0xFF
    b[2] = ((base >> 12) & 0xF8) | 0x04 | ((base >> 13) & 0x03)
    b[3] = (base >> 5) & 0xFF
    b[4] = ((base << 3) & 0xF8) | 0x04 | ((ext >> 7) & 0x03)
    b[5] = ((ext << 1) & 0xFE) | 0x01
    return bytes(b)


def _pts_field(prefix: int, v: int) -> bytes:
    return bytes([
        prefix | ((v >> 29) & 0x0E) | 1,
        (v >> 22) & 0xFF,
        ((v >> 14) & 0xFE) | 1,
        (v >> 7) & 0xFF,
        ((v << 1) & 0xFE) | 1,
    ])


def _build_bf_payload(au_sizes: list[int], first_chunk: bool) -> bytes:
    hdr = (0, 0, 1, 1, 0, 0) if first_chunk else (0, 1, 1, 2, 0, 0)
    n = len(au_sizes)
    out = bytearray(b"\x01\xe0")
    for v in hdr:
        out += _be16(v)
    out += _be16(2 + 4 * n)
    out += _be16(n)
    for i, sz in enumerate(au_sizes):
        out += _be16(0x0000 if i == n - 1 else 0x0080) + _be16(sz)
    return bytes(out)


def mux_psmf(aus: list[tuple[bytes, bool]], out_path: pathlib.Path) -> tuple[int, int]:
    """Mux H.264 access units into Sony-layout PSMF0014 ICON1.PMF."""
    chunks: list[list[int]] = []
    for i, (_, idr) in enumerate(aus):
        if idr or not chunks:
            chunks.append([])
        chunks[-1].append(i)

    au_pts = [FIRST_PTS + TICKS_PER_FRAME * i for i in range(len(aus))]
    stream = bytearray()
    last_stamped = 0

    for ci, chunk in enumerate(chunks):
        es = b"".join(aus[i][0] for i in chunk)
        offs: list[int] = []
        acc = 0
        for i in chunk:
            offs.append(acc)
            acc += len(aus[i][0])
        bf = _build_bf_payload([len(aus[i][0]) for i in chunk], ci == 0)

        pos = 0
        first_pes = True
        while pos < len(es):
            pack = bytearray(b"\x00\x00\x01\xba" + b"\x00" * 6 + PACK_TAIL)
            space = PACK_SIZE - PACK_HDR_SIZE
            if ci == 0 and first_pes:
                pack += SYS_HEADER
                space -= len(SYS_HEADER)
            if first_pes:
                pack += b"\x00\x00\x01\xbf" + _be16(len(bf)) + bf
                space -= 6 + len(bf)

            def first_au_in(win: int) -> int | None:
                return next((k for k, o in enumerate(offs) if pos <= o < pos + win), None)

            hlen = 0
            for _ in range(3):
                payload = min(len(es) - pos, space - 9 - hlen)
                kf = first_au_in(payload)
                stamp = first_pes or (kf is not None and chunk[kf] >= last_stamped + 16)
                want = (13 if first_pes else 10) if stamp else 0
                if want == hlen:
                    break
                hlen = want
            payload = min(len(es) - pos, space - 9 - hlen)
            kf = first_au_in(payload)

            hdr = bytearray()
            flags = 0x00
            if hlen and kf is not None:
                ai = chunk[kf]
                pts = au_pts[ai]
                hdr += _pts_field(0x30, pts) + _pts_field(0x10, pts - TICKS_PER_FRAME)
                flags = 0xC0
                if hlen == 13:
                    hdr += PES_EXT_PSTD
                    flags = 0xC1
                last_stamped = ai

            leftover = space - 9 - hlen - payload
            stuff = leftover if 0 < leftover < 6 else 0
            hlen_field = hlen + stuff
            pes_len = 3 + hlen_field + payload
            pack += (
                b"\x00\x00\x01\xe0"
                + _be16(pes_len)
                + bytes([0x81, flags, hlen_field])
                + hdr
                + b"\xff" * (hlen_field - len(hdr))
                + es[pos:pos + payload]
            )
            pos += payload
            leftover -= stuff
            if leftover:
                pack += b"\x00\x00\x01\xbe" + _be16(leftover - 6) + b"\xff" * (leftover - 6)
            if len(pack) != PACK_SIZE:
                raise AssertionError(f"Pack size mismatch: {len(pack)}")
            stream += pack
            first_pes = False

    npacks = len(stream) // PACK_SIZE
    scr0 = (au_pts[0] - TICKS_PER_FRAME - SCR_DELAY_TICKS) * 300
    total = len(aus) * TICKS_PER_FRAME
    pace = max(44237, min(TICKS_PER_FRAME * 300, total * 300 // max(1, npacks)))
    for i in range(npacks):
        stream[i * PACK_SIZE + 4:i * PACK_SIZE + 10] = _scr_bytes(scr0 + i * pace)

    hdr = bytearray(0x800)
    hdr[0:8] = b"PSMF0014"
    hdr[8:12] = _be32(0x800)
    hdr[12:16] = _be32(len(stream))
    last_ts = FIRST_PTS + TICKS_PER_FRAME * len(aus)
    hdr[0x50:0x54] = _be32(0x3E)
    hdr[0x54:0x5A] = FIRST_PTS.to_bytes(6, "big")
    hdr[0x5A:0x60] = last_ts.to_bytes(6, "big")
    hdr[0x60:0x64] = _be32(MUX_RATE)
    hdr[0x64:0x68] = _be32(90000)
    hdr[0x68:0x6A] = b"\x01\x01"
    hdr[0x6A:0x6E] = _be32(0x24)
    hdr[0x6E:0x74] = FIRST_PTS.to_bytes(6, "big")
    hdr[0x74:0x7A] = last_ts.to_bytes(6, "big")
    hdr[0x7A:0x7C] = _be16(1)
    hdr[0x7C:0x80] = _be32(0x12)
    hdr[0x80:0x82] = _be16(1)
    hdr[0x82:0x92] = STREAM_ENTRY

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(bytes(hdr) + bytes(stream))
    return len(hdr) + len(stream), len(chunks)


def demux_psmf(data: bytes) -> tuple[list[int], list[dict[str, object]], bytes, list[bytes]]:
    pos, cur = 0x800, -1
    packs: list[int] = []
    pes: list[dict[str, object]] = []
    ves = bytearray()
    bfs: list[bytes] = []
    while pos < len(data) - 4:
        code = _rd32(data, pos)
        if code == 0x1BA:
            cur += 1
            packs.append(pos)
            pos += PACK_HDR_SIZE + (data[pos + 13] & 7)
        elif code == 0x1BB:
            pos += 6 + _rd16(data, pos + 4)
        elif code == 0x1B9:
            pos += 4
        elif (code >> 8) == 1:
            sid, ln = code & 0xFF, _rd16(data, pos + 4)
            rec: dict[str, object] = {"pack": cur, "sid": sid, "len": ln, "pts": None, "dts": None}
            if sid == 0xBF:
                bfs.append(data[pos + 6:pos + 6 + ln])
            elif sid in (0xBD, 0xBE, 0xE0):
                flags, hl = data[pos + 7], data[pos + 8]
                if sid != 0xBE:
                    p = pos + 9
                    if flags & 0x80:
                        b = data[p:p + 5]
                        rec["pts"] = (
                            ((b[0] >> 1) & 7) << 30
                            | b[1] << 22
                            | (b[2] >> 1) << 15
                            | b[3] << 7
                            | b[4] >> 1
                        )
                    if flags & 0x40:
                        b = data[p + 5:p + 10]
                        rec["dts"] = (
                            ((b[0] >> 1) & 7) << 30
                            | b[1] << 22
                            | (b[2] >> 1) << 15
                            | b[3] << 7
                            | b[4] >> 1
                        )
                if sid == 0xE0:
                    ves += data[pos + 9 + hl:pos + 6 + ln]
            pes.append(rec)
            pos += 6 + ln
        else:
            pos += 1
    return packs, pes, bytes(ves), bfs


def validate_icon1_pmf(path: pathlib.Path, ffmpeg_bin: str | None = None) -> dict[str, object]:
    """Validate ICON1.PMF against strict real-PSP XMB constraints."""
    data = path.read_bytes()
    if len(data) < 0x800 + PACK_SIZE or data[:8] != b"PSMF0014":
        raise ValueError(f"{path.name}: invalid PSMF0014 header")
    if len(data) > MAX_PMF_BYTES:
        raise ValueError(f"{path.name}: {len(data)} bytes exceeds 512 KiB PSP XMB limit")
    hdr_sz = _rd32(data, 8)
    stream_sz = _rd32(data, 12)
    if hdr_sz != 0x800 or hdr_sz + stream_sz != len(data) or (stream_sz % PACK_SIZE) != 0:
        raise ValueError(f"{path.name}: invalid header/stream sizes ({hdr_sz:#x}, {stream_sz:#x})")
    entry = data[0x82:0x92]
    if entry != STREAM_ENTRY:
        raise ValueError(f"{path.name}: unexpected stream entry {entry.hex()} (expected 80 KB P-STD 144x80)")
    first_ts = int.from_bytes(data[0x54:0x5A], "big")
    last_ts = int.from_bytes(data[0x5A:0x60], "big")
    packs, pes, es, bfs = demux_psmf(data)
    aus = split_aus(es, drop_sei_types=(), drop_nal_types=())
    exp_last = first_ts + TICKS_PER_FRAME * len(aus)
    if last_ts != exp_last:
        raise ValueError(f"{path.name}: lastTS mismatch ({last_ts} vs {exp_last})")

    # Verify BF frame-size tables match AU lengths exactly
    sizes = [len(a) for a, _ in aus]
    k = 0
    for bi, bf in enumerate(bfs):
        n = _rd16(bf, 16)
        tbl = [_rd16(bf, 18 + 4 * j + 2) for j in range(n)]
        if tbl != sizes[k:k + n]:
            raise ValueError(f"{path.name}: BF chunk {bi} AU-size index mismatch")
        k += n
    if k != len(aus):
        raise ValueError(f"{path.name}: BF chunks cover {k}/{len(aus)} AUs")

    # Verify PTS gap < 0.7s
    stamped = [int(r["pts"]) for r in pes if r["sid"] == 0xE0 and r["pts"] is not None]
    max_gap_s = 0.0
    if len(stamped) > 1:
        max_gap_s = max(b - a for a, b in zip(stamped, stamped[1:])) / 90000.0
        if max_gap_s >= 0.7:
            raise ValueError(f"{path.name}: PTS stamp gap {max_gap_s:.3f}s >= 0.7s")

    # Verify H.264 SPS/PPS parameters if present
    sps_info = None
    pps_info = None
    for _, nal in split_nals(es):
        t = nal[0] & 0x1F
        if t == 7 and sps_info is None:
            sps_info = parse_sps(nal)
        elif t == 8 and pps_info is None:
            pps_info = parse_pps(nal)
            break
    if sps_info is not None:
        if sps_info.get("size") != (ICON_W, ICON_H):
            raise ValueError(f"{path.name}: SPS size {sps_info.get('size')} != {(ICON_W, ICON_H)}")
        if sps_info.get("profile") != 77 or sps_info.get("level") != 21:
            raise ValueError(f"{path.name}: SPS profile/level {sps_info.get('profile')}/{sps_info.get('level')} != 77/21")
        if sps_info.get("ref_frames") != 1:
            raise ValueError(f"{path.name}: SPS ref_frames={sps_info.get('ref_frames')} != 1")

    decoded_frames = None
    if ffmpeg_bin is not None:
        with tempfile.TemporaryDirectory() as tmp:
            esf = pathlib.Path(tmp) / "v.264"
            esf.write_bytes(es)
            r = subprocess.run(
                [ffmpeg_bin, "-v", "info", "-i", _to_ffmpeg_path(ffmpeg_bin, esf), "-f", "null", "-"],
                capture_output=True,
                text=True,
            )
            if r.returncode != 0:
                raise ValueError(f"{path.name}: ffmpeg decode failed: {r.stderr[-600:]}")
            m = re.findall(r"frame=\s*(\d+)", r.stderr)
            if m:
                decoded_frames = int(m[-1])
                if decoded_frames != len(aus):
                    raise ValueError(f"{path.name}: decoded {decoded_frames} frames != {len(aus)} AUs")

    return {
        "bytes": len(data),
        "packs": len(packs),
        "chunks": len(bfs),
        "aus": len(aus),
        "duration_s": round((last_ts - first_ts) / 90000.0, 2),
        "max_pts_gap_s": round(max_gap_s, 3),
        "pes_counts": dict(Counter(f"{r['sid']:02X}" for r in pes)),
        "sps": sps_info,
        "pps": pps_info,
        "decoded_frames": decoded_frames,
    }


# ---------------------------------------------------------------- Media generation

def probe_duration_ffmpeg(ffmpeg_bin: str, src: pathlib.Path) -> float:
    """Read video duration in seconds using ffmpeg (no ffprobe binary required)."""
    r = subprocess.run(
        [ffmpeg_bin, "-hide_banner", "-i", _to_ffmpeg_path(ffmpeg_bin, src)],
        capture_output=True,
        text=True,
    )
    m = re.search(r"Duration:\s*(\d+):(\d+):(\d+(?:\.\d+)?)", r.stderr)
    if not m:
        raise RuntimeError(f"Could not determine duration of {src} via ffmpeg")
    hh, mm, ss = int(m.group(1)), int(m.group(2)), float(m.group(3))
    return hh * 3600.0 + mm * 60.0 + ss


def extract_iso_file(iso_path: pathlib.Path, dir_name: str, file_name: str, out_path: pathlib.Path) -> pathlib.Path:
    """Extract a single file (e.g. FMV/DEMO1.PSS) from an ISO9660 PS2 image."""
    with iso_path.open("rb") as f:
        f.seek(16 * 2048)
        pvd = f.read(2048)
        if pvd[1:6] != b"CD001":
            raise ValueError(f"{iso_path}: not a valid ISO9660 image")
        root_lba = struct.unpack_from("<I", pvd, 156 + 2)[0]
        root_sz = struct.unpack_from("<I", pvd, 156 + 10)[0]

        def find_entry(lba: int, sz: int, target: str) -> tuple[int, int]:
            f.seek(lba * 2048)
            data = f.read(sz)
            pos = 0
            while pos < len(data):
                rec_len = data[pos]
                if rec_len == 0:
                    pos = ((pos // 2048) + 1) * 2048
                    continue
                rec = data[pos:pos + rec_len]
                nlen = rec[32]
                name = rec[33:33 + nlen].decode("ascii", "replace").split(";")[0]
                if name.upper() == target.upper():
                    return struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0]
                pos += rec_len
            raise FileNotFoundError(f"Entry {target} not found in {iso_path}")

        dir_lba, dir_sz = find_entry(root_lba, root_sz, dir_name)
        file_lba, file_sz = find_entry(dir_lba, dir_sz, file_name)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        f.seek(file_lba * 2048)
        remaining = file_sz
        with out_path.open("wb") as dst:
            while remaining > 0:
                chunk = f.read(min(remaining, 1024 * 1024))
                if not chunk:
                    break
                dst.write(chunk)
                remaining -= len(chunk)
    return out_path


def download_url(url: str, dst: pathlib.Path) -> pathlib.Path:
    dst.parent.mkdir(parents=True, exist_ok=True)
    req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
    with urllib.request.urlopen(req, timeout=30) as resp:
        dst.write_bytes(resp.read())
    return dst


def build_xmb_png(
    ffmpeg_bin: str,
    src_image: pathlib.Path,
    out_png: pathlib.Path,
    width: int,
    height: int,
    vf: str | None = None,
) -> dict[str, int]:
    out_png.parent.mkdir(parents=True, exist_ok=True)
    filter_expr = vf or f"scale={width}:{height}:force_original_aspect_ratio=increase:flags=lanczos,crop={width}:{height}"
    _run([
        ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
        "-i", _to_ffmpeg_path(ffmpeg_bin, src_image),
        "-vf", f"{filter_expr},format=rgba",
        "-frames:v", "1",
        _to_ffmpeg_path(ffmpeg_bin, out_png),
    ])
    return validate_xmb_png(out_png, width, height)


def build_icon1_pmf(
    ffmpeg_bin: str,
    src_video: pathlib.Path,
    out_pmf: pathlib.Path,
    start_s: float = 0.8,
    duration_s: float = 10.2,
    budget_kb: int = BUDGET_KB_DEFAULT,
    fill_crop: bool = True,
    crop_y_frac: float = 1.0,
) -> dict[str, object]:
    """Encode a video clip into a hardware-verified Sony PSMF0014 ICON1.PMF."""
    with tempfile.TemporaryDirectory() as tmp_str:
        tmp = pathlib.Path(tmp_str)
        # Step 1: Trim and scale clip to exact 144x80 29.97fps lossless intermediate
        clip_mp4 = tmp / "clip.mp4"
        if fill_crop:
            y_frac = max(0.0, min(1.0, crop_y_frac))
            scale_vf = (
                f"fps=30000/1001,"
                f"scale={ICON_W}:{ICON_H}:force_original_aspect_ratio=increase:flags=lanczos,"
                f"crop={ICON_W}:{ICON_H}:(iw-{ICON_W})/2:(ih-{ICON_H})*{y_frac:.3f}"
            )
        else:
            scale_vf = (
                f"fps=30000/1001,"
                f"scale={ICON_W}:{ICON_H}:force_original_aspect_ratio=decrease:flags=lanczos,"
                f"pad={ICON_W}:{ICON_H}:(ow-iw)/2:(oh-ih)/2"
            )
        trim_cmd = [ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error"]
        if start_s > 0:
            trim_cmd += ["-ss", f"{start_s:.3f}"]
        trim_cmd += ["-i", _to_ffmpeg_path(ffmpeg_bin, src_video)]
        if duration_s > 0:
            trim_cmd += ["-t", f"{duration_s:.3f}"]
        trim_cmd += [
            "-an", "-vf", f"{scale_vf},format=yuv420p",
            "-c:v", "libx264", "-crf", "14", "-preset", "fast",
            _to_ffmpeg_path(ffmpeg_bin, clip_mp4),
        ]
        _run(trim_cmd)

        dur = probe_duration_ffmpeg(ffmpeg_bin, clip_mp4)
        cur_budget = budget_kb
        for _attempt in range(4):
            kbps = max(80, min(HRD_KBPS, int(cur_budget * 8 / max(dur, 0.5) * 0.92)))
            vf = (
                f"fps=30000/1001,"
                f"scale={ICON_W}:{ICON_H}:out_range=full,"
                f"format=yuv420p"
            )
            x264 = (
                f"keyint=48:min-keyint=8:scenecut=40:ref=1:bframes=0:weightp=0:"
                f"vbv-maxrate={HRD_KBPS}:vbv-bufsize={HRD_KBPS}:nal-hrd=vbr:aud=1:range=pc"
            )
            es_path = tmp / "video.264"
            log_path = tmp / "x264pass"
            for pass_num in (1, 2):
                _run([
                    ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                    "-i", _to_ffmpeg_path(ffmpeg_bin, clip_mp4),
                    "-an", "-vf", vf,
                    "-c:v", "libx264", "-preset", "veryslow",
                    "-profile:v", "main", "-level:v", "2.1",
                    "-b:v", f"{kbps}k",
                    "-pass", str(pass_num),
                    "-passlogfile", _to_ffmpeg_path(ffmpeg_bin, log_path),
                    "-x264-params", x264,
                    "-f", "h264",
                    _to_ffmpeg_path(ffmpeg_bin, es_path),
                ])
            aus = split_aus(es_path.read_bytes())
            size, _ = mux_psmf(aus, out_pmf)
            if size <= min(MAX_PMF_BYTES, (budget_kb + 30) * 1024):
                break
            cur_budget = int(cur_budget * 0.85)

    return validate_icon1_pmf(out_pmf, ffmpeg_bin=ffmpeg_bin)


def verify_xmb_dir(xmb_dir: pathlib.Path, ffmpeg_bin: str | None = None) -> dict[str, object]:
    report: dict[str, object] = {}
    icon0 = xmb_dir / "ICON0.PNG"
    pic1 = xmb_dir / "PIC1.PNG"
    pic0 = xmb_dir / "PIC0.PNG"
    icon1 = xmb_dir / "ICON1.PMF"
    if icon0.is_file():
        report["ICON0.PNG"] = validate_xmb_png(icon0, ICON_W, ICON_H)
    if pic1.is_file():
        report["PIC1.PNG"] = validate_xmb_png(pic1, PIC1_W, PIC1_H)
    if pic0.is_file():
        report["PIC0.PNG"] = validate_xmb_png(pic0, PIC0_W, PIC0_H)
    if icon1.is_file():
        report["ICON1.PMF"] = validate_icon1_pmf(icon1, ffmpeg_bin=ffmpeg_bin)
    return report


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Build and validate PSP XMB media assets for BFBB PSP.")
    ap.add_argument("--out-dir", type=pathlib.Path, default=DEFAULT_XMB_DIR, help="Output directory (default: data/private/xmb)")
    ap.add_argument("--verify-dir", type=pathlib.Path, default=None, help="Only verify existing XMB media in directory")
    ap.add_argument("--ffmpeg", type=pathlib.Path, default=None, help="Explicit path to ffmpeg executable")
    ap.add_argument("--pic1-src", type=pathlib.Path, default=None, help="Local source image for PIC1.PNG")
    ap.add_argument("--icon0-src", type=pathlib.Path, default=None, help="Local source image for ICON0.PNG")
    ap.add_argument("--icon1-video", type=pathlib.Path, default=None, help="Local source video for ICON1.PMF (default: FMV/DEMO1.PSS from PS2 ISO)")
    ap.add_argument("--ps2-iso", type=pathlib.Path, default=DEFAULT_PS2_ISO, help="Path to PS2 SLUS-20680 ISO for DEMO1.PSS extraction")
    ap.add_argument("--pic1-preset", choices=tuple(STEAMGRIDDB_PRESETS["pic1"].keys()), default="spongebob")
    ap.add_argument("--icon0-preset", choices=tuple(STEAMGRIDDB_PRESETS["icon0"].keys()), default="left_sb")
    ap.add_argument("--icon1-start", type=float, default=0.8, help="Start offset in seconds for ICON1.PMF clip")
    ap.add_argument("--icon1-duration", type=float, default=10.2, help="Clip duration in seconds for ICON1.PMF")
    ap.add_argument("--icon1-crop-y", type=float, default=1.0, help="Vertical crop anchor [0..1] for fill-crop (1.0 avoids DEMO banner in DEMO1.PSS)")
    ap.add_argument("--budget-kb", type=int, default=BUDGET_KB_DEFAULT, help="Target size budget in KiB for ICON1.PMF")
    ap.add_argument("--skip-icon1", action="store_true", help="Skip generating ICON1.PMF")
    args = ap.parse_args(argv)

    ffmpeg_bin = find_ffmpeg(args.ffmpeg)

    if args.verify_dir is not None:
        rep = verify_xmb_dir(args.verify_dir, ffmpeg_bin=ffmpeg_bin)
        if not rep:
            print(f"No XMB media files found in {args.verify_dir}", file=sys.stderr)
            return 1
        for k, v in rep.items():
            print(f"{k}: OK {v}")
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp_str:
        tmp = pathlib.Path(tmp_str)

        # PIC1.PNG
        if args.pic1_src is not None:
            pic1_in = args.pic1_src
            pic1_vf = None
        else:
            preset = STEAMGRIDDB_PRESETS["pic1"][args.pic1_preset]
            pic1_in = download_url(preset["url"], tmp / "pic1_src.png")
            pic1_vf = preset["vf"]
        pic1_info = build_xmb_png(ffmpeg_bin, pic1_in, args.out_dir / "PIC1.PNG", PIC1_W, PIC1_H, vf=pic1_vf)
        print(f"PIC1.PNG:  OK ({pic1_info['width']}x{pic1_info['height']}, {pic1_info['bytes']:,} bytes)")

        # ICON0.PNG
        if args.icon0_src is not None:
            icon0_in = args.icon0_src
            icon0_vf = None
        else:
            preset = STEAMGRIDDB_PRESETS["icon0"][args.icon0_preset]
            icon0_in = download_url(preset["url"], tmp / "icon0_src.png")
            icon0_vf = preset["vf"]
        icon0_info = build_xmb_png(ffmpeg_bin, icon0_in, args.out_dir / "ICON0.PNG", ICON_W, ICON_H, vf=icon0_vf)
        print(f"ICON0.PNG: OK ({icon0_info['width']}x{icon0_info['height']}, {icon0_info['bytes']:,} bytes)")

        # ICON1.PMF
        if not args.skip_icon1:
            if args.icon1_video is not None:
                vid_in = args.icon1_video
            elif args.ps2_iso.is_file():
                vid_in = extract_iso_file(args.ps2_iso, "FMV", "DEMO1.PSS", tmp / "DEMO1.PSS")
            else:
                raise FileNotFoundError(
                    f"Neither --icon1-video nor PS2 ISO ({args.ps2_iso}) found; pass --icon1-video or --skip-icon1"
                )
            pmf_info = build_icon1_pmf(
                ffmpeg_bin,
                vid_in,
                args.out_dir / "ICON1.PMF",
                start_s=args.icon1_start,
                duration_s=args.icon1_duration,
                budget_kb=args.budget_kb,
                crop_y_frac=args.icon1_crop_y,
            )
            print(
                f"ICON1.PMF: OK ({pmf_info['bytes']:,} bytes / {pmf_info['bytes']/1024:.1f} KiB, "
                f"{pmf_info['aus']} frames, {pmf_info['duration_s']}s, "
                f"max PTS gap {pmf_info['max_pts_gap_s']}s)"
            )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
