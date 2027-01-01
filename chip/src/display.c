/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * display.c -- the BoardInfo functions for display state: mode (SetGC), the screen bitmap
 * shown (SetPanning), display on/off, palette, pixel clocks, vblank and DPMS. They only
 * record what graphics.library asks for; the flush task (flush.c) does the device work.
 */
#include "vgc.h"
#include <proto/exec.h>

extern struct ExecIFace *g_IExec;

uint32 vgc_Bpp(uint32 format) {
    switch (format) {
    case RGBFB_CLUT:
        return 1;
    case RGBFB_R8G8B8:
    case RGBFB_B8G8R8:
        return 3;
    case RGBFB_A8R8G8B8:
    case RGBFB_A8B8G8R8:
    case RGBFB_R8G8B8A8:
    case RGBFB_B8G8R8A8:
        return 4;
    default:
        return 2;
    }
}

void vgc_Signal(void) {
    struct VGC *v = g_vgc;
    if (v) {
        v->drawSerial++;
    }
    if (v && v->flushTask && v->flushSig) {
        v->IExec->Signal(v->flushTask, v->flushSig);
    }
}

#ifdef VGC_DISPDEBUG
static void dlog(const char *what, ULONG a, ULONG b, ULONG c) {
    struct Task *t = g_IExec->FindTask(NULL);
    g_IExec->DebugPrintF("[vgcdisp] %s %08lx %08lx %08lx by %s\n", what, a, b, c, t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "?");
}
#define DLOG(w, a, b, c) dlog(w, (ULONG)(a), (ULONG)(b), (ULONG)(c))
#else
#define DLOG(w, a, b, c)
#endif

static void lockState(void) { g_IExec->MutexObtain(g_vgc->stateLock); }
static void unlockState(void) { g_IExec->MutexRelease(g_vgc->stateLock); }

static BOOL SetSwitch(struct BoardInfo *bi, BOOL enabled) {
    /* for VGA pass-through cards; OS4 calls it with FALSE once at boot and never with TRUE:
       output does not depend on it */
    (void)bi;
    (void)enabled;
    DLOG("SetSwitch", enabled, 0, 0);
    return TRUE;
}

static void SetColorArray(struct BoardInfo *bi, UWORD start, UWORD count) {
    struct VGC *v = g_vgc;
    lockState();
    for (uint32 i = start; i < (uint32)start + count && i < 256; i++) {
        const uint8 *c = bi->CLUT + 3 * i;
        v->palette[i] = ((uint32)c[2] << 24) | ((uint32)c[1] << 16) | ((uint32)c[0] << 8) | 0xFF; /* B,G,R,X */
    }
    v->paletteSerial++;
    unlockState();
    /* 1.31: no vgc_Signal: graphics.library calls this once per colour (LoadRGB32: 256 times),
       and each Signal switched to the flush task; it sees the serial at its next tick */
}

static void SetDAC(struct BoardInfo *bi, RGBFTYPE format) {
    DLOG("SetDAC", format, 0, 0);
    (void)bi;
    (void)format;
}

static void SetGC(struct BoardInfo *bi, struct ModeInfo *mi, BOOL border) {
    (void)border;
    if (mi == NULL) {
        return;
    }
    struct VGC *v = g_vgc;
    DLOG("SetGC", mi, mi->Width, mi->Depth);
    bi->ModeInfo = mi;
    bi->Depth = mi->Depth;
    bi->RGBFormat = mi->Depth <= 8 ? RGBFB_CLUT : mi->Depth <= 16 ? RGBFB_R5G6B5PC : RGBFB_A8R8G8B8;
    lockState();
    v->modeW = mi->Width;
    v->modeH = mi->Height;
    v->modeDepth = mi->Depth;
    uint32 total = (uint32)mi->HorTotal * mi->VerTotal;
    /* 1.21: the host screen's rate when known (the board's tick: its updates to the host and the
       vblank), else the mode's, to the microsecond (59.94 Hz was 59, the tick 0.9% slow), 30-240 Hz */
    uint32 us = v->hostMilliHz ? (uint32)(1000000000ULL / v->hostMilliHz)
                : total && mi->PixelClock ? (uint32)((uint64)total * 1000000 / mi->PixelClock) : 16667;
    us = us < 4167 ? 4167 : us > 33333 ? 33333 : us;
    v->refreshUs = us;
    if (v->shareRefresh) {
        v->share->refreshUs = v->refreshUs; /* 1.20: for the library's composes of GL windows */
    }
    unlockState();
    vgc_Signal();
}

