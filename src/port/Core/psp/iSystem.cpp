#include "iSystem.h"
#include "psp_localization.h"
#include "iFile.h"
#include "iMemMgr.h"
#include "iTime.h"
#include "iTRC.h"
#include "xDebug.h"
#include "xMath.h"
#include "xMath3.h"
#include "xMemMgr.h"
#include "xPad.h"
#include "xSnd.h"
#include "xShadow.h"
#include "xFX.h"
#include "psp_scratchpad.h"

extern "C" {
#include "platform.h"
}

#include <pspdisplay.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

extern "C" bool psp_port_exit_requested(void);
extern "C" void psp_rw_init_engine(RwMemoryFunctions* memFns);
extern "C" void psp_rw_shutdown_engine(void);
extern "C" void iModelShutdown(void);
void iEnvShutdown(void);

namespace
{
bool s_system_initialized = false;
U32 s_vsync_count = 0;

int s_oom_logs = 0;

// Intrusive 16-byte-aligned header for all RenderWare heap allocations so we can
// verify per-scene cleanup and cleanly release permanent console singletons
// (ShadowCamera, MainLight) during iSystemExit(). SNDI copies unload with their archive.
struct RwAllocNode
{
    RwAllocNode* prev;
    RwAllocNode* next;
    size_t size;
    size_t magic;
};
const size_t kRwAllocMagic = 0x5257414CU; // "RWAL"
RwAllocNode* s_rw_head = NULL;

void rw_list_link(RwAllocNode* n, size_t size)
{
    n->prev = NULL;
    n->next = s_rw_head;
    n->size = size;
    n->magic = kRwAllocMagic;
    if (s_rw_head)
    {
        s_rw_head->prev = n;
    }
    s_rw_head = n;
}

void rw_list_unlink(RwAllocNode* n)
{
    if (n->prev)
    {
        n->prev->next = n->next;
    }
    else if (s_rw_head == n)
    {
        s_rw_head = n->next;
    }
    if (n->next)
    {
        n->next->prev = n->prev;
    }
    n->prev = NULL;
    n->next = NULL;
    n->magic = 0;
}

void rw_release_remaining()
{
    unsigned count = 0;
    size_t total_bytes = 0;
    while (s_rw_head)
    {
        RwAllocNode* n = s_rw_head;
        s_rw_head = n->next;
        if (s_rw_head)
        {
            s_rw_head->prev = NULL;
        }
        total_bytes += n->size;
        ++count;
        n->prev = NULL;
        n->next = NULL;
        n->magic = 0;
        platform_free(n);
    }
    if (count > 0)
    {
        platform_log("iSystemExit: released %u permanent engine RW allocations (%lu bytes)",
                     count, (unsigned long)total_bytes);
    }
}

void* psp_rw_malloc(size_t size)
{
    size_t req = size ? size : 1;
    RwAllocNode* node = (RwAllocNode*)platform_allocate(sizeof(RwAllocNode) + req);
    if (!node)
    {
        if (s_oom_logs < 8)
        {
            ++s_oom_logs;
            BfbbMemory m = platform_memory();
            platform_log("OOM: RwMalloc(%lu) failed (tracked_live=%lu peak=%lu)",
                         (unsigned long)size, (unsigned long)m.tracked_live, (unsigned long)m.tracked_peak);
        }
        return NULL;
    }
    rw_list_link(node, req);
    return (void*)(node + 1);
}

void psp_rw_free(void* ptr)
{
    if (!ptr)
    {
        return;
    }
    RwAllocNode* node = ((RwAllocNode*)ptr) - 1;
    if (node->magic == kRwAllocMagic)
    {
        rw_list_unlink(node);
        platform_free(node);
    }
    else
    {
        platform_free(ptr);
    }
}

void* psp_rw_realloc(void* ptr, size_t newSize)
{
    if (!ptr) return psp_rw_malloc(newSize);
    if (newSize == 0)
    {
        psp_rw_free(ptr);
        return NULL;
    }
    RwAllocNode* oldNode = ((RwAllocNode*)ptr) - 1;
    size_t oldSize = (oldNode->magic == kRwAllocMagic) ? oldNode->size : 0;
    void* fresh = psp_rw_malloc(newSize);
    if (!fresh) return NULL;
    if (oldSize > 0)
    {
        memcpy(fresh, ptr, oldSize < newSize ? oldSize : newSize);
    }
    psp_rw_free(ptr);
    return fresh;
}

void* psp_rw_calloc(size_t numObj, size_t sizeObj)
{
    size_t total = numObj * sizeObj;
    void* ptr = psp_rw_malloc(total);
    if (ptr && total > 0)
    {
        memset(ptr, 0, total);
    }
    return ptr;
}

RwMemoryFunctions s_rw_mem_fns = {
    psp_rw_malloc,
    psp_rw_free,
    psp_rw_realloc,
    psp_rw_calloc,
};
} // namespace

RwMemoryFunctions* psGetMemoryFunctions()
{
    return &s_rw_mem_fns;
}

void iVSync()
{
    ++s_vsync_count;
    if (!psp_port_exit_requested())
    {
        sceDisplayWaitVblankStart();
    }
}

void iSystemInit(U32 options)
{
    if (s_system_initialized)
    {
        return;
    }
    s_system_initialized = true;
    platform_log("iSystemInit(options=0x%08X): begin", (unsigned)options);

    psp_rw_init_engine(&s_rw_mem_fns);
    xDebugInit();
    xMemInit();
    iFileInit();
    psp_loc_init();
    iTimeInit();
    xPadInit();
    xSndInit();
    iTRCDisk::Init();
    xMathInit();
    xMath3Init();
    // Mirrors gc/iSystem.cpp RenderWareInit(): shadow camera/raster/light and MainLight.
    xShadowInit();
    xFXInit();

    BfbbMemory mem = platform_memory();
    struct mallinfo mi = mallinfo();
    platform_log("iSystemInit: done (tracked_live=%lu arena=%d free_heap=%d kernel_free=%lu)",
                 (unsigned long)mem.tracked_live,
                 mi.arena, mi.fordblks,
                 (unsigned long)mem.kernel_free);
}

void iSystemExit()
{
    if (!s_system_initialized)
    {
        return;
    }
    platform_log("iSystemExit: begin (vsyncs=%u)", (unsigned)s_vsync_count);
    xDebugExit();
    xMathExit();
    xSndExit();
    xPadKill();
    iFileExit();
    iTimeExit();
    iModelShutdown();
    iEnvShutdown();
    xMemExit();
    psp_rw_shutdown_engine();
    rw_release_remaining();
    psp_loc_shutdown();
    psp_scratchpad_shutdown();
    s_system_initialized = false;
    platform_log("iSystemExit: done");
}

void null_func()
{
}
