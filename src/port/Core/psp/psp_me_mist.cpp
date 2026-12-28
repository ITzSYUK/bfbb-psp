/*
 * Media Engine safe task bridge (MIST method, zero-runtime-kuKernelCall resident worker)
 * for BFBB PSP audio mixer.
 *
 * Adapted from psp-media-engine-mist / psp-media-engine-custom-core:
 *   Copyright (c) 2026 mcidclan (m-c/d, m-cid)
 *   Licensed under the MIT License.
 *
 * Uses kuKernelCall (KUBridge) + DMACPLUS syscall table injection ONCE at init/resume
 * to launch a resident integer-only worker on the Media Engine. Runtime audio blocks
 * communicate via uncached kseg1 (0xA0000000) on the ME side (zero ME D-cache ops,
 * avoiding Allegrex ME cache-op DDR stalls on real PSP-3000 hardware) and targeted
 * 64B-aligned D-cache range ops on the main CPU, with ZERO runtime kuKernelCall /
 * sctrlKernelSetUserLevel / sctrlFlushCache / DDR flush calls.
 * Automatically falls back to the main CPU on PPSSPP, OFW, unsupported models,
 * me-off.txt, self-test mismatch, suspend, or timeout.
 */

#include "psp_me_mist.h"
#include "psp_hw_safety.h"

extern "C" {
#include "platform.h"
}

#ifdef __PSP__
#include <kubridge.h>
#include <pspkernel.h>
#include <pspsysmem.h>
#include <me-core-mapper/hw-registers.h>
#include <me-core-mapper/me-core-mapper.h>
#endif

#include <malloc.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

