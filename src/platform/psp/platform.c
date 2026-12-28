#include "platform.h"
#include "psp_small_pool.h"
#include "psp_async_log.h"

#include <pspkernel.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspiofilemgr.h>
#include <stdarg.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef BFBB_CPU_MHZ
#define BFBB_CPU_MHZ 333
#endif
#if BFBB_CPU_MHZ != 333 && BFBB_CPU_MHZ != 383
#error Unsupported BFBB CPU profile
#endif
#include <systemctrl.h>

static volatile int running = 1;
static volatile int shutdown_started = 0;
static int callback_thread = -1;
static int power_callback_id = -1, power_callback_slot = -1;
static volatile int power_suspended;
static volatile int power_resuming;
static volatile uint32_t power_resuming_since_us_lo;
static volatile unsigned resume_generation;
static volatile unsigned power_fallback_resumes;
static void (* volatile power_suspend_hook)(void);
static void (* volatile power_ge_suspend_hook)(void);
static unsigned logged_resume_generation;
typedef struct { uint32_t flags; unsigned gen; } PowerEvent;
static PowerEvent power_events[16];
static volatile unsigned power_event_head, power_event_tail;
static uint32_t previous_buttons;
#define BFBB_LOG_CHAN_FRAMES 0
#define BFBB_LOG_CHAN_LOG    1
#define BFBB_LOG_EV_WORK     (1u << 0)
#define BFBB_LOG_EV_FLUSH    (1u << 1)
#define BFBB_LOG_EV_STOP     (1u << 2)
#define BFBB_LOG_EV_DONE     (1u << 3)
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
static int frame_effects_enabled;
static SceUID log_sema = -1;
static SceUID ms_io_sema = -1;
static SceUID pool_sema = -1;
static PspSmallPool small_pool;
static void *small_pool_backing = NULL;
static volatile SceUID ms_io_owner = -1;
static volatile int ms_io_depth = 0;
static int ms_ioctl_supported = 0;
static unsigned ms_io_reads, ms_io_writes, ms_io_dcache_flushes, ms_io_ioctls;
static uint64_t ms_io_bytes_read;
static size_t tracked_live, tracked_peak;
typedef struct { uint64_t duration; uint32_t buttons; int x, y; } ReplayStep;
static ReplayStep replay_steps[128];
static unsigned replay_count, replay_loop = 128;
static uint64_t replay_start, replay_total, replay_prefix;
static uint32_t replay_previous;
extern int sce_newlib_heap_kb_size;

void platform_input_replay_start(void)
{
    FILE *f = fopen("input-replay.csv", "rb");
    char line[128];
    replay_count = 0;
    replay_loop = 128;
    replay_total = replay_prefix = 0;
    if (!f) return;
    while (fgets(line, sizeof(line), f))
    {
        unsigned long long duration;
        unsigned buttons;
        int x, y;
        if (sscanf(line, "# loop=%u", &replay_loop) == 1) continue;
        if (!strncmp(line, "duration_us,buttons,stick_x,stick_y", 34)) continue;
        if (sscanf(line, "%llu,%x,%d,%d", &duration, &buttons, &x, &y) != 4 ||
            !duration || duration > 120000000ULL || x < -127 || x > 127 ||
            y < -127 || y > 127 || replay_count >= 128)
        {
            replay_count = 0;
            platform_log("InputReplay: invalid script; disabled");
            fclose(f);
            return;
        }
        replay_steps[replay_count].duration = duration;
        replay_steps[replay_count].buttons = buttons;
        replay_steps[replay_count].x = x;
        replay_steps[replay_count++].y = y;
        replay_total += duration;
    }
    fclose(f);
    for (unsigned i = 0; i < replay_count && i < replay_loop; ++i)
        replay_prefix += replay_steps[i].duration;
    replay_start = platform_time_us();
    replay_previous = 0;
    platform_log("InputReplay: start steps=%u loop=%u total_us=%llu; physical input cancels replay",
                 replay_count, replay_loop, (unsigned long long)replay_total);
}

static void apply_input_replay(BfbbInput *input)
{
    if (!replay_count) return;
    if (input->buttons || input->raw_stick_x > 32 || input->raw_stick_x < -32 ||
        input->raw_stick_y > 32 || input->raw_stick_y < -32)
    {
        replay_count = 0;
        platform_log("InputReplay: cancelled by physical input");
        return;
    }
    uint64_t elapsed = platform_time_us() - replay_start;
    if (elapsed >= replay_total)
    {
        if (replay_loop >= replay_count) { replay_count = 0; return; }
        elapsed = replay_prefix + (elapsed - replay_prefix) % (replay_total - replay_prefix);
    }
    for (unsigned i = 0; i < replay_count; ++i)
    {
        if (elapsed >= replay_steps[i].duration) { elapsed -= replay_steps[i].duration; continue; }
        input->buttons = replay_steps[i].buttons;
        input->pressed = input->buttons & ~replay_previous;
        replay_previous = input->buttons;
        input->raw_stick_x = (float)replay_steps[i].x;
        input->raw_stick_y = (float)replay_steps[i].y;
        input->stick_x = input->raw_stick_x / 127.0f;
        input->stick_y = input->raw_stick_y / 127.0f;
        input->exit_requested = (input->buttons & PSP_CTRL_START) != 0;
        input->toggle_pressed = (input->pressed & PSP_CTRL_CROSS) != 0;
        return;
    }
}

/* The union keeps returned allocations aligned to at least 16 bytes on PSP. */
typedef union __attribute__((aligned(16))) {
    struct { size_t size; } allocation;
    unsigned char alignment[16];
    long double natural_alignment;
} AllocationHeader;

static int exit_callback(int a, int b, void *common)
{
    (void)a; (void)b; (void)common;
    running = 0;
    return 0;
}

void platform_fpu_thread_init(uint32_t *before_out, uint32_t *after_out)
{
#ifdef __PSP__
    uint32_t fcr_before = 0, fcr_after = 0;
    __asm__ volatile("cfc1 %0, $31" : "=r"(fcr_before));
    /* Disable hardware FPU traps (Enable/Cause/Flags) and enable flush-to-zero (FS=1). */
    fcr_after = (fcr_before & ~0x0003FFFCu) | 0x01000000u;
    __asm__ volatile("ctc1 %0, $31" : : "r"(fcr_after));
    __asm__ volatile("cfc1 %0, $31" : "=r"(fcr_after));
    if (before_out) *before_out = fcr_before;
    if (after_out) *after_out = fcr_after;
#else
    if (before_out) *before_out = 0;
    if (after_out) *after_out = 0;
#endif
}

void platform_ms_io_lock(void)
{
#ifdef __PSP__
    if (ms_io_sema < 0) return;
    SceUID self = sceKernelGetThreadId();
    if (ms_io_owner == self && ms_io_depth > 0) {
        ++ms_io_depth;
        return;
    }
    SceUInt timeout = 5000000U;
    if (sceKernelWaitSema(ms_io_sema, 1, &timeout) < 0) {
        sceKernelWaitSema(ms_io_sema, 1, NULL);
    }
    ms_io_owner = self;
    ms_io_depth = 1;
    if (!power_suspended && fd_closed_gen != resume_generation) {
        fd_closed_gen = resume_generation;
        if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
        if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
    }
#endif
}

