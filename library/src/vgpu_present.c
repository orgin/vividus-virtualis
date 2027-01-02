/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_present.c -- part of vividus.library, included by vgpu.c (see there): presents (1.5 path): the present bitmap, the transfer into it, presenting tasks, the display share, the helper task. */

/* virgl format with the same bytes as an AmigaOS pixel format (see the probe, stage 4) */
static uint32 virglFormatOf(uint32 pixf) {
    switch (pixf) {
    case PIXF_B8G8R8A8: return 1;  /* B8G8R8A8_UNORM */
    case PIXF_A8R8G8B8: return 3;  /* A8R8G8B8_UNORM */
    case PIXF_R5G6B5PC: return 7;  /* B5G6R5_UNORM */
    case PIXF_R8G8B8A8: return 67; /* R8G8B8A8_UNORM */
    case PIXF_A8B8G8R8: return 121; /* A8B8G8R8_UNORM */
    case PIXF_CLUT: return 64;      /* R8_UNORM: pens (1.36, presentClut) */
    }
    return 0;
}

/* Makes sure the session's present bitmap (a friend of dbm, locked to the board) or, where the
   board cannot lock one, its RAM copy holds at least bw x bh (it only grows) in pixel format
   pixf. 1.20: mutex NOT held (graphics.library calls, see presentPrepare); made again for another
   pixel format (a 16-bit window after a 32-bit one: the old bitmap's rows were too short). */
static int presentAlloc(struct VGPUSession *s, struct BitMap *dbm, uint32 pixf, uint32 bw, uint32 bh) {
    int ram = s->presentRam != NULL || base->ramOnly; /* this session already found the board path missing */
    int other = s->presentAllocPixf != pixf;
    if ((s->presentBm == NULL && s->presentRam == NULL) || s->presentW < bw || s->presentH < bh || other) {
        if (other) {
            s->presentW = s->presentH = 0; /* sized for this format alone */
            ram = base->ramOnly;            /* the board path is tried again for it */
        }
        if (s->presentLock) {
            IGraphics->UnlockBitMapFromBoard(s->presentLock, TRUE);
            s->presentLock = NULL;
        }
        if (s->presentBm) {
            IGraphics->FreeBitMap(s->presentBm);
            s->presentBm = NULL;
        }
        if (s->presentRam) {
            IExec->FreeVec(s->presentRam);
            s->presentRam = NULL;
        }
        uint32 w = bw > s->presentW ? bw : s->presentW;
        uint32 h = bh > s->presentH ? bh : s->presentH;
        APTR addr = NULL;
        uint32 bpr = 0, lpf = 0;
        if (!ram) {
            s->presentBm = IGraphics->AllocBitMapTags(w, h, IGraphics->GetBitMapAttr(dbm, BMA_DEPTH),
                                                      BMATags_Friend, dbm, BMATags_Displayable, TRUE, TAG_DONE);
            if (s->presentBm) {
                s->presentLock = IGraphics->LockBitMapToBoardTags(s->presentBm, 0, LBM_BaseAddress, &addr,
                                                                  LBM_BytesPerRow, &bpr, LBM_PixelFormat, &lpf,
                                                                  TAG_DONE);
                if (s->presentLock == NULL) {
                    IGraphics->FreeBitMap(s->presentBm);
                    s->presentBm = NULL;
                } else {
                    /* the board's memory may be system RAM (vividus.chip), where the CPU
                       address is not the physical one: the DMA address comes from StartDMA
                       then. Video memory on a PCI card (sm501, Radeon) is mapped 1:1. */
                    uint32 p = physOf(addr, bpr * h, 0);
                    if (p) {
                        addr = (APTR)p;
                    }
                }
            }
        }
        if (s->presentBm == NULL) {
            /* no bitmap locked to the board (some board drivers cannot): through RAM */
            uint32 bpp = IGraphics->GetBitMapAttr(dbm, BMA_BYTESPERPIXEL);
            bpr = (w * bpp + 15) & ~15U;
            s->presentRam = IExec->AllocVecTags(bpr * h, AVT_Type, MEMF_SHARED, AVT_Lock, TRUE,
                                                AVT_Contiguous, TRUE, AVT_Alignment, 4096, TAG_DONE);
            addr = s->presentRam ? (APTR)physOf(s->presentRam, bpr * h, 0) : NULL;
            if (addr == NULL) {
                if (s->presentRam) {
                    IExec->FreeVec(s->presentRam);
                    s->presentRam = NULL;
                }
                s->presentW = s->presentH = 0;
                return VGPU_ERR_NOMEM;
            }
            if (!ram) {
                LOG(1, "present: no bitmap locked to the board on this screen (pixel format %lu): presenting through RAM\n",
                    pixf);
            }
        }
        s->presentW = w;
        s->presentH = h;
        s->presentAddr = (uint32)addr;
        s->presentBpr = bpr;
        s->presentAllocPixf = pixf;
    }
    return VGPU_OK;
}

