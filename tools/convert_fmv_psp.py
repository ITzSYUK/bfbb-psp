#!/usr/bin/env python3
"""Convert video files (PS2 .pss / GC .bik / .mp4) into open PMJ1 (MJPEG+PCM) for PSP sceJpeg."""
from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

PMJ1_MAGIC = 0x314A4D50  # "PMJ1" LE
PMJ1_VERSION = 1
HDR_STRUCT = struct.Struct("<IIHHIIIHHIII")  # 40 bytes
FRAME_STRUCT = struct.Struct("<III")          # 12 bytes

# Default exact A/V sync framing: 44100 / 1472 = 29.959239 fps (0.036% from NTSC 29.97),
# where 1472 = 23 * 64 is an exact multiple of 64 matching PSP sceAudioChReserve().
DEFAULT_FPS_NUM = 44100
DEFAULT_FPS_DEN = 1472

# Canonical zFMVFileTable output names (case matches external/bfbb-zcanann/src/SB/Game/zFMV.cpp).
PS2_FMV_NAME_MAP = {
    "FOP.PSS": "FOP.pmj",
    "TAK.PSS": "Tak.pmj",
    "JN.PSS": "JN.pmj",
    "SB.PSS": "SB.pmj",
    "HILOGO.PSS": "HILogo.pmj",
    "THQLOGO.PSS": "THQLogo.pmj",
    "NICKLOGO.PSS": "NickLogo.pmj",
    "RWLOGO.PSS": "RWLogo.pmj",
    "DEMO1.PSS": "demo1.pmj",
}

# Europe PAL (SLES-51968) uses .PSP MPEG-PS containers and omits FOP & HILOGO.
PS2_PAL_FMV_NAME_MAP = {
    "TAK.PSP": "Tak.pmj",
    "JN.PSP": "JN.pmj",
    "SB.PSP": "SB.pmj",
    "THQLOGO.PSP": "THQLogo.pmj",
    "NICKLOGO.PSP": "NickLogo.pmj",
    "RWLOGO.PSP": "RWLogo.pmj",
    "DEMO1.PSP": "demo1.pmj",
}

PS2_ALL_FMV_NAME_MAP = {**PS2_FMV_NAME_MAP, **PS2_PAL_FMV_NAME_MAP}
PS2_FMV_SUFFIXES = (".pss", ".psp")


def resolve_ps2_fmv_output_name(clean_name: str) -> str:
    """Map an uppercase PS2 ISO /FMV/ filename (.PSS or .PSP) to its canonical .pmj name."""
    upper = clean_name.upper()
    if upper in PS2_ALL_FMV_NAME_MAP:
        return PS2_ALL_FMV_NAME_MAP[upper]
    stem = upper
    for ext in (".PSS", ".PSP"):
        if stem.endswith(ext):
            stem = stem[: -len(ext)]
            break
    return f"{stem}.pmj"

FALLBACK_FFMPEG_PATHS = (
    Path("/mnt/c/Program Files/File Converter/ffmpeg.exe"),
    Path(r"C:\Program Files\File Converter\ffmpeg.exe"),
)


def find_ffmpeg(explicit: Path | None = None) -> str:
    if explicit is not None:
        if not explicit.is_file():
            raise FileNotFoundError(f"ffmpeg not found at {explicit}")
        return str(explicit)
    found = shutil.which("ffmpeg")
    if found:
        return found
    for cand in FALLBACK_FFMPEG_PATHS:
        if cand.is_file():
            return str(cand)
    raise RuntimeError(
        "ffmpeg not found on PATH or known Windows locations; pass --ffmpeg or install ffmpeg"
    )


def _to_ffmpeg_path(ffmpeg_bin: str, p: Path) -> str:
    """Convert POSIX WSL path to Windows path when calling a Windows .exe ffmpeg from WSL."""
    if ffmpeg_bin.lower().endswith(".exe") and os.name != "nt":
        return subprocess.check_output(["wslpath", "-w", str(p)], text=True).strip()
    return str(p)


