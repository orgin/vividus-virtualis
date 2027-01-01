/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * compose.c -- what OS4's compositor writes into the screen.
 *
 * On a composited screen (LayerInfo LIF_OFFSCREEN) every window draws into its own off-screen
 * bitmap, and the compositor (compose.task, or the drawing task itself for synchronous
 * compositing) copies the changed areas into the screen through the screen's LayerInfo
 * compose hook (LAYERINFO_ComposeHook, struct LayerComposeMsg in graphics/layers.h; system
 * private). Its WaitBlitter calls only tell the board that the CPU is about to write into
 * board memory, which costs a full-screen upload; the compositor never says where.
 *
 * So the board wraps the compose hook of each composited screen whose bitmap is in board
 * memory. The hook is told what changes: LCM_DAMAGE (an area compose.task composes soon
 * after; most calls, one per window change or GL frame) and LCM_COMPOSE (an area composed
 * now). The wrapper calls the original hook and notes Bounds (screen bitmap coordinates),
 * converted to scanout coordinates, for the next update and once more for the one after
 * (compose.task may still be writing). WaitBlitter calls inside the hook and from
 * compose.task do not count: what they write was announced this way.
 *
 * A scan for new screens runs once a second and whenever another screen is shown (screens
 * closed and opened again get a new LayerInfo, and a hook put back by the system is wrapped
 * again). It runs in its own task, "vividus compose scan" (1.5): it needs LockIBase, and
 * Intuition may hold that lock while it waits for a vertical blank (WaitVerticalSync), which
 * the flush task's tick makes. Done in the flush task, a screen mode change could lock the
 * system: Intuition waited for the tick, the flush task for Intuition's lock. Wrappers live in
 * memory that is never freed: the compositor may still be inside one while a screen closes;
 * a slot is reused only after its screen has been gone for two scans.
 */
#include "vgc.h"
#include <proto/exec.h>
#include <interfaces/intuition.h>
#include <interfaces/layers.h>
#include <interfaces/utility.h>
#include <interfaces/graphics.h>
#include <intuition/intuitionbase.h>
#include <intuition/screens.h>
#include <graphics/layers.h>

#define MAX_WRAPS 16


struct Wrap {
    struct Hook hook;       /* ours: h_Data = this */
    struct Hook *orig;
    struct Layer_Info *li;
    uint8 *mem;             /* the screen bitmap's memory */
    uint32 bpr, bpp;
    uint32 gone;            /* scans since the screen was last seen (0: present) */
    int used;
};

static struct Wrap *g_wraps;
static struct IntuitionIFace *IIntuition;
static struct LayersIFace *ILayers;
static struct UtilityIFace *IUtility;
static struct GraphicsIFace *IGraphics;
static struct Library *IntuitionBase;
static struct Task *volatile g_scanTask; /* "vividus compose scan" */
static volatile uint32 g_scanSig;
static int g_scanFailed;

/* Called from libInit: a Kickstart module's data survives a warm reboot (the image is
   restarted, not reloaded), so these would point into the previous boot's memory. */
void vgc_ComposeReset(void) {
    g_wraps = NULL;
    IIntuition = NULL;
    ILayers = NULL;
    IUtility = NULL;
    IGraphics = NULL;
    IntuitionBase = NULL;
    g_scanTask = NULL;
    g_scanSig = 0;
    g_scanFailed = 0;
}

static void *openIface(struct ExecIFace *IExec, const char *name, uint32 version, struct Library **base) {
    struct Library *lib = IExec->OpenLibrary(name, version);
    if (lib == NULL) {
        return NULL;
    }
    void *iface = IExec->GetInterface(lib, "main", 1, NULL);
    if (iface == NULL) {
        IExec->CloseLibrary(lib);
        return NULL;
    }
    if (base) {
        *base = lib;
    }
    return iface;
}