/* 1.20: the present bitmap for a present of box into rp, made before the mutex is taken: freeing
   or allocating a bitmap reaches the display driver (FreeCardMem waits for its GPU work, which
   waits for this library) while graphics.library holds its own locks: under the mutex that
   could deadlock with a task that holds such a lock and waits for the mutex. The session's
   asynchronous present must be finished (else BUSY: the helper still reads the bitmap). */
static int presentPrepare(struct VGPUSession *s, uint32 handle, const struct VGPUBox *box, struct RastPort *rp) {
    if (IGraphics == NULL) {
        return VGPU_ERR_INVALID; /* boot, before graphics.library */
    }
    if (rp == NULL || rp->BitMap == NULL || box->w == 0 || box->h == 0) {
        return VGPU_ERR_INVALID;
    }
    if (s->pending) {
        return VGPU_ERR_BUSY;
    }
    uint32 pixf = IGraphics->GetBitMapAttr(rp->BitMap, BMA_PIXELFORMAT);
    IExec->MutexObtain(base->mutex);
    struct Res *r = findRes(s, handle);
    uint32 fmt = r ? r->p.format : 0;
    if (r && virglFormatOf(pixf) != fmt) {
        base->formatRefused++;
    }
    IExec->MutexRelease(base->mutex);
    if (r == NULL) {
        return VGPU_ERR_INVALID;
    }
    if (virglFormatOf(pixf) != fmt) {
        return VGPU_ERR_FORMAT;
    }
    return presentAlloc(s, rp->BitMap, pixf, box->w, box->h);
}

/* Builds the commands of a present (mutex held): the resource's backing is swapped for the
   present bitmap's video memory for one transfer (video memory is mapped 1:1 on AmigaOne: CPU
   address = PCI address). No waiting for the resource's fences: the host handles the queue in
   order, so drawing submitted earlier comes first, and the readback makes the host GPU finish it.
   The bitmap was made by presentPrepare (1.20; it was allocated here, under the mutex). */
static int presentBuild(struct VGPUSession *s, uint32 ctx, uint32 handle, const struct VGPUBox *box,
                        struct RastPort *rp, struct Req **q, int *nOut) {
    *nOut = 0;
    struct Res *r = findRes(s, handle);
    if (r == NULL || rp == NULL || rp->BitMap == NULL || box->w == 0 || box->h == 0) {
        return VGPU_ERR_INVALID;
    }
    struct BitMap *dbm = rp->BitMap;
    uint32 pixf = IGraphics->GetBitMapAttr(dbm, BMA_PIXELFORMAT);
    if (virglFormatOf(pixf) != r->p.format) {
        base->formatRefused++;
        return VGPU_ERR_FORMAT;
    }
    /* 1.20: made by presentPrepare, without the mutex */
    if ((s->presentBm == NULL && s->presentRam == NULL) || s->presentW < box->w || s->presentH < box->h ||
        s->presentAllocPixf != pixf) {
        return VGPU_ERR_INVALID;
    }
    s->presentPixf = pixf;
    uint32 bpr = s->presentBpr;
    struct DMAEntry vram = {(APTR)s->presentAddr, bpr * box->h};
    int n = 0;
    uint8 req[HDR + 48];
    swapIn(q, &n, r, &vram, 1);
    header(req, CMD_TRANSFER_FROM_HOST_3D, ctx);
    const uint32 b[6] = {box->x, box->y, 0, box->w, box->h, 1};
    for (int i = 0; i < 6; i++) {
        put32(req + HDR + 4 * i, b[i]);
    }
    put64(req + HDR + 24, 0);
    put32(req + HDR + 32, r->id);
    put32(req + HDR + 36, 0);
    put32(req + HDR + 40, bpr);
    put32(req + HDR + 44, 0);
    q[n++] = plainReq(req, HDR + 48);
    swapOut(q, &n, r);
    *nOut = n;
    return VGPU_OK;
}

/* Puts a present the host has finished on the RastPort: a blit from the bitmap locked to the
   board, or (1.4) a WritePixelArray from the RAM copy, in the screen's own pixel format. */
static void putTransfer(uint8 *req, uint32 type, uint32 ctx, uint32 id, uint32 x, uint32 y, uint32 w, uint32 h,
                        uint64 offset, uint32 stride);

