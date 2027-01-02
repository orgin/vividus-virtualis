/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_objects.c -- part of vividus.library, included by vgpu.c (see there): host objects: resources, backings, contexts, blobs in use. */

/* ---- objects ----------------------------------------------------------------------------- */

static struct Res *findRes(struct VGPUSession *s, uint32 handle) {
    if (s == NULL || handle == 0 || handle >= MAX_RES) { /* NULL: ids being created, orphaned blobs */
        return NULL;
    }
    struct Res *r = base->res[handle];
    return r && r->session == s ? r : NULL;
}

static int ctxOwned(struct VGPUSession *s, uint32 ctx) {
    return ctx >= 1 && ctx <= MAX_CTX && (s->contexts & (1ULL << (ctx - 1)));
}

static int fenceDone(void *a) { return doneNow() >= *(uint64 *)a; }

/* 1.30: waits (mutex NOT held) until the device has put something new in the used ring, at most
   2 ms: a full ring frees descriptors as soon as the host answers, not a whole tick later */
static int usedMoved(void *a) { return base->used == NULL || get16(base->used + 2) != *(uint16 *)a; }
static void waitProgress(uint16 seen) { /* seen: the used index before the last reap */
    BYTE sig = IExec->AllocSignal(-1);
    int slot = -1;
    if (sig >= 0) {
        IExec->Disable();
        for (int i = 0; i < MAX_WAITERS; i++) {
            if (base->waitTask[i] == NULL) {
                slot = i;
                base->waitMask[i] = 1UL << sig;
                base->waitTask[i] = IExec->FindTask(NULL);
                break;
            }
        }
        IExec->Enable();
    }
    if (slot >= 0) {
        waitUntil(usedMoved, &seen, 1UL << sig, 2);
        IExec->Disable();
        base->waitTask[slot] = NULL;
        IExec->Enable();
    } else {
        sleepTick(); /* (no waiter slot: as before) */
    }
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
}

/* Waits for a fence (mutex NOT held). */
static int waitFence(uint64 fence, int32 timeoutMs) {
    if (fence == 0 || doneNow() >= fence) {
        return VGPU_OK;
    }
    if (timeoutMs == 0) {
        poll();
        return doneNow() >= fence ? VGPU_OK : VGPU_ERR_BUSY;
    }
    BYTE sig = IExec->AllocSignal(-1);
    int slot = -1;
    if (sig >= 0) {
        IExec->Disable();
        for (int i = 0; i < MAX_WAITERS; i++) {
            if (base->waitTask[i] == NULL) {
                slot = i;
                base->waitMask[i] = 1UL << sig;
                base->waitTask[i] = IExec->FindTask(NULL);
                break;
            }
        }
        IExec->Enable();
    }
    int ok = waitUntil(fenceDone, &fence, slot >= 0 ? 1UL << sig : 0, timeoutMs);
    if (slot >= 0) {
        IExec->Disable();
        base->waitTask[slot] = NULL;
        IExec->Enable();
    }
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    return ok ? VGPU_OK : VGPU_ERR_TIMEOUT;
}

/* 1.20: waitFence for a caller that holds the mutex: released meanwhile (other clients, the
   display driver's update among them, waited for this host round trip) */
static int waitFenceReleased(uint64 fence, int32 timeoutMs) {
    IExec->MutexRelease(base->mutex);
    int rc = waitFence(fence, timeoutMs);
    IExec->MutexObtain(base->mutex);
    return rc;
}

/* Waits until a resource is idle and its read-back data is visible to the CPU. Mutex held. */
static int resIdle(struct Res *r, int32 timeoutMs) {
    uint64 f = r->lastFence;
    IExec->MutexRelease(base->mutex);
    int rc = waitFence(f, timeoutMs);
    IExec->MutexObtain(base->mutex);
    if (rc == VGPU_OK && r->readBack && r->backing) {
        if (base->cacheOps) {
            IExec->CacheClearE(r->backing, r->size, CACRF_InvalidateD);
        }
        r->readBack = 0;
    }
    return rc;
}

