/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * vgc.h -- vividus.chip internals.
 *
 * vividus.chip: AmigaOS 4 display driver (Picasso96 board driver) for QEMU's virtio-gpu.
 * The screen lives in board memory: the memory QEMU shares with the guest (blob=true,hostmem=:
 * a host-visible blob buffer, init.c), else system RAM; the host reads the visible screen bitmap
 * straight from there (a virgl resource whose backing is that memory), so no CPU pass
 * converts pixels: screens are A8R8G8B8 (32-bit), R5G6B5PC (16-bit) or CLUT (8-bit: since 1.31
 * drawn by the host GPU from the screen's bytes and palette, clut.c; where that cannot be used,
 * converted by the CPU into a 32-bit shadow). The device belongs to vividus.library (a
 * Kickstart module too); this driver is one of its clients.
 */
#ifndef VGC_H
#define VGC_H

#include <exec/exec.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <devices/timer.h>
#include <expansion/pci.h>
#include <graphics/gfx.h>
#include <interfaces/exec.h>
#include <interfaces/expansion.h>
#include <interfaces/timer.h>
#include <interfaces/vividus.h>
#include <libraries/vividus.h>
#include "vgcboard.h"

#define VGC_NAME "vividus.chip"
#define VGC_BOARDNAME "Vividus"
#define VGC_VERSION 1
#define VGC_REVISION 41
#define VGC_DATE "01.01.2027"
#define VGC_STR_(x) #x
#define VGC_STR(x) VGC_STR_(x)
/* "1.41 (01.01.2027)": both $VER strings, lib.c's and the board resident's (board.c) */
#define VGC_VERSTRING VGC_STR(VGC_VERSION) "." VGC_STR(VGC_REVISION) " (" VGC_DATE ")"

/* virgl formats and binds (virgl_hw.h) */
#define VIRGL_FORMAT_B8G8R8X8_UNORM 2
#define VIRGL_FORMAT_X8R8G8B8_UNORM 4
#define VIRGL_FORMAT_B5G6R5_UNORM 7
#define VIRGL_FORMAT_R8_UNORM 64
#define VIRGL_BIND_RENDER_TARGET (1 << 1)
#define VIRGL_BIND_SAMPLER_VIEW (1 << 3)
#define VIRGL_BIND_SCANOUT (1 << 18)
#define VIRGL_BIND_SHADER_BUFFER (1 << 14)
#define VIRGL_RESOURCE_FLAG_MAP_PERSISTENT (1 << 1)
#define VIRGL_RESOURCE_FLAG_MAP_COHERENT (1 << 2)
#define PIPE_TEXTURE_2D 2

/* board memory in RAM (no shared host memory): 1.40: 128 MB, 64 up to 1.39 and where the machine has little
   RAM. A composited Workbench keeps three bitmaps of the screen's size in it (the screen, the compositor's
   back buffer, the backdrop), and a full-screen program's screen is the fourth: at 2560x1440 in 32 bits
   14 MB each, which with the windows' bitmaps did not fit into 64 (AmigaOS then puts the program's screen
   into other memory, which this board can't show: a blank display). */
#define BOARD_MEM_SIZE (128 * 1024 * 1024)
#define BOARD_MEM_SMALL (64 * 1024 * 1024)
#define BOARD_RAM_MIN (700 * 1024 * 1024)
#define BOARD_SHARED_MAX (256 * 1024 * 1024) /* board memory in the host-visible region: at most */
/* OS4 holds about 120 AllocCardMem blocks during Workbench start. 1.23: 4096 (was 512): a Windows
   tester's 16-bit 1920x1200 Workbench used all 512 after a switch from 32 bits (then new bitmaps
   go to RAM: slower, and without the board's blends) */
#define MAX_ALLOCS 4096
#define MAX_WAITERS 32 /* 1.17: was 8 (a ninth WaitVerticalSync returned at once); more wait on a timer */
#define MAX_COMPOSERS 4
#define VGC_OFFGRACE (500 * 1000) /* us: the display off this long loses its picture (flush.c) */

struct Alloc {
    uint32 off, size; /* sorted by off; size 0 = unused slot at the end */
};

#define VGC_DONESIGS 8 /* 1.41: signals for "the update was shown", used in turn after a timeout */
#define VGC_BOXES 4 /* 1.39: rectangles one screen update sends at most (flush.c, addBox) */

