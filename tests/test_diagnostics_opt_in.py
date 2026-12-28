"""Host C99 + ASan/UBSan tests for opt-in diagnostics.txt logging in platform.c."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DiagnosticsOptInTests(unittest.TestCase):
    def test_player_vs_developer_vs_csv_off_asan(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")

        plat = (ROOT / "src/platform/psp/platform.c").read_text(encoding="utf-8")
        # Confirm real opt-in gate and guard statements exist in platform.c.
        self.assertIn('fopen("diagnostics.txt", "rb")', plat)
        self.assertIn("if (!diagnostics_enabled || power_suspended) return;", plat)

        core_code = plat[plat.index("static void platform_log_lock("):plat.index("static int ark_clock_valid(")]
        init_code = plat[plat.index('__attribute__((optimize("Os"))) int platform_init(void)'):
                         plat.index("int platform_running(void)")]
        frame_code = plat[plat.index("int platform_frame_effects_enabled("):]

        fixture = r'''
#define _POSIX_C_SOURCE 200809L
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
#include "psp_small_pool.h"

typedef int SceUID;
typedef unsigned SceSize;
typedef unsigned SceUInt;
#define BFBB_CPU_MHZ 333
#define PSP_O_WRONLY O_WRONLY
#define PSP_O_CREAT  O_CREAT
#define PSP_O_TRUNC  O_TRUNC
#define PSP_O_APPEND O_APPEND
#define PSP_EVENT_WAITOR 1
#define PSP_EVENT_WAITCLEAR 0x20
#define PSP_EVENT_WAITMULTIPLE 0x200
#define PSP_THREAD_ATTR_USER 0x80000000u
#define PSP_CTRL_MODE_ANALOG 1

#define BFBB_LOG_CHAN_FRAMES 0
#define BFBB_LOG_CHAN_LOG    1
#define BFBB_LOG_EV_WORK     (1u << 0)
#define BFBB_LOG_EV_FLUSH    (1u << 1)
#define BFBB_LOG_EV_STOP     (1u << 2)
#define BFBB_LOG_EV_DONE     (1u << 3)

typedef union __attribute__((aligned(16))) {
    struct { size_t size; } allocation;
    unsigned char alignment[16];
    long double natural_alignment;
} AllocationHeader;

static volatile int running = 1;
static volatile int shutdown_started = 0;
static int callback_thread = -1;
static int power_callback_id = -1, power_callback_slot = -1;
static volatile int power_suspended = 0;
static volatile int power_resuming = 0;
static volatile uint32_t power_resuming_since_us_lo = 0;
static volatile unsigned resume_generation = 0;
static volatile unsigned power_fallback_resumes = 0;
static unsigned logged_resume_generation = 0;
typedef struct { uint32_t flags; unsigned gen; } PowerEvent;
static PowerEvent power_events[16];
static volatile unsigned power_event_head = 0, power_event_tail = 0;
static PspAsyncLogChan async_ch[2];
static uint8_t *frames_buf_mem = NULL;
static uint8_t *log_buf_mem = NULL;
static SceUID writer_thread = -1;
static SceUID writer_wake_ev = -1;
static SceUID writer_done_ev = -1;
static volatile int writer_stop = 0;
static volatile int writer_exited = 0;
static volatile int writer_io_healthy = 1;
static SceUID frames_fd = -1;
static SceUID log_fd = -1;
static char log_file_path[256] = "diagnostic.log";
static char frames_file_path[256] = "frames.csv";
static unsigned fd_resume_gen = 0;
static unsigned fd_closed_gen = 0;
static int diagnostics_enabled = 0;
static int frames_disabled = 1;
static int gameplay_log_defer = 0;
static int frame_effects_enabled = 0;
static SceUID log_sema = -1;
static SceUID ms_io_sema = -1;
static SceUID pool_sema = -1;
static PspSmallPool small_pool;
static void *small_pool_backing = NULL;
static volatile SceUID ms_io_owner = -1;
static volatile int ms_io_depth = 0;
static int ms_ioctl_supported = 0;
static unsigned ms_io_reads = 0, ms_io_writes = 0, ms_io_dcache_flushes = 0, ms_io_ioctls = 0;
static uint64_t ms_io_bytes_read = 0;
static size_t tracked_live = 0, tracked_peak = 0;
int sce_newlib_heap_kb_size = 40960;

static int g_next_id = 10;
static int g_flog_threads_created = 0;
static int g_log_semas_created = 0;
static int g_evflags_created = 0;
static int g_clock_log_calls = 0;
static int g_io_opens = 0;
static size_t g_malloc_calls = 0;
static size_t g_malloc_bytes = 0;

static void *tracked_malloc(size_t n) {
    ++g_malloc_calls;
    g_malloc_bytes += n;
    return malloc(n);
}
#define malloc(n) tracked_malloc(n)

uint64_t platform_time_us(void) { static uint64_t t = 1000u; t += 100u; return t; }
void platform_fpu_thread_init(uint32_t *a, uint32_t *b) { (void)a; (void)b; }
static void platform_log_clocks(const char *phase) { (void)phase; ++g_clock_log_calls; }
static int platform_configure_clock(void) { return 0; }
static int callbacks(SceSize a, void *p) { (void)a; (void)p; return 0; }
static void *memalign(size_t align, size_t size) {
    void *p = NULL;
    if (posix_memalign(&p, align, size) != 0) return NULL;
    return p;
}
static void platform_rotate_prev_log(void) {
    FILE *prev = fopen("diagnostic.log", "rb");
    if (!prev) return;
    fclose(prev);
    remove("diagnostic.prev.log");
    rename("diagnostic.log", "diagnostic.prev.log");
}

void platform_ms_io_lock(void) {}
void platform_ms_io_unlock(void) {}
static int platform_wait_ms_ready_ex(unsigned max_wait_ms, int allow_stopping) {
    (void)max_wait_ms; (void)allow_stopping; return 1;
}
static SceUID sceKernelCreateSema(const char *name, int attr, int init, int max, void *opt) {
    (void)attr; (void)init; (void)max; (void)opt;
    if (strcmp(name, "BFBB log") == 0) ++g_log_semas_created;
    return ++g_next_id;
}
static int sceKernelDeleteSema(SceUID id) { (void)id; return 0; }
static int sceKernelWaitSema(SceUID id, int c, void *t) { (void)id; (void)c; (void)t; return 0; }
static int sceKernelSignalSema(SceUID id, int c) { (void)id; (void)c; return 0; }
static SceUID sceKernelCreateEventFlag(const char *n, int a, int b, void *o) {
    (void)n; (void)a; (void)b; (void)o; ++g_evflags_created; return ++g_next_id;
}
static int sceKernelDeleteEventFlag(SceUID id) { (void)id; return 0; }
static int sceKernelSetEventFlag(SceUID id, uint32_t bits) { (void)id; (void)bits; return 0; }
static int sceKernelClearEventFlag(SceUID id, uint32_t bits) { (void)id; (void)bits; return 0; }
static void async_log_drain_one_pass(int stopping, int *out_did_work, int *out_io_error);
static int sceKernelWaitEventFlag(SceUID id, uint32_t bits, uint32_t mode, void *out, SceUInt *to) {
    (void)bits; (void)mode; (void)out; (void)to;
    if (id == writer_done_ev) {
        int did = 0, err = 0;
        for (int g = 0; g < 16; ++g) {
            async_log_drain_one_pass(0, &did, &err);
            assert(err == 0);
            if (!did) break;
        }
    }
    return 0;
}
static SceUID sceKernelCreateThread(const char *name, int (*fn)(SceSize, void*), int prio, int stack, unsigned attr, void *opt) {
    (void)fn; (void)prio; (void)stack; (void)attr; (void)opt;
    if (strcmp(name, "bfbb_flog") == 0) ++g_flog_threads_created;
    return ++g_next_id;
}
static int sceKernelStartThread(SceUID id, SceSize args, void *argp) { (void)id; (void)args; (void)argp; return 0; }
static int sceKernelWaitThreadEnd(SceUID id, SceUInt *to) {
    (void)to;
    if (id == writer_thread) {
        int did = 0, err = 0;
        for (int g = 0; g < 16; ++g) {
            async_log_drain_one_pass(1, &did, &err);
            assert(err == 0);
            if (!did) break;
        }
        writer_exited = 1;
    }
    return 0;
}
static int sceKernelTerminateDeleteThread(SceUID id) { (void)id; return 0; }
static int sceKernelDeleteThread(SceUID id) { (void)id; return 0; }
static int sceKernelDelayThread(unsigned us) { (void)us; return 0; }
static int scePowerUnregisterCallback(int slot) { (void)slot; return 0; }
static int sceKernelDeleteCallback(int id) { (void)id; return 0; }
static int sceCtrlSetSamplingCycle(int c) { (void)c; return 0; }
static int sceCtrlSetSamplingMode(int m) { (void)m; return 0; }
static SceUID sceIoOpen(const char *path, int flags, int mode) {
    ++g_io_opens;
    return open(path, flags, mode);
}
static int sceIoWrite(SceUID fd, const void *data, SceSize size) { return (int)write(fd, data, size); }
static int sceIoClose(SceUID fd) { return close(fd); }
'''
        main = r'''
static int file_exists(const char *name) {
    FILE *f = fopen(name, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *mode = argv[1];
    assert(platform_init() >= 0);

    BfbbMemory mem = { 512, 1024, 30000000, 29000000 };
    platform_log("hello mode=%s", mode);
    platform_frame_log_effects(0, 33333, 15000, 10, mem, NULL);
    platform_flush_logs();

    if (strcmp(mode, "player") == 0) {
        assert(diagnostics_enabled == 0);
        assert(frames_disabled == 1);
        assert(log_buf_mem == NULL && frames_buf_mem == NULL);
        assert(log_fd == -1 && frames_fd == -1);
        assert(writer_thread == -1 && log_sema == -1 && writer_wake_ev == -1 && writer_done_ev == -1);
        assert(g_flog_threads_created == 0);
        assert(g_log_semas_created == 0);
        assert(g_evflags_created == 0);
        assert(g_io_opens == 0);
        assert(g_malloc_calls == 0 && g_malloc_bytes == 0);
        assert(g_clock_log_calls == 0);
        platform_shutdown();
        assert(!file_exists("diagnostic.log"));
        assert(!file_exists("diagnostic.prev.log"));
        assert(!file_exists("frames.csv"));
    } else if (strcmp(mode, "dev") == 0) {
        assert(diagnostics_enabled == 1);
        assert(frames_disabled == 0);
        assert(log_buf_mem != NULL && frames_buf_mem != NULL);
        assert(log_fd >= 0 && frames_fd >= 0);
        assert(g_flog_threads_created == 1);
        assert(g_log_semas_created == 1);
        assert(g_evflags_created == 2);
        assert(g_malloc_calls == 2);
        assert(g_malloc_bytes == 4u * PSP_ASYNC_LOG_BUF_BYTES);
        assert(g_clock_log_calls >= 1);
        platform_shutdown();
        assert(file_exists("diagnostic.log"));
        assert(file_exists("frames.csv"));
        assert(log_buf_mem == NULL && frames_buf_mem == NULL);
    } else if (strcmp(mode, "dev-nocsv") == 0) {
        assert(diagnostics_enabled == 1);
        assert(frames_disabled == 1);
        assert(log_buf_mem != NULL && frames_buf_mem == NULL);
        assert(log_fd >= 0 && frames_fd == -1);
        assert(g_flog_threads_created == 1);
        assert(g_malloc_calls == 1);
        assert(g_malloc_bytes == 2u * PSP_ASYNC_LOG_BUF_BYTES);
        platform_shutdown();
        assert(file_exists("diagnostic.log"));
        assert(!file_exists("frames.csv"));
        assert(log_buf_mem == NULL);
    } else {
        return 2;
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / "diag_opt_in.c"
            exe = Path(tmp) / "diag_opt_in"
            src_path.write_text(fixture + core_code + init_code + frame_code + main, encoding="utf-8")
            subprocess.run(
                ["gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-function",
                 "-fsanitize=address,undefined",
                 "-I", str(ROOT / "src/platform"),
                 "-I", str(ROOT / "src/platform/psp"),
                 str(src_path), "-o", str(exe)],
                check=True, capture_output=True, text=True,
            )

            # Mode 1: Player Mode (default, no marker files)
            d_player = Path(tmp) / "player"
            d_player.mkdir()
            (d_player / "small-pool-off.txt").write_text("1\n", encoding="utf-8")
            res = subprocess.run([str(exe), "player"], cwd=d_player, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)

            # Mode 2: Developer Mode (diagnostics.txt present)
            d_dev = Path(tmp) / "dev"
            d_dev.mkdir()
            (d_dev / "small-pool-off.txt").write_text("1\n", encoding="utf-8")
            (d_dev / "diagnostics.txt").write_text("1\n", encoding="utf-8")
            res = subprocess.run([str(exe), "dev"], cwd=d_dev, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("hello mode=dev", (d_dev / "diagnostic.log").read_text(encoding="utf-8"))
            self.assertIn("frame,interval_us,cpu_us", (d_dev / "frames.csv").read_text(encoding="utf-8"))

            # Mode 3: Developer Mode + frames-csv-off.txt
            d_nocsv = Path(tmp) / "dev-nocsv"
            d_nocsv.mkdir()
            (d_nocsv / "small-pool-off.txt").write_text("1\n", encoding="utf-8")
            (d_nocsv / "diagnostics.txt").write_text("1\n", encoding="utf-8")
            (d_nocsv / "frames-csv-off.txt").write_text("1\n", encoding="utf-8")
            res = subprocess.run([str(exe), "dev-nocsv"], cwd=d_nocsv, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("hello mode=dev-nocsv", (d_nocsv / "diagnostic.log").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
