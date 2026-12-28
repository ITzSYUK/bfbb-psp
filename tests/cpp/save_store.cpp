#include "psp_save_store.h"
#include <map>
#include <string>
#include <vector>
#include <assert.h>
#include <algorithm>

typedef std::vector<unsigned char> Bytes;
struct MemoryIO : psp_save::IO
{
    std::map<std::string, Bytes> files;
    std::string current;
    int offset, calls, fail, crash, chunk;
    bool opened;
    MemoryIO() : offset(0), calls(0), fail(0), crash(0), chunk(4096), opened(false) {}
    bool step() { ++calls; if (calls == crash) throw 1; return calls != fail; }
    int open(const char* p, bool wr)
    {
        if (!step()) return -1;
        assert(!opened);
        if (!wr && files.count(p) == 0) return -1;
        if (wr) files[p].clear();
        current = p; offset = 0; opened = true; return 1;
    }
    int read(int, void* p, int n)
    {
        if (!step()) return -1;
        n = std::min(n, std::min(chunk, (int)files[current].size() - offset));
        if (n > 0) memcpy(p, &files[current][offset], n);
        offset += n; return n;
    }
    int write(int, const void* p, int n)
    {
        if (!step()) return -1;
        n = std::min(n, chunk);
        files[current].insert(files[current].end(), (const unsigned char*)p, (const unsigned char*)p + n);
        return n;
    }
    int seek(int, int n) { if (!step()) return -1; offset = n; return n; }
    int close(int) { opened = false; return step() ? 0 : -1; }
    int size(const char* p) { if (!step()) return -2; return files.count(p) ? files[p].size() : -1; }
    bool remove(const char* p) { if (!step()) return false; files.erase(p); return true; }
    bool rename(const char* a, const char* b)
    {
        if (!step() || !files.count(a) || files.count(b)) return false;
        files[b] = files[a]; files.erase(a); return true;
    }
    bool sync() { return step(); }
    void restart() { fail = crash = calls = 0; opened = false; }
};
void put(Bytes& b, int offset, uint32_t v)
{ for (int i = 0; i < 4; ++i) b[offset + i] = (unsigned char)(v >> (i * 8)); }
void checksum(Bytes& b) { put(b, 12, psp_save::crc(0xffffffffU, &b[16], b.size() - 16)); }
Bytes fixture(int progress)
{
    Bytes b(16 + 12 + 256 + 12 + 7000, 0);
    put(b, 0, 0x47444154); put(b, 4, 1); put(b, 8, b.size());
    put(b, 16, 0x4c454452); put(b, 20, 256); put(b, 24, 102);
    memcpy(&b[28], "Bikini Bottom", 14); put(b, 92, progress);
    put(b, 284, 0x524f4f4d); put(b, 288, 7000); put(b, 292, 4);
    memcpy(&b[296], "HB02", 4);
    checksum(b); return b;
}
void expect_load(MemoryIO& io, const Bytes& expected, bool backup = false)
{
    psp_save::Info info;
    assert(psp_save::inspect(io, "slot", info) == psp_save::ok);
    assert(info.size == (int)expected.size() && info.backup == backup);
    Bytes loaded(info.size);
    assert(psp_save::load(io, "slot", &loaded[0], loaded.size()) == psp_save::ok);
    assert(loaded == expected);
}
int main()
{
    Bytes a = fixture(1), b = fixture(2), c = fixture(3);
    assert(psp_save::valid_memory(&a[0], a.size()));
    assert(psp_save::crc(0xffffffffU, (const unsigned char*)"123456789", 9) == 0x0376e6e7U);
    for (int n = 0; n < 28; ++n) assert(!psp_save::valid_memory(&a[0], n));
    Bytes damaged = a; damaged[8] ^= 1;
    assert(!psp_save::valid_memory(&damaged[0], damaged.size()));
    damaged = a; damaged[400] ^= 1;
    assert(!psp_save::valid_memory(&damaged[0], damaged.size()));
    damaged = a; put(damaged, 20, 0xffffffff); checksum(damaged);
    assert(!psp_save::valid_memory(&damaged[0], damaged.size()));
    damaged = a; put(damaged, 24, 257); checksum(damaged);
    assert(!psp_save::valid_memory(&damaged[0], damaged.size()));
    MemoryIO base;
    assert(psp_save::save(base, "slot", &a[0], a.size()) == psp_save::ok);
    expect_load(base, a);
    assert(psp_save::save(base, "slot", &b[0], b.size()) == psp_save::ok);
    expect_load(base, b);
    assert(base.files["slot.bak"] == a);
    base.restart();
    MemoryIO counter = base;
    assert(psp_save::save(counter, "slot", &c[0], c.size()) == psp_save::ok);
    int operations = counter.calls;
    for (int cut = 1; cut <= operations; ++cut)
    {
        for (int mode = 0; mode < 2; ++mode)
        {
            MemoryIO io = base;
            if (mode) io.crash = cut; else io.fail = cut;
            try { psp_save::save(io, "slot", &c[0], c.size()); } catch (int) {}
            io.restart();
            psp_save::Info info;
            assert(psp_save::inspect(io, "slot", info) == psp_save::ok);
            Bytes loaded(info.size);
            assert(psp_save::load(io, "slot", &loaded[0], loaded.size()) == psp_save::ok);
            assert(loaded == b || loaded == c);
        }
    }
    base.files["slot"][400] ^= 1;
    expect_load(base, a, true);
    assert(psp_save::save(base, "slot", &c[0], c.size()) == psp_save::ok);
    expect_load(base, c);
    assert(base.files["slot.bak"] == a); // keep good backup when main was corrupt
    base.files.erase("slot"); base.files["slot.tmp"] = c;
    expect_load(base, a, true); // interrupted commit; tmp is never promoted
    base.files.erase("slot.bak");
    psp_save::Info info;
    assert(psp_save::inspect(base, "slot", info) == psp_save::missing);
    base.files["slot"] = damaged;
    assert(psp_save::inspect(base, "slot", info) == psp_save::corrupt);
    assert(psp_save::save(base, "slot", &damaged[0], damaged.size()) == psp_save::invalid);
    base.files["slot"] = a; base.chunk = 7; // short I/O is supported
    expect_load(base, a);
    Bytes buffer(a.size() + 1, 0xaa);
    assert(psp_save::load(base, "slot", &buffer[0], 100) == psp_save::invalid);
    assert(buffer[0] == 0xaa && buffer.back() == 0xaa);
    assert(psp_save::load(base, "slot", &buffer[0], 116, 116) == psp_save::ok);
    assert(buffer[116] == 0xaa && !memcmp(&buffer[28], "Bikini Bottom", 14));
    puts("save_store: CRC, bounds, slots, short I/O, interrupted writes and recovery OK");
}