int platform_ms_io_trylock(void)
{
#ifdef __PSP__
    if (ms_io_sema < 0) return 1;
    SceUID self = sceKernelGetThreadId();
    if (ms_io_owner == self && ms_io_depth > 0) {
        ++ms_io_depth;
        return 1;
    }
    if (sceKernelPollSema(ms_io_sema, 1) < 0) {
        return 0;
    }
    ms_io_owner = self;
    ms_io_depth = 1;
    if (!power_suspended && fd_closed_gen != resume_generation) {
        fd_closed_gen = resume_generation;
        if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
        if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
    }
    return 1;
#else
    return 1;
#endif
}

void platform_ms_io_unlock(void)
{
#ifdef __PSP__
    if (ms_io_sema < 0) return;
    if (ms_io_owner != sceKernelGetThreadId() || ms_io_depth <= 0) return;
    if (--ms_io_depth == 0) {
        ms_io_owner = -1;
        sceKernelSignalSema(ms_io_sema, 1);
    }
#endif
}

int platform_ms_read_chunked(int fd, void *dst, size_t size)
{
#ifdef __PSP__
    if (fd < 0 || (!dst && size > 0)) return -1;
    if (size == 0) return 0;
    unsigned char *out = (unsigned char *)dst;
    size_t total = 0;
    const size_t kChunk = 64u * 1024u;
    while (total < size) {
        size_t rem = size - total;
        size_t want = rem > kChunk ? kChunk : rem;
        platform_ms_io_lock();
        /* Invalidate D-cache lines before DMA from Memory Stick to prevent dirty-line writeback corruption. */
        uintptr_t start = (uintptr_t)(out + total) & ~(uintptr_t)63u;
        uintptr_t end = ((uintptr_t)(out + total) + want + 63u) & ~(uintptr_t)63u;
        sceKernelDcacheWritebackInvalidateRange((void *)start, (unsigned int)(end - start));
        ++ms_io_dcache_flushes;
        int got = sceIoRead(fd, out + total, (SceSize)want);
        if (got > 0) {
            ++ms_io_reads;
            ms_io_bytes_read += (uint64_t)got;
        }
        platform_ms_io_unlock();

        if (got < 0) return total > 0 ? (int)total : got;
        if (got == 0) break;
        total += (size_t)got;
        if ((size_t)got < want) break;
        if (total < size) sceKernelDelayThread(1);
    }
    return (int)total;
#else
    (void)fd; (void)dst; (void)size;
    return -1;
#endif
}

int platform_ms_write_chunked(int fd, const void *src, size_t size)
{
#ifdef __PSP__
    if (fd < 0 || (!src && size > 0)) return -1;
    if (size == 0) return 0;
    const unsigned char *in = (const unsigned char *)src;
    size_t total = 0;
    const size_t kChunk = 64u * 1024u;
    while (total < size) {
        size_t rem = size - total;
        size_t want = rem > kChunk ? kChunk : rem;
        platform_ms_io_lock();
        int wrote = sceIoWrite(fd, in + total, (SceSize)want);
        if (wrote > 0) ++ms_io_writes;
        platform_ms_io_unlock();
        if (wrote < 0) return total > 0 ? (int)total : wrote;
        if (wrote == 0) break;
        total += (size_t)wrote;
        if ((size_t)wrote < want) break;
    }
    return (int)total;
#else
    (void)fd; (void)src; (void)size;
    return -1;
#endif
}

static int platform_wait_ms_ready_ex(unsigned max_wait_ms, int allow_stopping)
{
#ifdef __PSP__
    uint32_t waited_ms = 0u;
    for (;;) {
        SceIoStat st;
        int ready = 0;
        if (power_suspended || (!allow_stopping && !running)) return 0;
        platform_ms_io_lock();
        if (sceIoGetstat("ms0:/PSP", &st) >= 0) {
            ready = 1;
        } else {
            SceUID dir = sceIoDopen("ms0:/");
            if (dir >= 0) {
                sceIoDclose(dir);
                ready = 1;
            }
        }
        platform_ms_io_unlock();
        if (ready) return 1;
        if (waited_ms >= max_wait_ms) return 0;
        sceKernelDelayThread(50000u);
        waited_ms += 50u;
    }
#else
    (void)max_wait_ms; (void)allow_stopping;
    return 1;
#endif
}

int platform_wait_ms_ready(unsigned max_wait_ms)
{
    return platform_wait_ms_ready_ex(max_wait_ms, 0);
}

static void power_poll_resuming_fallback(void)
{
    /* Called ONLY from the callbacks() thread (same thread that runs power_callback),
       so there is a single writer with zero races and no sceKernelCpuSuspendIntr(). */
    if (power_suspended && power_resuming) {
        uint32_t now_lo = sceKernelGetSystemTimeLow();
        uint32_t since_lo = power_resuming_since_us_lo;
        if ((uint32_t)(now_lo - since_lo) >= 2000000u) {
            ++resume_generation;
            ++power_fallback_resumes;
            __asm__ volatile("" ::: "memory");
            power_resuming = 0;
            power_suspended = 0;
        }
    }
}

void platform_register_suspend_hook(void (*hook)(void))
{
    power_suspend_hook = hook;
}

void platform_register_ge_suspend_hook(void (*hook)(void))
{
    power_ge_suspend_hook = hook;
}

static int power_callback(int unused, int flags, void *common)
{
    void (*hook)(void) = NULL;
    void (*ge_hook)(void) = NULL;
    (void)unused; (void)common;
    /* Callback context (8 KiB stack): runs on callbacks() thread; never disable CPU IRQs
       or invoke syscalls inside sceKernelCpuSuspendIntr (breaks PSP-3000 sleep/resume). */
    if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) {
        power_resuming = 0;
        __asm__ volatile("" ::: "memory");
        power_suspended = 1;
        hook = power_suspend_hook;
        ge_hook = power_ge_suspend_hook;
    }
    if (flags & PSP_POWER_CB_RESUMING) {
        power_resuming_since_us_lo = sceKernelGetSystemTimeLow();
        __asm__ volatile("" ::: "memory");
        power_resuming = 1;
    }
    if (flags & PSP_POWER_CB_RESUME_COMPLETE) {
        ++resume_generation;
        __asm__ volatile("" ::: "memory");
        power_resuming = 0;
        power_suspended = 0;
    }
    {
        unsigned h = power_event_head;
        if ((h - power_event_tail) < 16u) {
            power_events[h & 15u].flags = (uint32_t)flags;
            power_events[h & 15u].gen = resume_generation;
            __asm__ volatile("" ::: "memory");
            power_event_head = h + 1u;
        }
    }
    if (hook) hook();
    if (ge_hook) ge_hook();
    return 0;
}

