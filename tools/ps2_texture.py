"""PS2 RenderWare Sky2 RWTX decoder -> PSP GU swizzled RWTX encoder.

Converts PS2 paletted (PSMT8 / PSMT4) and 32-bit (PSMCT32) textures into compact,
16-byte-aligned, PSP-swizzled (16x8 byte tiles) RW TexDictionary (0x16 -> 0x15 -> 0x01)
assets tagged with platform FourCC b"PSP\\0" (0x00505350).

Format references:
- external/librw/src/ps2/ps2raster.cpp (StreamRasterExt, swizzle, CSM1 CLUT, alpha 0..128)
- src/core/texture_swizzle.c (PSP GU 16-byte x 8-row swizzle layout)
"""

from __future__ import annotations

import math
import struct

try:
    from .hip import FormatError
    from .rw_stream import children, sections, single, unpack
except ImportError:
    from hip import FormatError
    from rw_stream import children, sections, single, unpack

# PSP GU pixel storage modes (matching <pspgu.h>)
GU_PSM_5650 = 0
GU_PSM_5551 = 1
GU_PSM_4444 = 2
GU_PSM_8888 = 3
GU_PSM_T4 = 4
GU_PSM_T8 = 5

PSP_PLATFORM_FOURCC = b"PSP\0"
PSP_TEX_HEADER_SIZE = 112
RW_DEFAULT_VERSION = 0x1400FFFF


def _align16(value: int) -> int:
    return (value + 15) & ~15


def _ps2_swizzle_addr(x: int, y: int, logw: int) -> int:
    x2 = x ^ ((((y >> 1) & 1) ^ ((y >> 2) & 1)) << 2)
    nx = (x2 & 7) | ((x2 >> 1) & ~7)
    ny = (y & 1) | ((y >> 1) & ~1)
    n = ((y >> 1) & 1) | (((x2 >> 3) & 1) << 1)
    return n | (nx << 2) | (ny << (logw - 1 + 2))


def unswizzle_ps2_pal8(raw: bytes, width: int, height: int) -> bytes:
    """Unswizzle PS2 RW Sky2 8-bit indexed image (min transfer block 16x4)."""
    tw = max(width, 16)
    th = max(height, 4)
    if len(raw) < tw * th:
        raise FormatError("Недостаточно байт для PS2 PSMT8 swizzled текстуры")
    logw = tw.bit_length() - 1
    mask = (1 << (logw + 2)) - 1
    out = bytearray(width * height)
    for y in range(0, height, 4):
        block = raw[y * tw : (y + 4) * tw]
        rows = min(4, height - y)
        for dy in range(rows):
            yy = y + dy
            row_base = yy * width
            for x in range(width):
                out[row_base + x] = block[_ps2_swizzle_addr(x, yy, logw) & mask]
    return bytes(out)


