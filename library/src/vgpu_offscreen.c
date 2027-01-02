/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_offscreen.c -- part of vividus.library, included by vgpu.c (see there): the off-screen present and the PresentToRastPort calls. */

static int presentOffscreen(struct VGPUSession *s, uint32 ctx, uint32 handle, const struct VGPUBox *box,
                            struct RastPort *rp, int32 dx, int32 dy, int deferDamage) {
    struct Layer *l = rp ? rp->Layer : NULL;
    if (base->noOffscreen || base->scanRes == NULL || l == NULL || !(l->Flags & LAYEROFFSCREEN) || l->SuperBitMap ||
        rp->BitMap == NULL || ILayers == NULL || IGraphics == NULL || IUtility == NULL || box->w == 0 ||
        box->h == 0) {
        return DIRECT_NO;
    }
    struct Layer_Info *li = l->LayerInfo;
    struct Hook *hook = NULL;
    ILayers->GetLayerInfoAttrs(li, LAYERINFO_ComposeHook, &hook, TAG_DONE);
    if (hook == NULL) {
        return DIRECT_NO;
    }
    uint64 t0 = usNow();
    struct Task *me = IExec->FindTask(NULL);
    if (s->lastPresentFence) {
        /* 1.12: the previous present read the snapshot. 1.22: waited for before the layer is
           locked: the helper's damage call for an earlier frame needs the layer meanwhile */
        waitFence(s->lastPresentFence, 2000);
        s->lastPresentFence = 0;
    }
    ILayers->LockLayer(0, l);
    struct Rectangle ob = {0, 0, -1, -1};
    struct BitMap *obm = ILayers->GetOffScreenLayerBitMap(l, NULL, &ob);
    APTR bml = NULL, addr = NULL;
    uint32 bpr = 0, lpf = 0;
    if (obm) {
        presentingBegin(me, 0); /* a WaitBlitter call of the lock is ours */
        bml = IGraphics->LockBitMapTags(obm, LBM_BaseAddress, &addr, LBM_BytesPerRow, &bpr, LBM_PixelFormat, &lpf,
                                        TAG_DONE);
    }
    uint32 spf = IGraphics->GetBitMapAttr(rp->BitMap, BMA_PIXELFORMAT);
    int32 sx = l->bounds.MinX + dx, sy = l->bounds.MinY + dy; /* the frame's place on the screen */
    int32 ox = sx - ob.MinX, oy = sy - ob.MinY;               /* and in the off-screen bitmap */
    int32 w = box->w, h = box->h;
    if (sx + w - 1 > l->bounds.MaxX) {
        w = l->bounds.MaxX - sx + 1;
    }
    if (sy + h - 1 > l->bounds.MaxY) {
        h = l->bounds.MaxY - sy + 1;
    }
    if (ox + w - 1 > ob.MaxX - ob.MinX) {
        w = ob.MaxX - ob.MinX - ox + 1;
    }
    if (oy + h - 1 > ob.MaxY - ob.MinY) {
        h = ob.MaxY - ob.MinY - oy + 1;
    }
    uint32 bpp = lpf == PIXF_R5G6B5PC ? 2 : 4;
    int rc = DIRECT_NO;
    uint32 pieces = 0;
    uint64 gpuFence = 0;
    int asyncGpu = 0; /* the host GPU writes the frame, not waited for here */
    if (bml && addr && bpr && lpf == spf && (lpf == PIXF_A8R8G8B8 || lpf == PIXF_R5G6B5PC) && ox >= 0 && oy >= 0 &&
        w > 0 && h > 0) {
        uint8 *rows = (uint8 *)addr + (uint32)oy * bpr + (uint32)ox * bpp;
        uint32 len = (uint32)(h - 1) * bpr + (uint32)w * bpp;
        IExec->MutexObtain(base->mutex);
        /* 1.11: the bitmap in blob board memory: the host GPU writes the frame (gpuPresent);
           1.12: from a snapshot and without waiting, where the driver waits for presents */
        struct Res *fr = findRes(s, handle);
        struct Res *blob = fr && !base->noGpuPresent && !base->noReadback && fr->p.nrSamples <= 1
                               ? blobHolding(rows, len)
                               : NULL;
        int async = blob && !base->syncGpuPresent && base->share.driverWaitsPresents;
        struct Res *src = blob && virglFormatOf(lpf) == fr->p.format ? (async ? snapshotOf(s, ctx, fr) : fr) : NULL;
        if (src && (gpuFence = gpuPresent(blob, src, rows, bpr, box, (uint32)w, (uint32)h, lpf, 0)) != 0) {
            rc = VGPU_OK;
            if (async) {
                s->lastPresentFence = gpuFence;
                asyncGpu = 1;
                IExec->Forbid();
                base->share.presentFence = gpuFence;
                base->share.presentSerial++;
                IExec->Permit();
                gpuFence = 0; /* not waited for here: the driver waits before it reads */
            }
            if (base->gpuPresents++ == 0) {
                LOG(1, "present: frames written by the host GPU into the window's off-screen bitmap (%s)\n",
                    async ? "asynchronous" : "synchronous");
            }
        } else {
            /* The mapping is kept while the frames go to the same rows of the same bitmap
               (StartDMA + EndDMA per present cost ~1.5 ms: cache work over the whole range). A
               mapping of another bitmap is dropped without EndDMA: a resize frees the old bitmap
               and its pages are unmapped (EndDMA on them crashed). The layer is locked, so the
               bitmap checked here is the one the transfer writes. */
            if (s->offN && (s->offBm != obm || s->offBase != addr)) {
                s->offN = 0; /* another bitmap: the old one may be gone */
            }
            if (s->offN && (s->offAddr != rows || s->offLen != len)) {
                IExec->EndDMA(s->offAddr, s->offLen, 0); /* same bitmap, other rows: still allocated */
                s->offN = 0;
            }
            /* 1.28: the same bitmap and rows can be a new bitmap at the same addresses (a window
               closed and opened again): for one in RAM its pages may be others, and the host
               wrote the frame into freed memory. The rows' first page must still be the list's
               (review 12-13, B L1); a moved bitmap is dropped without EndDMA, as above.
               1.32: the rows' physical address comes from StartDMA on their first byte (physOf,
               user mode). 1.28-1.31 asked exec's MMU interface, whose GetPhysicalAddress needs
               supervisor mode: from the second present on, the GL program's task died here with
               a privilege violation while it held the layer lock and the library's mutex
               (nightly 12-14). An address that can't be found keeps the mapping (and leaves this
               check off, as before 1.28). */
            if (s->offN) {
                uint32 ph = physOf(rows, 1, DMAF_ReadFromRAM);
                if (ph == 0) {
                    if (!base->dmaPhysTold) {
                        base->dmaPhysTold = 1;
                        LOG(0, "offscreen present: the rows' physical address was not found (mapping kept)\n");
                    }
                } else if (ph != (uint32)s->offList[0].PhysicalAddress) {
                    s->offN = 0;
                    if (!base->dmaMovedTold) {
                        base->dmaMovedTold = 1;
                        LOG(0, "offscreen present: a window bitmap's pages moved (new mapping)\n");
                    }
                }
            }
            if (s->offN == 0) {
                uint64 tm = usNow();
                uint32 n = IExec->StartDMA(rows, len, 0);
                if (n) {
                    if (n > s->offCap) {
                        if (s->offList) {
                            IExec->FreeVec(s->offList);
                        }
                        s->offList = IExec->AllocVecTags(n * sizeof(struct DMAEntry), AVT_Type, MEMF_SHARED, TAG_DONE);
                        s->offCap = s->offList ? n : 0;
                    }
                    if (s->offList) {
                        IExec->GetDMAList(rows, len, 0, s->offList);
                        s->offN = n;
                        s->offAddr = rows;
                        s->offLen = len;
                        s->offBm = obm;
                        s->offBase = addr;
                    } else {
                        IExec->EndDMA(rows, len, 0);
                    }
                }
                LOG(2, "offscreen present: new mapping, %lu pieces, %lu us\n", n, (uint32)(usNow() - tm));
            }
            struct Res *r = findRes(s, handle);
            if (s->offN && r && virglFormatOf(lpf) == r->p.format) {
                struct Req *q[5];
                int n = 0;
                uint8 req[HDR + 48];
                swapIn(q, &n, r, s->offList, s->offN);
                if (!base->noReadback) {
                    putTransfer(req, CMD_TRANSFER_FROM_HOST_3D, ctx, r->id, box->x, box->y, (uint32)w, (uint32)h, 0, bpr);
                    q[n++] = plainReq(req, HDR + 48);
                }
                swapOut(q, &n, r);
                rc = commandBatch(q, n);
                pieces = s->offN;
                if (rc == VGPU_OK) {
                    base->offTransfers++;
                }
            }
            if (base->offPresents++ == 0) {
                LOG(1, "present: frames straight into the window's off-screen bitmap (%lu DMA pieces)\n", pieces);
            }
        }
        IExec->MutexRelease(base->mutex);
        if (gpuFence && waitFence(gpuFence, 2000) != VGPU_OK) {
            rc = VGPU_ERR_TIMEOUT;
        }
    }
    if (bml) {
        IGraphics->UnlockBitMap(bml);
    }
    presentingDone(me);
    uint64 tHost = usNow();
    s->lastOffPresentUs = t0;
    if (rc == VGPU_OK && asyncGpu && deferDamage && !base->noDeferDamage && l->Window && IIntuition) {
        /* 1.18: the damage call by the helper, once the host GPU has written the frame: the
           compositor's copy (on the board it waits for the present) cost the caller the host
           GPU's whole time for the frame, 3-5 ms a picture for a 3D game (damageComplete) */
        IExec->MutexObtain(base->mutex);
        /* 1.22: also for programs that present faster than the display shows (1.18-1.21 made
           the call in the caller then: its copy waited for this frame's GPU present, so every
           swap waited for the host, and the window was copied into the screen for every frame,
           ~480 times a second in glmark2, where the display shows 60). A call not taken yet
           is updated to the newer frame (merged); the helper makes at most one per
           damageGap() (the display's refresh, or ENV:Vividus/ComposeHz). The caller's next present waits for this one
           (lastPresentFence) before it locks the layer, so the helper's call, which waits for
           the newest present in the board's copy while holding the layer, never holds up a
           present that is not waiting anyway (the 12-40% Seascape lost with 1.18's first try). */
        /* 1.28: this window's call (DmgCall): its pending one is updated, else a free one is
           taken (its own earlier one first, for its gap); with every call pending for other
           windows this frame's call is made here, as without deferring */
        struct DmgCall *c = NULL;
        if (helperStart()) { /* (may release the mutex while it waits: the table is read after) */
            int n = (int)(sizeof(s->dmg) / sizeof(s->dmg[0]));
            for (int i = 0; i < n && c == NULL; i++) {
                c = s->dmg[i].layer == l ? &s->dmg[i] : NULL;
            }
            for (int i = 0; i < n; i++) { /* a free one: never used first, else the oldest */
                struct DmgCall *x = &s->dmg[i];
                if (!x->pending && (c == NULL || (c->layer && (x->layer == NULL || x->last < c->last)))) {
                    c = x;
                }
            }
            if (c && c->layer != l) {
                c->layer = l;
                c->last = 0;
            }
        }
        if (c == NULL) {
            if (base->helper) {
                base->damagesSync++; /* made here (the counter was unused before) */
            }
        } else {
            int wake = !c->pending; /* a new call (the helper may be asleep until another's gap) */
            if (c->pending) {
                base->damagesMerged++;
            } else {
                s->dmgPending++;
            }
            c->scr = ((struct Window *)l->Window)->WScreen;
            c->obm = obm;
            c->dx = dx;
            c->dy = dy;
            c->w = (uint32)w;
            c->h = (uint32)h;
            c->fence = s->lastPresentFence;
            c->pending = 1;
            if (wake) {
                IExec->Signal(base->helper, base->helperNew);
            }
            rc = DAMAGE_DEFERRED;
        }
        IExec->MutexRelease(base->mutex);
    }
    if (rc == DAMAGE_DEFERRED) {
        rc = VGPU_OK;
    } else if (rc == VGPU_OK) {
        struct LayerComposeMsg m;
        m.Action = LCM_DAMAGE;
        m.LayerInfo = li;
        m.BackBitMap = NULL;
        m.Bounds.MinX = sx;
        m.Bounds.MinY = sy;
        m.Bounds.MaxX = sx + w - 1;
        m.Bounds.MaxY = sy + h - 1;
        IUtility->CallHookPkt(hook, l, &m);
    }
    ILayers->UnlockLayer(l);
    LOG(3, "offscreen present: host %lu us, damage %lu us, %lu pieces, rc %ld\n", (uint32)(tHost - t0),
        (uint32)(usNow() - tHost), pieces, (int32)rc);
    return rc;
}

