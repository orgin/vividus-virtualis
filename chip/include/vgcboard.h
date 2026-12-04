/*
 * vgcboard.h -- the parts of AmigaOS 4's Picasso96 board driver interface that
 * vividus.chip uses. The OS4 SDK does not publish this interface (graphics/board.h only
 * has GetBoardDataTagList); the layout is Picasso96's BoardInfo as AmigaOS 4 uses it. Every
 * offset we rely on is checked below at compile time.
 *
 * OS4 traps (do NOT write): BoardInfo+1616, +1642, +1646 (graphics.library internals),
 * anything past about +1650 except the few private fields named here.
 */
#ifndef VGCBOARD_H
#define VGCBOARD_H

#include <exec/types.h>
#include <exec/nodes.h>
#include <exec/lists.h>
#include <exec/semaphores.h>
#include <exec/interrupts.h>
#include <graphics/gfx.h>
#include <libraries/Picasso96.h>
#include <stddef.h>

#pragma pack(2)

#define MAXMODES 5 /* PLANAR, CHUNKY, HICOLOR, TRUECOLOR, TRUEALPHA */
#define MC_CHUNKY 1
#define MC_HICOLOR 2
#define MC_TRUEALPHA 4

#define GMF_HPOLARITY 0x04
#define GMF_VPOLARITY 0x08

struct ModeInfo {
    struct Node Node;
    UWORD OpenCount;
    UWORD Active;
    UWORD Width;
    UWORD Height;
    UBYTE Depth;
    UBYTE Flags;
    UWORD HorTotal;
    UWORD HorBlankSize;
    UWORD HorSyncStart;
    UWORD HorSyncSize;
    UBYTE HorSyncSkew;
    UBYTE HorEnableSkew;
    UWORD VerTotal;
    UWORD VerBlankSize;
    UWORD VerSyncStart;
    UWORD VerSyncSize;
    UBYTE clock;
    UBYTE clock_div;
    ULONG PixelClock;
};

/* one screen size, its ModeInfo per depth class; 80 bytes on OS4 */
struct Resolution {
    struct Node Node;   /* ln_Name points at P96ID */
    char P96ID[6];      /* "RTG-n:" */
    char Name[22];
    ULONG DisplayID;
    UWORD Width;
    UWORD Height;
    UWORD Flags;
    struct ModeInfo *Modes[MAXMODES];
    struct BoardInfo *BoardInfo;
    ULONG Reserved;
};
#define P96F_FAMILY 0x0001

struct RenderInfoChip {
    APTR Memory;
    UWORD BytesPerRow;
    WORD pad;
    RGBFTYPE RGBFormat;
};

struct ChipTemplate {
    APTR Memory;
    WORD BytesPerRow;
    UBYTE XOffset;
    UBYTE DrawMode;
    ULONG FgPen;
    ULONG BgPen;
};

struct ChipPattern {
    APTR Memory;
    UWORD XOffset;
    UWORD YOffset;
    ULONG FgPen;
    ULONG BgPen;
    UBYTE Size; /* 1 << Size rows of 16 pixels */
    UBYTE DrawMode;
};

struct ChipLine {
    WORD X, Y;
    UWORD Length;
    WORD dX, dY;
    WORD sDelta, lDelta, twoSDminusLD;
    UWORD LinePtrn;
    UWORD PatternShift;
    ULONG FgPen, BgPen;
    UWORD Horizontal;
    UBYTE DrawMode;
    BYTE pad;
    UWORD Xorigin, Yorigin;
};

struct ColorIndexMapping {
    ULONG ColorMask;
    ULONG Colors[256];
};