struct VGC {
    struct ExecIFace *IExec;
    struct Library *vgpuBase;
    struct VividusIFace *IVGPU;
    struct VGPUSession *session;
    uint32 ctx;
    struct BoardInfo *bi;
    struct PCIDevice *pci;

    /* board memory and its allocator */
    uint8 *mem;
    uint32 memSize;
    uint32 memBlob; /* board memory is this mapped host buffer (0: locked RAM); blob_board_design.md */
    uint32 allocSize; /* AllocCardMem's limit: memSize less gpu.c's scratch area */

    /* GPU 2D (gpu.c) */
    int gpuOn;
    APTR gpuLock;
    uint32 *gpuCmd;
    uint64 gpuFence;                /* the last fence submitted */
    uint32 gpuSubmitted, gpuWaited; /* submits so far, and up to which one waited for */
    uint32 scratchOff, scratchSize;
    uint32 gpuMin;                  /* bytes per copy from which the GPU does it */
    uint32 gpuCopies, gpuFills, gpuComps, cpuComps; /* cpuComps: 1.13, composite.c's CPU blends */
    int compOn;                  /* slot 50 on the GPU (composite.c) */
    int comp16On;                /* 1.26: and on 16-bit screens (its own self-test) */
    int h2dOn;                   /* host 2D through Celeritas (host2d.c) */
    uint32 h2dOps, h2dRefused;
    int shareHost2D;             /* 1.19, library 1.21: share->host2D and its counters exist */
    int shareRefresh;            /* 1.20, library 1.22: share->refreshUs exists */
    int shareClut;               /* 1.31, library 1.25: share->clutGpu exists */
    int shareClutCpu;            /* 1.34, library 1.26: share->clutCpu exists (ENV:Vividus/GpuClut) */
    int sharePresSerial;         /* 1.36, library 1.28: share->presentingSerial exists */
    int shareUpdating;           /* 1.40, library 1.34: share->updating exists */
    int shareEarly;              /* 1.41, library 1.35: a present straight into the screen hands its rectangles over before it ends */
    uint32 presSerialSeen, presStuckTold; /* 1.36: the serial while presenting stays set, and since when */
    uint64 presSerialSince;
    uint32 boardWhy, gpuWhy, compWhy; /* 1.12: why board memory is in RAM, GPU 2D / compositing off (VGPU_WHY_*) */
    int shareInfo;               /* library 1.16: share->chip exists (vgc_ShareInfo) */
    uint32 compMin;              /* bytes per composite from which the GPU does it */
    int sharePresents;              /* library 1.12+: it presents GL frames without waiting (share) */
    uint32 presentSerialSeen;       /* the share's presentSerial last waited for */
    uint64 presentSeen;             /* when a GL present last locked a bitmap (vgc_UsNow) */
    APTR allocLock;
    struct Alloc allocs[MAX_ALLOCS];
    uint32 numAllocs;

    /* the host's display */
    uint32 hostW, hostH;
    uint32 edidMilliHz;          /* 1.21: the refresh in the EDID's preferred timing (mHz; 0: none) */
    uint32 hostMilliHz;          /* 1.21: the host screen's refresh (mHz; 0: not known): the board's tick */

    /* what graphics.library asked for (SetGC/SetPanning/SetDisplay/SetColorArray) */
    APTR stateLock;
    uint32 modeW, modeH, modeDepth;
    uint32 refreshUs;
    uint8 *panMem;           /* screen bitmap shown */
    uint32 panWidth;         /* its width in pixels */
    int32 panX, panY;
    uint32 panFormat;        /* RGBFB_* */
    APTR panBitMap;          /* bi->VisibleBitMap at SetPanning: the shown screen's bitmap (compose.c) */
    int displayOn, dpmsOff;
    uint64 offSinceUs;       /* flush task: when it first saw the display off (0: on) */
    uint32 palette[256];     /* CLUT: 32-bit B,G,R,X per entry */
    uint32 paletteSerial;

    /* the scanout as the flush task built it */
    uint32 scanRes;          /* resource handle, 0 none */
    uint8 *scanMem;          /* its backing: the visible origin of the screen bitmap, or the shadow */
    uint32 scanW, scanH, scanFormat, scanBpr;
    uint8 *scanSrc;          /* the screen bitmap origin the scanout shows */
    uint8 *shadow;           /* CLUT: 32-bit copy of the visible screen */
    uint32 shadowSize;

