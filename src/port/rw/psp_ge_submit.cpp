// GE submission policy for PSPDEV v20261001 (libpspgu ABI verified by objdump).
// Independently implemented; design references and licenses: docs/GE_SUBMISSION_20261205.md.
#include "psp_ge_submit.h"
#include <pspgu.h>
#include <pspge.h>
#include <pspkernel.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
extern "C" {
#include "platform.h"
struct BfGuDisplayList { unsigned* start; unsigned* current; int parent_context; };
extern BfGuDisplayList* gu_list;
extern int gu_curr_context;
extern int ge_list_executed[2];
extern int gu_object_stack_depth __attribute__((weak));
int __real_sceGuStart(int, void*);
int __real_sceGuFinishId(unsigned);
void __real_sceGuDrawArray(int, int, int, const void*, const void*);
void* __real_sceGuGetMemory(int);
void __real_sceGuClear(int);
int __real_sceGeListUpdateStallAddr(int, void*);
int __wrap_sceGeListUpdateStallAddr(int, void*);
}
#ifndef BFBB_GE_HOST_TEST
typedef char BfGuAbiSize[(sizeof(BfGuDisplayList) == 12) ? 1 : -1];
typedef char BfGuAbiCurrent[(offsetof(BfGuDisplayList, current) == 4) ? 1 : -1];
#endif

namespace {
uintptr_t cached_address(const void* p) {
#ifdef BFBB_GE_HOST_TEST
    return (uintptr_t)p;
#else
    return (uintptr_t)p & ~(uintptr_t)0x40000000u;
#endif
}
void* ge_address(uintptr_t p) {
#ifdef BFBB_GE_HOST_TEST
    return (void*)p;
#else
    return (void*)(p | 0x40000000u);
#endif
}
struct State {
    uintptr_t begin, end, written, hold;
    bool batch, cache, active, drawing, allocating, list_kicked, kick_after_env, adaptive;
    unsigned first_kick, batch_draws, heavy_batch_draws, adaptive_ema_us, adaptive_switches;
    unsigned pending, lists, draws, published, deferred, early_kicks, writebacks, errors, rejected, peak;
} s;
enum {
    kEarlyKickDraws = 4u,
    kBatchDraws = 12u,
    kAdaptiveHeavyBatchDraws = 32u,
    kAdaptiveEnterUs = 28500u,
    kAdaptiveExitUs = 25000u,
    kFinishReserveBytes = 64u
};
bool owned() {
    return s.active && gu_curr_context == GU_DIRECT && gu_list &&
           cached_address(gu_list->start) == s.begin;
}
bool room(unsigned bytes) {
    const uintptr_t p = cached_address(gu_list->current);
    return p >= s.begin && p <= s.end && bytes <= s.end - p;
}
}

void psp_ge_submit_configure(void* list, unsigned bytes, bool batch, bool cached) {
    s = State();
    s.begin = cached_address(list);
    // Cache operations must not share lines with unrelated writable objects.
    if (!list || (s.begin & 63) || (bytes & 63) || bytes < 512 || s.begin + bytes < s.begin) {
        s.errors++; return;
    }
    s.end = s.begin + bytes;
    s.batch = batch; s.cache = cached;
    s.first_kick = kEarlyKickDraws;
    s.batch_draws = kBatchDraws;
    s.heavy_batch_draws = kAdaptiveHeavyBatchDraws;
    s.kick_after_env = false;
    s.adaptive = false;
}
void psp_ge_submit_set_kick_policy(unsigned first_kick, unsigned batch_draws, bool kick_after_env) {
    s.adaptive = false;
    s.first_kick = first_kick ? first_kick : 1u;
    s.batch_draws = batch_draws ? batch_draws : 1u;
    s.kick_after_env = kick_after_env;
}
void psp_ge_submit_set_adaptive(bool enable, unsigned heavy_batch_draws) {
    s.adaptive = enable;
    s.heavy_batch_draws = heavy_batch_draws ? heavy_batch_draws : (unsigned)kAdaptiveHeavyBatchDraws;
    s.adaptive_ema_us = 0u;
    s.first_kick = kEarlyKickDraws;
    s.batch_draws = kBatchDraws;
    s.kick_after_env = false;
}
void psp_ge_submit_update_adaptive(unsigned frame_work_us) {
    if (!s.adaptive || !s.batch || frame_work_us == 0u) return;
    // Clamp transient scene-load/resume spikes so one hitch does not pin the EMA.
    if (frame_work_us > 80000u) frame_work_us = 80000u;
    if (s.adaptive_ema_us == 0u) {
        s.adaptive_ema_us = frame_work_us;
    } else {
        s.adaptive_ema_us = s.adaptive_ema_us - (s.adaptive_ema_us >> 3) + (frame_work_us >> 3);
    }
    if (!s.kick_after_env && s.adaptive_ema_us >= kAdaptiveEnterUs) {
        s.first_kick = 0xFFFFFFFFu;
        s.batch_draws = s.heavy_batch_draws;
        s.kick_after_env = true;
        s.adaptive_switches++;
    } else if (s.kick_after_env && s.adaptive_ema_us <= kAdaptiveExitUs) {
        s.first_kick = kEarlyKickDraws;
        s.batch_draws = kBatchDraws;
        s.kick_after_env = false;
        s.adaptive_switches++;
    }
}
void psp_ge_submit_kick_now() {
    if (!s.kick_after_env || !owned() || !s.batch || s.list_kicked || s.allocating) return;
    const uintptr_t cur = cached_address(gu_list->current);
    if (cur <= s.written) return;
    __wrap_sceGeListUpdateStallAddr(ge_list_executed[0], gu_list->current);
}
bool psp_ge_submit_near_full(unsigned reserve_bytes) {
    if (!owned()) return false;
    return !room(reserve_bytes + kFinishReserveBytes);
}
void psp_ge_submit_report() {
    platform_log("GeSubmit: batch=%u cached=%u first_kick=%u batch_draws=%u after_env=%u auto=%u switches=%u lists=%u draws=%u published=%u early_kicks=%u deferred=%u writebacks=%u errors=%u rejected=%u peak_bytes=%u",
        s.batch, s.cache, s.first_kick, s.batch_draws, s.kick_after_env ? 1u : 0u, s.adaptive ? 1u : 0u, s.adaptive_switches, s.lists, s.draws, s.published, s.early_kicks, s.deferred, s.writebacks, s.errors, s.rejected, s.peak);
}

