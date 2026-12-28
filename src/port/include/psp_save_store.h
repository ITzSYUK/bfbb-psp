#ifndef PSP_SAVE_STORE_H
#define PSP_SAVE_STORE_H

// Native xSG GDAT files, with a temporary write and one committed backup.
// No platform envelope: IDs, leaders and the engine CRC remain unchanged.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace psp_save
{
const int max_size = 4 * 1024 * 1024;
enum Result { ok, missing, corrupt, io_error, invalid };
struct IO
{
    virtual int open(const char* path, bool write) = 0;
    virtual int read(int fd, void* data, int n) = 0;
    virtual int write(int fd, const void* data, int n) = 0;
    virtual int seek(int fd, int offset) = 0;
    virtual int close(int fd) = 0;
    virtual int size(const char* path) = 0; // -1: absent, -2: device/I/O error
    virtual bool remove(const char* path) = 0; // absent is success
    virtual bool rename(const char* from, const char* to) = 0;
    virtual bool sync() = 0;
};
struct Info { int size; bool backup; };
inline uint32_t word(const unsigned char* p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
inline uint32_t crc(uint32_t value, const unsigned char* data, int n)
{
    for (int i = 0; i < n; ++i)
    {
        value ^= (uint32_t)data[i] << 24;
        for (int bit = 0; bit < 8; ++bit)
            value = value & 0x80000000U ? (value << 1) ^ 0x04C11DB7U : value << 1;
    }
    return value;
}
inline bool exact_read(IO& io, int fd, void* data, int n)
{
    unsigned char* p = (unsigned char*)data;
    while (n > 0)
    {
        int got = io.read(fd, p, n);
        if (got <= 0 || got > n) return false;
        p += got; n -= got;
    }
    return true;
}
inline bool header(const unsigned char* p, int n)
{
    return n >= 28 && n <= max_size && word(p) == 0x47444154U &&
           word(p + 4) == 1 && word(p + 8) == (uint32_t)n;
}
inline bool block(const unsigned char* p, int remaining)
{
    return remaining >= 12 && word(p + 4) <= (uint32_t)(remaining - 12) &&
           word(p + 8) <= word(p + 4);
}
inline bool valid_memory(const void* data, int n)
{
    const unsigned char* p = (const unsigned char*)data;
    if (!p || !header(p, n) || crc(0xffffffffU, p + 16, n - 16) != word(p + 12)) return false;
    int offset = 16;
    while (offset < n)
    {
        if (!block(p + offset, n - offset)) return false;
        offset += 12 + (int)word(p + offset + 4);
    }
    return offset == n;
}
inline Result inspect_one(IO& io, const char* path, int& size)
{
    size = io.size(path);
    if (size == -1) return missing;
    if (size < 0) return io_error;
    if (size < 28 || size > max_size) return corrupt;
    int fd = io.open(path, false);
    if (fd < 0) return io_error;
    unsigned char buf[4096];
    Result result = corrupt;
    if (!exact_read(io, fd, buf, 16)) result = io_error;
    else if (header(buf, size))
    {
        uint32_t expected = word(buf + 12), checksum = 0xffffffffU;
        int remaining = size - 16;
        result = ok;
        while (remaining > 0)
        {
            int n = remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining;
            if (!exact_read(io, fd, buf, n)) { result = io_error; break; }
            checksum = crc(checksum, buf, n); remaining -= n;
        }
        if (result == ok && checksum != expected) result = corrupt;
        int offset = 16;
        while (result == ok && offset < size)
        {
            if (size - offset < 12) { result = corrupt; break; }
            if (io.seek(fd, offset) != offset || !exact_read(io, fd, buf, 12))
                { result = io_error; break; }
            if (!block(buf, size - offset)) { result = corrupt; break; }
            offset += 12 + (int)word(buf + 4);
        }
    }
    if (io.close(fd) < 0) result = io_error;
    return result;
}
inline void suffix(char out[256], const char* path, const char* extension)
{
    snprintf(out, 256, "%s%s", path, extension);
}
inline Result inspect(IO& io, const char* path, Info& info)
{
    info.backup = false;
    Result main = inspect_one(io, path, info.size);
    if (main == ok) return ok;
    char backup[256]; suffix(backup, path, ".bak");
    Result bak = inspect_one(io, backup, info.size);
    if (bak == ok) { info.backup = true; return ok; }
    if (main == io_error || bak == io_error) return io_error;
    return main == missing && bak == missing ? missing : corrupt;
}
inline Result load(IO& io, const char* path, void* data, int capacity, int leader = 0)
{
    Info info;
    Result result = inspect(io, path, info);
    if (result != ok) return result;
    int n = leader ? leader : info.size;
    if (!data || n <= 0 || n > info.size || n > capacity) return invalid;
    char selected[256]; suffix(selected, path, info.backup ? ".bak" : "");
    int fd = io.open(selected, false);
    if (fd < 0) return io_error;
    bool good = exact_read(io, fd, data, n);
    if (io.close(fd) < 0) good = false;
    if (!good) return io_error;
    // Revalidate the actual loaded bytes before handing them to xSG.
    if (!leader && !valid_memory(data, n)) return corrupt;
    if (leader >= 92 && !memchr((char*)data + 28, 0, 64)) return corrupt;
    return ok;
}
inline Result save(IO& io, const char* path, const void* data, int n)
{
    if (!path || strlen(path) > 240 || !valid_memory(data, n)) return invalid;
    char temp[256], backup[256];
    suffix(temp, path, ".tmp"); suffix(backup, path, ".bak");
    int fd = io.open(temp, true);
    if (fd < 0) return io_error;
    const unsigned char* p = (const unsigned char*)data;
    int remaining = n;
    bool good = true;
    while (remaining > 0)
    {
        int wrote = io.write(fd, p, remaining);
        if (wrote <= 0 || wrote > remaining) { good = false; break; }
        p += wrote; remaining -= wrote;
    }
    if (io.close(fd) < 0) good = false;
    if (!good || !io.sync()) return io_error;
    int size;
    if (inspect_one(io, temp, size) != ok) return io_error;
    Result previous = inspect_one(io, path, size);
    if (previous == io_error) return io_error;
    if (previous == ok)
    {
        // A complete main still exists if interrupted before this rename.
        if (!io.remove(backup) || !io.rename(path, backup) || !io.sync()) return io_error;
    }
    else if (previous != missing && !io.remove(path)) return io_error;
    // Never promote a leftover .tmp on startup: it was not committed.
    if (!io.rename(temp, path) || !io.sync()) return io_error;
    return ok;
}
} // namespace psp_save
#endif