namespace
{
int s_requested_enabled = 1;
int s_cpu_job_mode = 0;
volatile int s_active = 0;
volatile int s_worker_running = 0;
volatile int s_stop_requested = 0;
int s_selftest_ok = 0;
int s_model = -1;
int s_table_id = -1;
uint32_t s_syscall_table_addr = 0;
uint32_t s_ctrl_seq = 0;
uint32_t s_jobs_ok = 0;
uint32_t s_jobs_fallback = 0;
uint32_t s_timeouts = 0;
uint32_t s_reinit_ok = 0;
uint32_t s_reinit_fail = 0;
uint64_t s_me_wait_us = 0;
const char* s_reason = "uninitialized";

#ifdef __PSP__

static const uint32_t kMistSyscallIndex = 13u;
static const uint32_t kMistCustomMagic = 0x00C0FFEEu;
static const uint32_t kMistSyscallParamsBase = 0xBFC00600u;
static const uint32_t kMistStatusAddr = 0xBFC00700u;
static const uint32_t kMistT2TableAddr = 0x003CE870u;

enum
{
    CTRL_REQ_SEQ = 0,
    CTRL_JOB_PTR = 1,
    CTRL_STOP_REQ = 2,
    CTRL_ACK_SEQ = 3,
    CTRL_ALIVE = 4,
    CTRL_EXITED = 5
};

static const uint32_t kMeWorkerAliveMagic = 0x4D455731u;  // 'MEW1'
static const uint32_t kMeWorkerExitedMagic = 0x4D455730u; // 'MEW0'

// 64B-aligned static staging word in user RAM for DMACPLUS SC->ME word injection.
static uint32_t s_dmac_word[16] __attribute__((aligned(64)));
// 64B-aligned shared control block; ALWAYS accessed uncached on both SC (0x40000000) and ME (0xA0000000).
static uint32_t s_me_ctrl[16] __attribute__((aligned(64)));

static inline volatile uint32_t* sc_ctrl_uncached()
{
    return (volatile uint32_t*)((uintptr_t)UNCACHED_USER_MASK | (uintptr_t)&s_me_ctrl[0]);
}

static inline void mist_sync()
{
    __asm__ volatile("sync" ::: "memory");
}

static inline void mist_delay_nop()
{
    __asm__ volatile("nop; nop; nop; nop; nop; nop; nop" ::: "memory");
}

static inline void mist_ddr_flush(uint32_t val)
{
    mist_sync();
    hw(0xBD000004u) = val;
    uint32_t spins = 0;
    do
    {
        mist_delay_nop();
        ++spins;
    } while (hw(0xBD000004u) != 0u && spins < 200000u);
    mist_sync();
}

static inline void mist_emit_soft_irq()
{
    mist_sync();
    hw(0xBC100044u) = 1u;
    mist_sync();
}

// DMACPLUS SC->ME 4-byte word transfer (from mcidclan/psp-media-engine-custom-core dmacplus.h, MIT).
static inline uint32_t dmacplus_ctrl_sc2me_word()
{
    return (1u << 31) |
           (0u << 27) | (0u << 26) |
           (1u << 25) | (0u << 24) |
           (2u << 21) | (2u << 18) | // DMACPLUS_BYTE_COUNT_4 = 2
           (1u << 15) | (1u << 12) |
           1u;
}

static inline void dmacplus_clean_sc2me_channel()
{
    int intr = sceKernelCpuSuspendIntr();
    // Touch ONLY DMACPLUS channel 0 (SC->ME); never disturb channels 1/2 (ME2SC / SC2SC).
    hw(0xBC800190u) = 0u;
    mist_sync();
    sceKernelCpuResumeIntrWithSync(intr);
}

static inline void dmacplus_wait_sc2me_channel()
{
    int intr = sceKernelCpuSuspendIntr();
    uint32_t spins = 0;
    while (spins < 100000u)
    {
        mist_sync();
        uint32_t c0 = hw(0xBC800190u);
        mist_sync();
        if (!c0) break;
        mist_delay_nop();
        ++spins;
    }
    // Clear only channel 0 terminal-count & error interrupt status bits.
    hw(0xBC800010u) = 1u;
    hw(0xBC800008u) = 1u;
    mist_sync();
    sceKernelCpuResumeIntrWithSync(intr);
}

static inline void dmacplus_sc2me_word(uint32_t src, uint32_t dst)
{
    int intr = sceKernelCpuSuspendIntr();
    hw(0xBC800180u) = src;
    hw(0xBC800184u) = dst;
    hw(0xBC800188u) = 0u;
    hw(0xBC80018Cu) = dmacplus_ctrl_sc2me_word();
    hw(0xBC800190u) = 1u;
    mist_sync();
    sceKernelCpuResumeIntrWithSync(intr);
}

// Resident Media Engine worker executed once via MIST syscall #13.
// Strictly integer-only, zero syscalls, zero libc, zero FPU/VFPU, zero $gp, zero ME D-cache ops.
// Accesses all shared DDR buffers through uncached kseg1 (0xA0000000) so the ME D-cache never
// holds dirty DDR lines and never needs cache 0x19/0x1b maintenance while running concurrently
// with GE/fatms/SC. Stays resident until CTRL_STOP_REQ is set (on exit or PSP sleep/standby),
// then returns cleanly to trampoline -> 0x883004C0.
extern "C" __attribute__((noinline, used, aligned(64), optimize("no-tree-loop-distribute-patterns")))
void psp_me_worker_body(void* ctrl_user_ptr)
{
    if (!ctrl_user_ptr) return;
    volatile uint32_t* const ctrl = (volatile uint32_t*)(
        (uintptr_t)UNCACHED_KERNEL_MASK | ((uintptr_t)ctrl_user_ptr & 0x1FFFFFFFu));

    ctrl[CTRL_EXITED] = 0u;
    ctrl[CTRL_ACK_SEQ] = 0u;
    ctrl[CTRL_ALIVE] = kMeWorkerAliveMagic;
    mist_sync();

    const unsigned char* saved_ptrs[PSP_AUDIO_ME_VOICES];
    uint32_t last_seq = 0u;

    while (ctrl[CTRL_STOP_REQ] == 0u)
    {
        const uint32_t req = ctrl[CTRL_REQ_SEQ];
        if (req != last_seq)
        {
            const uint32_t job_addr = ctrl[CTRL_JOB_PTR];
            if (job_addr != 0u)
            {
                PspAudioMeJob* const job = (PspAudioMeJob*)(
                    (uintptr_t)UNCACHED_KERNEL_MASK | ((uintptr_t)job_addr & 0x1FFFFFFFu));
                if (job->magic == (uint32_t)PSP_AUDIO_ME_MAGIC && job->out_pcm)
                {
                    int vc = job->voice_count;
                    if (vc > PSP_AUDIO_ME_VOICES) vc = PSP_AUDIO_ME_VOICES;
                    for (int c = 0; c < vc; ++c)
                    {
                        PspAudioMeVoice& v = job->voices[c];
                        saved_ptrs[c] = v.data_ptr;
                        if (v.run && v.active && v.data_ptr && v.data_len > 0u)
                        {
                            v.data_ptr = (const unsigned char*)(
                                (uintptr_t)UNCACHED_KERNEL_MASK | ((uintptr_t)v.data_ptr & 0x1FFFFFFFu));
                        }
                    }
                    int16_t* const orig_out = job->out_pcm;
                    job->out_pcm = (int16_t*)(
                        (uintptr_t)UNCACHED_KERNEL_MASK | ((uintptr_t)orig_out & 0x1FFFFFFFu));

                    psp_audio_me_execute_job(job);

                    job->out_pcm = orig_out;
                    for (int c = 0; c < vc; ++c)
                    {
                        job->voices[c].data_ptr = saved_ptrs[c];
                    }

                    // Uncached read barrier drains ME DDR write-buffer before publishing ACK.
                    (void)*(volatile uint32_t*)job;
                    mist_sync();
                }
            }
            last_seq = req;
            ctrl[CTRL_ACK_SEQ] = req;
            mist_sync();
        }
        else
        {
            // Register-only idle backoff (~15-20 us from ME I-cache) so idle polling
            // consumes <0.02% of DDR bandwidth while keeping job wakeup latency <20 us.
            for (int d = 0; d < 1200; ++d)
            {
                __asm__ volatile("nop; nop; nop; nop" ::: "memory");
            }
        }
    }

    ctrl[CTRL_EXITED] = kMeWorkerExitedMagic;
    mist_sync();
}

extern "C" void psp_me_worker_trampoline(void);
__asm__(
    ".section .text\n"
    ".align 6\n"
    ".globl psp_me_worker_trampoline\n"
    ".ent psp_me_worker_trampoline\n"
    "psp_me_worker_trampoline:\n"
    ".set push\n"
    ".set noreorder\n"
    "addiu $sp, $sp, -16\n"
    "sw    $ra, 12($sp)\n"
    "jal   psp_me_worker_body\n"
    "move  $a0, $a1\n"
    "lw    $ra, 12($sp)\n"
    "addiu $sp, $sp, 16\n"
    "sync\n"
    "lui   $t0, 0xbfc0\n"
    "ori   $t0, $t0, 0x0700\n"
    "li    $t1, -567\n"
    "lui   $v0, 0x8830\n"
    "ori   $v0, $v0, 0x04c0\n"
    "jr    $v0\n"
    "sw    $t1, 0($t0)\n"
    ".set pop\n"
    ".end psp_me_worker_trampoline\n"
);

static int kcall_invoke(int (*fn)(void*), void* param)
{
    KernelCallArg args;
    memset(&args, 0, sizeof(args));
    args.arg1 = (uint32_t)(uintptr_t)param;
    const uintptr_t kaddr = (uintptr_t)CACHED_KERNEL_MASK | (uintptr_t)fn;
    int rc = kuKernelCall((void*)kaddr, &args);
    if (rc < 0) return rc;
    return (int)args.ret1;
}

static int k_select_table(void*)
{
    const uint32_t word = hw(ME_CORE_KERNEL_ADDR | 0x00000018u);
    if (word == 0x279c637cu) return ME_CORE_T2_IMG_TABLE;
    if (word == 0x279c1d44u) return ME_CORE_IMG_TABLE;
    return -1;
}

static int k_refresh_me(void*)
{
    int intr = sceKernelCpuSuspendIntr();
    hw(0xBFC0071Cu) = 0x71E6Cu;
    hw(0xBFC00704u) = 0x1Fu;
    mist_sync();

    hw(0xBFC00040u + 0x20u) = 0x20090003u;
    hw(0xBFC00040u + 0x24u) = 0x3C048840u;
    hw(0xBFC00040u + 0x28u) = 0u;
    mist_sync();

    const uint32_t prev_reset = hw(0xBC10004Cu);
    hw(0xBC10004Cu) = prev_reset | 0x34u;
    mist_sync();
    hw(0xBC10004Cu) = prev_reset & ~0x34u;
    mist_sync();
    sceKernelCpuResumeIntrWithSync(intr);
    return 0;
}

struct MistInjectArg
{
    uint32_t table_addr;
    uint32_t index;
    uint32_t target_addr;
};

static int k_inject_syscall(void* param)
{
    const MistInjectArg* arg = (const MistInjectArg*)param;
    const uint32_t dst = arg->table_addr + arg->index * 4u;
    s_dmac_word[0] = arg->target_addr;
    sceKernelDcacheWritebackRange(s_dmac_word, 64u);
    int state = sceKernelSuspendDispatchThread();
    dmacplus_clean_sc2me_channel();
    dmacplus_sc2me_word((uint32_t)(uintptr_t)s_dmac_word, dst);
    dmacplus_wait_sc2me_channel();
    sceKernelResumeDispatchThread(state);
    return 0;
}

struct MistTriggerArg
{
    uint32_t index;
    void* param;
};

static int k_trigger_task(void* param)
{
    const MistTriggerArg* trig = (const MistTriggerArg*)param;
    int intr = sceKernelCpuSuspendIntr();
    volatile uint32_t* p = (volatile uint32_t*)kMistSyscallParamsBase;
    p[0] = trig->index;
    p[1] = 0u;
    p[2] = trig->index;
    p[3] = (uint32_t)(uintptr_t)trig->param;
    p[4] = kMistCustomMagic;
    p[5] = 0u;
    p[6] = 0u;
    p[7] = 0u;
    p[8] = 0u;
    p[9] = 0u;

    hw(kMistStatusAddr) = 0u;
    mist_sync();
    hw(kMistSyscallParamsBase) = trig->index;
    mist_ddr_flush(5u);
    mist_emit_soft_irq();
    sceKernelCpuResumeIntrWithSync(intr);
    return 0;
}

static int mist_setup_hardware()
{
    sceKernelIcacheInvalidateAll();
    const int tid = kcall_invoke(k_select_table, NULL);
    s_table_id = tid;
    // Only Slim+ (PSP-2000/3000/Go/Street, T2_IMG_TABLE) has verified 0x71E6C refresh & 0x003CE870 table.
    if (tid != ME_CORE_T2_IMG_TABLE)
    {
        s_reason = (tid < 0) ? "unknown_me_witness" : "unsupported_fat_me_table";
        return 0;
    }
    s_syscall_table_addr = kMistT2TableAddr;

    if (kcall_invoke(k_refresh_me, NULL) < 0)
    {
        s_reason = "refresh_failed";
        return 0;
    }
    // Give ME a brief settle moment after reset release before DMACPLUS injection.
    sceKernelDelayThread(2000);

    MistInjectArg inj;
    inj.table_addr = s_syscall_table_addr;
    inj.index = kMistSyscallIndex;
    inj.target_addr = (uint32_t)CACHED_KERNEL_MASK | (uint32_t)(uintptr_t)&psp_me_worker_trampoline;
    if (kcall_invoke(k_inject_syscall, &inj) < 0)
    {
        s_reason = "inject_failed";
        return 0;
    }
    return 1;
}

static int mist_start_resident_worker()
{
    volatile uint32_t* const ctrl = sc_ctrl_uncached();
    // Make sure s_me_ctrl has no stale cached lines before ME accesses it uncached.
    sceKernelDcacheWritebackInvalidateRange(s_me_ctrl, sizeof(s_me_ctrl));
    for (int i = 0; i < 8; ++i) ctrl[i] = 0u;
    mist_sync();

    s_stop_requested = 0;
    s_ctrl_seq = 0u;
    s_worker_running = 0;

    MistTriggerArg trig;
    trig.index = kMistSyscallIndex;
    trig.param = (void*)&s_me_ctrl[0];
    if (kcall_invoke(k_trigger_task, &trig) < 0)
    {
        s_reason = "worker_trigger_failed";
        return 0;
    }

    for (uint32_t it = 0; it < 100u; ++it)
    {
        sceKernelDelayThread(500u);
        if (ctrl[CTRL_ALIVE] == kMeWorkerAliveMagic)
        {
            s_worker_running = 1;
            return 1;
        }
    }

    s_reason = "worker_start_timeout";
    return 0;
}

static void mist_stop_resident_worker()
{
    s_active = 0;
    s_stop_requested = 1;
    if (!s_worker_running) return;
    volatile uint32_t* const ctrl = sc_ctrl_uncached();
    ctrl[CTRL_STOP_REQ] = 1u;
    mist_sync();
    for (uint32_t it = 0; it < 30u; ++it)
    {
        if (ctrl[CTRL_EXITED] == kMeWorkerExitedMagic) break;
        sceKernelDelayThread(1000u);
    }
    s_worker_running = 0;
}

static void populate_selftest_job(PspAudioMeJob* job, const unsigned char* adpcm,
                                  size_t adpcm_bytes, int16_t* out_pcm, uint32_t seq)
{
    memset(job, 0, offsetof(PspAudioMeJob, mix_buf));
#ifdef __PSP__
    // Ensure zero dirty SC D-cache lines overlap ME's kseg1 mix_buf scratchpad.
    sceKernelDcacheWritebackInvalidateRange(job->mix_buf, (unsigned int)sizeof(job->mix_buf));
#endif
    job->magic = (uint32_t)PSP_AUDIO_ME_MAGIC;
    job->seq = seq;
    job->done_seq = 0u;
    job->voice_count = 3;
    job->out_pcm = out_pcm;

    // Voice 0: 1:1 22050Hz loop
    PspAudioMeVoice& v0 = job->voices[0];
    v0.data_ptr = adpcm;
    v0.data_base_cursor = 0u;
    v0.data_len = (uint32_t)adpcm_bytes;
    v0.size = (uint32_t)adpcm_bytes;
    v0.left = 12000;
    v0.right = 8000;
    v0.step = 65536u;
    v0.pcmpos = 28u;
    v0.run = 1;
    v0.active = 1;
    v0.loop = 1;

    // Voice 1: 2:1 44100Hz box-filter
    PspAudioMeVoice& v1 = job->voices[1];
    v1.data_ptr = adpcm;
    v1.data_base_cursor = 0u;
    v1.data_len = (uint32_t)adpcm_bytes;
    v1.size = (uint32_t)adpcm_bytes;
    v1.left = 6000;
    v1.right = 14000;
    v1.step = 131072u;
    v1.pcmpos = 28u;
    v1.run = 1;
    v1.active = 1;
    v1.loop = 1;

    // Voice 2: arbitrary pitch resampler (1.35x)
    PspAudioMeVoice& v2 = job->voices[2];
    v2.data_ptr = adpcm;
    v2.data_base_cursor = 0u;
    v2.data_len = (uint32_t)adpcm_bytes;
    v2.size = (uint32_t)adpcm_bytes;
    v2.left = 9000;
    v2.right = 9000;
    v2.step = 88473u;
    v2.pcmpos = 28u;
    v2.run = 1;
    v2.active = 1;
    v2.loop = 1;
}

static int run_me_selftest()
{
    const size_t adpcm_bytes = 64u * 16u;
    const size_t pcm_bytes = (size_t)(PSP_AUDIO_ME_OUT_FRAMES * 2) * sizeof(int16_t);
    PspAudioMeJob* me_job = (PspAudioMeJob*)memalign(64, sizeof(PspAudioMeJob));
    PspAudioMeJob* cpu_job = (PspAudioMeJob*)memalign(64, sizeof(PspAudioMeJob));
    int16_t* me_pcm = (int16_t*)memalign(64, pcm_bytes);
    int16_t* cpu_pcm = (int16_t*)memalign(64, pcm_bytes);
    unsigned char* adpcm = (unsigned char*)memalign(64, adpcm_bytes);
    if (!me_job || !cpu_job || !me_pcm || !cpu_pcm || !adpcm)
    {
        free(adpcm); free(cpu_pcm); free(me_pcm); free(cpu_job); free(me_job);
        s_reason = "selftest_oom";
        return 0;
    }

    // Build deterministic synthetic PS-ADPCM frames with filter=1..4, shift=2..5, loop flag 0x04/0x03.
    for (int f = 0; f < 64; ++f)
    {
        unsigned char* p = adpcm + f * 16;
        p[0] = (unsigned char)(((f % 4) + 1) << 4 | ((f % 4) + 2));
        p[1] = (f == 0) ? 0x04u : (f == 63 ? 0x03u : 0x00u);
        for (int b = 2; b < 16; ++b)
        {
            p[b] = (unsigned char)(((f * 37 + b * 19) ^ 0x5A) & 0xFF);
        }
    }

    populate_selftest_job(cpu_job, adpcm, adpcm_bytes, cpu_pcm, 1u);
    populate_selftest_job(me_job, adpcm, adpcm_bytes, me_pcm, 1u);
    memset(cpu_pcm, 0xCC, pcm_bytes);
    memset(me_pcm, 0xAA, pcm_bytes);

    s_active = 1;
    int passed = 1;
    // Run 16 consecutive blocks via zero-kuKernelCall resident uncached ME worker to verify bit-exact parity.
    for (uint32_t iter = 1u; iter <= 16u && passed; ++iter)
    {
        cpu_job->seq = iter;
        cpu_job->done_seq = 0u;
        me_job->seq = iter;
        me_job->done_seq = 0u;
        psp_audio_me_execute_job(cpu_job);
        const int ok = psp_me_run_audio_job(me_job, 100u);
        if (ok != 1)
        {
            passed = 0;
            s_reason = "selftest_timeout";
        }
        else if (me_job->done_seq != iter ||
                 me_job->out_peak != cpu_job->out_peak ||
                 me_job->out_audible != cpu_job->out_audible ||
                 memcmp(me_pcm, cpu_pcm, pcm_bytes) != 0)
        {
            passed = 0;
            s_reason = "selftest_mismatch";
        }
        else
        {
            for (int c = 0; c < 3; ++c)
            {
                if (me_job->voices[c].h1 != cpu_job->voices[c].h1 ||
                    me_job->voices[c].h2 != cpu_job->voices[c].h2 ||
                    me_job->voices[c].cursor != cpu_job->voices[c].cursor ||
                    me_job->voices[c].pcmpos != cpu_job->voices[c].pcmpos ||
                    me_job->voices[c].phase != cpu_job->voices[c].phase)
                {
                    passed = 0;
                    s_reason = "selftest_state_mismatch";
                    break;
                }
            }
        }
    }

    free(adpcm); free(cpu_pcm); free(me_pcm); free(cpu_job); free(me_job);
    if (!passed)
    {
        mist_stop_resident_worker();
        return 0;
    }
    // Reset stats so self-test job does not skew runtime audio job counter.
    s_jobs_ok = 0;
    s_me_wait_us = 0;
    s_selftest_ok = 1;
    s_reason = "MIST-resident-uncached";
    return 1;
}

#endif // __PSP__
} // namespace