extern "C" int __wrap_sceGuStart(int context, void* list) {
    const bool managed = context == GU_DIRECT && cached_address(list) == s.begin && s.end > s.begin;
    if (context == GU_DIRECT) { s.active = false; s.list_kicked = false; s.pending = 0; s.hold = 0; }
    // The renderer fences before every reuse. The pinned SDK's first-start and
    // framebuffer prologue fit in 512 bytes (checked by objdump). Evict those
    // lines BEFORE its uncached writes; the rest is only ever written cached.
    if (managed && s.cache)
        sceKernelDcacheWritebackInvalidateRange((void*)s.begin, 512);
    int result = __real_sceGuStart(context, list);
    if (!managed || result < 0) return result;
    s.active = true; s.lists++;
    s.written = s.begin; // includes uncached SDK prologue's partial cache line
    if (s.cache) {
        gu_list->start = (unsigned*)cached_address(gu_list->start);
        gu_list->current = (unsigned*)cached_address(gu_list->current);
    }
    return result;
}

extern "C" int __wrap_sceGeListUpdateStallAddr(int qid, void* stall) {
    if (!s.active || qid != ge_list_executed[0])
        return __real_sceGeListUpdateStallAddr(qid, stall);
    const uintptr_t to = cached_address(stall);
    if (to < s.begin || to > s.end || (to & 3) || to < s.written) {
        s.errors++; return -1; // never expose unwritten/out-of-buffer memory
    }
    if (to - s.begin > s.peak) s.peak = (unsigned)(to - s.begin);
    // SDK GetMemory publishes a jump BEFORE its returned payload is filled.
    // Leave GE at the previous stall; the next draw/control publication is safe.
    if (s.allocating) { s.deferred++; return 0; }
    const unsigned threshold = s.list_kicked ? s.batch_draws : s.first_kick;
    if (s.drawing && s.batch && ++s.pending < threshold) { s.deferred++; return 0; }
    if (s.cache) {
        uintptr_t from = s.written;
        if (s.hold && s.hold < from) from = s.hold;
        from &= ~(uintptr_t)63;
        if (to > from) {
            // Repeat the last partial cache line: later commands can share it.
            sceKernelDcacheWritebackRange((void*)from, (unsigned)(to - from));
            s.writebacks++;
        }
    }
    const int result = __real_sceGeListUpdateStallAddr(qid, ge_address(to));
    if (result < 0) { s.errors++; return result; }
    s.written = to; s.pending = 0; s.published++;
    if (!s.list_kicked) { s.list_kicked = true; if (s.drawing && s.batch) s.early_kicks++; }
    return result;
}

static __attribute__((noinline)) void publish_draw_stall_slow(unsigned* cur) {
    const uintptr_t to = cached_address(cur);
    if (__builtin_expect(to < s.begin || to > s.end || (to & 3u) || to < s.written, 0)) {
        s.errors++;
        return;
    }
    if (to - s.begin > s.peak) s.peak = (unsigned)(to - s.begin);
    if (s.cache) {
        uintptr_t from = s.written;
        if (s.hold && s.hold < from) from = s.hold;
        from &= ~(uintptr_t)63;
        if (to > from) {
            sceKernelDcacheWritebackRange((void*)from, (unsigned)(to - from));
            s.writebacks++;
        }
    }
    const int result = __real_sceGeListUpdateStallAddr(ge_list_executed[0], ge_address(to));
    if (result < 0) {
        s.errors++;
        return;
    }
    s.written = to;
    s.pending = 0;
    s.published++;
    if (!s.list_kicked) {
        s.list_kicked = true;
        if (s.batch) s.early_kicks++;
    }
}

#if defined(PSP) && !defined(BFBB_GE_HOST_TEST)
#define PSP_HOT_SKIN_SECTION __attribute__((section(".text.hot_skin")))
#else
#define PSP_HOT_SKIN_SECTION
#endif

