#ifndef BFBB_PLATFORM_H
#define BFBB_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    float stick_x, stick_y;
    float raw_stick_x, raw_stick_y; /* PSP centered units; player applies source deadzone. */
    int exit_requested, toggle_pressed;
    uint32_t buttons, pressed;
} BfbbInput;

typedef struct {
    size_t tracked_live, tracked_peak;
    size_t kernel_free, kernel_largest;
} BfbbMemory;

typedef enum {
    BFBB_FX_WATERFALL_MIST, BFBB_FX_ROBOT_SMOKE, BFBB_FX_SHINY_SPARKLES, BFBB_FX_COUNT
} BfbbParticleEffect;

typedef struct {
    unsigned draw_us[BFBB_FX_COUNT], particles[BFBB_FX_COUNT];
    unsigned indexed_batches, indexed_quads, portal_atomics, portal_meshes;
    unsigned world_us, opaque_us, alpha_and_fx_us, skin_us, shadows_us, post_us;
    unsigned shadow_gather_us, shadow_clip_us, shadow_bounds_rejects;
} BfbbFrameEffects;

int platform_init(void);
void platform_shutdown(void);
int platform_running(void);
int platform_power_suspended(void);
unsigned platform_resume_generation(void);
uint64_t platform_time_us(void);
void platform_input(BfbbInput *input);
void platform_log(const char *format, ...);
void platform_set_gameplay_log_defer(int defer);
void platform_flush_logs(void);
void platform_frame_log(unsigned frame, uint64_t interval, uint64_t cpu, uint64_t gpu_wait,
                        BfbbMemory memory);
int platform_frame_effects_enabled(void);
void platform_frame_log_effects(unsigned frame, uint64_t interval, uint64_t cpu, uint64_t gpu_wait,
                                BfbbMemory memory, const BfbbFrameEffects *effects);
void *platform_allocate(size_t size);
void platform_free(void *pointer);
BfbbMemory platform_memory(void);
void platform_probe_heap(void);
void platform_input_replay_start(void);
int platform_check_file(void);
void *platform_read_file(const char *path, size_t *size, size_t maximum);
void platform_fpu_thread_init(uint32_t *before_out, uint32_t *after_out);
void platform_ms_io_lock(void);
int platform_ms_io_trylock(void);
void platform_ms_io_unlock(void);
int platform_wait_ms_ready(unsigned max_wait_ms);
int platform_ms_read_chunked(int fd, void *dst, size_t size);
int platform_ms_write_chunked(int fd, const void *src, size_t size);
void platform_register_suspend_hook(void (*hook)(void));
void platform_register_ge_suspend_hook(void (*hook)(void));

#endif
