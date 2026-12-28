#ifndef BFBB_PSP_DOLPHIN_OS_H
#define BFBB_PSP_DOLPHIN_OS_H

#include <dolphin/types.h>
#include <dolphin/os/OSTime.h>
#include <dolphin/os/OSFastCast.h>

typedef struct OSFontHeader
{
    u16 fontType;
    u16 firstChar;
    u16 lastChar;
    u16 invalChar;
    u16 ascent;
    u16 descent;
    u16 width;
    u16 leading;
    u16 cellWidth;
    u16 cellHeight;
    u32 sheetSize;
    u16 sheetFormat;
    u16 sheetColumn;
    u16 sheetRow;
    u16 sheetWidth;
    u16 sheetHeight;
    u16 widthTable;
    u32 sheetImage;
    u32 sheetFullSize;
    u8 c0;
    u8 c1;
    u8 c2;
    u8 c3;
} OSFontHeader;

typedef struct _GXRenderModeObj
{
    u32 viTVmode;
    u16 fbWidth;
    u16 efbHeight;
    u16 xfbHeight;
    u16 viXOrigin;
    u16 viYOrigin;
    u16 viWidth;
    u16 viHeight;
    u32 xFBmode;
    u8 field_rendering;
    u8 aa;
    u8 sample_pattern[12][2];
    u8 vfilter[7];
} GXRenderModeObj;

typedef struct DVDCommandBlock
{
    void* next;
    void* prev;
    u32 command;
    s32 state;
    u32 offset;
    u32 length;
    void* addr;
    u32 currTransferSize;
    u32 transferredSize;
    void* id;
    void* callback;
    void* userData;
} DVDCommandBlock;

typedef struct DVDFileInfo
{
    DVDCommandBlock cb;
    u32 startAddr;
    u32 length;
    void* callback;
} DVDFileInfo;

#ifdef __cplusplus
extern "C" {
#endif

static inline void OSResetSystem(int reset, u32 resetCode, BOOL forceMenu)
{
    (void)reset; (void)resetCode; (void)forceMenu;
}

#ifdef __cplusplus
}
#endif

#endif