extern "C" PSP_HOT_SKIN_SECTION void __wrap_sceGuDrawArray(int prim, int vtype, int count, const void* indices, const void* vertices) {
    if (__builtin_expect(owned(), 1)) {
        // Six is SDK's maximum emitted word count; keep reserve for FINISH/END.
        if (__builtin_expect(!room(24u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return;
        }
        unsigned* cur = gu_list->current;
        if (vtype) {
            *cur++ = 0x12000000u | ((unsigned)vtype & 0x00FFFFFFu);
        }
        if (indices) {
            const uint32_t iaddr = (uint32_t)(uintptr_t)indices;
            cur[0] = 0x10000000u | ((iaddr >> 8) & 0x000F0000u);
            cur[1] = 0x02000000u | (iaddr & 0x00FFFFFFu);
            cur += 2;
        }
        if (vertices) {
            const uint32_t vaddr = (uint32_t)(uintptr_t)vertices;
            cur[0] = 0x10000000u | ((vaddr >> 8) & 0x000F0000u);
            cur[1] = 0x01000000u | (vaddr & 0x00FFFFFFu);
            cur += 2;
        }
        *cur++ = 0x04000000u | (((unsigned)prim << 16) | ((unsigned)count & 0xFFFFu));
        gu_list->current = cur;
        s.draws++;
        const bool in_object = (&gu_object_stack_depth != NULL) && (gu_object_stack_depth != 0);
        if (__builtin_expect(!in_object, 1)) {
            if (__builtin_expect(s.allocating, 0)) {
                s.deferred++;
                return;
            }
            const unsigned threshold = s.list_kicked ? s.batch_draws : s.first_kick;
            if (__builtin_expect(s.batch && ++s.pending < threshold, 1)) {
                s.deferred++;
                return;
            }
            publish_draw_stall_slow(cur);
        }
        return;
    }
    __real_sceGuDrawArray(prim, vtype, count, indices, vertices);
}

extern "C" void* __wrap_sceGuGetMemory(int bytes) {
    if (!owned() || (!s.batch && !s.cache)) return __real_sceGuGetMemory(bytes);
    if (bytes < 0 || (unsigned)bytes > 0x7ffffff0u - kFinishReserveBytes ||
        !room((((unsigned)bytes + 3u) & ~3u) + 8u + kFinishReserveBytes)) {
        s.errors++; s.rejected++; return NULL;
    }
    const uintptr_t at = cached_address(gu_list->current);
    if (!s.hold || at < s.hold) s.hold = at;
    s.allocating = true;
    void* memory = __real_sceGuGetMemory(bytes);
    s.allocating = false;
    // Unknown callers can fill blocks late: retain hold until list finish.
    return memory;
}

extern "C" void __wrap_sceGuClear(int flags) {
    const bool managed = owned();
    // SDK clear is the port's only list-memory caller. It fills ALL allocated
    // vertices before returning. Do not retain its range for the whole frame.
    if (managed && !room(512u + kFinishReserveBytes)) { s.errors++; s.rejected++; return; }
    const uintptr_t previous_hold = s.hold;
    __real_sceGuClear(flags);
    if (managed) {
        s.hold = previous_hold;
    }
}

extern "C" int __wrap_sceGuFinishId(unsigned id) {
    const bool managed = owned();
    // Not marked drawing: the final SDK FINISH/END publication is unconditional.
    if (managed && !room(8)) { s.errors++; s.rejected++; return -1; }
    const int result = __real_sceGuFinishId(id);
    if (managed && result >= 0) { s.active = false; s.list_kicked = false; s.hold = 0; s.pending = 0; }
    return result;
}

static inline uint32_t ge_float_bits(float v) {
    uint32_t u;
    memcpy(&u, &v, 4);
    return u;
}

static inline bool read_finite_matrix4x3(const float* mat16, uint32_t w[12]) {
    if (!mat16) return false;
    w[0]  = ge_float_bits(mat16[0]);
    w[1]  = ge_float_bits(mat16[1]);
    w[2]  = ge_float_bits(mat16[2]);
    w[3]  = ge_float_bits(mat16[4]);
    w[4]  = ge_float_bits(mat16[5]);
    w[5]  = ge_float_bits(mat16[6]);
    w[6]  = ge_float_bits(mat16[8]);
    w[7]  = ge_float_bits(mat16[9]);
    w[8]  = ge_float_bits(mat16[10]);
    w[9]  = ge_float_bits(mat16[12]);
    w[10] = ge_float_bits(mat16[13]);
    w[11] = ge_float_bits(mat16[14]);
    uint32_t bad = 0u;
    for (int i = 0; i < 12; ++i) {
        bad |= ((w[i] & 0x7F800000u) >= ((127u + 24u) << 23)) ? 1u : 0u;
    }
    return bad == 0u;
}

static inline void write_matrix4x3_words(unsigned* cur, unsigned header, unsigned data_hi, const uint32_t w[12]) {
    cur[0]  = header;
    cur[1]  = data_hi | (w[0]  >> 8);
    cur[2]  = data_hi | (w[1]  >> 8);
    cur[3]  = data_hi | (w[2]  >> 8);
    cur[4]  = data_hi | (w[3]  >> 8);
    cur[5]  = data_hi | (w[4]  >> 8);
    cur[6]  = data_hi | (w[5]  >> 8);
    cur[7]  = data_hi | (w[6]  >> 8);
    cur[8]  = data_hi | (w[7]  >> 8);
    cur[9]  = data_hi | (w[8]  >> 8);
    cur[10] = data_hi | (w[9]  >> 8);
    cur[11] = data_hi | (w[10] >> 8);
    cur[12] = data_hi | (w[11] >> 8);
}

static inline void write_bone_matrix4x3_direct(unsigned* cur, unsigned header, const float* mat16, bool scale16) {
    cur[0] = header;
    if (scale16) {
        const float k16 = 16.0f;
        cur[1]  = 0x2B000000u | (ge_float_bits(mat16[0] * k16) >> 8);
        cur[2]  = 0x2B000000u | (ge_float_bits(mat16[1] * k16) >> 8);
        cur[3]  = 0x2B000000u | (ge_float_bits(mat16[2] * k16) >> 8);
        cur[4]  = 0x2B000000u | (ge_float_bits(mat16[4] * k16) >> 8);
        cur[5]  = 0x2B000000u | (ge_float_bits(mat16[5] * k16) >> 8);
        cur[6]  = 0x2B000000u | (ge_float_bits(mat16[6] * k16) >> 8);
        cur[7]  = 0x2B000000u | (ge_float_bits(mat16[8] * k16) >> 8);
        cur[8]  = 0x2B000000u | (ge_float_bits(mat16[9] * k16) >> 8);
        cur[9]  = 0x2B000000u | (ge_float_bits(mat16[10] * k16) >> 8);
    } else {
        cur[1]  = 0x2B000000u | (ge_float_bits(mat16[0]) >> 8);
        cur[2]  = 0x2B000000u | (ge_float_bits(mat16[1]) >> 8);
        cur[3]  = 0x2B000000u | (ge_float_bits(mat16[2]) >> 8);
        cur[4]  = 0x2B000000u | (ge_float_bits(mat16[4]) >> 8);
        cur[5]  = 0x2B000000u | (ge_float_bits(mat16[5]) >> 8);
        cur[6]  = 0x2B000000u | (ge_float_bits(mat16[6]) >> 8);
        cur[7]  = 0x2B000000u | (ge_float_bits(mat16[8]) >> 8);
        cur[8]  = 0x2B000000u | (ge_float_bits(mat16[9]) >> 8);
        cur[9]  = 0x2B000000u | (ge_float_bits(mat16[10]) >> 8);
    }
    cur[10] = 0x2B000000u | (ge_float_bits(mat16[12]) >> 8);
    cur[11] = 0x2B000000u | (ge_float_bits(mat16[13]) >> 8);
    cur[12] = 0x2B000000u | (ge_float_bits(mat16[14]) >> 8);
}

#ifndef BFBB_GE_HOST_TEST
__attribute__((noinline, cold))
static void emit_model_matrix_unowned_cold(const float* mat16) {
    sceGuSetMatrix(GU_MODEL, (const ScePspFMatrix4*)mat16);
}

__attribute__((noinline, cold))
static void emit_bone_matrix_unowned_cold(unsigned slot, const float* mat16, bool scale16) {
    if (scale16) {
        ScePspFMatrix4 tmp;
        const float k16 = 16.0f;
        tmp.x.x = mat16[0] * k16; tmp.x.y = mat16[1] * k16; tmp.x.z = mat16[2] * k16; tmp.x.w = 0.0f;
        tmp.y.x = mat16[4] * k16; tmp.y.y = mat16[5] * k16; tmp.y.z = mat16[6] * k16; tmp.y.w = 0.0f;
        tmp.z.x = mat16[8] * k16; tmp.z.y = mat16[9] * k16; tmp.z.z = mat16[10] * k16; tmp.z.w = 0.0f;
        tmp.w.x = mat16[12];      tmp.w.y = mat16[13];      tmp.w.z = mat16[14];      tmp.w.w = 1.0f;
        sceGuBoneMatrix((int)slot, &tmp);
    } else {
        sceGuBoneMatrix((int)slot, (const ScePspFMatrix4*)mat16);
    }
}

__attribute__((noinline, cold))
static void emit_tex_q16_unowned_cold(bool enable) {
    if (enable) {
        sceGuTexScale(16.0f, 16.0f);
        sceGuTexOffset(-16.0f, -16.0f);
    } else {
        sceGuTexScale(1.0f, 1.0f);
        sceGuTexOffset(0.0f, 0.0f);
    }
}

__attribute__((noinline, cold))
static void emit_tex_scale_offset_unowned_cold(float su, float sv, float ou, float ov) {
    sceGuTexScale(su, sv);
    sceGuTexOffset(ou, ov);
}
#endif

PSP_HOT_SKIN_SECTION bool psp_ge_emit_model_matrix(const float* mat16) {
    if (__builtin_expect(!mat16, 0)) return false;
    const uint32_t kMaxExp = (127u + 24u) << 23;
    const uint32_t b0  = ge_float_bits(mat16[0]);
    const uint32_t b1  = ge_float_bits(mat16[1]);
    const uint32_t b2  = ge_float_bits(mat16[2]);
    const uint32_t b3  = ge_float_bits(mat16[4]);
    const uint32_t b4  = ge_float_bits(mat16[5]);
    const uint32_t b5  = ge_float_bits(mat16[6]);
    const uint32_t b6  = ge_float_bits(mat16[8]);
    const uint32_t b7  = ge_float_bits(mat16[9]);
    const uint32_t b8  = ge_float_bits(mat16[10]);
    const uint32_t b9  = ge_float_bits(mat16[12]);
    const uint32_t b10 = ge_float_bits(mat16[13]);
    const uint32_t b11 = ge_float_bits(mat16[14]);
    uint32_t bad = 0u;
    bad |= ((b0  & 0x7F800000u) >= kMaxExp);
    bad |= ((b1  & 0x7F800000u) >= kMaxExp);
    bad |= ((b2  & 0x7F800000u) >= kMaxExp);
    bad |= ((b3  & 0x7F800000u) >= kMaxExp);
    bad |= ((b4  & 0x7F800000u) >= kMaxExp);
    bad |= ((b5  & 0x7F800000u) >= kMaxExp);
    bad |= ((b6  & 0x7F800000u) >= kMaxExp);
    bad |= ((b7  & 0x7F800000u) >= kMaxExp);
    bad |= ((b8  & 0x7F800000u) >= kMaxExp);
    bad |= ((b9  & 0x7F800000u) >= kMaxExp);
    bad |= ((b10 & 0x7F800000u) >= kMaxExp);
    bad |= ((b11 & 0x7F800000u) >= kMaxExp);
    if (__builtin_expect(bad != 0u, 0)) return false;
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(52u + kFinishReserveBytes), 0)) { s.errors++; s.rejected++; return false; }
        unsigned* cur = gu_list->current;
        cur[0]  = 0x3A000000u;
        cur[1]  = 0x3B000000u | (b0  >> 8);
        cur[2]  = 0x3B000000u | (b1  >> 8);
        cur[3]  = 0x3B000000u | (b2  >> 8);
        cur[4]  = 0x3B000000u | (b3  >> 8);
        cur[5]  = 0x3B000000u | (b4  >> 8);
        cur[6]  = 0x3B000000u | (b5  >> 8);
        cur[7]  = 0x3B000000u | (b6  >> 8);
        cur[8]  = 0x3B000000u | (b7  >> 8);
        cur[9]  = 0x3B000000u | (b8  >> 8);
        cur[10] = 0x3B000000u | (b9  >> 8);
        cur[11] = 0x3B000000u | (b10 >> 8);
        cur[12] = 0x3B000000u | (b11 >> 8);
        gu_list->current = cur + 13;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    emit_model_matrix_unowned_cold(mat16);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        cur[0]  = 0x3A000000u;
        cur[1]  = 0x3B000000u | (b0  >> 8);
        cur[2]  = 0x3B000000u | (b1  >> 8);
        cur[3]  = 0x3B000000u | (b2  >> 8);
        cur[4]  = 0x3B000000u | (b3  >> 8);
        cur[5]  = 0x3B000000u | (b4  >> 8);
        cur[6]  = 0x3B000000u | (b5  >> 8);
        cur[7]  = 0x3B000000u | (b6  >> 8);
        cur[8]  = 0x3B000000u | (b7  >> 8);
        cur[9]  = 0x3B000000u | (b8  >> 8);
        cur[10] = 0x3B000000u | (b9  >> 8);
        cur[11] = 0x3B000000u | (b10 >> 8);
        cur[12] = 0x3B000000u | (b11 >> 8);
        gu_list->current = cur + 13;
    }