/* 1.6: task me presents (share.presenting: the display driver's WaitBlitter calls from it are
   the library's). 1.20: every presenting task in share.presenters (two GL programs presenting
   at once overwrote each other's mark), bit 0 set for a blit through graphics.library
   (presentShow), whose WaitBlitter calls must still wait for the board's GPU work;
   share.presenting stays one of them, for drivers before 1.17. */
#define PRESENTERS (sizeof(base->share.presenters) / sizeof(base->share.presenters[0]))
/* 1.28: a slot taken longer ago than this is a present that never ended: its task died in it (a
   crash) and its slot kept share.presenting set for good while other programs presented: the
   display froze (review 12-13, B M2). Longer than a live present's waits (PRESENT_WAIT_MS, the
   host's fence wait; on a stalled host a present's command can wait CMD_TIMEOUT_MS, and dropping
   such a live one's slot only costs the driver a WaitBlitter that waits and a full update).
   Forbid held: drops such slots, and presenting with them. */
#define PRESENT_STALE_US 2500000
static void dropStalePresenters(uint64 now) {
    for (uint32 i = 0; i < PRESENTERS; i++) {
        uint32 p = base->share.presenters[i];
        if (p && now > base->presentersSince[i] && now - base->presentersSince[i] > PRESENT_STALE_US) {
            base->share.presenters[i] = 0;
            base->presentersDropped++;
            if (base->share.presenting == (struct Task *)(p & ~1u)) {
                base->share.presenting = NULL;
            }
        }
    }
    if (base->share.presenting == NULL) {
        for (uint32 i = 0; i < PRESENTERS; i++) {
            if (base->share.presenters[i]) {
                base->share.presenting = (struct Task *)(base->share.presenters[i] & ~1u);
                break;
            }
        }
    }
}

static void presentingBegin(struct Task *me, int blit) {
    uint64 now = usNow();
    IExec->Forbid();
    dropStalePresenters(now);
    for (uint32 i = 0; i < PRESENTERS; i++) {
        if (base->share.presenters[i] == 0) {
            base->share.presenters[i] = (uint32)me | (blit ? 1 : 0);
            base->presentersSince[i] = now;
            break;
        }
    }
    base->share.presenting = me;
    base->share.presentingSerial++; /* 1.28: the driver sees presents go on (a dead one: no change) */
    IExec->Permit();
}

/* 1.6: the present by task me has ended; 1.7: wakes the display driver if its update waits for
   the last present to end. */
static void presentingDone(struct Task *me) {
    uint64 now = usNow();
    IExec->Forbid();
    dropStalePresenters(now);
    int found = 0;
    struct Task *other = NULL;
    for (uint32 i = 0; i < PRESENTERS; i++) {
        uint32 p = base->share.presenters[i];
        if (!found && (p & ~1u) == (uint32)me) {
            base->share.presenters[i] = 0;
            found = 1;
        } else if (p) {
            other = (struct Task *)(p & ~1u);
        }
    }
    if (!found && base->share.presenting != me) {
        IExec->Permit();
        return;
    }
    if (base->share.presenting == me || other == NULL) {
        base->share.presenting = other;
    }
    base->share.presentingSerial++;
    struct Task *t = base->share.driverTask;
    int wake = base->share.presenting == NULL && base->share.driverWaiting && t;
    if (wake) {
        base->share.driverWaiting = 0;
    }
    IExec->Permit();
    if (wake) {
        IExec->Signal(t, base->share.driverSignal);
    }
}

/* 1.7: adds a rectangle of scanout 0 (inclusive, clipped) to what the display driver shows
   with its next update (VGPUDisplayShare.dirty). */
static void shareDirty(int32 x0, int32 y0, int32 x1, int32 y1) {
    if (x0 > x1 || y0 > y1) {
        return;
    }
    volatile WORD *d = base->share.dirty;
    IExec->Forbid();
    if (d[2] < d[0]) {
        d[0] = x0, d[1] = y0, d[2] = x1, d[3] = y1;
    } else {
        d[0] = x0 < d[0] ? x0 : d[0];
        d[1] = y0 < d[1] ? y0 : d[1];
        d[2] = x1 > d[2] ? x1 : d[2];
        d[3] = y1 > d[3] ? y1 : d[3];
    }
    IExec->Permit();
}

/* 1.34: called after presentingBegin (the driver begins no update from then on) and before anything
   takes the soft pointer off the screen, which both locking its bitmap and drawing into it do: waits
   until the driver's update that is being made or on its way has been shown. The host reads the screen
   for that update, and showed pictures without the pointer. At most SCAN_WAIT_MS for each half: a
   stalled host does not stop the program. Mutex NOT held. */
