/*
 * Safe 4 MiB eDRAM unlock & alias/D-cache self-test for PSP-2000/3000/Go/Street.
 *
 * Uses sctrlHENFindFunction + kuKernelCall to invoke sceGeEdramSetSize(0x400000)
 * without directly importing the legacy sceGe_user 0x5BAA5439 stub (which fails
 * to link on 6.60/6.61 OFW/ARK5). Validates the upper 2 MiB [0x04200000..0x043FFFFF]
 * against the lower 2 MiB [0x04000000..0x041FFFFF] and checks D-cache writeback /
 * invalidate coherency before activating the 4 MiB layout. Any error, PSP-1000,
 * PPSSPP, or missing KUBridge cleanly falls back to the proven 2 MiB layout.
 */

#include "psp_edram.h"

extern "C" {
#include "platform.h"
}

#ifdef __PSP__
#include <kubridge.h>
#include <pspge.h>
#include <pspkernel.h>
#include <systemctrl.h>
#endif

#include <string.h>

namespace
{
PspEdramConfig s_cfg = { PSP_EDRAM_MODE_AUTO, 1u, 1u, 1u, 1u, 0u };
PspEdramLayout s_layout = {};
int s_initialized = 0;
int s_active_4m = 0;
int s_selftest_ok = 0;
int s_model = -1;
uint32_t s_initial_size = PSP_EDRAM_2M_BYTES;
uint32_t s_active_size = PSP_EDRAM_2M_BYTES;
uint32_t s_setsize_nid = 0u;
uint32_t s_setsize_addr = 0u;
uint32_t s_unlocked_by_us = 0u;
uint32_t s_reinit_ok = 0u;
uint32_t s_reinit_fail = 0u;
uint32_t s_verify_checks = 0u;
const char* s_reason = "uninitialized";

#ifdef __PSP__
static const uint32_t kUncachedMask = 0x40000000u;

struct EdramBarrierFn
{
    void operator()() const
    {
        __asm__ volatile("sync" ::: "memory");
    }
};

struct EdramCacheWbFn
{
    void operator()(void* ptr, unsigned bytes) const
    {
        const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)(PSP_EDRAM_ALIGN - 1u);
        const uintptr_t end = ((uintptr_t)ptr + bytes + (PSP_EDRAM_ALIGN - 1u)) & ~(uintptr_t)(PSP_EDRAM_ALIGN - 1u);
        sceKernelDcacheWritebackRange((void*)start, (unsigned int)(end - start));
    }
};

struct EdramCacheInvFn
{
    void operator()(void* ptr, unsigned bytes) const
    {
        const uintptr_t start = (uintptr_t)ptr & ~(uintptr_t)(PSP_EDRAM_ALIGN - 1u);
        const uintptr_t end = ((uintptr_t)ptr + bytes + (PSP_EDRAM_ALIGN - 1u)) & ~(uintptr_t)(PSP_EDRAM_ALIGN - 1u);
        sceKernelDcacheWritebackInvalidateRange((void*)start, (unsigned int)(end - start));
    }
};

static uint32_t resolve_edram_setsize(uint32_t* out_nid)
{
    struct Candidate
    {
        const char* mod;
        const char* lib;
        uint32_t nid;
    };
    static const Candidate kCands[] = {
        { "sceGE_Manager", "sceGe_driver", 0xD8633888u }, // 6.60/6.61 uOFW kernel export
        { "sceGE_Manager", "sceGe_driver", 0x5BAA5439u }, // legacy NID mapping
        { "sceGE_Manager", "sceGe_user",   0x5BAA5439u }  // compatibility export
    };
    for (size_t i = 0u; i < sizeof(kCands) / sizeof(kCands[0]); ++i)
    {
        const u32 fn = sctrlHENFindFunction(kCands[i].mod, kCands[i].lib, kCands[i].nid);
        if (psp_edram_is_valid_kernel_fn((uint32_t)fn))
        {
            if (out_nid) *out_nid = kCands[i].nid;
            return (uint32_t)fn;
        }
        if (fn != 0u)
        {
            platform_log("Edram: skip invalid sctrlHENFindFunction(%s,%s,0x%08X)=0x%08X",
                         kCands[i].mod, kCands[i].lib, (unsigned)kCands[i].nid, (unsigned)fn);
        }
    }
    if (out_nid) *out_nid = 0u;
    return 0u;
}

static int invoke_edram_setsize(uint32_t fn_addr, uint32_t size, int* out_ret)
{
    KernelCallArg args;
    memset(&args, 0, sizeof(args));
    args.arg1 = size;
    const int rc = kuKernelCall((void*)(uintptr_t)fn_addr, &args);
    if (out_ret) *out_ret = (int)args.ret1;
    return rc;
}

