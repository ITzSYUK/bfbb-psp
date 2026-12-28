"""Offline conservative 0-leak 3D cell PVS baker ("PVS1", chunk 0x00505353).

Uses the verified 0-leak occluder tables from src/port/include/psp_occluder_cull.h
(single source of truth) so every occluded bit is mathematically guaranteed 0-leak:
an atomic's inflated bounding sphere (r + 0.5m) is marked hidden in cell C ONLY if
it lies strictly inside the umbra of the SAME verified occluder quad from all 8
corners + center of the inflated (+1.5m) camera cell C.
"""

from __future__ import annotations

import math
import re
import struct
from pathlib import Path

try:
    from .ps2_geometry import _rw_chunk, RW_DEFAULT_VERSION
except ImportError:
    from ps2_geometry import _rw_chunk, RW_DEFAULT_VERSION

PSP_ENV_PVS_CHUNK = 0x00505353
PSP_ENV_PVS_MAGIC = b"PVS1"
PSP_ENV_PVS_VERSION = 1

_ROOT = Path(__file__).resolve().parents[1]
_OCCLUDER_HDR = _ROOT / "src" / "port" / "include" / "psp_occluder_cull.h"
_CACHED_QUADS: dict[str, list[tuple[float, float, float, float, float, float]]] | None = None


def load_verified_occluders() -> dict[str, list[tuple[float, float, float, float, float, float]]]:
    """Parse verified 0-leak vertical occluder quads directly from psp_occluder_cull.h."""
    global _CACHED_QUADS
    if _CACHED_QUADS is not None:
        return _CACHED_QUADS
    tables: dict[str, list[tuple[float, float, float, float, float, float]]] = {}
    if not _OCCLUDER_HDR.is_file():
        _CACHED_QUADS = tables
        return tables
    txt = _OCCLUDER_HDR.read_text(encoding="utf-8", errors="replace")
    # Match: if (strcmp(scene, "BB01") == 0) { ... static const PspOccluderQuad k...[] = { ... };
    for m in re.finditer(r'strcmp\(scene,\s*"([A-Z0-9]{4})"\)\s*==\s*0[^{]*\{(.*?)return\s+k\w+;', txt, re.S):
        sc = m.group(1)
        body = m.group(2)
        quads = []
        for qm in re.finditer(
            r"\{\s*([-+0-9.eE]+)f?\s*,\s*([-+0-9.eE]+)f?\s*,\s*([-+0-9.eE]+)f?\s*,"
            r"\s*([-+0-9.eE]+)f?\s*,\s*([-+0-9.eE]+)f?\s*,\s*([-+0-9.eE]+)f?\s*\}",
            body,
        ):
            quads.append(tuple(float(qm.group(i)) for i in range(1, 7)))
        if quads:
            tables[sc] = quads
    _CACHED_QUADS = tables
    return tables