#define SCAN_WAIT_MS 100
static int updateMade(void *a) { return base->share.updating == 0; }
static int scanShown(void *a) { return base->scanFlight <= 0; }
static void waitScanShown(void) {
    /* in this order: the driver's update is counted in scanFlight before updating is cleared */
    if (updateMade(NULL) && scanShown(NULL)) {
        return;
    }
    int ok = waitUntil(updateMade, NULL, 0, SCAN_WAIT_MS); /* (nearly always over: the driver's task runs first) */
    BYTE sig = IExec->AllocSignal(-1);
    int slot = -1;
    if (sig >= 0) {
        IExec->Disable();
        for (int i = 0; i < MAX_WAITERS && slot < 0; i++) {
            if (base->waitTask[i] == NULL) {
                slot = i;
                base->waitMask[i] = 1UL << sig;
                base->waitTask[i] = IExec->FindTask(NULL);
            }
        }
        IExec->Enable();
    }
    ok &= waitUntil(scanShown, NULL, slot >= 0 ? 1UL << sig : 0, SCAN_WAIT_MS);
    if (slot >= 0) {
        IExec->Disable();
        base->waitTask[slot] = NULL;
        IExec->Enable();
    }
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    if (!ok && base->scanLate++ < 3) {
        LOG(1, "present: the display update before it was not shown within %ld ms\n", (int32)SCAN_WAIT_MS);
    }
}

/* 1.6: on vividus.chip's screen (the one on scanout 0), a rectangle of the screen bitmap
   (bitmap coordinates, inclusive) that the caller just changed. The caller has set
   share.presenting, so the board does not upload the whole screen for it; 1.7: the
   rectangle goes to share.dirty for the board's next update (a transfer and a flush per GL
   frame cost the host as much as the frame). Mutex NOT held. */
static void scanoutUpdate(struct RastPort *rp, int32 x0, int32 y0, int32 x1, int32 y1) {
    if (base->scanRes == NULL || rp->BitMap == NULL || (base->directMode & 1)) {
        return;
    }
    APTR addr = NULL;
    uint32 bpr = 0, lpf = 0;
    APTR bml = IGraphics->LockBitMapTags(rp->BitMap, LBM_BaseAddress, &addr, LBM_BytesPerRow, &bpr, LBM_PixelFormat,
                                         &lpf, TAG_DONE);
    if (bml == NULL) {
        return;
    }
    uint32 bmH = IGraphics->GetBitMapAttr(rp->BitMap, BMA_HEIGHT);
    IGraphics->UnlockBitMap(bml); /* only its place was needed: the screen bitmap does not move */
    uint32 bpp = lpf == PIXF_R5G6B5PC ? 2 : 4;
    uint8 *a = addr;
    IExec->MutexObtain(base->mutex);
    struct Res *sc = base->scanRes;
    if (sc && sc->backing && (lpf == PIXF_A8R8G8B8 || lpf == PIXF_R5G6B5PC) && sc->backing >= a &&
        sc->backing < a + bpr * bmH) {
        uint32 off = (uint32)(sc->backing - a);
        int32 sy0 = off / bpr, sx0 = (off % bpr) / bpp;
        x0 -= sx0;
        x1 -= sx0;
        y0 -= sy0;
        y1 -= sy0;
        x0 = x0 > 0 ? x0 : 0;
        y0 = y0 > 0 ? y0 : 0;
        x1 = x1 < (int32)sc->p.width - 1 ? x1 : (int32)sc->p.width - 1;
        y1 = y1 < (int32)sc->p.height - 1 ? y1 : (int32)sc->p.height - 1;
        shareDirty(x0, y0, x1, y1);
    }
    IExec->MutexRelease(base->mutex);
}

/* Puts a present the host has finished on the RastPort: a blit from the bitmap locked to the
   board, or (1.4) a WritePixelArray from the RAM copy, in the screen's own pixel format.
   graphics.library does the rest: layers, compositing, the soft pointer. 1.6: on
   vividus.chip's screen the changed rectangle goes to the board's next update. */