#endif
    return true;
}

bool psp_ge_emit_bone_matrix(unsigned slot, const float* mat16) {
    uint32_t w[12];
    if (__builtin_expect(slot >= 8u || !read_finite_matrix4x3(mat16, w), 0)) return false;
    const unsigned header = 0x2A000000u | (slot * 12u);
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(52u + kFinishReserveBytes), 0)) { s.errors++; s.rejected++; return false; }
        unsigned* cur = gu_list->current;
        write_matrix4x3_words(cur, header, 0x2B000000u, w);
        gu_list->current = cur + 13;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    sceGuBoneMatrix((int)slot, (const ScePspFMatrix4*)mat16);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        write_matrix4x3_words(cur, header, 0x2B000000u, w);
        gu_list->current = cur + 13;
    }
#endif
    return true;
}

bool psp_ge_matrix4x3_is_finite(const float* mat16) {
    uint32_t w[12];
    return read_finite_matrix4x3(mat16, w);
}

PSP_HOT_SKIN_SECTION __attribute__((noinline))
bool psp_ge_emit_bone_matrix_trusted_ex(unsigned slot, const float* mat16, bool scale16) {
    if (__builtin_expect(slot >= 8u || !mat16, 0)) return false;
    const unsigned header = 0x2A000000u | (slot * 12u);
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(52u + kFinishReserveBytes), 0)) { s.errors++; s.rejected++; return false; }
        unsigned* cur = gu_list->current;
        write_bone_matrix4x3_direct(cur, header, mat16, scale16);
        gu_list->current = cur + 13;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    emit_bone_matrix_unowned_cold(slot, mat16, scale16);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        write_bone_matrix4x3_direct(cur, header, mat16, scale16);
        gu_list->current = cur + 13;
    }
