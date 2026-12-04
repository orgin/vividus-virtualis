/*
 * pip.c -- the board's video overlay: Picasso96's "memory window" special feature, which
 * graphics.library's PIP_OpenTags (and Picasso96API's p96PIP_OpenTags, which forwards to it)
 * asks the board for. MPlayer's p96_pip output (its default on this board) and pip output use it.
 *
 * The contract, as graphics.library 54.256 uses it (worked out on the guest, 2026-12-04):
 * - graphics.library calls the board only when bi->Flags has BIF_VIDEOWINDOW (bit 14).
 * - CreateFeature(bi, type, tags) (slot 65): type 4 (SFT_MEMORYWINDOW); tags FA_Format (the
 *   source's RGBFTYPE, passed through from the caller: YUV422CGX for MPlayer), FA_SourceWidth/
 *   Height, TAG_USER+38 (buffers wanted, 1..3), FA_ModeInfo/ModeFormat (the screen), FA_Color
 *   (the colour key, 0xFF110011), FA_Left/Top/Width/Height, FA_Occlusion, FA_Active.
 *   The driver allocates each buffer with the board's own AllocBitMap (slot 58, graphics.library's)
 *   with ABMA_RGBFormat = the source format and ABMA_Displayable: a bitmap in board memory that
 *   the caller locks and writes (LockBitMapTags) like any other. It returns its own record
 *   (graphics.library keeps it and hands it back); 0 fails the open.
 * - GetFeatureAttrs(bi, feature, type, tags) (slot 57): FA_BitMap is the WORK buffer's bitmap
 *   (P96PIP_SourceBitMap), TAG_USER+38/39/40 the number of buffers, the visible and the work
 *   buffer; FA_Left.. and the min/max sizes (source / 8 .. source * 16).
 * - SetFeatureAttrs(bi, feature, type, tags) (slot 66): position and size, FA_Occlusion (other
 *   windows overlap the PIP: show the video only where the screen has the key colour),
 *   FA_Active (shown or not), TAG_USER+39 VisibleBuffer (a new frame), TAG_USER+40 WorkBuffer:
 *   with every flip graphics.library sends its whole tag list again, position and both buffers.
 *   FA_Onboard comes now and then, always FALSE (the buffers are in RAM: a card's overlay could
 *   not show them); ignored here.
 * - DeleteFeature(bi, feature, type) (slot 67): free the buffers (FreeBitMap, slot 59).
 * graphics.library puts only the first of a PIP's buffers in board memory (whatever the tags; it
 * does not even ask AllocCardMem for the others, with 38 of 256 MB used); the others are in RAM,
 * where the host GPU cannot read them, and it moves them later as it likes (MPlayer's first
 * buffer was in RAM too by the time it closed). So the buffer that becomes the visible one is
 * copied into one of two staging areas in board memory (in the caller's SetFeatureAttrs: about
 * 0.5 ms of CPU for a 1280x720 frame), and the kernel reads the copy, never the bitmaps.
 *
 * Drawing (flush.c, gpu.c): the screen bitmap keeps the key colour; the overlay is drawn only
 * into the host's copy of the screen (the scanout texture), by a GPU kernel that runs after
 * each update's transfer and writes every pixel of the PIP rectangle the update covers: the
 * video (converted and scaled) where the screen has the key colour, else the screen's own
 * pixel. A new frame needs no transfer at all, only the kernel and a flush. So the overlay
 * needs board memory the host GPU reads (blob) and compute shaders (vgc_GpuInit), and a 32-bit
 * screen (a 16-bit texture cannot be a shader image); otherwise CreateFeature fails and the
 * PIP does not open, as before 1.30.
 */
#include "vgc.h"
#include <proto/exec.h>

extern struct ExecIFace *g_IExec;

