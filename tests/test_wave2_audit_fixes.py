"""Wave 2 audit regression tests (C5-C9, H10, H16, H17)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Wave2AuditFixesTests(unittest.TestCase):
    def test_wave2_renderer_and_lifetime_guards(self):
        rw_gu = (ROOT / "src/port/rw/rw_gu.cpp").read_text(encoding="utf-8")
        # C5: display-list near-full flush on draw entries without bloating inner loops.
        self.assertIn("psp_ge_submit_near_full(reserve_bytes)", rw_gu)
        self.assertIn("ensure_gu_list_space(32768u);", rw_gu)
        self.assertIn("ensure_gu_list_space(16384u);", rw_gu)
        # C6: static PSP1 fallback and DMA fence on skinned unlock.
        self.assertIn("void draw_static_geom_cpu_fallback(", rw_gu)
        self.assertIn("if (!gw->skin || !gw->skin_cache_ready) return;", rw_gu)
        self.assertIn("if (s_gu_list_open) flush_gu_midframe();", rw_gu)
        # H10: raster destroy & scene change clear s_render_states[rwRENDERSTATETEXTURERASTER].
        self.assertIn("if (s_render_states[rwRENDERSTATETEXTURERASTER] == raster)", rw_gu)
        self.assertIn("s_render_states[rwRENDERSTATETEXTURERASTER] = NULL;", rw_gu)
        self.assertIn("void psp_gu_on_hierarchy_destroy(RpHAnimHierarchy* hierarchy)", rw_gu)
        rw_stream = (ROOT / "src/port/rw/rw_stream.cpp").read_text(encoding="utf-8")
        self.assertIn("psp_gu_on_hierarchy_destroy(hierarchy);", rw_stream)

    def test_wave2_platform_audio_me_save_guards(self):
        plat = (ROOT / "src/platform/psp/platform.c").read_text(encoding="utf-8")
        # H17: single-word 32-bit timestamp, single-writer callbacks thread (never disable IRQs in user power cb).
        import re as _re
        plat_code = _re.sub(r"/\*.*?\*/", "", plat, flags=_re.S)
        self.assertNotIn("power_resuming_since_us;", plat)
        self.assertIn("power_resuming_since_us_lo", plat)
        self.assertNotIn("pspintrman.h", plat)
        self.assertNotIn("sceKernelCpuSuspendIntr", plat_code)
        self.assertIn("sceKernelDelayThreadCB(100000);\n        power_poll_resuming_fallback();", plat)
        # C7: fatms readiness backoff & async writer closes stale native FDs BEFORE sceIoOpen (fatms fd reuse).
        self.assertIn("int platform_wait_ms_ready(unsigned max_wait_ms)", plat)
        self.assertIn("if (fd_closed_gen != gen)", plat)
        self.assertIn("if (log_fd >= 0 && (frames_disabled || frames_fd >= 0))", plat)
        self.assertIn('sceKernelCreateThread("bfbb_flog", async_log_writer_thread, 0x1F, 8192, PSP_THREAD_ATTR_USER, NULL)', plat)
        self.assertIn("getcwd(cwd, sizeof(cwd))", plat)
        ensure_fn = plat[plat.index("int async_log_ensure_fds("):plat.index("void async_log_drain_one_pass(")]
        self.assertLess(ensure_fn.index("sceIoClose(log_fd)"), ensure_fn.index("platform_wait_ms_ready_ex("))
        self.assertLess(ensure_fn.index("sceIoClose(frames_fd)"), ensure_fn.index("platform_wait_ms_ready_ex("))
        self.assertLess(ensure_fn.index("platform_wait_ms_ready_ex("),
                        ensure_fn.index("sceIoOpen(log_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666)"))
        self.assertLess(ensure_fn.index("platform_wait_ms_ready_ex("),
                        ensure_fn.index("sceIoOpen(frames_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666)"))

        ifile = (ROOT / "src/port/Core/psp/iFile.cpp").read_text(encoding="utf-8")
        self.assertIn("platform_wait_ms_ready(2500u)", ifile)

        iaudio = (ROOT / "src/port/Core/psp/iAudio.cpp").read_text(encoding="utf-8")
        self.assertIn("platform_wait_ms_ready(2500u)", iaudio)
        # C8: failed prefetch retires the slot immediately.
        self.assertIn("if (!channels[c].active)", iaudio)
        self.assertIn("steps[c].run = false;", iaudio)
        # C9: hung ME (<0) skips CPU fallback write to dst.
        self.assertIn("if (me_ok < 0)", iaudio)

        me = (ROOT / "src/port/Core/psp/psp_me_mist.cpp").read_text(encoding="utf-8")
        self.assertIn("memset(job, 0, offsetof(PspAudioMeJob, mix_buf));", me)
        self.assertIn("sceKernelDcacheWritebackInvalidateRange(job->mix_buf,", me)
        self.assertIn("if (!idle) return -1;", me)
        stop_fn = me[me.index('extern "C" void psp_me_request_stop_async('):me.index('extern "C" int psp_me_init(')]
        self.assertIn("ctrl[CTRL_STOP_REQ] = 1u;", stop_fn)
        self.assertNotIn("for (", stop_fn)
        self.assertIn("if (ok != 1)", me)

        isg = (ROOT / "src/port/Core/psp/isavegame.cpp").read_text(encoding="utf-8")
        self.assertIn("struct MsIoGuard", isg)
        self.assertGreaterEqual(isg.count("MsIoGuard g;"), 9)

    def test_c8_failed_me_prefetch_retires_slot_asan(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        # Verify real iAudio.cpp ME branch retires the slot when read_archive fails.
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)
            for h in ("pspkernel.h", "pspaudio.h", "pspiofilemgr.h", "platform.h"):
                (p / h).write_text("#pragma once\n", encoding="utf-8")
            src = (ROOT / "tests/cpp/audio_mixer.cpp").read_text(encoding="utf-8")
            src = src.replace("struct PspAudioMeJob;", '#include "psp_audio_me_job.h"', 1)
            src = src.replace('#include "../../src/port/Core/psp/iAudio.cpp"',
                              '#include "' + (ROOT / "src/port/Core/psp/iAudio.cpp").as_posix() + '"')
            src = src.replace("int psp_me_is_active(void) { return 0; }",
                              "int psp_me_is_active(void) { return 1; }")
            src = src.replace("int psp_me_run_audio_job(PspAudioMeJob*, uint32_t) { return 0; }",
                              "int psp_me_run_audio_job(PspAudioMeJob* job, uint32_t) { job->out_peak = 0; job->out_audible = 0; return 1; }")
            c8_main = r"""
int main()
{
    assert(psp_audio_init());
    FILE* cf = fopen("c8_fail.vag", "wb"); assert(cf);
    unsigned char z[64]; memset(z, 0, sizeof(z));
    for (int i = 0; i < 512; ++i) assert(fwrite(z, 1, sizeof(z), cf) == sizeof(z));
    fclose(cf);
    assert(psp_audio_play(5, "c8_fail.vag", 0, 32768, 22050, false, false));
    fail_reads = 100;
    render();
    assert(!psp_audio_active(5));
    int reads_after_retire = read_calls;
    render();
    assert(read_calls == reads_after_retire);
    fail_reads = 0;
    psp_audio_exit();
    return 0;
}
"""
            idx = src.index("int main(int argc, char** argv)")
            src = src[:idx] + c8_main
            cpp = p / "c8.cpp"
            exe = p / "c8"
            cpp.write_text(src, encoding="utf-8")
            res = subprocess.run(
                ["g++", "-std=c++11", "-O2", "-Wall", "-Wextra",
                 "-fsanitize=address,undefined", f"-I{p}",
                 f"-I{ROOT / 'src/port/include'}", str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], cwd=str(p), capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