static int callbacks(SceSize args, void *argp)
{
    int callback;
    (void)args; (void)argp;
    platform_fpu_thread_init(NULL, NULL);
    callback = sceKernelCreateCallback("BFBB exit", exit_callback, NULL);
    if (callback < 0 || sceKernelRegisterExitCallback(callback) < 0) {
        running = 0;
        return -1;
    }
    power_callback_id = sceKernelCreateCallback("BFBB power", power_callback, NULL);
    if (power_callback_id < 0 ||
        (power_callback_slot = scePowerRegisterCallback(-1, power_callback_id)) < 0) {
        running = 0;
        return -1;
    }
    while (running) {
        sceKernelDelayThreadCB(100000);
        power_poll_resuming_fallback();
    }
    /* HOME exit requested: give main thread up to 8s to finish clean shutdown. */
    for (int i = 0; i < 80 && !shutdown_started; ++i) {
        sceKernelDelayThread(100000);
    }
    if (!shutdown_started) {
        if (diagnostics_enabled) {
            if (log_sema >= 0 && sceKernelPollSema(log_sema, 1) >= 0) {
                if (!shutdown_started) {
                    static const char wd_msg[] =
                        "exit watchdog: main thread did not finish within 8s after HOME; forcing sceKernelExitGame()\n";
                    psp_async_log_append(&async_ch[BFBB_LOG_CHAN_LOG], wd_msg,
                                         (uint32_t)(sizeof(wd_msg) - 1u), 1, NULL);
                    writer_stop = 1;
                }
                sceKernelSignalSema(log_sema, 1);
            }
            if (!shutdown_started) {
                writer_stop = 1;
                if (writer_wake_ev >= 0) {
                    sceKernelSetEventFlag(writer_wake_ev, BFBB_LOG_EV_STOP | BFBB_LOG_EV_FLUSH);
                }
                if (writer_thread >= 0) {
                    SceUInt wd_timeout = 500000U;
                    sceKernelWaitThreadEnd(writer_thread, &wd_timeout);
                }
            }
        }
        if (!shutdown_started) {
            /* Stop resident Media Engine and pause audio mixer before forcing exit,
               otherwise PSP-3000/ARK5 hangs XMB on "Please wait..." indefinitely. */
            power_suspended = 1;
            if (power_suspend_hook) {
                power_suspend_hook();
            }
            sceKernelDelayThread(150000);
            sceKernelExitGame();
        }
    }
    return 0;
}

static void platform_rotate_prev_log(void)
{
    FILE *prev = fopen("diagnostic.log", "rb");
    if (!prev) return;
    fclose(prev);
    remove("diagnostic.prev.log");
    rename("diagnostic.log", "diagnostic.prev.log");
}

static void platform_log_lock(void)
{
    if (log_sema >= 0) sceKernelWaitSema(log_sema, 1, NULL);
}

static void platform_log_unlock(void)
{
    if (log_sema >= 0) sceKernelSignalSema(log_sema, 1);
}

static __attribute__((optimize("Os"))) void async_log_signal_wake(uint32_t bits)
{
    if (writer_wake_ev >= 0) sceKernelSetEventFlag(writer_wake_ev, bits);
}

static __attribute__((optimize("Os"))) int platform_reopen_logs_if_resumed_locked(void)
{
    unsigned gen;
    int just_reopened = 0;
    int drained = 0;
    char line[128];
    if (power_suspended) return 0;
    gen = resume_generation;
    if (gen != logged_resume_generation) {
        int n;
        logged_resume_generation = gen;
        just_reopened = 1;
        n = snprintf(line, sizeof(line),
                     "power: reopened diagnostic logs after resume gen=%u fallback=%u\n",
                     gen, power_fallback_resumes);
        if (n > 0) {
            uint32_t len = ((size_t)n < sizeof(line)) ? (uint32_t)n : (uint32_t)(sizeof(line) - 1u);
            psp_async_log_append(&async_ch[BFBB_LOG_CHAN_LOG], line, len, 0, NULL);
        }
    }
    while (power_event_tail != power_event_head) {
        unsigned t = power_event_tail;
        PowerEvent ev = power_events[t & 15u];
        int n;
        power_event_tail = t + 1u;
        n = snprintf(line, sizeof(line), "power: cb flags=0x%08X gen=%u\n",
                     (unsigned)ev.flags, ev.gen);
        if (n > 0) {
            uint32_t len = ((size_t)n < sizeof(line)) ? (uint32_t)n : (uint32_t)(sizeof(line) - 1u);
            psp_async_log_append(&async_ch[BFBB_LOG_CHAN_LOG], line, len, 0, NULL);
            drained = 1;
        }
    }
    return (just_reopened || (drained && !gameplay_log_defer)) ? 1 : 0;
}

static __attribute__((optimize("Os"))) void platform_init_log_paths(void)
{
    char cwd[192];
    if (getcwd(cwd, sizeof(cwd)) && cwd[0] != '\0') {
        size_t n = strlen(cwd);
        while (n > 0u && (cwd[n - 1u] == '/' || cwd[n - 1u] == '\\')) cwd[--n] = '\0';
        snprintf(log_file_path, sizeof(log_file_path), "%s/diagnostic.log", cwd);
        snprintf(frames_file_path, sizeof(frames_file_path), "%s/frames.csv", cwd);
    } else {
        snprintf(log_file_path, sizeof(log_file_path), "diagnostic.log");
        snprintf(frames_file_path, sizeof(frames_file_path), "frames.csv");
    }
}

static __attribute__((optimize("Os"))) int async_log_ensure_fds(int allow_stopping)
{
    unsigned gen = resume_generation;
    if (power_suspended) return 0;
    if (fd_resume_gen != gen) {
        /* Wave-2 C7: close stale pre-sleep descriptors ONCE before any sceIoOpen()
           so PSP fatms fd-number reuse cannot close a freshly opened log or archive fd. */
        if (fd_closed_gen != gen) {
            fd_closed_gen = gen;
            platform_ms_io_lock();
            if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
            if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
            platform_ms_io_unlock();
        }
        if (!platform_wait_ms_ready_ex(allow_stopping ? 300u : 2000u, allow_stopping)) {
            writer_io_healthy = 0;
            return 0;
        }
        if (power_suspended || resume_generation != gen) return 0;
        platform_ms_io_lock();
        if (log_fd < 0) {
            log_fd = sceIoOpen(log_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666);
        }
        if (!frames_disabled && frames_fd < 0) {
            frames_fd = sceIoOpen(frames_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666);
        }
        platform_ms_io_unlock();
        if (log_fd >= 0 && (frames_disabled || frames_fd >= 0)) {
            fd_resume_gen = gen;
            writer_io_healthy = 1;
            return 1;
        }
        writer_io_healthy = 0;
        return 0;
    }
    if (log_fd < 0 || (!frames_disabled && frames_fd < 0)) {
        if (!platform_wait_ms_ready_ex(allow_stopping ? 300u : 500u, allow_stopping)) {
            writer_io_healthy = 0;
            return 0;
        }
        if (power_suspended || resume_generation != gen) return 0;
        platform_ms_io_lock();
        if (log_fd < 0) {
            log_fd = sceIoOpen(log_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666);
        }
        if (!frames_disabled && frames_fd < 0) {
            frames_fd = sceIoOpen(frames_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666);
        }
        platform_ms_io_unlock();
    }
    if (log_fd >= 0 || (!frames_disabled && frames_fd >= 0)) {
        writer_io_healthy = 1;
        return 1;
    }
    writer_io_healthy = 0;
    return 0;
}