/* function table: 68 entries from offset 274 (index -> BoardInfo + 274 + 4 * index) */
enum {
    BIF_AllocCardMem = 0, BIF_FreeCardMem, BIF_SetSwitch, BIF_SetColorArray, BIF_SetDAC, BIF_SetGC,
    BIF_SetPanning, BIF_CalculateBytesPerRow, BIF_CalculateMemory, BIF_GetCompatibleFormats,
    BIF_SetDisplay, BIF_ResolvePixelClock, BIF_GetPixelClock, BIF_SetClock, BIF_SetMemoryMode,
    BIF_SetWriteMask, BIF_SetClearMask, BIF_SetReadPlane, BIF_WaitVerticalSync, BIF_SetInterrupt,
    BIF_WaitBlitter,
    /* 21..24: planar scrolling (not for us) */
    BIF_BlitPlanar2Chunky = 25, BIF_BlitPlanar2ChunkyFB, BIF_FillRect, BIF_FillRectFB, BIF_InvertRect,
    BIF_InvertRectFB, BIF_BlitRect, BIF_BlitRectFB, BIF_BlitTemplate, BIF_BlitTemplateFB,
    BIF_BlitPattern, BIF_BlitPatternFB, BIF_DrawLine, BIF_DrawLineFB, BIF_BlitRectNoMaskComplete,
    BIF_BlitRectNoMaskCompleteFB, BIF_BlitPlanar2Direct, BIF_BlitPlanar2DirectFB,
    /* 43..52: no graphics.library defaults, meaning unknown on OS4 */
    BIF_GetVSyncState = 53, BIF_GetCurrentY, BIF_SetDPMSLevel, BIF_ResetChip, BIF_GetFeatureAttrs,
    BIF_AllocBitMap, BIF_FreeBitMap, BIF_GetBitMapAttr, /* 58..60: left to graphics.library */
    BIF_SetSprite, BIF_SetSpritePosition, BIF_SetSpriteImage, BIF_SetSpriteColor,
    BIF_CreateFeature = 65, BIF_SetFeatureAttrs, BIF_DeleteFeature, /* 65..67: features (pip.c) */
    BIF_NumFunctions = 68
};

struct BoardInfo {
    APTR RegisterBase;               /*   0 */
    APTR MemoryBase;                 /*   4 */
    APTR MemoryIOBase;               /*   8 */
    ULONG MemorySize;                /*  12 */
    STRPTR BoardName;                /*  16 */
    char VBIName[32];                /*  20 */
    APTR CardBase;                   /*  52 */
    APTR ChipBase;                   /*  56 */
    APTR ExecBase;                   /*  60 */
    APTR UtilBase;                   /*  64 */
    struct Interrupt HardInterrupt;  /*  68 */
    struct Interrupt SoftInterrupt;  /*  90 */
    struct SignalSemaphore BoardLock; /* 112 */
    struct MinList ResolutionsList;  /* 158 */
    ULONG BoardType;                 /* 170 */
    ULONG PaletteChipType;           /* 174 */
    ULONG GraphicsControllerType;    /* 178 */
    UWORD MoniSwitch;                /* 182 */
    UWORD BitsPerCannon;             /* 184 */
    ULONG Flags;                     /* 186 */
    UWORD SoftSpriteFlags;           /* 190 */
    UWORD ChipFlags;                 /* 192 */
    ULONG CardFlags;                 /* 194 */
    UWORD BoardNum;                  /* 198 */
    UWORD RGBFormats;                /* 200 */
    UWORD MaxHorValue[MAXMODES];     /* 202 */
    UWORD MaxVerValue[MAXMODES];     /* 212 */
    UWORD MaxHorResolution[MAXMODES]; /* 222 */
    UWORD MaxVerResolution[MAXMODES]; /* 232 */
    ULONG MaxMemorySize;             /* 242 */
    ULONG MaxChunkSize;              /* 246 */
    ULONG MemoryClock;               /* 250 */
    ULONG PixelClockCount[MAXMODES]; /* 254 */
    APTR Functions[BIF_NumFunctions]; /* 274 */
    struct MinList SpecialFeatures;  /* 546 */
    struct ModeInfo *ModeInfo;       /* 558 */
    ULONG RGBFormat;                 /* 562 */
    WORD XOffset;                    /* 566 */
    WORD YOffset;                    /* 568 */
    UBYTE Depth;                     /* 570 */
    UBYTE ClearMask;                 /* 571 */
    WORD Border;                     /* 572 */
    ULONG Mask;                      /* 574 */
    UBYTE CLUT[3 * 256];             /* 578 */
    APTR ViewPort;                   /* 1346 */
    APTR VisibleBitMap;              /* 1350 */
    APTR BitMapExtra;                /* 1354 */
    struct MinList BitMapList;       /* 1358 */
    struct MinList MemList;          /* 1370 */
    WORD MouseX;                     /* 1382 */
    WORD MouseY;                     /* 1384 */
    UBYTE MouseWidth, MouseHeight;   /* 1386 */
    UBYTE MouseXOffset, MouseYOffset; /* 1388 */
    APTR MouseImage;                 /* 1390 */
    APTR MousePens;                  /* 1394 */
    WORD MouseRect[4];               /* 1398 */
    APTR MouseChunky;                /* 1406 */
    APTR MouseRendered;              /* 1410 */
    APTR MouseSaveBuffer;            /* 1414 */
};

