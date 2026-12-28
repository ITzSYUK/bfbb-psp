#include "iMemMgr.h"
#include "iSystem.h"
#include "xMemMgr.h"

extern "C" {
#include "platform.h"
}

#include <stdint.h>
#include <string.h>

U32 mem_top_alloc = 0;
U32 mem_base_alloc = 0;
volatile OSHeapHandle the_heap = 0;

extern xMemInfo_tag gMemInfo;

namespace
{
void* g_psp_dram_raw = NULL;
U32 g_psp_arena_bytes = 0;
} // namespace

void iMemInit()
{
    if (g_psp_dram_raw != NULL)
    {
        return;
    }

    // Balanced split on PSP-3000 (MEMSIZE=1 / ARK5 Extra Memory):
    // 8 MiB for xMemMgr engine arena (HB02 uses ~1.9 MiB of gxHeap[0], 0 of [1]/[2]),
    // leaving ample newlib heap headroom even under +16 MiB extra-memory profiles.
    static const U32 kCandidateSizes[] = {
        8U * 1024U * 1024U,
        6U * 1024U * 1024U,
        4U * 1024U * 1024U,
    };

    for (size_t i = 0; i < sizeof(kCandidateSizes) / sizeof(kCandidateSizes[0]); ++i)
    {
        U32 sz = kCandidateSizes[i];
        void* raw = platform_allocate(sz + 32U);
        if (raw != NULL)
        {
            g_psp_dram_raw = raw;
            g_psp_arena_bytes = sz;
            break;
        }
    }

    if (g_psp_dram_raw == NULL)
    {
        platform_log("iMemInit: failed to allocate engine arena");
        return;
    }

    uintptr_t aligned = ((uintptr_t)g_psp_dram_raw + 31U) & ~(uintptr_t)31U;
    memset((void*)aligned, 0, g_psp_arena_bytes);

    mem_base_alloc = (U32)aligned;
    mem_top_alloc = mem_base_alloc + g_psp_arena_bytes;
    the_heap = 1;

    memset(&gMemInfo, 0, sizeof(gMemInfo));
    gMemInfo.system.addr = 0;
    gMemInfo.system.size = 0x100000;
    gMemInfo.system.flags = 0x20;

    gMemInfo.stack.addr = 0;
    gMemInfo.stack.size = 0x40000;
    gMemInfo.stack.flags = 0x820;

    gMemInfo.DRAM.addr = mem_base_alloc;
    gMemInfo.DRAM.size = g_psp_arena_bytes;
    gMemInfo.DRAM.flags = 0x820;

    gMemInfo.SRAM.addr = 0;
    gMemInfo.SRAM.size = 0x200000;
    gMemInfo.SRAM.flags = 0x660;

    platform_log("iMemInit: arena base=0x%08X size=%u KiB",
                 (unsigned)mem_base_alloc, (unsigned)(g_psp_arena_bytes / 1024U));
}

void iMemExit()
{
    if (g_psp_dram_raw != NULL)
    {
        platform_free(g_psp_dram_raw);
        g_psp_dram_raw = NULL;
    }
    g_psp_arena_bytes = 0;
    mem_base_alloc = 0;
    mem_top_alloc = 0;
    the_heap = 0;
    gMemInfo.DRAM.addr = 0;
    gMemInfo.DRAM.size = 0;
    platform_log("iMemExit: engine arena released");
}
