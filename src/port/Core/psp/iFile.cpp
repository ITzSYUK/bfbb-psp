#include "iFile.h"
#if defined(BFBB_PSP_PORT)
extern "C" void psp_loc_try_load_from_dir(const char* dir);
#endif
#include "xFile.h"

extern "C" {
#include "platform.h"
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <pspkernel.h>
#include <pspiofilemgr.h>

namespace
{
char s_base_path[128] = "";

struct AsyncSlot
{
    S32 key;
    uint64_t order;
    IFILE_READSECTOR_STATUS status;
    bool cancel;
    S32 bytes_read;
    U32 size;
    unsigned char* buffer;
    tag_xFile* file;
    void (*callback)(tag_xFile*);
    uint64_t queued_at, started_at, finished_at;
};

const int kMaxAsyncSlots = 16;
AsyncSlot s_async_slots[kMaxAsyncSlots];
unsigned s_next_async_key = 1; // Not reset at init: previous-session keys expire too.
uint64_t s_next_order;
SceUID s_lock = -1, s_work = -1, s_done = -1, s_thread = -1, s_owner = -1;
bool s_stopping, s_servicing, s_trace;
const U32 kReadChunk = 32 * 1024;
const U32 kOpenFlag = 0x100;
struct AsyncStats
{
    unsigned submitted, completed, failed, cancelled, rejected, depth, peak_depth;
    unsigned reads, waits, recovered;
    uint64_t bytes, queue_us, io_us, wait_us;
    uint64_t max_submit_us, max_queue_us, max_io_us, max_lag_us;
} s_stats;

void lock() { sceKernelWaitSema(s_lock, 1, NULL); }
void unlock() { sceKernelSignalSema(s_lock, 1); }
void maximum(uint64_t& dst, uint64_t value) { if (value > dst) dst = value; }
bool pending(const AsyncSlot& slot)
{
    return slot.status == IFILE_RDSTAT_QUEUED || slot.status == IFILE_RDSTAT_INPROG;
}
bool opened(tag_xFile* file)
{
    return file && (file->ps.flags & kOpenFlag);
}

// Only the I/O owner of this file calls this (worker, or game after drain).
// Native descriptors avoid sharing a newlib FILE buffer/lock across threads.
bool restore_file(tag_xFile* file)
{
    unsigned gen = platform_resume_generation();
    if (file->ps.resume_generation == gen) return true;
    if (file->ps.flags & IFILE_OPEN_WRITE) return false;
    int fd = -1;
    // Wait for fatms remount after PSP sleep before giving up on restoring this handle.
    for (unsigned attempt = 0; attempt < 16u; ++attempt)
    {
        if (platform_power_suspended() || !platform_running()) return false;
        if (attempt > 0u)
        {
            if (!platform_wait_ms_ready(2500u)) return false;
        }
        platform_ms_io_lock();
        fd = sceIoOpen(file->ps.path, PSP_O_RDONLY, 0);
        if (fd >= 0 && sceIoLseek32(fd, file->ps.offset, PSP_SEEK_SET) < 0)
        {
            sceIoClose(fd);
            fd = -1;
        }
        platform_ms_io_unlock();
        if (fd >= 0) break;
        if (attempt == 0u) platform_wait_ms_ready(2500u);
#ifdef __PSP__
        else sceKernelDelayThread(100000u);
#endif
    }
    if (fd < 0) return false;
    int old = file->ps.fd;
    file->ps.fd = fd;
    file->ps.resume_generation = gen;
    if (old != fd)
    {
        platform_ms_io_lock();
        sceIoClose(old);
        platform_ms_io_unlock();
    }
    if (s_lock >= 0) { lock(); ++s_stats.recovered; unlock(); }
    return true;
}

// A close/stop is a cancellation barrier: no callback or buffer write after return.
// Seek/synchronous read only drain their own file, retaining pending callbacks.
void drain(tag_xFile* file, bool cancel)
{
    if (s_lock < 0) return;
    uint64_t start = platform_time_us();
    bool waited = false;
    for (;;)
    {
        unsigned mask = 0;
        lock();
        for (int i = 0; i < kMaxAsyncSlots; ++i)
        {
            AsyncSlot& slot = s_async_slots[i];
            if (!slot.file || (file && slot.file != file)) continue;
            if (cancel)
            {
                slot.callback = NULL;
                if (pending(slot) && !slot.cancel) { ++s_stats.cancelled; slot.cancel = true; }
                if (slot.status == IFILE_RDSTAT_QUEUED)
                {
                    slot.status = IFILE_RDSTAT_EXPIRED;
                    --s_stats.depth;
                }
                if (!pending(slot)) slot.file = NULL;
            }
            if (pending(slot)) mask |= 1U << i;
        }
        unlock();
        if (!mask) break;
        waited = true;
        sceKernelWaitEventFlag(s_done, mask, PSP_EVENT_WAITOR, NULL, NULL);
    }
    if (waited)
    {
        lock();
        ++s_stats.waits;
        s_stats.wait_us += platform_time_us() - start;
        unlock();
    }
}

int file_worker(SceSize, void*)
{
    platform_fpu_thread_init(NULL, NULL);
    for (;;)
    {
        sceKernelWaitEventFlag(s_work, 1, PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR, NULL, NULL);
        for (;;)
        {
            lock();
            int idx = -1;
            for (int i = 0; i < kMaxAsyncSlots; ++i)
                if (s_async_slots[i].status == IFILE_RDSTAT_QUEUED &&
                    (idx < 0 || s_async_slots[i].order < s_async_slots[idx].order)) idx = i;
            if (s_stopping || idx < 0)
            {
                bool stop = s_stopping;
                unlock();
                if (stop) return 0;
                break;
            }
            AsyncSlot& slot = s_async_slots[idx];
            slot.status = IFILE_RDSTAT_INPROG;
            slot.started_at = platform_time_us();
            uint64_t queued = slot.started_at - slot.queued_at;
            s_stats.queue_us += queued;
            maximum(s_stats.max_queue_us, queued);
            unlock();

            bool failed = false;
            for (;;)
            {
                lock();
                bool cancel = slot.cancel;
                U32 remaining = slot.size - (U32)slot.bytes_read;
                unlock();
                if (cancel || !remaining) break;
                if (platform_power_suspended()) { sceKernelDelayThread(1000); continue; }
                U32 want = remaining > kReadChunk ? kReadChunk : remaining;
                uint64_t start = platform_time_us();
                unsigned read_generation = platform_resume_generation();
                int got = restore_file(slot.file) ?
                    platform_ms_read_chunked(slot.file->ps.fd, slot.buffer + slot.bytes_read, want) : -1;
                uint64_t elapsed = platform_time_us() - start;
                lock();
                ++s_stats.reads;
                s_stats.io_us += elapsed;
                if (got > 0)
                {
                    slot.bytes_read += got;
                    slot.file->ps.offset += got;
                    s_stats.bytes += got;
                }
                unlock();
                // A sleep may invalidate the descriptor inside sceIoRead. Retry
                // the unread portion after resume, at the last confirmed cursor.
                if (got <= 0 && (platform_power_suspended() ||
                    read_generation != platform_resume_generation())) continue;
                // A short positive read is progress, not necessarily EOF. Only
                // publish DONE after every requested byte has arrived.
                if (got <= 0) { failed = true; break; }
                // Audio (0x18) stays above this worker (0x1C). Give the game a
                // scheduling opportunity between chunks even on a cached read.
                sceKernelDelayThread(1);
            }
            lock();
            slot.finished_at = platform_time_us();
            maximum(s_stats.max_io_us, slot.finished_at - slot.started_at);
            slot.status = slot.cancel ? IFILE_RDSTAT_EXPIRED :
                failed ? IFILE_RDSTAT_FAIL : IFILE_RDSTAT_DONE;
            if (slot.cancel) slot.file = NULL;
            else if (failed) ++s_stats.failed;
            else ++s_stats.completed;
            --s_stats.depth;
            sceKernelSetEventFlag(s_done, 1U << idx);
            unlock();
        }
    }
}

void delete_worker_resources()
{
    if (s_thread >= 0) sceKernelDeleteThread(s_thread);
    if (s_done >= 0) sceKernelDeleteEventFlag(s_done);
    if (s_work >= 0) sceKernelDeleteEventFlag(s_work);
    if (s_lock >= 0) sceKernelDeleteSema(s_lock);
    s_thread = s_done = s_work = s_lock = -1;
}

void normalize_rel_path(const char* name, char* out, size_t out_size)
{
    if (!name || !out || out_size == 0) return;
    while (*name == '/' || *name == '\\') ++name;

    char cleaned[256];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(cleaned); ++i)
    {
        cleaned[i] = (name[i] == '\\') ? '/' : name[i];
    }
    cleaned[i] = '\0';

    if (s_base_path[0] != '\0')
    {
        snprintf(out, out_size, "%s/%s", s_base_path, cleaned);
    }
    else
    {
        snprintf(out, out_size, "%s", cleaned);
    }
}
} // namespace

