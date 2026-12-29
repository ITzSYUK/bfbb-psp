#!/usr/bin/env python3
"""Unified offline HIP/HOP converter: PS2 SLUS-20680 -> PSP-ready HIP/HOP archives.

Preserves standard HIP/HOP container framing (HIPA/PACK/DICT/STRM), all asset IDs,
types, layers, flags, debug names, and little-endian gameplay/logic/collision/anim
payloads, while converting platform-specific chunks for PSP GU:
  - RWTX: PS2 Sky2 paletted/RGBA32 -> PSP swizzled T4/T8/5650/4444/8888 (PSP\\0)
  - MODL / JSP clumps: uninstances PS2 native VIF/DMA + native RpSkin -> standard
    little-endian RW3.5 + 16-byte aligned PSP1 GU vertex arrays, preserving exact
    BinMesh strip vertex order for xJSP_MultiStreamRead / CCOL collision trees.

Output is bit-for-bit deterministic and emits a SHA-256 manifest.
"""

from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import struct
import sys

try:
    from . import hip, ps2_geometry, ps2_iso, ps2_texture, psp_pvs, psp_simp_batch
    from .hip import FormatError
except ImportError:
    import hip
    import ps2_geometry
    import ps2_iso
    import ps2_texture
    import psp_pvs
    import psp_simp_batch
    from hip import FormatError

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PS2_ISO = (
    ROOT
    / "iso"
    / "Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom (USA)"
    / "Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom (USA).iso"
)
DEFAULT_OUT_DIR = ROOT / "data" / "private" / "converted_psp"

# Default Stage-2 HB02 boot + scene set loaded by zMain / zGameInit('HB02')
DEFAULT_ARCHIVES = [
    "FONT.HIP",
    "BOOT.HIP",
    "PLAT.HIP",
    "MN/MNU4.HIP",
    "MN/MNU5.HIP",
    "HB/HB02.HIP",
    "HB/HB02.HOP",
    "SP/SPSB.HOP",
]

# Stage-4 vertical slice + outdoor stress test (HB02 -> HB01 hub + MNU3 menu + JF01 + Patrick/Sandy)
STAGE4_ARCHIVES = [
    *DEFAULT_ARCHIVES,
    "MN/MNU3.HIP",
    "MN/MNU3.HOP",
    "HB/HB01.HIP",
    "HB/HB01.HOP",
    "JF/JF01.HIP",
    "JF/JF01.HOP",
    "SP/SPPA.HOP",
    "SP/SPSC.HOP",
]

# Stage-5 full menu boot + complete World 1 (Jellyfish Fields JF01..JF04 + HB00..HB03)
STAGE5_ARCHIVES = [
    *STAGE4_ARCHIVES,
    "HB/HB00.HIP",
    "HB/HB00.HOP",
    "HB/HB03.HIP",
    "HB/HB03.HOP",
    "JF/JF02.HIP",
    "JF/JF02.HOP",
    "JF/JF03.HIP",
    "JF/JF03.HOP",
    "JF/JF04.HIP",
    "JF/JF04.HOP",
]

# Stage-5 Act 1 (HB00..HB05, JF01..JF04, BB01..BB04, GL01..GL03, Boss 1 Poseidome B101)
STAGE5_ACT1_SCENES = [
    "HB04",
    "HB05",
    "BB01",
    "BB02",
    "BB03",
    "BB04",
    "GL01",
    "GL02",
    "GL03",
    "B101",
]
STAGE5_ACT1_ARCHIVES = [
    *STAGE5_ARCHIVES,
    *(f"{s[:2]}/{s}.{ext}" for s in STAGE5_ACT1_SCENES for ext in ("HIP", "HOP")),
]

# Stage-5 Act 2 (+15 scenes: HB06/HB09, Mermalair BC01..BC05, Rock Bottom RB01..RB03, Sand Mountain SM01..SM04, Boss 2 B201)
STAGE5_ACT2_SCENES = [
    "HB06",
    "HB09",
    "BC01",
    "BC02",
    "BC03",
    "BC04",
    "BC05",
    "RB01",
    "RB02",
    "RB03",
    "SM01",
    "SM02",
    "SM03",
    "SM04",
    "B201",
]
STAGE5_ACT2_ARCHIVES = [
    *STAGE5_ACT1_ARCHIVES,
    *(f"{s[:2]}/{s}.{ext}" for s in STAGE5_ACT2_SCENES for ext in ("HIP", "HOP")),
]

# Remaining 19 PS2 SLUS-20680 scenes (Act 3..Finale + PG12) for the full 52-scene (114-archive) set
REMAINING_SCENES = [
    "DB01",
    "DB02",
    "DB03",
    "DB04",
    "DB06",
    "KF01",
    "KF02",
    "KF04",
    "KF05",
    "GY01",
    "GY02",
    "GY03",
    "GY04",
    "HB07",
    "HB08",
    "B302",
    "B303",
    "HB10",
    "PG12",
]
ALL_ARCHIVES = [
    *STAGE5_ACT2_ARCHIVES,
    *(f"{s[:2]}/{s}.{ext}" for s in REMAINING_SCENES for ext in ("HIP", "HOP")),
]

ARCHIVE_PRESETS = {
    "hb02": DEFAULT_ARCHIVES,
    "stage4": STAGE4_ARCHIVES,
    "stage5": STAGE5_ARCHIVES,
    "stage5-act1": STAGE5_ACT1_ARCHIVES,
    "stage5-act2": STAGE5_ACT2_ARCHIVES,
    "all": ALL_ARCHIVES,
}

# Hardware-proven & PPSSPP A/B per-scene production overrides (PSP-3000 / ARK5):
# - PSB1 (--merge-simp) ONLY on the 11 proven winners (excludes KF04, SM01, HB02, HB03,
#   and the 11 rejected scenes GY03/BB02/GY02/JF02/GL03/JF03/GL01/BC03/BC01/BC04/JF01).
PRODUCTION_MERGE_SIMP_ARCHIVES = frozenset({
    "BB/BB01.HOP",
    "BB/BB04.HOP",
    "BC/BC02.HOP",
    "KF/KF01.HOP",
    "KF/KF02.HOP",
    "KF/KF05.HOP",
    "RB/RB01.HOP",
    "RB/RB03.HOP",
    "SM/SM02.HOP",
    "SM/SM03.HOP",
    "SM/SM04.HOP",
})
# - PSK1 v3 fallback for skinned meshes exceeding PSK1 v4 limits (GY01 Dutchman, B302/B303).
PRODUCTION_FALLBACK_V3_ARCHIVES = frozenset({
    "B3/B302.HOP",
    "B3/B303.HOP",
    "GY/GY01.HOP",
})
# - Spatial JSP peer merge proven on BB04.
PRODUCTION_MERGE_JSP_ARCHIVES = frozenset({
    "BB/BB04.HOP",
})


def production_archive_overrides(archive_rel: str) -> dict[str, bool]:
    """Return per-archive production optimization overrides matching PSP-3000 hardware builds."""
    norm = archive_rel.replace("\\", "/").lstrip("/").upper()
    out: dict[str, bool] = {}
    if norm in PRODUCTION_MERGE_SIMP_ARCHIVES:
        out["merge_simp"] = True
    if norm in PRODUCTION_FALLBACK_V3_ARCHIVES:
        out["fallback_skins_v3"] = True
    if norm in PRODUCTION_MERGE_JSP_ARCHIVES:
        out["merge_jsp"] = True
    return out


