#include "isavegame.h"
#include "psp_save_store.h"
extern "C" {
#include "platform.h"
}
#include <pspiofilemgr.h>
#include <pspiofilemgr_devctl.h>
#include <psprtc.h>
#include <limits.h>

namespace
{
const int kCardCount = 2;
const char* const roots[kCardCount] = {
    "ms0:/PSP/SAVEDATA/BFBBPSP",
    "ms0:/PSP/SAVEDATA/BFBBPSP2",
};
bool sync_warned = false;
bool valid_card(S32 index) { return index >= 0 && index < kCardCount; }
const char* card_root(S32 index) { return valid_card(index) ? roots[index] : NULL; }
struct MsIoGuard
{
    MsIoGuard() { platform_ms_io_lock(); }
    ~MsIoGuard() { platform_ms_io_unlock(); }
};
bool absent_error(int rc)
{
    unsigned u = (unsigned)rc;
    return u == 0x80010002U || u == 0x80020321U;
}
bool present();
class PspSaveIO : public psp_save::IO
{
public:
    int open(const char* p, bool wr) { MsIoGuard g; return sceIoOpen(p, wr ? PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC : PSP_O_RDONLY, 0666); }
    int read(int fd, void* p, int n) { return n > 0 ? platform_ms_read_chunked(fd, p, (size_t)n) : 0; }
    int write(int fd, const void* p, int n) { return n > 0 ? platform_ms_write_chunked(fd, p, (size_t)n) : 0; }
    int seek(int fd, int offset) { MsIoGuard g; return sceIoLseek32(fd, offset, PSP_SEEK_SET); }
    int close(int fd) { MsIoGuard g; return sceIoClose(fd); }
    int size(const char* p)
    {
        MsIoGuard g;
        SceIoStat st;
        int rc = sceIoGetstat(p, &st);
        if (absent_error(rc)) return -1;
        if (rc < 0) return -2;
        return st.st_size > INT_MAX ? psp_save::max_size + 1 : (int)st.st_size;
    }
    bool remove(const char* p) { MsIoGuard g; int rc = sceIoRemove(p); return rc >= 0 || absent_error(rc); }
    bool rename(const char* a, const char* b)
    {
        int rc;
        {
            MsIoGuard g;
            rc = sceIoRename(a, b);
        }
        if (rc < 0) platform_log("iSG: sceIoRename failed rc=0x%08X", (unsigned)rc);
        return rc >= 0;
    }
    bool sync()
    {
        int rc;
        {
            MsIoGuard g;
            rc = sceIoSync("ms0:", 0);
        }
        if (rc < 0 && !sync_warned)
        {
            sync_warned = true;
            platform_log("iSG: sceIoSync(ms0:) rc=0x%08X (using sceIoClose flush)", (unsigned)rc);
        }
        return present();
    }
} io;
struct Session
{
    st_ISGSESSION game;
    bool used, selected, present;
    int load_size[3];
    en_ASYNC_OPCODE operation;
    en_ASYNC_OPSTAT status;
    en_ASYNC_OPERR error;
};
Session sessions[2]; // main transaction and independent autosave monitor
char dates[32];
bool present()
{
    MsIoGuard g;
    SceIoStat st;
    // Real PSP fatms fails sceIoGetstat("ms0:/"); check ms0:/PSP or open the root directory.
    if (sceIoGetstat("ms0:/PSP", &st) >= 0) return true;
    SceUID dir = sceIoDopen("ms0:/");
    if (dir >= 0) { sceIoDclose(dir); return true; }
    return sceIoGetstat("ms0:/", &st) >= 0;
}
Session* session(st_ISGSESSION* game)
{
    for (int i = 0; i < 2; ++i) if (&sessions[i].game == game && sessions[i].used) return &sessions[i];
    return NULL;
}
bool directory(const char* p, bool create)
{
    MsIoGuard g;
    SceIoStat st;
    if (sceIoGetstat(p, &st) >= 0) return FIO_S_ISDIR(st.st_mode) || (st.st_attr & FIO_SO_IFDIR) != 0;
    return create && sceIoMkdir(p, 0777) >= 0;
}
int slot(const char* name)
{
    for (int i = 0; i < 3; ++i)
    {
        char expected[32]; snprintf(expected, sizeof(expected), "SpongeBob%02d", i);
        if (name && !strcmp(name, expected)) return i;
    }
    return -1;
}
bool card_file_path(S32 card, const char* name, char out[256])
{
    const char* r = card_root(card);
    if (!r || slot(name) < 0) return false;
    snprintf(out, 256, "%s/%s", r, name);
    return true;
}
bool path(st_ISGSESSION* game, const char* name, char out[256])
{
    Session* s = session(game);
    if (!s || !s->selected) return false;
    return card_file_path(s->game.slot, name, out);
}
int finish(Session* s, en_ASYNC_OPCODE op, psp_save::Result result)
{
    if (!s) return 0;
    s->operation = op;
    s->status = result == psp_save::ok ? ISG_OPSTAT_SUCCESS : ISG_OPSTAT_FAILURE;
    s->error = result == psp_save::ok ? ISG_OPERR_NONE :
        !present() ? ISG_OPERR_NOCARD : result == psp_save::corrupt ? ISG_OPERR_CORRUPT :
        op == ISG_OPER_SAVE ? ISG_OPERR_SVWRITE : ISG_OPERR_LDREAD;
    return result == psp_save::ok;
}
long long available()
{
    MsIoGuard g;
    SceDevInf info = {};
    SceDevctlCmd cmd = { &info };
    int rc = sceIoDevctl("ms0:", SCE_PR_GETDEV, &cmd, sizeof(cmd), NULL, 0);
    if (rc < 0) rc = sceIoDevctl("ms0:/", SCE_PR_GETDEV, &cmd, sizeof(cmd), NULL, 0);
    if (rc < 0 || info.sectorSize <= 0 || info.sectorCount <= 0) return -1;
    return (long long)info.freeClusters * info.sectorSize * info.sectorCount;
}
}