static int run_hw_selftest(uintptr_t edram_base, const char** out_fail)
{
    if (edram_base == 0u || (edram_base & (PSP_EDRAM_ALIGN - 1u)) != 0u)
    {
        if (out_fail) *out_fail = "bad_edram_base";
        return 0;
    }
    const uintptr_t lo_cached = edram_base & ~(uintptr_t)kUncachedMask;
    volatile uint32_t* const lo_uncached = (volatile uint32_t*)(lo_cached | kUncachedMask);
    volatile uint32_t* const hi_uncached = (volatile uint32_t*)((lo_cached + PSP_EDRAM_UPPER_OFF) | kUncachedMask);
    volatile uint32_t* const hi_cached = (volatile uint32_t*)(lo_cached + PSP_EDRAM_UPPER_OFF);
    size_t count = 0u;
    const uint32_t* offsets = psp_edram_test_offsets(&count);
    return psp_edram_self_test_upper_2m(lo_uncached, hi_uncached, hi_cached,
                                        EdramBarrierFn(), EdramCacheWbFn(), EdramCacheInvFn(),
                                        offsets, count, out_fail);
}
#endif // __PSP__
} // namespace

extern "C" void psp_edram_configure(const struct PspEdramConfig* cfg)
{
    if (cfg) s_cfg = *cfg;
    else psp_edram_default_config(&s_cfg);
}

extern "C" int psp_edram_init(int triple_buffer)
{
    s_initialized = 1;
    s_active_4m = 0;
    s_selftest_ok = 0;
    s_model = -1;
    s_initial_size = PSP_EDRAM_2M_BYTES;
    s_active_size = PSP_EDRAM_2M_BYTES;
    s_setsize_nid = 0u;
    s_setsize_addr = 0u;
    s_unlocked_by_us = 0u;
    s_reinit_ok = 0u;
    s_reinit_fail = 0u;
    s_verify_checks = 0u;
    s_reason = "uninitialized";

    if (s_cfg.mode == PSP_EDRAM_MODE_2M)
    {
        s_reason = "disabled_by_config";
        psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
        return 0;
    }

#ifndef __PSP__
    s_reason = "non_psp_host";
    psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
    return 0;
#else
    s_initial_size = sceGeEdramGetSize();
    s_active_size = s_initial_size;

    const int model = kuKernelGetModel();
    s_model = model;
    if (model < 0 || model > 16)
    {
        // PPSSPP or OFW without KUBridge: stay cleanly on 2 MiB.
        s_reason = "no_kubridge";
        psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
        return 0;
    }
    if (model == 0)
    {
        // Original PSP-1000 (Fat) physically has only 2 MiB GE eDRAM.
        s_reason = "fat_model_2m";
        psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
        return 0;
    }

    if (s_initial_size < PSP_EDRAM_4M_BYTES)
    {
        s_setsize_addr = resolve_edram_setsize(&s_setsize_nid);
        if (s_setsize_addr == 0u)
        {
            s_reason = "setsize_nid_not_found";
            psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
            return 0;
        }
        int kret = -1;
        const int krc = invoke_edram_setsize(s_setsize_addr, PSP_EDRAM_4M_BYTES, &kret);
        if (krc < 0)
        {
            s_reason = "kcall_failed";
            platform_log("Edram: kuKernelCall(fn=0x%08X nid=0x%08X, 4M) failed rc=0x%08X",
                         (unsigned)s_setsize_addr, (unsigned)s_setsize_nid, (unsigned)krc);
            psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
            return 0;
        }
        if (kret < 0)
        {
            s_reason = "setsize_rejected";
            platform_log("Edram: sceGeEdramSetSize(4M) rejected ret=0x%08X (fn=0x%08X nid=0x%08X)",
                         (unsigned)kret, (unsigned)s_setsize_addr, (unsigned)s_setsize_nid);
            psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
            return 0;
        }
        s_unlocked_by_us = 1u;
        s_active_size = sceGeEdramGetSize();
        if (s_active_size < PSP_EDRAM_4M_BYTES)
        {
            int rollback_ret = 0;
            (void)invoke_edram_setsize(s_setsize_addr, PSP_EDRAM_2M_BYTES, &rollback_ret);
            s_unlocked_by_us = 0u;
            s_reason = "getsize_not_4m";
            psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
            return 0;
        }
    }

    const char* fail_reason = NULL;
    const uintptr_t edram_base = (uintptr_t)sceGeEdramGetAddr();
    if (!run_hw_selftest(edram_base, &fail_reason))
    {
        if (s_unlocked_by_us && s_setsize_addr != 0u)
        {
            int rollback_ret = 0;
            (void)invoke_edram_setsize(s_setsize_addr, PSP_EDRAM_2M_BYTES, &rollback_ret);
            s_unlocked_by_us = 0u;
        }
        s_active_size = sceGeEdramGetSize();
        s_reason = fail_reason ? fail_reason : "selftest_failed";
        platform_log("Edram: 4M self-test FAILED (%s) — rolling back to 2 MiB", s_reason);
        psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
        return 0;
    }

    psp_edram_compute_layout(PSP_EDRAM_4M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
    if (!psp_edram_layout_is_valid(&s_layout))
    {
        if (s_unlocked_by_us && s_setsize_addr != 0u)
        {
            int rollback_ret = 0;
            (void)invoke_edram_setsize(s_setsize_addr, PSP_EDRAM_2M_BYTES, &rollback_ret);
            s_unlocked_by_us = 0u;
        }
        s_reason = "layout_invalid";
        psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, triple_buffer != 0, &s_cfg, &s_layout);
        return 0;
    }

    s_selftest_ok = 1;
    s_active_4m = 1;
    s_reason = s_unlocked_by_us ? "unlocked_4m_verified" : "preenabled_4m_verified";
    return 1;
#endif
}