static BOOL ready(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    if (g_wraps == NULL) {
        g_wraps = IExec->AllocVecTags(sizeof(struct Wrap) * MAX_WRAPS, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0,
                                      TAG_DONE);
        if (g_wraps == NULL) {
            return FALSE;
        }
    }
    if (IUtility == NULL) {
        IUtility = openIface(IExec, "utility.library", 50, NULL);
    }
    if (IGraphics == NULL) {
        IGraphics = openIface(IExec, "graphics.library", 54, NULL);
    }
    if (ILayers == NULL) {
        ILayers = openIface(IExec, "layers.library", 53, NULL);
    }
    if (IIntuition == NULL) {
        IIntuition = openIface(IExec, "intuition.library", 53, &IntuitionBase);
    }
    return IUtility && IGraphics && ILayers && IIntuition;
}

/* the composed rectangle (screen bitmap coordinates) of the screen w wraps, if it is the one
   the scanout shows, into v->composeDirty */
static void note(struct VGC *v, struct Wrap *w, const struct Rectangle *b) {
    uint8 *src = v->scanSrc;
    if (src == NULL || w->mem == NULL || src < w->mem || w->bpr == 0 || w->bpp == 0) {
        return;
    }
    uint32 off = (uint32)(src - w->mem);
    int32 sy0 = off / w->bpr, sx0 = (off % w->bpr) / w->bpp;
    if (sy0 >= 32768) {
        return; /* not this screen's bitmap */
    }
    WORD r[4] = {(WORD)(b->MinX - sx0), (WORD)(b->MinY - sy0), (WORD)(b->MaxX - sx0), (WORD)(b->MaxY - sy0)};
    if (r[2] < 0 || r[3] < 0 || r[0] >= (WORD)v->scanW || r[1] >= (WORD)v->scanH || r[2] < r[0] || r[3] < r[1]) {
        return;
    }
    v->IExec->Forbid();
    WORD *d = v->composeDirty;
    if (d[2] < d[0]) {
        d[0] = r[0], d[1] = r[1], d[2] = r[2], d[3] = r[3];
    } else {
        d[0] = r[0] < d[0] ? r[0] : d[0];
        d[1] = r[1] < d[1] ? r[1] : d[1];
        d[2] = r[2] > d[2] ? r[2] : d[2];
        d[3] = r[3] > d[3] ? r[3] : d[3];
    }
    v->IExec->Permit();
}

/* 1.17: is task me composing (inside a wrapped compose hook, or compose.task while the shown
   screen's hook is ours)? Their WaitBlitter calls and composites are announced by the hooks. */
int vgc_IsCompositor(struct VGC *v, struct Task *me) {
    if (v->composeWrapped && me == v->composeTask) {
        return 1;
    }
    for (int i = 0; i < MAX_COMPOSERS; i++) {
        if (v->composers[i] == me) {
            return 1;
        }
    }
    return 0;
}

/* 1.17: every composing task is listed (composing was one task: with two composing at once, the
   first to finish cleared it while the other still wrote, and the flush task sent a half
   composed screen); composing is any of them. Returns the slot taken (-1: listed already, or
   no room). */
static int composerEnter(struct VGC *v, struct Task *me) {
    int slot = -1, there = 0;
    v->IExec->Forbid();
    for (int i = 0; i < MAX_COMPOSERS; i++) {
        if (v->composers[i] == me) {
            there = 1;
        } else if (v->composers[i] == NULL && slot < 0) {
            slot = i;
        }
    }
    if (there) {
        slot = -1;
    } else if (slot >= 0) {
        v->composers[slot] = me;
    }
    v->composing = me;
    v->IExec->Permit();
    return there ? -2 : slot;
}

static void composerLeave(struct VGC *v, int slot) {
    if (slot == -2) {
        return; /* a nested call: the outer one leaves */
    }
    v->IExec->Forbid();
    if (slot >= 0) {
        v->composers[slot] = NULL;
    }
    struct Task *any = NULL;
    for (int i = 0; i < MAX_COMPOSERS && any == NULL; i++) {
        any = v->composers[i];
    }
    v->composing = any;
    v->IExec->Permit();
}