S32 iSGStartup()
{
    memset(sessions, 0, sizeof(sessions));
    sync_warned = false;
    bool has_ms = present();
    long long free_bytes = has_ms ? available() : -1;
    platform_log("iSG: native GDAT, roots=[%s, %s] present=%d avail_kib=%lld",
                 roots[0], roots[1], has_ms ? 1 : 0, free_bytes >= 0 ? free_bytes / 1024LL : -1LL);
    return 1;
}
S32 iSGShutdown() { memset(sessions, 0, sizeof(sessions)); return 1; }
char* iSGMakeName(en_NAMEGEN_TYPE type, const char*, S32 index)
{
    static char names[8][32]; static unsigned next;
    char* name = names[next++ % 8]; name[0] = 0;
    if (type == ISG_NGTYP_GAMEDIR) strcpy(name, "BFBBPSP");
    else if (type == ISG_NGTYP_GAMEFILE && index >= 0 && index < 3)
        snprintf(name, 32, "SpongeBob%02d", index);
    return name;
}
st_ISGSESSION* iSGSessionBegin(void* client, void (*changed)(void*, en_CHGCODE), S32 monitor)
{
    Session* s = &sessions[monitor ? 1 : 0];
    if (s->used) return NULL;
    memset(s, 0, sizeof(*s)); s->used = true; s->present = present();
    s->game.slot = -1; s->game.cltdata = client; s->game.chgfunc = changed;
    s->status = ISG_OPSTAT_SUCCESS;
    return &s->game;
}
void iSGSessionEnd(st_ISGSESSION* game) { Session* s = session(game); if (s) memset(s, 0, sizeof(*s)); }
S32 iSGTgtCount(st_ISGSESSION*, S32* max) { if (max) *max = kCardCount; return present() ? kCardCount : 0; }
S32 iSGTgtPhysSlotIdx(st_ISGSESSION*, S32 index) { return valid_card(index) && present() ? index : -1; }
U32 iSGTgtState(st_ISGSESSION*, S32 index, const char*) { return valid_card(index) && present() ? 0xfU : 0; }
S32 iSGTgtFormat(st_ISGSESSION*, S32, S32, S32* recover) { if (recover) *recover = 0; return 0; }
S32 iSGTgtSetActive(st_ISGSESSION* game, S32 index)
{
    Session* s = session(game);
    if (!s || !valid_card(index) || !present()) return 0;
    if (game->slot != index)
    {
        game->slot = index;
        s->selected = false;
        memset(s->load_size, 0, sizeof(s->load_size));
    }
    return 1;
}
S32 iSGTgtHaveRoom(st_ISGSESSION* game, S32 index, S32 size, const char*, const char* name,
                  S32* needed, S32* avail, S32* needFile)
{
    (void)game;
    long long free = available();
    // The old file is retained; require a complete new temporary plus directory slack.
    long long required = (long long)size + 64 * 1024;
    char file[256]; psp_save::Info info;
    bool exists = card_file_path(index, name, file) && psp_save::inspect(io, file, info) == psp_save::ok;
    if (needed) *needed = required > INT_MAX ? INT_MAX : (S32)required;
    if (avail) *avail = free < 0 ? 0 : free > INT_MAX ? INT_MAX : (S32)free;
    if (needFile) *needFile = !exists;
    return valid_card(index) && present() && size > 0 && size <= psp_save::max_size && free >= required;
}
S32 iSGTgtHaveRoomStartup(st_ISGSESSION* g, S32 i, S32 n, const char* d, const char* f, S32* b, S32* a, S32* nf)
{ return iSGTgtHaveRoom(g, i, n, d, f, b, a, nf); }
U8 iSGCheckMemoryCard(st_ISGSESSION*, S32 index) { return valid_card(index) && present(); }
S32 iSGSelectGameDir(st_ISGSESSION* game, const char* name)
{
    Session* s = session(game);
    const char* r = s ? card_root(s->game.slot) : NULL;
    if (!s || !r || !name || strcmp(name, "BFBBPSP")) return 0;
    s->selected = false;
    if (!directory(r, false)) return 0;
    for (int i = 0; i < 3; ++i)
    {
        char file[256];
        snprintf(file, sizeof(file), "%s/SpongeBob%02d", r, i);
        psp_save::Info info;
        psp_save::Result rc = psp_save::inspect(io, file, info);
        if (rc == psp_save::ok || rc == psp_save::corrupt)
        {
            s->selected = true;
            return 1;
        }
    }
    return 0;
}
S32 iSGSetupGameDir(st_ISGSESSION* game, const char* name, S32)
{
    Session* s = session(game);
    const char* r = s ? card_root(s->game.slot) : NULL;
    if (!s || !r || !name || strcmp(name, "BFBBPSP")) return 0;
    s->selected = directory("ms0:/PSP", true) && directory("ms0:/PSP/SAVEDATA", true) && directory(r, true);
    if (!s->selected) finish(s, ISG_OPER_SAVE, psp_save::io_error);
    return s->selected;
}
S32 iSGFileSize(st_ISGSESSION* game, const char* name)
{
    char file[256]; if (!path(game, name, file)) return 0;
    psp_save::Info info; psp_save::Result rc = psp_save::inspect(io, file, info);
    int n = rc == psp_save::ok ? info.size : rc == psp_save::corrupt ? 116 : 0;
    session(game)->load_size[slot(name)] = n;
    return n;
}
char* iSGFileModDate(st_ISGSESSION* game, const char* name, S32* sec, S32* min, S32* hour, S32* month, S32* day, S32* year)
{
    dates[0] = 0; char file[256]; if (!path(game, name, file)) return NULL;
    psp_save::Info info; if (psp_save::inspect(io, file, info) != psp_save::ok) return NULL;
    if (info.backup) strcat(file, ".bak");
    SceIoStat st;
    {
        MsIoGuard g;
        if (sceIoGetstat(file, &st) < 0) return NULL;
    }
    ScePspDateTime& t = st.sce_st_mtime;
    if (sec) *sec = t.second;
    if (min) *min = t.minute;
    if (hour) *hour = t.hour;
    if (month) *month = t.month;
    if (day) *day = t.day;
    if (year) *year = t.year;
    snprintf(dates, sizeof(dates), "%02u/%02u/%04u %02u:%02u", t.month, t.day, t.year, t.hour, t.minute);
    return dates;
}
char* iSGFileModDate(st_ISGSESSION* game, const char* name) { return iSGFileModDate(game, name, NULL, NULL, NULL, NULL, NULL, NULL); }
void iSGMakeTimeStamp(char* out)
{
    ScePspDateTime t = {}; sceRtcGetCurrentClockLocalTime(&t);
    if (out) sprintf(out, "%02u/%02u/%04u %02u:%02u", t.month, t.day, t.year, t.hour, t.minute);
}
en_ASYNC_OPSTAT iSGPollStatus(st_ISGSESSION* game, en_ASYNC_OPCODE* op, S32)
{
    Session* s = session(game); if (op) *op = s ? s->operation : ISG_OPER_NOOP;
    return s ? s->status : ISG_OPSTAT_FAILURE;
}
en_ASYNC_OPERR iSGOpError(st_ISGSESSION* game, char* message)
{
    Session* s = session(game); if (message) message[0] = 0;
    return s ? s->error : ISG_OPERR_NOOPER;
}
S32 iSGReadLeader(st_ISGSESSION* game, const char* name, char* data, S32 n, S32)
{
    char file[256]; if (!path(game, name, file)) return 0;
    return finish(session(game), ISG_OPER_LOAD, psp_save::load(io, file, data, n, n));
}
S32 iSGSaveFile(st_ISGSESSION* game, const char* name, char* data, S32 n, S32, char*)
{
    Session* s = session(game); char file[256];
    if (!path(game, name, file)) return finish(s, ISG_OPER_SAVE, psp_save::invalid);
    if (!iSGTgtHaveRoom(game, s->game.slot, n, NULL, name, NULL, NULL, NULL))
    {
        finish(s, ISG_OPER_SAVE, psp_save::io_error);
        if (present()) s->error = ISG_OPERR_SVNOSPACE;
        return 0;
    }
    psp_save::Result rc = psp_save::save(io, file, data, n);
    platform_log("iSG save card=%d slot=%d bytes=%d result=%d", s->game.slot, slot(name), n, (int)rc);
    return finish(s, ISG_OPER_SAVE, rc);
}
S32 iSGLoadFile(st_ISGSESSION* game, const char* name, char* data, S32)
{
    Session* s = session(game); char file[256];
    if (!path(game, name, file)) return finish(s, ISG_OPER_LOAD, psp_save::invalid);
    psp_save::Info info; psp_save::Result rc = psp_save::inspect(io, file, info);
    if (rc == psp_save::ok && info.size != s->load_size[slot(name)]) rc = psp_save::invalid;
    if (rc == psp_save::ok) rc = psp_save::load(io, file, data, s->load_size[slot(name)]);
    platform_log("iSG load card=%d slot=%d result=%d backup=%d", s->game.slot, slot(name), (int)rc, rc == psp_save::ok && info.backup);
    int ok = finish(s, ISG_OPER_LOAD, rc);
    // Keep xSGProcess returning 1 on a corrupt slot so zSaveLoad_LoadGame polls
    // xSGAsyncStatus + xSGWrapup on the zeroed loadbuf and shows "damaged save game".
    return rc == psp_save::corrupt ? 1 : ok;
}
S32 iSG_mcidx2slot(S32 index, S32* out, S32* physical)
{
    bool ok = valid_card(index) && present();
    if (out) *out = ok ? index : -1;
    if (physical) *physical = ok ? index : -1;
    return ok ? 1 : 0;
}
void iSGAutoSave_Startup() {}
st_ISGSESSION* iSGAutoSave_Connect(S32 index, void* client, void (*changed)(void*, en_CHGCODE))
{
    if (!valid_card(index) || !present()) return NULL;
    st_ISGSESSION* game = iSGSessionBegin(client, changed, 1);
    if (game) iSGTgtSetActive(game, index);
    return game;
}
void iSGAutoSave_Disconnect(st_ISGSESSION* game) { iSGSessionEnd(game); }
S32 iSGAutoSave_Monitor(st_ISGSESSION* game, S32 index)
{
    Session* s = session(game); if (!s) return 0;
    bool now = valid_card(index) && present();
    if (now != s->present)
    {
        s->present = now;
        if (game->chgfunc) game->chgfunc(game->cltdata, ISG_CHG_TARGET);
    }
    return now;
}
S32 iSGCheckForWrongDevice() { return -1; }
S32 iSGCheckForCorruptFiles(st_ISGSESSION* game, char files[][64])
{
    int count = 0;
    for (int i = 0; i < 3; ++i)
    {
        char file[256]; const char* name = iSGMakeName(ISG_NGTYP_GAMEFILE, NULL, i);
        psp_save::Info info;
        if (path(game, name, file) && psp_save::inspect(io, file, info) == psp_save::corrupt)
        { if (files) strcpy(files[count], name); ++count; }
    }
    return count;
}

extern "C" int psp_card_probe_ex(int chan, int* memSize, int* sectorSize)
{
    if (sectorSize) *sectorSize = 8192;
    if (valid_card(chan) && present())
    {
        if (memSize) *memSize = 64;
        return 0; // CARD_RESULT_READY
    }
    if (memSize) *memSize = 0;
    return -3; // CARD_RESULT_NOCARD
}