static struct Req *attachReq(uint32 id, struct DMAEntry *list, uint32 n) {
    uint32 len = HDR + 8 + 16 * n;
    struct Req *q = newReq(len, HDR);
    if (q == NULL) {
        return NULL;
    }
    header(q->buf, CMD_RESOURCE_ATTACH_BACKING, 0);
    put32(q->buf + HDR, id);
    put32(q->buf + HDR + 4, n);
    for (uint32 i = 0; i < n; i++) {
        uint8 *e = q->buf + HDR + 8 + 16 * i;
        put64(e, (uint32)list[i].PhysicalAddress);
        put32(e + 8, list[i].BlockLength);
        put32(e + 12, 0);
    }
    return q;
}

static int attachBacking(uint32 id, struct DMAEntry *list, uint32 n) {
    struct Req *q = attachReq(id, list, n);
    if (q == NULL) {
        return VGPU_ERR_NOMEM;
    }
    uint32 t = commandSync(q, NULL, 0);
    return t == RESP_OK_NODATA ? VGPU_OK : VGPU_ERR_HOST;
}

/* A request holding a copy of len bytes, answered with OK_NODATA. */
static struct Req *plainReq(const uint8 *data, uint32 len) {
    struct Req *q = newReq(len, HDR);
    if (q) {
        memcpy(q->buf, data, len);
    }
    return q;
}

static int detachBacking(uint32 id) {
    uint8 req[HDR + 8];
    header(req, CMD_RESOURCE_DETACH_BACKING, 0);
    put32(req + HDR, id);
    put32(req + HDR + 4, 0);
    return simpleCmd(req, HDR + 8);
}

static struct Req *detachReq(uint32 id) {
    uint8 req[HDR + 8];
    header(req, CMD_RESOURCE_DETACH_BACKING, 0);
    put32(req + HDR, id);
    put32(req + HDR + 4, 0);
    return plainReq(req, HDR + 8);
}

/* 1.31: a present's transfers run with the resource's backing swapped for the target's memory
   (list): swapIn queues the swap, the transfers follow, swapOut queues the original backing's
   return (review 12-13, D L4: three presents built these commands by hand). n counts the
   requests in q; a NULL entry is out of memory (commandBatch). */
static void swapIn(struct Req **q, int *n, const struct Res *r, struct DMAEntry *list, uint32 cnt) {
    if (r->backing) {
        q[(*n)++] = detachReq(r->id);
    }
    q[(*n)++] = attachReq(r->id, list, cnt);
}

static void swapOut(struct Req **q, int *n, const struct Res *r) {
    q[(*n)++] = detachReq(r->id);
    if (r->backing) {
        q[(*n)++] = attachReq(r->id, r->dma, r->ndma);
    }
}

static void unmapBlob(struct Res *r);
static uint64 submitFenced(uint32 ctx, const uint32 *words, uint32 n);
static int ctxAttach(uint32 ctx, uint32 id, int attach);
static void clutForget(struct Res *r);
static void clutFree(struct ClutPres *c);

/* 1.10: does a resource's backing lie in this blob's mapping? (see BLOB_FIRST) Mutex held. */
static int blobInUse(struct Res *b) {
    if (!b->blob || b->mapSize == 0) {
        return 0;
    }
    uint8 *lo = base->hostmem + b->mapOffset, *hi = lo + b->mapSize;
    for (uint32 i = 1; i < BLOB_FIRST; i++) {
        struct Res *r = base->res[i];
        if (r && r->backing && r->backing < hi && r->backing + r->size > lo) {
            return 1;
        }
    }
    return 0;
}