#define SFT_VIDEOWINDOW 3
#define SFT_MEMORYWINDOW 4
#define FA_Onboard (TAG_USER + 1)
#define FA_Active (TAG_USER + 2)
#define FA_Left (TAG_USER + 3)
#define FA_Top (TAG_USER + 4)
#define FA_Width (TAG_USER + 5)
#define FA_Height (TAG_USER + 6)
#define FA_Format (TAG_USER + 7)
#define FA_Color (TAG_USER + 8)
#define FA_Occlusion (TAG_USER + 9)
#define FA_SourceWidth (TAG_USER + 10)
#define FA_SourceHeight (TAG_USER + 11)
#define FA_MinWidth (TAG_USER + 12)
#define FA_MinHeight (TAG_USER + 13)
#define FA_MaxWidth (TAG_USER + 14)
#define FA_MaxHeight (TAG_USER + 15)
#define FA_BitMap (TAG_USER + 18)
#define FA_Brightness (TAG_USER + 19)
#define FA_ModeInfo (TAG_USER + 20)
#define FA_ModeFormat (TAG_USER + 21)
#define FA_NoMemory (TAG_USER + 24)
#define FA_Alignment (TAG_USER + 28)
#define FA_ConstantBytesPerRow (TAG_USER + 29)
#define FA_Pen (TAG_USER + 31)
#define FA_NumBuffers (TAG_USER + 38) /* OS4 */
#define FA_VisibleBuffer (TAG_USER + 39)
#define FA_WorkBuffer (TAG_USER + 40)

#define ABMA_RGBFormat (TAG_USER + 2)
#define ABMA_Clear (TAG_USER + 3)
#define ABMA_Displayable (TAG_USER + 4)
#define ABMA_Visible (TAG_USER + 5)
#define ABMA_NoMemory (TAG_USER + 6)
#define ABMA_Alignment (TAG_USER + 15)
#define ABMA_ConstantBytesPerRow (TAG_USER + 16)

/* GetBitMapAttr (slot 60) attributes (checked on the guest: a 320x240 YUV422CGX buffer gave its
   address, 640 and 2) */
#define GBMA_MEMORY (TAG_USER + 0)
#define GBMA_BYTESPERROW (TAG_USER + 2)
#define GBMA_BYTESPERPIXEL (TAG_USER + 3)

#define PIP_MAGIC 0x56504950 /* "VPIP" */

typedef struct BitMap *(*AllocBitMapFn)(struct BoardInfo *bi, ULONG w, ULONG h, struct TagItem *tags);
typedef void (*FreeBitMapFn)(struct BoardInfo *bi, struct BitMap *bm, struct TagItem *tags);
typedef ULONG (*GetBitMapAttrFn)(struct BoardInfo *bi, struct BitMap *bm, ULONG attr);

#ifdef VGC_PIPDEBUG
#define PLOG(...) g_IExec->DebugPrintF(__VA_ARGS__)
#else
#define PLOG(...) ((void)0)
#endif

/* the next real tag (TAG_IGNORE, TAG_MORE and TAG_SKIP followed; at most 256 steps) */
static const struct TagItem *nextTag(const struct TagItem **cur, int *budget) {
    const struct TagItem *t = *cur;
    while (t && (*budget)-- > 0) {
        switch (t->ti_Tag) {
        case TAG_DONE:
            *cur = NULL;
            return NULL;
        case TAG_IGNORE:
            t++;
            break;
        case TAG_MORE:
            t = (const struct TagItem *)t->ti_Data;
            break;
        case TAG_SKIP:
            t += t->ti_Data + 1;
            break;
        default:
            *cur = t + 1;
            return t;
        }
    }
    *cur = NULL;
    return NULL;
}

/* the source formats the kernel converts */
static int formatOk(uint32 f) { return f == RGBFB_YUV422CGX; }

/* bytes per pixel of a source buffer */
static uint32 srcBpp(uint32 f) { return f == RGBFB_YUV422CGX ? 2 : 0; }

/* where buffer i is (graphics.library may move bitmaps): its address and bytes per row, and
   whether the host GPU reaches it (board memory) */
static void place(struct VGC *v, struct VgcPip *p, uint32 i) {
    struct BoardInfo *bi = v->bi;
    GetBitMapAttrFn gbma = (GetBitMapAttrFn)bi->Functions[BIF_GetBitMapAttr];
    uint8 *mem = (uint8 *)gbma(bi, p->bm[i], GBMA_MEMORY);
    uint32 bpr = gbma(bi, p->bm[i], GBMA_BYTESPERROW);
    p->mem[i] = mem;
    p->bpr[i] = bpr;
    p->onBoard[i] = mem >= v->mem && bpr >= p->rowBytes && (uint64)(mem - v->mem) + (uint64)bpr * p->srcH <= v->memSize;
    PLOG("[pip] buffer %ld: bm %p memory %p bpr %ld (%s)\n", i, p->bm[i], mem, bpr, p->onBoard[i] ? "board" : "RAM");
}