static __attribute__((optimize("Os"))) void async_log_drain_one_pass(int stopping,
                                                                     int *out_did_work,
                                                                     int *out_io_error)
{
    int ch_idx;
    int did_work = 0;
    int io_error = 0;

    for (ch_idx = BFBB_LOG_CHAN_LOG; ch_idx >= BFBB_LOG_CHAN_FRAMES; --ch_idx) {
        PspAsyncLogChan *ch = &async_ch[ch_idx];
        PspAsyncLogChunk chunk;
        int has_chunk = 0;
        SceUID fd;
        uint64_t t0;
        int wrote;
        uint32_t write_us;
        int slot_done = 0, flush_done = 0;

        if (power_suspended) break;

        platform_log_lock();
        has_chunk = psp_async_log_begin_chunk(ch, PSP_ASYNC_LOG_CHUNK_BYTES, stopping, &chunk);
        platform_log_unlock();

        if (!has_chunk) continue;

        if (!async_log_ensure_fds(stopping)) {
            io_error = 1;
            if (writer_done_ev >= 0) sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
            break;
        }
        fd = (ch_idx == BFBB_LOG_CHAN_LOG) ? log_fd : frames_fd;
        if (fd < 0) {
            writer_io_healthy = 0;
            io_error = 1;
            if (writer_done_ev >= 0) sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
            break;
        }

        t0 = platform_time_us();
        platform_ms_io_lock();
        wrote = sceIoWrite(fd, chunk.ptr, (SceSize)chunk.len);
        if (wrote > 0) ++ms_io_writes;
        platform_ms_io_unlock();
        write_us = (uint32_t)(platform_time_us() - t0);

        if (wrote <= 0) {
            /* Preserve write_off[slot] so interrupted bytes retry cleanly after resume/reopen. */
            writer_io_healthy = 0;
            if (!power_suspended && fd_resume_gen == resume_generation) {
                platform_ms_io_lock();
                if (ch_idx == BFBB_LOG_CHAN_LOG && log_fd >= 0) {
                    sceIoClose(log_fd); log_fd = -1;
                } else if (ch_idx == BFBB_LOG_CHAN_FRAMES && frames_fd >= 0) {
                    sceIoClose(frames_fd); frames_fd = -1;
                }
                platform_ms_io_unlock();
            }
            if (writer_done_ev >= 0) sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
            io_error = 1;
            break;
        }
        writer_io_healthy = 1;

        platform_log_lock();
        psp_async_log_finish_chunk(ch, chunk.slot, wrote, write_us, &slot_done, &flush_done);
        if (flush_done && writer_done_ev >= 0) {
            sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
        }
        platform_log_unlock();

        did_work = 1;
        if (!writer_stop) {
            sceKernelDelayThread(4000u);
        }
    }

    if (out_did_work) *out_did_work = did_work;
    if (out_io_error) *out_io_error = io_error;
}

static __attribute__((optimize("Os"))) int async_log_writer_thread(SceSize args, void *argp)
{
    int stop_err_retries = 0;
    (void)args; (void)argp;
    platform_fpu_thread_init(NULL, NULL);

    for (;;) {
        int stopping = writer_stop;
        int did_work = 0;
        int io_error = 0;
        int any_pending = 0;

        if (power_suspended) {
            if (writer_done_ev >= 0) sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
            if (stopping) break;
            sceKernelDelayThread(50000u);
            continue;
        }

        if (fd_resume_gen != resume_generation) {
            if (!async_log_ensure_fds(stopping)) {
                if (writer_done_ev >= 0) sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
                if (stopping) break;
                sceKernelDelayThread(200000u);
                continue;
            }
        }

        async_log_drain_one_pass(stopping, &did_work, &io_error);

        if (io_error) {
            if (stopping) {
                if (++stop_err_retries >= 3) break;
                sceKernelDelayThread(50000u);
            } else {
                sceKernelDelayThread(200000u);
            }
            continue;
        }

        if (did_work) {
            stop_err_retries = 0;
            continue;
        }

        platform_log_lock();
        if (psp_async_log_has_pending(&async_ch[BFBB_LOG_CHAN_FRAMES], stopping) ||
            psp_async_log_has_pending(&async_ch[BFBB_LOG_CHAN_LOG], stopping)) {
            any_pending = 1;
        } else {
            if (async_ch[BFBB_LOG_CHAN_FRAMES].flush_req) {
                async_ch[BFBB_LOG_CHAN_FRAMES].flush_req = 0u;
                async_ch[BFBB_LOG_CHAN_FRAMES].flushed_gen = async_ch[BFBB_LOG_CHAN_FRAMES].flush_gen;
            }
            if (async_ch[BFBB_LOG_CHAN_LOG].flush_req) {
                async_ch[BFBB_LOG_CHAN_LOG].flush_req = 0u;
                async_ch[BFBB_LOG_CHAN_LOG].flushed_gen = async_ch[BFBB_LOG_CHAN_LOG].flush_gen;
            }
            if (writer_done_ev >= 0) {
                sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
            }
        }
        platform_log_unlock();

        if (any_pending) continue;
        if (writer_stop) break;

        if (writer_wake_ev >= 0) {
            SceUInt wait_us = 100000u;
            sceKernelWaitEventFlag(writer_wake_ev,
                                   BFBB_LOG_EV_WORK | BFBB_LOG_EV_FLUSH | BFBB_LOG_EV_STOP,
                                   PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR,
                                   NULL, &wait_us);
        } else {
            sceKernelDelayThread(10000u);
        }
    }

    if (!power_suspended) {
        platform_ms_io_lock();
        if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
        if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
        platform_ms_io_unlock();
    }
    writer_exited = 1;
    if (writer_done_ev >= 0) sceKernelSetEventFlag(writer_done_ev, BFBB_LOG_EV_DONE);
    return 0;
}

static __attribute__((optimize("Os"))) void async_log_wait_flush(const PspAsyncLogChan *ch,
                                                                 uint32_t target_gen,
                                                                 uint32_t max_wait_us)
{
    uint64_t start_us;
    if (writer_thread < 0 || writer_exited || !writer_io_healthy || writer_done_ev < 0) return;
    start_us = platform_time_us();
    while (!power_suspended && !writer_exited && writer_io_healthy) {
        int done = 0;
        platform_log_lock();
        done = psp_async_log_is_flushed(ch, target_gen);
        if (!done) {
            sceKernelClearEventFlag(writer_done_ev, ~BFBB_LOG_EV_DONE);
        }
        platform_log_unlock();
        if (done) break;
        {
            uint64_t elapsed = platform_time_us() - start_us;
            uint64_t rem;
            SceUInt step;
            if (elapsed >= (uint64_t)max_wait_us) break;
            rem = (uint64_t)max_wait_us - elapsed;
            step = (rem > 25000u) ? 25000u : (SceUInt)rem;
            if (step == 0u) step = 1u;
            sceKernelWaitEventFlag(writer_done_ev, BFBB_LOG_EV_DONE, PSP_EVENT_WAITOR, NULL, &step);
        }
    }
}

__attribute__((optimize("Os"))) void platform_flush_logs(void)
{
    uint32_t target_log = 0u, target_frames = 0u;
    int wait_log = 0, wait_frames = 0;
    if (!diagnostics_enabled || power_suspended) return;
    platform_log_lock();
    platform_reopen_logs_if_resumed_locked();
    wait_log = psp_async_log_request_flush(&async_ch[BFBB_LOG_CHAN_LOG], &target_log);
    wait_frames = psp_async_log_request_flush(&async_ch[BFBB_LOG_CHAN_FRAMES], &target_frames);
    if ((wait_log || wait_frames) && writer_done_ev >= 0) {
        sceKernelClearEventFlag(writer_done_ev, ~BFBB_LOG_EV_DONE);
    }
    platform_log_unlock();
    if (wait_log || wait_frames) {
        async_log_signal_wake(BFBB_LOG_EV_WORK | BFBB_LOG_EV_FLUSH);
        if (wait_log) async_log_wait_flush(&async_ch[BFBB_LOG_CHAN_LOG], target_log, 250000u);
        if (wait_frames) async_log_wait_flush(&async_ch[BFBB_LOG_CHAN_FRAMES], target_frames, 250000u);
    }
}

