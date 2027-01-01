/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_direct.c -- part of vividus.library, included by vgpu.c (see there): the direct present (1.6): straight into the screen bitmap. */

/* 1.6: present straight into the screen, for windows on vividus.chip's screen (the one on
   scanout 0, whose resource is backed by the screen bitmap itself).

   With the window's layer and the screen bitmap locked, the host writes the frame into each
   visible ClipRect of the window (TRANSFER_FROM_HOST_3D with the screen rows as the
   resource's backing for the moment): no CPU copy. The soft pointer is the exception:
   graphics.library draws it into the screen and keeps the pixels under it, which the host's write
   does not know. So after the write, the pointer's square (the display driver's bi->MouseRect,
   via VGPUDisplayShare) is copied out of the screen and put back with WritePixelArray, which
   leaves the pointer drawn on top of the new pixels. No extra host command. From the bitmap lock,
   which takes the pointer off the screen (up to 1.33 this said it did not), to there the host must
   not read the screen: waitScanShown.

   The same rectangles go to VGPUDisplayShare.dirty (1.35: before the pointer's repair; the board
   takes them once the present has ended): the board copies them into the scanout and flushes with
   its next update (1.7; a flush per frame cost the host as much as
   the frame), without a full-screen upload.

   Synchronous up to the host's answer for the frame: the locks are held until the host has
   written (a window moved in between would get the picture at its old place).
   Returns DIRECT_NO when this present cannot go this way (other boards, superbitmap windows,
   obscured parts kept in backing-store bitmaps, too many pieces): the caller then does the
   1.5 present. Mutex NOT held on entry. */
#define DIRECT_NO 1
#define DAMAGE_DEFERRED 0x7fff0001 /* presentOffscreen: the helper makes the damage call */
#define DIRECT_MAX 32

struct DRect {
    int32 x0, y0, x1, y1; /* in screen bitmap coordinates, inclusive */
};

static int clipTo(struct DRect *c, const struct DRect *by) {
    c->x0 = c->x0 > by->x0 ? c->x0 : by->x0;
    c->y0 = c->y0 > by->y0 ? c->y0 : by->y0;
    c->x1 = c->x1 < by->x1 ? c->x1 : by->x1;
    c->y1 = c->y1 < by->y1 ? c->y1 : by->y1;
    return c->x0 <= c->x1 && c->y0 <= c->y1;
}

static void putTransfer(uint8 *req, uint32 type, uint32 ctx, uint32 id, uint32 x, uint32 y, uint32 w, uint32 h,
                        uint64 offset, uint32 stride) {
    header(req, type, ctx);
    const uint32 b[6] = {x, y, 0, w, h, 1};
    for (int k = 0; k < 6; k++) {
        put32(req + HDR + 4 * k, b[k]);
    }
    put64(req + HDR + 24, offset);
    put32(req + HDR + 32, id);
    put32(req + HDR + 36, 0);
    put32(req + HDR + 40, stride);
    put32(req + HDR + 44, 0);
}

static struct Res *blobHolding(const uint8 *p, uint32 len);
static uint64 gpuPresent(struct Res *blob, struct Res *fr, const uint8 *rows, uint32 bpr,
                         const struct VGPUBox *box, uint32 w, uint32 h, uint32 lpf, int barrier);

/* The rectangles a direct present changed (bitmap coordinates; the visible origin at sx0,sy0), for the
   board's next update in scanout coordinates: its backing starts at the visible origin (1.7; was a
   transfer and a flush per present). Mutex held. */
static void directDirty(const struct Res *sc, const struct DRect *rect, int nr, int32 sx0, int32 sy0) {
    for (int i = 0; i < nr; i++) {
        int32 x0 = rect[i].x0 - sx0, y0 = rect[i].y0 - sy0, x1 = rect[i].x1 - sx0, y1 = rect[i].y1 - sy0;
        x0 = x0 > 0 ? x0 : 0;
        y0 = y0 > 0 ? y0 : 0;
        x1 = x1 < (int32)sc->p.width - 1 ? x1 : (int32)sc->p.width - 1;
        y1 = y1 < (int32)sc->p.height - 1 ? y1 : (int32)sc->p.height - 1;
        shareDirty(x0, y0, x1, y1);
    }
}