void iFileInit()
{
    if (s_thread >= 0) return;
    memset(s_async_slots, 0, sizeof(s_async_slots));
    memset(&s_stats, 0, sizeof(s_stats));
    s_stopping = s_servicing = false;
    s_next_order = 0;
    s_owner = sceKernelGetThreadId();
    s_base_path[0] = '\0';
    FILE* marker = fopen("filetrace.txt", "rb");
    s_trace = marker != NULL;
    if (marker) fclose(marker);
    s_lock = sceKernelCreateSema("bfbb_file_lock", 0, 1, 1, NULL);
    s_work = sceKernelCreateEventFlag("bfbb_file_work", 0, 0, NULL);
    s_done = sceKernelCreateEventFlag("bfbb_file_done", 0, 0, NULL);
    if (s_lock >= 0 && s_work >= 0 && s_done >= 0)
        // Must stay higher priority than user_main (0x20): xhipio busy-polls
        // iFileReadAsyncStatus() during HIP/HOP loads without yielding, so a
        // lower-priority worker (e.g. 0x24) is starved and deadlocks on FONT.HIP.
        s_thread = sceKernelCreateThread("bfbb_file", file_worker, 0x1C, 16 * 1024,
                                         PSP_THREAD_ATTR_USER, NULL);
    if (s_thread < 0 || sceKernelStartThread(s_thread, 0, NULL) < 0)
    {
        delete_worker_resources();
        platform_log("iFileInit: worker unavailable; async submissions will fail");
        return;
    }
    platform_log("iFileInit: async worker=%d owner=%d slots=%d chunk=%u stack=16384 trace=%d",
                 (int)s_thread, (int)s_owner, kMaxAsyncSlots, (unsigned)kReadChunk, (int)s_trace);
}