static uint32 composeHook(struct Hook *h, APTR obj, struct LayerComposeMsg *m) {
    struct Wrap *w = h->h_Data;
    struct VGC *v = g_vgc;
    struct Task *me = v->IExec->FindTask(NULL);
    int slot = composerEnter(v, me); /* its WaitBlitter calls are the compositor's: we learn the area below */
    if (m && m->Action == LCM_COMPOSE && v->asyncFlush && v->scanRes) {
        /* 1.11: the compositor is about to write into the screen, and graphics.library takes the
           soft pointer off while it writes near it. An update the board sent before (without
           waiting) may not have been read by the host yet: the host would read the screen with
           the pointer off (the pointer flickered over GL windows: whole in 70% of the host's
           pictures). Wait until the host has read it; while composing is set the flush task
           sends no new update (flush.c). */
        v->IVGPU->Wait(v->session, v->scanRes, 100);
    }
    uint32 rc = IUtility->CallHookPkt(w->orig, obj, m);
    composerLeave(v, slot);
    if (m && (m->Action == LCM_COMPOSE || m->Action == LCM_DAMAGE)) {
        /* LCM_DAMAGE: an area the compositor will compose (compose.task, soon after);
           LCM_COMPOSE: an area composed now. Both are what changes in the screen. */
        VGC_COUNT(m->Action == LCM_COMPOSE ? 17 : 18);
        note(v, w, &m->Bounds);
        /* 1.15: wake the flush task: a tick that found the compositor writing sends its update now
           (flush.c), and when timer.device answers late, this wake makes the overdue tick. 1.38:
           only then: when it waits for this compose's end, or when the pending tick is overdue
           (the time-base clock is cheap; with GetUpTime, after 8 composes without a tick);
           every compose woke it, ~500 task switches a second (review 12-13, D L3) */
        int overdue = v->tbState > 0 ? v->tickOverdueUs && vgc_UsNow() >= v->tickOverdueUs
                                     : ++v->composesSinceTick > 8;
        if (v->flushTask && v->flushSig && (v->waitCompose || overdue)) {
            v->composesSinceTick = 0;
            v->IExec->Signal(v->flushTask, v->flushSig);
        }
#ifdef VGC_TIMING
        static uint32 shown;
        if (shown < 10 && m->Bounds.MinX >= 100 && m->Bounds.MinX <= 330 && m->Bounds.MinY >= 100) {
            shown++;
            struct Layer *ol = obj;
            v->IExec->DebugPrintF("[vividus.chip] %s %ld,%ld-%ld,%ld (task %s) obj %p li %p/%p back %p; obj as layer: %ld,%ld-%ld,%ld li %p\n",
                                  m->Action == LCM_COMPOSE ? "compose" : "damage", (int32)m->Bounds.MinX,
                                  (int32)m->Bounds.MinY, (int32)m->Bounds.MaxX, (int32)m->Bounds.MaxY,
                                  me->tc_Node.ln_Name ? me->tc_Node.ln_Name : "?", obj, m->LayerInfo, w->li,
                                  m->BackBitMap, ol ? (int32)ol->bounds.MinX : -1, ol ? (int32)ol->bounds.MinY : -1,
                                  ol ? (int32)ol->bounds.MaxX : -1, ol ? (int32)ol->bounds.MaxY : -1,
                                  ol ? ol->LayerInfo : NULL);
        }
#endif
    }
    return rc;
}

static struct Wrap *findWrap(struct Layer_Info *li) {
    for (int i = 0; i < MAX_WRAPS; i++) {
        if (g_wraps[i].used && g_wraps[i].li == li) {
            return &g_wraps[i];
        }
    }
    return NULL;
}

