"""Verify PMJ1 FMV container parser, path resolver, skip logic, RGB565 blit, and Python packer."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from tools import convert_fmv_psp

ROOT = Path(__file__).resolve().parents[1]


class FmvPlayerTests(unittest.TestCase):
    def test_ps2_pcm_deinterleave_and_framing(self):
        import struct
        # 2 stereo blocks of 4 samples (8 bytes) each: L0=[1,2,3,4], R0=[10,20,30,40]
        blk0_l = struct.pack("<4h", 1, 2, 3, 4)
        blk0_r = struct.pack("<4h", 10, 20, 30, 40)
        out = convert_fmv_psp.deinterleave_ps2_pcm(blk0_l + blk0_r, channels=2, interleave_bytes=8)
        self.assertEqual(struct.unpack("<8h", out), (1, 10, 2, 20, 3, 30, 4, 40))

        # Exact zero-drift framing for PSP sceAudioChReserve
        self.assertEqual(convert_fmv_psp.compute_samples_per_frame(44100, 44100, 1472), 1472)
        with self.assertRaises(ValueError):
            convert_fmv_psp.compute_samples_per_frame(44100, 30, 1)

        # Minimal baseline SOF0 4:2:0 JPEG marker validation
        sof0 = b"\xff\xc0\x00\x11\x08\x01\x10\x01\xe0\x03\x01\x22\x00\x02\x11\x01\x03\x11\x01"
        valid_jpg = b"\xff\xd8" + sof0 + b"\xff\xda\x00\x02\xff\xd9"
        convert_fmv_psp.validate_baseline_yuv420_jpeg(valid_jpg, 480, 272)
        with self.assertRaises(ValueError):
            convert_fmv_psp.validate_baseline_yuv420_jpeg(valid_jpg.replace(b"\xff\xc0", b"\xff\xc2"), 480, 272)
        with self.assertRaises(ValueError):
            convert_fmv_psp.validate_baseline_yuv420_jpeg(valid_jpg.replace(b"\x22\x00", b"\x21\x00"), 480, 272)

    def test_ps2_pal_psp_fmv_name_mapping_and_suffixes(self):
        self.assertIn(".pss", convert_fmv_psp.PS2_FMV_SUFFIXES)
        self.assertIn(".psp", convert_fmv_psp.PS2_FMV_SUFFIXES)
        self.assertEqual(convert_fmv_psp.resolve_ps2_fmv_output_name("DEMO1.PSS"), "demo1.pmj")
        self.assertEqual(convert_fmv_psp.resolve_ps2_fmv_output_name("DEMO1.PSP"), "demo1.pmj")
        self.assertEqual(convert_fmv_psp.resolve_ps2_fmv_output_name("RWLOGO.PSP"), "RWLogo.pmj")
        self.assertEqual(convert_fmv_psp.resolve_ps2_fmv_output_name("THQLOGO.PSP"), "THQLogo.pmj")
        self.assertEqual(convert_fmv_psp.resolve_ps2_fmv_output_name("CUSTOM.PSP"), "CUSTOM.pmj")
        self.assertEqual(len(convert_fmv_psp.PS2_PAL_FMV_NAME_MAP), 7)

    def test_ps2_video_filter_enforces_4_3_dar_and_deinterlace(self):
        vf_pal = convert_fmv_psp.build_ffmpeg_video_filter(Path("NICKLOGO.PSP"))
        vf_usa = convert_fmv_psp.build_ffmpeg_video_filter(Path("HILOGO.PSS"))
        vf_mp4 = convert_fmv_psp.build_ffmpeg_video_filter(Path("intro.mp4"))

        self.assertIn("bwdif=mode=0:parity=auto:deint=interlaced,", vf_pal)
        self.assertIn(",setdar=4/3,", vf_pal)
        self.assertIn(",setdar=4/3,", vf_usa)
        self.assertNotIn("setdar=4/3", vf_mp4)
        self.assertIn("pad=480:272:(ow-iw)/2:(oh-ih)/2:color=black", vf_pal)

        try:
            ffmpeg_bin = convert_fmv_psp.find_ffmpeg()
        except RuntimeError:
            return

        def active_bbox_of_first_frame(pmj_path: Path) -> tuple[int, int, int, int]:
            data = pmj_path.read_bytes()
            hdr_sz = convert_fmv_psp.HDR_STRUCT.size
            frm_sz = convert_fmv_psp.FRAME_STRUCT.size
            jpg_len, _aud_len, _pts = convert_fmv_psp.FRAME_STRUCT.unpack_from(data, hdr_sz)
            jpg = data[hdr_sz + frm_sz:hdr_sz + frm_sz + jpg_len]
            jpg_path = pmj_path.with_suffix(".jpg")
            jpg_path.write_bytes(jpg)
            p = subprocess.run(
                [ffmpeg_bin, "-hide_banner", "-loglevel", "error",
                 "-i", convert_fmv_psp._to_ffmpeg_path(ffmpeg_bin, jpg_path),
                 "-f", "rawvideo", "-pix_fmt", "gray", "pipe:1"],
                capture_output=True, check=True,
            )
            raw = p.stdout
            self.assertEqual(len(raw), 480 * 272)
            xs = [x for y in range(272) for x in range(480) if raw[y * 480 + x] > 128]
            ys = [y for y in range(272) if any(raw[y * 480 + x] > 128 for x in range(480))]
            self.assertTrue(xs and ys, "Expected bright active region in converted frame")
            return max(xs) - min(xs) + 1, max(ys) - min(ys) + 1, min(xs), min(ys)

        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            # Synthetic PAL-like 512x512 SAR 1:1 MPEG-PS (.psp) with bright solid frame
            pal_src = td / "NICKLOGO.PSP"
            subprocess.run(
                [ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                 "-f", "lavfi", "-i", "color=c=white:s=512x512:r=25:d=0.2",
                 "-c:v", "mpeg2video", "-aspect", "1:1", "-f", "mpeg",
                 convert_fmv_psp._to_ffmpeg_path(ffmpeg_bin, pal_src)],
                check=True,
            )
            pal_pmj = td / "NickLogo.pmj"
            convert_fmv_psp.convert_video_with_ffmpeg(pal_src, pal_pmj, ffmpeg=ffmpeg_bin)
            w, h, x, y = active_bbox_of_first_frame(pal_pmj)
            # 4:3 inside 480x272 => 362x272 (pillarboxed 58/60px for yuv420p even x), NOT 272x272!
            self.assertEqual((w, h), (362, 272))
            self.assertIn(x, (58, 59))
            self.assertEqual(y, 0)

            # Synthetic 16:9 non-PS2 video (.mp4) keeps full 16:9 width
            mp4_src = td / "wide.mp4"
            subprocess.run(
                [ffmpeg_bin, "-y", "-hide_banner", "-loglevel", "error",
                 "-f", "lavfi", "-i", "color=c=white:s=640x360:r=30:d=0.2",
                 "-c:v", "mpeg4",
                 convert_fmv_psp._to_ffmpeg_path(ffmpeg_bin, mp4_src)],
                check=True,
            )
            mp4_pmj = td / "wide.pmj"
            convert_fmv_psp.convert_video_with_ffmpeg(mp4_src, mp4_pmj, ffmpeg=ffmpeg_bin)
            w2, h2, x2, y2 = active_bbox_of_first_frame(mp4_pmj)
            self.assertEqual((w2, h2), (480, 270))
            self.assertEqual(x2, 0)
            self.assertIn(y2, (0, 1))

    def test_pmj1_packer_and_cpp_parser_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            pmj = tmp_dir / "HILogo.pmj"
            fake_jpg0 = b"\xff\xd8\xff\xe0" + b"\x11" * 120 + b"\xff\xd9"
            fake_jpg1 = b"\xff\xd8\xff\xe0" + b"\x22" * 240 + b"\xff\xd9"
            pcm0 = b"\x01\x00\x02\x00" * 256
            pcm1 = b"\x03\x00\x04\x00" * 256
            info = convert_fmv_psp.write_pmj1(
                pmj, [fake_jpg0, fake_jpg1], [pcm0, pcm1],
                width=480, height=272, fps_num=30, fps_den=1,
                audio_rate=44100, audio_channels=2,
            )
            self.assertEqual(info["frames"], 2)
            self.assertEqual(info["max_jpeg_bytes"], len(fake_jpg1))
            self.assertEqual(info["max_audio_bytes"], len(pcm0))

            code = r'''
#include "psp_fmv_container.h"
#include <assert.h>
#include <stdio.h>
#include <vector>

int main(int argc, char** argv) {
    assert(argc == 2);
    // 1. Path normalization
    char out[64];
    assert(psp_fmv_resolve_path("FMV\\HILogo.bik", out, sizeof(out), false));
    assert(strcmp(out, "FMV/HILogo.pmj") == 0);
    assert(psp_fmv_resolve_path("/FMV/NickLogo.pss", out, sizeof(out), true));
    assert(strcmp(out, "FMV/NICKLOGO.PMJ") == 0);
    assert(psp_fmv_resolve_path("FMV\\demo1", out, sizeof(out), false));
    assert(strcmp(out, "FMV/demo1.pmj") == 0);
    assert(!psp_fmv_resolve_path("", out, sizeof(out), false));

    // 2. Parse Python-generated PMJ1 file
    FILE* f = fopen(argv[1], "rb");
    assert(f != NULL);
    PspFmvHeader hdr;
    assert(fread(&hdr, 1, sizeof(hdr), f) == sizeof(hdr));
    assert(psp_fmv_validate_header(hdr));
    assert(hdr.width == 480 && hdr.height == 272 && hdr.frame_count == 2);
    assert(hdr.audio_rate == 44100 && hdr.audio_channels == 2);

    PspFmvFrameHeader fh0, fh1;
    assert(fread(&fh0, 1, sizeof(fh0), f) == sizeof(fh0));
    assert(psp_fmv_validate_frame(hdr, fh0) && fh0.pts_us == 0u);
    std::vector<uint8_t> j0(fh0.jpeg_bytes), a0(fh0.audio_bytes);
    assert(fread(&j0[0], 1, j0.size(), f) == j0.size());
    assert(fread(&a0[0], 1, a0.size(), f) == a0.size());
    assert(j0[0] == 0xFF && j0[1] == 0xD8 && j0[j0.size() - 1] == 0xD9);

    assert(fread(&fh1, 1, sizeof(fh1), f) == sizeof(fh1));
    assert(psp_fmv_validate_frame(hdr, fh1) && fh1.pts_us == 33333u);
    fclose(f);

    // 3. Reject malformed headers
    PspFmvHeader bad = hdr; bad.width = 482; assert(!psp_fmv_validate_header(bad));
    bad = hdr; bad.magic = 0x12345678u; assert(!psp_fmv_validate_header(bad));
    bad = hdr; bad.audio_rate = 12345u; assert(!psp_fmv_validate_header(bad));

    // 4. Skip policy
    assert(!psp_fmv_should_skip(false, 5.0f, 1.0f, 0x10000u, 0x10000u));
    assert(!psp_fmv_should_skip(true, 0.5f, 2.0f, 0x10000u, 0x10000u));
    assert(!psp_fmv_should_skip(true, 3.0f, 2.0f, 0x00001u, 0x10000u));
    assert(psp_fmv_should_skip(true, 3.0f, 2.0f, 0x10000u, 0x10000u));
    assert(psp_fmv_should_skip(true, 3.0f, 2.0f, 0x00001u, 0u));

    // 5. RGB565 blit + letterboxing + bit-exact paired conversion
    std::vector<uint32_t> rgba(16u * 16u, 0xFF0000FFu); // pure red (R=255)
    std::vector<uint16_t> fb(64u * 32u, 0xFFFFu);
    psp_fmv_blit_rgba_to_fb565(&rgba[0], 16u, 16u, &fb[0], 64u, 32u, 32u);
    assert(fb[0] == 0x0000u); // top letterbox black
    assert(fb[8u * 64u + 8u] == 0x001Fu); // centered red pixel in PSP ABGR565 (R in low 5 bits)
    assert(fb[8u * 64u + 0u] == 0x0000u); // left pillarbox black

    // Odd width + varied RGB channels match scalar psp_fmv_rgba_to_rgb565
    std::vector<uint32_t> odd_src(15u * 4u);
    for (size_t i = 0; i < odd_src.size(); ++i) {
        odd_src[i] = 0xFF000000u | ((uint32_t)((i * 37u) & 0xFFu) << 16u)
                   | ((uint32_t)((i * 73u) & 0xFFu) << 8u) | (uint32_t)((i * 19u) & 0xFFu);
    }
    std::vector<uint16_t> odd_fb(32u * 8u, 0xAAAAu);
    psp_fmv_blit_rgba_to_fb565(&odd_src[0], 15u, 4u, &odd_fb[0], 32u, 17u, 6u);
    for (uint32_t y = 0u; y < 4u; ++y) {
        for (uint32_t x = 0u; x < 15u; ++x) {
            assert(odd_fb[(y + 1u) * 32u + (x + 1u)] == psp_fmv_rgba_to_rgb565(odd_src[y * 15u + x]));
        }
    }

    // 6. Fade-out tail PCM builder (stereo ramp + silence tail + null-sample silence)
    std::vector<int16_t> tail(64u * 2u, 0x7777);
    const int16_t last_lr[2] = { 16000, -8000 };
    psp_fmv_build_fadeout_pcm(&tail[0], 64u, 2u, last_lr, 16u);
    assert(tail[0] == (int16_t)((16000 * 15) / 16));
    assert(tail[1] == (int16_t)((-8000 * 15) / 16));
    assert(tail[15u * 2u + 0u] == 0 && tail[15u * 2u + 1u] == 0);
    for (size_t i = 16u * 2u; i < tail.size(); ++i) assert(tail[i] == 0);
    // Monotonic decay towards 0
    for (uint32_t i = 1u; i < 16u; ++i) {
        assert(tail[i * 2u] <= tail[(i - 1u) * 2u]);
        assert(tail[i * 2u + 1u] >= tail[(i - 1u) * 2u + 1u]);
    }
    std::vector<int16_t> silent(32u * 2u, 1234);
    psp_fmv_build_fadeout_pcm(&silent[0], 32u, 2u, NULL, 16u);
    for (size_t i = 0; i < silent.size(); ++i) assert(silent[i] == 0);
    return 0;
}
'''
            cpp = tmp_dir / "test_fmv.cpp"
            exe = tmp_dir / "test_fmv"
            cpp.write_text(code, encoding="utf-8")
            p = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                 str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
            p = subprocess.run([str(exe), str(pmj)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr + p.stdout)


if __name__ == "__main__":
    unittest.main()