static int presentDirect(struct VGPUSession *s, uint32 ctx, uint32 handle, const struct VGPUBox *box,
                         struct RastPort *rp, int32 dx, int32 dy) {
    struct Layer *l = rp ? rp->Layer : NULL;
    if (base->noDirect || base->scanRes == NULL || l == NULL || l->SuperBitMap || rp->BitMap == NULL ||
        IGraphics == NULL || ILayers == NULL || box->w == 0 || box->h == 0) {
        return DIRECT_NO;
    }
    if ((l->Flags & LAYEROFFSCREEN) || (l->LayerInfo && (l->LayerInfo->Flags & LIF_OFFSCREEN))) {
        /* compositing (32-bit screens, GUI prefs): the window's pixels live in its own
           off-screen bitmap and are composed into the screen; a write into the screen would
           be undone by the next compose. The blit goes through the compositor. */
        return DIRECT_NO;
    }
    uint64 t0 = usNow();
    struct BitMap *bm = rp->BitMap;
    const WORD *mr = base->share.pointerRect;
    if (mr) {
        /* room for the pointer's square, before any lock */
        uint32 need = (uint32)(mr[2] - mr[0] + 1) * (mr[3] - mr[1] + 1) * 4;
        need = need < 64 * 64 * 4 ? 64 * 64 * 4 : need;
        if (s->ptrBufSize < need && need <= 512 * 512 * 4) {
            if (s->ptrBuf) {
                IExec->FreeVec(s->ptrBuf);
            }
            s->ptrBuf = IExec->AllocVecTags(need, AVT_Type, MEMF_SHARED, TAG_DONE);
            s->ptrBufSize = s->ptrBuf ? need : 0;
        }
    }
    ILayers->LockLayer(0, l);
    APTR addr = NULL;
    uint32 bpr = 0, lpf = 0;
    struct Task *me = IExec->FindTask(NULL);
    presentingBegin(me, 0); /* the lock's WaitBlitter is ours (see VGPUDisplayShare) */
    waitScanShown();        /* 1.34: the lock takes the soft pointer off the screen */
    APTR bml = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &addr, LBM_BytesPerRow, &bpr, LBM_PixelFormat, &lpf,
                                         TAG_DONE);
    uint64 tLock = usNow();
    int rc = DIRECT_NO, nr = 0, havePtr = 0;
    int early = 0;       /* 1.35: this frame's rectangles went to the driver before presentingDone */
    uint64 gpuFence = 0; /* 1.24: the host GPU writes the pieces; waited for before the unlock */
    struct DRect rect[DIRECT_MAX], pb = {0, 0, -1, -1};
    int32 ox = 0, oy = 0, sx0 = 0, sy0 = 0;
    uint32 bpp = lpf == PIXF_R5G6B5PC ? 2 : 4;
    uint8 *a = addr;
    struct Res *sc = NULL;
    IExec->MutexObtain(base->mutex);
    if (bml == NULL) {
        goto out;
    }
    struct Res *r = findRes(s, handle);
    sc = base->scanRes;
    uint32 bmW = IGraphics->GetBitMapAttr(bm, BMA_WIDTH), bmH = IGraphics->GetBitMapAttr(bm, BMA_HEIGHT);
    if (r == NULL || sc == NULL || sc->backing == NULL || sc->ndma != 1 ||
        (lpf != PIXF_A8R8G8B8 && lpf != PIXF_R5G6B5PC) || virglFormatOf(lpf) != r->p.format || sc->backing < a ||
        sc->backing >= a + bpr * bmH) {
        goto out; /* not the screen on scanout, or a format without a same-bytes scanout */
    }
    /* where the scanout starts in the bitmap (dragged screens) */
    uint32 off = (uint32)(sc->backing - a);
    sy0 = off / bpr;
    sx0 = (off % bpr) / bpp;
    /* the frame's place, clipped to the bitmap */
    ox = l->bounds.MinX + dx;
    oy = l->bounds.MinY + dy;
    struct DRect d = {ox, oy, ox + (int32)box->w - 1, oy + (int32)box->h - 1};
    struct DRect whole = {0, 0, (int32)bmW - 1, (int32)bmH - 1};
    if (!clipTo(&d, &whole)) {
        rc = VGPU_OK;
        goto out;
    }
    /* the pointer's square, where it covers the frame */
    if (mr && mr[2] >= mr[0] && mr[3] >= mr[1] && s->ptrBuf) {
        pb = (struct DRect){mr[0] + sx0, mr[1] + sy0, mr[2] + sx0, mr[3] + sy0};
        havePtr = clipTo(&pb, &d) && (uint32)(pb.x1 - pb.x0 + 1) * (pb.y1 - pb.y0 + 1) * bpp <= s->ptrBufSize;
    }
    /* the window's visible pieces */
    for (struct ClipRect *cr = l->ClipRect; cr; cr = cr->Next) {
        if (cr->BitMap) {
            goto out; /* kept in a backing-store bitmap: the blit knows how to draw there */
        }
        if (cr->lobs) {
            continue; /* obscured, nothing kept (simple refresh) */
        }
        struct DRect c = {cr->bounds.MinX, cr->bounds.MinY, cr->bounds.MaxX, cr->bounds.MaxY};
        if (!clipTo(&c, &d)) {
            continue;
        }
        if (nr == DIRECT_MAX) {
            goto out;
        }
        rect[nr++] = c;
    }
    rc = VGPU_OK;
    if (nr == 0) {
        havePtr = 0;
        goto out; /* nothing of the window visible */
    }
    int32 minY = rect[0].y0, maxY = rect[0].y1;
    for (int i = 1; i < nr; i++) {
        minY = rect[i].y0 < minY ? rect[i].y0 : minY;
        maxY = rect[i].y1 > maxY ? rect[i].y1 : maxY;
    }
    /* 1.24, only with ENV:Vividus/GpuDirect=1: the screen bitmap in blob board memory
       (vividus.chip on QEMU's blob=true,hostmem=): the host GPU writes the pieces (gpuPresent, as
       for composited windows since 1.11), instead of TRANSFER_FROM_HOST, where QEMU's main thread
       waited for the frame and copied it into the screen with its CPU (8 MB a frame at
       1920x1080x32). Synchronous like the transfer: the fence is waited for with the locks held.
       The client renders its next frame only after this call, so the frame itself is read, no
       snapshot. Off by default: measured on our host (fullscreen Seascape 1920x1080, alternating
       off/on, same QEMU process), 32 bits: stock QEMU 11.0.1 85 -> 73 fps, Celeritas 110 -> 96;
       16 bits, stock: 96-107 -> 112. The transfer's answer comes as soon as QEMU has copied the
       frame; the GPU's work is known only through a fence, ~1.1 ms more per frame here, which
       only a slow 16-bit readback outweighs. Hosts with other GPUs may differ (testers). */
    struct Res *blob = !base->noGpuDirect && !base->noGpuPresent && !base->noReadback && r->p.nrSamples <= 1
                           ? blobHolding(a + (uint32)minY * bpr, (uint32)(maxY - minY + 1) * bpr)
                           : NULL;
    if (blob) {
        uint64 f = 0;
        int i = 0;
        for (; i < nr; i++) {
            struct VGPUBox pbox = {box->x + (uint32)(rect[i].x0 - ox), box->y + (uint32)(rect[i].y0 - oy), 0,
                                   (uint32)(rect[i].x1 - rect[i].x0 + 1), (uint32)(rect[i].y1 - rect[i].y0 + 1), 1};
            uint64 g = gpuPresent(blob, r, a + (uint32)rect[i].y0 * bpr + (uint32)rect[i].x0 * bpp, bpr, &pbox,
                                  pbox.w, pbox.h, lpf, i > 0);
            if (g == 0) {
                break;
            }
            f = g;
        }
        if (i == nr) {
            gpuFence = f;
        } else {
            /* not all pieces (the first set-up released the mutex, or it failed): the transfer
               writes them all, after the pieces already sent */
            if (f) {
                waitFenceReleased(f, 2000);
            }
            if (base->scanRes != sc || findRes(s, handle) != r) {
                rc = DIRECT_NO;
                goto out;
            }
        }
    }
    if (gpuFence == 0) {
        struct Req *q[DIRECT_MAX + 10];
        int n = 0;
        uint8 req[HDR + 48];
        /* board memory is one physically contiguous block (vividus.chip): the scanout's DMA
           address gives every address of the screen bitmap (StartDMA over megabytes of rows
           per frame would cost the emulated CPU milliseconds of cache maintenance) */
        struct DMAEntry screen = {(APTR)((uint32)sc->dma[0].PhysicalAddress +
                                         (uint32)((a + (uint32)minY * bpr) - sc->backing)),
                                  (uint32)(maxY - minY + 1) * bpr};
        swapIn(q, &n, r, &screen, 1);
        for (int i = 0; i < nr; i++) {
            putTransfer(req, CMD_TRANSFER_FROM_HOST_3D, ctx, r->id, box->x + (uint32)(rect[i].x0 - ox),
                        box->y + (uint32)(rect[i].y0 - oy), (uint32)(rect[i].x1 - rect[i].x0 + 1),
                        (uint32)(rect[i].y1 - rect[i].y0 + 1),
                        (uint64)(rect[i].y0 - minY) * bpr + (uint32)rect[i].x0 * bpp, bpr);
            q[n++] = plainReq(req, HDR + 48);
        }
        swapOut(q, &n, r);
        rc = commandBatch(q, n);
    }
