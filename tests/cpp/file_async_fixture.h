#ifndef FILE_ASYNC_FIXTURE_H
#define FILE_ASYNC_FIXTURE_H
// Host adapters for PSP kernel/I/O only. Queue and lifecycle code is production.
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include "xFile.h"

typedef int SceUID;
typedef unsigned SceSize;
enum { PSP_THREAD_ATTR_USER = 0, PSP_EVENT_WAITOR = 1, PSP_EVENT_WAITCLEAR = 0x20 };
enum { PSP_O_RDONLY = O_RDONLY, PSP_O_WRONLY = O_WRONLY,
       PSP_O_CREAT = O_CREAT, PSP_O_TRUNC = O_TRUNC,
       PSP_SEEK_SET = SEEK_SET, PSP_SEEK_CUR = SEEK_CUR, PSP_SEEK_END = SEEK_END };
struct KernelObject
{
    std::mutex mutex;
    std::condition_variable cv;
    unsigned bits = 0;
    int count = 0;
    int (*entry)(SceSize, void*) = nullptr;
    std::thread thread;
};
static std::mutex kernel_mutex;
static std::map<int, std::shared_ptr<KernelObject>> kernel;
static int next_uid = 10;
static thread_local int current_tid = 1;
static int fail_kernel_create, fail_start;
static int created_objects;
static std::shared_ptr<KernelObject> object(int id)
{
    std::lock_guard<std::mutex> guard(kernel_mutex);
    assert(kernel.count(id));
    return kernel.at(id);
}
static int create_object()
{
    if (fail_kernel_create && ++created_objects == fail_kernel_create) return -1;
    std::lock_guard<std::mutex> guard(kernel_mutex);
    int id = next_uid++;
    kernel[id] = std::make_shared<KernelObject>();
    return id;
}
static int delete_object(int id)
{
    std::lock_guard<std::mutex> guard(kernel_mutex);
    assert(kernel.count(id) && !kernel.at(id)->thread.joinable());
    kernel.erase(id);
    return 0;
}
static int sceKernelCreateSema(const char*, int, int count, int, void*)
{
    int id = create_object();
    if (id >= 0) object(id)->count = count;
    return id;
}
static int sceKernelWaitSema(int id, int count, void*)
{
    auto obj = object(id);
    std::unique_lock<std::mutex> guard(obj->mutex);
    obj->cv.wait(guard, [&]{ return obj->count >= count; });
    obj->count -= count;
    return 0;
}
static int sceKernelSignalSema(int id, int count)
{
    auto obj = object(id);
    std::lock_guard<std::mutex> guard(obj->mutex);
    obj->count += count;
    obj->cv.notify_all();
    return 0;
}
static int sceKernelCreateEventFlag(const char*, int, unsigned bits, void*)
{
    int id = create_object();
    if (id >= 0) object(id)->bits = bits;
    return id;
}
static int sceKernelSetEventFlag(int id, unsigned bits)
{
    auto obj = object(id);
    std::lock_guard<std::mutex> guard(obj->mutex);
    obj->bits |= bits;
    obj->cv.notify_all();
    return 0;
}
static int sceKernelClearEventFlag(int id, unsigned bits)
{
    auto obj = object(id);
    std::lock_guard<std::mutex> guard(obj->mutex);
    obj->bits &= bits;
    return 0;
}
static int sceKernelWaitEventFlag(int id, unsigned bits, int mode, void*, void*)
{
    auto obj = object(id);
    std::unique_lock<std::mutex> guard(obj->mutex);
    obj->cv.wait(guard, [&]{ return (obj->bits & bits) != 0; });
    if (mode & PSP_EVENT_WAITCLEAR) obj->bits &= ~bits;
    return 0;
}
static int sceKernelCreateThread(const char*, int (*entry)(SceSize, void*), int, int, int, void*)
{
    int id = create_object();
    if (id >= 0) object(id)->entry = entry;
    return id;
}
static int sceKernelStartThread(int id, int, void*)
{
    if (fail_start) return -1;
    auto obj = object(id);
    obj->thread = std::thread([obj, id]{ current_tid = id; obj->entry(0, nullptr); });
    return 0;
}
static int sceKernelWaitThreadEnd(int id, void*) { object(id)->thread.join(); return 0; }
static int sceKernelDeleteThread(int id) { return delete_object(id); }
static int sceKernelDeleteSema(int id) { return delete_object(id); }
static int sceKernelDeleteEventFlag(int id) { return delete_object(id); }
static int sceKernelGetThreadId() { return current_tid; }
static int sceKernelDelayThread(unsigned us)
{
    std::this_thread::sleep_for(std::chrono::microseconds(us));
    return 0;
}

static std::atomic<bool> power_suspended(false), block_reads(false), read_entered(false);
static std::atomic<unsigned> resume_generation(0), io_reads(0), writes_after_close(0);
static std::atomic<bool> fail_read(false), fail_open(false), fail_seek(false);
static std::atomic<bool> suspend_in_read(false);
static std::atomic<unsigned> short_read_limit(0);
static std::atomic<int> forbidden_fd(-1), reused_fd(-1);
static std::mutex gate_mutex;
static std::condition_variable gate_cv;
static void release_reads()
{
    std::lock_guard<std::mutex> guard(gate_mutex);
    block_reads = false;
    gate_cv.notify_all();
}
static int sceIoOpen(const char* path, int flags, int mode)
{
    if (fail_open) return -1;
    int fd = open(path, flags, mode);
    int reuse = reused_fd.exchange(-1);
    if (reuse >= 0 && fd >= 0 && reuse != fd) { assert(dup2(fd, reuse) == reuse); close(fd); fd = reuse; }
    return fd;
}
static int sceIoClose(int fd) { return close(fd); }
static int sceIoLseek32(int fd, int offset, int whence)
{
    return fail_seek ? -1 : (int)lseek(fd, offset, whence);
}
static int sceIoRead(int fd, void* buf, unsigned size)
{
    ++io_reads;
    read_entered = true;
    {
        std::unique_lock<std::mutex> guard(gate_mutex);
        gate_cv.wait(guard, []{ return !block_reads.load(); });
    }
    if (fd == forbidden_fd) ++writes_after_close;
    if (suspend_in_read.exchange(false))
    {
        assert(close(fd) == 0);
        reused_fd = fd;
        power_suspended = true;
        return -1;
    }
    unsigned limit = short_read_limit;
    return fail_read ? -1 : (int)read(fd, buf, limit && size > limit ? limit : size);
}

extern "C" {
typedef struct { size_t tracked_live, tracked_peak, kernel_free, kernel_largest; } BfbbMemory;
static BfbbMemory platform_memory() { BfbbMemory mem = {}; return mem; }
static int platform_power_suspended() { return power_suspended; }
static unsigned platform_resume_generation() { return resume_generation; }
static uint64_t platform_time_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void platform_log(const char*, ...) {}
static void* platform_allocate(size_t size) { return malloc(size); }
static void platform_fpu_thread_init(uint32_t*, uint32_t*) {}
static void platform_ms_io_lock(void) {}
static void platform_ms_io_unlock(void) {}
static int platform_wait_ms_ready(unsigned) { return 1; }
static int platform_running(void) { return 1; }
static int platform_ms_read_chunked(int fd, void* dst, size_t size) { return sceIoRead(fd, dst, (unsigned)size); }
}
#endif