static int32 APICALL m_PresentToRastPort(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                         uint32 handle, const struct VGPUBox *box, struct RastPort *rp, int32 dx,
                                         int32 dy) {
    if (!presentFinishOf(s, 1, PRESENT_WAIT_MS)) {
        return VGPU_ERR_BUSY;
    }
    /* 1.36: an 8-bit screen: the host makes the frame's pens, which go the 1.5 way */
    struct VGPUBox cb;
    int clut = presentClut(s, &ctx, &handle, &box, &cb, rp);
    if (clut < 0) {
        return -clut;
    }
    int d = clut ? DIRECT_NO : presentDirect(s, ctx, handle, box, rp, dx, dy);
    if (d == DIRECT_NO && !clut) {
        d = presentOffscreen(s, ctx, handle, box, rp, dx, dy, 0);
    }
    if (d != DIRECT_NO) {
        return d;
    }
    return presentSync(s, ctx, handle, box, rp, dx, dy);
}

/* The 1.5 present: into the present bitmap, then a blit (mutex NOT held). */
static int32 presentSync(struct VGPUSession *s, uint32 ctx, uint32 handle, const struct VGPUBox *box,
                         struct RastPort *rp, int32 dx, int32 dy) {
    uint64 t0 = usNow();
    int rc = presentPrepare(s, handle, box, rp);
    if (rc != VGPU_OK) {
        return rc;
    }
    IExec->MutexObtain(base->mutex);
    struct Req *q[5];
    int n;
    rc = presentBuild(s, ctx, handle, box, rp, q, &n);
    if (rc == VGPU_OK) {
        rc = commandBatch(q, n);
    }
    LOG(3, "present: %lu us\n", (uint32)(usNow() - t0));
    IExec->MutexRelease(base->mutex);
    if (rc == VGPU_OK) {
        presentShow(s, rp, dx, dy, box->w, box->h);
    }
    return rc;
}

