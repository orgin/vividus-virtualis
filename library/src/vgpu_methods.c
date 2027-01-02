/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_methods.c -- part of vividus.library, included by vgpu.c (see there): the interface methods: sessions, contexts, resources, scanout, flush, blob buffers, Submit, transfers, waits. */

/* ---- methods ----------------------------------------------------------------------------- */

static int32 APICALL m_OpenSession(struct VividusIFace *Self, struct VGPUSession **out) {
    *out = NULL;
    IExec->MutexObtain(base->mutex);
    lateLibs();
    readSessionSettings();
    base->pVerified = 0; /* 1.29: the GPU present is checked again on the next frame (a context the host stopped since) */
    int rc = startDevice();
    if (rc == VGPU_OK) {
        struct VGPUSession *s = IExec->AllocVecTags(sizeof(*s), AVT_ClearWithValue, 0, TAG_DONE);
        if (s == NULL) {
            rc = VGPU_ERR_NOMEM;
        } else {
            IExec->NewMinList(&s->resources);
            s->owner = IExec->FindTask(NULL);
            s->ownerPid = s->owner->tc_Node.ln_Type == NT_PROCESS ? ((struct Process *)s->owner)->pr_ProcessID : 0;
            IExec->AddTail((struct List *)&base->sessions, (struct Node *)&s->node);
            *out = s;
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int presentFinishOf(struct VGPUSession *s, int all, int32 timeoutMs);
static void helperStopNow(void);

/* 1.29: SetSessionOwner (owner NULL: a library's shared session, never reclaimed) */
static void APICALL m_SetSessionOwner(struct VividusIFace *Self, struct VGPUSession *s, struct Task *owner) {
    if (s == NULL) {
        return;
    }
    IExec->MutexObtain(base->mutex);
    s->owner = owner;
    s->shared = owner == NULL;
    s->ownerPid = owner && owner->tc_Node.ln_Type == NT_PROCESS ? ((struct Process *)owner)->pr_ProcessID : 0;
    IExec->MutexRelease(base->mutex);
}

/* 1.29: is DOS process pid still there? (ProcessScan: the list cannot change meanwhile) */
static uint32 pidHook(struct Hook *h, APTR userdata, struct Process *p) {
    return p->pr_ProcessID == (uint32)userdata;
}
static int processAlive(uint32 pid) {
    struct Hook h;
    memset(&h, 0, sizeof(h));
    h.h_Entry = (HOOKFUNC)pidHook;
    return IDOS->ProcessScan(&h, (CONST_APTR)pid, 0) != 0;
}

/* 1.29: is s in the list of sessions (not closed yet)? Mutex held. */
static int sessionListed(struct VGPUSession *s) {
    for (struct MinNode *m = base->sessions.mlh_Head; m->mln_Succ; m = m->mln_Succ) {
        if ((struct VGPUSession *)m == s) {
            return 1;
        }
    }
    return 0;
}

/* 1.29: closes the sessions whose owner process has ended (a program that crashed or quit
   without CloseSession kept its host contexts and resources until reboot; the host has only 64
   contexts; review 12-13, B M3). Never the display driver's, a library's or any other shared one
   (used from another task than its owner), nor a plain task's (no process id to check). Only from
   a process (ProcessScan), with the mutex NOT held: the owners are looked up outside it, and a
   session is closed only if it is still listed and the helper is done with it (else it waits
   for the next shortage). The number closed; 1 also when another task's reclaim just ran (the
   caller looks again). */
#define RECLAIM_MAX 64
static int reclaimDeadSessions(void) {
    if (IDOS == NULL || DOSBase->lib_Version < 51 || !isProcess()) {
        return 0;
    }
    IExec->MutexObtain(base->mutex);
    int mine = !base->reclaiming;
    base->reclaiming = 1;
    IExec->MutexRelease(base->mutex);
    if (!mine) { /* another task's reclaim: wait for it (up to 5 s), then the caller looks again */
        for (int t = 0; t < 250 && base->reclaiming; t++) {
            sleepTick();
        }
        return 1;
    }
    /* the candidates' owners, then which of them have ended (outside the mutex) */
    uint32 pid[RECLAIM_MAX], n = 0;
    IExec->MutexObtain(base->mutex);
    for (struct MinNode *m = base->sessions.mlh_Head; m->mln_Succ && n < RECLAIM_MAX; m = m->mln_Succ) {
        struct VGPUSession *x = (struct VGPUSession *)m;
        if (!x->shared && !x->system && !x->closing && x->ownerPid) {
            pid[n++] = x->ownerPid;
        }
    }
    IExec->MutexRelease(base->mutex);
    uint32 dead[RECLAIM_MAX], nd = 0;
    for (uint32 i = 0; i < n; i++) {
        if (!processAlive(pid[i])) {
            dead[nd++] = pid[i];
        }
    }
    int closed = 0;
    for (uint32 i = 0; i < nd; i++) {
        for (;;) { /* every session of that process */
            IExec->MutexObtain(base->mutex);
            struct VGPUSession *x = NULL;
            for (struct MinNode *m = base->sessions.mlh_Head; m->mln_Succ && x == NULL; m = m->mln_Succ) {
                struct VGPUSession *y = (struct VGPUSession *)m;
                if (y->ownerPid == dead[i] && !y->shared && !y->system && !y->closing && !y->reclaiming) {
                    x = y;
                }
            }
            if (x) {
                x->reclaiming = 1; /* a CloseSession meanwhile waits for it (m_CloseSession) */
            }
            IExec->MutexRelease(base->mutex);
            if (x == NULL) {
                break;
            }
            int done = presentFinishOf(x, 1, 2000); /* the helper still has it: the next shortage */
            struct PresentBits b = {NULL, NULL, NULL};
            IExec->MutexObtain(base->mutex);
            if (done && sessionListed(x) && !x->shared && !x->closing) {
                LOG(0, "closing the session of ended process %lu (its contexts and resources)\n", dead[i]);
                closeSession(x, &b);
                reap();
                closed++;
            } else if (sessionListed(x)) {
                x->reclaiming = 0;
            }
            IExec->MutexRelease(base->mutex);
            presentBitsFree(&b);
            if (!done) {
                break;
            }
        }
    }
    IExec->MutexObtain(base->mutex);
    base->reclaiming = 0;
    IExec->MutexRelease(base->mutex);
    return closed;
}
static int32 presentSync(struct VGPUSession *s, uint32 ctx, uint32 handle, const struct VGPUBox *box,
                         struct RastPort *rp, int32 dx, int32 dy);

static int sessionListed(struct VGPUSession *s);
static void APICALL m_CloseSession(struct VividusIFace *Self, struct VGPUSession *s) {
    if (s == NULL) {
        return;
    }
    /* 1.29: decided under the mutex: a session reclaimDeadSessions is closing is waited for (its
       backing may be the caller's memory, which it frees after this returns), however long the
       host makes it take; if it is still
       listed after that, it is closed here. Else it is marked closing: the reclaimer keeps off. */
    IExec->MutexObtain(base->mutex);
    while (sessionListed(s) && s->reclaiming) { /* (no limit: the reclaim's own waits are bounded) */
        IExec->MutexRelease(base->mutex);
        sleepTick();
        IExec->MutexObtain(base->mutex);
    }
    int listed = sessionListed(s);
    if (listed) {
        s->closing = 1;
    }
    IExec->MutexRelease(base->mutex);
    if (!listed) {
        return; /* closed by the reclaim */
    }
    presentFinishOf(s, 1, -1); /* the helper may still use the session: no time limit here */
    struct PresentBits b = {NULL, NULL, NULL};
    IExec->MutexObtain(base->mutex);
    closeSession(s, &b);
    reap();
    IExec->MutexRelease(base->mutex);
    presentBitsFree(&b);
    helperStopNow();
}

static int32 APICALL m_GetParam(struct VividusIFace *Self, struct VGPUSession *s, uint32 param, uint64 *value) {
    switch (param) {
    case VGPU_PARAM_3D_FEATURES:
    case VGPU_PARAM_CAPSET_QUERY_FIX:
        *value = 1;
        return VGPU_OK;
    case VGPU_PARAM_SUPPORTED_CAPSET_IDS: {
        uint64 m = 0;
        for (uint32 i = 0; i < base->numCaps; i++) {
            m |= 1ULL << base->caps[i].id;
        }
        *value = m;
        return VGPU_OK;
    }
    case VGPU_PARAM_RESOURCE_BLOB: /* 1.10: the real answers */
        *value = base->blob ? 1 : 0;
        return VGPU_OK;
    case VGPU_PARAM_HOST_VISIBLE:
        *value = base->blob ? base->hostmemSize : 0;
        return VGPU_OK;
    case VGPU_PARAM_CROSS_DEVICE:
    case VGPU_PARAM_CONTEXT_INIT:
        *value = 0;
        return VGPU_OK;
    }
    return VGPU_ERR_INVALID;
}

static int32 APICALL m_GetCaps(struct VividusIFace *Self, struct VGPUSession *s, uint32 capset, uint32 version,
                               APTR buffer, uint32 size, uint32 *actual) {
    for (uint32 i = 0; i < base->numCaps; i++) {
        struct Capset *c = &base->caps[i];
        if (c->id == capset && version <= c->version) {
            memcpy(buffer, c->data, size < c->size ? size : c->size);
            if (actual) {
                *actual = c->size;
            }
            return VGPU_OK;
        }
    }
    return VGPU_ERR_INVALID;
}

static int reclaimDeadSessions(void);
/* 1.29: a session used from another task than its owner is shared (a library or a program that
   opens it in one process and uses it from another): never reclaimed. Mutex held. */
static inline void noteUser(struct VGPUSession *s) {
    if (!s->shared && s->owner != ((struct ExecBase *)IExec->Data.LibBase)->ThisTask) {
        s->shared = 1;
    }
}
static int32 APICALL m_CreateContext(struct VividusIFace *Self, struct VGPUSession *s, CONST_STRPTR name,
                                     uint32 *ctxOut) {
    IExec->MutexObtain(base->mutex);
    noteUser(s);
    uint32 ctx = 0;
    for (int pass = 0; pass < 2 && ctx == 0; pass++) {
        /* 1.29: none free: close the sessions of programs that have ended, once */
        if (pass == 1) {
            IExec->MutexRelease(base->mutex);
            int n = reclaimDeadSessions();
            IExec->MutexObtain(base->mutex);
            if (n == 0) {
                break;
            }
        }
        for (uint32 c = 1; c <= MAX_CTX && ctx == 0; c++) {
            if (!(base->ctxUsed & (1ULL << (c - 1)))) {
                ctx = c;
            }
        }
    }
    int rc = VGPU_ERR_NOMEM;
    if (ctx != 0) {
        uint8 req[HDR + 72];
        uint32 n = name ? strLen(name) : 0;
        if (n > 63) {
            n = 63;
        }
        header(req, CMD_CTX_CREATE, ctx);
        put32(req + HDR, n);
        put32(req + HDR + 4, 0);
        memset(req + HDR + 8, 0, 64);
        if (n) {
            memcpy(req + HDR + 8, name, n);
        }
        /* 1.20: the id is taken before the command: simpleCmd releases the mutex while it
           waits, and another task picked the same free id (two sessions on one host context) */
        base->ctxUsed |= 1ULL << (ctx - 1);
        rc = simpleCmd(req, HDR + 72);
        if (rc == VGPU_OK) {
            s->contexts |= 1ULL << (ctx - 1);
            *ctxOut = ctx;
        } else {
            base->ctxUsed &= ~(1ULL << (ctx - 1));
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int32 APICALL m_DestroyContext(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    if (ctxOwned(s, ctx)) {
        /* detach this session's resources from it first */
        for (struct MinNode *n = s->resources.mlh_Head; n->mln_Succ; n = n->mln_Succ) {
            struct Res *r = (struct Res *)n;
            if (r->ctx == ctx) {
                uint8 req[HDR + 8];
                resIdle(r, CMD_TIMEOUT_MS);
                header(req, CMD_CTX_DETACH_RESOURCE, ctx);
                put32(req + HDR, r->id);
                put32(req + HDR + 4, 0);
                simpleCmd(req, HDR + 8);
                r->ctx = 0;
            }
        }
        destroyCtx(ctx);
        s->contexts &= ~(1ULL << (ctx - 1));
        rc = VGPU_OK;
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

/* A resource with its own backing of p->size bytes, or (1.5) with the caller's memory as
   backing (mem != NULL, memSize bytes). */
static int32 createRes(struct VGPUSession *s, uint32 ctx, const struct VGPUResourceParams *p, APTR mem,
                       uint32 memSize, uint32 *handle) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    struct Res *r = NULL;
    uint32 id = 0;
    if (ctx != 0 && !ctxOwned(s, ctx)) {
        goto out;
    }
    noteUser(s); /* 1.29 */
    /* backing in the host-visible memory: the window the takeover always scans (BACKED_FIRST);
       others the lowest free id, which keeps them dense for the takeover's scan */
    uint8 *m = (uint8 *)mem;
    BOOL backed = m && base->hostmem && m < base->hostmem + base->hostmemSize && m + memSize > base->hostmem;
    for (uint32 i = backed ? BACKED_FIRST : 1; i < (backed ? BLOB_FIRST : BACKED_FIRST) && id == 0; i++) {
        if (base->res[i] == NULL) {
            id = i;
        }
    }
    rc = VGPU_ERR_NOMEM;
    if (id == 0 || (r = IExec->AllocVecTags(sizeof(*r), AVT_ClearWithValue, 0, TAG_DONE)) == NULL) {
        if (backed && id == 0 && !base->backedFullTold) {
            base->backedFullTold = 1;
            LOG(0, "no id left for a resource in the host-visible memory (all %lu in use)\n", (uint32)(BLOB_FIRST - BACKED_FIRST));
        }
        goto out;
    }
    r->id = id;
    r->p = *p;
    /* 1.20: the id is taken (session NULL: nobody's yet) before the command, which waits with
       the mutex released: another task picked the same free id, and the leftover handling of
       its create (createCmd) then removed this one's resource on the host */
    base->res[id] = r;
    uint8 req[HDR + 48];
    header(req, CMD_RESOURCE_CREATE_3D, 0);
    const uint32 w[12] = {id, p->target, p->format, p->bind, p->width, p->height, p->depth, p->arraySize,
                          p->lastLevel, p->nrSamples, p->flags, 0};
    for (int i = 0; i < 12; i++) {
        put32(req + HDR + 4 * i, w[i]);
    }
    if ((rc = createCmd(req, HDR + 48, id)) != VGPU_OK) {
        base->res[id] = NULL;
        IExec->FreeVec(r);
        goto out;
    }
    r->session = s;
    base->numRes++;
    IExec->AddTail((struct List *)&s->resources, (struct Node *)&r->node);
    if (mem || p->size) {
        r->size = mem ? memSize : p->size;
        r->foreign = mem != NULL;
        /* 1.30: not cleared: the host overwrites a backing on readback and reads only what a
           client wrote (8 MB a screen-sized buffer on the emulated CPU at every resize;
           review 12-13, D L5) */
        r->backing = mem ? mem
                         : IExec->AllocVecTags(p->size, AVT_Type, MEMF_SHARED, AVT_Lock, TRUE, AVT_Alignment, 4096,
                                               TAG_DONE);
        r->ndma = r->backing ? IExec->StartDMA(r->backing, r->size, 0) : 0;
        if (r->ndma) {
            r->dma = IExec->AllocSysObjectTags(ASOT_DMAENTRY, ASODMAE_NumEntries, r->ndma, TAG_DONE);
        }
        if (r->dma == NULL) {
            if (r->ndma) {
                IExec->EndDMA(r->backing, r->size, 0);
            }
            if (r->backing && !r->foreign) {
                IExec->FreeVec(r->backing);
            }
            r->backing = NULL;
            destroyRes(r);
            rc = VGPU_ERR_NOMEM;
            goto out;
        }
        IExec->GetDMAList(r->backing, r->size, 0, r->dma);
        if ((rc = attachBacking(id, r->dma, r->ndma)) != VGPU_OK) {
            destroyRes(r);
            goto out;
        }
    }
    if (ctx != 0) {
        header(req, CMD_CTX_ATTACH_RESOURCE, ctx);
        put32(req + HDR, id);
        put32(req + HDR + 4, 0);
        if ((rc = simpleCmd(req, HDR + 8)) != VGPU_OK) {
            destroyRes(r);
            goto out;
        }
        r->ctx = ctx;
    }
    *handle = id;
    rc = VGPU_OK;
out:
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int32 APICALL m_CreateResource(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                      const struct VGPUResourceParams *p, uint32 *handle) {
    return createRes(s, ctx, p, NULL, 0, handle);
}

static int32 APICALL m_CreateResourceOn(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                        const struct VGPUResourceParams *p, APTR memory, uint32 size,
                                        uint32 *handle) {
    if (memory == NULL || size == 0) {
        return VGPU_ERR_INVALID;
    }
    return createRes(s, ctx, p, memory, size, handle);
}

/* 1.27: a scanout box inside the resource's first level (64-bit sums: no wrap), at most 8192 a
   side. QEMU's virgl SET_SCANOUT resizes its console to the box with no check of its own: a huge
   box ended the emulator, and a host texture can be 16384 or more a side (a 1-4 GB surface) */
#define MAX_SCANOUT_SIDE 8192
static BOOL boxInRes(const struct Res *r, const struct VGPUBox *box) {
    return box->w && box->h && box->w <= MAX_SCANOUT_SIDE && box->h <= MAX_SCANOUT_SIDE &&
           (uint64)box->x + box->w <= r->p.width && (uint64)box->y + box->h <= r->p.height;
}

/* 1.27: rows of pixels per row of blocks in a virgl format (virgl_hw.h): stride counts block rows.
   A compressed format missing here counts 1 (checks stay safe: only stricter) */
static uint32 blockRows(uint32 f) {
    static const uint8 astc2d[14] = {4, 4, 5, 5, 6, 5, 6, 8, 5, 6, 8, 10, 10, 12}; /* 4x4 .. 12x12 */
    static const uint8 astc3d[10] = {3, 3, 4, 4, 4, 5, 5, 5, 6, 6};                /* 3x3x3 .. 6x6x6 */
    if ((f >= 105 && f <= 116) || (f >= 143 && f <= 146) || f == 226 || (f >= 255 && f <= 258) ||
        (f >= 269 && f <= 278) || f == 395 || f == 396) { /* DXT, RGTC, LATC, ETC1, BPTC, ETC2/EAC, FXT1 */
        return 4;
    }
    if (f >= 279 && f <= 306) {
        return astc2d[(f - 279) % 14];
    }
    if (f >= 348 && f <= 367) {
        return astc3d[(f - 348) / 2];
    }
    return 1;
}

/* 1.27: a flush box cut to the resource (possibly empty: the answer still comes, for FlushResourceAsync's
   notify); out = x, y, w, h */
static void clipBox(const struct Res *r, const struct VGPUBox *box, uint32 *out) {
    uint32 x0 = box->x < r->p.width ? box->x : r->p.width, y0 = box->y < r->p.height ? box->y : r->p.height;
    uint64 x1 = (uint64)box->x + box->w, y1 = (uint64)box->y + box->h;
    x1 = x1 < r->p.width ? x1 : r->p.width;
    y1 = y1 < r->p.height ? y1 : r->p.height;
    out[0] = x0, out[1] = y0, out[2] = (uint32)x1 - x0, out[3] = (uint32)y1 - y0;
}

static int32 APICALL m_SetScanout(struct VividusIFace *Self, struct VGPUSession *s, uint32 scanout, uint32 handle,
                                  const struct VGPUBox *box) {
    IExec->MutexObtain(base->mutex);
    s->system = 1; /* 1.29: the display driver's session (never reclaimed) */
    int rc = VGPU_ERR_INVALID;
    if (handle == 0 ||
        (handle < MAX_RES && base->res[handle] && base->res[handle]->session == s && boxInRes(base->res[handle], box))) {
        uint8 req[HDR + 24];
        header(req, CMD_SET_SCANOUT, 0);
        put32(req + HDR, handle ? box->x : 0);
        put32(req + HDR + 4, handle ? box->y : 0);
        put32(req + HDR + 8, handle ? box->w : 0);
        put32(req + HDR + 12, handle ? box->h : 0);
        put32(req + HDR + 16, scanout);
        put32(req + HDR + 20, handle);
        rc = simpleCmd(req, HDR + 24);
        if (rc == VGPU_OK && scanout == 0) {
            base->scanRes = handle ? base->res[handle] : NULL;
        }
    }
    IExec->MutexRelease(base->mutex);
    if (rc == VGPU_OK && handle && scanout == 0) {
        settingsKick(); /* 1.26: ENV:Vividus/GpuClut for the driver's new screen */
    }
    return rc;
}

static int32 APICALL m_FlushResource(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle,
                                     const struct VGPUBox *box) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    if (handle < MAX_RES && base->res[handle] && base->res[handle]->session == s) {
        uint8 req[HDR + 24];
        uint32 c[4];
        clipBox(base->res[handle], box, c);
        header(req, CMD_RESOURCE_FLUSH, 0);
        put32(req + HDR, c[0]);
        put32(req + HDR + 4, c[1]);
        put32(req + HDR + 8, c[2]);
        put32(req + HDR + 12, c[3]);
        put32(req + HDR + 16, handle);
        put32(req + HDR + 20, 0);
        rc = simpleCmd(req, HDR + 24);
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

/* 1.13: the same, not waited for (the board flushes every update: the wait spun and then
   slept on the timer for each one); task notify gets sigmask when the host has answered */
static int32 APICALL m_FlushResourceAsync(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle,
                                          const struct VGPUBox *box, struct Task *notify, uint32 sigmask) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    struct Res *res = handle < MAX_RES ? base->res[handle] : NULL;
    if (res && res->session == s) {
        rc = VGPU_ERR_NOMEM;
        struct Req *r = newReq(HDR + 24, HDR);
        if (r) {
            uint32 c[4];
            clipBox(res, box, c);
            header(r->buf, CMD_RESOURCE_FLUSH, 0);
            put32(r->buf + HDR, c[0]);
            put32(r->buf + HDR + 4, c[1]);
            put32(r->buf + HDR + 8, c[2]);
            put32(r->buf + HDR + 12, c[3]);
            put32(r->buf + HDR + 16, handle);
            put32(r->buf + HDR + 20, 0);
            /* not fenced: a fence makes QEMU create a GL fence (the host's GL flushes and syncs
               for it), which cost GL programs about 8% at one flush per display frame; the
               answer comes when the flush has been done */
            r->async = 1;
            r->waiter = notify; /* signalled by processUsed when the answer comes */
            r->sigmask = notify ? sigmask : 0;
            IExec->Disable();
            r->scan = res == base->scanRes; /* 1.34: before it is queued, the answer may come at once */
            base->scanFlight += r->scan;
            IExec->Enable();
            if (queueReq(r)) {
                rc = VGPU_OK;
            } else {
                IExec->Disable();
                base->scanFlight -= r->scan;
                r->scan = 0;
                IExec->Enable();
                discardReq(r);
            }
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static struct VGPUDisplayShare *APICALL m_GetDisplayShare(struct VividusIFace *Self) { return &base->share; }

/* ---- 1.9: blob buffers in the host's GPU-visible memory (vividus.chip's board memory) ------
   With QEMU's blob=true,hostmem=N the device offers RESOURCE_BLOB and a host-visible memory
   region (virtio shared memory region 1, a 64-bit BAR). A HOST3D blob is a buffer the host
   GL keeps mappable (persistent, coherent); RESOURCE_MAP_BLOB puts it into that region at an
   offset we choose, where the CPU reads and writes it directly: no transfers. Made like
   Mesa's virgl winsys on Linux: a PIPE_RESOURCE_CREATE with the blob id in the context's
   command stream, then RESOURCE_CREATE_BLOB(HOST3D, MAPPABLE, blob id). */

/* a free, page-aligned range of the host-visible memory (offset), 0xffffffff if none. Mutex held. */
static uint32 mapAlloc(uint32 size) {
    uint32 at = 0;
    for (uint32 i = 0; i <= base->mapsUsed; i++) {
        uint32 end = i < base->mapsUsed ? base->maps[i].off : base->hostmemSize;
        if (end >= at && end - at >= size) {
            if (base->mapsUsed >= sizeof(base->maps) / sizeof(base->maps[0])) {
                return 0xffffffff;
            }
            for (uint32 j = base->mapsUsed; j > i; j--) {
                base->maps[j] = base->maps[j - 1];
            }
            base->maps[i].off = at;
            base->maps[i].size = size;
            base->mapsUsed++;
            return at;
        }
        if (i < base->mapsUsed) {
            at = (base->maps[i].off + base->maps[i].size + 4095) & ~4095U;
        }
    }
    return 0xffffffff;
}

static void mapFree(uint32 off) {
    for (uint32 i = 0; i < base->mapsUsed; i++) {
        if (base->maps[i].off == off) {
            for (uint32 j = i; j + 1 < base->mapsUsed; j++) {
                base->maps[j] = base->maps[j + 1];
            }
            base->mapsUsed--;
            return;
        }
    }
}

/* Mutex held. */
static void unmapBlob(struct Res *r) {
    uint8 req[HDR + 8];
    header(req, CMD_RESOURCE_UNMAP_BLOB, 0);
    put32(req + HDR, r->id);
    put32(req + HDR + 4, 0);
    simpleCmd(req, HDR + 8);
    mapFree(r->mapOffset);
    r->mapSize = 0;
}

static int32 APICALL m_CreateBlobBuffer(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx, uint32 size,
                                        uint32 bind, uint32 flags, uint32 *handle) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    struct Res *r = NULL;
    uint32 id = 0;
    /* 1.27: no bigger than the host-visible region (it could never be mapped; a size near 4 GB
       rounded to 0, and the host's PIPE_RESOURCE_CREATE of width 0 put the context in error) */
    if (!base->blob || size == 0 || size > base->hostmemSize || ctx == 0 || !ctxOwned(s, ctx)) {
        goto out;
    }
    size = (size + 4095) & ~4095U;
    for (uint32 i = BLOB_FIRST; i < MAX_RES && id == 0; i++) {
        if (base->res[i] == NULL) {
            id = i;
        }
    }
    rc = VGPU_ERR_NOMEM;
    if (id == 0 || (r = IExec->AllocVecTags(sizeof(*r), AVT_ClearWithValue, 0, TAG_DONE)) == NULL) {
        goto out;
    }
    uint32 blobId = ++base->nextBlobId;
    r->id = id;
    base->res[id] = r; /* 1.20: taken before the commands (see createRes) */
    /* the context makes the buffer (PIPE_BUFFER, R8, width = size) under the blob id */
    uint8 req[HDR + 8 + 48];
    header(req, CMD_SUBMIT_3D, ctx);
    put32(req + HDR, 48);
    put32(req + HDR + 4, 0);
    const uint32 w[12] = {VCMD(CCMD_PIPE_RESOURCE_CREATE, 0, 11), 0 /* PIPE_BUFFER */, 64 /* R8 */,
                          bind, size, 1, 1, 1, 0, 0, flags, blobId};
    for (int i = 0; i < 12; i++) {
        put32(req + HDR + 8 + 4 * i, w[i]);
    }
    if ((rc = simpleCmd(req, HDR + 8 + 48)) != VGPU_OK) {
        LOG(1, "blob: the context did not take the buffer (%ld)\n", (int32)rc);
        base->res[id] = NULL;
        IExec->FreeVec(r);
        goto out;
    }
    uint8 cb[HDR + 32];
    header(cb, CMD_RESOURCE_CREATE_BLOB, ctx);
    put32(cb + HDR, id);
    put32(cb + HDR + 4, 2 /* BLOB_MEM_HOST3D */);
    put32(cb + HDR + 8, 1 /* BLOB_FLAG_USE_MAPPABLE */);
    put32(cb + HDR + 12, 0 /* no guest pages */);
    put64(cb + HDR + 16, blobId);
    put64(cb + HDR + 24, size);
    if ((rc = createCmd(cb, HDR + 32, id)) != VGPU_OK) {
        LOG(1, "blob: RESOURCE_CREATE_BLOB failed (%ld)\n", (int32)rc);
        base->res[id] = NULL;
        IExec->FreeVec(r);
        goto out;
    }
    r->session = s;
    r->blob = 1;
    r->size = size;
    r->p.target = 0;
    r->p.format = 64;
    r->p.bind = bind;
    r->p.width = size;
    r->p.height = r->p.depth = r->p.arraySize = 1;
    r->p.flags = flags;
    base->numRes++;
    IExec->AddTail((struct List *)&s->resources, (struct Node *)&r->node);
    header(req, CMD_CTX_ATTACH_RESOURCE, ctx);
    put32(req + HDR, id);
    put32(req + HDR + 4, 0);
    if ((rc = simpleCmd(req, HDR + 8)) != VGPU_OK) {
        destroyRes(r);
        goto out;
    }
    r->ctx = ctx;
    *handle = id;
    rc = VGPU_OK;
out:
    IExec->MutexRelease(base->mutex);
    return rc;
}

static APTR APICALL m_MapBlob(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle, uint32 *mapInfo) {
    IExec->MutexObtain(base->mutex);
    APTR addr = NULL;
    struct Res *r = findRes(s, handle);
    if (r == NULL || !r->blob || base->hostmem == NULL) {
        goto out;
    }
    if (r->mapSize == 0) {
        uint32 off = mapAlloc(r->size);
        if (off == 0xffffffff) {
            LOG(1, "blob: no room in the host-visible memory for %lu bytes\n", r->size);
            goto out;
        }
        uint8 req[HDR + 16];
        header(req, CMD_RESOURCE_MAP_BLOB, 0);
        put32(req + HDR, r->id);
        put32(req + HDR + 4, 0);
        put64(req + HDR + 8, off);
        struct Req *q = newReq(HDR + 16, HDR + 8);
        uint8 resp[HDR + 8];
        if (q == NULL) {
            mapFree(off);
            goto out;
        }
        memcpy(q->buf, req, HDR + 16);
        uint32 t = commandSync(q, resp, sizeof(resp));
        if (t != RESP_OK_MAP_INFO) {
            LOG(1, "blob: RESOURCE_MAP_BLOB answered 0x%04lx\n", t);
            mapFree(off);
            goto out;
        }
        r->mapOffset = off;
        r->mapSize = r->size;
        r->mapInfo = get32(resp + HDR);
    }
    if (mapInfo) {
        *mapInfo = r->mapInfo;
    }
    addr = base->hostmem + r->mapOffset;
out:
    IExec->MutexRelease(base->mutex);
    return addr;
}

static int32 APICALL m_UnmapBlob(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle) {
    IExec->MutexObtain(base->mutex);
    int32 rc = VGPU_ERR_INVALID;
    struct Res *r = findRes(s, handle);
    if (r && r->blob && r->mapSize) {
        if (blobInUse(r)) {
            LOG(1, "UnmapBlob: blob %lu still backs resources: destroy them first\n", r->id);
            rc = VGPU_ERR_BUSY;
        } else {
            unmapBlob(r);
            rc = VGPU_OK;
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int32 APICALL m_GetDisplay(struct VividusIFace *Self, struct VGPUSession *s, uint32 scanout,
                                  struct VGPUDisplay *d) {
    memset(d, 0, sizeof(*d));
    if (scanout >= 16) {
        return VGPU_ERR_INVALID;
    }
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_NOMEM;
    uint8 req[HDR + 8];
    /* 16 scanouts x (rect 16 + enabled 4 + flags 4) after the header */
    struct Req *r = newReq(HDR, HDR + 16 * 24);
    if (r) {
        header(r->buf, CMD_GET_DISPLAY_INFO, 0);
        uint8 resp[HDR + 16 * 24];
        uint32 t = commandSync(r, resp, sizeof(resp));
        rc = t == RESP_OK_DISPLAY_INFO ? VGPU_OK : t == 0 ? VGPU_ERR_NODEVICE : VGPU_ERR_HOST;
        if (rc == VGPU_OK) {
            const uint8 *m = resp + HDR + 24 * scanout;
            d->width = get32(m + 8);
            d->height = get32(m + 12);
            d->enabled = get32(m + 16);
        }
    }
    if (rc == VGPU_OK && base->edid) {
        /* answer: header, size, padding, 1024 bytes of EDID */
        struct Req *e = newReq(HDR + 8, HDR + 8 + 1024);
        if (e) {
            header(req, CMD_GET_EDID, 0);
            put32(req + HDR, scanout);
            put32(req + HDR + 4, 0);
            memcpy(e->buf, req, HDR + 8);
            static uint8 resp[HDR + 8 + 1024]; /* mutex held */
            if (commandSync(e, resp, sizeof(resp)) == RESP_OK_EDID) {
                uint32 n = get32(resp + HDR);
                d->edidSize = n > 1024 ? 1024 : n;
                memcpy(d->edid, resp + HDR + 8, d->edidSize);
            }
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int32 APICALL m_DestroyResource(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle) {
    IExec->MutexObtain(base->mutex);
    struct Res *r = findRes(s, handle);
    int32 rc = r ? VGPU_OK : VGPU_ERR_INVALID;
    if (r && blobInUse(r)) {
        LOG(1, "DestroyResource: blob %lu still backs resources: destroy them first\n", r->id);
        rc = VGPU_ERR_BUSY;
    } else if (r) {
        destroyRes(r);
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static APTR APICALL m_MapResource(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle) {
    IExec->MutexObtain(base->mutex);
    struct Res *r = findRes(s, handle);
    APTR p = r ? r->backing : NULL;
    IExec->MutexRelease(base->mutex);
    return p;
}

static int32 APICALL m_ResourceInfo(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle,
                                    struct VGPUResourceInfo *info) {
    IExec->MutexObtain(base->mutex);
    struct Res *r = findRes(s, handle);
    if (r) {
        info->handle = r->id;
        info->size = r->size;
        info->backing = r->backing;
    }
    IExec->MutexRelease(base->mutex);
    return r ? VGPU_OK : VGPU_ERR_INVALID;
}

static int32 APICALL m_Submit(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx, const uint32 *words,
                              uint32 numWords, const uint32 *handles, uint32 numHandles, uint64 *fenceOut) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    /* 1.27: a bound before the arithmetic (numWords from 0x3FFFFFF9 made a 4-28 byte request and
       a ~4 GB copy); Mesa's command buffers stay far below it */
    if (!ctxOwned(s, ctx) || numWords > MAX_SUBMIT_WORDS) {
        goto out;
    }
    noteUser(s); /* 1.29 */
    rc = VGPU_ERR_NOMEM;
    uint32 len = HDR + 8 + 4 * numWords;
    struct Req *q = newReq(len, HDR);
    if (q == NULL) {
        goto out;
    }
    header(q->buf, CMD_SUBMIT_3D, ctx);
    put32(q->buf + HDR, 4 * numWords);
    put32(q->buf + HDR + 4, 0);
    /* 1.30: the stream (up to MAX_SUBMIT_WORDS) is copied with the mutex released: the request is
       this caller's until it is queued, and other tasks (the display driver's update) no longer
       wait behind the copy (review 12-13, D L7). Already little-endian. */
    if (numWords > 1024) {
        IExec->MutexRelease(base->mutex);
        memcpy(q->buf + HDR + 8, words, 4 * numWords);
        IExec->MutexObtain(base->mutex);
        /* the session or its context may have gone meanwhile (CloseSession, DestroyContext: the
           id could even be another session's now) */
        if (!sessionListed(s) || s->closing || !ctxOwned(s, ctx)) {
            discardReq(q);
            rc = VGPU_ERR_INVALID;
            goto out;
        }
    } else {
        memcpy(q->buf + HDR + 8, words, 4 * numWords);
    }
    q->wantFence = 1; /* 1.30: numbered when queued (queueDescs) */
    q->async = 1;
    /* 1.25: a command stream from the display driver's update task (vividus.chip 1.31: the draw of
       an 8-bit screen) is part of its screen update: its notify goes with the flush (kick) */
    base->holdForFlush = base->share.driverTask && IExec->FindTask(NULL) == base->share.driverTask && !base->noDefer;
    int queued = queueReq(q);
    base->holdForFlush = 0;
    if (!queued) {
        discardReq(q);
        goto out;
    }
    for (uint32 i = 0; i < numHandles; i++) {
        struct Res *r = findRes(s, handles[i]);
        if (r) {
            r->lastFence = q->fence;
        }
    }
    if (fenceOut) {
        *fenceOut = q->fence;
    }
    rc = VGPU_OK;
out:
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int transfer(struct VGPUSession *s, uint32 type, uint32 ctx, uint32 handle, const struct VGPUBox *box,
                    uint32 level, uint32 stride, uint32 layerStride, uint32 offset) {
    IExec->MutexObtain(base->mutex);
    int rc = VGPU_ERR_INVALID;
    struct Res *r = findRes(s, handle);
    if (r == NULL || r->backing == NULL || (ctx != 0 && !ctxOwned(s, ctx))) {
        goto out;
    }
    /* 1.27: the start of the box's last row (of blocks) in its last layer must lie in the backing,
       summed as the host sums it but in 64 bits. virglrenderer 1.2.0 sums it in 32 (check_iov_bounds):
       stride 0x80000000 over 3 rows passed against 12 bytes, and the host GL read (or wrote) 2-4 GB
       past them. Rows and layers count at least 1; a layer stride of 0 with a stride is the host's
       own, stride x the level's rows; a layer is at least a row apart (1D arrays: the host writes
       d rows a stride apart, h 0 made its minimum layer stride 0). Each term is checked alone, so
       the 64-bit sum cannot wrap. The last row's length the host checks against the box (within
       the resource). This catches mistakes only: command streams (RESOURCE_INLINE_WRITE,
       COPY_TRANSFER3D) and the device itself still reach the host's check, so the real fix is in
       virglrenderer */
    uint64 rows = 1, layers = 1, ls = 0;
    if (box->w) {
        uint32 bh = blockRows(r->p.format);
        uint32 lh = level < 32 ? r->p.height >> level : 0;
        rows = ((uint64)(box->h ? box->h : 1) + bh - 1) / bh;
        layers = box->d ? box->d : 1;
        ls = layerStride ? layerStride : layers > 1 ? (uint64)stride * (((lh ? lh : 1) + bh - 1) / bh) : 0;
        if (layers > 1 && ls < stride) {
            ls = stride;
        }
        uint64 down = (rows - 1) * stride, deep = layers > 1 && ls >= r->size ? r->size : (layers - 1) * ls;
        if (offset >= r->size || down >= r->size || deep >= r->size || offset + down + deep >= r->size) {
            goto out;
        }
    }
    /* (with CacheOps) write back what the CPU wrote (to host) / drop stale lines before the
       device writes (from host): only the bytes the box covers (rows and layers as above), the
       whole backing when the stride is not given */
    uint32 from = 0, len = r->size;
    if (stride && box->w) {
        uint64 span = (layers - 1) * ls + rows * stride;
        from = offset;
        len = span < r->size - offset ? (uint32)span : r->size - offset;
    }
    if (base->cacheOps) {
        IExec->CacheClearE(r->backing + from, len, CACRF_ClearD);
    }
    uint8 req[HDR + 48];
    header(req, type, ctx);
    const uint32 b[6] = {box->x, box->y, box->z, box->w, box->h, box->d};
    for (int i = 0; i < 6; i++) {
        put32(req + HDR + 4 * i, b[i]);
    }
    put64(req + HDR + 24, offset);
    put32(req + HDR + 32, r->id);
    put32(req + HDR + 36, level);
    put32(req + HDR + 40, stride);
    put32(req + HDR + 44, layerStride);
    uint64 f = 0;
    /* 1.18: a transfer into the scanout is the first half of the board's screen update: its
       notify goes with the flush that follows (kick). 1.25: so is any transfer to the host by the
       display driver's update task (vividus.chip 1.31 draws 8-bit screens on the host: their bytes
       and palette go into textures, and a draw into the scanout follows, then the flush) */
    base->xferScan = type == CMD_TRANSFER_TO_HOST_3D &&
                     (r == base->scanRes || (base->share.driverTask && IExec->FindTask(NULL) == base->share.driverTask));
    base->holdForFlush = base->xferScan && !base->noDefer;
    rc = fencedCmd(req, HDR + 48, &f);
    base->holdForFlush = base->xferScan = 0;
    if (rc == VGPU_OK) {
        r->lastFence = f;
        if (type == CMD_TRANSFER_FROM_HOST_3D) {
            r->readBack = 1;
        }
    }
out:
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int32 APICALL m_TransferToHost(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                      uint32 handle, const struct VGPUBox *box, uint32 level, uint32 stride,
                                      uint32 layerStride, uint32 offset) {
    return transfer(s, CMD_TRANSFER_TO_HOST_3D, ctx, handle, box, level, stride, layerStride, offset);
}

static int32 APICALL m_TransferFromHost(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                        uint32 handle, const struct VGPUBox *box, uint32 level, uint32 stride,
                                        uint32 layerStride, uint32 offset) {
    return transfer(s, CMD_TRANSFER_FROM_HOST_3D, ctx, handle, box, level, stride, layerStride, offset);
}

static int32 APICALL m_Wait(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle, int32 timeoutMs) {
    IExec->MutexObtain(base->mutex);
    struct Res *r = findRes(s, handle);
    /* fast path (Mesa asks "busy?" once per draw): the resource's last fence is known to be done
       and there is no read-back to make visible, so neither the device nor the queue needs a look */
    if (r && (r->lastFence == 0 || doneNow() >= r->lastFence) && !(r->readBack && r->backing)) {
        IExec->MutexRelease(base->mutex);
        return VGPU_OK;
    }
    int rc = r ? resIdle(r, timeoutMs) : VGPU_ERR_INVALID;
    reap();
    IExec->MutexRelease(base->mutex);
    return rc;
}

static int32 APICALL m_WaitFence(struct VividusIFace *Self, struct VGPUSession *s, uint64 fence,
                                 int32 timeoutMs) {
    /* 1.17: a fence that has passed already returns at once, without the mutex and reap()
       (the next request reaps anyway) */
    if (fence == 0 || doneNow() >= fence) {
        return VGPU_OK;
    }
    int rc = waitFence(fence, timeoutMs);
    /* 1.20: the reap only if the mutex is free. The display driver waits here from FreeCardMem
       and WaitBlitter, which graphics.library may call while this library holds the mutex and
       waits for a graphics lock the caller holds (a bitmap freed under the mutex): never wait
       for the mutex here. The next request reaps anyway. */
    if (IExec->MutexAttempt(base->mutex)) {
        reap();
        IExec->MutexRelease(base->mutex);
    }
    return rc;
}