#pragma pack()

/* private fields of OS4's PCIGraphics.card BoardInfo (found by disassembly, stable in 53.x) */
#define BI_MEMORYSPACEBASE 1546 /* APTR, mirrors MemoryBase (as RadeonRX.chip does) */
#define BI_MEMORYSPACESIZE 1550 /* ULONG */
#define BI_PCIVENDOR 1566       /* UWORD, read by GetBoardDataTagList(GBD_PCIVendorID) */
#define BI_PCIDEVICE 1568       /* UWORD */
#define BI_PCIDEVICEPTR 1630    /* struct PCIDevice *, read by PCIGraphics.card's InitBoard */

#define BI_AT(bi, off, type) (*(type *)((UBYTE *)(bi) + (off)))

/* Flags (bit numbers as OS4 uses them) */
#define BIF_HARDWARESPRITE (1UL << 0)
#define BIF_VBLANKINTERRUPT (1UL << 4)
#define BIF_INDISPLAYCHAIN (1UL << 20)
#define BIF_NOMASKBLITS (1UL << 22)
#define BIF_NOC2PBLITS (1UL << 23)
#define BIF_GRANTDIRECTACCESS (1UL << 26)
#define BIF_VIDEOWINDOW (1UL << 14) /* 1.30: the board has an overlay (pip.c) */
#define BIF_BLITTER (1UL << 15)
#define BIF_SYSTEM2SCREENBLITS (1UL << 25)

#define BT_VIVIDUS 0x67 /* cosmetic: rtg.library does not act on BoardType */

#define DPMS_ON 0
#define DPMS_OFF 3

#ifndef JAM1
#define JAM1 0
#define JAM2 1
#define COMPLEMENT 2
#define INVERSVID 4
#endif

_Static_assert(offsetof(struct BoardInfo, BoardName) == 16, "BoardName");
_Static_assert(offsetof(struct BoardInfo, HardInterrupt) == 68, "HardInterrupt");
_Static_assert(offsetof(struct BoardInfo, SoftInterrupt) == 90, "SoftInterrupt");
_Static_assert(offsetof(struct BoardInfo, ResolutionsList) == 158, "ResolutionsList");
_Static_assert(offsetof(struct BoardInfo, Flags) == 186, "Flags");
_Static_assert(offsetof(struct BoardInfo, RGBFormats) == 200, "RGBFormats");
_Static_assert(offsetof(struct BoardInfo, PixelClockCount) == 254, "PixelClockCount");
_Static_assert(offsetof(struct BoardInfo, Functions) == 274, "Functions");
_Static_assert(offsetof(struct BoardInfo, Functions[BIF_BlitPlanar2Direct]) == 438, "BlitPlanar2Direct");
_Static_assert(offsetof(struct BoardInfo, SpecialFeatures) == 546, "SpecialFeatures");
_Static_assert(offsetof(struct BoardInfo, ModeInfo) == 558, "ModeInfo");
_Static_assert(offsetof(struct BoardInfo, XOffset) == 566, "XOffset");
_Static_assert(offsetof(struct BoardInfo, Mask) == 574, "Mask");
_Static_assert(offsetof(struct BoardInfo, CLUT) == 578, "CLUT");
_Static_assert(offsetof(struct BoardInfo, MouseX) == 1382, "MouseX");
_Static_assert(offsetof(struct BoardInfo, MouseSaveBuffer) == 1414, "MouseSaveBuffer");
_Static_assert(sizeof(struct Resolution) == 80, "Resolution");
_Static_assert(offsetof(struct Resolution, DisplayID) == 42, "DisplayID");
_Static_assert(offsetof(struct Resolution, Modes) == 52, "Modes");
_Static_assert(offsetof(struct ModeInfo, PixelClock) == 44, "ModeInfo.PixelClock");

#endif