    /* flush task, vblank */
    struct Task *flushTask;
    uint32 flushSig;
    volatile int flushRunning;
    volatile uint32 vblankPhase;
    volatile uint32 vblankCount;
    struct Task *vblankTask;     /* 1.36: makes vblanks while the flush task waits for the host */
    /* 1.37: the screens (bitmap, size, format) the GPU checks last ran for: each newly seen one
       is checked; flips between two or three bitmaps, panning and drags are not */
    uint32 canarySeen[3][4], canaryNext, canaryTries;
    uint32 clutSeen[3][3], clutNext, clutTries;
    int no32;                    /* 1.37: the host cannot show 32-bit screens (no X8R8G8B8 texture) */
    volatile uint32 vblankRescues; /* 1.36: vblanks it made */
    /* 1.38: the compose hook wakes the flush task only when it waits for a compose's end, or when
       its tick looks overdue (many composes since the last one), not on every compose */
    volatile int waitCompose;
    volatile uint64 tickOverdueUs; /* 1.38: when the pending tick counts as overdue (the compose hook's wake) */
    uint32 clutPalDrawn[2];      /* 1.38: the palette texture each object set's screen was last drawn whole with */
    int clutScissor;             /* 1.38: the self-test showed an 8-bit update's box can be drawn alone */
    /* 1.38: vgc_UsNow from the CPU's time base (as vividus.library 1.17-1.19): 0 not set up,
       1 set up (checked against GetUpTime once a second later), 2 checked, -1 GetUpTime */
    int tbState;
    uint64 tbSpeed, tbUp0, tbTb0;
    volatile uint32 composesSinceTick;
    uint64 lastVblankUs;
    int irqEnabled;
    struct Task *waiters[MAX_WAITERS];
    uint32 waiterSig[MAX_WAITERS];
    struct TimerIFace *ITimer;
    uint32 flushes, flushErrors;