static void SetPanning(struct BoardInfo *bi, APTR mem, UWORD width, WORD xOff, WORD yOff, RGBFTYPE format) {
    struct VGC *v = g_vgc;
    DLOG("SetPanning", mem, width, ((ULONG)(UWORD)xOff << 16) | (UWORD)yOff);
    bi->XOffset = xOff;
    bi->YOffset = yOff;
    lockState();
    if (mem != v->panMem || bi->VisibleBitMap != v->panBitMap) {
        v->composePlain = 0; /* 1.41: not known until the compose scan has looked */
    }
    v->panMem = mem;
    v->panWidth = width;
    v->panX = xOff;
    v->panY = yOff;
    v->panFormat = format; /* the screen bitmap's real format */
    v->panBitMap = bi->VisibleBitMap;
    if (mem != v->composePan) {
        v->composeWrapped = 0; /* another screen shown: until the compose scan has looked (compose.c) */
    }
    unlockState();
    vgc_Signal();
}

static UWORD CalculateBytesPerRow(struct BoardInfo *bi, UWORD width, RGBFTYPE format) {
    (void)bi;
    return (UWORD)(width * vgc_Bpp(format));
}

static APTR CalculateMemory(struct BoardInfo *bi, ULONG mem, RGBFTYPE format) {
    (void)bi;
    (void)format;
    return (APTR)mem;
}

static ULONG GetCompatibleFormats(struct BoardInfo *bi, RGBFTYPE format) {
    (void)format;
    return (RGBFF_CLUT | RGBFF_R5G6B5PC | RGBFF_A8R8G8B8) & bi->RGBFormats; /* 1.37: no 32-bit on some hosts */
}

static BOOL SetDisplay(struct BoardInfo *bi, BOOL enabled) {
    (void)bi;
    struct VGC *v = g_vgc;
    DLOG("SetDisplay", enabled, 0, 0);
    lockState();
    v->displayOn = enabled;
    unlockState();
    if (enabled && !v->flushRunning) {
        vgc_StartFlushTask();
    }
    vgc_Signal();
    return TRUE;
}

/* no clocks: any rate is fine; index 0 means "unsupported" to graphics.library */
static ULONG ResolvePixelClock(struct BoardInfo *bi, struct ModeInfo *mi, ULONG pixelClock, RGBFTYPE format) {
    (void)bi;
    (void)format;
    if (mi) {
        mi->PixelClock = pixelClock;
        mi->clock = 1;
        mi->clock_div = 1;
    }
    return 1;
}

static ULONG GetPixelClock(struct BoardInfo *bi, struct ModeInfo *mi, ULONG index, RGBFTYPE format) {
    (void)bi;
    (void)index;
    (void)format;
    return mi ? mi->PixelClock : 0;
}

static void WaitVerticalSync(struct BoardInfo *bi, BOOL beam) {
    (void)bi;
    (void)beam;
    vgc_WaitVblank();
}

static BOOL SetInterrupt(struct BoardInfo *bi, BOOL enable) {
    (void)bi;
    BOOL old = g_vgc->irqEnabled;
    g_vgc->irqEnabled = enable;
    return old;
}

/* TRUE while the display is in its vertical blank: 1.22, the last twenty-fifth of the frame (at
   least 100 us) before the next tick. The tick (vblank(): the vblank interrupt, WaitTOF's wake-up)
   is the top of the frame, the end of the blank. graphics.library's WaitTOF returns at once while
   this is TRUE, else it waits for the tick. So a program woken by a tick always waits a whole
   frame before its next return, and one that comes in just before the tick does not lose a
   frame. A window after the tick gave a second return a frame to programs that called WaitTOF
   again within it (toftest at 144 Hz: 192-276 a second). When the tick is late, FALSE: callers
   wait for it. Up to 1.21 it was a square wave that flipped every tick, TRUE for whole frames:
   WaitTOF returned at once half the time and programs pacing themselves with it ran
   unthrottled (toftest: 120 frames in 0 ms). */
