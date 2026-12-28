"""Exercise the production power callback without changing host power settings."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class PowerResumeTests(unittest.TestCase):
    def test_hold_does_not_suspend_and_resume_is_published_after_completion(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/platform/psp/platform.c").read_text()
        code = source[source.index("static void power_poll_resuming_fallback("):source.index("static int callbacks(")]
        fixture = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#define PSP_POWER_CB_HOLD_SWITCH 0x40000000
#define PSP_POWER_CB_STANDBY 0x00080000
#define PSP_POWER_CB_RESUME_COMPLETE 0x00040000
#define PSP_POWER_CB_RESUMING 0x00020000
#define PSP_POWER_CB_SUSPENDING 0x00010000
static volatile int power_suspended;
static volatile int power_resuming;
static volatile uint32_t power_resuming_since_us_lo;
static volatile unsigned resume_generation;
static volatile unsigned power_fallback_resumes;
static int suspend_hook_calls;
static int ge_suspend_hook_calls;
static void test_suspend_hook(void) { ++suspend_hook_calls; }
static void test_ge_suspend_hook(void) { ++ge_suspend_hook_calls; }
static void (* volatile power_suspend_hook)(void) = test_suspend_hook;
static void (* volatile power_ge_suspend_hook)(void) = test_ge_suspend_hook;
typedef struct { uint32_t flags; unsigned gen; } PowerEvent;
static PowerEvent power_events[16];
static volatile unsigned power_event_head, power_event_tail;
static uint32_t g_fake_time_us = 1000u;
static uint32_t sceKernelGetSystemTimeLow(void) { return g_fake_time_us; }
'''
        main = r'''
int main(void) {
 power_callback(0,PSP_POWER_CB_HOLD_SWITCH,0);
 assert(!power_suspended && resume_generation==0 && suspend_hook_calls==0 && ge_suspend_hook_calls==0);
 power_callback(0,PSP_POWER_CB_SUSPENDING,0);assert(power_suspended && suspend_hook_calls==1 && ge_suspend_hook_calls==1);
 power_callback(0,PSP_POWER_CB_RESUMING,0);assert(power_suspended && resume_generation==0);
 power_callback(0,PSP_POWER_CB_RESUME_COMPLETE,0);assert(!power_suspended && resume_generation==1);
 power_callback(0,PSP_POWER_CB_STANDBY,0);assert(power_suspended && suspend_hook_calls==2 && ge_suspend_hook_calls==2);
 power_callback(0,PSP_POWER_CB_RESUME_COMPLETE,0);assert(!power_suspended && resume_generation==2);
 power_callback(0,PSP_POWER_CB_HOLD_SWITCH,0);assert(!power_suspended && resume_generation==2 && suspend_hook_calls==2 && ge_suspend_hook_calls==2);
 /* Fallback resume when RESUME_COMPLETE is never delivered (single-writer callbacks thread). */
 g_fake_time_us = 0xFFFF0000u;
 power_callback(0,PSP_POWER_CB_SUSPENDING,0);assert(power_suspended && suspend_hook_calls==3 && ge_suspend_hook_calls==3);
 power_callback(0,PSP_POWER_CB_RESUMING,0);assert(power_suspended && power_resuming);
 g_fake_time_us += 1000000u; /* wraps 32-bit cleanly, only 1s elapsed */
 power_poll_resuming_fallback();assert(power_suspended && resume_generation==2);
 g_fake_time_us += 1100000u; /* 2.1s elapsed -> fallback wakes */
 power_poll_resuming_fallback();assert(!power_suspended && !power_resuming && resume_generation==3 && power_fallback_resumes==1);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "power.c", Path(tmp) / "power"
            path.write_text(fixture + code + main)
            subprocess.run(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            str(path), "-o", str(exe)], check=True, capture_output=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_diagnostic_logs_reopen_after_resume_complete(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/platform/psp/platform.c").read_text()
        reopen_and_log_code = source[source.index("static void platform_log_lock("):source.index("static int ark_clock_valid(")]
        fixture = r'''
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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
static volatile int power_suspended;
static volatile unsigned resume_generation;
static volatile unsigned power_fallback_resumes;
static unsigned logged_resume_generation;
typedef struct { uint32_t flags; unsigned gen; } PowerEvent;
static PowerEvent power_events[16];
static volatile unsigned power_event_head, power_event_tail;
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
static unsigned ms_io_writes = 0;
static int log_sema_held = 0;
static int ms_io_lock_depth = 0;
static int wait_ms_ready_calls = 0;
static int io_op_seq = 0;
static int close_log_seq = 0, close_frames_seq = 0;
static int open_log_seq = 0, open_frames_seq = 0;
static uint64_t g_now_us = 1000u;
static uint64_t platform_time_us(void) { g_now_us += 100u; return g_now_us; }
static void platform_fpu_thread_init(uint32_t *a, uint32_t *b) { (void)a; (void)b; }
static void platform_ms_io_lock(void) { assert(log_sema_held == 0); ++ms_io_lock_depth; }
static void platform_ms_io_unlock(void) { assert(ms_io_lock_depth > 0); --ms_io_lock_depth; }
static int platform_wait_ms_ready_ex(unsigned ms, int allow_stopping) { (void)ms; (void)allow_stopping; assert(log_sema_held == 0); ++wait_ms_ready_calls; return 1; }
static int platform_wait_ms_ready(unsigned ms) { return platform_wait_ms_ready_ex(ms, 0); }
static int sceKernelWaitSema(SceUID id, int c, void *t) { (void)id;(void)c;(void)t; assert(log_sema_held == 0); log_sema_held = 1; return 0; }
static int sceKernelSignalSema(SceUID id, int c) { (void)id;(void)c; assert(log_sema_held == 1); log_sema_held = 0; return 0; }
static int sceKernelDelayThread(unsigned us) { (void)us; assert(log_sema_held == 0); return 0; }
static int sceKernelSetEventFlag(SceUID ev, uint32_t bits) { (void)ev;(void)bits; return 0; }
static int sceKernelClearEventFlag(SceUID ev, uint32_t bits) { (void)ev;(void)bits; return 0; }
static void async_log_drain_one_pass(int stopping, int *out_did_work, int *out_io_error);
static int sceKernelWaitEventFlag(SceUID ev, uint32_t bits, uint32_t mode, void *out, SceUInt *to) {
    (void)bits;(void)mode;(void)out;(void)to;
    assert(log_sema_held == 0);
    if (ev == writer_done_ev) {
        int did = 0, err = 0;
        for (int g = 0; g < 16; ++g) {
            async_log_drain_one_pass(0, &did, &err);
            assert(err == 0);
            if (!did) break;
        }
    }
    return 0;
}
static SceUID sceIoOpen(const char *path, int flags, int mode) {
    assert(log_sema_held == 0 && ms_io_lock_depth > 0);
    ++io_op_seq;
    if (!strcmp(path, "diagnostic.log")) open_log_seq = io_op_seq;
    if (!strcmp(path, "frames.csv")) open_frames_seq = io_op_seq;
    return open(path, flags, mode);
}
static int sceIoWrite(SceUID fd, const void *buf, SceSize n) {
    assert(log_sema_held == 0 && ms_io_lock_depth > 0);
    return (int)write(fd, buf, n);
}
static int sceIoClose(SceUID fd) {
    assert(log_sema_held == 0 && ms_io_lock_depth > 0);
    ++io_op_seq;
    if (fd == log_fd) close_log_seq = io_op_seq;
    if (fd == frames_fd) close_frames_seq = io_op_seq;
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

    platform_log("before-sleep");
    gameplay_log_defer = 1;
    power_suspended = 1;
    platform_log("during-sleep-ignored");
    power_events[0].flags = 0x000100D3u;
    power_events[0].gen = 0u;
    power_events[1].flags = 0x000400D3u;
    power_events[1].gen = 1u;
    power_event_head = 2u;
    ++resume_generation;
    power_suspended = 0;
    platform_log("after-resume");
    assert(ms_io_lock_depth == 0 && log_sema_held == 0);
    assert(wait_ms_ready_calls >= 1);
    assert(fd_closed_gen == 1u && fd_resume_gen == 1u);
    /* Wave-2 C7: both stale FDs closed strictly BEFORE any reopen! */
    assert(close_log_seq > 0 && close_frames_seq > 0);
    assert(close_log_seq < open_log_seq && close_frames_seq < open_log_seq);
    assert(close_log_seq < open_frames_seq && close_frames_seq < open_frames_seq);
    assert(ms_io_writes >= 2u);
    /* Reopened header + power events must already be flushed to disk even with gameplay_log_defer=1. */
    FILE *mid = fopen("diagnostic.log", "r");
    assert(mid);
    char midbuf[1024];
    size_t mn = fread(midbuf, 1, sizeof(midbuf) - 1, mid);
    midbuf[mn] = '\0';
    fclose(mid);
    assert(strstr(midbuf, "power: reopened diagnostic logs after resume gen=1") != NULL);
    assert(strstr(midbuf, "power: cb flags=0x000100D3 gen=0") != NULL);
    assert(strstr(midbuf, "power: cb flags=0x000400D3 gen=1") != NULL);
    close(frames_fd);
    close(log_fd);

    FILE *check = fopen("diagnostic.log", "r");
    assert(check);
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, check);
    buf[n] = '\0';
    fclose(check);
    assert(strstr(buf, "before-sleep") != NULL);
    assert(strstr(buf, "during-sleep-ignored") == NULL);
    assert(strstr(buf, "power: reopened diagnostic logs after resume gen=1") != NULL);
    assert(strstr(buf, "after-resume") != NULL);
    free(fmem);
    free(lmem);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "reopen.c", Path(tmp) / "reopen"
            path.write_text(fixture + reopen_and_log_code + main)
            subprocess.run(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                            "-fsanitize=address,undefined",
                            "-I", str(root / "src/platform/psp"),
                            str(path), "-o", str(exe)], check=True, capture_output=True, text=True)
            result = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_prev_log_rotation_and_home_exit_watchdog(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/platform/psp/platform.c").read_text()
        cb_code = source[source.index("static int callbacks("):source.index("static void platform_rotate_prev_log(")]
        rot_code = source[source.index("static void platform_rotate_prev_log("):source.index("static void platform_log_lock(")]
        fixture = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psp_async_log.h"
typedef unsigned SceSize;
typedef unsigned SceUInt;
typedef int SceUID;
#define BFBB_LOG_CHAN_FRAMES 0
#define BFBB_LOG_CHAN_LOG    1
#define BFBB_LOG_EV_WORK     (1u << 0)
#define BFBB_LOG_EV_FLUSH    (1u << 1)
#define BFBB_LOG_EV_STOP     (1u << 2)
#define BFBB_LOG_EV_DONE     (1u << 3)
static void platform_fpu_thread_init(uint32_t *a, uint32_t *b) { (void)a; (void)b; }
static volatile int running = 1;
static volatile int shutdown_started = 0;
static volatile int power_suspended = 0;
static int diagnostics_enabled = 1;
static int suspend_hook_calls = 0;
static int suspend_before_exit = 0;
static void test_watchdog_suspend_hook(void) { ++suspend_hook_calls; }
static void (* volatile power_suspend_hook)(void) = test_watchdog_suspend_hook;
static int power_callback_id = -1, power_callback_slot = -1;
static PspAsyncLogChan async_ch[2];
static SceUID log_sema = 1;
static SceUID writer_thread = 7;
static SceUID writer_wake_ev = 9;
static volatile int writer_stop = 0;
static int sema_free = 1;
static uint32_t wake_ev_bits = 0;
static int writer_wait_calls = 0;
static SceUInt writer_wait_timeout = 0;
static int exit_game_calls = 0;
static int exit_callback(int a, int b, void *c) { (void)a;(void)b;(void)c; running = 0; return 0; }
static int power_callback(int a, int b, void *c) { (void)a;(void)b;(void)c; return 0; }
static void power_poll_resuming_fallback(void) {}
static int sceKernelCreateCallback(const char *n, int (*fn)(int,int,void*), void *p) { (void)n;(void)fn;(void)p; return 1; }
static int sceKernelRegisterExitCallback(int id) { (void)id; return 0; }
static int scePowerRegisterCallback(int slot, int id) { (void)slot;(void)id; return 0; }
static int sceKernelDelayThreadCB(unsigned us) { (void)us; running = 0; return 0; }
static int sceKernelDelayThread(unsigned us) { (void)us; return 0; }
static int sceKernelPollSema(SceUID id, int c) { (void)id;(void)c; if (!sema_free) return -1; sema_free = 0; return 0; }
static int sceKernelSignalSema(SceUID id, int c) { (void)id;(void)c; sema_free = 1; return 0; }
static int sceKernelSetEventFlag(SceUID ev, uint32_t bits) {
    assert(ev == writer_wake_ev);
    wake_ev_bits |= bits;
    return 0;
}
static int sceKernelWaitThreadEnd(SceUID th, SceUInt *timeout) {
    assert(th == writer_thread && timeout != NULL);
    ++writer_wait_calls;
    writer_wait_timeout = *timeout;
    /* Simulate bfbb_flog draining queued watchdog message to diagnostic.log. */
    FILE *f = fopen("diagnostic.log", "w");
    assert(f);
    PspAsyncLogChunk chunk;
    while (psp_async_log_begin_chunk(&async_ch[BFBB_LOG_CHAN_LOG], PSP_ASYNC_LOG_CHUNK_BYTES, 1, &chunk)) {
        assert(fwrite(chunk.ptr, 1, chunk.len, f) == chunk.len);
        psp_async_log_finish_chunk(&async_ch[BFBB_LOG_CHAN_LOG], chunk.slot, (int32_t)chunk.len, 10u, NULL, NULL);
    }
    fclose(f);
    return 0;
}
static void sceKernelExitGame(void) {
    if (power_suspended && suspend_hook_calls > 0) suspend_before_exit = 1;
    ++exit_game_calls;
}
'''
        main = r'''
int main(void) {
    uint8_t *lmem = (uint8_t *)malloc(2u * PSP_ASYNC_LOG_BUF_BYTES);
    assert(lmem);
    psp_async_log_init(&async_ch[BFBB_LOG_CHAN_LOG], lmem, lmem + PSP_ASYNC_LOG_BUF_BYTES, PSP_ASYNC_LOG_BUF_BYTES);

    FILE *old = fopen("diagnostic.log", "w");
    assert(old);
    fputs("old-session-line\n", old);
    fclose(old);
    platform_rotate_prev_log();
    FILE *prev = fopen("diagnostic.prev.log", "r");
    assert(prev);
    char buf[256] = {0};
    assert(fread(buf, 1, sizeof(buf) - 1, prev) > 0);
    fclose(prev);
    assert(strstr(buf, "old-session-line") != NULL);

    /* Case 1: stuck main thread after HOME -> watchdog logs via async chan, stops writer (500ms),
       quiesces ME/audio, and forces sceKernelExitGame. */
    running = 1; shutdown_started = 0; power_suspended = 0;
    writer_stop = 0; wake_ev_bits = 0; writer_wait_calls = 0; writer_wait_timeout = 0;
    suspend_hook_calls = 0; suspend_before_exit = 0; exit_game_calls = 0; sema_free = 1;
    callbacks(0, NULL);
    assert(exit_game_calls == 1 && power_suspended == 1 && suspend_hook_calls == 1 && suspend_before_exit == 1);
    assert(writer_stop == 1 && (wake_ev_bits & (BFBB_LOG_EV_STOP | BFBB_LOG_EV_FLUSH)) == (BFBB_LOG_EV_STOP | BFBB_LOG_EV_FLUSH));
    assert(writer_wait_calls == 1 && writer_wait_timeout == 500000U && sema_free == 1);
    FILE *wd = fopen("diagnostic.log", "r");
    assert(wd);
    memset(buf, 0, sizeof(buf));
    assert(fread(buf, 1, sizeof(buf) - 1, wd) > 0);
    fclose(wd);
    assert(strstr(buf, "exit watchdog:") != NULL);

    /* Case 2: normal shutdown already started -> watchdog does not force exit or stop writer. */
    running = 1; shutdown_started = 1; power_suspended = 0;
    writer_stop = 0; wake_ev_bits = 0; writer_wait_calls = 0;
    suspend_hook_calls = 0; suspend_before_exit = 0; exit_game_calls = 0;
    callbacks(0, NULL);
    assert(exit_game_calls == 0 && power_suspended == 0 && suspend_hook_calls == 0 && writer_wait_calls == 0);
    free(lmem);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "watchdog.c", Path(tmp) / "watchdog"
            path.write_text(fixture + cb_code + rot_code + main)
            subprocess.run(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined",
                            "-I", str(root / "src/platform/psp"),
                            str(path), "-o", str(exe)], check=True, capture_output=True, text=True)
            result = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