void platform_set_gameplay_log_defer(int defer)
{
    int want = defer ? 1 : 0;
    if (gameplay_log_defer == want) return;
    gameplay_log_defer = want;
    if (!want) platform_flush_logs();
}

__attribute__((optimize("Os"))) void platform_log(const char *format, ...)
{
    char msg[1024];
    va_list args;
    int n;
    uint32_t len;
    int resumed_flush = 0;
    int want_sync_flush = 0;
    uint32_t target_gen = 0u;
    uint32_t res = 0u;

    if (!diagnostics_enabled || power_suspended) return;

    va_start(args, format);
    n = vsnprintf(msg, sizeof(msg) - 1u, format, args);
    va_end(args);
    if (n < 0) return;
    len = ((size_t)n < sizeof(msg) - 1u) ? (uint32_t)n : (uint32_t)(sizeof(msg) - 2u);
    msg[len++] = '\n';

    platform_log_lock();
    resumed_flush = platform_reopen_logs_if_resumed_locked();
    want_sync_flush = (!gameplay_log_defer || resumed_flush) ? 1 : 0;
    res = psp_async_log_append(&async_ch[BFBB_LOG_CHAN_LOG], msg, len, want_sync_flush, &target_gen);
    if (want_sync_flush && writer_done_ev >= 0 &&
        !psp_async_log_is_flushed(&async_ch[BFBB_LOG_CHAN_LOG], target_gen)) {
        sceKernelClearEventFlag(writer_done_ev, ~BFBB_LOG_EV_DONE);
    }
    platform_log_unlock();

    if ((res & PSP_ASYNC_LOG_RES_WAKE) || want_sync_flush || resumed_flush) {
        async_log_signal_wake(BFBB_LOG_EV_WORK | (want_sync_flush ? BFBB_LOG_EV_FLUSH : 0u));
    }
    if (want_sync_flush && writer_io_healthy) {
        async_log_wait_flush(&async_ch[BFBB_LOG_CHAN_LOG], target_gen, 250000u);
    }
}

static int ark_clock_valid(unsigned cpu)
{
    /* Missing CFW imports return errors such as 0x8002013A. ARK's nominal
     * counter can finish one 10-MHz step above its 483-MHz request limit. */
    return cpu > 0 && cpu <= 493;
}

static void platform_log_clocks(const char *phase)
{
    unsigned ark_cpu = sctrlHENGetSpeed();
    platform_log("clock report phase=%s requested_cpu=%d SDK_cpu=%d SDK_bus=%d ARK_reported_cpu=%u ARK_raw=0x%08X source=%s; ARK nominal report is not a PLL measurement",
                 phase, BFBB_CPU_MHZ, scePowerGetCpuClockFrequencyInt(),
                 scePowerGetBusClockFrequencyInt(),
                 ark_clock_valid(ark_cpu) ? ark_cpu : 0, ark_cpu,
                 ark_clock_valid(ark_cpu) && ark_cpu > 333 ? "ARK_overclock" :
                 (ark_clock_valid(ark_cpu) ? "SDK_and_ARK" : "SDK_only"));
}

static int platform_configure_clock(void)
{
    unsigned ark_cpu = sctrlHENGetSpeed();
    int sdk_cpu = scePowerGetCpuClockFrequencyInt();
    int status = 0;
    platform_log_clocks("before");
    /* ARK-5 changes the PLL through SystemCtrl, while scePower may still report
     * 333/166. Preserve an overclock selected in ARK even in our default build.
     * Do not try to downclock an active PLL overclock through the SDK. */
    if ((ark_clock_valid(ark_cpu) && ark_cpu > 333) ||
        (sdk_cpu > 333 && sdk_cpu <= 483))
    {
        platform_log("clock policy: retain active overclock selected externally; no clock setter called");
    }
    else
    {
#if BFBB_CPU_MHZ == 383
        int ark_attempted = 0;
        if (ark_clock_valid(ark_cpu))
        {
            /* Flush this checkpoint before entering the firmware PLL handler. */
            platform_log("clock ARK request begin cpu=383 bus=191");
            ark_attempted = 1;
            sctrlHENSetSpeed(383, 191);
            ark_cpu = sctrlHENGetSpeed();
            sdk_cpu = scePowerGetCpuClockFrequencyInt();
            platform_log_clocks("after-ARK-request");
        }
        else
            platform_log("clock ARK API unavailable; skip ARK setter");
        if (ark_attempted && !ark_clock_valid(ark_cpu))
            platform_log("clock ARK result unknown after request; retain current clocks; no SDK fallback");
        else if ((ark_clock_valid(ark_cpu) && ark_cpu > 333) ||
            (sdk_cpu > 333 && sdk_cpu <= 483))
            platform_log("clock policy: overclock reported; retain clocks (not an independent PLL measurement)");
        else
#endif
        {
            /* The documented scePower range ends at 333 MHz. Never pass 383
             * here: CFW can turn this into a successful no-op. */
            platform_log("clock SDK request begin pll=333 cpu=333 bus=166");
            status = scePowerSetClockFrequency(333, 333, 166);
            if (BFBB_CPU_MHZ == 383)
                platform_log("clock 383 profile NOT confirmed; SDK fallback requested 333/166");
        }
    }
    platform_log("clock result=%d cpu=%d bus=%d", status,
                 scePowerGetCpuClockFrequencyInt(), scePowerGetBusClockFrequencyInt());
    platform_log_clocks("after");
    return status;
}