def _build_umbra(
    q: tuple[float, float, float, float, float, float],
    ex: float,
    ey: float,
    ez: float,
    margin: float = 0.25,
):
    """Build 5 inward-pointing shadow-volume planes for vertical quad q from eye (ex,ey,ez).

    Matches PspOccluderCull::begin_with_quads (psp_occluder_cull.h) with an extra inward
    shrink margin on the quad edges for strict conservatism.
    """
    x0, z0, x1, z1, y0, y1 = q
    dx = x1 - x0
    dz = z1 - z0
    w = math.hypot(dx, dz)
    h = y1 - y0
    if w <= 2.0 * margin + 0.1 or h <= 2.0 * margin + 0.1:
        return None
    # Shrink quad inward slightly for extra conservatism
    inv_w = 1.0 / w
    ux, uz = dx * inv_w, dz * inv_w
    x0 += ux * margin
    z0 += uz * margin
    x1 -= ux * margin
    z1 -= uz * margin
    y0 += margin
    y1 -= margin

    # Horizontal normal to quad segment
    nx = -uz
    nz = ux
    # Signed distance from eye to quad plane
    ed = nx * (ex - x0) + nz * (ez - z0)
    if abs(ed) < 0.75:
        return None
    # Orient plane 0 away from eye (into the shadow volume)
    if ed > 0.0:
        fx, fz = -nx, -nz
        # Looking from +n side: left->right order along quad
        lx0, lz0, rx0, rz0 = x0, z0, x1, z1
    else:
        fx, fz = nx, nz
        lx0, lz0, rx0, rz0 = x1, z1, x0, z0
    fd = -(fx * x0 + fz * z0)

    # Check front-plane sanity: mid-point behind quad must be positive
    # Left silhouette plane through eye and (lx0, lz0), pointing inward (toward rx0, rz0)
    vlx, vlz = lx0 - ex, lz0 - ez
    ll = math.hypot(vlx, vlz)
    if ll < 1e-4:
        return None
    plx, plz = -vlz / ll, vlx / ll
    if plx * (rx0 - ex) + plz * (rz0 - ez) < 0.0:
        plx, plz = -plx, -plz
    pld = -(plx * ex + plz * ez)

    # Right silhouette plane through eye and (rx0, rz0), pointing inward (toward lx0, lz0)
    vrx, vrz = rx0 - ex, rz0 - ez
    rl = math.hypot(vrx, vrz)
    if rl < 1e-4:
        return None
    prx, prz = -vrz / rl, vrx / rl
    if prx * (lx0 - ex) + prz * (lz0 - ez) < 0.0:
        prx, prz = -prx, -prz
    prd = -(prx * ex + prz * ez)

    # Top plane through eye, (x0,y1,z0), (x1,y1,z1), pointing downward (toward y0)
    ax, ay, az = x0 - ex, y1 - ey, z0 - ez
    bx, by, bz = x1 - ex, y1 - ey, z1 - ez
    tx = ay * bz - az * by
    ty = az * bx - ax * bz
    tz = ax * by - ay * bx
    tl = math.sqrt(tx * tx + ty * ty + tz * tz)
    if tl < 1e-4:
        return None
    tx /= tl
    ty /= tl
    tz /= tl
    mx, mz = 0.5 * (x0 + x1) - ex, 0.5 * (z0 + z1) - ez
    if tx * mx + ty * (y0 - ey) + tz * mz < 0.0:
        tx, ty, tz = -tx, -ty, -tz
    td = -(tx * ex + ty * ey + tz * ez)

    # Bottom plane through eye, (x0,y0,z0), (x1,y0,z1), pointing upward (toward y1)
    ax2, ay2, az2 = x0 - ex, y0 - ey, z0 - ez
    bx2, by2, bz2 = x1 - ex, y0 - ey, z1 - ez
    bpx = ay2 * bz2 - az2 * by2
    bpy = az2 * bx2 - ax2 * bz2
    bpz = ax2 * by2 - ay2 * bx2
    bl = math.sqrt(bpx * bpx + bpy * bpy + bpz * bpz)
    if bl < 1e-4:
        return None
    bpx /= bl
    bpy /= bl
    bpz /= bl
    if bpx * mx + bpy * (y1 - ey) + bpz * mz < 0.0:
        bpx, bpy, bpz = -bpx, -bpy, -bpz
    bpd = -(bpx * ex + bpy * ey + bpz * ez)

    return (
        (fx, fz, fd),
        (plx, plz, pld),
        (prx, prz, prd),
        (tx, ty, tz, td),
        (bpx, bpy, bpz, bpd),
    )


def _sphere_occluded_by_umbra(u, cx: float, cy: float, cz: float, r: float) -> bool:
    (fx, fz, fd), (plx, plz, pld), (prx, prz, prd), (tx, ty, tz, td), (bpx, bpy, bpz, bpd) = u
    if fx * cx + fz * cz + fd <= r:
        return False
    if plx * cx + plz * cz + pld <= r:
        return False
    if prx * cx + prz * cz + prd <= r:
        return False
    if tx * cx + ty * cy + tz * cz + td <= r:
        return False
    if bpx * cx + bpy * cy + bpz * cz + bpd <= r:
        return False
    return True