void iFileExit()
{
    if (s_thread < 0) return;
    iFileReadStop();
    lock(); s_stopping = true; unlock();
    sceKernelSetEventFlag(s_work, 1);
    // Never terminate an in-flight read: its buffer may belong to a scene heap.
    sceKernelWaitThreadEnd(s_thread, NULL);
    platform_log("FileAsync: submitted=%u done=%u failed=%u cancelled=%u rejected=%u peak=%u reads=%u bytes=%llu recovered=%u",
                 s_stats.submitted, s_stats.completed, s_stats.failed, s_stats.cancelled,
                 s_stats.rejected, s_stats.peak_depth, s_stats.reads,
                 (unsigned long long)s_stats.bytes, s_stats.recovered);
    platform_log("FileAsync: queue_us=%llu io_us=%llu waits=%u wait_us=%llu max_submit_us=%llu max_queue_us=%llu max_read_us=%llu max_service_lag_us=%llu",
                 (unsigned long long)s_stats.queue_us, (unsigned long long)s_stats.io_us,
                 s_stats.waits, (unsigned long long)s_stats.wait_us,
                 (unsigned long long)s_stats.max_submit_us, (unsigned long long)s_stats.max_queue_us,
                 (unsigned long long)s_stats.max_io_us, (unsigned long long)s_stats.max_lag_us);
    delete_worker_resources();
    memset(s_async_slots, 0, sizeof(s_async_slots));
}

void iFileSetPath(char* path)
{
    if (!path || path[0] == '\0' || strcmp(path, ".") == 0 ||
        strcmp(path, "./") == 0 || strcmp(path, ".\\") == 0)
    {
        s_base_path[0] = '\0';
        return;
    }
    strncpy(s_base_path, path, sizeof(s_base_path) - 1);
    s_base_path[sizeof(s_base_path) - 1] = '\0';
    size_t n = strlen(s_base_path);
    while (n > 0 && (s_base_path[n - 1] == '/' || s_base_path[n - 1] == '\\'))
    {
        s_base_path[--n] = '\0';
    }
#if defined(BFBB_PSP_PORT)
    psp_loc_try_load_from_dir(s_base_path);
#endif
}