__attribute__((optimize("Os"))) int platform_init(void)
{
    int status;
    running = 1;
    shutdown_started = 0;
    power_suspended = 0;
    power_resuming = 0;
    power_resuming_since_us_lo = 0;
    resume_generation = 0;
    power_fallback_resumes = 0;
    logged_resume_generation = 0;
    fd_resume_gen = 0;
    fd_closed_gen = 0;
    power_event_head = power_event_tail = 0;
    writer_thread = -1;
    writer_wake_ev = -1;
    writer_done_ev = -1;
    writer_stop = 0;
    writer_exited = 0;
    writer_io_healthy = 1;
    frames_fd = -1;
    log_fd = -1;
    diagnostics_enabled = 0;
    frames_disabled = 1;
    frame_effects_enabled = 0;
    gameplay_log_defer = 0;
    platform_init_log_paths();
    psp_async_log_init(&async_ch[BFBB_LOG_CHAN_FRAMES], NULL, NULL, 0u);
    psp_async_log_init(&async_ch[BFBB_LOG_CHAN_LOG], NULL, NULL, 0u);
    ms_io_owner = -1;
    ms_io_depth = 0;
    ms_ioctl_supported = 0;
    ms_io_reads = ms_io_writes = ms_io_dcache_flushes = ms_io_ioctls = 0;
    ms_io_bytes_read = 0;
    ms_io_sema = sceKernelCreateSema("BFBB ms_io", 0, 1, 1, NULL);
    pool_sema = sceKernelCreateSema("BFBB pool", 0, 1, 1, NULL);
    {
        FILE *pool_off = fopen("small-pool-off.txt", "rb");
        if (pool_off) {
            fclose(pool_off);
            small_pool_backing = NULL;
            psp_small_pool_init(&small_pool, NULL, 0);
        } else {
            small_pool_backing = memalign(PSP_SMALL_POOL_PAGE_BYTES, PSP_SMALL_POOL_BYTES);
            psp_small_pool_init(&small_pool, small_pool_backing,
                                small_pool_backing ? PSP_SMALL_POOL_BYTES : 0);
        }
    }
    {
        FILE *diag_marker = fopen("diagnostics.txt", "rb");
        if (diag_marker) {
            fclose(diag_marker);
            diagnostics_enabled = 1;
        }
    }
    if (diagnostics_enabled) {
        log_sema = sceKernelCreateSema("BFBB log", 0, 1, 1, NULL);
        writer_wake_ev = sceKernelCreateEventFlag("bfbb_flog_wk", 0, 0, NULL);
        writer_done_ev = sceKernelCreateEventFlag("bfbb_flog_dn", PSP_EVENT_WAITMULTIPLE, 0, NULL);
        platform_rotate_prev_log();
        {
            FILE *frames_off = fopen("frames-csv-off.txt", "rb");
            frames_disabled = (frames_off != NULL) ? 1 : 0;
            if (frames_off) fclose(frames_off);
        }
        if (!frames_disabled) {
            FILE *effects_marker = fopen("frame-effects.txt", "rb");
            frame_effects_enabled = effects_marker != NULL;
            if (effects_marker) fclose(effects_marker);
        }
        log_buf_mem = (uint8_t *)malloc(2u * PSP_ASYNC_LOG_BUF_BYTES);
        if (!frames_disabled) {
            frames_buf_mem = (uint8_t *)malloc(2u * PSP_ASYNC_LOG_BUF_BYTES);
        }
        if (!log_buf_mem || (!frames_disabled && !frames_buf_mem)) {
            free(frames_buf_mem); frames_buf_mem = NULL;
            free(log_buf_mem); log_buf_mem = NULL;
            return -1;
        }
        psp_async_log_init(&async_ch[BFBB_LOG_CHAN_LOG],
                           log_buf_mem, log_buf_mem + PSP_ASYNC_LOG_BUF_BYTES,
                           PSP_ASYNC_LOG_BUF_BYTES);
        if (!frames_disabled) {
            psp_async_log_init(&async_ch[BFBB_LOG_CHAN_FRAMES],
                               frames_buf_mem, frames_buf_mem + PSP_ASYNC_LOG_BUF_BYTES,
                               PSP_ASYNC_LOG_BUF_BYTES);
        }
        log_fd = sceIoOpen(log_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0666);
        if (!frames_disabled) {
            frames_fd = sceIoOpen(frames_file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0666);
        }
        if (log_fd < 0 || (!frames_disabled && frames_fd < 0)) {
            if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
            if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
            psp_async_log_disable(&async_ch[BFBB_LOG_CHAN_FRAMES]);
            psp_async_log_disable(&async_ch[BFBB_LOG_CHAN_LOG]);
            free(frames_buf_mem); frames_buf_mem = NULL;
            free(log_buf_mem); log_buf_mem = NULL;
            return -1;
        }
        writer_thread = sceKernelCreateThread("bfbb_flog", async_log_writer_thread, 0x1F, 8192, PSP_THREAD_ATTR_USER, NULL);
        if (writer_thread < 0 || sceKernelStartThread(writer_thread, 0, NULL) < 0) {
            if (writer_thread >= 0) {
                sceKernelDeleteThread(writer_thread);
                writer_thread = -1;
            }
            if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
            if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
            psp_async_log_disable(&async_ch[BFBB_LOG_CHAN_FRAMES]);
            psp_async_log_disable(&async_ch[BFBB_LOG_CHAN_LOG]);
            free(frames_buf_mem); frames_buf_mem = NULL;
            free(log_buf_mem); log_buf_mem = NULL;
            return -1;
        }
        if (!frames_disabled) {
            static const char csv_base[] =
                "frame,interval_us,cpu_us,gpu_wait_us,tracked_live,tracked_peak,kernel_free,kernel_largest";
            static const char csv_fx[] =
                ",mist_draw_us,mist_particles,smoke_draw_us,smoke_particles,"
                "sparkle_draw_us,sparkle_particles,indexed_sprite_batches,indexed_sprite_quads,"
                "portal_atomics,portal_meshes,world_us,opaque_us,alpha_and_fx_us,skin_us,shadows_us,post_us,"
                "shadow_gather_us,shadow_clip_us,shadow_bounds_rejects";
            static const char nl = '\n';
            platform_log_lock();
            psp_async_log_append(&async_ch[BFBB_LOG_CHAN_FRAMES], csv_base,
                                 (uint32_t)(sizeof(csv_base) - 1u), 0, NULL);
            if (frame_effects_enabled) {
                psp_async_log_append(&async_ch[BFBB_LOG_CHAN_FRAMES], csv_fx,
                                     (uint32_t)(sizeof(csv_fx) - 1u), 0, NULL);
            }
            psp_async_log_append(&async_ch[BFBB_LOG_CHAN_FRAMES], &nl, 1u, 1, NULL);
            platform_log_unlock();
            async_log_signal_wake(BFBB_LOG_EV_WORK | BFBB_LOG_EV_FLUSH);
        }
    }
    platform_log("BFBB PSP platform v0.2; expected device: PSP-3000 / ARK5");
    platform_log("FrameWriter: enabled=%d frames_csv=%d buf_kib=%u chunk_kib=%u prio=0x1F",
                 diagnostics_enabled ? 1 : 0,
                 (diagnostics_enabled && !frames_disabled) ? 1 : 0,
                 (unsigned)(PSP_ASYNC_LOG_BUF_BYTES / 1024u),
                 (unsigned)(PSP_ASYNC_LOG_CHUNK_BYTES / 1024u));
    platform_log("SmallPool: enabled=%d budget=%uKiB pages=%u max_user=%uB",
                 small_pool.enabled, (unsigned)(small_pool.total_bytes / 1024u),
                 (unsigned)PSP_SMALL_POOL_PAGES,
                 (unsigned)(PSP_SMALL_POOL_MAX_TOTAL - sizeof(AllocationHeader)));
    platform_log("newlib heap reservation: %ld bytes; tracked_* excludes libc/SDK allocations",
                 (long)sce_newlib_heap_kb_size * 1024);
    platform_log("gpu_wait_us measures CPU blocking at sceGuSync, not total GPU execution");
    status = platform_configure_clock();
    if (status < 0) return -1;
    platform_log("startup: input sampling cycle begin");
    status = sceCtrlSetSamplingCycle(0);
    platform_log("startup: input sampling cycle result=%d", status);
    if (status < 0) return -1;
    status = sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    platform_log("startup: input sampling mode result=%d", status);
    if (status < 0) return -1;
    platform_log("startup: callback thread create begin");
    callback_thread = sceKernelCreateThread("BFBB callbacks", callbacks, 0x11, 8192, 0, NULL);
    platform_log("startup: callback thread id=%d", callback_thread);
    if (callback_thread < 0) return -1;
    status = sceKernelStartThread(callback_thread, 0, NULL);
    platform_log("startup: callback thread start result=%d", status);
    return status;
}