static void presentShow(struct VGPUSession *s, struct RastPort *rp, int32 dx, int32 dy, uint32 w, uint32 h) {
    struct Task *me = IExec->FindTask(NULL);
    int pens = s->presentRam && s->presentPixf == PIXF_CLUT; /* 1.36: drawn by the CPU: the driver sees to it, as to all drawing */
    int ours = base->scanRes != NULL && !pens;
    if (ours) {
        presentingBegin(me, 1); /* this blit's WaitBlitter calls are ours (not drawing to upload) */
        struct Layer *l = rp->Layer;
        if (l == NULL || !((l->Flags & LAYEROFFSCREEN) || (l->LayerInfo && (l->LayerInfo->Flags & LIF_OFFSCREEN)))) {
            waitScanShown(); /* (a composited window's pixels go into its own bitmap, not into the screen) */
        }
    }
    if (s->presentRam) {
        if (base->cacheOps) {
            IExec->CacheClearE(s->presentRam, s->presentBpr * h, CACRF_InvalidateD);
        }
        if (pens) {
            int32 x0 = dx < 0 ? -dx : 0, y0 = dy < 0 ? -dy : 0; /* (its coordinates are unsigned) */
            if (x0 < (int32)w && y0 < (int32)h) {
                IGraphics->WriteChunkyPixels(rp, dx + x0, dy + y0, dx + w - 1, dy + h - 1,
                                             (uint8 *)s->presentRam + y0 * s->presentBpr + x0, s->presentBpr);
            }
        } else {
            IGraphics->WritePixelArray(s->presentRam, 0, 0, s->presentBpr, s->presentPixf, rp, dx, dy, w, h);
        }
        base->showRam++;
    } else {
        IGraphics->BltBitMapRastPort(s->presentBm, 0, 0, rp, dx, dy, w, h, 0xC0);
        base->showBoard++;
    }
    if (ours) {
        struct Layer *l = rp->Layer;
        int32 x0 = dx, y0 = dy, x1 = dx + (int32)w - 1, y1 = dy + (int32)h - 1;
        if (l) {
            x0 += l->bounds.MinX;
            x1 += l->bounds.MinX;
            y0 += l->bounds.MinY;
            y1 += l->bounds.MinY;
            x0 = x0 > l->bounds.MinX ? x0 : l->bounds.MinX;
            y0 = y0 > l->bounds.MinY ? y0 : l->bounds.MinY;
            x1 = x1 < l->bounds.MaxX ? x1 : l->bounds.MaxX;
            y1 = y1 < l->bounds.MaxY ? y1 : l->bounds.MaxY;
        }
        if (x0 <= x1 && y0 <= y1) {
            scanoutUpdate(rp, x0, y0, x1, y1);
        }
        presentingDone(me);
    }
}

static int presentIdle(void *a) { return !((struct VGPUSession *)a)->pending; }

static int presentIdleAll(void *a) {
    struct VGPUSession *s = a;
    return !s->pending && !s->dmgPending && !s->dmgBusy;
}

/* Waits until the session's asynchronous present (if any) has been shown, with all: also its
   GPU present's damage call (1.18). 1.20: at most timeoutMs (< 0: no limit); FALSE when it is
   still pending then (a program that presents again while it holds the screen's Layer_Info, in
   BeginRefresh: the helper needs that lock to show the earlier picture). Mutex NOT held. */
static int presentFinishOf(struct VGPUSession *s, int all, int32 timeoutMs) {
    IExec->MutexObtain(base->mutex);
    if (all ? presentIdleAll(s) : presentIdle(s)) {
        IExec->MutexRelease(base->mutex);
        return 1;
    }
    BYTE sig = IExec->AllocSignal(-1);
    s->finTask = IExec->FindTask(NULL);
    s->finMask = sig >= 0 ? 1UL << sig : 0;
    if (s->finMask) {
        IExec->SetSignal(0, s->finMask);
    }
    IExec->MutexRelease(base->mutex);
    uint64 tw = usNow();
    int idle = waitUntil(all ? presentIdleAll : presentIdle, s, s->finMask, timeoutMs);
    IExec->MutexObtain(base->mutex);
    base->sumFinishWait += usNow() - tw;
    s->finTask = NULL;
    s->finMask = 0;
    IExec->MutexRelease(base->mutex);
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    if (!idle) {
        LOG(1, "present: the previous picture is not shown after %ld ms: this one is dropped\n", timeoutMs);
    }
    return idle;
}

#define PRESENT_WAIT_MS 2000 /* 1.20: a present waits this long at most for the previous one */

/* The layer an asynchronous present goes to, if it still exists: its screen is still open and
   the layer is still in the screen's list. On success the screen's Layer_Info is locked (no
   window can close until it is unlocked) and returned. A window closed before its last picture
   was shown is simply skipped. */
