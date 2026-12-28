// Exercise the real isavegame.cpp against simulated PSP-3000 fatms quirks:
// - sceIoGetstat("ms0:/") fails with 0x80010016 (EINVAL)
// - sceIoSync("ms0:", 0) fails with 0x80020325 (UNSUP)
// - sceIoGetstat on missing files returns 0x80020321 (NOFILE)
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <string>

typedef int SceUID;
typedef int S32;
typedef unsigned U32;
typedef unsigned char U8;
#define PSP_O_RDONLY O_RDONLY
#define PSP_O_WRONLY O_WRONLY
#define PSP_O_CREAT O_CREAT
#define PSP_O_TRUNC O_TRUNC
#define PSP_SEEK_SET SEEK_SET
#define FIO_S_IFMT 0xF000
#define FIO_S_IFDIR 0x1000
#define FIO_S_ISDIR(m) (((m) & FIO_S_IFMT) == FIO_S_IFDIR)
#define FIO_SO_IFDIR 0x0010
#define SCE_PR_GETDEV 0x02425818

struct ScePspDateTime { uint16_t year, month, day, hour, minute, second; uint32_t microsecond; };
struct SceIoStat { uint32_t st_mode, st_attr; int64_t st_size; ScePspDateTime sce_st_ctime, sce_st_atime, sce_st_mtime; };
struct SceDevInf { uint32_t maxClusters, freeClusters, maxSectors; int32_t sectorSize, sectorCount; };
struct SceDevctlCmd { SceDevInf* dev_inf; };

enum en_CHGCODE { ISG_CHG_NONE, ISG_CHG_TARGET };
enum en_NAMEGEN_TYPE { ISG_NGTYP_GAMEDIR, ISG_NGTYP_GAMEFILE };
enum en_ASYNC_OPCODE { ISG_OPER_NOOP, ISG_OPER_SAVE, ISG_OPER_LOAD };
enum en_ASYNC_OPSTAT { ISG_OPSTAT_FAILURE, ISG_OPSTAT_SUCCESS };
enum en_ASYNC_OPERR { ISG_OPERR_NONE, ISG_OPERR_NOOPER, ISG_OPERR_NOCARD, ISG_OPERR_CORRUPT, ISG_OPERR_SVWRITE, ISG_OPERR_LDREAD, ISG_OPERR_SVNOSPACE };
struct st_ISGSESSION { S32 slot; void* cltdata; void (*chgfunc)(void*, en_CHGCODE); };

static std::string g_root_dir;
static bool g_card_inserted = true;
static int g_sync_calls = 0;

static std::string map_path(const char* p)
{
    if (strncmp(p, "ms0:/", 5) == 0) return g_root_dir + "/" + (p + 5);
    if (strcmp(p, "ms0:") == 0) return g_root_dir;
    return p;
}

extern "C" void platform_log(const char*, ...) {}
extern "C" void platform_ms_io_lock(void) {}
extern "C" void platform_ms_io_unlock(void) {}