extern "C" void psp_me_configure(int enabled)
{
    s_requested_enabled = enabled ? 1 : 0;
}

extern "C" void psp_me_configure_cpu_job(int cpu_job)
{
    s_cpu_job_mode = cpu_job ? 1 : 0;
}

extern "C" int psp_me_is_cpu_job_mode(void)
{
    return s_cpu_job_mode ? 1 : 0;
}

extern "C" void psp_me_request_stop_async(void)
{
    s_active = 0;
    s_stop_requested = 1;
#ifdef __PSP__
    if (s_worker_running && !s_cpu_job_mode)
    {
        /* Non-blocking signal inside power_callback(PSP_POWER_CB_SUSPENDING):
           never busy-spin on uncached DDR at priority 0x11 while scePower suspends. */
        volatile uint32_t* const ctrl = sc_ctrl_uncached();
        ctrl[CTRL_STOP_REQ] = 1u;
        mist_sync();
    }
#endif
}

extern "C" int psp_me_init(void)
{
    s_active = 0;
    s_worker_running = 0;
    s_stop_requested = 0;
    s_selftest_ok = 0;
    s_model = -1;
    s_table_id = -1;
    s_syscall_table_addr = 0;
    s_ctrl_seq = 0;
    s_jobs_ok = 0;
    s_jobs_fallback = 0;
    s_timeouts = 0;
    s_reinit_ok = 0;
    s_reinit_fail = 0;
    s_me_wait_us = 0;

    if (!s_requested_enabled)
    {
        s_reason = "disabled_by_marker";
        return 0;
    }

    if (s_cpu_job_mode)
    {
        s_active = 1;
        s_worker_running = 1;
        s_selftest_ok = 1;
        s_reason = "cpu-job-diag";
        return 1;
    }

#ifndef __PSP__
    s_reason = "non_psp_host";
    return 0;
#else
    // Detect KUBridge availability safely before touching kuKernelCall.
    // On PPSSPP or OFW without KUBridge, kuKernelGetModel() returns a negative error code.
    const int model = kuKernelGetModel();
    s_model = model;
    if (model < 0 || model > 16)
    {
        s_reason = "no_kubridge";
        return 0;
    }

    if (!mist_setup_hardware())
    {
        return 0;
    }
    if (!mist_start_resident_worker())
    {
        return 0;
    }
    platform_register_suspend_hook(psp_me_request_stop_async);
    if (!run_me_selftest())
    {
        platform_register_suspend_hook(NULL);
        mist_stop_resident_worker();
        return 0;
    }
    return 1;
#endif
}