/* 1.3: like PresentToRastPort, but returns once the commands are queued; the library's helper
   task blits the picture when the host has copied it. A present still in flight in the same
   session is waited for first. Falls back to the synchronous present for a RastPort without a
   window layer (nothing to check it against later). */
static int32 APICALL m_PresentToRastPortAsync(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                              uint32 handle, const struct VGPUBox *box, struct RastPort *rp,
                                              int32 dx, int32 dy) {
    if (s == NULL) {
        return VGPU_ERR_INVALID;
    }
    if (!presentFinishOf(s, 0, PRESENT_WAIT_MS)) { /* 1.18: a damage call still to be made is updated, not waited for */
        return VGPU_ERR_BUSY;
    }
    /* 1.36: an 8-bit screen: the host makes the frame's pens, which go the 1.5 way */
    struct VGPUBox cb;
    int clut = presentClut(s, &ctx, &handle, &box, &cb, rp);
    if (clut < 0) {
        return -clut;
    }
    int d = clut ? DIRECT_NO : presentDirect(s, ctx, handle, box, rp, dx, dy);
    if (d == DIRECT_NO && !clut) {
        d = presentOffscreen(s, ctx, handle, box, rp, dx, dy, 1);
    }
    if (d != DIRECT_NO) {
        return d;
    }
    if (rp == NULL || rp->Layer == NULL || rp->Layer->Window == NULL || base->syncPresent || IIntuition == NULL ||
        ILayers == NULL) {
        return presentSync(s, ctx, handle, box, rp, dx, dy);
    }
    int prc = presentPrepare(s, handle, box, rp);
    if (prc != VGPU_OK) {
        return prc;
    }
    IExec->MutexObtain(base->mutex);
    if (!helperStart()) {
        IExec->MutexRelease(base->mutex);
        return presentSync(s, ctx, handle, box, rp, dx, dy);
    }
    int n;
    uint64 tb = usNow();
    int rc = presentBuild(s, ctx, handle, box, rp, s->pq, &n);
    if (rc == VGPU_OK) {
        int qrc;
        int last = batchQueue(s->pq, n, base->helper, base->helperDone, &qrc);
        if (last < 0) {
            batchFinish(s->pq, n, last, qrc); /* frees them */
            rc = qrc;
        } else {
            s->pn = n;
            s->plast = last;
            s->prc = qrc;
            s->pLayer = rp->Layer;
            s->pScreen = ((struct Window *)rp->Layer->Window)->WScreen;
            s->pdx = dx;
            s->pdy = dy;
            s->pw = box->w;
            s->ph = box->h;
            s->pending = 1;
            base->tQueued = usNow();
            base->sumQueue += base->tQueued - tb;
            base->asyncPresents++;
            IExec->Signal(base->helper, base->helperNew);
            rc = qrc;
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

/* 1.3: waits until the session's asynchronous present has been shown (or dropped). */
static void APICALL m_PresentFinish(struct VividusIFace *Self, struct VGPUSession *s) {
    if (s) {
        presentFinishOf(s, 1, CMD_TIMEOUT_MS);
    }
}