static struct Layer_Info *lockLiveLayerOf(struct Screen *scr, struct Layer *layer) {
    /* 1.28: the Layer_Info lock is attempted while IBase is still held, so the screen cannot close
       between the check and the lock (it could, between UnlockIBase and LockLayerInfo; review
       12-13, B L9). An attempt never waits, so the lock order (Layer_Info before IBase) cannot
       deadlock; vividus.chip's compose scan does the same (and releases it as here). A busy
       lock: again a tick later, for up to PRESENT_WAIT_MS, then the picture is dropped as for a
       closed window. Only the helper comes here, so no program's present waits for it. */
    for (uint32 waited = 0;; waited += 20) {
        int open = 0, locked = 0;
        uint32 ib = IIntuition->LockIBase(0);
        for (struct Screen *x = ((struct IntuitionBase *)IntuitionBase)->FirstScreen; x; x = x->NextScreen) {
            if (x == scr) {
                open = 1;
                break;
            }
        }
        struct Layer_Info *li = &scr->LayerInfo;
        if (open) {
            locked = IExec->AttemptSemaphore(&li->Lock);
        }
        IIntuition->UnlockIBase(ib);
        if (!open) {
            return NULL;
        }
        if (locked) {
            for (struct Layer *l = li->top_layer; l; l = l->back) {
                if (l == layer) {
                    return li;
                }
            }
            IExec->ReleaseSemaphore(&li->Lock);
            return NULL;
        }
        if (waited >= PRESENT_WAIT_MS) {
            return NULL;
        }
        sleepTick();
    }
}

/* 1.28: lockLiveLayerOf's lock (taken with AttemptSemaphore) */
static void unlockLiveLayer(struct Layer_Info *li) { IExec->ReleaseSemaphore(&li->Lock); }

static struct Layer_Info *lockLiveLayer(struct VGPUSession *s) { return lockLiveLayerOf(s->pScreen, s->pLayer); }

/* 1.18 (helper task, mutex NOT held): the damage call of a session's last GPU present, once
   the host GPU has written the frame. Under the screen's Layer_Info lock and the layer's lock,
   and only while the window and its off-screen bitmap are the ones the frame went to (a closed
   or resized window: dropped, its next picture follows). The place is taken from the layer
   now (a window moved since). */
static void damageComplete(struct VGPUSession *s, int i) {
    IExec->MutexObtain(base->mutex);
    struct DmgCall *c = &s->dmg[i];
    struct Layer *l = c->layer;
    struct Screen *scr = c->scr;
    struct BitMap *bm = c->obm;
    int32 dx = c->dx, dy = c->dy;
    uint32 w = c->w, h = c->h;
    uint64 f = c->fence;
    s->dmgBusy = 1;
    c->pending = 0;
    s->dmgPending--;
    c->last = usNow(); /* 1.22: this window's next one damageGap() from now at the earliest */
    IExec->MutexRelease(base->mutex);
    if (f) {
        waitFence(f, 2000); /* no lock held meanwhile */
    }
    int done = 0;
    struct Layer_Info *li = lockLiveLayerOf(scr, l);
    if (li) {
        ILayers->LockLayer(0, l);
        struct Rectangle ob = {0, 0, -1, -1};
        struct BitMap *obm = ILayers->GetOffScreenLayerBitMap(l, NULL, &ob);
        struct Hook *hook = NULL;
        ILayers->GetLayerInfoAttrs(li, LAYERINFO_ComposeHook, &hook, TAG_DONE);
        int32 x0 = l->bounds.MinX + dx, y0 = l->bounds.MinY + dy;
        int32 x1 = x0 + (int32)w - 1, y1 = y0 + (int32)h - 1;
        x1 = x1 < l->bounds.MaxX ? x1 : l->bounds.MaxX;
        y1 = y1 < l->bounds.MaxY ? y1 : l->bounds.MaxY;
        if (obm == bm && hook && x0 <= x1 && y0 <= y1) {
            struct LayerComposeMsg m;
            m.Action = LCM_DAMAGE;
            m.LayerInfo = li;
            m.BackBitMap = NULL;
            m.Bounds.MinX = x0;
            m.Bounds.MinY = y0;
            m.Bounds.MaxX = x1;
            m.Bounds.MaxY = y1;
            IUtility->CallHookPkt(hook, l, &m);
            done = 1;
        }
        ILayers->UnlockLayer(l);
        unlockLiveLayer(li);
    }
    IExec->MutexObtain(base->mutex);
    if (done) {
        base->damagesDeferred++;
    } else {
        base->damagesDropped++;
    }
    s->dmgBusy = 0;
    struct Task *t = s->finTask;
    uint32 m = s->finMask;
    IExec->MutexRelease(base->mutex);
    if (t && m) {
        IExec->Signal(t, m);
    }
}