/* the staging areas for RAM buffers (board memory); FALSE: none to be had */
static BOOL stageReady(struct VGC *v, struct VgcPip *p) {
    if (p->stage[0] && p->stage[1]) {
        return TRUE;
    }
    uint32 size = p->stageBpr * p->srcH;
    for (int i = 0; i < 2; i++) {
        if (p->stage[i] == NULL) {
            p->stage[i] = vgc_AllocCardMem(v->bi, size, FALSE, FALSE);
        }
    }
    return p->stage[0] && p->stage[1];
}

/* Buffer k becomes what the overlay shows: a copy of it in one of the two staging areas (the
   kernel never reads graphics.library's bitmaps: they move between board memory and RAM as it
   likes, and a moved one could be read after its board memory went to another bitmap). With
   v->pipLock held; requery: ask graphics.library where it is now (not from the flush task).
   FALSE: nothing can be shown. */
static BOOL show(struct VGC *v, struct VgcPip *p, uint32 k, BOOL requery) {
    if (requery) {
        place(v, p, k);
    }
    if (p->mem[k] == NULL || p->bpr[k] < p->rowBytes || !stageReady(v, p)) {
        return FALSE;
    }
    uint32 s = p->stageNext;
    p->stageNext ^= 1;
    /* a kernel sent before may still read this staging area (the last one reads the other: this
       one's last kernel is a frame old, its fence passed, no wait) */
    v->IVGPU->WaitFence(v->session, p->stageFence[s], 2000);
    const uint8 *from = p->mem[k];
    uint8 *to = p->stage[s];
    if (p->bpr[k] == p->stageBpr) {
        memcpy(to, from, p->stageBpr * p->srcH);
    } else {
        for (uint32 y = 0; y < p->srcH; y++) {
            memcpy(to + y * p->stageBpr, from + y * p->bpr[k], p->rowBytes);
        }
    }
    p->showOff = (uint32)(to - v->mem);
    p->showBpr = p->stageBpr;
    p->showStage = (uint8)s;
    p->copies += !p->onBoard[k];
    p->shown = (uint8)k;
    p->showOk = 1;
    return TRUE;
}