int sceIoOpen(const char* p, int flags, int mode)
{
    if (!g_card_inserted) return (int)0x80020321U;
    return ::open(map_path(p).c_str(), flags, mode ? mode : 0666);
}
int sceIoRead(int fd, void* p, int n) { return (int)::read(fd, p, n); }
int sceIoWrite(int fd, const void* p, int n) { return (int)::write(fd, p, n); }
extern "C" int platform_ms_read_chunked(int fd, void* p, size_t n) { return sceIoRead(fd, p, (int)n); }
extern "C" int platform_ms_write_chunked(int fd, const void* p, size_t n) { return sceIoWrite(fd, p, (int)n); }
int sceIoLseek32(int fd, int offset, int whence) { return (int)::lseek(fd, offset, whence); }
int sceIoClose(int fd) { return ::close(fd); }
int sceIoRemove(const char* p)
{
    if (!g_card_inserted) return (int)0x80020321U;
    int rc = ::unlink(map_path(p).c_str());
    return rc == 0 ? 0 : (errno == ENOENT ? (int)0x80020321U : -1);
}
int sceIoRename(const char* a, const char* b)
{
    if (!g_card_inserted) return (int)0x80020321U;
    return ::rename(map_path(a).c_str(), map_path(b).c_str()) == 0 ? 0 : -1;
}
int sceIoMkdir(const char* p, int mode)
{
    if (!g_card_inserted) return (int)0x80020321U;
    return ::mkdir(map_path(p).c_str(), mode ? mode : 0777) == 0 ? 0 : -1;
}
int sceIoGetstat(const char* p, SceIoStat* out)
{
    if (!g_card_inserted) return (int)0x80020321U;
    // Simulate real PSP-3000 fatms quirk: root "ms0:/" ALWAYS fails sceIoGetstat!
    if (strcmp(p, "ms0:/") == 0 || strcmp(p, "ms0:") == 0) return (int)0x80010016U;
    struct stat st;
    if (::stat(map_path(p).c_str(), &st) != 0) return (int)0x80020321U;
    memset(out, 0, sizeof(*out));
    out->st_mode = S_ISDIR(st.st_mode) ? FIO_S_IFDIR : 0x2000;
    out->st_attr = S_ISDIR(st.st_mode) ? FIO_SO_IFDIR : 0x0020;
    out->st_size = st.st_size;
    out->sce_st_mtime.year = 2026; out->sce_st_mtime.month = 12; out->sce_st_mtime.day = 1;
    return 0;
}
SceUID sceIoDopen(const char* p)
{
    if (!g_card_inserted) return (int)0x80020321U;
    DIR* d = ::opendir(map_path(p).c_str());
    if (!d) return (int)0x80020321U;
    ::closedir(d);
    return 7;
}
int sceIoDclose(SceUID d) { assert(d == 7); return 0; }
int sceIoSync(const char*, unsigned)
{
    ++g_sync_calls;
    // Simulate real PSP user-mode fatms returning SCE_KERNEL_ERROR_UNSUP.
    return (int)0x80020325U;
}
int sceIoDevctl(const char*, unsigned cmd, void* in, int, void*, int)
{
    if (!g_card_inserted || cmd != SCE_PR_GETDEV) return -1;
    SceDevctlCmd* c = (SceDevctlCmd*)in;
    c->dev_inf->maxClusters = 1000000;
    c->dev_inf->freeClusters = 800000; // ~25.6 GiB free
    c->dev_inf->sectorSize = 512;
    c->dev_inf->sectorCount = 64;
    return 0;
}
int sceRtcGetCurrentClockLocalTime(ScePspDateTime* t)
{
    t->year = 2026; t->month = 12; t->day = 1; t->hour = 20; t->minute = 15; t->second = 0;
    return 0;
}

#include "../../src/port/Core/psp/isavegame.cpp"

static void make_gdat(unsigned char* buf, int n, const char* label)
{
    memset(buf, 0, n);
    // Header: magic "GDAT" (0x47444154 LE), ver=1, size=n, crc at +12
    buf[0] = 0x54; buf[1] = 0x41; buf[2] = 0x44; buf[3] = 0x47;
    buf[4] = 1;
    buf[8] = n & 255; buf[9] = (n >> 8) & 255; buf[10] = (n >> 16) & 255; buf[11] = (n >> 24) & 255;
    // One block covering payload [16..n)
    int payload = n - 28;
    buf[16] = 'L'; buf[17] = 'D'; buf[18] = 'R'; buf[19] = '0';
    buf[20] = payload & 255; buf[21] = (payload >> 8) & 255;
    buf[24] = payload & 255; buf[25] = (payload >> 8) & 255;
    strncpy((char*)buf + 28, label, 63);
    uint32_t c = psp_save::crc(0xffffffffU, buf + 16, n - 16);
    buf[12] = c & 255; buf[13] = (c >> 8) & 255; buf[14] = (c >> 16) & 255; buf[15] = (c >> 24) & 255;
}