out:;
    if (!gpuFence && rc == VGPU_OK && (nr || havePtr) && base->scanRes == sc && !(base->directMode & 1)) {
        /* 1.35: handed over while the present still counts as going on: the driver takes them when it
           has ended. After presentingDone, which wakes a driver whose update waits for it, the driver
           found only what the frame before had left, and this frame's rectangles made it send the same
           picture again. (Not with GpuDirect: its pixels are not there yet.) */
        directDirty(sc, rect, nr, sx0, sy0);
        early = 1;
    }
    IExec->MutexRelease(base->mutex);
    if (gpuFence && waitFence(gpuFence, 2000) != VGPU_OK) {
        rc = VGPU_ERR_TIMEOUT;
    }
    if (rc == VGPU_OK && havePtr) {
        /* the new pixels under the pointer, while the bitmap is still locked */
        uint32 pw = pb.x1 - pb.x0 + 1, ph = pb.y1 - pb.y0 + 1;
        for (uint32 y = 0; y < ph; y++) {
            memcpy(s->ptrBuf + y * pw * bpp, a + (uint32)(pb.y0 + y) * bpr + (uint32)pb.x0 * bpp, pw * bpp);
        }
    }
    uint64 tHost = usNow();
    if (bml) {
        IGraphics->UnlockBitMap(bml);
    }
    if (rc == VGPU_OK && havePtr) {
        /* the same pixels again, through graphics.library: it knows them now as what is under the
           pointer, and leaves the pointer drawn over them */
        IGraphics->WritePixelArray(s->ptrBuf, 0, 0, (pb.x1 - pb.x0 + 1) * bpp, lpf, rp, pb.x0 - l->bounds.MinX,
                                   pb.y0 - l->bounds.MinY, pb.x1 - pb.x0 + 1, pb.y1 - pb.y0 + 1);
    }
    presentingDone(me);
    ILayers->UnlockLayer(l);
    uint64 tBlit = usNow();
    IExec->MutexObtain(base->mutex);
    if (!early && rc == VGPU_OK && (nr || havePtr) && base->scanRes == sc && !(base->directMode & 1)) {
        directDirty(sc, rect, nr, sx0, sy0);
    }
    if (rc == VGPU_OK) {
        base->directPresents++;
        base->share.directPresents++;
        if (base->directPresents == 1) {
            LOG(1, "present: straight into the screen (%lu pieces%s)\n", (uint32)nr, havePtr ? ", pointer" : "");
        }
        if (gpuFence && base->gpuDirect++ == 0) {
            LOG(1, "present: frames written into the screen by the host GPU (%lu pieces)\n", (uint32)nr);
        }
    } else if (rc == DIRECT_NO) {
        base->directFallbacks++;
    }
    LOG(3, "direct: lock %lu, host %lu%s, blit+unlock %lu, queue %lu us; %lu pieces%s\n", (uint32)(tLock - t0),
        (uint32)(tHost - tLock), gpuFence ? " (GPU)" : "", (uint32)(tBlit - tHost), (uint32)(usNow() - tBlit),
        (uint32)nr, havePtr ? " + pointer" : "");
    IExec->MutexRelease(base->mutex);
    return rc;
}

/* 1.8: on a composited screen of our board, OS4 composes each window from its own off-screen
   bitmap (layers GetOffScreenLayerBitMap; in system RAM while the board has no blitter). The
   host writes the frame straight into it: TRANSFER_FROM_HOST with the bitmap's rows as the
   frame resource's backing for the moment (StartDMA once, kept while the rows stay the same).
   Then the compositor is told through the screen's compose hook (LCM_DAMAGE with
   the frame's rectangle in screen coordinates and the layer: the call the system makes when a
   window draws). No CPU copy of the frame. Synchronous, with the layer locked: the bitmap
   belongs to the window and is replaced when the window changes size. DIRECT_NO when it
   cannot be done here. Mutex NOT held. */