static struct Wrap *freeWrap(void) {
    for (int i = 0; i < MAX_WRAPS; i++) {
        if (!g_wraps[i].used || g_wraps[i].gone >= 2) {
            return &g_wraps[i];
        }
    }
    return NULL;
}

/* Wraps the compose hook of every composited screen on the board that is not wrapped yet.
   Flush task, about once a second. */
void vgc_ComposeScan(struct VGC *v) {
    if (!v->composeHooks || !ready(v)) {
        return;
    }
    struct ExecIFace *IExec = v->IExec;
    for (int i = 0; i < MAX_WRAPS; i++) {
        if (g_wraps[i].used) {
            g_wraps[i].gone++;
        }
    }
    IExec->Forbid();
    v->composeTask = IExec->FindTask("compose.task"); /* composes what the hooks were told is damaged */
    IExec->Permit();
    /* Nothing below may wait while IBase is locked (Intuition's LockIBase rule: no layers calls,
       nor graphics calls that lock layers, under it). Menus and drag-select hold the screen's
       layers and bitmap and then wait for IBase: LockBitMapTags here locked the system (1.6).
       So the Layer_Info lock and the compose lock are only attempted (a busy screen is looked
       at again next scan), and only the shown screen is wrapped: SetPanning gave its bitmap,
       memory and format (GetBitMapAttr's BMA_BASEADDRESS gives 0 here). Another screen is
       wrapped when it is shown (a new pan starts a scan). */
    IExec->MutexObtain(v->stateLock);
    APTR panBm = v->panBitMap;
    uint8 *panMem = v->panMem;
    uint32 panBpp = vgc_Bpp(v->panFormat);
    uint32 panBpr = v->panWidth * panBpp;
    IExec->MutexRelease(v->stateLock);
    uint32 plain = 0;
    ULONG ib = IIntuition->LockIBase(0);
    for (struct Screen *scr = ((struct IntuitionBase *)IntuitionBase)->FirstScreen; scr; scr = scr->NextScreen) {
        struct Layer_Info *li = &scr->LayerInfo;
        struct Wrap *w = findWrap(li);
        struct Hook *cur = NULL;
        struct SignalSemaphore *lock = NULL;
        if (w) {
            w->gone = 0; /* still there (whether composited now or not) */
        }
        if (!(li->Flags & LIF_OFFSCREEN)) {
            plain |= panBm != NULL && scr->RastPort.BitMap == panBm;
            continue;
        }
        if (!IExec->AttemptSemaphore(&li->Lock)) {
            continue; /* busy (a menu, drag-select, a window being moved): next scan */
        }
        ILayers->GetLayerInfoAttrs(li, LAYERINFO_ComposeHook, &cur, LAYERINFO_ComposeLock, &lock, TAG_DONE);
        struct BitMap *bm = scr->RastPort.BitMap;
        if ((w && cur == &w->hook) || cur == NULL || bm == NULL || bm != panBm || panMem == NULL || panBpp == 0) {
            IExec->ReleaseSemaphore(&li->Lock);
            continue; /* wrapped already, nothing to wrap, or not shown: when it is shown */
        }
        APTR addr = panMem;
        uint32 bpr = panBpr;
        uint32 bpp = panBpp;
        if ((uint8 *)addr < v->mem || (uint8 *)addr >= v->mem + v->memSize) {
            IExec->ReleaseSemaphore(&li->Lock);
            continue; /* not in board memory */
        }
        if (lock && !IExec->AttemptSemaphore(lock)) {
            IExec->ReleaseSemaphore(&li->Lock);
            continue; /* the compositor is at work: next scan */
        }
        if (w == NULL) {
            w = freeWrap();
        }
        if (w) {
            w->used = 1;
            w->gone = 0;
            w->li = li;
            w->orig = cur;
            w->mem = addr;
            w->bpr = bpr;
            w->bpp = bpp;
            w->hook.h_Entry = (HOOKFUNC)composeHook;
            w->hook.h_SubEntry = NULL;
            w->hook.h_Data = w;
            ILayers->SetLayerInfoAttrs(li, LAYERINFO_ComposeHook, &w->hook, TAG_DONE);
        }
        if (lock) {
            IExec->ReleaseSemaphore(lock);
        }
        IExec->ReleaseSemaphore(&li->Lock);
        if (w) {
            IExec->DebugPrintF("[vividus.chip] compose hook of \"%s\" wrapped (bitmap %p, bpr %lu, bpp %lu)\n",
                               scr->DefaultTitle ? (char *)scr->DefaultTitle : "?", addr, bpr, bpp);
        }
    }
    IIntuition->UnlockIBase(ib);
    /* compose.task's WaitBlitter calls may be ignored only while the shown screen's hook is ours */
    uint32 shown = 0;
    for (int i = 0; i < MAX_WRAPS; i++) {
        if (g_wraps[i].used && g_wraps[i].gone == 0 && g_wraps[i].mem == v->panMem) {
            shown = 1;
        }
    }
    v->composeWrapped = shown;
    IExec->MutexObtain(v->stateLock);
    v->composePlain = plain && v->panBitMap == panBm && v->panMem == panMem; /* (still the shown one) */
    IExec->MutexRelease(v->stateLock);
}

