"""ASan/UBSan tests for Media Engine pure-integer ADPCM mixer and PSP HW safety helpers."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MeAndHwSafetyTests(unittest.TestCase):
    def test_me_audio_kernel_has_no_float_syscalls_or_libc(self):
        src = (ROOT / "src/port/include/psp_audio_me_job.h").read_text(encoding="utf-8")
        # Strip C++ line comments before scanning
        code = re.sub(r"//.*", "", src)
        for forbidden in ("float", "double", "sceKernel", "sceIo", "sceAudio", "malloc", "free(", "printf", "memset", "memcpy"):
            self.assertNotIn(forbidden, code, f"Forbidden token in ME kernel header: {forbidden}")

    def test_me_audio_mixer_bit_exact_and_hw_safety_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        harness = r'''
#include "psp_audio_me_job.h"
#include "psp_hw_safety.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct RefChan {
    const unsigned char* data;
    uint32_t size, cursor, loop_cursor, pcmpos, phase;
    psp_audio::Adpcm dec, loop_dec;
    int16_t pcm[28];
    bool active, loop, end;
    int left, right;
    uint32_t step;
};

static bool ref_decode(RefChan& c) {
    if (c.end || c.cursor + 16u > c.size) {
        if (!c.loop) { c.active = false; return false; }
        c.cursor = c.loop_cursor;
        c.dec = c.loop_dec;
        c.end = false;
    }
    if (c.cursor + 16u > c.size) { c.active = false; return false; }
    const unsigned char* p = c.data + c.cursor;
    if (p[1] & 4u) { c.loop_cursor = c.cursor; c.loop_dec = c.dec; }
    if (!c.dec.decode(p, c.pcm)) { c.active = false; return false; }
    if (p[1] & 1u) {
        c.end = true;
        if ((p[1] & 7u) == 3u) c.loop = true;
    }
    c.cursor += 16u;
    c.pcmpos = 0u;
    return true;
}

static void ref_mix(RefChan& c, int32_t* mix_buf) {
    if (c.step == 65536u && c.phase == 0u) {
        int i = 0;
        while (i < PSP_AUDIO_ME_MIX_FRAMES) {
            if (c.pcmpos >= 28u && !ref_decode(c)) break;
            int avail = 28 - (int)c.pcmpos;
            int rem = PSP_AUDIO_ME_MIX_FRAMES - i;
            int chunk = avail < rem ? avail : rem;
            for (int k = 0; k < chunk; ++k) {
                int s = c.pcm[c.pcmpos + (uint32_t)k];
                mix_buf[(i + k) * 2] += (s * c.left) >> 15;
                mix_buf[(i + k) * 2 + 1] += (s * c.right) >> 15;
            }
            c.pcmpos += (uint32_t)chunk;
            i += chunk;
        }
        return;
    }
    if (c.step == 131072u && c.phase == 0u && (c.pcmpos & 1u) == 0u) {
        int i = 0;
        while (i < PSP_AUDIO_ME_MIX_FRAMES) {
            if (c.pcmpos >= 28u && !ref_decode(c)) break;
            int pairs = (28 - (int)c.pcmpos) >> 1;
            int rem = PSP_AUDIO_ME_MIX_FRAMES - i;
            int chunk = pairs < rem ? pairs : rem;
            for (int k = 0; k < chunk; ++k) {
                int s = (c.pcm[c.pcmpos + (uint32_t)(k * 2)] + c.pcm[c.pcmpos + (uint32_t)(k * 2 + 1)]) >> 1;
                mix_buf[(i + k) * 2] += (s * c.left) >> 15;
                mix_buf[(i + k) * 2 + 1] += (s * c.right) >> 15;
            }
            c.pcmpos += (uint32_t)(chunk << 1);
            i += chunk;
        }
        return;
    }
    for (int i = 0; i < PSP_AUDIO_ME_MIX_FRAMES; ++i) {
        if (c.pcmpos >= 28u && !ref_decode(c)) break;
        int s = c.pcm[c.pcmpos];
        mix_buf[i * 2] += (s * c.left) >> 15;
        mix_buf[i * 2 + 1] += (s * c.right) >> 15;
        c.phase += c.step;
        while (c.phase >= 65536u) {
            c.phase -= 65536u;
            ++c.pcmpos;
            if (c.pcmpos >= 28u && !ref_decode(c)) return;
        }
    }
}

static void test_audio_me_parity() {
    static unsigned char stream_loop[64 * 16];
    static unsigned char stream_oneshot[20 * 16];
    static unsigned char stream_bad[4 * 16];
    for (int f = 0; f < 64; ++f) {
        unsigned char* p = stream_loop + f * 16;
        p[0] = (unsigned char)(((f % 5) << 4) | ((f % 6) + 1));
        p[1] = (f == 4) ? 0x04u : (f == 63 ? 0x03u : 0x00u);
        for (int b = 2; b < 16; ++b) p[b] = (unsigned char)(((f * 53 + b * 29) ^ 0xA5) & 0xFF);
    }
    for (int f = 0; f < 20; ++f) {
        unsigned char* p = stream_oneshot + f * 16;
        p[0] = (unsigned char)((((f + 1) % 4) << 4) | 3);
        p[1] = (f == 19) ? 0x07u : 0x00u; // 0x07 = stop + mute (not loop!)
        for (int b = 2; b < 16; ++b) p[b] = (unsigned char)(((f * 17 + b * 11) ^ 0x3C) & 0xFF);
    }
    memset(stream_bad, 0, sizeof(stream_bad));
    stream_bad[0] = 0x90; // invalid filter 9 (>4)

    PspAudioMeJob job;
    memset(&job, 0, sizeof(job));
    int16_t me_out[PSP_AUDIO_ME_OUT_FRAMES * 2];
    int16_t ref_out[PSP_AUDIO_ME_OUT_FRAMES * 2];
    int32_t ref_mix_buf[PSP_AUDIO_ME_MIX_FRAMES * 2];

    RefChan refs[5];
    memset(refs, 0, sizeof(refs));
    const unsigned char* srcs[5] = { stream_loop, stream_loop, stream_loop, stream_oneshot, stream_bad };
    const uint32_t sizes[5] = { sizeof(stream_loop), sizeof(stream_loop), sizeof(stream_loop), sizeof(stream_oneshot), sizeof(stream_bad) };
    const uint32_t steps[5] = { 65536u, 131072u, 91234u, 65536u, 65536u };
    const int lefts[5]  = { 16384, 14000, 12000, 15000, 8000 };
    const int rights[5] = { 10000, 16384, 12000, 15000, 8000 };

    job.magic = (uint32_t)PSP_AUDIO_ME_MAGIC;
    job.voice_count = 5;
    job.out_pcm = me_out;
    for (int c = 0; c < 5; ++c) {
        refs[c].data = srcs[c];
        refs[c].size = sizes[c];
        refs[c].pcmpos = 28u;
        refs[c].active = true;
        refs[c].loop = false; // voice 0..2 must auto-loop on VAG flag 0x03!
        refs[c].left = lefts[c];
        refs[c].right = rights[c];
        refs[c].step = steps[c];

        PspAudioMeVoice& v = job.voices[c];
        v.data_ptr = srcs[c];
        v.data_base_cursor = 0u;
        v.data_len = sizes[c];
        v.start = 1024u * (uint32_t)c;
        v.size = sizes[c];
        v.pcmpos = 28u;
        v.left = lefts[c];
        v.right = rights[c];
        v.step = steps[c];
        v.run = 1;
        v.active = 1;
    }

    // Run 6 consecutive audio blocks to exercise loops, oneshot termination, and bad frame handling.
    for (int blk = 0; blk < 6; ++blk) {
        job.seq = (uint32_t)(blk + 1);
        job.done_seq = 0u;
        psp_audio_me_execute_job(&job);
        assert(job.done_seq == job.seq);

        memset(ref_mix_buf, 0, sizeof(ref_mix_buf));
        for (int c = 0; c < 5; ++c) {
            if (refs[c].active) ref_mix(refs[c], ref_mix_buf);
        }
        int ref_peak = 0, ref_audible = 0;
        int cur_l = ref_mix_buf[0]; if (cur_l < -32768) cur_l = -32768; else if (cur_l > 32767) cur_l = 32767;
        int cur_r = ref_mix_buf[1]; if (cur_r < -32768) cur_r = -32768; else if (cur_r > 32767) cur_r = 32767;
        for (int i = 0; i < PSP_AUDIO_ME_MIX_FRAMES; ++i) {
            int nl = cur_l, nr = cur_r;
            if (i + 1 < PSP_AUDIO_ME_MIX_FRAMES) {
                nl = ref_mix_buf[(i + 1) * 2]; if (nl < -32768) nl = -32768; else if (nl > 32767) nl = 32767;
                nr = ref_mix_buf[(i + 1) * 2 + 1]; if (nr < -32768) nr = -32768; else if (nr > 32767) nr = 32767;
            }
            ref_out[i * 4 + 0] = (int16_t)cur_l;
            ref_out[i * 4 + 1] = (int16_t)cur_r;
            ref_out[i * 4 + 2] = (int16_t)((cur_l + nl) >> 1);
            ref_out[i * 4 + 3] = (int16_t)((cur_r + nr) >> 1);
            int ml = cur_l < 0 ? -cur_l : cur_l;
            int mr = cur_r < 0 ? -cur_r : cur_r;
            if (ml > ref_peak) ref_peak = ml;
            if (mr > ref_peak) ref_peak = mr;
            if ((cur_l | cur_r) != 0) ref_audible = 1;
            cur_l = nl; cur_r = nr;
        }

        assert(job.out_peak == ref_peak);
        assert(job.out_audible == ref_audible);
        assert(memcmp(me_out, ref_out, sizeof(ref_out)) == 0);
        for (int c = 0; c < 5; ++c) {
            assert((job.voices[c].active != 0) == refs[c].active);
            assert(job.voices[c].cursor == refs[c].cursor);
            assert(job.voices[c].h1 == refs[c].dec.h1);
            assert(job.voices[c].h2 == refs[c].dec.h2);
        }
    }
    assert(job.voices[0].loop == 1 && job.voices[0].active == 1);
    assert(job.voices[3].active == 0 && job.voices[3].loop == 0); // 0x07 stopped without looping
    assert(job.voices[4].active == 0 && job.voices[4].had_error == 1 && job.voices[4].first_error_b0 == 0x90);

    // Verify need_io_fallback triggers safely when a rolling window is too short.
    PspAudioMeJob fb_job;
    memset(&fb_job, 0, sizeof(fb_job));
    fb_job.magic = (uint32_t)PSP_AUDIO_ME_MAGIC;
    fb_job.seq = 99u;
    fb_job.voice_count = 1;
    fb_job.out_pcm = me_out;
    fb_job.voices[0].data_ptr = stream_loop;
    fb_job.voices[0].data_base_cursor = 64u;
    fb_job.voices[0].data_len = 32u;
    fb_job.voices[0].cursor = 64u;
    fb_job.voices[0].size = sizeof(stream_loop);
    fb_job.voices[0].step = 65536u;
    fb_job.voices[0].pcmpos = 28u;
    fb_job.voices[0].run = 1;
    fb_job.voices[0].active = 1;
    psp_audio_me_execute_job(&fb_job);
    assert(fb_job.voices[0].need_io_fallback == 1);

    // Upper-bound byte estimator must stay well below 16 KiB even at 4x rate.
    assert((offsetof(PspAudioMeJob, mix_buf) & 63u) == 0u);
    assert(psp_audio_me_bytes_needed(65536u, 28u, 0u, 1024) >= 37u * 16u);
    assert(psp_audio_me_bytes_needed(131072u, 28u, 0u, 1024) >= 74u * 16u);
    assert(psp_audio_me_bytes_needed(524288u, 28u, 0u, 1024) < 16384u);
}

static void test_hw_safety() {
    // GE finite matrix guard
    float mat[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        1234.5f, -99999.25f, 0.0f, 1.0f
    };
    assert(psp_ge_matrix_is_finite_raw(mat));
    mat[12] = -0.0f;
    assert(psp_ge_matrix_is_finite_raw(mat));
    mat[12] = 8388607.0f; // < 2^23
    assert(psp_ge_matrix_is_finite_raw(mat));
    mat[12] = 16777216.0f; // 2^24 -> rejected
    assert(!psp_ge_matrix_is_finite_raw(mat));
    mat[12] = 1.0f;
    mat[5] = NAN;
    assert(!psp_ge_matrix_is_finite_raw(mat));
    mat[5] = INFINITY;
    assert(!psp_ge_matrix_is_finite_raw(mat));
    mat[5] = -INFINITY;
    assert(!psp_ge_matrix_is_finite_raw(mat));

    // ms0: chunking and 64B D-cache range alignment
    assert(psp_ms_next_chunk_size(100000u) == 65536u);
    assert(psp_ms_next_chunk_size(32768u) == 32768u);
    uintptr_t a = 0; size_t sz = 0;
    psp_align_dcache_range(0x08000003u, 10u, &a, &sz);
    assert(a == 0x08000000u && sz == 64u);
    psp_align_dcache_range(0x0800003Fu, 2u, &a, &sz);
    assert(a == 0x08000000u && sz == 128u);

    // Safe lock-free power callback ring + 2-second RESUMING fallback
    PspPowerState ps;
    psp_power_state_init(&ps);
    psp_power_state_on_callback(&ps, 0x10u, 0x10u, 0x20u, 0x40u, 1000u);
    assert(ps.suspended == 1u && ps.resume_generation == 0u);
    psp_power_state_on_callback(&ps, 0x20u, 0x10u, 0x20u, 0x40u, 5000000u);
    assert(ps.suspended == 1u && ps.resuming == 1u);
    psp_power_state_poll_fallback(&ps, 6999999u);
    assert(ps.suspended == 1u && ps.resume_generation == 0u);
    psp_power_state_poll_fallback(&ps, 7000000u);
    assert(ps.suspended == 0u && ps.resume_generation == 1u && ps.fallback_resumes == 1u);
    // Overflowing ring with 24 events must not corrupt memory
    for (int i = 0; i < 24; ++i) {
        psp_power_state_on_callback(&ps, (uint32_t)(0x40u | i), 0x10u, 0x20u, 0x40u, 8000000u + (uint64_t)i);
    }
    int popped = 0;
    PspPowerEvent ev;
    while (psp_power_state_pop_event(&ps, &ev)) ++popped;
    assert(popped == (int)PSP_POWER_RING_CAP);
}

int main() {
    test_audio_me_parity();
    test_hw_safety();
    printf("OK\n");
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "me_safety.cpp"
            exe = Path(tmp) / "me_safety"
            src.write_text(harness, encoding="utf-8")
            inc = str(ROOT / "src/port/include")
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", f"-I{inc}", str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stdout.strip(), "OK")

    def test_me_mist_runtime_has_zero_kukernelcall(self):
        src = (ROOT / "src/port/Core/psp/psp_me_mist.cpp").read_text(encoding="utf-8")
        idx = src.index('extern "C" int psp_me_run_audio_job(')
        end = src.index('extern "C" void psp_me_get_stats(', idx)
        body = re.sub(r"//.*", "", src[idx:end])
        for forbidden in ("kuKernelCall", "kcall_invoke", "mist_ddr_flush", "mist_emit_soft_irq"):
            self.assertNotIn(forbidden, body, f"Runtime ME audio job must not call {forbidden}")
        self.assertIn("psp_me_worker_trampoline", src)
        self.assertIn("psp_me_request_stop_async", src)
        self.assertNotIn("hw(0xBC10004Cu) = 0u;", src, "k_refresh_me must preserve unrelated SYSREG_RESET_ENABLE bits")
        self.assertNotIn("hw(0xBC8001D0u) = 0u;", src, "DMACPLUS injection must not touch SC2SC channel 2")
        self.assertNotIn("0xFFFFFFFFu", src, "DMACPLUS wait must clear only channel 0 IRQ bit")
        code_only = re.sub(r"//.*", "", src)
        self.assertNotIn("cache 0x19", code_only, "Resident ME worker must use uncached kseg1 without ME D-cache invalidates")
        self.assertNotIn("cache 0x1b", code_only, "Resident ME worker must use uncached kseg1 without ME D-cache writebacks")
        adpcm_src = (ROOT / "src/port/include/psp_adpcm.h").read_text(encoding="utf-8")
        self.assertNotIn("static const int filters", adpcm_src, "ADPCM decoder must avoid kuseg .rodata on ME")
        self.assertNotIn("static const int nibbles", adpcm_src, "ADPCM decoder must avoid kuseg .rodata on ME")

    def test_real_iaudio_me_on_branch_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)
            for h in ("pspkernel.h", "pspaudio.h", "pspiofilemgr.h", "platform.h"):
                (p / h).write_text("#pragma once\n", encoding="utf-8")
            src = (ROOT / "tests/cpp/audio_mixer.cpp").read_text(encoding="utf-8")
            src = src.replace('#include "../../src/port/Core/psp/iAudio.cpp"',
                              '#include "src/port/Core/psp/iAudio.cpp"')
            src = src.replace("int psp_me_is_active(void) { return 0; }",
                              "int psp_me_is_active(void) { return 1; }")
            src = src.replace("int psp_me_run_audio_job(PspAudioMeJob*, uint32_t) { return 0; }",
                              "int psp_me_run_audio_job(PspAudioMeJob* job, uint32_t) { psp_audio_me_execute_job(job); return 1; }")
            src = src.replace("struct PspAudioMeJob;", '#include "psp_audio_me_job.h"')
            cpp = p / "audio_mixer_me_on.cpp"
            exe = p / "audio_mixer_me_on"
            cpp.write_text(src, encoding="utf-8")
            res = subprocess.run(
                ["g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                 "-fsanitize=address,undefined",
                 f"-I{p}", f"-I{ROOT / 'src/port/include'}", f"-I{ROOT}",
                 str(cpp), "-o", str(exe), "-lm"],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