def collect_boot_simp_context(
    ps2_iso_path: Path,
    index: dict,
    *,
    rgba32_mode: str = "compact",
) -> tuple[set[int], set[str], dict[int, int]]:
    """Scan BOOT.HIP + PLAT.HIP once to gather shared animation/opaque/PIPT tables for PSB1."""
    boot_anim_ids: set[int] = set()
    boot_opaque_tex_names: set[str] = set()
    boot_pipe_flags: dict[int, int] = {}
    for shared_name in ("BOOT.HIP", "PLAT.HIP"):
        if shared_name not in index:
            continue
        sh_parsed = _parse_hip_full(ps2_iso.read_iso_file(ps2_iso_path, index, shared_name))
        for baid in sh_parsed["asset_order"]:
            ba = sh_parsed["assets"][baid]
            if ba["type"] in ("ANIM", "ALST", "ATBL"):
                boot_anim_ids.add(baid)
            elif ba["type"] == "PIPT" and len(ba["payload"]) >= 4:
                praw = ba["payload"]
                pcnt = struct.unpack_from("<I", praw, 0)[0]
                if 4 + pcnt * 12 <= len(praw):
                    for pi in range(pcnt):
                        pmid, psub, ppf = struct.unpack_from("<3I", praw, 4 + pi * 12)
                        if psub & 1:
                            boot_pipe_flags[pmid] = boot_pipe_flags.get(pmid, 0) | ppf
            elif ba["type"] == "RWTX" and ba["payload"]:
                try:
                    dname = ba["adbg"]["name"] if ba["adbg"] else ""
                    cblob, cmeta = ps2_texture.convert_ps2_rwtx_to_psp(
                        ba["payload"], fallback_name=dname, rgba32_mode=rgba32_mode, offline_mips=False
                    )
                    if cmeta.get("empty"):
                        continue
                    if ps2_texture.psp_rwtx_is_opaque(cblob, cmeta):
                        boot_opaque_tex_names.add(cmeta["name"].lower())
                except Exception:
                    pass
    return boot_anim_ids, boot_opaque_tex_names, boot_pipe_flags

SECTOR_ALIGN = 2048
PKR_LTYPE_SRAM = 6
PKR_LTYPE_CUTSCENE = 8


def _align(value: int, alignment: int) -> int:
    if alignment <= 1:
        return value
    return (value + alignment - 1) & ~(alignment - 1)


def _hip_chunk(tag: bytes, payload: bytes) -> bytes:
    if len(tag) != 4:
        raise ValueError(f"HIP tag must be 4 bytes: {tag!r}")
    out = struct.pack(">4sI", tag, len(payload)) + payload
    if len(payload) & 1:
        out += b"\0"
    return out


def _hip_string(text: str) -> bytes:
    raw = text.encode("utf-8") + b"\0"
    if len(raw) & 1:
        raw += b"\0"
    return raw


def _parse_hip_full(data: bytes) -> dict:
    """Parse a HIP/HOP archive with full metadata needed for lossless repacking."""
    # Run strict validation first via tools/hip.py
    inv = hip.inspect_data(data)

    top = {c.tag: c for c in hip.chunks(data, 0, len(data))}
    pack_children = {c.tag: c for c in hip.chunks(data, top[b"PACK"].start, top[b"PACK"].end)}

    pver_raw = data[pack_children[b"PVER"].start : pack_children[b"PVER"].end]
    pflg_raw = data[pack_children[b"PFLG"].start : pack_children[b"PFLG"].end] if b"PFLG" in pack_children else struct.pack(">I", 0x2E)
    pcrt_raw = data[pack_children[b"PCRT"].start : pack_children[b"PCRT"].end] if b"PCRT" in pack_children else struct.pack(">I", 0)
    pmod_raw = data[pack_children[b"PMOD"].start : pack_children[b"PMOD"].end] if b"PMOD" in pack_children else struct.pack(">I", 0)
    plat_raw = data[pack_children[b"PLAT"].start : pack_children[b"PLAT"].end] if b"PLAT" in pack_children else b""

    dict_children = {c.tag: c for c in hip.chunks(data, top[b"DICT"].start, top[b"DICT"].end)}
    ainf_raw = struct.pack(">I", 0)
    linf_raw = struct.pack(">I", 0)

    assets: dict[int, dict] = {}
    asset_order: list[int] = []
    for item in hip.chunks(data, dict_children[b"ATOC"].start, dict_children[b"ATOC"].end):
        if item.tag == b"AINF":
            ainf_raw = data[item.start : item.end]
        elif item.tag == b"AHDR":
            aid, kind, offset, size, padding, flags = struct.unpack_from(">6I", data, item.start)
            adbg_info = None
            for sub in hip.chunks(data, item.start + 24, item.end):
                if sub.tag == b"ADBG":
                    align_val = struct.unpack_from(">i", data, sub.start)[0]
                    dname, nxt = hip.hip_string(data, sub.start + 4, sub.end)
                    dsrc, nxt = hip.hip_string(data, nxt, sub.end)
                    chksum = struct.unpack_from(">I", data, nxt)[0]
                    adbg_info = {
                        "alignment": align_val,
                        "name": dname,
                        "source": dsrc,
                        "checksum": chksum,
                    }
            payload = data[offset : offset + size] if size > 0 else b""
            assets[aid] = {
                "aid": aid,
                "kind": kind,
                "type": struct.pack(">I", kind).decode("ascii", errors="replace"),
                "offset": offset,
                "size": size,
                "padding": padding,
                "flags": flags,
                "adbg": adbg_info,
                "payload": payload,
            }
            asset_order.append(aid)

    layers: list[dict] = []
    for item in hip.chunks(data, dict_children[b"LTOC"].start, dict_children[b"LTOC"].end):
        if item.tag == b"LINF":
            linf_raw = data[item.start : item.end]
        elif item.tag == b"LHDR":
            ltype, count = struct.unpack_from(">2I", data, item.start)
            refs = list(struct.unpack_from(f">{count}I", data, item.start + 8))
            ldbg_raw = None
            for sub in hip.chunks(data, item.start + 8 + count * 4, item.end):
                if sub.tag == b"LDBG":
                    ldbg_raw = data[sub.start : sub.end]
            layers.append({"type": ltype, "refs": refs, "ldbg": ldbg_raw})

    return {
        "inv": inv,
        "pver": pver_raw,
        "pflg": pflg_raw,
        "pcrt": pcrt_raw,
        "pmod": pmod_raw,
        "plat": plat_raw,
        "ainf": ainf_raw,
        "linf": linf_raw,
        "assets": assets,
        "asset_order": asset_order,
        "layers": layers,
    }


def _build_dict_bytes(parsed: dict, offsets: dict[int, int], paddings: dict[int, int], sizes: dict[int, int]) -> bytes:
    atoc_parts = [_hip_chunk(b"AINF", parsed["ainf"])]
    for aid in parsed["asset_order"]:
        a = parsed["assets"][aid]
        ahdr_body = bytearray(
            struct.pack(
                ">6I",
                aid,
                a["kind"],
                offsets[aid],
                sizes[aid],
                paddings[aid],
                a["flags"],
            )
        )
        adbg = a["adbg"]
        if adbg is not None:
            adbg_body = (
                struct.pack(">i", adbg["alignment"])
                + _hip_string(adbg["name"])
                + _hip_string(adbg["source"])
                + struct.pack(">I", adbg["checksum"])
            )
            ahdr_body.extend(_hip_chunk(b"ADBG", adbg_body))
        atoc_parts.append(_hip_chunk(b"AHDR", bytes(ahdr_body)))

    ltoc_parts = [_hip_chunk(b"LINF", parsed["linf"])]
    for lay in parsed["layers"]:
        refs = lay["refs"]
        lhdr_body = bytearray(struct.pack(f">2I{len(refs)}I", lay["type"], len(refs), *refs))
        if lay["ldbg"] is not None:
            lhdr_body.extend(_hip_chunk(b"LDBG", lay["ldbg"]))
        ltoc_parts.append(_hip_chunk(b"LHDR", bytes(lhdr_body)))

    return _hip_chunk(b"DICT", _hip_chunk(b"ATOC", b"".join(atoc_parts)) + _hip_chunk(b"LTOC", b"".join(ltoc_parts)))