#endif
    return true;
}

bool psp_ge_emit_bone_matrix_trusted(unsigned slot, const float* mat16) {
    return psp_ge_emit_bone_matrix_trusted_ex(slot, mat16, false);
}

bool psp_ge_emit_bone_batch_trusted(const uint8_t* slots, const float* const* mats, unsigned count) {
    if (count == 0u) return true;
    if (__builtin_expect(!slots || !mats || count > 8u, 0)) return false;
    for (unsigned i = 0u; i < count; ++i) {
        if (__builtin_expect(slots[i] >= 8u || !mats[i], 0)) return false;
    }
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(count * 52u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        for (unsigned i = 0u; i < count; ++i) {
            write_bone_matrix4x3_direct(cur, 0x2A000000u | ((unsigned)slots[i] * 12u), mats[i], false);
            cur += 13;
        }
        gu_list->current = cur;
        return true;
    }
    for (unsigned i = 0u; i < count; ++i) {
        if (!psp_ge_emit_bone_matrix_trusted(slots[i], mats[i])) return false;
    }
    return true;
}

bool psp_ge_emit_tex_q16_fast(bool enable) {
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(16u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        if (enable) {
            cur[0] = 0x48418000u;
            cur[1] = 0x49418000u;
            cur[2] = 0x4AC18000u;
            cur[3] = 0x4BC18000u;
        } else {
            cur[0] = 0x483F8000u;
            cur[1] = 0x493F8000u;
            cur[2] = 0x4A000000u;
            cur[3] = 0x4B000000u;
        }
        gu_list->current = cur + 4;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    emit_tex_q16_unowned_cold(enable);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        if (enable) {
            cur[0] = 0x48418000u;
            cur[1] = 0x49418000u;
            cur[2] = 0x4AC18000u;
            cur[3] = 0x4BC18000u;
        } else {
            cur[0] = 0x483F8000u;
            cur[1] = 0x493F8000u;
            cur[2] = 0x4A000000u;
            cur[3] = 0x4B000000u;
        }
        gu_list->current = cur + 4;
    }
#endif
    return true;
}