extern "C" int psp_edram_verify_after_event(const char* event_tag)
{
    if (!s_active_4m) return 1;
    ++s_verify_checks;
#ifndef __PSP__
    (void)event_tag;
    return 1;
#else
    const uint32_t cur = sceGeEdramGetSize();
    s_active_size = cur;
    if (cur >= PSP_EDRAM_4M_BYTES)
    {
        return 1;
    }
    if (s_setsize_addr == 0u)
    {
        s_setsize_addr = resolve_edram_setsize(&s_setsize_nid);
    }
    if (s_setsize_addr == 0u)
    {
        ++s_reinit_fail;
        platform_log("Edram: verify(%s) LOST 4M (size=0x%X), nid unresolved!",
                     event_tag ? event_tag : "?", (unsigned)cur);
        return 0;
    }
    int kret = -1;
    const int krc = invoke_edram_setsize(s_setsize_addr, PSP_EDRAM_4M_BYTES, &kret);
    const uint32_t after = sceGeEdramGetSize();
    s_active_size = after;
    const char* fail = NULL;
    if (krc >= 0 && kret >= 0 && after >= PSP_EDRAM_4M_BYTES &&
        run_hw_selftest((uintptr_t)sceGeEdramGetAddr(), &fail))
    {
        ++s_reinit_ok;
        platform_log("Edram: verify(%s) re-unlocked 4M OK (was=0x%X now=0x%X nid=0x%08X)",
                     event_tag ? event_tag : "?", (unsigned)cur, (unsigned)after, (unsigned)s_setsize_nid);
        return 1;
    }
    ++s_reinit_fail;
    platform_log("Edram: verify(%s) re-unlock FAILED (was=0x%X now=0x%X krc=0x%X ret=0x%X reason=%s)",
                 event_tag ? event_tag : "?", (unsigned)cur, (unsigned)after,
                 (unsigned)krc, (unsigned)kret, fail ? fail : "?");
    return 0;
#endif
}

extern "C" const struct PspEdramLayout* psp_edram_get_layout(void)
{
    if (!s_initialized)
    {
        psp_edram_compute_layout(PSP_EDRAM_2M_BYTES, false, &s_cfg, &s_layout);
    }
    return &s_layout;
}

extern "C" void psp_edram_get_stats(struct PspEdramStats* out)
{
    if (!out) return;
    out->configured_mode = (uint32_t)s_cfg.mode;
    out->initial_size = s_initial_size;
    out->active_size = s_active_size;
    out->model = (int32_t)s_model;
    out->active_4m = (uint32_t)(s_active_4m ? 1 : 0);
    out->selftest_ok = (uint32_t)(s_selftest_ok ? 1 : 0);
    out->setsize_nid = s_setsize_nid;
    out->unlocked_by_us = s_unlocked_by_us;
    out->reinit_ok = s_reinit_ok;
    out->reinit_fail = s_reinit_fail;
    out->verify_checks = s_verify_checks;
    out->reason = s_reason;
}

extern "C" int psp_edram_is_4m_active(void)
{
    return s_active_4m ? 1 : 0;
}