__attribute__((optimize("Os"))) void platform_shutdown(void)
{
    platform_log_lock();
    shutdown_started = 1;
    running = 0;
    platform_log_unlock();
    if (power_callback_slot >= 0) {
        scePowerUnregisterCallback(power_callback_slot);
        power_callback_slot = -1;
    }
    if (callback_thread >= 0) {
        SceUInt timeout = 250000U;
        if (sceKernelWaitThreadEnd(callback_thread, &timeout) < 0) {
            sceKernelTerminateDeleteThread(callback_thread);
        } else {
            sceKernelDeleteThread(callback_thread);
        }
        callback_thread = -1;
    }
    if (power_callback_id >= 0) {
        sceKernelDeleteCallback(power_callback_id);
        power_callback_id = -1;
    }
    gameplay_log_defer = 0;
    if (diagnostics_enabled) {
        platform_flush_logs();
        {
            uint32_t fw, lw, df, dl, mwu;
            platform_log_lock();
            fw = async_ch[BFBB_LOG_CHAN_FRAMES].writes;
            lw = async_ch[BFBB_LOG_CHAN_LOG].writes;
            df = async_ch[BFBB_LOG_CHAN_FRAMES].dropped_rows;
            dl = async_ch[BFBB_LOG_CHAN_LOG].dropped_rows;
            mwu = async_ch[BFBB_LOG_CHAN_FRAMES].max_write_us;
            if (async_ch[BFBB_LOG_CHAN_LOG].max_write_us > mwu)
                mwu = async_ch[BFBB_LOG_CHAN_LOG].max_write_us;
            platform_log_unlock();
            platform_log("FrameWriter: frames_writes=%u log_writes=%u dropped_frames=%u dropped_logs=%u max_write_us=%u",
                         (unsigned)fw, (unsigned)lw, (unsigned)df, (unsigned)dl, (unsigned)mwu);
        }
        platform_log("MsIoGuard: reads=%u writes=%u bytes_read=%llu dcache_flushes=%u mscache_ioctls=%u ioctl_mode=%d power_fallback=%u",
                     ms_io_reads, ms_io_writes, (unsigned long long)ms_io_bytes_read,
                     ms_io_dcache_flushes, ms_io_ioctls, ms_ioctl_supported, power_fallback_resumes);
        platform_log("SmallPool: exit enabled=%d pages_peak=%u/%u hits=%u fallbacks=%u live_slots=%u peak_slots=%u",
                     small_pool.enabled, (unsigned)small_pool.pages_peak, (unsigned)PSP_SMALL_POOL_PAGES,
                     (unsigned)small_pool.alloc_hits, (unsigned)small_pool.alloc_fallbacks,
                     (unsigned)small_pool.live_slots, (unsigned)small_pool.peak_slots);
        platform_log("shutdown; tracked_live=%lu peak=%lu", (unsigned long)tracked_live,
                     (unsigned long)tracked_peak);
    }
    if (small_pool_backing && small_pool.live_slots == 0u) {
        small_pool.enabled = 0;
        free(small_pool_backing);
        small_pool_backing = NULL;
    }
    writer_stop = 1;
    if (diagnostics_enabled) {
        async_log_signal_wake(BFBB_LOG_EV_STOP | BFBB_LOG_EV_FLUSH);
    }
    if (writer_thread >= 0) {
        SceUInt timeout = 2000000U;
        if (sceKernelWaitThreadEnd(writer_thread, &timeout) < 0) {
            sceKernelTerminateDeleteThread(writer_thread);
        } else {
            sceKernelDeleteThread(writer_thread);
        }
        writer_thread = -1;
    }
    diagnostics_enabled = 0;
    if (!power_suspended) {
        platform_ms_io_lock();
        if (frames_fd >= 0) { sceIoClose(frames_fd); frames_fd = -1; }
        if (log_fd >= 0) { sceIoClose(log_fd); log_fd = -1; }
        platform_ms_io_unlock();
    }
    platform_log_lock();
    psp_async_log_disable(&async_ch[BFBB_LOG_CHAN_FRAMES]);
    psp_async_log_disable(&async_ch[BFBB_LOG_CHAN_LOG]);
    platform_log_unlock();
    free(frames_buf_mem);
    frames_buf_mem = NULL;
    free(log_buf_mem);
    log_buf_mem = NULL;
    if (writer_done_ev >= 0) {
        sceKernelDeleteEventFlag(writer_done_ev);
        writer_done_ev = -1;
    }
    if (writer_wake_ev >= 0) {
        sceKernelDeleteEventFlag(writer_wake_ev);
        writer_wake_ev = -1;
    }
    if (pool_sema >= 0) {
        sceKernelDeleteSema(pool_sema);
        pool_sema = -1;
    }
    if (ms_io_sema >= 0) {
        sceKernelDeleteSema(ms_io_sema);
        ms_io_sema = -1;
    }
    if (log_sema >= 0) {
        sceKernelDeleteSema(log_sema);
        log_sema = -1;
    }
}

int platform_running(void) { return running; }
int platform_power_suspended(void) { return power_suspended; }
unsigned platform_resume_generation(void) { return resume_generation; }
uint64_t platform_time_us(void) { return sceKernelGetSystemTimeWide(); }

static float axis(unsigned char value)
{
    int delta = (int)value - 128;
    if (delta >= -24 && delta <= 24) return 0.0f;
    return delta < 0 ? (float)(delta + 24) / 104.0f : (float)(delta - 24) / 103.0f;
}

void platform_input(BfbbInput *input)
{
    SceCtrlData pad;
    SceCtrlLatch latch;
    memset(input, 0, sizeof(*input));
    if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) return;
    input->buttons = pad.Buttons;
    /* ReadLatch can wait when no samples have arrived since the last read. */
    int samples = sceCtrlPeekLatch(&latch);
    if (samples > 0) samples = sceCtrlReadLatch(&latch);
    if (samples > 0) input->pressed = latch.uiMake;
    else if (samples < 0) input->pressed = input->buttons & ~previous_buttons;
    input->exit_requested = ((input->buttons | input->pressed) & PSP_CTRL_START) != 0;
    input->toggle_pressed = (input->pressed & PSP_CTRL_CROSS) != 0;
    input->stick_x = axis(pad.Lx);
    input->stick_y = axis(pad.Ly);
    input->raw_stick_x = (float)pad.Lx-128.0f;
    input->raw_stick_y = (float)pad.Ly-128.0f;
    apply_input_replay(input);
    previous_buttons = pad.Buttons;
}

void *platform_allocate(size_t size)
{
    AllocationHeader *header = NULL;
    size_t total;
    if (!size || size > SIZE_MAX - sizeof(*header)) return NULL;
    total = sizeof(*header) + size;
    if (small_pool.enabled && total <= PSP_SMALL_POOL_MAX_TOTAL) {
        if (pool_sema >= 0) sceKernelWaitSema(pool_sema, 1, NULL);
        header = (AllocationHeader *)psp_small_pool_alloc(&small_pool, total);
        if (header) {
            header->allocation.size = size;
            tracked_live += size;
            if (tracked_live > tracked_peak) tracked_peak = tracked_live;
            if (pool_sema >= 0) sceKernelSignalSema(pool_sema, 1);
            return header + 1;
        }
        if (pool_sema >= 0) sceKernelSignalSema(pool_sema, 1);
    }
    header = memalign(16, total);
    if (!header) return NULL;
    header->allocation.size = size;
    if (pool_sema >= 0) sceKernelWaitSema(pool_sema, 1, NULL);
    tracked_live += size;
    if (tracked_live > tracked_peak) tracked_peak = tracked_live;
    if (pool_sema >= 0) sceKernelSignalSema(pool_sema, 1);
    return header + 1;
}