    /* what changed (see flush.c) */
    volatile uint32 drawSerial; /* bumped by WaitBlitter (CPU drawing ahead) and state changes */
    uint32 drawSeen;            /* flush task: the serial at the last full present */
    uint32 fullPending;         /* flush task: full presents still to do */
    uint32 lastFull;            /* flush task: tick of the last full present */
    WORD mouseRect[4];          /* flush task: the pointer's rectangle at the last tick */
    APTR mouseImage;
    WORD mouseDirty[4];         /* flush task: area the pointer covered lately */
    uint32 mousePending;
    uint32 ptrRepaint;          /* flush task: ticks the pointer's square is shown again after a full present */
    struct VGPUDisplayShare *share; /* vividus.library 1.6 */
    int shareDirty;             /* library 1.7: share->dirty (GL presents' rectangles) exists */
    int asyncFlush;             /* library 1.13: FlushResourceAsync, one update in flight */
    uint32 flushBusy;           /* updates put off because the previous one was in flight */
    uint32 flushDoneSig;        /* flush task: the library signals an async update shown */
    uint32 flushSigs[VGC_DONESIGS]; /* 1.41: used in turn as flushDoneSig after an update not answered in time */
    uint32 flushSigAt;
    int flushInFlight;          /* an async update not yet shown */
    uint64 flushSentUs;         /* when it was sent */
    WORD pending[VGC_BOXES][4]; /* flush task: 1.39: rectangles to show with the next update (addBox) */
    int nPending;               /* how many of them are set */
    uint32 boxesSent;           /* 1.39: rectangles sent by updates (flushes: the updates) */
    uint64 holdUntil;           /* flush task: no update before this (us): the flush task's own time for the last one, again */
    uint64 paceFree;            /* flush task: 1.41: the host's time for the updates so far, twice, ends here (paceOpen) */
    /* 1.15: ticks made by another wake because timer.device answered late; for VGC_FLUSHSTATS the
       gaps between screen updates */
    uint32 earlyTicks;
    uint64 lastUpdateUs;
    uint32 gaps30, gapMax;
    uint32 composeSkips, afterCompose, holdSkips, presentSkips; /* VGC_FLUSHSTATS: why a tick sent nothing */
    uint32 composeBusySkips;                                     /* VGC_FLUSHSTATS: compose.task interrupted (1.16) */
    int composeHooks;           /* wrap the compositor's hooks (compose.c) */
    struct Task *volatile composing; /* a task inside a wrapped compose hook (NULL: none): their WaitBlitter calls do not count */
    struct Task *volatile composers[MAX_COMPOSERS]; /* 1.17: every task inside one (two composed at once) */
    int sharePresenters;        /* library 1.20: share->presenters lists every presenting task */
    WORD composeDirty[4];       /* what the compositor wrote since the flush task last looked (scanout coordinates) */
    WORD composeAgain[4];       /* flush task: the last compositor area, shown once more */
    WORD composeNext[4];        /* 1.41: what was composed since that was taken (looks less than a tick apart) */
    uint64 composeAgainUs, fullSentUs, mouseSentUs, ptrSentUs, mouseSinceUs; /* 1.41: since when the second showing is due (secondDue) */
    int mouseTwice;             /* 1.41: the pointer's last change was shown once */
    WORD drawDirty[4];          /* what the 2D functions changed on the visible screen (blitter regime) */
    struct Task *volatile composeTask; /* compose.task (its WaitBlitter calls do not count while hooks are wrapped) */
    /* 1.31: 8-bit screens converted on the host GPU (clut.c) */
    int clutOn;                 /* its self-test passed */
    int clutCpu;                /* 1.34: ENV:Vividus/GpuClut is 0: the CPU converts them anyway (flush task) */
    int scanRebuild;            /* 1.34: the shown 8-bit screen goes the other way: a new scanout */
    uint32 clutWhy;             /* why not (VGPU_WHY_*) */
    uint32 clutCtx;             /* its own virgl context */
    uint32 clutPal[3], clutVb;  /* the palette textures (256x1, used in turn: 1.33), the vertex buffer */
    uint32 *clutPalBuf;         /* the palette textures' backing, 256 entries each */
    uint32 clutPalCur;          /* the palette texture the draws use */
    uint32 clutVbW, clutVbH, clutVbFlip; /* 1.33: what the vertex buffer holds (clutVbW 0: nothing) */
    uint32 *clutCmd;            /* its command stream (flush task, and the self-test before it) */
    uint32 clutFlip;            /* the host's rows came out upside down in the self-test */
    uint32 clutIdx;             /* the shown screen's index texture (0: none, the CPU converts) */
    uint32 clutSet;             /* the object set the shown screen uses */
    uint32 clutPalSeen;         /* paletteSerial as last uploaded */
    int clutPalValid;           /* the palette texture holds the screen's palette */
    uint32 paletteSeen;         /* flush task: paletteSerial at the last look */
    int palettePending;         /* flush task: a palette change still to show (GPU conversion) */
    volatile uint32 composeWrapped;    /* the shown screen's compose hook is wrapped */
    APTR composePan;            /* flush task: panMem when it last asked for a compose scan */
    volatile uint32 composePlain;      /* 1.41: the compose scan has seen that the shown screen is not composited
                                          (compose.task does not draw into it); 0: it is, or not known yet */
};

extern struct VGC *g_vgc;

/* init.c */
BOOL vgc_InitBoard(struct BoardInfo *bi);

/* display.c */
void vgc_SetFunctions(struct BoardInfo *bi);
void vgc_Signal(void);
uint32 vgc_Bpp(uint32 format);

/* flush.c */
BOOL vgc_StartFlushTask(void);
void vgc_WaitVblank(void);
uint64 vgc_UsNow(void);

/* blit.c */
void vgc_SetBlitFunctions(struct BoardInfo *bi);
APTR vgc_AllocCardMem(struct BoardInfo *bi, ULONG size, BOOL force, BOOL nocache);
BOOL vgc_FreeCardMem(struct BoardInfo *bi, APTR mem);

/* small helpers (no C library) */
void *memcpy(void *d, const void *s, unsigned long n);
void *memset(void *d, int c, unsigned long n);
void *memmove(void *d, const void *s, unsigned long n);

/* exec's main interface from SysBase at address 4 (hidden from GCC's bounds check) */
static inline struct ExecIFace *vgc_MainIExec(void) {
    struct ExecBase **p;
    __asm__("li %0,4" : "=r"(p));
    return (struct ExecIFace *)(*p)->MainInterface;
}

/* call counters for measurements (built with -DVGC_TIMING) */
#ifdef VGC_TIMING
extern uint32 g_calls[24];
#define VGC_COUNT(i) (g_calls[i]++)
#else
#define VGC_COUNT(i) ((void)0)
#endif