static void freeBuffers(struct VGC *v, struct BoardInfo *bi, struct VgcPip *p) {
    FreeBitMapFn fbm = (FreeBitMapFn)bi->Functions[BIF_FreeBitMap];
    for (uint32 i = 0; i < 3; i++) {
        if (p->bm[i]) {
            struct TagItem none = {TAG_DONE, 0};
            fbm(bi, p->bm[i], &none);
            p->bm[i] = NULL;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (p->stage[i]) {
            vgc_FreeCardMem(bi, p->stage[i]);
            p->stage[i] = NULL;
        }
    }
    (void)v;
}

/* tags that change what is shown (CreateFeature's too); with v->pipLock held */
static void setTags(struct VGC *v, struct VgcPip *p, const struct TagItem *tags) {
    int budget = 256;
    const struct TagItem *t;
    int newFrame = 0;
    while ((t = nextTag(&tags, &budget)) != NULL) {
        uint32 d = t->ti_Data;
        switch (t->ti_Tag) {
        case FA_Onboard:
            p->onboard = d != 0;
            break;
        case FA_Active:
            p->active = d != 0;
            break;
        case FA_Left:
            p->left = (int16)d;
            break;
        case FA_Top:
            p->top = (int16)d;
            break;
        case FA_Width:
            p->width = (uint16)d;
            break;
        case FA_Height:
            p->height = (uint16)d;
            break;
        case FA_Color:
            p->color = d;
            break;
        case FA_Occlusion:
            p->occlusion = d != 0;
            break;
        case FA_Brightness:
            p->brightness = d;
            break;
        case FA_Pen:
            p->pen = d;
            break;
        case FA_VisibleBuffer:
            if (d < p->nbuf) {
                p->visible = (uint8)d;
                newFrame = 1;
            }
            break;
        case FA_WorkBuffer:
            if (d < p->nbuf) {
                p->work = (uint8)d;
            }
            break;
        default:
            break;
        }
        PLOG("[pip]   set %08lx = %08lx\n", t->ti_Tag, d);
    }
    if (newFrame) {
        show(v, p, p->visible, TRUE);
        p->lastUs = vgc_UsNow();
        if (p->frames++ == 0) {
            p->firstUs = p->lastUs;
        }
    }
}

static APTR CreateFeature(struct BoardInfo *bi, ULONG type, struct TagItem *tags) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = g_IExec;
    PLOG("[pip] CreateFeature type %ld tags %p\n", type, tags);
    if (type != SFT_MEMORYWINDOW || v == NULL || !v->pipOn) {
        return NULL;
    }
    uint32 format = 0, srcW = 0, srcH = 0, nbuf = 1, modeFormat = RGBFB_A8R8G8B8, noMemory = 0;
    int budget = 256;
    const struct TagItem *cur = tags, *t;
    while ((t = nextTag(&cur, &budget)) != NULL) {
        PLOG("[pip]   create %08lx = %08lx\n", t->ti_Tag, t->ti_Data);
        switch (t->ti_Tag) {
        case FA_Format:
            format = t->ti_Data;
            break;
        case FA_SourceWidth:
            srcW = t->ti_Data;
            break;
        case FA_SourceHeight:
            srcH = t->ti_Data;
            break;
        case FA_NumBuffers:
            nbuf = t->ti_Data < 1 ? 1 : t->ti_Data > 3 ? 3 : t->ti_Data;
            break;
        case FA_ModeFormat:
            modeFormat = t->ti_Data;
            break;
        case FA_NoMemory:
            noMemory = t->ti_Data;
            break;
        default:
            break;
        }
    }
    if (!formatOk(format) || srcW < 2 || srcH < 2 || srcW > 4096 || srcH > 4096 || modeFormat != RGBFB_A8R8G8B8) {
        IExec->DebugPrintF("[vividus.chip] overlay refused: source format %ld %ldx%ld on a screen of format %ld\n",
                           format, srcW, srcH, modeFormat);
        return NULL;
    }
    struct VgcPip *p = IExec->AllocVecTags(sizeof(*p), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (p == NULL) {
        return NULL;
    }
    p->magic = PIP_MAGIC;
    p->format = format;
    p->srcW = (uint16)srcW;
    p->srcH = (uint16)srcH;
    p->rowBytes = srcW * srcBpp(format);
    p->stageBpr = (p->rowBytes + 63) & ~63U;
    p->nbuf = (uint16)nbuf;
    p->color = 0xFF110011;
    IExec->MutexObtain(v->pipLock);
    if (v->pip) { /* one overlay at a time (as cards with one) */
        IExec->MutexRelease(v->pipLock);
        IExec->FreeVec(p);
        IExec->DebugPrintF("[vividus.chip] overlay refused: one is open already\n");
        return NULL;
    }
    v->pip = p; /* reserved; not drawn before it is active and onboard */
    IExec->MutexRelease(v->pipLock);
    AllocBitMapFn abm = (AllocBitMapFn)bi->Functions[BIF_AllocBitMap];
    uint32 got = 0;
    for (uint32 i = 0; i < nbuf; i++) {
        struct TagItem at[] = {{ABMA_RGBFormat, format}, {ABMA_Clear, TRUE},      {ABMA_Displayable, TRUE},
                               {ABMA_Visible, TRUE},     {ABMA_NoMemory, noMemory}, {TAG_DONE, 0}};
        p->bm[i] = abm(bi, srcW, srcH, at);
        if (p->bm[i] == NULL) {
            break; /* fewer buffers than asked for are allowed (the caller asks how many it got) */
        }
        place(v, p, i);
        got++;
    }
    p->nbuf = (uint16)got;
    p->visible = 0;
    p->work = got > 1 ? 1 : 0;
    BOOL ok = got > 0;
    IExec->MutexObtain(v->pipLock);
    if (ok) {
        ok = show(v, p, 0, FALSE);
    }
    if (ok) {
        setTags(v, p, tags);
        v->pipSerial++;
    } else {
        v->pip = NULL;
    }
    IExec->MutexRelease(v->pipLock);
    if (!ok) {
        freeBuffers(v, bi, p);
        IExec->FreeVec(p);
        IExec->DebugPrintF("[vividus.chip] overlay refused: no buffers\n");
        return NULL;
    }
    uint32 inRam = 0;
    for (uint32 i = 0; i < got; i++) {
        inRam += !p->onBoard[i];
    }
    IExec->DebugPrintF("[vividus.chip] overlay %ldx%ld format %ld, %ld buffers (%ld in RAM)\n", srcW, srcH, format, got,
                       inRam);
    return p;
}

static struct VgcPip *own(struct VGC *v, APTR feature) {
    struct VgcPip *p = feature;
    return v && p && p == v->pip && p->magic == PIP_MAGIC ? p : NULL;
}

static ULONG SetFeatureAttrs(struct BoardInfo *bi, APTR feature, ULONG type, struct TagItem *tags) {
    struct VGC *v = g_vgc;
    (void)bi;
    PLOG("[pip] SetFeatureAttrs %p type %ld\n", feature, type);
    if (v == NULL) {
        return 0;
    }
    g_IExec->MutexObtain(v->pipLock);
    struct VgcPip *p = own(v, feature);
    if (p) {
        setTags(v, p, tags);
        v->pipSerial++;
    }
    g_IExec->MutexRelease(v->pipLock);
    return 0;
}

static ULONG GetFeatureAttrs(struct BoardInfo *bi, APTR feature, ULONG type, struct TagItem *tags) {
    struct VGC *v = g_vgc;
    (void)bi;
    if (v == NULL) {
        return 0;
    }
    int budget = 256;
    const struct TagItem *cur = tags, *t;
    g_IExec->MutexObtain(v->pipLock);
    struct VgcPip *p = own(v, feature);
    while (p && (t = nextTag(&cur, &budget)) != NULL) {
        ULONG *d = (ULONG *)t->ti_Data, val = 0;
        int known = 1;
        switch (t->ti_Tag) {
        case FA_Onboard:
            val = p->onboard;
            break;
        case FA_Active:
            val = p->active;
            break;
        case FA_Left:
            val = (uint16)p->left;
            break;
        case FA_Top:
            val = (uint16)p->top;
            break;
        case FA_Width:
            val = p->width;
            break;
        case FA_Height:
            val = p->height;
            break;
        case FA_Format:
            val = p->format;
            break;
        case FA_Color:
            val = p->color;
            break;
        case FA_Occlusion:
            val = p->occlusion;
            break;
        case FA_SourceWidth:
            val = p->srcW;
            break;
        case FA_SourceHeight:
            val = p->srcH;
            break;
        case FA_MinWidth:
            val = p->srcW >> 3;
            break;
        case FA_MinHeight:
            val = p->srcH >> 3;
            break;
        case FA_MaxWidth:
            val = (uint32)p->srcW << 4;
            break;
        case FA_MaxHeight:
            val = (uint32)p->srcH << 4;
            break;
        case FA_BitMap:
            val = (ULONG)p->bm[p->work];
            if (p->nbuf == 1) {
                place(v, p, 0); /* where the flush task copies it from at each tick */
            }
            break;
        case FA_Brightness:
            val = p->brightness;
            break;
        case FA_NumBuffers:
            val = p->nbuf;
            break;
        case FA_VisibleBuffer:
            val = p->visible;
            break;
        case FA_WorkBuffer:
            val = p->work;
            break;
        default:
            known = 0;
            break;
        }
        PLOG("[pip]   get %08lx -> %08lx%s\n", t->ti_Tag, val, known ? "" : " (unknown)");
        if (known && d) {
            *d = val;
        }
    }
    g_IExec->MutexRelease(v->pipLock);
    return 0;
}

static BOOL DeleteFeature(struct BoardInfo *bi, APTR feature, ULONG type) {
    struct VGC *v = g_vgc;
    PLOG("[pip] DeleteFeature %p type %ld\n", feature, type);
    if (v == NULL) {
        return FALSE;
    }
    g_IExec->MutexObtain(v->pipLock);
    struct VgcPip *p = own(v, feature);
    if (p) {
        v->pip = NULL;
        v->pipSerial++;
    }
    g_IExec->MutexRelease(v->pipLock);
    if (p == NULL) {
        return FALSE;
    }
    /* every kernel that reads its buffers was sent under the lock: wait for the last one */
    vgc_PipWait(v);
    uint32 frames = p->frames, copies = p->copies;
    uint32 ms = (uint32)((p->lastUs - p->firstUs) / 1000);
    uint32 fps10 = ms ? (uint32)((uint64)(frames - 1) * 10000 / ms) : 0;
    freeBuffers(v, bi, p);
    p->magic = 0;
    g_IExec->FreeVec(p);
    g_IExec->DebugPrintF("[vividus.chip] overlay closed (%ld frames in %ld ms: %ld.%ld a second; %ld from RAM, %ld kernels "
                         "in all; %ld board memory blocks)\n",
                         frames, ms, fps10 / 10, fps10 % 10, copies, v->pipKernels, v->numAllocs);
    return TRUE;
}

/* The flush task: what to draw now, with v->pipLock held until vgc_PipUnlock (its kernel is sent
   before a buffer can change or go). FALSE: no overlay shows (none, not active or onboard). */
BOOL vgc_PipLockState(struct VGC *v, struct VgcPipDraw *d) {
    BOOL on = FALSE;
    g_IExec->MutexObtain(v->pipLock);
    struct VgcPip *p = v->pip;
    d->serial = v->pipSerial;
    d->single = 0;
    /* FA_Onboard is not asked for: graphics.library sends it once, FALSE, when the buffer shown is in
       RAM (a hardware overlay cannot show it then); here RAM buffers are copied (show) */
    if (p && p->active && p->width && p->height && p->nbuf && p->showOk) {
        if (p->nbuf == 1) {
            /* one buffer: written while shown, no flips; shown again at every tick (a RAM buffer
               copied again from where it was last seen) */
            d->single = 1;
            show(v, p, 0, FALSE);
        }
        d->x0 = p->left - v->panX;
        d->y0 = p->top - v->panY;
        d->x1 = d->x0 + (int32)p->width - 1;
        d->y1 = d->y0 + (int32)p->height - 1;
        d->srcOff = p->showOff;
        d->srcBpr = p->showBpr;
        d->srcW = p->srcW;
        d->srcH = p->srcH;
        d->format = p->format;
        d->keyed = p->occlusion;
        d->buffer = p->shown;
        d->stage = p->showStage;
        on = TRUE;
    }
    return on;
}

void vgc_PipUnlock(struct VGC *v) { g_IExec->MutexRelease(v->pipLock); }

/* the flush task sent a kernel for d (vgc_PipLockState's lock still held): its fence guards the
   staging area it reads */
void vgc_PipKernelSent(struct VGC *v, const struct VgcPipDraw *d) {
    if (v->pip && d->stage < 2) {
        v->pip->stageFence[d->stage] = v->pipFence;
    }
}

void vgc_PipInit(struct VGC *v, struct BoardInfo *bi) {
    v->pipLock = g_IExec->AllocSysObjectTags(ASOT_MUTEX, ASOMUTEX_Recursive, TRUE, TAG_DONE);
    v->pipOn = v->pipLock && v->gpuOn && v->memBlob && v->pipShader;
    if (v->pipOn) {
        bi->Flags |= BIF_VIDEOWINDOW;
    }
    g_IExec->DebugPrintF("[vividus.chip] video overlay %s\n", v->pipOn ? "on" : "off (needs GPU 2D)");
}

void vgc_PipFunctions(struct BoardInfo *bi) {
    APTR *f = bi->Functions;
    f[BIF_GetFeatureAttrs] = (APTR)GetFeatureAttrs;
    f[BIF_CreateFeature] = (APTR)CreateFeature;
    f[BIF_SetFeatureAttrs] = (APTR)SetFeatureAttrs;
    f[BIF_DeleteFeature] = (APTR)DeleteFeature;
}