def convert_ps2_csn_to_psp(
    raw: bytes,
    *,
    offline_skins: bool = False,
    offline_skins_w8: bool = False,
    compact_skins_v4: bool = False,
    fallback_skins_v3: bool = False,
    no_skin_strips: bool = False,
    decimate_heavy_skins: bool = False,
    sanitize_skins: bool = False,
    compact_verts: bool = False,
    static_24b: bool = False,
) -> tuple[bytes, bytes, dict]:
    """Convert embedded PS2 RW Clump models inside a CSN cutscene asset to PSP GU format.

    Returns (new_csn_bytes, new_header_bytes, stats).
    Header length, visibility tables, break lists, and all time chunks are preserved;
    only embedded XCUTSCENEDATA_TYPE_RW_MODEL (type 1) chunks with ChunkSize > 0 are
    converted via ps2_geometry.convert_ps2_clump_to_psp(), with MaxModel and
    TimeChunkOffs[0..NumTime] updated to match the new 2048B-aligned model sizes.
    """
    stats = dict.fromkeys((*ps2_geometry.GEOMETRY_STATS, "csn_count", "csn_models"), 0)
    if len(raw) < 80:
        return raw, b"", stats

    (
        magic,
        asset_id,
        num_data,
        num_time,
        max_model,
        max_buf_even,
        max_buf_odd,
        header_size,
        vis_count,
        vis_size,
        break_count,
        pad,
        snd_left,
        snd_right,
    ) = struct.unpack_from("<12I16s16s", raw, 0)

    hskip = _align(header_size, SECTOR_ALIGN)
    data_off = 80
    time_offs_off = data_off + num_data * 16
    time_offs_end = time_offs_off + (num_time + 1) * 4
    if header_size < time_offs_end or hskip > len(raw):
        return raw, raw[: min(header_size, len(raw))], stats

    data_entries = [
        list(struct.unpack_from("<4I", raw, data_off + i * 16))
        for i in range(num_data)
    ]
    time_offs = list(struct.unpack_from(f"<{num_time + 1}I", raw, time_offs_off))
    header_tail = raw[time_offs_end:header_size]

    cur = hskip
    new_data_blob = bytearray()
    new_max_model = max_model

    for entry in data_entries:
        dtype, item_aid, chunk_size, file_off = entry
        if chunk_size == 0:
            entry[3] = 0
            continue
        aligned_old = _align(chunk_size, SECTOR_ALIGN)
        if cur + chunk_size > len(raw):
            raise FormatError(f"CSN {asset_id:08X}: data chunk {item_aid:08X} exceeds payload ({cur + chunk_size} > {len(raw)})")
        chunk_raw = raw[cur : cur + chunk_size]
        cur += aligned_old

        if (dtype & 0x0FFFFFFF) == 1:
            new_chunk, gs = ps2_geometry.convert_ps2_clump_to_psp(
                chunk_raw,
                offline_skins=offline_skins,
                offline_skins_w8=offline_skins_w8,
                compact_skins_v4=compact_skins_v4,
                fallback_skin_w8=fallback_skins_v3,
                no_skin_strips=no_skin_strips,
                sanitize_skins=sanitize_skins,
                compact_verts=compact_verts,
                static_24b=static_24b,
            )
            stats["csn_models"] += 1
            for k in ps2_geometry.GEOMETRY_STATS:
                stats[k] += gs[k]
        else:
            new_chunk = chunk_raw

        new_size = len(new_chunk)
        aligned_new = _align(new_size, SECTOR_ALIGN)
        entry[2] = new_size
        entry[3] = hskip + len(new_data_blob)
        new_data_blob.extend(new_chunk)
        if aligned_new > new_size:
            new_data_blob.extend(b"\0" * (aligned_new - new_size))
        if aligned_new > new_max_model:
            new_max_model = aligned_new

    old_time0 = time_offs[0] if time_offs else cur
    if old_time0 < cur or old_time0 > len(raw):
        raise FormatError(f"CSN {asset_id:08X}: invalid TimeChunkOffs[0]={old_time0} (data_end={cur}, len={len(raw)})")

    new_time0 = hskip + len(new_data_blob)
    delta = new_time0 - old_time0
    new_time_offs = [off + delta for off in time_offs]

    new_header = bytearray()
    new_header.extend(
        struct.pack(
            "<12I16s16s",
            magic,
            asset_id,
            num_data,
            num_time,
            new_max_model,
            max_buf_even,
            max_buf_odd,
            header_size,
            vis_count,
            vis_size,
            break_count,
            pad,
            snd_left,
            snd_right,
        )
    )
    for entry in data_entries:
        new_header.extend(struct.pack("<4I", *entry))
    new_header.extend(struct.pack(f"<{len(new_time_offs)}I", *new_time_offs))
    new_header.extend(header_tail)
    assert len(new_header) == header_size

    out = bytearray(new_header)
    if hskip > header_size:
        out.extend(b"\0" * (hskip - header_size))
    out.extend(new_data_blob)
    out.extend(raw[old_time0:])

    stats["csn_count"] = 1
    return bytes(out), bytes(new_header), stats


def _patch_ctoc_bytes(raw_ctoc: bytes, csn_headers: dict[int, bytes]) -> bytes:
    """Update xCutsceneInfo headers inside a CTOC asset to match converted CSN payloads."""
    if not raw_ctoc or len(raw_ctoc) < 4 or not csn_headers:
        return raw_ctoc
    count = struct.unpack_from("<I", raw_ctoc, 0)[0]
    out = bytearray(raw_ctoc)
    pos = 4
    for _ in range(count):
        if pos + 80 > len(out):
            break
        aid = struct.unpack_from("<I", out, pos + 4)[0]
        hdr_size = struct.unpack_from("<I", out, pos + 28)[0]
        if hdr_size < 80 or pos + hdr_size > len(out):
            break
        if aid in csn_headers:
            new_hdr = csn_headers[aid]
            if len(new_hdr) != hdr_size:
                raise FormatError(f"CTOC header size mismatch for CSN {aid:08X}: {len(new_hdr)} != {hdr_size}")
            out[pos : pos + hdr_size] = new_hdr
        pos += hdr_size
    return bytes(out)


