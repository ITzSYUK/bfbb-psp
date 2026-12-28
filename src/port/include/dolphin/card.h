#ifndef BFBB_PSP_DOLPHIN_CARD_H
#define BFBB_PSP_DOLPHIN_CARD_H

#include <dolphin/types.h>

#define CARD_WORKAREA_SIZE (5 * 8 * 1024)
#define CARD_MAX_FILE 127
#define CARD_FILENAME_MAX 32
#define CARD_ICON_MAX 8

#define CARD_RESULT_UNLOCKED 1
#define CARD_RESULT_READY 0
#define CARD_RESULT_BUSY -1
#define CARD_RESULT_WRONGDEVICE -2
#define CARD_RESULT_NOCARD -3
#define CARD_RESULT_NOFILE -4
#define CARD_RESULT_IOERROR -5
#define CARD_RESULT_BROKEN -6
#define CARD_RESULT_EXIST -7
#define CARD_RESULT_NOENT -8
#define CARD_RESULT_INSSPACE -9
#define CARD_RESULT_NOPERM -10
#define CARD_RESULT_LIMIT -11
#define CARD_RESULT_NAMETOOLONG -12
#define CARD_RESULT_ENCODING -13
#define CARD_RESULT_CANCELED -14
#define CARD_RESULT_FATAL_ERROR -128

typedef void (*CARDCallback)(s32 chan, s32 result);

typedef struct CARDFileInfo
{
    s32 chan;
    s32 fileNo;
    s32 offset;
    s32 length;
    u16 iBlock;
    u16 padding;
} CARDFileInfo;

typedef struct CARDStat
{
    char fileName[CARD_FILENAME_MAX];
    u32 length;
    u32 time;
    u8 gameName[4];
    u8 company[2];
    u8 bannerFormat;
    u8 padding;
    u32 iconAddr;
    u16 iconFormat;
    u16 iconSpeed;
    u32 commentAddr;
    u32 offsetBanner;
    u32 offsetBannerTlut;
    u32 offsetIcon[CARD_ICON_MAX];
    u32 offsetIconTlut;
    u32 offsetData;
} CARDStat;

#ifdef __cplusplus
extern "C" {
#endif

int psp_card_probe_ex(int chan, int* memSize, int* sectorSize);

static inline s32 CARDProbeEx(s32 chan, s32* memSize, s32* sectorSize)
{
    int m = 0, s = 8192;
    int rc = psp_card_probe_ex((int)chan, &m, &s);
    if (memSize) *memSize = (s32)m;
    if (sectorSize) *sectorSize = (s32)s;
    return (s32)rc;
}
static inline s32 CARDMount(s32 chan, void* workArea, CARDCallback detachCallback)
{
    (void)workArea; (void)detachCallback;
    return (s32)psp_card_probe_ex((int)chan, (int*)0, (int*)0);
}
static inline s32 CARDUnmount(s32 chan) { (void)chan; return CARD_RESULT_READY; }
static inline s32 CARDCheck(s32 chan) { (void)chan; return CARD_RESULT_READY; }
static inline s32 CARDFormatAsync(s32 chan, CARDCallback callback)
{
    (void)chan; (void)callback;
    return CARD_RESULT_READY;
}
static inline s32 CARDGetResultCode(s32 chan) { (void)chan; return CARD_RESULT_READY; }
static inline s32 CARDGetXferredBytes(s32 chan) { (void)chan; return 0; }
static inline s32 CARDDelete(s32 chan, const char* fileName)
{
    (void)chan; (void)fileName;
    return CARD_RESULT_READY;
}

#ifdef __cplusplus
}
#endif

#endif