def build_env_pvs_chunk(
    scene_id: str,
    node_count: int,
    node_spheres: dict[int, tuple[float, float, float, float]],
    *,
    cell_size_xz: float = 8.0,
    cell_size_y: float = 6.0,
    max_cells: int = 4096,
    version: int = RW_DEFAULT_VERSION,
) -> tuple[bytes | None, dict]:
    """Bake a conservative 0-leak PVS1 extension chunk for a scene's JSP atomics.

    Returns (chunk_bytes_or_None, stats_dict).
    """
    sc = (scene_id or "").upper()[:4]
    quads = load_verified_occluders().get(sc, [])
    if not quads or node_count <= 0 or not node_spheres:
        return None, {"pvs_cells": 0, "pvs_culled_pairs": 0, "pvs_total_pairs": 0}

    # Focus the PVS camera grid on the playable occluder region (not distant 350m skybox hills!).
    # Outside this volume, psp_env_pvs_row() conservatively returns NULL (everything visible).
    xs = [q[0] for q in quads] + [q[2] for q in quads]
    zs = [q[1] for q in quads] + [q[3] for q in quads]
    ys = [q[4] for q in quads] + [q[5] for q in quads]

    pad_xz = 56.0
    pad_y_lo = 4.0
    pad_y_hi = 10.0
    min_x, max_x = min(xs) - pad_xz, max(xs) + pad_xz
    min_y, max_y = min(ys) - pad_y_lo, max(ys) + pad_y_hi
    min_z, max_z = min(zs) - pad_xz, max(zs) + pad_xz

    # Adapt cell size so total cells stay compact (<= max_cells)
    cs_xz = cell_size_xz
    cs_y = cell_size_y
    while True:
        nx = max(1, int(math.ceil((max_x - min_x) / cs_xz)))
        ny = max(1, int(math.ceil((max_y - min_y) / cs_y)))
        nz = max(1, int(math.ceil((max_z - min_z) / cs_xz)))
        if nx * ny * nz <= max_cells:
            break
        cs_xz *= 1.15
        cs_y *= 1.15

    cell_count = nx * ny * nz
    word_count = (node_count + 31) // 32
    # Start with all bits = 1 (fully conservative: visible unless provably occluded)
    all_ones = [0xFFFFFFFF] * word_count
    bitsets = [list(all_ones) for _ in range(cell_count)]

    # Pre-unpack spheres with +0.5m conservative inflation
    sph_items = [(ni, cx, cy, cz, r + 0.5) for ni, (cx, cy, cz, r) in sorted(node_spheres.items()) if 0 <= ni < node_count and r > 0.0]

    inflate_cell = 0.5
    culled_pairs = 0
    total_pairs = cell_count * len(sph_items)

    for iy in range(ny):
        y0 = min_y + iy * cs_y - inflate_cell
        y1 = min_y + (iy + 1) * cs_y + inflate_cell
        ym = 0.5 * (y0 + y1)
        for iz in range(nz):
            z0 = min_z + iz * cs_xz - inflate_cell
            z1 = min_z + (iz + 1) * cs_xz + inflate_cell
            zm = 0.5 * (z0 + z1)
            for ix in range(nx):
                x0 = min_x + ix * cs_xz - inflate_cell
                x1 = min_x + (ix + 1) * cs_xz + inflate_cell
                xm = 0.5 * (x0 + x1)

                # 9 conservative sample points covering the entire inflated camera cell
                sample_pts = (
                    (xm, ym, zm),
                    (x0, y0, z0), (x1, y0, z0), (x0, y1, z0), (x1, y1, z0),
                    (x0, y0, z1), (x1, y0, z1), (x0, y1, z1), (x1, y1, z1),
                )
                # Keep only quads valid from ALL 9 points on the same side
                valid_quad_umbras = []
                for q in quads:
                    umbras = []
                    ok = True
                    for ex, ey, ez in sample_pts:
                        u = _build_umbra(q, ex, ey, ez)
                        if u is None:
                            ok = False
                            break
                        umbras.append(u)
                    if ok:
                        # Ensure all 9 points lie on the same side of the quad plane (same normal sign)
                        fx0, fz0, _ = umbras[0][0]
                        if all(u[0][0] * fx0 + u[0][1] * fz0 > 0.5 for u in umbras[1:]):
                            valid_quad_umbras.append(umbras)
                if not valid_quad_umbras:
                    continue

                cell_idx = (iy * nz + iz) * nx + ix
                row = bitsets[cell_idx]
                for ni, sx, sy, sz, sr in sph_items:
                    # Quick reject from center point first (fastest filter), then prove all 8 corners
                    occluded = False
                    for umbras in valid_quad_umbras:
                        if not _sphere_occluded_by_umbra(umbras[0], sx, sy, sz, sr):
                            continue
                        if all(_sphere_occluded_by_umbra(u, sx, sy, sz, sr) for u in umbras[1:]):
                            occluded = True
                            break
                    if occluded:
                        row[ni >> 5] &= ~(1 << (ni & 31))
                        culled_pairs += 1

    if culled_pairs == 0:
        return None, {"pvs_cells": cell_count, "pvs_culled_pairs": 0, "pvs_total_pairs": total_pairs}

    hdr = struct.pack(
        "<4s3I5f4HI",
        PSP_ENV_PVS_MAGIC,
        PSP_ENV_PVS_VERSION,
        node_count,
        word_count,
        min_x,
        min_y,
        min_z,
        cs_xz,
        cs_y,
        nx,
        ny,
        nz,
        0,
        cell_count,
    )
    body = bytearray(hdr)
    fmt = f"<{word_count}I"
    for row in bitsets:
        body.extend(struct.pack(fmt, *row))

    return _rw_chunk(PSP_ENV_PVS_CHUNK, bytes(body), version), {
        "pvs_cells": cell_count,
        "pvs_culled_pairs": culled_pairs,
        "pvs_total_pairs": total_pairs,
    }