bool psp_ge_emit_tex_scale_offset_fast(float su, float sv, float ou, float ov) {
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(16u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        cur[0] = 0x48000000u | (ge_float_bits(su) >> 8);
        cur[1] = 0x49000000u | (ge_float_bits(sv) >> 8);
        cur[2] = 0x4A000000u | (ge_float_bits(ou) >> 8);
        cur[3] = 0x4B000000u | (ge_float_bits(ov) >> 8);
        gu_list->current = cur + 4;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    emit_tex_scale_offset_unowned_cold(su, sv, ou, ov);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        cur[0] = 0x48000000u | (ge_float_bits(su) >> 8);
        cur[1] = 0x49000000u | (ge_float_bits(sv) >> 8);
        cur[2] = 0x4A000000u | (ge_float_bits(ou) >> 8);
        cur[3] = 0x4B000000u | (ge_float_bits(ov) >> 8);
        gu_list->current = cur + 4;
    }
#endif
    return true;
}

static inline unsigned ge_tex_log2(unsigned dim) {
    dim &= 0x3FFu;
    if (dim == 0u) return 0u;
    return (unsigned)(31 - __builtin_clz(dim));
}

static inline unsigned* emit_tex_image_words(unsigned* cur, unsigned level, unsigned w, unsigned h,
                                             unsigned tbw, const void* tbp) {
    const uint32_t addr = (uint32_t)(uintptr_t)tbp;
    const unsigned lw = ge_tex_log2(w);
    const unsigned lh = ge_tex_log2(h);
    cur[0] = ((0xA0u + level) << 24) | (addr & 0x00FFFFFFu);
    cur[1] = ((0xA8u + level) << 24) | ((addr >> 8) & 0x000F0000u) | (tbw & 0xFFFFu);
    cur[2] = ((0xB8u + level) << 24) | ((lh & 0xFFu) << 8) | (lw & 0xFFu);
    return cur + 3;
}

