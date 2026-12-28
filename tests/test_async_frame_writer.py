"""Host C99 + ASan/UBSan tests for the 2-channel async log writer (bfbb_flog)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AsyncFrameWriterTests(unittest.TestCase):
    def test_state_machine_ping_pong_fifo_drop_partial_suspend_flush_asan(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        src = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psp_async_log.h"

static void test_fifo_and_ping_pong(void) {
    uint8_t *mem = (uint8_t *)malloc(2u * 64u);
    assert(mem != NULL);
    PspAsyncLogChan ch;
    psp_async_log_init(&ch, mem, mem + 64u, 64u);

    /* Fill slot 0 with 40 bytes, then append 30 bytes -> swaps to slot 1. */
    char a[40], b[30], c[34];
    memset(a, 'A', sizeof(a));
    memset(b, 'B', sizeof(b));
    memset(c, 'C', sizeof(c));

    uint32_t r1 = psp_async_log_append(&ch, a, sizeof(a), 0, NULL);
    assert(r1 == PSP_ASYNC_LOG_RES_OK);
    assert(ch.active == 0u && ch.len[0] == 40u && !ch.pending[0]);

    uint32_t r2 = psp_async_log_append(&ch, b, sizeof(b), 0, NULL);
    assert(r2 == PSP_ASYNC_LOG_RES_WAKE);
    assert(ch.pending[0] == 1u && ch.active == 1u && ch.len[1] == 30u);

    /* Fill slot 1 exactly to 64 -> both slots pending; slot 0 MUST drain first! */
    uint32_t r3 = psp_async_log_append(&ch, c, sizeof(c), 0, NULL);
    assert(r3 == PSP_ASYNC_LOG_RES_WAKE);
    assert(ch.pending[0] == 1u && ch.pending[1] == 1u);

    /* Both slots busy -> next append drops non-blockingly without corrupting buffers. */
    char d[10];
    memset(d, 'D', sizeof(d));
    uint32_t r4 = psp_async_log_append(&ch, d, sizeof(d), 0, NULL);
    assert((r4 & PSP_ASYNC_LOG_RES_DROPPED) != 0u);
    assert(ch.dropped_rows == 1u && ch.dropped_bytes == 10u);

    /* Drain slot 0 first, then verify producer immediately reuses freed slot 0 even while slot 1 writes! */
    uint8_t out[256];
    uint32_t out_len = 0u;
    PspAsyncLogChunk chunk;
    assert(psp_async_log_begin_chunk(&ch, 64u, 0, &chunk) == 1);
    assert(chunk.slot == 0u && chunk.len == 40u);
    memcpy(out + out_len, chunk.ptr, chunk.len);
    out_len += chunk.len;
    int slot_done = 0, flush_done = 0;
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 250u, &slot_done, &flush_done);
    assert(slot_done == 1 && !ch.pending[0] && !ch.writing[0]);

    /* Start writing slot 1 (halfway), while producer appends 'E' -> must auto-switch active to slot 0! */
    assert(psp_async_log_begin_chunk(&ch, 32u, 0, &chunk) == 1);
    assert(chunk.slot == 1u && chunk.len == 32u);
    char e[12];
    memset(e, 'E', sizeof(e));
    uint32_t r5 = psp_async_log_append(&ch, e, sizeof(e), 0, NULL);
    assert((r5 & PSP_ASYNC_LOG_RES_DROPPED) == 0u);
    assert(ch.active == 0u && ch.len[0] == 12u);

    /* Finish slot 1 in two chunks */
    memcpy(out + out_len, chunk.ptr, chunk.len);
    out_len += chunk.len;
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 300u, &slot_done, &flush_done);
    assert(slot_done == 0 && ch.writing[1] == 1u && ch.write_off[1] == 32u);

    assert(psp_async_log_begin_chunk(&ch, 32u, 0, &chunk) == 1);
    assert(chunk.slot == 1u && chunk.len == 32u);
    memcpy(out + out_len, chunk.ptr, chunk.len);
    out_len += chunk.len;
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 400u, &slot_done, &flush_done);
    assert(slot_done == 1 && ch.max_write_us == 400u);

    /* Shutdown force_flush_active drains remaining 12 'E' bytes in slot 0. */
    assert(psp_async_log_has_pending(&ch, 0) == 0);
    assert(psp_async_log_has_pending(&ch, 1) == 1);
    assert(psp_async_log_begin_chunk(&ch, 64u, 1, &chunk) == 1);
    assert(chunk.slot == 0u && chunk.len == 12u);
    memcpy(out + out_len, chunk.ptr, chunk.len);
    out_len += chunk.len;
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 100u, &slot_done, &flush_done);
    assert(slot_done == 1 && psp_async_log_has_pending(&ch, 1) == 0);

    /* Verify exact FIFO order: 40*'A' + 30*'B' + 34*'C' + 12*'E' = 116 bytes. */
    assert(out_len == 116u);
    for (uint32_t i = 0; i < 40u; ++i) assert(out[i] == 'A');
    for (uint32_t i = 40u; i < 70u; ++i) assert(out[i] == 'B');
    for (uint32_t i = 70u; i < 104u; ++i) assert(out[i] == 'C');
    for (uint32_t i = 104u; i < 116u; ++i) assert(out[i] == 'E');

    psp_async_log_disable(&ch);
    free(mem);
}

static void test_partial_write_and_suspend_retry_zero_loss(void) {
    uint8_t *mem = (uint8_t *)malloc(2u * PSP_ASYNC_LOG_BUF_BYTES);
    assert(mem != NULL);
    PspAsyncLogChan ch;
    psp_async_log_init(&ch, mem, mem + PSP_ASYNC_LOG_BUF_BYTES, PSP_ASYNC_LOG_BUF_BYTES);

    uint8_t src[PSP_ASYNC_LOG_BUF_BYTES];
    uint8_t dst[PSP_ASYNC_LOG_BUF_BYTES];
    for (uint32_t i = 0; i < PSP_ASYNC_LOG_BUF_BYTES; ++i) src[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);

    uint32_t res = psp_async_log_append(&ch, src, PSP_ASYNC_LOG_BUF_BYTES, 0, NULL);
    assert(res == PSP_ASYNC_LOG_RES_WAKE);

    PspAsyncLogChunk chunk;
    uint32_t got = 0u;
    int slot_done = 0, flush_done = 0;

    /* 1. Chunk 1 asks for 8192, OS only writes 3000 bytes (partial write). */
    assert(psp_async_log_begin_chunk(&ch, PSP_ASYNC_LOG_CHUNK_BYTES, 0, &chunk) == 1);
    assert(chunk.len == 8192u && chunk.slot == 0u);
    memcpy(dst + got, chunk.ptr, 3000u);
    got += 3000u;
    psp_async_log_finish_chunk(&ch, chunk.slot, 3000, 1111u, &slot_done, &flush_done);
    assert(!slot_done && ch.write_off[0] == 3000u && ch.writing[0] == 1u);

    /* 2. Next attempt hits suspend / I/O error (-1) -> write_off preserved at 3000. */
    assert(psp_async_log_begin_chunk(&ch, PSP_ASYNC_LOG_CHUNK_BYTES, 0, &chunk) == 1);
    assert(chunk.len == 8192u && chunk.ptr == mem + 3000u);
    psp_async_log_finish_chunk(&ch, chunk.slot, -1, 0u, &slot_done, &flush_done);
    assert(!slot_done && ch.write_off[0] == 3000u && ch.writing[0] == 1u);

    /* 3. After resume, retry succeeds for 8192 bytes (3000..11192). */
    assert(psp_async_log_begin_chunk(&ch, PSP_ASYNC_LOG_CHUNK_BYTES, 0, &chunk) == 1);
    assert(chunk.len == 8192u && chunk.ptr == mem + 3000u);
    memcpy(dst + got, chunk.ptr, chunk.len);
    got += chunk.len;
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 2222u, &slot_done, &flush_done);
    assert(!slot_done && ch.write_off[0] == 11192u);

    /* 4. Final 5192 bytes complete the slot. */
    assert(psp_async_log_begin_chunk(&ch, PSP_ASYNC_LOG_CHUNK_BYTES, 0, &chunk) == 1);
    assert(chunk.len == 5192u && chunk.ptr == mem + 11192u);
    memcpy(dst + got, chunk.ptr, chunk.len);
    got += chunk.len;
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 900u, &slot_done, &flush_done);
    assert(slot_done == 1 && got == PSP_ASYNC_LOG_BUF_BYTES);
    assert(memcmp(src, dst, PSP_ASYNC_LOG_BUF_BYTES) == 0);
    assert(ch.writes == 3u && ch.bytes_written == PSP_ASYNC_LOG_BUF_BYTES && ch.max_write_us == 2222u);

    free(mem);
}

static void test_flush_generation_ordering(void) {
    uint8_t *mem = (uint8_t *)malloc(2u * 64u);
    assert(mem != NULL);
    PspAsyncLogChan ch;
    psp_async_log_init(&ch, mem, mem + 64u, 64u);

    /* Flush on empty channel returns 0 immediately. */
    uint32_t tgt = 99u;
    assert(psp_async_log_request_flush(&ch, &tgt) == 0);
    assert(psp_async_log_is_flushed(&ch, tgt) == 1);

    /* Fill slot 0 (deferred), then append to slot 1 with request_flush=1. */
    char s0[50], s1[20];
    memset(s0, '0', sizeof(s0));
    memset(s1, '1', sizeof(s1));
    psp_async_log_append(&ch, s0, sizeof(s0), 0, NULL);
    uint32_t res = psp_async_log_append(&ch, s1, sizeof(s1), 1, &tgt);
    assert((res & PSP_ASYNC_LOG_RES_WAKE) != 0u);
    assert(psp_async_log_is_flushed(&ch, tgt) == 0);

    /* Drain slot 0 -> target must NOT be flushed yet! */
    PspAsyncLogChunk chunk;
    int slot_done = 0, flush_done = 0;
    assert(psp_async_log_begin_chunk(&ch, 64u, 0, &chunk) == 1 && chunk.slot == 0u);
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 10u, &slot_done, &flush_done);
    assert(slot_done == 1 && flush_done == 0);
    assert(psp_async_log_is_flushed(&ch, tgt) == 0);

    /* Drain slot 1 -> NOW target is flushed! */
    assert(psp_async_log_begin_chunk(&ch, 64u, 0, &chunk) == 1 && chunk.slot == 1u);
    psp_async_log_finish_chunk(&ch, chunk.slot, (int32_t)chunk.len, 20u, &slot_done, &flush_done);
    assert(slot_done == 1 && flush_done == 1);
    assert(psp_async_log_is_flushed(&ch, tgt) == 1);
    assert(ch.flush_req == 0u);

    /* Disabled channel never drops and always reports flushed. */
    psp_async_log_disable(&ch);
    assert(psp_async_log_append(&ch, s0, sizeof(s0), 1, &tgt) == PSP_ASYNC_LOG_RES_OK);
    assert(ch.dropped_rows == 0u);
    assert(psp_async_log_is_flushed(&ch, tgt) == 1);

    free(mem);
}

int main(void) {
    test_fifo_and_ping_pong();
    test_partial_write_and_suspend_retry_zero_loss();
    test_flush_generation_ordering();
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "async_log_test.c", Path(tmp) / "async_log_test"
            path.write_text(src, encoding="utf-8")
            subprocess.run(
                ["gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined",
                 "-I", str(ROOT / "src/platform/psp"),
                 str(path), "-o", str(exe)],
                check=True, capture_output=True, text=True,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_platform_c_async_integration_no_lock_during_io_and_defer_no_wait_asan(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        plat = (ROOT / "src/platform/psp/platform.c").read_text(encoding="utf-8")
        # Verify critical architectural invariants in platform.c
        self.assertIn('sceKernelCreateThread("bfbb_flog", async_log_writer_thread, 0x1F, 8192, PSP_THREAD_ATTR_USER, NULL)', plat)
        self.assertIn("getcwd(cwd, sizeof(cwd))", plat)
        self.assertIn("writer_io_healthy", plat)
        self.assertIn("platform_fpu_thread_init(NULL, NULL);", plat)
        self.assertIn("malloc(2u * PSP_ASYNC_LOG_BUF_BYTES)", plat)
        self.assertIn("diagnostics.txt", plat)
        self.assertIn("frames-csv-off.txt", plat)
        self.assertIn("FrameWriter: frames_writes=%u log_writes=%u dropped_frames=%u dropped_logs=%u max_write_us=%u", plat)
        self.assertNotIn("static FILE *log_file", plat)

        # Slice real async writer + platform_log + platform_frame_log_effects from platform.c
        core_code = plat[plat.index("static void platform_log_lock("):plat.index("static int ark_clock_valid(")]
        frame_code = plat[plat.index("int platform_frame_effects_enabled("):]

        fixture = r'''
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "platform.h"
#include "psp_async_log.h"

typedef int SceUID;
typedef unsigned SceSize;
typedef unsigned SceUInt;
#define PSP_O_WRONLY O_WRONLY
#define PSP_O_CREAT  O_CREAT
#define PSP_O_TRUNC  O_TRUNC
#define PSP_O_APPEND O_APPEND
#define PSP_EVENT_WAITOR 1
#define PSP_EVENT_WAITCLEAR 0x20

#define BFBB_LOG_CHAN_FRAMES 0
#define BFBB_LOG_CHAN_LOG    1
#define BFBB_LOG_EV_WORK     (1u << 0)
#define BFBB_LOG_EV_FLUSH    (1u << 1)
#define BFBB_LOG_EV_STOP     (1u << 2)
#define BFBB_LOG_EV_DONE     (1u << 3)

static volatile int power_suspended = 0;
static volatile unsigned resume_generation = 0;
static volatile unsigned power_fallback_resumes = 0;
static unsigned logged_resume_generation = 0;
typedef struct { uint32_t flags; unsigned gen; } PowerEvent;
static PowerEvent power_events[16];
static volatile unsigned power_event_head = 0, power_event_tail = 0;
static PspAsyncLogChan async_ch[2];
static SceUID log_sema = 1;
static SceUID writer_thread = 1;
static SceUID writer_wake_ev = 1;
static SceUID writer_done_ev = 2;
static volatile int writer_stop = 0;
static volatile int writer_exited = 0;
static volatile int writer_io_healthy = 1;
static SceUID frames_fd = -1;
static SceUID log_fd = -1;
static char log_file_path[256] = "diagnostic.log";
static char frames_file_path[256] = "frames.csv";
static unsigned fd_resume_gen = 0;
static unsigned fd_closed_gen = 0;
static int diagnostics_enabled = 1;
static int frames_disabled = 0;
static int gameplay_log_defer = 0;
static int frame_effects_enabled = 1;
static unsigned ms_io_writes = 0;

static int log_sema_held = 0;
static int ms_io_held = 0;
static int wake_signals = 0;
static int done_waits = 0;
static int delay_calls = 0;
static uint64_t fake_clock_us = 1000u;

uint64_t platform_time_us(void) { fake_clock_us += 100u; return fake_clock_us; }
void platform_fpu_thread_init(uint32_t *a, uint32_t *b) { (void)a; (void)b; }
static void platform_log_clocks(const char *phase) { (void)phase; }

void platform_ms_io_lock(void) {
    /* AB-BA deadlock check: log_sema MUST NEVER be held when taking ms_io_sema! */
    assert(log_sema_held == 0);
    ++ms_io_held;
}
void platform_ms_io_unlock(void) {
    assert(ms_io_held > 0);
    --ms_io_held;
}
static int platform_wait_ms_ready_ex(unsigned max_wait_ms, int allow_stopping) {
    (void)max_wait_ms; (void)allow_stopping;
    assert(log_sema_held == 0);
    return 1;
}
int platform_wait_ms_ready(unsigned max_wait_ms) {
    return platform_wait_ms_ready_ex(max_wait_ms, 0);
}

static int sceKernelWaitSema(SceUID id, int c, void *t) { (void)id;(void)c;(void)t; assert(log_sema_held == 0); log_sema_held = 1; return 0; }
static int sceKernelSignalSema(SceUID id, int c) { (void)id;(void)c; assert(log_sema_held == 1); log_sema_held = 0; return 0; }
static int sceKernelDelayThread(unsigned us) { (void)us; assert(log_sema_held == 0); ++delay_calls; return 0; }
static int sceKernelSetEventFlag(SceUID ev, uint32_t bits) {
    (void)bits;
    if (ev == writer_wake_ev) ++wake_signals;
    return 0;
}
static int sceKernelClearEventFlag(SceUID ev, uint32_t bits) { (void)ev;(void)bits; return 0; }
static int async_log_drain_one_pass(int stopping, int *out_did_work, int *out_io_error);
static int sceKernelWaitEventFlag(SceUID ev, uint32_t bits, uint32_t mode, void *out, SceUInt *to) {
    (void)bits;(void)mode;(void)out;(void)to;
    assert(log_sema_held == 0);
    if (ev == writer_done_ev) {
        ++done_waits;
        int did = 0, err = 0;
        for (int guard = 0; guard < 16; ++guard) {
            async_log_drain_one_pass(0, &did, &err);
            assert(err == 0);
            if (!did) break;
        }
    }
    return 0;
}

static SceUID sceIoOpen(const char *path, int flags, int mode) {
    assert(log_sema_held == 0 && ms_io_held > 0);
    return open(path, flags, mode);
}
static int sceIoWrite(SceUID fd, const void *data, SceSize size) {
    assert(log_sema_held == 0 && ms_io_held > 0);
    assert(size <= PSP_ASYNC_LOG_CHUNK_BYTES);
    return (int)write(fd, data, size);
}
static int sceIoClose(SceUID fd) {
    assert(log_sema_held == 0 && ms_io_held > 0);
    return close(fd);
}
'''
        main = r'''
int main(void) {
    uint8_t *fmem = (uint8_t *)malloc(2u * PSP_ASYNC_LOG_BUF_BYTES);
    uint8_t *lmem = (uint8_t *)malloc(2u * PSP_ASYNC_LOG_BUF_BYTES);
    assert(fmem && lmem);
    psp_async_log_init(&async_ch[BFBB_LOG_CHAN_FRAMES], fmem, fmem + PSP_ASYNC_LOG_BUF_BYTES, PSP_ASYNC_LOG_BUF_BYTES);
    psp_async_log_init(&async_ch[BFBB_LOG_CHAN_LOG], lmem, lmem + PSP_ASYNC_LOG_BUF_BYTES, PSP_ASYNC_LOG_BUF_BYTES);

    log_fd = open("diagnostic.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    frames_fd = open("frames.csv", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    assert(log_fd >= 0 && frames_fd >= 0);

    /* 1. gameplay_log_defer == 0: platform_log flushes synchronously (crash-safety). */
    gameplay_log_defer = 0;
    done_waits = 0;
    platform_log("startup-line-1");
    assert(done_waits >= 1 && ms_io_writes >= 1);

    /* 2. gameplay_log_defer == 1: push > 20 KiB of diagnostic.log AND > 40 KiB of frames.csv
       with ZERO EV_DONE waits on main! */
    gameplay_log_defer = 1;
    done_waits = 0;
    BfbbMemory mem = { 1024, 2048, 40000000, 38000000 };
    BfbbFrameEffects fx;
    memset(&fx, 0, sizeof(fx));
    fx.world_us = 1234;
    fx.skin_us = 567;
    for (unsigned f = 1; f <= 400; ++f) {
        platform_frame_log_effects(f, 33333, 18000, 30, mem, &fx);
        if (f % 10 == 0) {
            platform_log("Stage 3 GU frame=%u payload=0123456789abcdef0123456789abcdef0123456789abcdef", f);
        }
        /* Periodically run writer pass as bfbb_flog would concurrently. */
        if (f % 4 == 0) {
            int did = 0, err = 0;
            async_log_drain_one_pass(0, &did, &err);
            assert(err == 0);
        }
    }
    assert(done_waits == 0);
    assert(async_ch[BFBB_LOG_CHAN_FRAMES].dropped_rows == 0u);
    assert(async_ch[BFBB_LOG_CHAN_LOG].dropped_rows == 0u);
    assert(ms_io_writes > 0u);
    assert(delay_calls > 0);

    /* Final shutdown drain writes all remaining buffered rows. */
    for (int guard = 0; guard < 32; ++guard) {
        int did = 0, err = 0;
        async_log_drain_one_pass(1, &did, &err);
        assert(err == 0);
        if (!did) break;
    }
    assert(psp_async_log_has_pending(&async_ch[BFBB_LOG_CHAN_FRAMES], 1) == 0);
    assert(psp_async_log_has_pending(&async_ch[BFBB_LOG_CHAN_LOG], 1) == 0);

    close(frames_fd);
    close(log_fd);

    /* Count lines in frames.csv (must be all 400 rows intact!). */
    FILE *fp = fopen("frames.csv", "r");
    assert(fp);
    char line[512];
    unsigned rows = 0;
    while (fgets(line, sizeof(line), fp)) {
        ++rows;
        if (rows == 400) assert(strstr(line, "400,33333,18000,30,1024,2048,40000000,38000000,") != NULL);
    }
    fclose(fp);
    assert(rows == 400u);

    free(fmem);
    free(lmem);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "plat_async.c", Path(tmp) / "plat_async"
            # Forward-declare async_log_drain_one_pass already in fixture; avoid duplicate warning by removing redundant prototype?
            # Actually C99 allows matching static forward declarations.
            # Notice async_log_drain_one_pass in platform.c returns void, so match signature!
            fixture_fixed = fixture.replace(
                "static int async_log_drain_one_pass(int stopping, int *out_did_work, int *out_io_error);",
                "static void async_log_drain_one_pass(int stopping, int *out_did_work, int *out_io_error);",
            )
            path.write_text(fixture_fixed + core_code + frame_code + main, encoding="utf-8")
            subprocess.run(
                ["gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-function",
                 "-fsanitize=address,undefined",
                 "-I", str(ROOT / "src/platform"),
                 "-I", str(ROOT / "src/platform/psp"),
                 str(path), "-o", str(exe)],
                check=True, capture_output=True, text=True,
            )
            res = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)


if __name__ == "__main__":
    unittest.main()