/* 1.36: the last vblank's time, read whole: the flush task writes it as two words on this 32-bit
   CPU, and a read between them gave one wrong answer (review 12-13, B L7) */
static uint64 vblankUs(struct VGC *v) {
    volatile uint64 *p = (volatile uint64 *)&v->lastVblankUs;
    uint64 a, b;
    do {
        a = *p;
        b = *p;
    } while (a != b);
    return a;
}

static BOOL GetVSyncState(struct BoardInfo *bi, BOOL toggle) {
    (void)bi;
    (void)toggle;
    struct VGC *v = g_vgc;
    uint64 last = vblankUs(v);
    if (last == 0) {
        return FALSE;
    }
    uint64 due = last + v->refreshUs, now = vgc_UsNow();
    uint32 blank = v->refreshUs / 25;
    blank = blank < 100 ? 100 : blank;
    return now < due && now + blank >= due;
}

static ULONG GetCurrentY(struct BoardInfo *bi) {
    struct VGC *v = g_vgc;
    uint64 since = vgc_UsNow() - vblankUs(v);
    uint32 h = v->modeH ? v->modeH : 480;
    return v->refreshUs ? (ULONG)((since % v->refreshUs) * h / v->refreshUs) : 0;
}

static void SetDPMSLevel(struct BoardInfo *bi, ULONG level) {
    (void)bi;
    DLOG("SetDPMSLevel", level, 0, 0);
    lockState();
    g_vgc->dpmsOff = level != DPMS_ON;
    unlockState();
    vgc_Signal();
}

/* the soft sprite covers every format, so these are not called; harmless answers */
static BOOL SetSprite(struct BoardInfo *bi, BOOL activate, RGBFTYPE format) {
    VGC_COUNT(10);
    (void)bi;
    (void)activate;
    (void)format;
    return FALSE;
}
static void SpritePos(void) { VGC_COUNT(11); }
static void SpriteImg(void) { VGC_COUNT(12); }
static void SpriteCol(void) { VGC_COUNT(13); }
static ULONG Stub(void) { return 0; }

#ifdef VGC_TIMING
/* timing builds: the slots we leave empty, each with its own stub that logs its first calls */
#define LOGSTUB(n)                                                                                                   \
    static ULONG Stub##n(ULONG a, ULONG b, ULONG c, ULONG d, ULONG e) {                                              \
        static int seen;                                                                                             \
        if (seen < 3) {                                                                                              \
            seen++;                                                                                                  \
            struct Task *t = g_IExec->FindTask(NULL);                                                                \
            g_IExec->DebugPrintF("[vividus.chip] slot %ld called (%08lx %08lx %08lx %08lx %08lx) by %s\n", (int32)n, a, \
                                 b, c, d, e, t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "?");                          \
        }                                                                                                            \
        return 0;                                                                                                    \
    }
LOGSTUB(13) LOGSTUB(14) LOGSTUB(15) LOGSTUB(16) LOGSTUB(17) LOGSTUB(21) LOGSTUB(22) LOGSTUB(23) LOGSTUB(24)
LOGSTUB(43) LOGSTUB(44) LOGSTUB(45) LOGSTUB(46) LOGSTUB(47) LOGSTUB(48) LOGSTUB(49) LOGSTUB(51)
LOGSTUB(52) LOGSTUB(56) LOGSTUB(57) LOGSTUB(65) LOGSTUB(66) LOGSTUB(67)

