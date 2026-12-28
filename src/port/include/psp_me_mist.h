#ifndef PSP_ME_MIST_H
#define PSP_ME_MIST_H

#include "psp_audio_me_job.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PspMeStats
{
    uint32_t enabled;
    uint32_t selftest_ok;
    uint32_t model;
    uint32_t table_id;
    uint32_t jobs_ok;
    uint32_t jobs_fallback;
    uint32_t timeouts;
    uint32_t reinit_ok;
    uint32_t reinit_fail;
    uint64_t me_wait_us;
    const char* reason;
};

// Configure whether Media Engine offload is permitted (0 when me-off.txt is present).
void psp_me_configure(int enabled);

// Optional A/B control: execute iAudio's ME-job branch on main CPU without touching ME hardware.
void psp_me_configure_cpu_job(int cpu_job);

// Returns 1 if me-cpu-job.txt is active.
int psp_me_is_cpu_job_mode(void);

// Initialize MIST ME bridge and run bit-exact 4096-sample ADPCM self-test.
// Returns 1 if ME is active and verified, 0 if clean 1-core CPU fallback is active.
int psp_me_init(void);

// Re-inject MIST syscall after PSP sleep/resume (firmware reloads ME image on resume).
int psp_me_on_resume(void);

// Shutdown ME state cleanly (signals resident ME worker to return to 0x883004C0).
void psp_me_shutdown(void);

// Lock-free, ISR/callback-safe request to stop resident ME worker before PSP sleep/standby.
void psp_me_request_stop_async(void);

// Returns 1 if ME is currently active and ready for audio jobs.
int psp_me_is_active(void);

// Run an audio mixer job on the Media Engine with timeout protection (ms).
// Returns 1 on verified completion (job->done_seq == job->seq), 0 if caller should run CPU fallback.
int psp_me_run_audio_job(PspAudioMeJob* job, uint32_t timeout_ms);

void psp_me_get_stats(struct PspMeStats* out);

#ifdef __cplusplus
}
#endif

#endif