/* the rectangles the compositor wrote since the last call: out[0] last time's area once more
   (compose.task may still have been writing it then), out[1] the new one; empty: [2] < [0].
   1.41: due 0: that area was taken less than a tick ago (the flush task looks again for an
   update it put off): shown now, and kept to be shown once more; the new one waits its turn. */
void vgc_TakeComposed(struct VGC *v, WORD out[2][4], int due) {
    WORD *a = v->composeAgain, *n = v->composeNext;
    out[0][0] = a[0], out[0][1] = a[1], out[0][2] = a[2], out[0][3] = a[3];
    if (due) {
        vgc_Unite(out[0], n); /* (its second showing is this one's next: it may have been half written) */
        a[0] = n[0], a[1] = n[1], a[2] = n[2], a[3] = n[3];
        n[0] = n[1] = 0;
        n[2] = n[3] = -1;
    }
    v->IExec->Forbid();
    WORD *d = v->composeDirty;
    WORD *r = out[1];
    r[0] = d[0], r[1] = d[1], r[2] = d[2], r[3] = d[3];
    d[0] = d[1] = 0;
    d[2] = d[3] = -1;
    v->IExec->Permit();
    vgc_Unite(due ? a : n, r);
}

/* the scan task: one scan at its start, then one per signal (vgc_ComposeScanLater) */
static void scanTask(void) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = v->IExec;
    BYTE sig = IExec->AllocSignal(-1);
    if (sig < 0) {
        IExec->DebugPrintF("[vividus.chip] compose scan: no signal\n");
        g_scanFailed = 1;
        vgc_ShareInfo(v);
        g_scanTask = NULL;
        return;
    }
    g_scanSig = 1UL << sig;
    for (;;) {
        vgc_ComposeScan(v);
        IExec->Wait(g_scanSig);
    }
}

/* Flush task: asks for a scan. Never waits (see the top of this file). */
/* 1.12: for vgc_ShareInfo */
int vgc_ComposeScanFailed(void) { return g_scanFailed; }

void vgc_ComposeScanLater(struct VGC *v) {
    if (!v->composeHooks || g_scanFailed) {
        return;
    }
    struct ExecIFace *IExec = v->IExec;
    if (g_scanTask == NULL) {
        g_scanTask = IExec->CreateTaskTags("vividus compose scan", 5, (CONST_APTR)scanTask, 32768, TAG_DONE);
        if (g_scanTask == NULL) {
            IExec->DebugPrintF("[vividus.chip] cannot start the compose scan task\n");
            g_scanFailed = 1;
            vgc_ShareInfo(v);
        }
        return; /* it scans when it starts */
    }
    if (g_scanSig) {
        IExec->Signal(g_scanTask, g_scanSig);
    }
}