bool psp_ge_emit_tex_bind(const PspGeTexBindCmd& cmd) {
    const unsigned levels = cmd.set_images ? ((unsigned)(cmd.max_mip > 7u ? 7u : cmd.max_mip) + 1u) : 0u;
    const unsigned max_words =
        (cmd.set_cmode ? 1u : 0u) +
        (cmd.set_clut ? 3u : 0u) +
        (cmd.set_mode ? 2u : 0u) +
        (cmd.set_images ? (levels * 3u + 1u) : 0u) +
        (cmd.set_filter ? 1u : 0u) +
        (cmd.set_wrap ? 1u : 0u);
    if (max_words == 0u) return true;
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(max_words * 4u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        if (cmd.set_cmode) {
            const unsigned arg = 0x03u /* GU_PSM_8888 */ | ((unsigned)cmd.clut_mask << 8);
            *cur++ = 0xC5000000u | (arg & 0x00FFFFFFu);
        }
        if (cmd.set_clut && cmd.clut_ptr) {
            const uint32_t caddr = (uint32_t)(uintptr_t)cmd.clut_ptr;
            cur[0] = 0xB0000000u | (caddr & 0x00FFFFFFu);
            cur[1] = 0xB1000000u | ((caddr >> 8) & 0x000F0000u);
            cur[2] = 0xC4000000u | ((unsigned)cmd.clut_blocks & 0x00FFFFFFu);
            cur += 3;
        }
        if (cmd.set_mode) {
            const unsigned m_arg = ((unsigned)(cmd.max_mip > 7u ? 7u : cmd.max_mip) << 16) |
                                   (cmd.swizzled ? 1u : 0u);
            cur[0] = 0xC2000000u | (m_arg & 0x00FFFFFFu);
            cur[1] = 0xC3000000u | ((unsigned)cmd.psm & 0x00FFFFFFu);
            cur += 2;
        }
        if (cmd.set_images && cmd.level0_ptr) {
            unsigned w = cmd.width;
            unsigned h = cmd.height;
            cur = emit_tex_image_words(cur, 0u, w, h, w, cmd.level0_ptr);
            if (levels > 1u) {
                const uint8_t* mip = (const uint8_t*)(cmd.mip_base_ptr ? cmd.mip_base_ptr : cmd.level0_ptr);
                const bool is_t4 = (cmd.psm == 4u /* GU_PSM_T4 */);
                for (unsigned lvl = 1u; lvl < levels; ++lvl) {
                    mip += is_t4 ? ((w * h) >> 1) : (w * h);
                    w >>= 1;
                    h >>= 1;
                    cur = emit_tex_image_words(cur, lvl, w, h, w, mip);
                }
            }
            *cur++ = 0xCB000000u; // Single TFLUSH after all mip levels
        }
        if (cmd.set_filter) {
            const unsigned f_arg = ((unsigned)cmd.filter_mag << 8) | (unsigned)cmd.filter_min;
            *cur++ = 0xC6000000u | (f_arg & 0x00FFFFFFu);
        }
        if (cmd.set_wrap) {
            const unsigned w_arg = ((unsigned)cmd.wrap_v << 8) | (unsigned)cmd.wrap_u;
            *cur++ = 0xC7000000u | (w_arg & 0x00FFFFFFu);
        }
        gu_list->current = cur;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    if (cmd.set_cmode) sceGuClutMode(GU_PSM_8888, 0, cmd.clut_mask, 0);
    if (cmd.set_clut && cmd.clut_ptr) sceGuClutLoad(cmd.clut_blocks, cmd.clut_ptr);
    if (cmd.set_mode) sceGuTexMode(cmd.psm, cmd.max_mip, 0, cmd.swizzled ? GU_TRUE : GU_FALSE);
    if (cmd.set_images && cmd.level0_ptr) {
        unsigned w = cmd.width;
        unsigned h = cmd.height;
        sceGuTexImage(0, (int)w, (int)h, (int)w, cmd.level0_ptr);
        if (levels > 1u) {
            const uint8_t* mip = (const uint8_t*)(cmd.mip_base_ptr ? cmd.mip_base_ptr : cmd.level0_ptr);
            const bool is_t4 = (cmd.psm == GU_PSM_T4);
            for (unsigned lvl = 1u; lvl < levels; ++lvl) {
                mip += is_t4 ? ((w * h) >> 1) : (w * h);
                w >>= 1;
                h >>= 1;
                sceGuTexImage((int)lvl, (int)w, (int)h, (int)w, mip);
            }
        }
        sceGuTexFlush();
    }
    if (cmd.set_filter) sceGuTexFilter(cmd.filter_min, cmd.filter_mag);
    if (cmd.set_wrap) sceGuTexWrap(cmd.wrap_u, cmd.wrap_v);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        if (cmd.set_cmode) *cur++ = 0xC5000000u | ((0x03u | ((unsigned)cmd.clut_mask << 8)) & 0x00FFFFFFu);
        if (cmd.set_clut && cmd.clut_ptr) {
            const uint32_t caddr = (uint32_t)(uintptr_t)cmd.clut_ptr;
            cur[0] = 0xB0000000u | (caddr & 0x00FFFFFFu);
            cur[1] = 0xB1000000u | ((caddr >> 8) & 0x000F0000u);
            cur[2] = 0xC4000000u | ((unsigned)cmd.clut_blocks & 0x00FFFFFFu);
            cur += 3;
        }
        if (cmd.set_mode) {
            const unsigned m_arg = ((unsigned)(cmd.max_mip > 7u ? 7u : cmd.max_mip) << 16) | (cmd.swizzled ? 1u : 0u);
            cur[0] = 0xC2000000u | (m_arg & 0x00FFFFFFu);
            cur[1] = 0xC3000000u | ((unsigned)cmd.psm & 0x00FFFFFFu);
            cur += 2;
        }
        if (cmd.set_images && cmd.level0_ptr) {
            unsigned w = cmd.width;
            unsigned h = cmd.height;
            cur = emit_tex_image_words(cur, 0u, w, h, w, cmd.level0_ptr);
            if (levels > 1u) {
                const uint8_t* mip = (const uint8_t*)(cmd.mip_base_ptr ? cmd.mip_base_ptr : cmd.level0_ptr);
                const bool is_t4 = (cmd.psm == 4u);
                for (unsigned lvl = 1u; lvl < levels; ++lvl) {
                    mip += is_t4 ? ((w * h) >> 1) : (w * h);
                    w >>= 1;
                    h >>= 1;
                    cur = emit_tex_image_words(cur, lvl, w, h, w, mip);
                }
            }
            *cur++ = 0xCB000000u;
        }
        if (cmd.set_filter) *cur++ = 0xC6000000u | ((((unsigned)cmd.filter_mag << 8) | (unsigned)cmd.filter_min) & 0x00FFFFFFu);
        if (cmd.set_wrap) *cur++ = 0xC7000000u | ((((unsigned)cmd.wrap_v << 8) | (unsigned)cmd.wrap_u) & 0x00FFFFFFu);
        gu_list->current = cur;
    }
#endif
    return true;
}

bool psp_ge_emit_clut_fast(bool set_cmode, uint8_t mask, uint8_t blocks, const void* clut_ptr) {
    if (__builtin_expect(!clut_ptr, 0)) return true;
    const unsigned words = (set_cmode ? 1u : 0u) + 3u;
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(words * 4u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        if (set_cmode) {
            *cur++ = 0xC5000003u | ((unsigned)mask << 8);
        }
        const uint32_t caddr = (uint32_t)(uintptr_t)clut_ptr;
        cur[0] = 0xB0000000u | (caddr & 0x00FFFFFFu);
        cur[1] = 0xB1000000u | ((caddr >> 8) & 0x000F0000u);
        cur[2] = 0xC4000000u | (unsigned)blocks;
        gu_list->current = cur + 3;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    if (set_cmode) sceGuClutMode(GU_PSM_8888, 0, mask, 0);
    sceGuClutLoad(blocks, clut_ptr);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        if (set_cmode) *cur++ = 0xC5000003u | ((unsigned)mask << 8);
        const uint32_t caddr = (uint32_t)(uintptr_t)clut_ptr;
        cur[0] = 0xB0000000u | (caddr & 0x00FFFFFFu);
        cur[1] = 0xB1000000u | ((caddr >> 8) & 0x000F0000u);
        cur[2] = 0xC4000000u | (unsigned)blocks;
        gu_list->current = cur + 3;
    }
#endif
    return true;
}