def convert_hip_bytes(
    data: bytes,
    *,
    rgba32_mode: str = "compact",
    strip_sram: bool = False,
    indexed_jsp: bool = False,
    offline_world_strips: bool = False,
    optimize_world_strips: bool = False,
    merge_jsp: bool = False,
    regroup_jsp: bool = False,
    fix_broken_lodt: bool = False,
    offline_pvs: bool = False,
    offline_mips: bool = False,
    offline_skins: bool = False,
    offline_skins_w8: bool = False,
    compact_skins_v4: bool = False,
    fallback_skins_v3: bool = False,
    no_skin_strips: bool = False,
    decimate_heavy_skins: bool = False,
    sanitize_skins: bool = False,
    merge_simp: bool = False,
    compact_verts: bool = False,
    static_24b: bool = False,
    compact_modl_v6: bool = False,
    clean_jsp_degen: bool = False,
    compact_t4: bool = False,
    companion_hip_bytes: bytes | None = None,
    boot_anim_ids: set[int] | None = None,
    boot_opaque_tex_names: set[str] | None = None,
    boot_pipe_flags: dict[int, int] | None = None,
    archive_name: str | None = None,
) -> tuple[bytes, dict]:
    """Convert a PS2 HIP/HOP archive in memory -> PSP-ready HIP/HOP bytes + stats."""
    if compact_skins_v4 and (offline_skins or offline_skins_w8):
        raise ValueError("compact_skins_v4 is mutually exclusive with offline_skins and offline_skins_w8")
    parsed = _parse_hip_full(data)
    use_offline_strips = offline_world_strips or merge_jsp or regroup_jsp
    use_indexed_jsp = indexed_jsp or use_offline_strips

    tex_psm_counts: Counter[int] = Counter()
    tex_mip_count = 0
    geom_stats = dict.fromkeys(
        (
            *ps2_geometry.GEOMETRY_STATS,
            "jspinfo",
            "csn_count",
            "csn_models",
            "jsp_merge_groups",
            "jsp_merged_peers",
            "jsp_regrouped_cells",
            "jsp_morton_sorted",
            "pvs_cells",
            "pvs_culled_pairs",
            "simp_merged",
            "simp_batches",
            "lodt_fixed",
        ),
        0,
    )
    converted_payloads: dict[int, bytes] = {}
    csn_headers: dict[int, bytes] = {}
    ctoc_aids: list[int] = []
    pending_jsp_aids: list[int] = []
    jsp_clump_aids: list[int] = []
    jsp_info_aid: int | None = None
    sram_assets: set[int] = set()
    if strip_sram:
        for lay in parsed["layers"]:
            if lay["type"] == PKR_LTYPE_SRAM:
                sram_assets.update(lay["refs"])

    # Collect MODL asset IDs that already have authored LOD1/LOD2 in LODT so --decimate-heavy-skins
    # only decimates un-LOD'd heavy meshes (never touching player models or authored LOD bases).
    lod_authored_aids: set[int] = set()
    if decimate_heavy_skins:
        for laid in parsed["asset_order"]:
            la = parsed["assets"][laid]
            if la["type"] == "LODT" and len(la["payload"]) >= 4:
                lraw = la["payload"]
                lcnt = struct.unpack_from("<I", lraw, 0)[0]
                for li in range(lcnt):
                    off = 4 + li * 32
                    if off + 32 > len(lraw):
                        break
                    base_aid, _nr, lod0, lod1, lod2 = struct.unpack_from("<If3I", lraw, off)
                    if base_aid and (lod0 or lod1 or lod2):
                        lod_authored_aids.add(base_aid)

    for aid in parsed["asset_order"]:
        a = parsed["assets"][aid]
        raw = a["payload"]
        atype = a["type"]
        dname = a["adbg"]["name"] if a["adbg"] else ""

        if aid in sram_assets:
            converted_payloads[aid] = b""
            continue

        if atype == "RWTX":
            new_blob, meta = ps2_texture.convert_ps2_rwtx_to_psp(
                raw, fallback_name=dname, rgba32_mode=rgba32_mode,
                offline_mips=offline_mips, compact_t4=compact_t4,
            )
            if not meta.get("empty"):
                tex_psm_counts[meta["gu_psm"]] += 1
                if meta.get("mip_count", 1) >= 2:
                    tex_mip_count += 1
            converted_payloads[aid] = new_blob
        elif atype == "MODL":
            if raw:
                dn_low = dname.lower()
                skip_dec = (
                    aid in lod_authored_aids
                    or any(
                        p in dn_low
                        for p in (
                            "spongebob", "patrick", "sandy", "sb_", "pat_", "san_",
                            "boss_sb", "plankton_boss", "b303_brain", "b303_legs", "b303_snot",
                            "duplicatotron3000", "water_trampoline", "b301_lod",
                            "dutchman", "newscaster", "lassoguide", "mspuffs",
                            "boss_sa", "boss_pat", "prawn", "king_neptune",
                            "barnacle_boy", "larry_lobster", "mr_krabs",
                            "mermaidman", "squidward", "gary_bind", "bubble_buddy",
                            "hb09_",
                        )
                    )
                )
                new_blob, gs = ps2_geometry.convert_ps2_clump_to_psp(
                    raw,
                    offline_skins=offline_skins,
                    offline_skins_w8=offline_skins_w8,
                    compact_skins_v4=compact_skins_v4,
                    fallback_skin_w8=fallback_skins_v3,
                    no_skin_strips=no_skin_strips,
                    decimate_heavy_skins=decimate_heavy_skins and not skip_dec,
                    sanitize_skins=sanitize_skins,
                    compact_verts=compact_verts,
                    static_24b=static_24b,
                    compact_modl_v6=compact_modl_v6,
                    asset_name=dname,
                )
                for k in ps2_geometry.GEOMETRY_STATS:
                    geom_stats[k] += gs[k]
                converted_payloads[aid] = new_blob
            else:
                converted_payloads[aid] = b""
        elif atype == "JSP ":
            if raw:
                pending_jsp_aids.append(aid)
            else:
                converted_payloads[aid] = b""
        elif atype == "CSN ":
            if raw:
                new_blob, new_hdr, cs = convert_ps2_csn_to_psp(
                    raw,
                    offline_skins=offline_skins,
                    offline_skins_w8=offline_skins_w8,
                    compact_skins_v4=compact_skins_v4,
                    no_skin_strips=no_skin_strips,
                    sanitize_skins=sanitize_skins,
                    compact_verts=compact_verts,
                    static_24b=static_24b,
                )
                for k in (*ps2_geometry.GEOMETRY_STATS, "csn_count", "csn_models"):
                    geom_stats[k] += cs[k]
                converted_payloads[aid] = new_blob
                if new_hdr:
                    csn_headers[aid] = new_hdr
            else:
                converted_payloads[aid] = b""
        elif atype == "CTOC":
            ctoc_aids.append(aid)
            converted_payloads[aid] = raw
        elif atype == "LODT" and fix_broken_lodt and len(raw) >= 4:
            # Repair broken vanilla LODT entries where an authored LOD0 exists (e.g. BB04 mr_krabs_bind_LOD1)
            # but its switch distance exceeds noRenderDist (1000m > 45m), preventing the authored LOD from activating.
            lbuf = bytearray(raw)
            lcnt = struct.unpack_from("<I", lbuf, 0)[0]
            for li in range(lcnt):
                off = 4 + li * 32
                if off + 32 > len(lbuf):
                    break
                base_aid, nr_dist, lod0, lod1, lod2, d0, d1, d2 = struct.unpack_from("<If3I3f", lbuf, off)
                if base_aid and lod0 and nr_dist > 10.0 and d0 > nr_dist:
                    new_d0 = round(min(26.0, nr_dist * 0.6), 1)
                    struct.pack_into("<f", lbuf, off + 20, new_d0)
                    geom_stats["lodt_fixed"] += 1
            converted_payloads[aid] = bytes(lbuf)
        else:
            # Already native little-endian MIPS (SIMP/PLAT/TRIG/PLYR/VIL/DYNA/ATBL/ANIM/TEXT/...)
            converted_payloads[aid] = raw

    aname_upper = (archive_name or "").upper()
    scene_tag = Path(aname_upper).stem[:4] if aname_upper else ""
    allow_merge = merge_jsp and ("HB02" not in aname_upper)
    allow_regroup = regroup_jsp and ("HB02" not in aname_upper) and ("HB03" not in aname_upper)
    scene_opaque_tex_names: set[str] | None = None
    if pending_jsp_aids and (optimize_world_strips or allow_regroup or allow_merge or (regroup_jsp and "HB03" in aname_upper)):
        scene_opaque_tex_names = set(boot_opaque_tex_names or ())
        for aid in parsed["asset_order"]:
            a = parsed["assets"][aid]
            if a["type"] != "RWTX":
                continue
            blob = converted_payloads.get(aid, b"")
            if not blob:
                continue
            try:
                meta = ps2_texture.inspect_psp_rwtx(blob)
            except Exception:
                continue
            if ps2_texture.psp_rwtx_is_opaque(blob, meta):
                scene_opaque_tex_names.add(meta["name"].lower())

    for aid in pending_jsp_aids:
        raw = parsed["assets"][aid]["payload"]
        new_blob, gs = ps2_geometry.convert_ps2_jsp_to_psp(
            raw,
            indexed=use_indexed_jsp,
            offline_strips=use_offline_strips,
            optimize_world_strips=optimize_world_strips,
            opaque_tex_names=scene_opaque_tex_names if optimize_world_strips else None,
            compact_verts=compact_verts,
            static_24b=static_24b,
            clean_jsp_degen=clean_jsp_degen,
        )
        if gs.get("jspinfo"):
            geom_stats["jspinfo"] += 1
            jsp_info_aid = aid
        else:
            for k in ps2_geometry.GEOMETRY_STATS:
                geom_stats[k] += gs[k]
            jsp_clump_aids.append(aid)
        converted_payloads[aid] = new_blob

    # Optional spatial regrouping / merging of opaque JSP atomics
    # (skip HB02 to keep PspRoomCull per-room granularity; skip HB03 in regroup_jsp to preserve window portals).
    active_jsp_spheres: dict[int, tuple[float, float, float, float]] = {}
    if jsp_clump_aids and jsp_info_aid is not None:
        if allow_regroup:
            merged_blobs, mstats, active_jsp_spheres = ps2_geometry.regroup_jsp_clumps(
                [converted_payloads[aid] for aid in jsp_clump_aids],
                converted_payloads[jsp_info_aid],
                offline_strips=use_offline_strips,
                opaque_tex_names=scene_opaque_tex_names,
                compact_verts=compact_verts,
                clean_degen=clean_jsp_degen,
            )
            for aid, mblob in zip(jsp_clump_aids, merged_blobs):
                converted_payloads[aid] = mblob
            geom_stats["jsp_merge_groups"] += mstats["jsp_merge_groups"]
            geom_stats["jsp_merged_peers"] += mstats["jsp_merged_peers"]
            geom_stats["jsp_regrouped_cells"] += mstats["jsp_regrouped_cells"]
            geom_stats["jsp_morton_sorted"] += mstats["jsp_morton_sorted"]
        elif allow_merge or (regroup_jsp and "HB03" in aname_upper):
            merged_blobs, mstats = ps2_geometry.merge_jsp_clumps(
                [converted_payloads[aid] for aid in jsp_clump_aids],
                converted_payloads[jsp_info_aid],
                offline_strips=use_offline_strips,
                optimize_world_strips=optimize_world_strips,
                opaque_tex_names=scene_opaque_tex_names,
                compact_verts=compact_verts,
                static_24b=static_24b,
                clean_degen=clean_jsp_degen,
            )
            for aid, mblob in zip(jsp_clump_aids, merged_blobs):
                converted_payloads[aid] = mblob
            geom_stats["jsp_merge_groups"] += mstats["jsp_merge_groups"]
            geom_stats["jsp_merged_peers"] += mstats["jsp_merged_peers"]

        # Optional clump-level offline extensions attached to the first JSP clump (env->jsp->clump)
        extra_clump_chunks: list[bytes] = []
        if offline_pvs and scene_tag:
            secs = list(ps2_geometry.sections(converted_payloads[jsp_info_aid]))
            if len(secs) >= 2 and secs[1].kind == 0xBEEF02:
                _, jsp_node_count = struct.unpack_from("<2I", converted_payloads[jsp_info_aid], secs[1].start + 4)
                if not active_jsp_spheres:
                    active_jsp_spheres = ps2_geometry.extract_active_jsp_spheres(
                        [converted_payloads[aid] for aid in jsp_clump_aids],
                        converted_payloads[jsp_info_aid],
                    )
                pvs_chunk, pstats = psp_pvs.build_env_pvs_chunk(
                    scene_tag, jsp_node_count, active_jsp_spheres
                )
                if pvs_chunk is not None:
                    extra_clump_chunks.append(pvs_chunk)
                geom_stats["pvs_cells"] += pstats["pvs_cells"]
                geom_stats["pvs_culled_pairs"] += pstats["pvs_culled_pairs"]

        if merge_simp and companion_hip_bytes is not None and ("HB02" not in aname_upper) and ("HB03" not in aname_upper):
            hip_parsed = _parse_hip_full(companion_hip_bytes)
            psb_chunk, sstats = psp_simp_batch.build_simp_batch_chunk(
                hip_parsed,
                parsed,
                converted_payloads,
                boot_anim_ids=boot_anim_ids,
                boot_opaque_tex_names=boot_opaque_tex_names,
                boot_pipe_flags=boot_pipe_flags,
                offline_strips=use_offline_strips,
                compact_verts=compact_verts,
                compact_v6=compact_modl_v6,
                allow_cutout=compact_modl_v6,
            )
            if psb_chunk is not None:
                extra_clump_chunks.append(psb_chunk)
            geom_stats["simp_merged"] += sstats["simp_merged"]
            geom_stats["simp_batches"] += sstats["simp_batches"]

        if extra_clump_chunks:
            lead_aid = jsp_clump_aids[0]
            converted_payloads[lead_aid] = ps2_geometry.append_clump_extension_chunks(
                converted_payloads[lead_aid], extra_clump_chunks
            )

    for ctoc_aid in ctoc_aids:
        converted_payloads[ctoc_aid] = _patch_ctoc_bytes(converted_payloads[ctoc_aid], csn_headers)

    sizes = {aid: len(converted_payloads[aid]) for aid in parsed["asset_order"]}

    # Build PACK metadata (PCNT updated with actual max asset/layer sizes after layout)
    hipa_chunk = _hip_chunk(b"HIPA", b"")
    plat_chunk = (
        _hip_chunk(b"PLAT", parsed["plat"])
        if parsed["plat"]
        else _hip_chunk(
            b"PLAT",
            b"P2\0\0" + _hip_string("PlayStation 2") + _hip_string("NTSC") + _hip_string("US Common") + _hip_string("Sponge Bob"),
        )
    )

    def build_pack(max_asset_sz: int, max_layer_sz: int, max_xform_sz: int) -> bytes:
        pcnt = struct.pack(
            ">5I",
            len(parsed["asset_order"]),
            len(parsed["layers"]),
            max_asset_sz,
            max_layer_sz,
            max_xform_sz,
        )
        return _hip_chunk(
            b"PACK",
            _hip_chunk(b"PVER", parsed["pver"])
            + _hip_chunk(b"PFLG", parsed["pflg"])
            + _hip_chunk(b"PCNT", pcnt)
            + _hip_chunk(b"PCRT", parsed["pcrt"])
            + _hip_chunk(b"PMOD", parsed["pmod"])
            + plat_chunk,
        )

    # Pass 1: measure exact header size up to start of DPAK payload bytes
    zero_map = {aid: 0 for aid in parsed["asset_order"]}
    pack_probe = build_pack(0, 0, 0)
    dict_probe = _build_dict_bytes(parsed, zero_map, zero_map, sizes)
    dhdr_chunk = _hip_chunk(b"DHDR", struct.pack(">i", -1))
    # File prefix before DPAK payload = HIPA + PACK + DICT + STRM_hdr(8) + DHDR + DPAK_hdr(8)
    dpak_payload_file_start = len(hipa_chunk) + len(pack_probe) + len(dict_probe) + 8 + len(dhdr_chunk) + 8

    # Layout DPAK payload in exact layer order so xpkrsvc reads each layer in one contiguous read
    dpak_buf = bytearray()
    # Initial 4-byte pad-count header (retail convention inside DPAK) + align first layer to 2048B
    first_aligned = _align(dpak_payload_file_start + 4, SECTOR_ALIGN)
    init_pad = first_aligned - (dpak_payload_file_start + 4)
    dpak_buf.extend(struct.pack(">I", init_pad))
    dpak_buf.extend(b"\x33" * init_pad)

    offsets: dict[int, int] = {aid: 0 for aid in parsed["asset_order"]}
    paddings: dict[int, int] = {aid: 0 for aid in parsed["asset_order"]}
    max_layer_size = 0
    max_xform_size = 0
    placed: set[int] = set()

    for lay in parsed["layers"]:
        refs = lay["refs"]
        if not refs:
            continue
        # Align start of each non-empty layer to SECTOR_ALIGN (2048B)
        cur_file_pos = dpak_payload_file_start + len(dpak_buf)
        aligned_start = _align(cur_file_pos, SECTOR_ALIGN)
        if aligned_start > cur_file_pos:
            dpak_buf.extend(b"\0" * (aligned_start - cur_file_pos))

        layer_start = dpak_payload_file_start + len(dpak_buf)
        prev_aid: int | None = None
        for idx, aid in enumerate(refs):
            if aid in placed:
                raise FormatError(f"Ассет {aid:08X} встречается в нескольких слоях")
            placed.add(aid)
            a = parsed["assets"][aid]
            payload = converted_payloads[aid]
            align_req = 16
            if a["adbg"] is not None and a["adbg"]["alignment"] > align_req:
                align_req = a["adbg"]["alignment"]
            # Ensure power-of-two / positive alignment <= 2048
            align_req = min(SECTOR_ALIGN, max(16, align_req))

            if idx > 0:
                cur_pos = dpak_payload_file_start + len(dpak_buf)
                next_pos = _align(cur_pos, align_req)
                pad_bytes = next_pos - cur_pos
                if pad_bytes:
                    dpak_buf.extend(b"\0" * pad_bytes)
                if prev_aid is not None:
                    paddings[prev_aid] = pad_bytes

            asset_pos = dpak_payload_file_start + len(dpak_buf)
            offsets[aid] = asset_pos if len(payload) > 0 else asset_pos
            dpak_buf.extend(payload)
            prev_aid = aid

        # Pad layer end up to next 2048B sector so xpkrsvc's 2048-rounded laysize read never hits EOF
        raw_layer_bytes = (dpak_payload_file_start + len(dpak_buf)) - layer_start
        sector_layer_bytes = _align(raw_layer_bytes, SECTOR_ALIGN) if raw_layer_bytes > 0 else 0
        tail_pad = sector_layer_bytes - raw_layer_bytes
        if tail_pad:
            dpak_buf.extend(b"\0" * tail_pad)
        if prev_aid is not None:
            paddings[prev_aid] = tail_pad

        if sector_layer_bytes > max_layer_size:
            max_layer_size = sector_layer_bytes
        if lay["type"] in (1, 2, 3) and sector_layer_bytes > max_xform_size:
            max_xform_size = sector_layer_bytes

    max_asset_size = max(sizes.values(), default=0)

    # Pass 2: assemble final PACK + DICT + STRM with exact offsets and verify prefix size invariant
    pack_final = build_pack(max_asset_size, max_layer_size, max_xform_size)
    dict_final = _build_dict_bytes(parsed, offsets, paddings, sizes)
    strm_final = _hip_chunk(b"STRM", dhdr_chunk + _hip_chunk(b"DPAK", bytes(dpak_buf)))

    actual_dpak_start = len(hipa_chunk) + len(pack_final) + len(dict_final) + 8 + len(dhdr_chunk) + 8
    if actual_dpak_start != dpak_payload_file_start:
        raise RuntimeError(f"DPAK start mismatch: {actual_dpak_start} != {dpak_payload_file_start}")

    out_bytes = hipa_chunk + pack_final + dict_final + strm_final

    # Independent self-check with tools/hip.py!
    out_inv = hip.inspect_data(out_bytes)
    if out_inv["asset_count"] != parsed["inv"]["asset_count"] or out_inv["layer_count"] != parsed["inv"]["layer_count"]:
        raise RuntimeError("Число ассетов/слоёв после перепаковки не совпало")

    stats = {
        "source_bytes": len(data),
        "output_bytes": len(out_bytes),
        "asset_count": out_inv["asset_count"],
        "layer_count": out_inv["layer_count"],
        "sha256": hashlib.sha256(out_bytes).hexdigest(),
        "textures_by_gu_psm": {str(k): v for k, v in sorted(tex_psm_counts.items())},
        "textures_with_offline_mips": tex_mip_count,
        "geometry": geom_stats,
        "stripped_sram_assets": len(sram_assets),
    }
    return out_bytes, stats