/* -DVGC_OPSTATS (host 2D plan, phase 0): every 2D function's calls by size and their time */
/* the time base's low word (1.37: also for the board-memory read check, init.c) */
static inline uint32 vgc_Tb(void) {
    uint32 t;
    __asm__ volatile("mftb %0" : "=r"(t));
    return t;
}
#ifdef VGC_OPSTATS
enum { OPS_FILL, OPS_INVERT, OPS_BLIT, OPS_BLITNM, OPS_TEMPLATE, OPS_PATTERN, OPS_LINE, OPS_P2C, OPS_P2D, OPS_COMP,
       OPS_KINDS };
void vgc_OpStat(int kind, uint32 bytes, uint32 tb0);
void vgc_OpStatsTick(void);
#endif

void vgc_ComposeScan(struct VGC *v);
int vgc_IsCompositor(struct VGC *v, struct Task *me);
int vgc_PresenterKind(struct VGC *v, struct Task *me);
void vgc_Damage(const void *mem, uint32 bpr, int32 x, int32 y, uint32 w, uint32 h, uint32 bpp);
void vgc_ComposeScanLater(struct VGC *v);
int vgc_ComposeScanFailed(void);
#define GPU_CMD_WORDS 1024
void vgc_GpuInit(struct VGC *v);
/* clut.c (1.31): 8-bit screens converted on the host GPU */
void vgc_ClutInit(struct VGC *v);
BOOL vgc_ClutScanout(struct VGC *v, uint8 *src, uint8 *base, uint32 w, uint32 h, uint32 bpr, uint32 *scan, uint32 *idx,
                     uint32 *set);
void vgc_ClutForget(struct VGC *v, uint32 idx, uint32 set);
int32 vgc_ClutUpdate(struct VGC *v, const struct VGPUBox *box);
/* host2d.c: 2D by the host CPU through Celeritas's accelerator device; FALSE: not done */
void vgc_H2DInit(struct VGC *v);
BOOL vgc_H2DFill(uint8 *p, uint32 bpr, uint32 w, uint32 h, uint32 bpp, uint32 color);
BOOL vgc_H2DInvert(uint8 *p, uint32 bpr, uint32 w, uint32 h, uint32 bpp);
BOOL vgc_H2DCopy(const uint8 *s, uint32 sb, uint8 *d, uint32 db, uint32 w, uint32 h, uint32 bpp, uint32 op,
                 uint32 flags);
BOOL vgc_H2DTemplate(uint8 *p, uint32 bpr, const uint8 *t, int32 tbpr, uint32 xo, uint32 dm, uint32 fg, uint32 bg,
                     uint32 w, uint32 h, uint32 bpp);
BOOL vgc_H2DPattern(uint8 *p, uint32 bpr, const uint16 *pat, uint32 rows, uint32 xo, uint32 yo, uint32 dm, uint32 fg,
                    uint32 bg, uint32 w, uint32 h, uint32 bpp);
struct ChipLine;
BOOL vgc_H2DLine(uint8 *base, uint32 bpr, const struct ChipLine *l, uint32 bpp, int32 *box);
BOOL vgc_H2DComposite(uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp, uint32 w,
                      uint32 h, uint32 mode, uint32 a8);
void vgc_ShareInfo(struct VGC *v);
void vgc_GpuWait(struct VGC *v);
int vgc_GpuCanary(struct VGC *v);
void vgc_GpuWaitBoard(struct VGC *v);
BOOL vgc_GpuCopy(struct VGC *v, const uint8 *src, uint32 sp, uint8 *dst, uint32 dp, uint32 wb, uint32 h, uint32 op);
BOOL vgc_GpuFill(struct VGC *v, uint8 *dst, uint32 dp, uint32 wb, uint32 h, uint32 bpp, uint32 color, uint32 op);
BOOL vgc_GpuComposite16(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp,
                        uint32 w, uint32 h, uint32 mode, uint32 a8);
uint16 vgc_Comp16Ref(uint16 s, uint16 d, uint32 ea);
BOOL vgc_GpuComposite(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp,
                      uint32 w, uint32 h, uint32 mode, uint32 a8);
/* composite.c */
struct TagItem;
ULONG vgc_Composite(ULONG op, ULONG srcBm, ULONG dstBm, ULONG srec, ULONG drec, ULONG smrec, ULONG dmrec,
                    const struct TagItem *tags);
void vgc_ComposeReset(void);
void vgc_Unite(WORD *a, const WORD *b); /* flush.c: a grows to hold b (empty: [2] < [0]) */
void vgc_TakeComposed(struct VGC *v, WORD out[2][4], int due);

#endif