def deinterleave_ps2_pcm(raw: bytes, channels: int, interleave_bytes: int) -> bytes:
    """Convert PS2 SShd block-interleaved s16le stereo PCM (e.g. 512B L / 512B R) to interleaved L,R."""
    if channels <= 1 or interleave_bytes <= 2:
        return raw
    if channels != 2:
        raise ValueError(f"Unsupported PS2 PCM channel count: {channels}")
    stride = interleave_bytes * 2
    usable = (len(raw) // stride) * stride
    ns = interleave_bytes // 2
    out = bytearray(usable)
    unpack_blk = struct.Struct(f"<{ns}h").unpack_from
    pack_pair = struct.Struct("<2h").pack_into
    dst_off = 0
    for off in range(0, usable, stride):
        left = unpack_blk(raw, off)
        right = unpack_blk(raw, off + interleave_bytes)
        for l_s, r_s in zip(left, right):
            pack_pair(out, dst_off, l_s, r_s)
            dst_off += 4
    return bytes(out)


def demux_ps2_pss_audio(pss_path: Path) -> tuple[bytes, int, int] | None:
    """Extract PS2 SShd/SSbd PCM audio from MPEG-PS private stream 0xBD inside a .PSS file.

    Returns (interleaved_s16le_pcm, sample_rate, channels), or None if no SShd PCM stream exists.
    """
    data = pss_path.read_bytes()
    pos = 0
    first_bd = True
    fmt = 0
    rate = 0
    channels = 0
    interleave = 0
    ssbd_size = 0
    raw_pcm = bytearray()

    n = len(data)
    while pos + 4 <= n:
        if data[pos:pos + 3] != b"\x00\x00\x01":
            nxt = data.find(b"\x00\x00\x01", pos)
            if nxt < 0:
                break
            pos = nxt
        sid = data[pos + 3]
        if sid == 0xBA:
            if pos + 14 > n:
                break
            stuff = data[pos + 13] & 7
            pos += 14 + stuff
        elif sid == 0xB9:  # MPEG program end
            break
        elif sid in (0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xE0) or 0xC0 <= sid <= 0xEF:
            if pos + 6 > n:
                break
            plen = struct.unpack_from(">H", data, pos + 4)[0]
            payload_start = pos + 6
            payload_end = payload_start + plen
            if payload_end > n:
                break
            if sid == 0xBD and plen >= 7:
                hdr_len = data[payload_start + 2]
                sub_start = payload_start + 3 + hdr_len
                if sub_start + 4 <= payload_end:
                    body = data[sub_start + 4:payload_end]
                    if first_bd:
                        first_bd = False
                        if len(body) >= 28 and body[:4] == b"SShd":
                            hsz, fmt, rate, channels, interleave = struct.unpack_from("<IIIII", body, 4)
                            bd_off = 8 + hsz
                            if bd_off + 8 <= len(body) and body[bd_off:bd_off + 4] == b"SSbd":
                                ssbd_size = struct.unpack_from("<I", body, bd_off + 4)[0]
                                raw_pcm.extend(body[bd_off + 8:])
                        else:
                            return None
                    else:
                        raw_pcm.extend(body)
            pos = payload_end
        else:
            pos += 4

    if fmt != 1 or rate <= 0 or channels not in (1, 2) or ssbd_size <= 0:
        return None
    trimmed = bytes(raw_pcm[:ssbd_size])
    interleaved = deinterleave_ps2_pcm(trimmed, channels, interleave)
    return interleaved, rate, channels


def validate_baseline_yuv420_jpeg(jpg: bytes, expected_w: int, expected_h: int) -> None:
    """Ensure JPEG starts with FFD8, ends with FFD9, and uses baseline SOF0 4:2:0 sampling."""
    if len(jpg) < 4 or jpg[:2] != b"\xff\xd8" or jpg[-2:] != b"\xff\xd9":
        raise ValueError("Invalid JPEG SOI/EOI markers")
    i = 2
    n = len(jpg)
    found_sof0 = False
    while i + 3 < n:
        if jpg[i] != 0xFF:
            raise ValueError(f"Malformed JPEG marker stream at offset {i}")
        while i < n and jpg[i] == 0xFF:
            i += 1
        if i >= n:
            break
        marker = jpg[i]
        i += 1
        if marker in (0xD8, 0xD9, 0x01) or 0xD0 <= marker <= 0xD7:
            continue
        if marker == 0xDA:  # Start of Scan
            break
        if i + 2 > n:
            break
        mlen = struct.unpack_from(">H", jpg, i)[0]
        if mlen < 2 or i + mlen > n:
            raise ValueError(f"Bad JPEG marker 0xFF{marker:02X} length {mlen}")
        if marker == 0xC2:
            raise ValueError("Progressive JPEG (SOF2) is unsupported by PSP sceJpeg")
        if marker == 0xC0:
            prec = jpg[i + 2]
            h, w = struct.unpack_from(">HH", jpg, i + 3)
            ncomp = jpg[i + 7]
            if prec != 8 or w != expected_w or h != expected_h or ncomp != 3:
                raise ValueError(f"Unexpected SOF0: {w}x{h} prec={prec} ncomp={ncomp}")
            samp = (jpg[i + 9], jpg[i + 12], jpg[i + 15])
            if samp != (0x22, 0x11, 0x11):
                raise ValueError(f"Expected YUV 4:2:0 sampling (0x22,0x11,0x11), got {samp}")
            found_sof0 = True
        i += mlen
    if not found_sof0:
        raise ValueError("Missing baseline SOF0 marker in JPEG")


def compute_samples_per_frame(audio_rate: int, fps_num: int, fps_den: int) -> int:
    exact = (audio_rate * fps_den) / fps_num
    rounded = int(round(exact))
    if abs(exact - rounded) > 1e-6:
        raise ValueError(
            f"audio_rate={audio_rate} with fps={fps_num}/{fps_den} yields non-integer samples/frame ({exact:.4f}); "
            "use fps_num=44100, fps_den=1472 for zero-drift PSP sceAudio framing"
        )
    if rounded < 64 or rounded > 4096 or (rounded % 64) != 0:
        raise ValueError(
            f"samples/frame={rounded} must be a multiple of 64 in [64..4096] for sceAudioChReserve"
        )
    return rounded


def write_pmj1(
    out_path: Path,
    jpeg_frames: list[bytes],
    pcm_chunks: list[bytes] | None = None,
    *,
    width: int = 480,
    height: int = 272,
    fps_num: int = 30,
    fps_den: int = 1,
    audio_rate: int = 44100,
    audio_channels: int = 2,
) -> dict[str, int]:
    """Pack baseline YUV420p JPEG frames + optional 16-bit LE PCM chunks into PMJ1."""
    if width <= 0 or width > 480 or width % 16 != 0:
        raise ValueError(f"width must be 16..480 and divisible by 16, got {width}")
    if height <= 0 or height > 272 or height % 16 != 0:
        raise ValueError(f"height must be 16..272 and divisible by 16, got {height}")
    if not jpeg_frames:
        raise ValueError("jpeg_frames must be non-empty")

    chunks = pcm_chunks if pcm_chunks is not None else [b""] * len(jpeg_frames)
    if len(chunks) != len(jpeg_frames):
        raise ValueError("pcm_chunks length must match jpeg_frames length")
    if all(len(c) == 0 for c in chunks):
        audio_rate = 0
        audio_channels = 0

    max_jpeg = max(len(f) for f in jpeg_frames)
    max_audio = max(len(c) for c in chunks)
    header = HDR_STRUCT.pack(
        PMJ1_MAGIC,
        PMJ1_VERSION,
        width,
        height,
        fps_num,
        fps_den,
        audio_rate,
        audio_channels,
        0,
        len(jpeg_frames),
        max_jpeg,
        max_audio,
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(header)
        for i, (jpg, pcm) in enumerate(zip(jpeg_frames, chunks)):
            pts_us = int((i * 1_000_000 * fps_den) // fps_num)
            f.write(FRAME_STRUCT.pack(len(jpg), len(pcm), pts_us))
            f.write(jpg)
            if pcm:
                f.write(pcm)
    return {
        "frames": len(jpeg_frames),
        "max_jpeg_bytes": max_jpeg,
        "max_audio_bytes": max_audio,
        "avg_jpeg_bytes": sum(len(x) for x in jpeg_frames) // len(jpeg_frames),
        "total_bytes": out_path.stat().st_size,
    }


def _extract_iso9660_fmvs(
    iso_path: Path,
    out_dir: Path,
    *,
    cancel_check=None,
) -> list[tuple[str, Path]]:
    extracted: list[tuple[str, Path]] = []
    with iso_path.open("rb") as f:
        f.seek(16 * 2048)
        pvd = f.read(2048)
        if pvd[1:6] != b"CD001":
            raise ValueError(f"{iso_path} is not a valid ISO9660 image")
        root = pvd[156:156 + 34]
        rlba, rsize = struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0]
        f.seek(rlba * 2048)
        data = f.read(rsize)
        pos = 0
        fmv_dir = None
        while pos < len(data):
            rl = data[pos]
            if rl == 0:
                pos = ((pos // 2048) + 1) * 2048
                continue
            rec = data[pos:pos + rl]
            pos += rl
            name = rec[33:33 + rec[32]].decode("ascii", errors="replace")
            if name.upper() == "FMV":
                fmv_dir = (struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0])
                break
        if fmv_dir is None:
            raise ValueError(f"No /FMV directory found in {iso_path}")
        f.seek(fmv_dir[0] * 2048)
        d2 = f.read(fmv_dir[1])
        pos = 0
        while pos < len(d2):
            if cancel_check is not None:
                cancel_check()
            rl = d2[pos]
            if rl == 0:
                pos = ((pos // 2048) + 1) * 2048
                continue
            rec = d2[pos:pos + rl]
            pos += rl
            raw_name = rec[33:33 + rec[32]].decode("ascii", errors="replace")
            if raw_name in ("\x00", "\x01"):
                continue
            clean_name = raw_name.split(";")[0].upper()
            lba = struct.unpack_from("<I", rec, 2)[0]
            size = struct.unpack_from("<I", rec, 10)[0]
            dst = out_dir / clean_name
            f.seek(lba * 2048)
            rem = size
            with dst.open("wb") as out_f:
                while rem > 0:
                    if cancel_check is not None:
                        cancel_check()
                    chunk = f.read(min(rem, 1024 * 1024))
                    if not chunk:
                        raise IOError(f"Truncated read from ISO for {clean_name}")
                    out_f.write(chunk)
                    rem -= len(chunk)
            extracted.append((clean_name, dst))
    return extracted


def build_ffmpeg_video_filter(
    src: Path,
    *,
    width: int = 480,
    height: int = 272,
    fps_num: int = DEFAULT_FPS_NUM,
    fps_den: int = DEFAULT_FPS_DEN,
) -> str:
    """Build the ffmpeg video filter chain for PMJ1 conversion.

    PS2 BFBB FMVs always target a 4:3 display, including PAL .PSP assets encoded as
    anamorphic 512x512 with MPEG-2 aspect_ratio_information=1 (SAR 1:1 / DAR 1:1) and
    interlaced BFF streams like PAL DEMO1.PSP. Non-PS2 sources keep their native DAR.
    """
    fps_expr = f"{fps_num}/{fps_den}"
    filters = [
        "bwdif=mode=0:parity=auto:deint=interlaced",
        f"fps={fps_expr}",
    ]
    if src.suffix.lower() in PS2_FMV_SUFFIXES:
        filters.append("setdar=4/3")
    filters.extend([
        rf"scale=w=min({width}\,trunc({height}*dar/2)*2):h=min({height}\,trunc({width}/dar/2)*2):flags=lanczos",
        f"pad={width}:{height}:(ow-iw)/2:(oh-ih)/2:color=black",
        "setsar=1",
        "format=yuvj420p",
    ])
    return ",".join(filters)


def convert_video_with_ffmpeg(
    src: Path,
    dst: Path,
    *,
    width: int = 480,
    height: int = 272,
    fps_num: int = DEFAULT_FPS_NUM,
    fps_den: int = DEFAULT_FPS_DEN,
    quality: int = 6,
    audio_rate: int = 44100,
    huffman: str = "default",
    audio_file: Path | None = None,
    ffmpeg: str | None = None,
) -> dict[str, int]:
    ffmpeg_bin = ffmpeg or find_ffmpeg()
    samples_per_frame = compute_samples_per_frame(audio_rate, fps_num, fps_den)

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        tmp_dir = Path(tmp)
        frame_pat = tmp_dir / "f_%06d.jpg"
        pcm_path = tmp_dir / "audio.pcm"

        vf = build_ffmpeg_video_filter(
            src,
            width=width,
            height=height,
            fps_num=fps_num,
            fps_den=fps_den,
        )
        subprocess.run(
            [
                ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                "-i", _to_ffmpeg_path(ffmpeg_bin, src),
                "-vf", vf,
                "-c:v", "mjpeg",
                "-q:v", str(quality),
                "-huffman", huffman,
                "-pix_fmt", "yuvj420p",
                "-fps_mode", "cfr",
                _to_ffmpeg_path(ffmpeg_bin, frame_pat),
            ],
            check=True,
        )

        # Priority: explicit --audio-file -> PS2 .PSS SShd/SSbd PCM demux -> ffmpeg audio decode.
        has_audio = False
        if audio_file is not None:
            res = subprocess.run(
                [
                    ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                    "-i", _to_ffmpeg_path(ffmpeg_bin, audio_file),
                    "-vn", "-ac", "2", "-ar", str(audio_rate), "-f", "s16le",
                    _to_ffmpeg_path(ffmpeg_bin, pcm_path),
                ],
                capture_output=True,
            )
            has_audio = res.returncode == 0 and pcm_path.is_file() and pcm_path.stat().st_size > 0
        elif src.suffix.lower() in PS2_FMV_SUFFIXES:
            pss_audio = demux_ps2_pss_audio(src)
            if pss_audio is not None:
                raw_interleaved, src_rate, src_ch = pss_audio
                raw_in = tmp_dir / "pss_raw.pcm"
                raw_in.write_bytes(raw_interleaved)
                if src_rate == audio_rate and src_ch == 2:
                    pcm_path.write_bytes(raw_interleaved)
                    has_audio = len(raw_interleaved) > 0
                else:
                    res = subprocess.run(
                        [
                            ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                            "-f", "s16le", "-ar", str(src_rate), "-ac", str(src_ch),
                            "-i", _to_ffmpeg_path(ffmpeg_bin, raw_in),
                            "-ac", "2", "-ar", str(audio_rate), "-f", "s16le",
                            _to_ffmpeg_path(ffmpeg_bin, pcm_path),
                        ],
                        capture_output=True,
                    )
                    has_audio = res.returncode == 0 and pcm_path.is_file() and pcm_path.stat().st_size > 0
        if not has_audio and audio_file is None:
            res = subprocess.run(
                [
                    ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                    "-i", _to_ffmpeg_path(ffmpeg_bin, src),
                    "-vn", "-ac", "2", "-ar", str(audio_rate), "-f", "s16le",
                    _to_ffmpeg_path(ffmpeg_bin, pcm_path),
                ],
                capture_output=True,
            )
            has_audio = res.returncode == 0 and pcm_path.is_file() and pcm_path.stat().st_size > 0

        jpg_files = sorted(tmp_dir.glob("f_*.jpg"))
        jpeg_frames = [p.read_bytes() for p in jpg_files]
        for idx, jpg in enumerate(jpeg_frames):
            try:
                validate_baseline_yuv420_jpeg(jpg, width, height)
            except ValueError as exc:
                raise ValueError(f"{src.name} frame {idx}: {exc}") from exc

        if has_audio:
            raw_pcm = pcm_path.read_bytes()
            chunk_bytes = samples_per_frame * 4  # stereo s16le
            pcm_chunks: list[bytes] = []
            off = 0
            for _ in jpeg_frames:
                chunk = raw_pcm[off:off + chunk_bytes]
                if len(chunk) < chunk_bytes:
                    chunk = chunk + b"\x00" * (chunk_bytes - len(chunk))
                pcm_chunks.append(chunk)
                off += chunk_bytes
            return write_pmj1(
                dst, jpeg_frames, pcm_chunks,
                width=width, height=height,
                fps_num=fps_num, fps_den=fps_den,
                audio_rate=audio_rate, audio_channels=2,
            )
        return write_pmj1(
            dst, jpeg_frames, None,
            width=width, height=height,
            fps_num=fps_num, fps_den=fps_den,
            audio_rate=0, audio_channels=0,
        )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input", nargs="?", type=Path, help="Input video file (.pss, .bik, .mp4, etc.)")
    ap.add_argument("output", nargs="?", type=Path, help="Output .pmj file path")
    ap.add_argument("--from-ps2-iso", type=Path, default=None, help="Extract & convert /FMV/*.PSS from PS2 ISO")
    ap.add_argument("--out-dir", type=Path, default=None, help="Output FMV directory for --from-ps2-iso")
    ap.add_argument("--only", default=None, help="Comma-separated stems to convert from ISO (e.g. NickLogo,THQLogo,RWLogo)")
    ap.add_argument("--audio-file", type=Path, default=None, help="Optional separate audio track")
    ap.add_argument("--ffmpeg", type=Path, default=None, help="Explicit path to ffmpeg binary")
    ap.add_argument("--width", type=int, default=480)
    ap.add_argument("--height", type=int, default=272)
    ap.add_argument("--fps-num", type=int, default=DEFAULT_FPS_NUM)
    ap.add_argument("--fps-den", type=int, default=DEFAULT_FPS_DEN)
    ap.add_argument("--quality", type=int, default=6, help="MJPEG q:v (2=best, 10=smaller)")
    ap.add_argument("--huffman", choices=("default", "optimal"), default="default")
    ap.add_argument("--audio-rate", type=int, choices=(22050, 44100), default=44100)
    args = ap.parse_args()

    ffmpeg_bin = find_ffmpeg(args.ffmpeg)

    if args.from_ps2_iso is not None:
        if args.out_dir is None:
            ap.error("--out-dir is required with --from-ps2-iso")
        wanted = None
        if args.only:
            wanted = {
                s.strip().upper().removesuffix(".PMJ").removesuffix(".PSS").removesuffix(".PSP")
                for s in args.only.split(",")
                if s.strip()
            }
        args.out_dir.mkdir(parents=True, exist_ok=True)
        total_bytes = 0
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            extracted = _extract_iso9660_fmvs(args.from_ps2_iso, Path(tmp))
            for clean_name, pss_path in sorted(extracted):
                stem = clean_name.removesuffix(".PSS").removesuffix(".PSP")
                if wanted is not None and stem not in wanted:
                    continue
                out_name = resolve_ps2_fmv_output_name(clean_name)
                out_path = args.out_dir / out_name
                info = convert_video_with_ffmpeg(
                    pss_path, out_path,
                    width=args.width, height=args.height,
                    fps_num=args.fps_num, fps_den=args.fps_den,
                    quality=args.quality, audio_rate=args.audio_rate,
                    huffman=args.huffman, ffmpeg=ffmpeg_bin,
                )
                total_bytes += info["total_bytes"]
                print(
                    f"{clean_name:12s} -> {out_name:13s} "
                    f"frames={info['frames']:4d} avg_jpg={info['avg_jpeg_bytes']:6d}B "
                    f"max_jpg={info['max_jpeg_bytes']:6d}B size={info['total_bytes']/1024/1024:6.2f} MiB"
                )
        print(f"TOTAL: {total_bytes / 1024 / 1024:.2f} MiB")
        return 0

    if args.input is None or args.output is None:
        ap.error("Provide input and output paths, or use --from-ps2-iso with --out-dir")
    info = convert_video_with_ffmpeg(
        args.input, args.output,
        width=args.width, height=args.height,
        fps_num=args.fps_num, fps_den=args.fps_den,
        quality=args.quality, audio_rate=args.audio_rate,
        huffman=args.huffman, audio_file=args.audio_file,
        ffmpeg=ffmpeg_bin,
    )
    print(f"Wrote {args.output}: {info}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