def patch_sb_ini(raw_ini: bytes, boot_scene: str | None = None, show_menu: int | None = None) -> bytes:
    """Copy SB.INI cleanly, optionally overriding BOOT= and ShowMenuOnBoot=."""
    lines = raw_ini.decode("utf-8", errors="replace").splitlines()
    out_lines: list[str] = []
    boot_seen = False
    menu_seen = False
    for line in lines:
        stripped = line.strip()
        if boot_scene and stripped.upper().startswith("BOOT="):
            out_lines.append(f"BOOT={boot_scene}")
            boot_seen = True
        elif show_menu is not None and stripped.lower().startswith("showmenuonboot"):
            out_lines.append(f"ShowMenuOnBoot = {show_menu}")
            menu_seen = True
        else:
            out_lines.append(line)
    if boot_scene and not boot_seen:
        out_lines.append(f"BOOT={boot_scene}")
    if show_menu is not None and not menu_seen:
        out_lines.append(f"ShowMenuOnBoot = {show_menu}")
    return ("\r\n".join(out_lines) + "\r\n").encode("utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ps2-iso", type=Path, default=DEFAULT_PS2_ISO, help="Path to PS2 SLUS-20680 ISO")
    parser.add_argument("--input-file", type=Path, default=None, help="Convert a single loose PS2 HIP/HOP file")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR, help="Output directory for converted PSP files")
    parser.add_argument(
        "--preset",
        choices=tuple(ARCHIVE_PRESETS.keys()),
        default=None,
        help="Named archive preset: 'hb02', 'stage4', 'stage5', 'stage5-act1', 'stage5-act2' (+BC/RB/SM/B201), or 'all' (52 scenes / 114 archives)",
    )
    parser.add_argument(
        "--archives",
        nargs="+",
        default=None,
        help="Archive paths inside PS2 ISO to convert (overrides --preset)",
    )
    parser.add_argument("--rgba32-mode", choices=("compact", "8888"), default="compact")
    parser.add_argument("--strip-sram", action="store_true", help="Zero out PKR_LTYPE_SRAM audio layers (smaller test builds)")
    parser.add_argument("--indexed-jsp", action="store_true", help="Opt-in PSP1 v2: exact deduplication + uint16 indices for static JSP only (requires new EBOOT)")
    parser.add_argument("--offline-world-strips", action="store_true", help="Opt-in PSP1 v3: embed offline WorldStrip tables in static JSP (implies --indexed-jsp)")
    parser.add_argument("--optimize-world-strips", action="store_true", help="Opt-in: reorder opaque JSP triangles by strip adjacency and strip each 8-tri block with 1-index swap turns (100%% PSP1 v3/v5 compatible)")
    parser.add_argument("--merge-jsp", action="store_true", help="Opt-in PSP1 v3/v5: spatially merge small opaque JSP atomics by state/material (implies --offline-world-strips)")
    parser.add_argument("--regroup-jsp", action="store_true", help="Opt-in PSP1 v3+: spatially rebucket ALL opaque JSP atomics into 32x32m cells + Morton chunk sort (implies --offline-world-strips)")
    parser.add_argument("--fix-broken-lodt", action="store_true", help="Opt-in: repair vanilla LODT entries where authored lod0 distance exceeds noRenderDist (e.g. BB04 mr_krabs_bind_LOD1 @ 1000m)")
    parser.add_argument("--offline-pvs", action="store_true", help="Opt-in PVS1: bake conservative 0-leak 3D cell PVS into the first JSP clump")
    parser.add_argument("--offline-mips", action="store_true", help="Opt-in RWTX: bake gamma-aware swizzled T8 3D mipmaps (TBP1..2) + normalized PS2 alpha")
    parser.add_argument("--offline-skins", action="store_true", help="Opt-in PSK1: sanitize RpSkin weights for 100%% hwskin + bake <=8-bone batches and per-bone AABBs")
    parser.add_argument("--offline-skins-w8", action="store_true", help="Opt-in PSK1 v3: sanitize RpSkin + offline-bake GU_WEIGHT_8BIT + float32 UV/XYZ + stabilized 8-bone batches for O(1) zero-stutter load")
    parser.add_argument("--compact-skins-v4", action="store_true", help="Opt-in PSK1 v4: global pos_scale=16 / UV16(16,-16) + GU_COLOR_5551 + degenerate-stitched strips (mutually exclusive with --offline-skins/--offline-skins-w8)")
    parser.add_argument("--fallback-skins-v3", action="store_true", help="Opt-in: fall back to PSK1 v3 (GU_WEIGHT_8BIT + float32 UV/XYZ + bone bounds) when a skinned mesh exceeds PSK1 v4 limits")
    parser.add_argument("--no-skin-strips", action="store_true", help="Emit GU_TRIANGLES instead of GU_TRIANGLE_STRIP in PSK1 v4 (for A/B testing)")
    parser.add_argument("--decimate-heavy-skins", action="store_true", help="Opt-in: seam-preserving QEM decimation for un-LOD'd heavy robot/NPC PSK1 meshes (>=850 tris)")
    parser.add_argument("--sanitize-skins", action="store_true", help="Sanitize RpSkin weights (<0.002 noise + trim >8-bone tris) directly in standard 0x116 RpSkin for 100%% float32 hwskin with zero PSK1 overhead")
    parser.add_argument("--merge-simp", action="store_true", help="Opt-in PSB1: merge provably static decorative SIMPs from companion HIP into world-space PSP1 v3/v5 batches")
    parser.add_argument("--static-24b", action="store_true", help="Opt-in PSP1 v5: 24-byte unquantized float32 static geometry without unused normals (-14.3%% DDR/RAM, 0 seams, shared world GU_MODEL)")
    parser.add_argument("--compact-modl-v6", action="store_true", help="Opt-in PSP1 v6: linear per-mesh 12B/16B/24B compact format for static MODLs (excludes JSP, disco, sign_gl, skinned)")
    parser.add_argument("--clean-jsp-degen", action="store_true", help="Opt-in: drop literal degenerate triangles (i0==i1||i1==i2||i0==i2) inside JSP PSP1 only (preserves 0x50E BinMesh & CCOL)")
    parser.add_argument("--compact-verts", action="store_true", help="Legacy opt-in PSP1 v4: 16-byte quantized GU_VERTEX_16BIT + GU_TEXTURE_16BIT static geometry (deprecated on PSP-3000 due to 24-bit GE seams)")
    parser.add_argument("--compact-t4", action="store_true", help="Opt-in RWTX: compact eligible opaque T8 textures (RGB RMSE<=7.0) to swizzled T4 + T4 mips (2x less VRAM, 16x smaller CLUT)")
    parser.add_argument(
        "--offline-all",
        action="store_true",
        help="Enable hardware-verified clean Phase 2 offline optimizations (--offline-world-strips --offline-mips --compact-t4 --static-24b --sanitize-skins)",
    )
    parser.add_argument(
        "--phase4-compact",
        action="store_true",
        help="Enable Phase 4 compact optimizations (--clean-jsp-degen --compact-modl-v6 --compact-skins-v4)",
    )
    parser.add_argument(
        "--production-profile",
        action="store_true",
        help="Apply full PSP-3000 hardware-verified profile (--offline-all --phase4-compact --decimate-heavy-skins --optimize-world-strips + per-scene PSB1/PSK1v3/JSP-merge winners)",
    )
    parser.add_argument("--boot-scene", default=None, help="Override BOOT= in SB.INI (default: HB00 for menu/stage5 with HB00, else HB02)")
    parser.add_argument("--show-menu", type=int, choices=(0, 1), default=0, help="Override ShowMenuOnBoot in SB.INI (default: 0)")
    parser.add_argument("--verify-determinism", action="store_true", help="Re-convert first archive and assert identical SHA-256")
    args = parser.parse_args(argv)
    if args.production_profile:
        args.offline_all = True
        args.phase4_compact = True
        args.decimate_heavy_skins = True
        args.optimize_world_strips = True
    if args.offline_all:
        args.offline_world_strips = True
        args.offline_mips = True
        args.compact_t4 = True
        args.static_24b = True
        args.sanitize_skins = True
    if args.phase4_compact:
        args.clean_jsp_degen = True
        args.compact_modl_v6 = True
        args.compact_skins_v4 = True
    if args.compact_skins_v4 and (args.offline_skins or args.offline_skins_w8):
        parser.error("--compact-skins-v4 is mutually exclusive with --offline-skins and --offline-skins-w8")
    if args.archives is None:
        args.archives = list(ARCHIVE_PRESETS[args.preset or "hb02"])
    if args.boot_scene is None:
        has_hb00 = any(a.upper().replace("\\", "/") == "HB/HB00.HIP" for a in args.archives)
        args.boot_scene = "HB00" if (has_hb00 and (args.show_menu == 1 or args.preset in ("stage5", "stage5-act1", "stage5-act2", "all"))) else "HB02"

    args.out_dir.mkdir(parents=True, exist_ok=True)
    manifest: dict[str, object] = {
        "schema": 1,
        "source_platform": "PS2 SLUS-20680",
        "target_platform": "PSP GU",
        "rgba32_mode": args.rgba32_mode,
        "strip_sram": args.strip_sram,
        "indexed_jsp": args.indexed_jsp or args.offline_world_strips or args.merge_jsp or args.regroup_jsp,
        "offline_world_strips": args.offline_world_strips or args.merge_jsp or args.regroup_jsp,
        "optimize_world_strips": args.optimize_world_strips,
        "merge_jsp": args.merge_jsp,
        "regroup_jsp": args.regroup_jsp,
        "fix_broken_lodt": args.fix_broken_lodt,
        "offline_pvs": args.offline_pvs,
        "offline_mips": args.offline_mips,
        "offline_skins": args.offline_skins,
        "offline_skins_w8": args.offline_skins_w8,
        "compact_skins_v4": args.compact_skins_v4,
        "fallback_skins_v3": args.fallback_skins_v3,
        "no_skin_strips": args.no_skin_strips,
        "decimate_heavy_skins": args.decimate_heavy_skins,
        "sanitize_skins": args.sanitize_skins,
        "merge_simp": args.merge_simp,
        "compact_verts": args.compact_verts,
        "static_24b": args.static_24b,
        "compact_modl_v6": args.compact_modl_v6,
        "clean_jsp_degen": args.clean_jsp_degen,
        "compact_t4": args.compact_t4,
        "files": {},
    }

    if args.input_file is not None:
        raw = args.input_file.read_bytes()
        out_bytes, stats = convert_hip_bytes(
            raw,
            rgba32_mode=args.rgba32_mode,
            strip_sram=args.strip_sram,
            indexed_jsp=args.indexed_jsp,
            offline_world_strips=args.offline_world_strips,
            optimize_world_strips=args.optimize_world_strips,
            merge_jsp=args.merge_jsp,
            regroup_jsp=args.regroup_jsp,
            fix_broken_lodt=args.fix_broken_lodt,
            offline_pvs=args.offline_pvs,
            offline_mips=args.offline_mips,
            offline_skins=args.offline_skins,
            offline_skins_w8=args.offline_skins_w8,
            compact_skins_v4=args.compact_skins_v4,
            fallback_skins_v3=args.fallback_skins_v3,
            no_skin_strips=args.no_skin_strips,
            decimate_heavy_skins=args.decimate_heavy_skins,
            sanitize_skins=args.sanitize_skins,
            merge_simp=args.merge_simp,
            compact_verts=args.compact_verts,
            static_24b=args.static_24b,
            compact_modl_v6=args.compact_modl_v6,
            clean_jsp_degen=args.clean_jsp_degen,
            compact_t4=args.compact_t4,
            archive_name=args.input_file.name,
        )
        dst = args.out_dir / args.input_file.name
        dst.write_bytes(out_bytes)
        manifest["files"][args.input_file.name] = stats
        print(f"Converted {args.input_file.name}: {stats['source_bytes']:,} -> {stats['output_bytes']:,} B (sha256={stats['sha256'][:12]})")
    else:
        if not args.ps2_iso.is_file():
            print(f"ERROR: PS2 ISO not found: {args.ps2_iso}", file=sys.stderr)
            return 2
        index = ps2_iso.read_iso_index(args.ps2_iso)

        boot_anim_ids: set[int] = set()
        boot_opaque_tex_names: set[str] = set()
        boot_pipe_flags: dict[int, int] = {}
        need_simp_ctx = args.merge_simp or args.optimize_world_strips or (
            args.production_profile
            and any(a.replace("\\", "/").lstrip("/").upper() in PRODUCTION_MERGE_SIMP_ARCHIVES for a in args.archives)
        )
        if need_simp_ctx:
            boot_anim_ids, boot_opaque_tex_names, boot_pipe_flags = collect_boot_simp_context(
                args.ps2_iso, index, rgba32_mode=args.rgba32_mode
            )

        # Convert SB.INI
        raw_ini = ps2_iso.read_iso_file(args.ps2_iso, index, "SB.INI")
        out_ini = patch_sb_ini(raw_ini, boot_scene=args.boot_scene, show_menu=args.show_menu)
        (args.out_dir / "SB.INI").write_bytes(out_ini)
        manifest["files"]["SB.INI"] = {
            "source_bytes": len(raw_ini),
            "output_bytes": len(out_ini),
            "sha256": hashlib.sha256(out_ini).hexdigest(),
            "boot_scene": args.boot_scene,
            "show_menu": args.show_menu,
        }

        for idx, rel in enumerate(args.archives):
            norm_rel = rel.replace("\\", "/").lstrip("/").upper()
            raw = ps2_iso.read_iso_file(args.ps2_iso, index, norm_rel)
            per_arch = production_archive_overrides(norm_rel) if args.production_profile else {}
            arch_merge_simp = args.merge_simp or per_arch.get("merge_simp", False)
            arch_merge_jsp = args.merge_jsp or per_arch.get("merge_jsp", False)
            arch_fallback_v3 = args.fallback_skins_v3 or per_arch.get("fallback_skins_v3", False)
            companion_hip: bytes | None = None
            if arch_merge_simp and norm_rel.endswith(".HOP"):
                hip_rel = norm_rel[:-4] + ".HIP"
                if hip_rel in index:
                    companion_hip = ps2_iso.read_iso_file(args.ps2_iso, index, hip_rel)
            conv_kw = dict(
                rgba32_mode=args.rgba32_mode,
                strip_sram=args.strip_sram,
                indexed_jsp=args.indexed_jsp,
                offline_world_strips=args.offline_world_strips,
                optimize_world_strips=args.optimize_world_strips,
                merge_jsp=arch_merge_jsp,
                regroup_jsp=args.regroup_jsp,
                fix_broken_lodt=args.fix_broken_lodt,
                offline_pvs=args.offline_pvs,
                offline_mips=args.offline_mips,
                offline_skins=args.offline_skins,
                offline_skins_w8=args.offline_skins_w8,
                compact_skins_v4=args.compact_skins_v4,
                fallback_skins_v3=arch_fallback_v3,
                no_skin_strips=args.no_skin_strips,
                decimate_heavy_skins=args.decimate_heavy_skins,
                sanitize_skins=args.sanitize_skins,
                merge_simp=arch_merge_simp,
                compact_verts=args.compact_verts,
                static_24b=args.static_24b,
                compact_modl_v6=args.compact_modl_v6,
                clean_jsp_degen=args.clean_jsp_degen,
                compact_t4=args.compact_t4,
                companion_hip_bytes=companion_hip,
                boot_anim_ids=boot_anim_ids,
                boot_opaque_tex_names=boot_opaque_tex_names,
                boot_pipe_flags=boot_pipe_flags,
                archive_name=norm_rel,
            )
            out_bytes, stats = convert_hip_bytes(raw, **conv_kw)
            if args.verify_determinism and idx == 0:
                out2, stats2 = convert_hip_bytes(raw, **conv_kw)
                if out2 != out_bytes or stats2["sha256"] != stats["sha256"]:
                    raise RuntimeError(f"Non-deterministic conversion detected for {norm_rel}")
            dst = args.out_dir / norm_rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(out_bytes)
            manifest["files"][norm_rel] = stats
            print(
                f"Converted {norm_rel:14s}: {stats['source_bytes']:10,} -> {stats['output_bytes']:10,} B "
                f"| assets={stats['asset_count']:4d} | tex={stats['textures_by_gu_psm']} "
                f"| geom={stats['geometry']} | sha256={stats['sha256'][:12]}"
            )

    manifest_path = args.out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"\nManifest written to {manifest_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