/* The helper: completes a session's queued present (helper task, mutex NOT held). */
static void presentComplete(struct VGPUSession *s) {
    IExec->MutexObtain(base->mutex);
    int rc = batchFinish(s->pq, s->pn, s->plast, s->prc);
    uint64 tAns = usNow();
    base->sumAnswer += tAns - base->tQueued;
    IExec->MutexRelease(base->mutex);
    if (rc == VGPU_OK) {
        struct Layer_Info *li = lockLiveLayer(s);
        if (li) {
            presentShow(s, s->pLayer->rp, s->pdx, s->pdy, s->pw, s->ph);
            unlockLiveLayer(li);
        } else {
            base->asyncDropped++;
            LOG(2, "present: window gone, picture dropped\n");
        }
    }
    IExec->MutexObtain(base->mutex);
    base->sumBlit += usNow() - tAns;
    if (++base->nTimed == 100) {
        LOG(2, "async presents (avg of 100): queue %lu us, answer after %lu us, blit %lu us, caller waited %lu us\n",
            (uint32)(base->sumQueue / 100), (uint32)(base->sumAnswer / 100), (uint32)(base->sumBlit / 100),
            (uint32)(base->sumFinishWait / 100));
        base->nTimed = 0;
        base->sumQueue = base->sumAnswer = base->sumBlit = base->sumFinishWait = 0;
    }
    struct Task *t = s->finTask;
    uint32 m = s->finMask;
    s->pending = 0; /* from here on the session may go away */
    IExec->MutexRelease(base->mutex);
    if (t && m) {
        IExec->Signal(t, m);
    }
}

/* 1.22: the least time between a window's deferred damage calls: three quarters of the time
   the display driver takes per picture it sends to the host (vividus.chip 1.20: share.refreshUs;
   60 Hz when it does not say), so a program that presents once a display frame is never held
   back by the jitter of its presents, and one that presents faster has its window copied into
   the screen about as often as the host is shown it (not for every frame).
   ENV:Vividus/ComposeHz overrides it (0: no limit). */
static uint32 damageGap(void) {
    if (base->damageGapSet) {
        return base->damageGapUs;
    }
    uint32 r = base->share.refreshUs;
    if (r < 2000 || r > 100000) {
        r = 16667;
    }
    return r - r / 4;
}

/* 1.22 (helper task, mutex NOT held): sleeps until untilUs (usNow), a new job (helperNew) or
   the stop signal. No nudges: nothing is waited for on the device. */
static void helperSleep(uint64 untilUs) {
    uint64 now = usNow();
    if (untilUs <= now) {
        return;
    }
    uint64 d = untilUs - now;
    if (d > 100000) {
        d = 100000;
    }
    struct TimerSlot *ts = timerGet();
    BYTE tbit = IExec->AllocSignal(-1);
    if (ts == NULL || tbit < 0) {
        if (ts) {
            timerPut(ts);
        }
        if (tbit >= 0) {
            IExec->FreeSignal(tbit);
        }
        sleepTick(); /* no timer: one tick */
        return;
    }
    struct TimeRequest *tr = ts->tr;
    struct MsgPort *port = ts->port;
    port->mp_SigTask = IExec->FindTask(NULL);
    port->mp_SigBit = tbit;
    port->mp_Flags = PA_SIGNAL;
    const uint32 tsig = 1UL << tbit;
    tr->Request.io_Command = TR_ADDREQUEST;
    tr->Time.Seconds = (uint32)(d / 1000000);
    tr->Time.Microseconds = (uint32)(d % 1000000);
    IExec->SendIO((struct IORequest *)tr);
    uint32 got = IExec->Wait(tsig | base->helperNew | SIGBREAKF_CTRL_C);
    if (!IExec->CheckIO((struct IORequest *)tr)) {
        IExec->AbortIO((struct IORequest *)tr);
    }
    IExec->WaitIO((struct IORequest *)tr);
    port->mp_Flags = PA_IGNORE;
    port->mp_SigTask = NULL;
    IExec->SetSignal(0, tsig);
    IExec->FreeSignal(tbit);
    timerPut(ts);
    if (got & SIGBREAKF_CTRL_C) {
        IExec->SetSignal(SIGBREAKF_CTRL_C, SIGBREAKF_CTRL_C); /* for the outer loop's Wait */
    }
}