int main()
{
    char cwd[512];
    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    g_root_dir = std::string(cwd) + "/ms0_root";
    assert(::mkdir(g_root_dir.c_str(), 0777) == 0);

    // Case 1: Blank Memory Stick (no PSP/ yet) + sceIoGetstat("ms0:/") fails -> sceIoDopen detects card!
    assert(iSGStartup() == 1);
    st_ISGSESSION* s = iSGSessionBegin(NULL, NULL, 0);
    assert(s != NULL);
    S32 max_t = 0;
    assert(iSGTgtCount(s, &max_t) == 2 && max_t == 2);
    assert(iSGTgtPhysSlotIdx(s, 0) == 0);
    assert(iSGTgtPhysSlotIdx(s, 1) == 1);
    assert(iSGTgtPhysSlotIdx(s, 2) == -1);
    assert(iSGTgtState(s, 0, NULL) == 0xfU);
    assert(iSGTgtState(s, 1, NULL) == 0xfU);
    assert(iSGTgtState(s, 2, NULL) == 0U);
    assert(iSGCheckMemoryCard(s, 0) == 1);
    assert(iSGCheckMemoryCard(s, 1) == 1);
    assert(iSGCheckMemoryCard(s, 2) == 0);
    S32 mc_out = -99, mc_phys = -99;
    assert(iSG_mcidx2slot(0, &mc_out, &mc_phys) == 1 && mc_out == 0 && mc_phys == 0);
    assert(iSG_mcidx2slot(1, &mc_out, &mc_phys) == 1 && mc_out == 1 && mc_phys == 1);
    assert(iSG_mcidx2slot(2, &mc_out, &mc_phys) == 0 && mc_out == -1 && mc_phys == -1);
    assert(iSGTgtSetActive(s, 2) == 0);
    assert(iSGTgtSetActive(s, 0) == 1);
    assert(iSGSetupGameDir(s, "BFBBPSP", 0) == 1);
    // Empty BFBBPSP directory without any slot files should report no games to Load menu.
    assert(iSGSelectGameDir(s, "BFBBPSP") == 0);
    assert(iSGSetupGameDir(s, "BFBBPSP", 0) == 1);

    // Save slot 0 even though sceIoSync("ms0:", 0) returns UNSUP.
    unsigned char gdat1[256], gdat2[256], loaded[256];
    make_gdat(gdat1, sizeof(gdat1), "HB02_SLOT0_V1");
    make_gdat(gdat2, sizeof(gdat2), "HB02_SLOT0_V2");
    assert(iSGTgtHaveRoom(s, 0, sizeof(gdat1), "BFBBPSP", "SpongeBob00", NULL, NULL, NULL) == 1);
    assert(iSGSaveFile(s, "SpongeBob00", (char*)gdat1, sizeof(gdat1), 0, NULL) == 1);
    assert(iSGSelectGameDir(s, "BFBBPSP") == 1);
    assert(g_sync_calls > 0);
    // Overwrite creates .bak and commits new version.
    assert(iSGSaveFile(s, "SpongeBob00", (char*)gdat2, sizeof(gdat2), 0, NULL) == 1);
    assert(iSGFileSize(s, "SpongeBob00") == (S32)sizeof(gdat2));
    memset(loaded, 0, sizeof(loaded));
    assert(iSGLoadFile(s, "SpongeBob00", (char*)loaded, sizeof(loaded)) == 1);
    assert(memcmp(loaded, gdat2, sizeof(gdat2)) == 0);

    // Corrupt main file only -> transparent fallback to valid .bak.
    {
        std::string main_path = g_root_dir + "/PSP/SAVEDATA/BFBBPSP/SpongeBob00";
        int fd = ::open(main_path.c_str(), O_RDWR);
        assert(fd >= 0);
        unsigned char flip = 0;
        assert(::pread(fd, &flip, 1, 40) == 1);
        flip ^= 0xFF;
        assert(::pwrite(fd, &flip, 1, 40) == 1);
        assert(::close(fd) == 0);
        assert(iSGFileSize(s, "SpongeBob00") == (S32)sizeof(gdat1));
        memset(loaded, 0, sizeof(loaded));
        assert(iSGLoadFile(s, "SpongeBob00", (char*)loaded, sizeof(loaded)) == 1);
        assert(iSGPollStatus(s, NULL, 1) == ISG_OPSTAT_SUCCESS);
        assert(memcmp(loaded, gdat1, sizeof(gdat1)) == 0);
    }

    // Corrupt both main and .bak -> iSGFileSize reports 116, iSGReadLeader fails,
    // and iSGLoadFile returns 1 with ISG_OPSTAT_FAILURE + ISG_OPERR_CORRUPT (zeroed buffer)
    // so zSaveLoad_LoadGame triggers the native "damaged save game" prompt.
    {
        std::string bak_path = g_root_dir + "/PSP/SAVEDATA/BFBBPSP/SpongeBob00.bak";
        int fd = ::open(bak_path.c_str(), O_RDWR);
        assert(fd >= 0);
        unsigned char flip = 0;
        assert(::pread(fd, &flip, 1, 40) == 1);
        flip ^= 0xFF;
        assert(::pwrite(fd, &flip, 1, 40) == 1);
        assert(::close(fd) == 0);
        assert(iSGSelectGameDir(s, "BFBBPSP") == 1);
        assert(iSGFileSize(s, "SpongeBob00") == 116);
        char leader[116] = {};
        assert(iSGReadLeader(s, "SpongeBob00", leader, sizeof(leader), 0) == 0);
        unsigned char zero_buf[116] = {};
        assert(iSGLoadFile(s, "SpongeBob00", (char*)zero_buf, sizeof(zero_buf)) == 1);
        assert(iSGPollStatus(s, NULL, 1) == ISG_OPSTAT_FAILURE);
        assert(iSGOpError(s, NULL) == ISG_OPERR_CORRUPT);
        assert(zero_buf[0] == 0 && zero_buf[1] == 0 && zero_buf[2] == 0 && zero_buf[3] == 0);
        // Overwriting a doubly-corrupt slot repairs it cleanly.
        assert(iSGSaveFile(s, "SpongeBob00", (char*)gdat2, sizeof(gdat2), 0, NULL) == 1);
        assert(iSGFileSize(s, "SpongeBob00") == (S32)sizeof(gdat2));
        memset(loaded, 0, sizeof(loaded));
        assert(iSGLoadFile(s, "SpongeBob00", (char*)loaded, sizeof(loaded)) == 1);
        assert(iSGPollStatus(s, NULL, 1) == ISG_OPSTAT_SUCCESS);
        assert(memcmp(loaded, gdat2, sizeof(gdat2)) == 0);
    }

    // Case 1b: Second virtual memory card (slot 1 -> ms0:/PSP/SAVEDATA/BFBBPSP2) is fully independent.
    {
        unsigned char gdat_c2[256];
        make_gdat(gdat_c2, sizeof(gdat_c2), "JF01_CARD2_SLOT0");
        assert(iSGTgtSetActive(s, 1) == 1);
        // Switching cards must clear directory selection; empty card 2 reports no games for Load.
        assert(iSGSelectGameDir(s, "BFBBPSP") == 0);
        assert(iSGFileSize(s, "SpongeBob00") == 0);
        S32 need_file = -1;
        assert(iSGTgtHaveRoom(s, 1, sizeof(gdat_c2), "BFBBPSP", "SpongeBob00", NULL, NULL, &need_file) == 1);
        assert(need_file == 1);
        // Save to card 2 creates BFBBPSP2 and leaves card 1 untouched.
        assert(iSGSetupGameDir(s, "BFBBPSP", 0) == 1);
        assert(iSGSaveFile(s, "SpongeBob00", (char*)gdat_c2, sizeof(gdat_c2), 0, NULL) == 1);
        assert(iSGSelectGameDir(s, "BFBBPSP") == 1);
        assert(iSGTgtHaveRoom(s, 1, sizeof(gdat_c2), "BFBBPSP", "SpongeBob00", NULL, NULL, &need_file) == 1);
        assert(need_file == 0);
        assert(iSGFileSize(s, "SpongeBob00") == (S32)sizeof(gdat_c2));
        memset(loaded, 0, sizeof(loaded));
        assert(iSGLoadFile(s, "SpongeBob00", (char*)loaded, sizeof(loaded)) == 1);
        assert(memcmp(loaded, gdat_c2, sizeof(gdat_c2)) == 0);
        // Verify physical isolation on disk and that card 1 still has gdat2.
        struct stat st_c2;
        assert(::stat((g_root_dir + "/PSP/SAVEDATA/BFBBPSP2/SpongeBob00").c_str(), &st_c2) == 0);
        assert(iSGTgtSetActive(s, 0) == 1);
        assert(iSGSelectGameDir(s, "BFBBPSP") == 1);
        assert(iSGFileSize(s, "SpongeBob00") == (S32)sizeof(gdat2));
        memset(loaded, 0, sizeof(loaded));
        assert(iSGLoadFile(s, "SpongeBob00", (char*)loaded, sizeof(loaded)) == 1);
        assert(memcmp(loaded, gdat2, sizeof(gdat2)) == 0);
    }

    // Case 1c: Autosave monitor and CARDProbeEx bridge work for both card 0 and card 1, reject >= 2.
    {
        st_ISGSESSION* mon1 = iSGAutoSave_Connect(1, NULL, NULL);
        assert(mon1 != NULL && mon1->slot == 1);
        assert(iSGAutoSave_Monitor(mon1, 1) == 1);
        assert(iSGAutoSave_Monitor(mon1, 2) == 0);
        iSGAutoSave_Disconnect(mon1);
        assert(iSGAutoSave_Connect(2, NULL, NULL) == NULL);
    }
    S32 card_mem = -1, card_sec = -1;
    assert(psp_card_probe_ex(0, &card_mem, &card_sec) == 0);
    assert(card_mem == 64 && card_sec == 8192);
    assert(psp_card_probe_ex(1, &card_mem, &card_sec) == 0);
    assert(card_mem == 64 && card_sec == 8192);
    assert(psp_card_probe_ex(2, &card_mem, &card_sec) == -3);
    assert(card_mem == 0 && card_sec == 8192);

    // Case 2: Card physically removed -> iSGTgtCount == 0 and save fails with ISG_OPERR_NOCARD.
    g_card_inserted = false;
    assert(psp_card_probe_ex(0, &card_mem, &card_sec) == -3);
    assert(psp_card_probe_ex(1, &card_mem, &card_sec) == -3);
    assert(iSGTgtCount(s, &max_t) == 0);
    assert(iSGCheckMemoryCard(s, 0) == 0);
    assert(iSGCheckMemoryCard(s, 1) == 0);
    assert(iSGSaveFile(s, "SpongeBob00", (char*)gdat1, sizeof(gdat1), 0, NULL) == 0);
    assert(iSGOpError(s, NULL) == ISG_OPERR_NOCARD);
    iSGSessionEnd(s);
    iSGShutdown();
    return 0;
}