void iFileFullPath(const char* relname, char* fullname)
{
    if (!fullname) return;
    normalize_rel_path(relname ? relname : "", fullname, 128);
}

U32 iFileOpen(const char* name, S32 flags, tag_xFile* file)
{
    if (!name || !file) return 1;

    char full[128];
    if (flags & IFILE_OPEN_ABSPATH)
    {
        strncpy(full, name, sizeof(full) - 1);
        full[sizeof(full) - 1] = '\0';
    }
    else
    {
        normalize_rel_path(name, full, sizeof(full));
    }

    int mode = (flags & IFILE_OPEN_WRITE) ? PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC : PSP_O_RDONLY;
    platform_ms_io_lock();
    int fd = sceIoOpen(full, mode, 0777);
    S32 len = 0;
    if (fd >= 0)
    {
        len = sceIoLseek32(fd, 0, PSP_SEEK_END);
        if (len < 0) len = 0;
        sceIoLseek32(fd, 0, PSP_SEEK_SET);
    }
    platform_ms_io_unlock();
    if (fd < 0)
    {
        platform_log("iFileOpen: miss '%s'", full);
        memset(&file->ps, 0, sizeof(file->ps));
        file->ps.fd = file->ps.asynckey = -1;
        return 1;
    }

    memset(&file->ps, 0, sizeof(file->ps));
    file->ps.flags = (U32)flags | kOpenFlag;
    strncpy(file->ps.path, full, sizeof(file->ps.path) - 1);
    file->ps.fd = fd;
    file->ps.offset = 0;
    file->ps.length = (S32)len;
    file->ps.asynckey = -1;
    file->ps.resume_generation = platform_resume_generation();
    BfbbMemory mem = platform_memory();
    platform_log("iFileOpen: opened '%s' (%ld bytes, live=%luKiB)",
                 full, (long)len, (unsigned long)(mem.tracked_live / 1024U));
    return 0;
}

S32 iFileSeek(tag_xFile* file, S32 offset, S32 whence)
{
    if (!opened(file)) return -1;
    drain(file, false);
    if (!restore_file(file)) return -1;
    int origin = PSP_SEEK_SET;
    if (whence == IFILE_SEEK_CUR) origin = PSP_SEEK_CUR;
    else if (whence == IFILE_SEEK_END) origin = PSP_SEEK_END;
    platform_ms_io_lock();
    S32 pos = sceIoLseek32(file->ps.fd, offset, origin);
    platform_ms_io_unlock();
    if (pos < 0) return -1;
    file->ps.offset = pos;
    return file->ps.offset;
}

U32 iFileRead(tag_xFile* file, void* buf, U32 size)
{
    if (!opened(file) || !buf || size == 0) return 0;
    drain(file, false);
    if (!restore_file(file)) return 0;
    int n = platform_ms_read_chunked(file->ps.fd, buf, size);
    if (n <= 0) return 0;
    file->ps.offset += n;
    return (U32)n;
}

S32 iFileReadAsync(tag_xFile* file, void* buf, U32 aSize, void (*callback)(tag_xFile*), S32)
{
    if (!opened(file) || (!buf && aSize) || aSize > INT_MAX || s_thread < 0) return -1;
    uint64_t start = platform_time_us();
    lock();
    int idx = -1;
    for (int i = 0; i < kMaxAsyncSlots; ++i)
        if (!pending(s_async_slots[i]) && !s_async_slots[i].callback &&
            (idx < 0 || s_async_slots[i].order < s_async_slots[idx].order)) idx = i;
    if (idx < 0 || s_stopping || s_next_async_key > INT_MAX)
    {
        ++s_stats.rejected;
        unlock();
        return -1;
    }
    AsyncSlot& slot = s_async_slots[idx];
    memset(&slot, 0, sizeof(slot));
    slot.key = (S32)s_next_async_key++;
    slot.order = ++s_next_order;
    slot.status = IFILE_RDSTAT_QUEUED;
    slot.size = aSize;
    slot.buffer = (unsigned char*)buf;
    slot.file = file;
    slot.callback = callback;
    slot.queued_at = start;
    file->ps.asynckey = slot.key;
    S32 key = slot.key;
    ++s_stats.submitted;
    if (++s_stats.depth > s_stats.peak_depth) s_stats.peak_depth = s_stats.depth;
    sceKernelClearEventFlag(s_done, ~(1U << idx));
    unlock();
    sceKernelSetEventFlag(s_work, 1);
    lock(); maximum(s_stats.max_submit_us, platform_time_us() - start); unlock();
    return key;
}