static int32 helperMain(STRPTR args, int32 len, struct ExecBase *sysBase) {
    BYTE a = IExec->AllocSignal(-1), b = IExec->AllocSignal(-1);
    base->helperNew = a >= 0 ? 1UL << a : 0;
    base->helperDone = b >= 0 ? 1UL << b : 0;
    IExec->Signal(base->helperAckTask, base->helperAckMask); /* started */
    while (!base->helperStop) {
        IExec->Wait(base->helperNew | SIGBREAKF_CTRL_C);
        while (!base->helperStop) {
            struct VGPUSession *s = NULL;
            IExec->MutexObtain(base->mutex);
            int dmg = 0, di = 0;
            uint64 now = usNow(), due = 0;
            for (struct MinNode *m = base->sessions.mlh_Head; m->mln_Succ; m = m->mln_Succ) {
                struct VGPUSession *x = (struct VGPUSession *)m;
                if (x->pending) {
                    s = x;
                    dmg = 0;
                    break;
                }
                if (x->dmgPending && s == NULL) {
                    /* 1.22: at most one damage call per damageGap() for each window */
                    uint32 gap = damageGap();
                    int n = (int)(sizeof(x->dmg) / sizeof(x->dmg[0]));
                    for (int k = 0; k < n && s == NULL; k++) { /* round robin: no window starves */
                        int i = (int)((x->dmgNext + k) % n);
                        struct DmgCall *c = &x->dmg[i];
                        uint64 at = gap && c->last ? c->last + gap : 0;
                        if (!c->pending) {
                            continue;
                        } else if (at <= now) {
                            s = x;
                            dmg = 1;
                            di = i;
                            x->dmgNext = (uint32)(i + 1) % n;
                        } else if (due == 0 || at < due) {
                            due = at;
                        }
                    }
                }
            }
            IExec->MutexRelease(base->mutex);
            if (s) {
                if (dmg) {
                    damageComplete(s, di);
                } else {
                    presentComplete(s);
                }
            } else if (due) {
                helperSleep(due); /* or until the next job */
            } else {
                break;
            }
        }
    }
    if (a >= 0) {
        IExec->FreeSignal(a);
    }
    if (b >= 0) {
        IExec->FreeSignal(b);
    }
    IExec->Forbid(); /* the stopper may unload the library once signalled: leave under Forbid */
    IExec->Signal(base->helperAckTask, base->helperAckMask);
    return 0;
}

/* Starts the helper if it is not running. Mutex held (1.28: released while it waits for the new
   helper's start: callers read their state again after). */
static int helperStart(void) {
    /* 1.20: an old helper still on its way out (helperStopNow): a new one only after it has gone
       (resetting helperStop meanwhile kept the old one running, and its stopper waited forever) */
    while (base->helperStopping || base->helperStarting) {
        IExec->MutexRelease(base->mutex);
        sleepTick();
        IExec->MutexObtain(base->mutex);
    }
    if (base->helper) {
        return 1;
    }
    lateLibs();
    if (IDOS == NULL) {
        return 0; /* before DOS: synchronous presents */
    }
    BYTE sig = IExec->AllocSignal(-1);
    if (sig < 0) {
        return 0;
    }
    base->helperStop = 0;
    base->helperAckTask = IExec->FindTask(NULL);
    base->helperAckMask = 1UL << sig;
    IExec->SetSignal(0, base->helperAckMask);
    struct Process *p = IDOS->CreateNewProcTags(NP_Entry, helperMain, NP_Name, "vividus present", NP_Priority, 1,
                                                NP_Child, FALSE, NP_StackSize, 16384, NP_Input, ZERO, NP_Output,
                                                ZERO, NP_CloseInput, FALSE, NP_CloseOutput, FALSE, TAG_DONE);
    if (p) {
        /* 1.28: its start is waited for without the mutex (the flush task and the compositor's
           m_Wait in the compose hook blocked on it meanwhile; review 12-13, B L8); other callers
           wait for helperStarting above. The caller's state may have changed meanwhile. */
        base->helperStarting = 1;
        IExec->MutexRelease(base->mutex);
        IExec->Wait(base->helperAckMask);
        IExec->MutexObtain(base->mutex);
        base->helperStarting = 0;
        base->helper = (struct Task *)p;
    }
    IExec->FreeSignal(sig);
    return p != NULL && base->helperNew && base->helperDone;
}

/* Stops the helper (mutex NOT held; no sessions left, so nothing is pending). */
static void helperStopNow(void) {
    IExec->MutexObtain(base->mutex);
    struct Task *h = base->helper;
    if (h == NULL || base->sessions.mlh_Head->mln_Succ != NULL) { /* sessions left */
        IExec->MutexRelease(base->mutex);
        return;
    }
    if (base->helperStopping) {
        IExec->MutexRelease(base->mutex);
        return; /* another task stops it */
    }
    BYTE sig = IExec->AllocSignal(-1);
    base->helperAckTask = IExec->FindTask(NULL);
    base->helperAckMask = sig >= 0 ? 1UL << sig : SIGBREAKF_CTRL_F;
    IExec->SetSignal(0, base->helperAckMask);
    base->helperStop = 1;
    base->helperStopping = 1; /* helperStart waits until it has gone (1.20) */
    IExec->Signal(h, SIGBREAKF_CTRL_C);
    IExec->MutexRelease(base->mutex);
    IExec->Wait(base->helperAckMask);
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    /* without the mutex: helperStart may be waiting for this while its caller holds it */
    IExec->Forbid();
    base->helper = NULL;
    base->helperStop = 0;
    base->helperStopping = 0;
    IExec->Permit();
}