def unswizzle_ps2_pal4(raw: bytes, width: int, height: int) -> bytes:
    """Unswizzle PS2 RW Sky2 4-bit indexed image (min transfer block 32x4)."""
    tw = max(width, 32)
    th = max(height, 4)
    needed = (tw * th) // 2
    if len(raw) < needed:
        raise FormatError("Недостаточно байт для PS2 PSMT4 swizzled текстуры")
    logw = tw.bit_length() - 1
    mask = (1 << (logw + 2)) - 1
    out = bytearray((width * height + 1) // 2)
    for y in range(0, height, 4):
        block = raw[(y * tw) // 2 : ((y + 4) * tw) // 2]
        rows = min(4, height - y)
        for dy in range(rows):
            yy = y + dy
            for x in range(width):
                s = _ps2_swizzle_addr(x, yy, logw) & mask
                b = block[s >> 1]
                nib = (b >> 4) if (s & 1) else (b & 0xF)
                dst = yy * width + x
                if dst & 1:
                    out[dst >> 1] |= nib << 4
                else:
                    out[dst >> 1] |= nib
    return bytes(out)


def _scale_ps2_alpha(a: int) -> int:
    # PS2 GS alpha 127 (opaque 255 >> 1) and >=128 both represent fully opaque texels;
    # snapping >=127 to 255 avoids 253 alpha artifacts in palettes and disables spurious GU_BLEND.
    if a >= 127:
        return 255
    scaled = min(255, (a * 255 + 64) // 128)
    return 255 if scaled >= 252 else scaled


def decode_ps2_clut(pal_bytes: bytes, count: int) -> bytes:
    """Un-CSM1 a PS2 CLUT (16 or 256 RGBA8888 entries) and scale alpha 0..128 -> 0..255."""
    if count not in (16, 256) or len(pal_bytes) < count * 4:
        raise FormatError(f"Некорректный размер PS2 CLUT ({count} записей, {len(pal_bytes)} байт)")
    entries = list(struct.unpack_from(f"<{count}I", pal_bytes, 0))
    if count == 256:
        for i in range(256):
            if (i & 0x18) == 0x10:
                j = i ^ 0x18
                entries[i], entries[j] = entries[j], entries[i]
    out = bytearray(count * 4)
    for idx, word in enumerate(entries):
        r = word & 0xFF
        g = (word >> 8) & 0xFF
        b = (word >> 16) & 0xFF
        a = _scale_ps2_alpha((word >> 24) & 0xFF)
        struct.pack_into("<4B", out, idx * 4, r, g, b, a)
    return bytes(out)


def psp_swizzle_bytes(linear: bytes, row_bytes: int, height: int) -> tuple[bytes, bool]:
    """Swizzle linear texture data into PSP GE 16-byte x 8-row tiles.

    Matches src/core/texture_swizzle.c. If row_bytes < 16 or height < 8 or
    row_bytes % 16 != 0 or height % 8 != 0, returns (linear, False).
    """
    if row_bytes < 16 or height < 8 or (row_bytes % 16) != 0 or (height % 8) != 0:
        return linear, False
    expected = row_bytes * height
    if len(linear) != expected:
        raise FormatError(f"Несоответствие размера буфера для PSP swizzle: {len(linear)} != {expected}")
    out = bytearray(expected)
    tile = 0
    for y in range(0, height, 8):
        for x in range(0, row_bytes, 16):
            for row in range(8):
                src = (y + row) * row_bytes + x
                out[tile : tile + 16] = linear[src : src + 16]
                tile += 16
    return bytes(out), True


def psp_unswizzle_bytes(swizzled: bytes, row_bytes: int, height: int) -> bytes:
    """Inverse of psp_swizzle_bytes (for verification/tests)."""
    expected = row_bytes * height
    if row_bytes < 16 or height < 8 or (row_bytes % 16) != 0 or (height % 8) != 0 or len(swizzled) != expected:
        raise FormatError("Некорректные параметры для PSP unswizzle")
    out = bytearray(expected)
    tile = 0
    for y in range(0, height, 8):
        for x in range(0, row_bytes, 16):
            for row in range(8):
                dst = (y + row) * row_bytes + x
                out[dst : dst + 16] = swizzled[tile : tile + 16]
                tile += 16
    return bytes(out)


def _pack_rgba8888_to_5650(rgba: bytes) -> bytes:
    n = len(rgba) // 4
    out = bytearray(n * 2)
    for i in range(n):
        r, g, b = rgba[i * 4], rgba[i * 4 + 1], rgba[i * 4 + 2]
        # PSP GU_PSM_5650 is little-endian BGR565: R in bits 0..4, G in 5..10, B in 11..15
        val = ((r >> 3) & 0x1F) | (((g >> 2) & 0x3F) << 5) | (((b >> 3) & 0x1F) << 11)
        struct.pack_into("<H", out, i * 2, val)
    return bytes(out)


def _pack_rgba8888_to_4444(rgba: bytes) -> bytes:
    n = len(rgba) // 4
    out = bytearray(n * 2)
    for i in range(n):
        r, g, b, a = rgba[i * 4], rgba[i * 4 + 1], rgba[i * 4 + 2], rgba[i * 4 + 3]
        # PSP GU_PSM_4444: R in 0..3, G in 4..7, B in 8..11, A in 12..15
        val = ((r >> 4) & 0xF) | (((g >> 4) & 0xF) << 4) | (((b >> 4) & 0xF) << 8) | (((a >> 4) & 0xF) << 12)
        struct.pack_into("<H", out, i * 2, val)
    return bytes(out)


def _clean_tex_name(raw_name: bytes, fallback_name: str = "") -> str:
    s = raw_name.split(b"\0", 1)[0].decode("ascii", errors="ignore").strip()
    if not s and fallback_name:
        s = fallback_name.strip()
        if s.upper().endswith(".RW3"):
            s = s[:-4]
    return s[:31]


def decode_ps2_rwtx(blob: bytes, fallback_name: str = "") -> dict:
    """Decode a PS2 RenderWare Sky2 RWTX asset (base mip level + palette)."""
    if not blob:
        raise FormatError("Пустой RWTX-ассет")
    txd = single(list(sections(blob)), 0x16)
    parts = children(blob, txd)
    info = single(parts, 0x01)
    tex_count, _device = unpack(blob, "<2H", info.start, info.end)
    if tex_count != 1:
        raise FormatError(f"Ожидалась 1 текстура в RWTX, получено {tex_count}")
    tex = single(parts, 0x15)
    tparts = children(blob, tex)
    if len(tparts) < 4 or tparts[0].kind != 0x01 or tparts[1].kind != 0x02 or tparts[2].kind != 0x02 or tparts[3].kind != 0x01:
        raise FormatError("Неожиданная структура PS2 TextureNative (0x15)")

    fourcc, filter_addressing = unpack(blob, "<2I", tparts[0].start, tparts[0].end)
    if fourcc != 0x00325350:  # b"PS2\0"
        raise FormatError(f"RWTX не является PS2 Sky2 (fourcc={fourcc:#010x})")

    name = _clean_tex_name(blob[tparts[1].start : tparts[1].end], fallback_name)
    mask = _clean_tex_name(blob[tparts[2].start : tparts[2].end], "")

    rparts = children(blob, tparts[3])
    if len(rparts) < 2 or rparts[0].kind != 0x01 or rparts[1].kind != 0x01:
        raise FormatError("Отсутствуют секции StreamRasterExt/данных в PS2 RWTX")
    hdr_s, dat_s = rparts[0], rparts[1]
    if hdr_s.end - hdr_s.start != 0x40:
        raise FormatError(f"Некорректный размер StreamRasterExt: {hdr_s.end - hdr_s.start}")

    (
        width,
        height,
        depth,
        raster_format,
        version,
        tex0,
        _pal_off,
        _tex1low,
        _mip1,
        _mip2,
        pixel_size,
        palette_size,
        _total_size,
        _mipval,
    ) = unpack(blob, "<3IHHQIIQQ4I", hdr_s.start, hdr_s.end)

    if width < 1 or height < 1 or width > 512 or height > 512 or (width & (width - 1)) or (height & (height - 1)):
        raise FormatError(f"Размеры текстуры {width}x{height} не поддерживаются PSP GU")
    if depth not in (4, 8, 32):
        raise FormatError(f"Неподдерживаемая глубина PS2 текстуры: {depth}")
    if version != 2:
        raise FormatError(f"Неподдерживаемая версия PS2 StreamRasterExt: {version}")

    dat = blob[dat_s.start : dat_s.end]
    if len(dat) != pixel_size + palette_size:
        raise FormatError(f"Размер данных PS2 RWTX {len(dat)} != {pixel_size} + {palette_size}")
    if pixel_size < 0x50:
        raise FormatError("Отсутствует 0x50 DMA/GIF заголовок пикселей PS2")

    bitbltbuf = struct.unpack_from("<Q", dat, 0x10)[0]
    dpsm = (bitbltbuf >> 56) & 0x3F
    ps2_swizzled = depth in (4, 8) and dpsm == 0
    px_raw = dat[0x50:pixel_size]

    clut = b""
    if depth == 8:
        if palette_size < 0x50 + 1024:
            raise FormatError("Недостаточно байт для 256-цветной палитры PS2")
        clut = decode_ps2_clut(dat[pixel_size + 0x50 : pixel_size + palette_size], 256)
        linear = unswizzle_ps2_pal8(px_raw, width, height) if ps2_swizzled else px_raw[: width * height]
        if len(linear) != width * height:
            raise FormatError("Неполные данные PSMT8")
        used_indices = set(linear)
        has_alpha = any(clut[i * 4 + 3] < 252 for i in used_indices)
    elif depth == 4:
        if palette_size < 0x50 + 64:
            raise FormatError("Недостаточно байт для 16-цветной палитры PS2")
        clut = decode_ps2_clut(dat[pixel_size + 0x50 : pixel_size + palette_size], 16)
        expected = (width * height + 1) // 2
        linear = unswizzle_ps2_pal4(px_raw, width, height) if ps2_swizzled else px_raw[:expected]
        if len(linear) != expected:
            raise FormatError("Неполные данные PSMT4")
        px_count = width * height
        if px_count == 1:
            used_indices = {linear[0] & 0x0F}
        else:
            used_indices = set()
            for b in linear:
                used_indices.add(b & 0x0F)
                used_indices.add((b >> 4) & 0x0F)
        has_alpha = any(clut[i * 4 + 3] < 252 for i in used_indices)
    else:  # depth == 32
        expected = width * height * 4
        if len(px_raw) < expected:
            raise FormatError("Неполные данные PSMCT32")
        rgba = bytearray(expected)
        has_alpha = False
        for i in range(width * height):
            r, g, b, a = px_raw[i * 4 : i * 4 + 4]
            a_scaled = _scale_ps2_alpha(a)
            if a_scaled < 255:
                has_alpha = True
            rgba[i * 4 : i * 4 + 4] = bytes((r, g, b, a_scaled))
        linear = bytes(rgba)

    return {
        "name": name,
        "mask": mask,
        "width": width,
        "height": height,
        "depth": depth,
        "raster_format": raster_format,
        "filter_addressing": filter_addressing,
        "rw_version": txd.version,
        "clut": clut,
        "linear": linear,
        "has_alpha": has_alpha,
    }


def _rw_chunk(kind: int, payload: bytes, version: int = RW_DEFAULT_VERSION) -> bytes:
    return struct.pack("<3I", kind, len(payload), version) + payload


_WOOD_MIP_NAMES = frozenset(
    (
        "wood top_gl_pier",
        "surface_wood_light_ver2",
        "wood_board_Nails_singleV3",
        "wood_board_with_Nails_single.RW",
    )
)
_MIP_EXCLUDED_PREFIXES = ("ui_", "fx_", "par_", "map_", "pt_", "mnu", "hud")
_MIP_EXCLUDED_SUBSTRINGS = (
    "font", "menu", "sky", "shad", "glow", "flare", "spark",
    "smoke", "bubble", "splash", "icon", "button", "cursor",
    "logo", "title", "copy", "legal", "load", "pause",
    "textbox", "talk", "crosshair", "reticle", "vignette",
    "fade", "lens",
)
_SRGB_TO_LIN = tuple((i / 255.0) ** 2.2 for i in range(256))
_LIN_TO_SRGB_SCALE = 1.0 / 2.2


def _is_pow2(v: int) -> bool:
    return v > 0 and (v & (v - 1)) == 0


def psp_mipmap_excluded_name(name: str) -> bool:
    """Mirror src/port/include/psp_mipmaps.h::psp_mipmap_excluded_name."""
    if not name:
        return False
    if name[:32] in _WOOD_MIP_NAMES:
        return False
    low = name[:32].lower()
    if any(low.startswith(p) for p in _MIP_EXCLUDED_PREFIXES):
        return True
    return any(s in low for s in _MIP_EXCLUDED_SUBSTRINGS)


def psp_t8_mip_chain_bytes(width: int, height: int, mip_count: int) -> int:
    """Mirror src/port/include/psp_mipmaps.h::psp_t8_mip_chain_bytes."""
    if not (_is_pow2(width) and _is_pow2(height)) or not (1 <= mip_count <= 4):
        return 0
    w, h = width, height
    total = 0
    for _ in range(mip_count):
        if w < 16 or h < 8:
            return 0
        total += w * h
        w >>= 1
        h >>= 1
    return total


def psp_t8_mip_plan(width: int, height: int) -> tuple[int, int]:
    """Mirror src/port/include/psp_mipmaps.h::psp_t8_mip_plan -> (mip_count, extra_bytes)."""
    if not (_is_pow2(width) and _is_pow2(height)):
        return 1, 0
    if width < 32 or height < 32 or (width < 64 and height < 64):
        return 1, 0
    if width > 512 or height > 512:
        return 1, 0
    w, h = width, height
    count = 1
    extra = 0
    while count < 3 and (w >> 1) >= 16 and (h >> 1) >= 8:
        w >>= 1
        h >>= 1
        extra += w * h
        count += 1
    if count < 2:
        return 1, 0
    return count, extra


def build_offline_t8_swizzled_mips(
    linear_l0: bytes, width: int, height: int, clut: bytes, mip_count: int
) -> bytes:
    """Generate high-quality gamma-aware swizzled T8 mip levels 1..mip_count-1.

    Uses sRGB->linear 2x2 box averaging from the previous level's floating-point linear RGB
    buffer (preventing compounding quantization error across mip levels) and exact perceptual
    weighted nearest-color matching against opaque CLUT entries.
    """
    if mip_count < 2 or len(clut) < 1024:
        return b""
    opaque_pal: list[tuple[int, int, int, int]] = []
    pal_rgb = [(0, 0, 0)] * 256
    pal_lin = [(0.0, 0.0, 0.0)] * 256
    for i in range(256):
        r, g, b, a = clut[i * 4 : i * 4 + 4]
        pal_rgb[i] = (r, g, b)
        pal_lin[i] = (_SRGB_TO_LIN[r], _SRGB_TO_LIN[g], _SRGB_TO_LIN[b])
        if a >= 252:
            opaque_pal.append((i, r, g, b))
    if not opaque_pal:
        return b""

    # Build linear-light RGB arrays for level 0 (kept in float for clean level 1 -> 2 filtering)
    n0 = width * height
    lin_r = [0.0] * n0
    lin_g = [0.0] * n0
    lin_b = [0.0] * n0
    for idx, p in enumerate(linear_l0):
        lr, lg, lb = pal_lin[p]
        lin_r[idx] = lr
        lin_g[idx] = lg
        lin_b[idx] = lb

    color_cache: dict[tuple[int, int, int], int] = {}

    def nearest_pal(r: int, g: int, b: int) -> int:
        key = (r, g, b)
        hit = color_cache.get(key)
        if hit is not None:
            return hit
        best_idx = opaque_pal[0][0]
        best_err = 1 << 30
        for pi, pr, pg, pb in opaque_pal:
            dr = r - pr
            dg = g - pg
            db = b - pb
            # Perceptual RGB weighting (2:4:3) avoids muddy green shifts on grass/sand/wood
            err = 2 * dr * dr + 4 * dg * dg + 3 * db * db
            if err < best_err:
                best_err = err
                best_idx = pi
                if err == 0:
                    break
        color_cache[key] = best_idx
        return best_idx

    out_chunks = bytearray()
    cur_w, cur_h = width, height
    cur_idx = linear_l0
    for _lvl in range(1, mip_count):
        dst_w = cur_w >> 1
        dst_h = cur_h >> 1
        if dst_w < 16 or dst_h < 8:
            break
        dst_n = dst_w * dst_h
        nxt_r = [0.0] * dst_n
        nxt_g = [0.0] * dst_n
        nxt_b = [0.0] * dst_n
        dst_linear = bytearray(dst_n)
        for y in range(dst_h):
            sy0 = (y << 1) * cur_w
            sy1 = sy0 + cur_w
            dy = y * dst_w
            for x in range(dst_w):
                sx = x << 1
                o0 = sy0 + sx
                o1 = o0 + 1
                o2 = sy1 + sx
                o3 = o2 + 1
                di = dy + x
                mr = 0.25 * (lin_r[o0] + lin_r[o1] + lin_r[o2] + lin_r[o3])
                mg = 0.25 * (lin_g[o0] + lin_g[o1] + lin_g[o2] + lin_g[o3])
                mb = 0.25 * (lin_b[o0] + lin_b[o1] + lin_b[o2] + lin_b[o3])
                nxt_r[di] = mr
                nxt_g[di] = mg
                nxt_b[di] = mb
                p0 = cur_idx[o0]
                if p0 == cur_idx[o1] == cur_idx[o2] == cur_idx[o3] and clut[p0 * 4 + 3] >= 252:
                    dst_linear[di] = p0
                else:
                    sr = min(255, max(0, int((mr ** _LIN_TO_SRGB_SCALE) * 255.0 + 0.5)))
                    sg = min(255, max(0, int((mg ** _LIN_TO_SRGB_SCALE) * 255.0 + 0.5)))
                    sb = min(255, max(0, int((mb ** _LIN_TO_SRGB_SCALE) * 255.0 + 0.5)))
                    dst_linear[di] = nearest_pal(sr, sg, sb)
        swiz, ok = psp_swizzle_bytes(bytes(dst_linear), dst_w, dst_h)
        if not ok:
            break
        out_chunks.extend(swiz)
        cur_w, cur_h = dst_w, dst_h
        lin_r, lin_g, lin_b = nxt_r, nxt_g, nxt_b
        cur_idx = bytes(dst_linear)
    return bytes(out_chunks)


def psp_t4_mip_chain_bytes(width: int, height: int, mip_count: int) -> int:
    """Mirror src/port/include/psp_mipmaps.h::psp_t4_mip_chain_bytes (32x8 px = 16x8 B swizzle tile)."""
    if not (_is_pow2(width) and _is_pow2(height)) or not (1 <= mip_count <= 4):
        return 0
    w, h = width, height
    total = 0
    for _ in range(mip_count):
        if w < 32 or h < 8:
            return 0
        total += (w * h) >> 1
        w >>= 1
        h >>= 1
    return total


def psp_t4_mip_plan(width: int, height: int) -> tuple[int, int]:
    """Plan offline swizzled T4 mipmaps (requires w>=64, h>=16 so level 1 stays >= 32x8 px)."""
    if not (_is_pow2(width) and _is_pow2(height)):
        return 1, 0
    if width < 64 or height < 16 or width > 512 or height > 512:
        return 1, 0
    w, h = width, height
    count = 1
    extra = 0
    while count < 3 and (w >> 1) >= 32 and (h >> 1) >= 8:
        w >>= 1
        h >>= 1
        extra += (w * h) >> 1
        count += 1
    if count < 2:
        return 1, 0
    return count, extra


def _pack_nibbles_linear(indices: bytes) -> bytes:
    """Pack linear 4-bit pixel indices (low nibble = even pixel, high nibble = odd pixel)."""
    n = len(indices)
    out = bytearray((n + 1) // 2)
    for i in range(0, n - 1, 2):
        out[i >> 1] = (indices[i] & 0x0F) | ((indices[i + 1] & 0x0F) << 4)
    if n & 1:
        out[n >> 1] = indices[n - 1] & 0x0F
    return bytes(out)


def compact_t8_to_t4(
    linear_l0: bytes, clut: bytes, max_rmse: float = 7.0
) -> tuple[bytes, bytes, bytes, float] | None:
    """Deterministically quantize an opaque T8 texture to 16-color T4 if RGB RMSE <= max_rmse.

    Returns (t4_linear_bytes, t4_clut_64b, t4_unpacked_indices, rmse) or None if rejected.
    Uses weighted perceptual median-cut + 5 Lloyd k-means iterations on the <=256 palette histogram.
    """
    if len(clut) < 1024 or not linear_l0:
        return None
    counts = [0] * 256
    for b in linear_l0:
        counts[b] += 1
    used: list[list[int]] = []
    for i, c in enumerate(counts):
        if c > 0:
            r, g, b, a = clut[i * 4 : i * 4 + 4]
            if a < 252:
                return None  # Keep alpha textures lossless
            used.append([r, g, b, c, i])
    if not used:
        return None

    if len(used) <= 16:
        # 100% lossless T8 -> T4 compaction!
        pal_rgb = [(u[0], u[1], u[2]) for u in used]
        lut = [0] * 256
        for new_i, u in enumerate(used):
            lut[u[4]] = new_i
        rmse = 0.0
    else:
        boxes: list[list[list[int]]] = [used]
        while len(boxes) < 16:
            best_bi = -1
            best_score = -1.0
            best_axis = 0
            for bi, box in enumerate(boxes):
                if len(box) <= 1:
                    continue
                wsum = sum(x[3] for x in box)
                wsqrt = math.sqrt(wsum)
                best_a = 0
                best_s = -1.0
                for ax, pw in ((0, 2.0), (1, 4.0), (2, 3.0)):
                    mn = min(x[ax] for x in box)
                    mx = max(x[ax] for x in box)
                    sc = pw * (mx - mn) * (mx - mn) * wsqrt
                    if sc > best_s:
                        best_s = sc
                        best_a = ax
                if best_s > best_score:
                    best_score = best_s
                    best_bi = bi
                    best_axis = best_a
            if best_bi < 0 or best_score <= 0.0:
                break
            box = sorted(boxes.pop(best_bi), key=lambda x: (x[best_axis], x[4]))
            half = sum(x[3] for x in box) * 0.5
            acc = 0
            split = 1
            for k, x in enumerate(box):
                acc += x[3]
                if acc >= half and k > 0:
                    split = k
                    break
            if split >= len(box):
                split = len(box) - 1
            boxes.append(box[:split])
            boxes.append(box[split:])

        cents: list[list[float]] = []
        for box in boxes:
            ws = float(sum(x[3] for x in box))
            cents.append([
                sum(x[0] * x[3] for x in box) / ws,
                sum(x[1] * x[3] for x in box) / ws,
                sum(x[2] * x[3] for x in box) / ws,
            ])

        assign = [0] * len(used)
        for _ in range(5):
            changed = False
            for ui, (r, g, b, _c, _idx) in enumerate(used):
                best_k = 0
                best_d = 1e30
                for k, (cr, cg, cb) in enumerate(cents):
                    dr = r - cr
                    dg = g - cg
                    db = b - cb
                    d = 2.0 * dr * dr + 4.0 * dg * dg + 3.0 * db * db
                    if d < best_d:
                        best_d = d
                        best_k = k
                if assign[ui] != best_k:
                    assign[ui] = best_k
                    changed = True
            if not changed:
                break
            acc_r = [0.0] * len(cents)
            acc_g = [0.0] * len(cents)
            acc_b = [0.0] * len(cents)
            acc_w = [0.0] * len(cents)
            for ui, (r, g, b, c, _idx) in enumerate(used):
                k = assign[ui]
                acc_r[k] += r * c
                acc_g[k] += g * c
                acc_b[k] += b * c
                acc_w[k] += c
            for k in range(len(cents)):
                if acc_w[k] > 0.0:
                    cents[k] = [acc_r[k] / acc_w[k], acc_g[k] / acc_w[k], acc_b[k] / acc_w[k]]

        pal_rgb = [
            (
                min(255, max(0, int(cr + 0.5))),
                min(255, max(0, int(cg + 0.5))),
                min(255, max(0, int(cb + 0.5))),
            )
            for cr, cg, cb in cents
        ]
        lut = [0] * 256
        sse = 0.0
        for r, g, b, c, orig_idx in used:
            best_k = 0
            best_pd = 1 << 30
            best_mse = 0.0
            for k, (cr, cg, cb) in enumerate(pal_rgb):
                dr = r - cr
                dg = g - cg
                db = b - cb
                pd = 2 * dr * dr + 4 * dg * dg + 3 * db * db
                if pd < best_pd:
                    best_pd = pd
                    best_k = k
                    best_mse = (dr * dr + dg * dg + db * db) / 3.0
            lut[orig_idx] = best_k
            sse += best_mse * c
        rmse = math.sqrt(sse / len(linear_l0))
        if rmse > max_rmse:
            return None

    t4_clut = bytearray(64)
    for k in range(16):
        r, g, b = pal_rgb[k] if k < len(pal_rgb) else (0, 0, 0)
        struct.pack_into("<4B", t4_clut, k * 4, r, g, b, 255)
    lut_b = bytes(lut)
    unpacked_idx = linear_l0.translate(lut_b)
    t4_linear = _pack_nibbles_linear(unpacked_idx)
    return t4_linear, bytes(t4_clut), unpacked_idx, rmse


def build_offline_t4_swizzled_mips(
    unpacked_l0: bytes, width: int, height: int, clut_64: bytes, mip_count: int
) -> bytes:
    """Generate gamma-aware swizzled T4 mip levels 1..mip_count-1 (32x8 px min swizzle tile)."""
    if mip_count < 2 or len(clut_64) < 64:
        return b""
    opaque_pal: list[tuple[int, int, int, int]] = []
    pal_lin = [(0.0, 0.0, 0.0)] * 16
    for i in range(16):
        r, g, b, a = clut_64[i * 4 : i * 4 + 4]
        pal_lin[i] = (_SRGB_TO_LIN[r], _SRGB_TO_LIN[g], _SRGB_TO_LIN[b])
        if a >= 252:
            opaque_pal.append((i, r, g, b))
    if not opaque_pal:
        return b""

    n0 = width * height
    lin_r = [0.0] * n0
    lin_g = [0.0] * n0
    lin_b = [0.0] * n0
    for idx, p in enumerate(unpacked_l0):
        lr, lg, lb = pal_lin[p & 15]
        lin_r[idx] = lr
        lin_g[idx] = lg
        lin_b[idx] = lb

    color_cache: dict[tuple[int, int, int], int] = {}

    def nearest_pal(r: int, g: int, b: int) -> int:
        key = (r, g, b)
        hit = color_cache.get(key)
        if hit is not None:
            return hit
        best_idx = opaque_pal[0][0]
        best_err = 1 << 30
        for pi, pr, pg, pb in opaque_pal:
            dr = r - pr
            dg = g - pg
            db = b - pb
            err = 2 * dr * dr + 4 * dg * dg + 3 * db * db
            if err < best_err:
                best_err = err
                best_idx = pi
                if err == 0:
                    break
        color_cache[key] = best_idx
        return best_idx

    out_chunks = bytearray()
    cur_w, cur_h = width, height
    cur_idx = unpacked_l0
    for _lvl in range(1, mip_count):
        dst_w = cur_w >> 1
        dst_h = cur_h >> 1
        if dst_w < 32 or dst_h < 8:
            break
        dst_n = dst_w * dst_h
        nxt_r = [0.0] * dst_n
        nxt_g = [0.0] * dst_n
        nxt_b = [0.0] * dst_n
        dst_unpacked = bytearray(dst_n)
        for y in range(dst_h):
            sy0 = (y << 1) * cur_w
            sy1 = sy0 + cur_w
            dy = y * dst_w
            for x in range(dst_w):
                sx = x << 1
                o0 = sy0 + sx
                o1 = o0 + 1
                o2 = sy1 + sx
                o3 = o2 + 1
                di = dy + x
                mr = 0.25 * (lin_r[o0] + lin_r[o1] + lin_r[o2] + lin_r[o3])
                mg = 0.25 * (lin_g[o0] + lin_g[o1] + lin_g[o2] + lin_g[o3])
                mb = 0.25 * (lin_b[o0] + lin_b[o1] + lin_b[o2] + lin_b[o3])
                nxt_r[di] = mr
                nxt_g[di] = mg
                nxt_b[di] = mb
                p0 = cur_idx[o0] & 15
                if p0 == (cur_idx[o1] & 15) == (cur_idx[o2] & 15) == (cur_idx[o3] & 15) and clut_64[p0 * 4 + 3] >= 252:
                    dst_unpacked[di] = p0
                else:
                    sr = min(255, max(0, int((mr ** _LIN_TO_SRGB_SCALE) * 255.0 + 0.5)))
                    sg = min(255, max(0, int((mg ** _LIN_TO_SRGB_SCALE) * 255.0 + 0.5)))
                    sb = min(255, max(0, int((mb ** _LIN_TO_SRGB_SCALE) * 255.0 + 0.5)))
                    dst_unpacked[di] = nearest_pal(sr, sg, sb)
        dst_linear = _pack_nibbles_linear(bytes(dst_unpacked))
        swiz, ok = psp_swizzle_bytes(dst_linear, dst_w >> 1, dst_h)
        if not ok:
            break
        out_chunks.extend(swiz)
        cur_w, cur_h = dst_w, dst_h
        lin_r, lin_g, lin_b = nxt_r, nxt_g, nxt_b
        cur_idx = bytes(dst_unpacked)
    return bytes(out_chunks)


def encode_psp_rwtx(
    decoded: dict,
    rgba32_mode: str = "compact",
    *,
    offline_mips: bool = False,
    compact_t4: bool = False,
    t4_max_rmse: float = 7.0,
) -> bytes:
    """Encode a decoded texture into a PSP-swizzled RW TexDictionary (0x16 -> 0x15 -> 0x01).

    rgba32_mode:
      - 'compact' (default): 32-bit opaque -> GU_PSM_5650, 32-bit alpha -> GU_PSM_4444
        (falls back to GU_PSM_8888 if smooth alpha gradient > 8 distinct alpha levels).
      - '8888': keep 32-bit textures as GU_PSM_8888.
    When compact_t4=True, opaque world T8 textures whose 16-color perceptual quantization
    meets RGB RMSE <= t4_max_rmse are compacted to GU_PSM_T4 (2x less VRAM, 16x smaller CLUT).
    """
    w = decoded["width"]
    h = decoded["height"]
    depth = decoded["depth"]
    clut = decoded["clut"]
    linear = decoded["linear"]
    t4_unpacked: bytes | None = None

    if depth == 4:
        gu_psm = GU_PSM_T4
        row_bytes = (w + 1) // 2
        clut_count = 16
        pixels_linear = linear
        if offline_mips and not decoded["has_alpha"] and not psp_mipmap_excluded_name(decoded["name"]):
            # Unpack 4-bit nibbles for optional offline T4 mipmaps
            unp = bytearray(w * h)
            for i in range(w * h):
                b = linear[i >> 1]
                unp[i] = (b >> 4) if (i & 1) else (b & 0x0F)
            t4_unpacked = bytes(unp)
    elif depth == 8:
        compacted = None
        if (
            compact_t4
            and not decoded["has_alpha"]
            and w >= 32
            and h >= 8
            and (w % 32) == 0
            and (h % 8) == 0
            and not psp_mipmap_excluded_name(decoded["name"])
        ):
            compacted = compact_t8_to_t4(linear, clut, max_rmse=t4_max_rmse)
        if compacted is not None:
            gu_psm = GU_PSM_T4
            row_bytes = w >> 1
            clut_count = 16
            pixels_linear, clut, t4_unpacked, _rmse = compacted
        else:
            gu_psm = GU_PSM_T8
            row_bytes = w
            clut_count = 256
            pixels_linear = linear
    elif depth == 32:
        clut_count = 0
        clut = b""
        if rgba32_mode == "8888":
            gu_psm = GU_PSM_8888
            row_bytes = w * 4
            pixels_linear = linear
        elif not decoded["has_alpha"]:
            gu_psm = GU_PSM_5650
            row_bytes = w * 2
            pixels_linear = _pack_rgba8888_to_5650(linear)
        else:
            alphas = {linear[i * 4 + 3] for i in range(w * h)}
            if len(alphas) > 16:
                gu_psm = GU_PSM_8888
                row_bytes = w * 4
                pixels_linear = linear
            else:
                gu_psm = GU_PSM_4444
                row_bytes = w * 2
                pixels_linear = _pack_rgba8888_to_4444(linear)
    else:
        raise FormatError(f"Неподдерживаемая глубина: {depth}")

    pixel_bytes, is_swizzled = psp_swizzle_bytes(pixels_linear, row_bytes, h)
    mip_count = 1
    if (
        offline_mips
        and is_swizzled
        and not decoded["has_alpha"]
        and not psp_mipmap_excluded_name(decoded["name"])
    ):
        if gu_psm == GU_PSM_T8 and clut_count == 256:
            planned_mips, extra_bytes = psp_t8_mip_plan(w, h)
            if planned_mips >= 2 and extra_bytes > 0:
                mip_tail = build_offline_t8_swizzled_mips(pixels_linear, w, h, clut, planned_mips)
                if len(mip_tail) == extra_bytes:
                    pixel_bytes = pixel_bytes + mip_tail
                    mip_count = planned_mips
        elif gu_psm == GU_PSM_T4 and clut_count == 16 and t4_unpacked is not None:
            planned_mips, extra_bytes = psp_t4_mip_plan(w, h)
            if planned_mips >= 2 and extra_bytes > 0:
                mip_tail = build_offline_t4_swizzled_mips(t4_unpacked, w, h, clut, planned_mips)
                if len(mip_tail) == extra_bytes:
                    pixel_bytes = pixel_bytes + mip_tail
                    mip_count = planned_mips

    clut_offset = _align16(PSP_TEX_HEADER_SIZE)
    pixel_offset = _align16(clut_offset + len(clut))
    total_struct = pixel_offset + len(pixel_bytes)

    name_b = decoded["name"].encode("ascii", errors="ignore")[:31].ljust(32, b"\0")
    mask_b = decoded["mask"].encode("ascii", errors="ignore")[:31].ljust(32, b"\0")

    body = bytearray(total_struct)
    struct.pack_into(
        "<4sI32s32s8I",
        body,
        0,
        PSP_PLATFORM_FOURCC,
        decoded["filter_addressing"],
        name_b,
        mask_b,
        w,
        h,
        gu_psm,
        1 if is_swizzled else 0,
        mip_count,
        clut_count,
        clut_offset,
        pixel_offset,
    )
    if clut:
        body[clut_offset : clut_offset + len(clut)] = clut
    body[pixel_offset : pixel_offset + len(pixel_bytes)] = pixel_bytes

    ver = decoded.get("rw_version", RW_DEFAULT_VERSION)
    tex_native = _rw_chunk(0x15, _rw_chunk(0x01, bytes(body), ver) + _rw_chunk(0x03, b"", ver), ver)
    txd_struct = _rw_chunk(0x01, struct.pack("<2H", 1, 0x5053), ver)
    return _rw_chunk(0x16, txd_struct + tex_native + _rw_chunk(0x03, b"", ver), ver)


def convert_ps2_rwtx_to_psp(
    blob: bytes,
    fallback_name: str = "",
    rgba32_mode: str = "compact",
    *,
    offline_mips: bool = False,
    compact_t4: bool = False,
    t4_max_rmse: float = 7.0,
) -> tuple[bytes, dict]:
    """Convert raw PS2 RWTX payload bytes -> PSP RWTX payload bytes + metadata summary."""
    if not blob:
        return b"", {"empty": True, "gu_psm": -1, "width": 0, "height": 0, "swizzled": False, "mip_count": 0}
    decoded = decode_ps2_rwtx(blob, fallback_name=fallback_name)
    out = encode_psp_rwtx(
        decoded,
        rgba32_mode=rgba32_mode,
        offline_mips=offline_mips,
        compact_t4=compact_t4,
        t4_max_rmse=t4_max_rmse,
    )
    meta = inspect_psp_rwtx(out)
    return out, meta


def inspect_psp_rwtx(blob: bytes) -> dict:
    """Validate and inspect a converted PSP RWTX asset."""
    txd = single(list(sections(blob)), 0x16)
    parts = children(blob, txd)
    tex = single(parts, 0x15)
    st = single(children(blob, tex), 0x01)
    if st.end - st.start < PSP_TEX_HEADER_SIZE:
        raise FormatError("Слишком короткий заголовок PSP RWTX")
    (
        platform,
        filter_addressing,
        name_raw,
        mask_raw,
        width,
        height,
        gu_psm,
        swizzled,
        mip_count,
        clut_count,
        clut_offset,
        pixel_offset,
    ) = struct.unpack_from("<4sI32s32s8I", blob, st.start)
    if platform != PSP_PLATFORM_FOURCC:
        raise FormatError(f"Неверная сигнатура PSP RWTX: {platform!r}")
    if clut_offset % 16 != 0 or pixel_offset % 16 != 0:
        raise FormatError("Смещения PSP RWTX не выровнены по 16 байт")
    row_bytes = {
        GU_PSM_T4: (width + 1) // 2,
        GU_PSM_T8: width,
        GU_PSM_5650: width * 2,
        GU_PSM_5551: width * 2,
        GU_PSM_4444: width * 2,
        GU_PSM_8888: width * 4,
    }.get(gu_psm)
    if row_bytes is None:
        raise FormatError(f"Неизвестный GU_PSM={gu_psm}")
    if gu_psm == GU_PSM_T8 and swizzled and mip_count >= 2:
        pixel_size = psp_t8_mip_chain_bytes(width, height, mip_count)
        if pixel_size == 0:
            raise FormatError(f"Некорректная цепочка мипмапов PSP RWTX T8 ({width}x{height}, mips={mip_count})")
    elif gu_psm == GU_PSM_T4 and swizzled and mip_count >= 2:
        pixel_size = psp_t4_mip_chain_bytes(width, height, mip_count)
        if pixel_size == 0:
            raise FormatError(f"Некорректная цепочка мипмапов PSP RWTX T4 ({width}x{height}, mips={mip_count})")
    else:
        pixel_size = row_bytes * height
    clut_size = clut_count * 4
    if clut_offset + clut_size > pixel_offset or pixel_offset + pixel_size > (st.end - st.start):
        raise FormatError("Данные PSP RWTX выходят за пределы секции")
    return {
        "name": name_raw.split(b"\0", 1)[0].decode("ascii", errors="strict"),
        "mask": mask_raw.split(b"\0", 1)[0].decode("ascii", errors="strict"),
        "width": width,
        "height": height,
        "gu_psm": gu_psm,
        "swizzled": bool(swizzled),
        "mip_count": mip_count,
        "clut_count": clut_count,
        "clut_offset": clut_offset,
        "pixel_offset": pixel_offset,
        "pixel_bytes": pixel_size,
        "filter_addressing": filter_addressing,
    }


def psp_rwtx_is_opaque(blob: bytes, meta: dict | None = None) -> bool:
    """Return True if a converted PSP RWTX has zero transparent used pixels (matching rw_stream.cpp)."""
    if not blob:
        return False
    if meta is None:
        meta = inspect_psp_rwtx(blob)
    psm = meta["gu_psm"]
    if psm == GU_PSM_5650:
        return True
    if psm not in (GU_PSM_T4, GU_PSM_T8) or meta["clut_count"] <= 0:
        return False
    txd = single(list(sections(blob)), 0x16)
    tex = single(children(blob, txd), 0x15)
    st = single(children(blob, tex), 0x01)
    coff = st.start + meta["clut_offset"]
    poff = st.start + meta["pixel_offset"]
    ccnt = meta["clut_count"]
    px_count = meta["width"] * meta["height"]
    if psm == GU_PSM_T8:
        l0 = blob[poff : poff + px_count]
        used = set(l0)
    else:
        l0_bytes = (px_count + 1) // 2
        l0 = blob[poff : poff + l0_bytes]
        if px_count == 1:
            used = {l0[0] & 0x0F}
        else:
            used = set()
            for b in l0:
                used.add(b & 0x0F)
                used.add((b >> 4) & 0x0F)
    return all(blob[coff + i * 4 + 3] >= 252 for i in used if i < ccnt)


def psp_rwtx_alpha_stats(blob: bytes, meta: dict | None = None) -> tuple[bool, float]:
    """Return (is_opaque, translucent_pixel_ratio) for a converted PSP RWTX L0 image.

    translucent_pixel_ratio is the fraction of L0 pixels whose CLUT alpha is in 1..251
    (excluding fully transparent 0 and fully opaque >=252 cutout pixels).
    """
    if not blob:
        return False, 1.0
    if meta is None:
        meta = inspect_psp_rwtx(blob)
    psm = meta["gu_psm"]
    if psm == GU_PSM_5650:
        return True, 0.0
    if psm not in (GU_PSM_T4, GU_PSM_T8) or meta["clut_count"] <= 0:
        return False, 1.0
    txd = single(list(sections(blob)), 0x16)
    tex = single(children(blob, txd), 0x15)
    st = single(children(blob, tex), 0x01)
    coff = st.start + meta["clut_offset"]
    poff = st.start + meta["pixel_offset"]
    ccnt = meta["clut_count"]
    px_count = meta["width"] * meta["height"]
    if px_count <= 0:
        return False, 1.0
    alphas = [blob[coff + i * 4 + 3] for i in range(ccnt)]
    mid = 0
    zero = 0
    if psm == GU_PSM_T8:
        l0 = blob[poff : poff + px_count]
        for idx in l0:
            a = alphas[idx] if idx < ccnt else 0
            if a == 0:
                zero += 1
            elif a < 252:
                mid += 1
    else:
        l0_bytes = (px_count + 1) // 2
        l0 = blob[poff : poff + l0_bytes]
        rem = px_count
        for b in l0:
            i0 = b & 0x0F
            a0 = alphas[i0] if i0 < ccnt else 0
            if a0 == 0:
                zero += 1
            elif a0 < 252:
                mid += 1
            rem -= 1
            if rem <= 0:
                break
            i1 = (b >> 4) & 0x0F
            a1 = alphas[i1] if i1 < ccnt else 0
            if a1 == 0:
                zero += 1
            elif a1 < 252:
                mid += 1
            rem -= 1
            if rem <= 0:
                break
    return (zero == 0 and mid == 0), (mid / float(px_count))


def psp_rwtx_is_cutout_safe(
    blob: bytes, meta: dict | None = None, max_translucent_ratio: float = 0.08
) -> bool:
    """Return True if RWTX is opaque or a clean alpha-cutout safe for opaque-bucket batching."""
    is_op, mid_ratio = psp_rwtx_alpha_stats(blob, meta)
    return is_op or (mid_ratio <= max_translucent_ratio)