static void destroyRes(struct Res *r) {
    uint8 req[HDR + 8];
    resIdle(r, CMD_TIMEOUT_MS); /* 1.20: not forever (a host that stopped answering) */
    if (r->pview && base->pctx) { /* 1.11: its sampler view in the present context */
        uint32 w[2] = {__builtin_bswap32((1u << 16) | (6u << 8) | 3u /* DESTROY_OBJECT, SAMPLER_VIEW, 1 word */),
                       __builtin_bswap32(0x10000 + r->id)};
        uint64 f = submitFenced(base->pctx, w, 2);
        if (f) {
            waitFenceReleased(f, 2000);
        }
        ctxAttach(base->pctx, r->id, 0);
        r->pview = 0;
    }
    if (r->cview || r->csurf) {
        clutForget(r); /* 1.36 */
    }
    if (base->pctx && base->pBlob == r->id) {
        ctxAttach(base->pctx, r->id, 0);
        base->pBlob = 0;
    }
    if (r->mapSize) {
        unmapBlob(r);
    }
    if (r->ctx) {
        header(req, CMD_CTX_DETACH_RESOURCE, r->ctx);
        put32(req + HDR, r->id);
        put32(req + HDR + 4, 0);
        simpleCmd(req, HDR + 8);
    }
    if (r->backing) {
        detachBacking(r->id);
    }
    header(req, CMD_RESOURCE_UNREF, 0);
    put32(req + HDR, r->id);
    put32(req + HDR + 4, 0);
    simpleCmd(req, HDR + 8);
    if (r->backing) {
        IExec->EndDMA(r->backing, r->size, 0);
        if (!r->foreign) {
            IExec->FreeVec(r->backing);
        }
    }
    if (r->dma) {
        IExec->FreeSysObject(ASOT_DMAENTRY, r->dma);
    }
    if (base->scanRes == r) {
        base->scanRes = NULL;
    }
    IExec->Remove((struct Node *)&r->node);
    base->res[r->id] = NULL;
    base->numRes--;
    IExec->FreeVec(r);
}

static void destroyCtx(uint32 ctx) {
    uint8 req[HDR];
    header(req, CMD_CTX_DESTROY, ctx);
    simpleCmd(req, HDR);
    base->ctxUsed &= ~(1ULL << (ctx - 1));
}

/* 1.20: a session's present bitmap, freed by the caller once it has released the mutex
   (FreeBitMap reaches the display driver, which may wait for this library's mutex) */
struct PresentBits {
    APTR lock;
    struct BitMap *bm;
    struct ClutPres *clut; /* 1.36: and its pens on an 8-bit screen */
};
static void presentBitsFree(struct PresentBits *b) {
    if (b->lock) {
        IGraphics->UnlockBitMapFromBoard(b->lock, TRUE);
    }
    if (b->bm) {
        IGraphics->FreeBitMap(b->bm);
    }
    clutFree(b->clut);
    b->lock = NULL;
    b->bm = NULL;
    b->clut = NULL;
}

/* Mutex held. The present bitmap goes to keep (freed by the caller after the mutex), or is freed
   here when keep is NULL (expunge: nobody else runs). */
static void closeSession(struct VGPUSession *s, struct PresentBits *keep) {
    struct Res *r, *next;
    for (r = (struct Res *)IExec->GetHead((struct List *)&s->resources); r != NULL; r = next) {
        next = (struct Res *)IExec->GetSucc((struct Node *)&r->node);
        if (!r->blob) {
            destroyRes(r);
        }
    }
    while ((r = (struct Res *)IExec->GetHead((struct List *)&s->resources)) != NULL) {
        if (blobInUse(r)) {
            /* another session's resource lives in it: left on the host (takeover removes it) */
            LOG(0, "blob %lu still backs resources of another session: left on the host\n", r->id);
            IExec->Remove((struct Node *)&r->node);
            r->session = NULL;
            continue;
        }
        destroyRes(r);
    }
    for (uint32 c = 1; c <= MAX_CTX; c++) {
        if (s->contexts & (1ULL << (c - 1))) {
            destroyCtx(c);
        }
    }
    struct PresentBits b = {s->presentLock, s->presentBm, s->clut};
    if (keep) {
        *keep = b;
    } else {
        presentBitsFree(&b);
    }
    if (s->presentRam) {
        IExec->FreeVec(s->presentRam);
    }
    if (s->ptrBuf) {
        IExec->FreeVec(s->ptrBuf);
    }
    if (s->offList) {
        IExec->FreeVec(s->offList);
    }
    IExec->Remove((struct Node *)&s->node);
    IExec->FreeVec(s);
}