__attribute__((noinline))
bool psp_ge_emit_tex_images_fast(bool set_mode, uint8_t psm, uint8_t max_mip, uint8_t swizzled,
                                 uint16_t width, uint16_t height,
                                 const void* level0_ptr, const void* mip_base_ptr) {
    if (__builtin_expect(!level0_ptr, 0)) return true;
    const unsigned mm = max_mip > 7u ? 7u : (unsigned)max_mip;
    const unsigned levels = mm + 1u;
    const unsigned words = (set_mode ? 2u : 0u) + levels * 3u + 1u;
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(words * 4u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        if (set_mode) {
            cur[0] = 0xC2000000u | (mm << 16) | (swizzled ? 1u : 0u);
            cur[1] = 0xC3000000u | (unsigned)psm;
            cur += 2;
        }
        unsigned w = width;
        unsigned h = height;
        cur = emit_tex_image_words(cur, 0u, w, h, w, level0_ptr);
        if (mm > 0u) {
            const uint8_t* mip = (const uint8_t*)(mip_base_ptr ? mip_base_ptr : level0_ptr);
            const bool is_t4 = (psm == 4u);
            for (unsigned lvl = 1u; lvl <= mm; ++lvl) {
                mip += is_t4 ? ((w * h) >> 1) : (w * h);
                w >>= 1;
                h >>= 1;
                cur = emit_tex_image_words(cur, lvl, w, h, w, mip);
            }
        }
        *cur++ = 0xCB000000u; // Single TFLUSH
        gu_list->current = cur;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    if (set_mode) sceGuTexMode(psm, (int)mm, 0, swizzled ? GU_TRUE : GU_FALSE);
    unsigned w = width;
    unsigned h = height;
    sceGuTexImage(0, (int)w, (int)h, (int)w, level0_ptr);
    if (mm > 0u) {
        const uint8_t* mip = (const uint8_t*)(mip_base_ptr ? mip_base_ptr : level0_ptr);
        const bool is_t4 = (psm == GU_PSM_T4);
        for (unsigned lvl = 1u; lvl <= mm; ++lvl) {
            mip += is_t4 ? ((w * h) >> 1) : (w * h);
            w >>= 1;
            h >>= 1;
            sceGuTexImage((int)lvl, (int)w, (int)h, (int)w, mip);
        }
    }
    sceGuTexFlush();
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        if (set_mode) {
            cur[0] = 0xC2000000u | (mm << 16) | (swizzled ? 1u : 0u);
            cur[1] = 0xC3000000u | (unsigned)psm;
            cur += 2;
        }
        unsigned w = width;
        unsigned h = height;
        cur = emit_tex_image_words(cur, 0u, w, h, w, level0_ptr);
        if (mm > 0u) {
            const uint8_t* mip = (const uint8_t*)(mip_base_ptr ? mip_base_ptr : level0_ptr);
            const bool is_t4 = (psm == 4u);
            for (unsigned lvl = 1u; lvl <= mm; ++lvl) {
                mip += is_t4 ? ((w * h) >> 1) : (w * h);
                w >>= 1;
                h >>= 1;
                cur = emit_tex_image_words(cur, lvl, w, h, w, mip);
            }
        }
        *cur++ = 0xCB000000u;
        gu_list->current = cur;
    }
#endif
    return true;
}

bool psp_ge_emit_tex_filter_wrap_fast(bool set_filter, uint8_t min_f, uint8_t mag_f,
                                      bool set_wrap, uint8_t wrap_u, uint8_t wrap_v) {
    const unsigned words = (set_filter ? 1u : 0u) + (set_wrap ? 1u : 0u);
    if (words == 0u) return true;
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(words * 4u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        if (set_filter) *cur++ = 0xC6000000u | ((unsigned)mag_f << 8) | (unsigned)min_f;
        if (set_wrap)   *cur++ = 0xC7000000u | ((unsigned)wrap_v << 8) | (unsigned)wrap_u;
        gu_list->current = cur;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    if (set_filter) sceGuTexFilter(min_f, mag_f);
    if (set_wrap)   sceGuTexWrap(wrap_u, wrap_v);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        if (set_filter) *cur++ = 0xC6000000u | ((unsigned)mag_f << 8) | (unsigned)min_f;
        if (set_wrap)   *cur++ = 0xC7000000u | ((unsigned)wrap_v << 8) | (unsigned)wrap_u;
        gu_list->current = cur;
    }
#endif
    return true;
}

bool psp_ge_emit_fog_fast(float near_f, float far_f, uint32_t abgr) {
    const float diff = far_f - near_f;
    const float dist = (diff != 0.0f) ? (1.0f / diff) : 0.0f;
    uint32_t far_bits = 0u, dist_bits = 0u;
    memcpy(&far_bits, &far_f, 4u);
    memcpy(&dist_bits, &dist, 4u);
    const unsigned w0 = 0xCF000000u | (abgr & 0x00FFFFFFu);
    const unsigned w1 = 0xCD000000u | (far_bits >> 8);
    const unsigned w2 = 0xCE000000u | (dist_bits >> 8);
    if (__builtin_expect(owned(), 1)) {
        if (__builtin_expect(!room(12u + kFinishReserveBytes), 0)) {
            s.errors++;
            s.rejected++;
            return false;
        }
        unsigned* cur = gu_list->current;
        cur[0] = w0;
        cur[1] = w1;
        cur[2] = w2;
        gu_list->current = cur + 3;
        return true;
    }
#ifndef BFBB_GE_HOST_TEST
    sceGuFog(near_f, far_f, abgr);
#else
    if (gu_list && gu_list->current) {
        unsigned* cur = gu_list->current;
        cur[0] = w0;
        cur[1] = w1;
        cur[2] = w2;
        gu_list->current = cur + 3;
    }
#endif
    return true;
}