void platform_free(void *pointer)
{
    AllocationHeader *header;
    int from_pool = 0;
    if (!pointer) return;
    header = (AllocationHeader *)pointer - 1;
    if (pool_sema >= 0) sceKernelWaitSema(pool_sema, 1, NULL);
    tracked_live -= header->allocation.size;
    if (small_pool.enabled) {
        from_pool = psp_small_pool_free(&small_pool, header);
    }
    if (pool_sema >= 0) sceKernelSignalSema(pool_sema, 1);
    if (!from_pool) {
        free(header);
    }
}

BfbbMemory platform_memory(void)
{
    BfbbMemory memory = {tracked_live, tracked_peak,
                         sceKernelTotalFreeMemSize(), sceKernelMaxFreeMemSize()};
    return memory;
}

/* Probe malloc's real largest free block, including unused reserved newlib RAM.
 * Never touch the payload; free every successful probe immediately. This runs
 * once after scene loading, outside the measured steady frame interval. */
static size_t probe_largest_heap_block(void)
{
    /* GCC 15 may elide a builtin malloc/free pair whose payload never escapes,
     * including its NULL branch. Volatile indirect calls keep this a real probe. */
    void *(*volatile allocate_block)(size_t) = malloc;
    void (*volatile release_block)(void *) = free;
    const size_t step = 4096U;
    size_t low = 0, high = (64U * 1024U * 1024U) / step;
    while (low < high)
    {
        size_t mid = low + (high - low + 1) / 2;
        void *block = allocate_block(mid * step);
        if (block)
        {
            release_block(block);
            low = mid;
        }
        else high = mid - 1;
    }
    return low * step;
}

void platform_probe_heap(void)
{
    size_t largest = probe_largest_heap_block();
    struct mallinfo info = mallinfo();
    platform_log("MemoryProbe: heap_largest=%lu heap_free=%lu heap_used=%lu kernel_free=%lu kernel_largest=%lu reserve_52MiB_pct=%.2f",
                 (unsigned long)largest, (unsigned long)info.fordblks,
                 (unsigned long)info.uordblks,
                 (unsigned long)sceKernelTotalFreeMemSize(),
                 (unsigned long)sceKernelMaxFreeMemSize(),
                 (double)largest * (100.0 / (52.0 * 1024.0 * 1024.0)));
}

int platform_check_file(void)
{
    static const char expected[] = "BFBB PSP diagnostic v1\n";
    char actual[sizeof(expected)] = {0};
    FILE *file = fopen("probe.txt", "rb");
    size_t count;
    int extra;
    if (!file) { platform_log("probe.txt: missing (copy it alongside EBOOT.PBP)"); return -1; }
    count = fread(actual, 1, sizeof(expected) - 1, file);
    extra = fgetc(file);
    fclose(file);
    if (count != sizeof(expected) - 1 || extra != EOF ||
        memcmp(actual, expected, sizeof(expected) - 1) != 0) {
        platform_log("probe.txt: content mismatch");
        return -1;
    }
    platform_log("probe.txt: read verified");
    return 0;
}

void *platform_read_file(const char *path, size_t *size, size_t maximum)
{
    FILE *file;
    long length;
    void *buffer;
    *size = 0;
    file = fopen(path, "rb");
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0 ||
        (size_t)length > maximum || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    buffer = platform_allocate((size_t)length);
    if (!buffer || fread(buffer, 1, (size_t)length, file) != (size_t)length) {
        platform_free(buffer);
        fclose(file);
        return NULL;
    }
    fclose(file);
    *size = (size_t)length;
    return buffer;
}

int platform_frame_effects_enabled(void) { return frame_effects_enabled; }

__attribute__((optimize("Os")))
void platform_frame_log_effects(unsigned frame, uint64_t interval, uint64_t cpu, uint64_t gpu_wait,
                                BfbbMemory memory, const BfbbFrameEffects *effects)
{
    if (!diagnostics_enabled || power_suspended) return;
    if (!frames_disabled) {
        char row[320];
        int pos = snprintf(row, sizeof(row), "%u,%llu,%llu,%llu,%lu,%lu,%lu,%lu", frame,
                           (unsigned long long)interval, (unsigned long long)cpu, (unsigned long long)gpu_wait,
                           (unsigned long)memory.tracked_live, (unsigned long)memory.tracked_peak,
                           (unsigned long)memory.kernel_free, (unsigned long)memory.kernel_largest);
        if (pos > 0) {
            size_t used = ((size_t)pos < sizeof(row)) ? (size_t)pos : (sizeof(row) - 1u);
            if (frame_effects_enabled && used + 1u < sizeof(row)) {
                static const BfbbFrameEffects empty = { 0 };
                const BfbbFrameEffects *fx = effects ? effects : &empty;
                for (unsigned i = 0; i < BFBB_FX_COUNT && used + 1u < sizeof(row); ++i) {
                    int n = snprintf(row + used, sizeof(row) - used, ",%u,%u",
                                     fx->draw_us[i], fx->particles[i]);
                    if (n > 0) {
                        used += ((size_t)n < sizeof(row) - used) ? (size_t)n : (sizeof(row) - used - 1u);
                    }
                }
                if (used + 1u < sizeof(row)) {
                    int n = snprintf(row + used, sizeof(row) - used,
                                     ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
                                     fx->indexed_batches, fx->indexed_quads,
                                     fx->portal_atomics, fx->portal_meshes,
                                     fx->world_us, fx->opaque_us, fx->alpha_and_fx_us,
                                     fx->skin_us, fx->shadows_us, fx->post_us,
                                     fx->shadow_gather_us, fx->shadow_clip_us,
                                     fx->shadow_bounds_rejects);
                    if (n > 0) {
                        used += ((size_t)n < sizeof(row) - used) ? (size_t)n : (sizeof(row) - used - 1u);
                    }
                }
            }
            if (used + 1u < sizeof(row)) {
                row[used++] = '\n';
            } else {
                row[sizeof(row) - 2u] = '\n';
                used = sizeof(row) - 1u;
            }
            {
                int want_frame_flush = (!gameplay_log_defer && frame > 0u && (frame % 300u) == 0u) ? 1 : 0;
                int resumed_flush = 0;
                uint32_t res = 0u;
                platform_log_lock();
                resumed_flush = platform_reopen_logs_if_resumed_locked();
                if (resumed_flush) {
                    psp_async_log_request_flush(&async_ch[BFBB_LOG_CHAN_LOG], NULL);
                }
                res = psp_async_log_append(&async_ch[BFBB_LOG_CHAN_FRAMES], row, (uint32_t)used,
                                           want_frame_flush, NULL);
                platform_log_unlock();
                if ((res & PSP_ASYNC_LOG_RES_WAKE) || want_frame_flush || resumed_flush) {
                    async_log_signal_wake(BFBB_LOG_EV_WORK |
                                          ((want_frame_flush || resumed_flush) ? BFBB_LOG_EV_FLUSH : 0u));
                }
            }
        }
    }
    if (frame == 0 || (frame % 1800) == 0) platform_log_clocks("frame-sample");
}

void platform_frame_log(unsigned frame, uint64_t interval, uint64_t cpu, uint64_t gpu_wait,
                        BfbbMemory memory)
{
    platform_frame_log_effects(frame, interval, cpu, gpu_wait, memory, NULL);
}