extern "C" int psp_me_on_resume(void)
{
    if (s_cpu_job_mode) return 1;
    if (!s_requested_enabled || s_model < 0 || s_model > 16) return 0;
#ifndef __PSP__
    return 0;
#else
    s_active = 0;
    s_worker_running = 0;
    s_stop_requested = 0;
    if (mist_setup_hardware() && mist_start_resident_worker() && run_me_selftest())
    {
        platform_register_suspend_hook(psp_me_request_stop_async);
        ++s_reinit_ok;
        return 1;
    }
    ++s_reinit_fail;
    return 0;
#endif
}

extern "C" void psp_me_shutdown(void)
{
#ifdef __PSP__
    platform_register_suspend_hook(NULL);
    if (!s_cpu_job_mode) mist_stop_resident_worker();
    else { s_active = 0; s_worker_running = 0; s_stop_requested = 1; }
#else
    s_active = 0;
    s_worker_running = 0;
    s_stop_requested = 1;
#endif
}

extern "C" int psp_me_is_active(void)
{
    return (s_active && s_worker_running && !s_stop_requested) ? 1 : 0;
}

extern "C" int psp_me_run_audio_job(PspAudioMeJob* job, uint32_t timeout_ms)
{
    if (!s_active || !s_worker_running || s_stop_requested || !job || !job->out_pcm)
    {
        ++s_jobs_fallback;
        return 0;
    }
    if (s_cpu_job_mode)
    {
        (void)timeout_ms;
        psp_audio_me_execute_job(job);
        ++s_jobs_ok;
        return 1;
    }
#ifndef __PSP__
    (void)timeout_ms;
    ++s_jobs_fallback;
    return 0;
#else
    const size_t header_bytes = (offsetof(PspAudioMeJob, mix_buf) + 63u) & ~(size_t)63u;
    const size_t out_bytes = (size_t)(PSP_AUDIO_ME_OUT_FRAMES * 2) * sizeof(int16_t);
    int16_t* const out_pcm = job->out_pcm;
    const uint32_t expected_seq = job->seq;

    // 1. Flush active voice compressed buffers while job is still hot in SC D-cache.
    // Skip read-only sfx_slab buffers (already written back once on cache insert).
    int vc = job->voice_count;
    if (vc > PSP_AUDIO_ME_VOICES) vc = PSP_AUDIO_ME_VOICES;
    for (int c = 0; c < vc; ++c)
    {
        const PspAudioMeVoice& v = job->voices[c];
        if (v.run && v.active && !v.data_immutable && v.data_ptr && v.data_len > 0u)
        {
            uintptr_t a = 0;
            size_t sz = 0;
            psp_align_dcache_range((uintptr_t)v.data_ptr, v.data_len, &a, &sz);
            if (sz > 0u) sceKernelDcacheWritebackRange((void*)a, (unsigned int)sz);
        }
    }
    // 2. Writeback+Invalidate job header & output PCM LAST so SC D-cache holds zero lines of job/out_pcm while ME runs.
    sceKernelDcacheWritebackInvalidateRange(job, (unsigned int)header_bytes);
    sceKernelDcacheWritebackInvalidateRange(out_pcm, (unsigned int)out_bytes);

    uint32_t req = ++s_ctrl_seq;
    if (req == 0u) req = ++s_ctrl_seq;

    volatile uint32_t* const ctrl = sc_ctrl_uncached();
    const uint64_t t0 = platform_time_us();
    ctrl[CTRL_JOB_PTR] = (uint32_t)(uintptr_t)job;
    mist_sync();
    ctrl[CTRL_REQ_SEQ] = req;
    mist_sync();

    // Yield main CPU to game thread while resident uncached ME worker mixes the block.
    // ZERO kuKernelCall, ZERO sctrlKernelSetUserLevel, ZERO sctrlFlushCache, ZERO DDR flush.
    // Typical ME block takes 3.5..5.7 ms; sleep 2.0 ms first then poll at 700 us to cut
    // high-priority bfbb_audio (0x18) preemptions of main (0x20) by ~65%.
    const uint32_t initial_us = (timeout_ms >= 3u) ? 2000u : 400u;
    const uint32_t poll_us = 700u;
    const uint32_t budget_us = timeout_ms * 1000u;
    uint32_t waited_us = 0u;
    bool completed = false;
    while (waited_us <= budget_us)
    {
        const uint32_t step = (waited_us == 0u) ? initial_us : poll_us;
        sceKernelDelayThread(step);
        waited_us += step;
        if (ctrl[CTRL_ACK_SEQ] == req)
        {
            completed = true;
            break;
        }
        if (s_stop_requested)
        {
            break;
        }
    }
    s_me_wait_us += platform_time_us() - t0;

    if (!completed)
    {
        ++s_jobs_fallback;
        if (!s_stop_requested)
        {
            ++s_timeouts;
            s_active = 0;
            s_reason = "runtime_timeout";
        }
        ctrl[CTRL_STOP_REQ] = 1u;
        mist_sync();
        // Wait briefly for ME to finish its current block and become idle before CPU touches out_pcm.
        bool idle = false;
        for (uint32_t it = 0; it < 50u; ++it)
        {
            if (ctrl[CTRL_ACK_SEQ] == req || ctrl[CTRL_EXITED] == kMeWorkerExitedMagic)
            {
                idle = true;
                break;
            }
            sceKernelDelayThread(1000u);
        }
        if (!idle) return -1;
        sceKernelDcacheInvalidateRange(job, (unsigned int)header_bytes);
        sceKernelDcacheInvalidateRange(out_pcm, (unsigned int)out_bytes);
        return 0;
    }

    // Invalidate only the exact 64B-aligned job header & PCM output ranges on main CPU.
    sceKernelDcacheInvalidateRange(job, (unsigned int)header_bytes);
    sceKernelDcacheInvalidateRange(out_pcm, (unsigned int)out_bytes);

    if (job->done_seq != expected_seq)
    {
        ++s_jobs_fallback;
        s_active = 0;
        s_reason = "seq_mismatch";
        ctrl[CTRL_STOP_REQ] = 1u;
        mist_sync();
        return 0;
    }

    ++s_jobs_ok;
    return 1;
#endif
}

extern "C" void psp_me_get_stats(struct PspMeStats* out)
{
    if (!out) return;
    out->enabled = (uint32_t)(s_active && s_worker_running && !s_stop_requested ? 1 : 0);
    out->selftest_ok = (uint32_t)s_selftest_ok;
    out->model = (uint32_t)(s_model >= 0 ? s_model : 0);
    out->table_id = (uint32_t)(s_table_id >= 0 ? s_table_id : 0);
    out->jobs_ok = s_jobs_ok;
    out->jobs_fallback = s_jobs_fallback;
    out->timeouts = s_timeouts;
    out->reinit_ok = s_reinit_ok;
    out->reinit_fail = s_reinit_fail;
    out->me_wait_us = s_me_wait_us;
    out->reason = s_reason;
}