IFILE_READSECTOR_STATUS iFileReadAsyncStatus(S32 key, S32* amtToFar)
{
    if (amtToFar) *amtToFar = 0;
    if (key <= 0 || s_lock < 0) return IFILE_RDSTAT_EXPIRED;
    lock();
    IFILE_READSECTOR_STATUS status = IFILE_RDSTAT_EXPIRED;
    for (int i = 0; i < kMaxAsyncSlots; ++i)
        if (s_async_slots[i].key == key)
        {
            status = s_async_slots[i].status;
            if (amtToFar) *amtToFar = s_async_slots[i].bytes_read;
            break;
        }
    unlock();
    return status;
}

U32 iFileClose(tag_xFile* file)
{
    if (!file) return 1;
    drain(file, true);
    int rc = 0;
    if (opened(file))
    {
        platform_ms_io_lock();
        rc = sceIoClose(file->ps.fd);
        platform_ms_io_unlock();
    }
    file->ps.fd = file->ps.asynckey = -1;
    file->ps.flags = 0;
    return rc < 0 ? 1 : 0;
}

U32 iFileGetSize(tag_xFile* file)
{
    if (!file) return 0;
    return (U32)(file->ps.length > 0 ? file->ps.length : 0);
}

void iFileReadStop()
{
    drain(NULL, true);
}

U32 iFileFind(const char* name, tag_xFile* file)
{
    if (!name || !file) return 1;
    if (iFileOpen(name, IFILE_OPEN_READ, file) != 0)
    {
        return 1;
    }
    iFileClose(file);
    return 0;
}

void iFileGetInfo(tag_xFile* file, U32* addr, U32* length)
{
    if (addr) *addr = 0;
    if (length) *length = file ? iFileGetSize(file) : 0;
}

void iFileAsyncService()
{
    if (s_thread < 0 || sceKernelGetThreadId() != s_owner || s_servicing) return;
    s_servicing = true;
    uint64_t through = s_next_order;
    for (int count = 0; count < kMaxAsyncSlots; ++count)
    {
        lock();
        int idx = -1;
        for (int i = 0; i < kMaxAsyncSlots; ++i)
            if (s_async_slots[i].callback && !pending(s_async_slots[i]) &&
                s_async_slots[i].order <= through &&
                (idx < 0 || s_async_slots[i].order < s_async_slots[idx].order)) idx = i;
        if (idx < 0) { unlock(); break; }
        AsyncSlot slot = s_async_slots[idx];
        s_async_slots[idx].callback = NULL;
        s_async_slots[idx].file = NULL;
        maximum(s_stats.max_lag_us, platform_time_us() - slot.finished_at);
        slot.file->ps.asynckey = slot.key;
        unlock();
        if (s_trace)
            platform_log("FileAsyncRead: key=%d path='%s' bytes=%d/%u status=%d queue_us=%llu read_us=%llu lag_us=%llu",
                         (int)slot.key, slot.file->ps.path, (int)slot.bytes_read,
                         (unsigned)slot.size, (int)slot.status,
                         (unsigned long long)(slot.started_at - slot.queued_at),
                         (unsigned long long)(slot.finished_at - slot.started_at),
                         (unsigned long long)(platform_time_us() - slot.finished_at));
        slot.callback(slot.file); // Outside the lock; may queue, seek, close or stop.
    }
    s_servicing = false;
}

U32* iFileLoad(char* name, U32* buffer, U32* size)
{
    tag_xFile xf;
    memset(&xf, 0, sizeof(xf));
    if (iFileOpen(name, IFILE_OPEN_READ, &xf) != 0)
    {
        if (size) *size = 0;
        return NULL;
    }
    U32 len = iFileGetSize(&xf);
    if (size) *size = len;
    U32* dst = buffer ? buffer : (U32*)platform_allocate(len ? len : 1);
    if (dst && len > 0)
    {
        iFileRead(&xf, dst, len);
    }
    iFileClose(&xf);
    return dst;
}