static void dumpWords(const char *what, ULONG p) {
    if (p < 0x01000000 || p >= 0xF0000000 || (p & 3)) {
        return;
    }
    const ULONG *w = (const ULONG *)p;
    g_IExec->DebugPrintF("[vividus.chip]   %s @%08lx: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", what, p, w[0],
                         w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    g_IExec->DebugPrintF("[vividus.chip]   %s +32: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", what, w[8], w[9],
                         w[10], w[11], w[12], w[13], w[14], w[15]);
}
#endif

#ifndef VGC_DIRECTACCESS
/* Slot 50: graphics.library's board composite (its CompositeTagList, when the board has
   BIF_BLITTER): (bi, operator, source and destination BitMap, their 64-byte records
   (+16 BitMap, +20 board, +24/+28 memory, +32 bytes per row << 16, +36 RGBFormat, +40
   width << 16 | height), the source and destination alpha mask records, and the caller's
   CompositeTags tag list (ninth argument, on the stack). Answering 3
   (COMPERR_SoftwareFallback) makes graphics.library composite itself, into board memory
   with our copy functions; any other answer counts as done. Doing it here pays off only on
   the GPU. */
#ifdef VGC_SLOT50LOG
#include <graphics/composite.h>
#include <utility/tagitem.h>
static int s50same(const char *a, const char *b) {
    for (int n = 0; n < 16; n++) {
        if (a[n] != b[n]) {
            return 0;
        }
    }
    return 1;
}
/* -DVGC_SLOT50LOG: what graphics.library asks of slot 50, by kind (operator, flags, formats,
   masks, scaling, alpha, caller), with counts and pixels; a table every 4 s when it changed */
struct S50Kind {
    ULONG op, flags, sfmt, dfmt, smask, dmask, scaled, alpha, color, onboard;
    char who[16];
    ULONG n, maxw, maxh;
    uint64 px;
};
#define S50_KINDS 48
static struct S50Kind g_s50[S50_KINDS];
static int g_s50n, g_s50dirty;
static uint64 g_s50last;
static ULONG s50tag(const struct TagItem *t, ULONG tag, ULONG def, int *found) {
    for (int guard = 0; t && guard < 200; guard++, t++) {
        if (t->ti_Tag == TAG_DONE) {
            break;
        }
        if (t->ti_Tag == TAG_MORE) {
            t = (const struct TagItem *)t->ti_Data;
            if (t == NULL) {
                break;
            }
            t--;
            continue;
        }
        if (t->ti_Tag == TAG_SKIP) {
            t += t->ti_Data;
            continue;
        }
        if (t->ti_Tag == tag) {
            if (found) {
                *found = 1;
            }
            return t->ti_Data;
        }
    }
    return def;
}
static void s50log(ULONG op, ULONG src, ULONG srec, ULONG drec, ULONG smrec, ULONG dmrec, const struct TagItem *tags) {
    struct VGC *v = g_vgc;
    struct S50Kind k;
    memset(&k, 0, sizeof(k));
    int fa = 0;
    k.op = op;
    k.flags = s50tag(tags, COMPTAG_Base + 18, 0, NULL);
    k.color = src == 1;
    k.sfmt = (src != 1 && srec) ? *(const ULONG *)(srec + 36) : 99;
    k.dfmt = drec ? *(const ULONG *)(drec + 36) : 99;
    k.smask = smrec ? 1 + *(const ULONG *)(smrec + 36) : s50tag(tags, COMPTAG_Base + 12, 0, NULL) != 0 ? 100 : 0;
    k.dmask = dmrec != 0 || s50tag(tags, COMPTAG_Base + 13, 0, NULL) != 0;
    k.scaled = s50tag(tags, COMPTAG_Base + 10, 0x10000, NULL) != 0x10000 || s50tag(tags, COMPTAG_Base + 11, 0x10000, NULL) != 0x10000;
    ULONG a = s50tag(tags, COMPTAG_Base + 8, 0x10000, &fa);
    k.alpha = !fa ? 0 : a == 0x10000 ? 1 : 2; /* none, 1.0, other */
    uint8 *sm = (src != 1 && srec) ? *(uint8 **)(srec + 24) : NULL, *dm = drec ? *(uint8 **)(drec + 24) : NULL;
    uint8 *mm = smrec ? *(uint8 **)(smrec + 24) : NULL;
    k.onboard = ((sm >= v->mem && sm < v->mem + v->memSize) ? 1 : 0) | ((dm >= v->mem && dm < v->mem + v->memSize) ? 2 : 0) |
                ((mm >= v->mem && mm < v->mem + v->memSize) ? 4 : 0);
    struct Task *t = g_IExec->FindTask(NULL);
    const char *nm = t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "?";
    for (int n = 0; n < 15 && nm[n]; n++) {
        k.who[n] = nm[n];
    }
    ULONG w = s50tag(tags, COMPTAG_Base + 6, 0, NULL), h = s50tag(tags, COMPTAG_Base + 7, 0, NULL);
    if (w == 0 || h == 0) {
        w = s50tag(tags, COMPTAG_Base + 2, 0, NULL);
        h = s50tag(tags, COMPTAG_Base + 3, 0, NULL);
    }
    g_IExec->Forbid();
    int idx = -1;
    for (int n = 0; n < g_s50n; n++) {
        struct S50Kind *q = &g_s50[n];
        if (q->op == k.op && q->flags == k.flags && q->sfmt == k.sfmt && q->dfmt == k.dfmt && q->smask == k.smask &&
            q->dmask == k.dmask && q->scaled == k.scaled && q->alpha == k.alpha && q->color == k.color &&
            q->onboard == k.onboard && s50same(q->who, k.who)) {
            idx = n;
        }
    }
    if (idx < 0 && g_s50n < S50_KINDS) {
        idx = g_s50n++;
        g_s50[idx] = k;
    }
    if (idx >= 0) {
        struct S50Kind *q = &g_s50[idx];
        q->n++;
        q->px += (uint64)w * h;
        if (w > q->maxw) {
            q->maxw = w;
        }
        if (h > q->maxh) {
            q->maxh = h;
        }
    }
    g_s50dirty = 1;
    g_IExec->Permit();
    uint64 now = vgc_UsNow();
    if (now - g_s50last > 4000000 && g_s50dirty) {
        g_s50last = now;
        g_s50dirty = 0;
        g_IExec->DebugPrintF("[s50] op flags sfmt dfmt smask dmask scaled alpha color onboard who: calls pixels maxw maxh\n");
        for (int n = 0; n < g_s50n; n++) {
            struct S50Kind *q = &g_s50[n];
            g_IExec->DebugPrintF("[s50] %lu %lx %lu %lu %lu %lu %lu %lu %lu %lu %s: %lu %lu %lu %lu\n", q->op, q->flags, q->sfmt,
                                 q->dfmt, q->smask, q->dmask, q->scaled, q->alpha, q->color, q->onboard, q->who, q->n,
                                 (ULONG)q->px, q->maxw, q->maxh);
        }
    }
}
#endif

static ULONG Slot50(ULONG a, ULONG b, ULONG c, ULONG d, ULONG e, ULONG f, ULONG g, ULONG h, ULONG i, ULONG j,
                    ULONG k, ULONG l) {
    VGC_COUNT(19);
#ifdef VGC_SLOT50LOG
    s50log(b, c, e, f, g, h, (const struct TagItem *)i);
#endif
#ifdef VGC_TIMING
    static int seen;
    static ULONG kinds[16][3];
    static int nkinds;
    /* one log per kind of call: operator, source size */
    ULONG sw = c >= 0x01000000 ? *(const UWORD *)c : 0, sh = c >= 0x01000000 ? ((const UWORD *)c)[1] : 0;
    int known = 0;
    for (int n = 0; n < nkinds; n++) {
        if (kinds[n][0] == b && kinds[n][1] == sw && kinds[n][2] == sh) {
            known = 1;
        }
    }
    if (!known && nkinds < 16 && seen < 16) {
        kinds[nkinds][0] = b;
        kinds[nkinds][1] = sw;
        kinds[nkinds][2] = sh;
        nkinds++;
        seen++;
        struct Task *t = g_IExec->FindTask(NULL);
        g_IExec->DebugPrintF("[vividus.chip] slot 50 #%ld by %s: %08lx %08lx %08lx %08lx %08lx %08lx | %08lx %08lx %08lx %08lx %08lx %08lx\n",
                             (int32)seen, t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "?", a, b, c, d, e, f, g, h, i, j, k,
                             l);
        dumpWords("srcrec", e);
        dumpWords("dstrec", f);
        dumpWords("g", g);
        dumpWords("h", h);
        dumpWords("params", i);
        dumpWords("params+64", i + 64);
    }
#else
    (void)a, (void)b, (void)c, (void)d, (void)e, (void)f, (void)g, (void)h, (void)i, (void)j, (void)k, (void)l;
#endif
    return vgc_Composite(b, c, d, e, f, g, h, (const struct TagItem *)i); /* 3: graphics.library composites itself */
}
#endif

void vgc_SetFunctions(struct BoardInfo *bi) {
    APTR *f = bi->Functions;
    for (int i = 0; i < BIF_NumFunctions; i++) {
        if (i < BIF_AllocBitMap || i > BIF_GetBitMapAttr) { /* 58..60: graphics.library's own */
            f[i] = (APTR)Stub;
        }
    }
#ifdef VGC_TIMING
    {
        static const struct {
            int slot;
            APTR fn;
        } logged[] = {{13, (APTR)Stub13}, {14, (APTR)Stub14}, {15, (APTR)Stub15}, {16, (APTR)Stub16},
                      {17, (APTR)Stub17}, {21, (APTR)Stub21}, {22, (APTR)Stub22}, {23, (APTR)Stub23},
                      {24, (APTR)Stub24}, {43, (APTR)Stub43}, {44, (APTR)Stub44}, {45, (APTR)Stub45},
                      {46, (APTR)Stub46}, {47, (APTR)Stub47}, {48, (APTR)Stub48}, {49, (APTR)Stub49},
                      {51, (APTR)Stub51}, {52, (APTR)Stub52}, {56, (APTR)Stub56},
                      {57, (APTR)Stub57}, {65, (APTR)Stub65}, {66, (APTR)Stub66}, {67, (APTR)Stub67}};
        for (unsigned i = 0; i < sizeof(logged) / sizeof(logged[0]); i++) {
            f[logged[i].slot] = logged[i].fn;
        }
    }
#endif
#ifndef VGC_DIRECTACCESS
    f[50] = (APTR)Slot50;
#endif
    f[BIF_AllocCardMem] = (APTR)vgc_AllocCardMem;
    f[BIF_FreeCardMem] = (APTR)vgc_FreeCardMem;
    f[BIF_SetSwitch] = (APTR)SetSwitch;
    f[BIF_SetColorArray] = (APTR)SetColorArray;
    f[BIF_SetDAC] = (APTR)SetDAC;
    f[BIF_SetGC] = (APTR)SetGC;
    f[BIF_SetPanning] = (APTR)SetPanning;
    f[BIF_CalculateBytesPerRow] = (APTR)CalculateBytesPerRow;
    f[BIF_CalculateMemory] = (APTR)CalculateMemory;
    f[BIF_GetCompatibleFormats] = (APTR)GetCompatibleFormats;
    f[BIF_SetDisplay] = (APTR)SetDisplay;
    f[BIF_ResolvePixelClock] = (APTR)ResolvePixelClock;
    f[BIF_GetPixelClock] = (APTR)GetPixelClock;
    f[BIF_WaitVerticalSync] = (APTR)WaitVerticalSync;
    f[BIF_SetInterrupt] = (APTR)SetInterrupt;
    f[BIF_GetVSyncState] = (APTR)GetVSyncState;
    f[BIF_GetCurrentY] = (APTR)GetCurrentY;
    f[BIF_SetDPMSLevel] = (APTR)SetDPMSLevel;
    f[BIF_SetSprite] = (APTR)SetSprite;
    f[BIF_SetSpritePosition] = (APTR)SpritePos;
    f[BIF_SetSpriteImage] = (APTR)SpriteImg;
    f[BIF_SetSpriteColor] = (APTR)SpriteCol;
    vgc_SetBlitFunctions(bi);
}
