/* Copyright 2026 the vividus.library authors. SPDX-License-Identifier: MIT (see library/LICENSE) */
/* vgpu_gpupresent.c -- part of vividus.library, included by vgpu.c (see there): GPU presents (1.11): GL frames into blob board memory by the host GPU, snapshots. */

/* ---- 1.11: GL frames into blob board memory by the host GPU ----
   With the board's memory in a mapped blob (vividus.chip on QEMU's blob=true,hostmem=), the
   window's off-screen bitmap lies where the host GPU can write it. Then a compute shader reads
   the frame (texel fetch, the frame resource's format) and writes the bitmap's bytes, instead
   of TRANSFER_FROM_HOST, where QEMU's main thread waited for the frame and copied it with its
   CPU (Seascape 32-bit: ~1.8 ms of a ~6 ms frame). It runs in the library's own context, so
   the client's GL state is not touched; the frame was rendered in the client's context, and
   virglrenderer's switch to another context flushes it (QEMU's own display relies on the
   same). Checked against the transfer byte for byte (vividustest gpupresent): rows as they are,
   flipped for resources created with VIRGL_RESOURCE_Y_0_TOP. Constants: [0] d0 dp w h,
   [1] sx sy flipBase -, [2] rowStep rowStart - flip. */
static const char csPresent32[] =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..2]\n"
    "DCL TEMP[0..5]\n"
    "IMM[0] UINT32 {64, 4, 0, 0}\n"
    "IMM[1] FLT32 {255.0, 0.5, 0.0, 0.0}\n"
    "IMM[2] UINT32 {8, 16, 24, 0}\n"
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "USLT TEMP[0].z, TEMP[0].xxxx, CONST[0][0].zzzz\n"
    "UIF TEMP[0].zzzz\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][2].xxxx, CONST[0][2].yyyy\n"
    "UADD TEMP[1].x, CONST[0][1].xxxx, TEMP[0].xxxx\n"
    "UADD TEMP[1].y, CONST[0][1].yyyy, TEMP[0].yyyy\n"
    "INEG TEMP[1].w, TEMP[0].yyyy\n"
    "UADD TEMP[1].z, CONST[0][1].zzzz, TEMP[1].wwww\n"
    "UCMP TEMP[1].y, CONST[0][2].wwww, TEMP[1].zzzz, TEMP[1].yyyy\n"
    "MOV TEMP[1].zw, IMM[0].wwww\n"
    "TXF TEMP[2], TEMP[1], SAMP[0], 2D\n"
    "MAD TEMP[2], TEMP[2], IMM[1].xxxx, IMM[1].yyyy\n"
    "F2U TEMP[3], TEMP[2]\n"
    "SHL TEMP[4].x, TEMP[3].xxxx, IMM[2].xxxx\n"
    "SHL TEMP[4].y, TEMP[3].yyyy, IMM[2].yyyy\n"
    "SHL TEMP[4].z, TEMP[3].zzzz, IMM[2].zzzz\n"
    "OR TEMP[4].x, TEMP[4].xxxx, TEMP[4].yyyy\n"
    "OR TEMP[4].x, TEMP[4].xxxx, TEMP[4].zzzz\n"
    "OR TEMP[4].x, TEMP[4].xxxx, TEMP[3].wwww\n"
    "UMAD TEMP[5].x, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "UMAD TEMP[5].x, TEMP[0].xxxx, IMM[0].yyyy, TEMP[5].xxxx\n"
    "STORE BUFFER[0].x, TEMP[5].xxxx, TEMP[4].xxxx\n"
    "ENDIF\n"
    "END\n";

/* R5G6B5PC: two pixels per word (low half first: little-endian 565), edge words merged */
static const char csPresent16[] =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..2]\n"
    "DCL TEMP[0..9]\n"
    "IMM[0] UINT32 {64, 4294967292, 4, 0}\n"
    "IMM[1] FLT32 {31.0, 63.0, 0.5, 0.0}\n"
    "IMM[2] UINT32 {11, 5, 16, 65535}\n"
    "IMM[3] INT32 {1, 0, 2, 0}\n"
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][2].xxxx, CONST[0][2].yyyy\n"
    "UMAD TEMP[0].z, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "AND TEMP[0].w, TEMP[0].zzzz, IMM[0].yyyy\n"
    "UMAD TEMP[0].w, TEMP[0].xxxx, IMM[0].zzzz, TEMP[0].wwww\n"
    "UMAD TEMP[1].x, CONST[0][0].zzzz, IMM[3].zzzz, TEMP[0].zzzz\n"
    "USLT TEMP[1].y, TEMP[0].wwww, TEMP[1].xxxx\n"
    "UIF TEMP[1].yyyy\n"
    "INEG TEMP[1].z, TEMP[0].zzzz\n"
    "UADD TEMP[1].z, TEMP[0].wwww, TEMP[1].zzzz\n"
    "ISHR TEMP[2].x, TEMP[1].zzzz, IMM[3].xxxx\n"
    "UADD TEMP[2].y, TEMP[2].xxxx, IMM[3].xxxx\n"
    "ISGE TEMP[3].x, TEMP[2].xxxx, IMM[3].yyyy\n"
    "ISLT TEMP[3].z, TEMP[2].xxxx, CONST[0][0].zzzz\n"
    "AND TEMP[3].x, TEMP[3].xxxx, TEMP[3].zzzz\n"
    "ISGE TEMP[3].y, TEMP[2].yyyy, IMM[3].yyyy\n"
    "ISLT TEMP[3].w, TEMP[2].yyyy, CONST[0][0].zzzz\n"
    "AND TEMP[3].y, TEMP[3].yyyy, TEMP[3].wwww\n"
    "UADD TEMP[4].y, CONST[0][1].yyyy, TEMP[0].yyyy\n"
    "INEG TEMP[4].w, TEMP[0].yyyy\n"
    "UADD TEMP[4].z, CONST[0][1].zzzz, TEMP[4].wwww\n"
    "UCMP TEMP[4].y, CONST[0][2].wwww, TEMP[4].zzzz, TEMP[4].yyyy\n"
    "MOV TEMP[4].zw, IMM[3].yyyy\n"
    "IMAX TEMP[2].x, TEMP[2].xxxx, IMM[3].yyyy\n"
    "UADD TEMP[4].x, CONST[0][1].xxxx, TEMP[2].xxxx\n"
    "TXF TEMP[5], TEMP[4], SAMP[0], 2D\n"
    "UADD TEMP[4].x, CONST[0][1].xxxx, TEMP[2].yyyy\n"
    "TXF TEMP[6], TEMP[4], SAMP[0], 2D\n"
    "MAD TEMP[5].xz, TEMP[5], IMM[1].xxxx, IMM[1].zzzz\n"
    "MAD TEMP[5].y, TEMP[5].yyyy, IMM[1].yyyy, IMM[1].zzzz\n"
    "MAD TEMP[6].xz, TEMP[6], IMM[1].xxxx, IMM[1].zzzz\n"
    "MAD TEMP[6].y, TEMP[6].yyyy, IMM[1].yyyy, IMM[1].zzzz\n"
    "F2U TEMP[5].xyz, TEMP[5]\n"
    "F2U TEMP[6].xyz, TEMP[6]\n"
    "SHL TEMP[7].x, TEMP[5].xxxx, IMM[2].xxxx\n"
    "SHL TEMP[7].y, TEMP[5].yyyy, IMM[2].yyyy\n"
    "OR TEMP[7].x, TEMP[7].xxxx, TEMP[7].yyyy\n"
    "OR TEMP[7].x, TEMP[7].xxxx, TEMP[5].zzzz\n"
    "SHL TEMP[7].z, TEMP[6].xxxx, IMM[2].xxxx\n"
    "SHL TEMP[7].w, TEMP[6].yyyy, IMM[2].yyyy\n"
    "OR TEMP[7].z, TEMP[7].zzzz, TEMP[7].wwww\n"
    "OR TEMP[7].z, TEMP[7].zzzz, TEMP[6].zzzz\n"
    "AND TEMP[8].x, TEMP[3].xxxx, TEMP[3].yyyy\n"
    "MOV TEMP[9].x, IMM[3].yyyy\n"
    "NOT TEMP[8].y, TEMP[8].xxxx\n"
    "UIF TEMP[8].yyyy\n"
    "LOAD TEMP[9].x, BUFFER[0], TEMP[0].wwww\n"
    "ENDIF\n"
    "AND TEMP[8].z, TEMP[9].xxxx, IMM[2].wwww\n"
    "UCMP TEMP[8].z, TEMP[3].xxxx, TEMP[7].xxxx, TEMP[8].zzzz\n"
    "USHR TEMP[8].w, TEMP[9].xxxx, IMM[2].zzzz\n"
    "UCMP TEMP[8].w, TEMP[3].yyyy, TEMP[7].zzzz, TEMP[8].wwww\n"
    "SHL TEMP[8].w, TEMP[8].wwww, IMM[2].zzzz\n"
    "OR TEMP[8].z, TEMP[8].zzzz, TEMP[8].wwww\n"
    "STORE BUFFER[0].x, TEMP[0].wwww, TEMP[8].zzzz\n"
    "ENDIF\n"
    "END\n";

#define PV_SHADER32 1
#define PV_SHADER16 2
#define PV_SAMPLER 3
#define PV_VIEW(id) (0x10000 + (id))

/* a SUBMIT_3D in ctx with a fence; the fence (0: not sent). Mutex held. */
static uint64 submitFenced(uint32 ctx, const uint32 *words, uint32 n) {
    struct Req *q = newReq(HDR + 8 + 4 * n, HDR);
    if (q == NULL) {
        return 0;
    }
    header(q->buf, CMD_SUBMIT_3D, ctx);
    put32(q->buf + HDR, 4 * n);
    put32(q->buf + HDR + 4, 0);
    memcpy(q->buf + HDR + 8, words, 4 * n);
    q->wantFence = 1; /* 1.30: numbered when queued (queueDescs) */
    q->async = 1;
    if (!queueReq(q)) {
        discardReq(q);
        return 0;
    }
    return q->fence;
}

static int ctxAttach(uint32 ctx, uint32 id, int attach) {
    uint8 req[HDR + 8];
    header(req, attach ? CMD_CTX_ATTACH_RESOURCE : CMD_CTX_DETACH_RESOURCE, ctx);
    put32(req + HDR, id);
    put32(req + HDR + 4, 0);
    return simpleCmd(req, HDR + 8);
}

/* the mapped blob that holds [p, p + len), or NULL. Mutex held. */
static struct Res *blobHolding(const uint8 *p, uint32 len) {
    if (base->hostmem == NULL) {
        return NULL;
    }
    for (uint32 i = BLOB_FIRST; i < MAX_RES; i++) {
        struct Res *r = base->res[i];
        if (r && r->blob && r->mapSize) {
            const uint8 *lo = base->hostmem + r->mapOffset;
            if (p >= lo && p + len <= lo + r->mapSize) {
                return r;
            }
        }
    }
    return NULL;
}

/* The present context with its kernels and blob as buffer 0. Mutex held. */
static int gpuPresentSetUp(struct Res *blob);
static int gpuPresentReady(struct Res *blob) {
    if (base->pSetup) {
        return 0; /* 1.20: another task sets it up (the mutex is released while it waits): this
                     frame goes the other way */
    }
    int ready = base->pctx != 0 && base->pReady && base->pBlob == blob->id;
    if (!ready) {
        base->pSetup = 1;
        ready = gpuPresentSetUp(blob);
        base->pSetup = 0;
    }
    return ready;
}

/* Mutex held (released while waiting); base->pSetup set. */
static int gpuPresentSetUp(struct Res *blob) {
    if (base->pctx == 0) {
        uint32 ctx = 0;
        for (uint32 c = 1; c <= MAX_CTX && ctx == 0; c++) {
            if (!(base->ctxUsed & (1ULL << (c - 1)))) {
                ctx = c;
            }
        }
        if (ctx == 0) {
            return 0;
        }
        base->ctxUsed |= 1ULL << (ctx - 1); /* 1.20: taken before the command (m_CreateContext) */
        uint8 req[HDR + 72];
        static const char name[] = "vividus present";
        header(req, CMD_CTX_CREATE, ctx);
        put32(req + HDR, sizeof(name) - 1);
        put32(req + HDR + 4, 0);
        memset(req + HDR + 8, 0, 64);
        memcpy(req + HDR + 8, name, sizeof(name) - 1);
        if (simpleCmd(req, HDR + 72) != VGPU_OK) {
            base->ctxUsed &= ~(1ULL << (ctx - 1));
            return 0;
        }
        base->pctx = ctx;
    }
    if (!base->pReady || base->pBlob != blob->id) {
        uint32 *w = IExec->AllocVecTags(4 * (64 + (sizeof(csPresent32) + sizeof(csPresent16)) / 4), AVT_Type,
                                        MEMF_SHARED, TAG_DONE);
        if (w == NULL) {
            return 0;
        }
        struct VStream s = {w, 0, 64 + (sizeof(csPresent32) + sizeof(csPresent16)) / 4};
        if (!base->pReady) {
            vsShader(&s, PV_SHADER32, SHADER_COMPUTE, csPresent32, sizeof(csPresent32), 1024);
            vsShader(&s, PV_SHADER16, SHADER_COMPUTE, csPresent16, sizeof(csPresent16), 1024);
            vsPut(&s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_STATE, 9));
            vsPut(&s, PV_SAMPLER);
            vsPut(&s, 2 | (2 << 3) | (2 << 6) | (2 << 11)); /* clamp to edge, nearest, no mipmaps */
            for (int i = 0; i < 7; i++) {
                vsPut(&s, 0);
            }
            vsPut(&s, VCMD(CCMD_BIND_SAMPLER_STATES, 0, 3));
            vsPut(&s, 5);
            vsPut(&s, 0);
            vsPut(&s, PV_SAMPLER);
        }
        if (base->pBlob != blob->id) {
            if (base->pBlob) {
                ctxAttach(base->pctx, base->pBlob, 0);
            }
            base->pBlob = 0;
            if (ctxAttach(base->pctx, blob->id, 1) != VGPU_OK) {
                IExec->FreeVec(w);
                return 0;
            }
            vsPut(&s, VCMD(CCMD_SET_SHADER_BUFFERS, 0, 5));
            vsPut(&s, 5);
            vsPut(&s, 0);
            vsPut(&s, 0);
            vsPut(&s, blob->mapSize);
            vsPut(&s, blob->id);
        }
        uint32 errs = base->hostErrors;
        uint64 f = submitFenced(base->pctx, w, s.n);
        IExec->FreeVec(w);
        if (f == 0 || waitFenceReleased(f, 2000) != VGPU_OK || base->hostErrors != errs) {
            LOG(0, "GPU presents: setup failed (host errors %lu)\n", base->hostErrors - errs);
            base->noGpuPresent = 1;
            base->gpuPresentFailed = 1;
            return 0;
        }
        base->gpuPresentFailed = 0;
        base->pReady = 1;
        base->pBlob = blob->id;
        base->pVerified = 0; /* 1.29: checked again on its first frame */
    }
    return 1;
}

static uint64 gpuPresentRaw(struct Res *blob, struct Res *fr, const uint8 *rows, uint32 bpr, const struct VGPUBox *box,
                            uint32 w, uint32 h, uint32 lpf, int barrier);

/* 1.29: the GPU present's check on a blob's first frame. Its kernels were trusted once their
   set-up raised no host error, but virglrenderer reports nothing for a command stream it
   rejects (it only stops that context), so a host that cannot run them (no compute shaders, a
   compile difference, a smaller shader-buffer limit) showed black or stale GL windows (review
   12-13, C H2). A small texture of known bytes, uploaded, is presented into the first rows of
   the real target (which the frame's own present writes over right after) and the bytes compared.
   1: right; 0: wrong bytes after a finished fence (GPU presents off for the boot); -1: the box
   too small to tell, or no test texture (a later frame; after 8 such, unchecked: pVerifyTries
   is never reset); -2: it did not finish (not judged until the next session). Mutex held
   (recursive: createRes and transfer take it again). */
static int gpuPresentVerify(struct Res *blob, struct Res *fr, const uint8 *rows, uint32 bpr, uint32 w, uint32 h,
                            uint32 lpf, int barrier) {
    const uint32 tw = 3, th = 2, bpp = lpf == PIXF_R5G6B5PC ? 2 : 4;
    uint32 fmt = virglFormatOf(lpf);
    if (w < tw || h < th || fmt == 0 || fr->session == NULL) {
        return -1;
    }
    struct VGPUResourceParams p = {2 /* TEXTURE_2D */, fmt, (1 << 1) | (1 << 3), tw, th, 1, 1, 0, 0, 0, tw * th * bpp};
    uint32 handle = 0;
    if (createRes(fr->session, fr->ctx, &p, NULL, 0, &handle) != VGPU_OK) {
        return ++base->pVerifyTries > 8 ? 1 : -1; /* (no texture: after 8 tries, unchecked) */
    }
    struct Res *t = findRes(fr->session, handle);
    int ok = -1;
    if (t && t->backing) {
        for (uint32 i = 0; i < tw * th * bpp; i++) {
            t->backing[i] = (uint8)(i * 37 + 11);
        }
        struct VGPUBox bx = {0, 0, 0, tw, th, 1};
        uint64 f = 0;
        if (transfer(fr->session, CMD_TRANSFER_TO_HOST_3D, fr->ctx, handle, &bx, 0, tw * bpp, 0, 0) == VGPU_OK &&
            (f = gpuPresentRaw(blob, t, rows, bpr, &bx, tw, th, lpf, barrier)) != 0 &&
            waitFenceReleased(f, 2000) == VGPU_OK) {
            ok = 1;
            for (uint32 y = 0; y < th; y++) {
                for (uint32 x = 0; x < tw * bpp; x++) {
                    ok &= rows[y * bpr + x] == t->backing[y * tw * bpp + x];
                }
            }
        } else {
            ok = 2; /* not finished (a host compiling the kernel slowly, say): not judged */
        }
    }
    if (t) {
        destroyRes(t);
    }
    return ok == 2 ? -2 : ok;
}

/* Writes box (w x h of it) of frame resource fr into the bitmap rows at 'rows' (pitch bpr) in
   blob. The fence to wait for before the bitmap is read (0: not done, use the transfer).
   barrier (1.24): after an earlier piece of the same frame, whose edge words (16 bits) this one
   may read and merge. Mutex held. */
static uint64 gpuPresent(struct Res *blob, struct Res *fr, const uint8 *rows, uint32 bpr,
                         const struct VGPUBox *box, uint32 w, uint32 h, uint32 lpf, int barrier) {
    if (base->gpuPresentWrong || !gpuPresentReady(blob)) {
        return 0;
    }
    if (!base->pVerified) {
        /* 1.29: checked on the blob's first frame big enough. The check releases the mutex while
           it waits, so this frame then goes the transfer way (fr may be gone meanwhile); one
           check at a time */
        if (base->pVerifying) {
            return 0;
        }
        base->pVerifying = 1;
        int v = gpuPresentVerify(blob, fr, rows, bpr, w, h, lpf, barrier);
        base->pVerifying = 0;
        if (v == 0) {
            LOG(0, "GPU presents: the host's result was wrong: frames go through transfers for this boot\n");
            base->gpuPresentWrong = 1;
        } else if (v > 0) {
            base->pVerified = 1;
            base->gpuPresentFailed = 0;
        } else if (v == -2) {
            base->pVerified = 1; /* not judged: again at the next OpenSession */
            LOG(1, "GPU presents: the check did not finish in 2 s (again with the next program)\n");
        }
        return 0;
    }
    return gpuPresentRaw(blob, fr, rows, bpr, box, w, h, lpf, barrier);
}

static uint64 gpuPresentRaw(struct Res *blob, struct Res *fr, const uint8 *rows, uint32 bpr, const struct VGPUBox *box,
                            uint32 w, uint32 h, uint32 lpf, int barrier) {
    uint32 bw[96];
    struct VStream s = {bw, 0, 96};
    if (barrier) {
        vsPut(&s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
        vsPut(&s, 2 /* PIPE_BARRIER_SHADER_BUFFER */);
    }
    if (!fr->pview) {
        LOG(1, "GPU present: frame %lu: target %lu format %lu bind 0x%lx %lux%lu depth %lu array %lu levels %lu "
               "samples %lu flags 0x%lx\n", fr->id, fr->p.target, fr->p.format, fr->p.bind, fr->p.width, fr->p.height,
            fr->p.depth, fr->p.arraySize, fr->p.lastLevel, fr->p.nrSamples, fr->p.flags);
        if (ctxAttach(base->pctx, fr->id, 1) != VGPU_OK) {
            return 0;
        }
        vsPut(&s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6));
        vsPut(&s, PV_VIEW(fr->id));
        vsPut(&s, fr->id);
        vsPut(&s, fr->p.format | (2 /* PIPE_TEXTURE_2D */ << 24));
        vsPut(&s, 0);
        vsPut(&s, 0);
        vsPut(&s, 0 | (1 << 3) | (2 << 6) | (3 << 9));
        fr->pview = 1;
    }
    int b16 = lpf == PIXF_R5G6B5PC;
    uint32 words = b16 ? (2 + 2 * w + 3) / 4 : w;
    vsPut(&s, VCMD(CCMD_SET_SAMPLER_VIEWS, 0, 3));
    vsPut(&s, 5);
    vsPut(&s, 0);
    vsPut(&s, PV_VIEW(fr->id));
    vsPut(&s, VCMD(CCMD_BIND_SHADER, 0, 2));
    vsPut(&s, b16 ? PV_SHADER16 : PV_SHADER32);
    vsPut(&s, 5);
    /* 1.29: 16-bit rows that share an edge word (bpr - 2w < 4) in two passes, even rows then odd,
       with a barrier between: in one dispatch two threads stored the shared word and one row's
       pixel was lost (review 12-13, A M1); vividus.chip's kernels split them the same way */
    int split = b16 && h > 1 && bpr < 2 * w + 4;
    for (int pass = 0; pass < (split ? 2 : 1); pass++) {
        uint32 rowsThis = split ? (pass == 0 ? (h + 1) / 2 : h / 2) : h;
        if (pass) {
            vsPut(&s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
            vsPut(&s, 2 /* PIPE_BARRIER_SHADER_BUFFER */);
        }
        vsPut(&s, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 12));
        vsPut(&s, 5);
        vsPut(&s, 0);
        vsPut(&s, (uint32)(rows - (base->hostmem + blob->mapOffset)));
        vsPut(&s, bpr);
        vsPut(&s, w);
        vsPut(&s, h);
        vsPut(&s, box->x);
        vsPut(&s, box->y);
        vsPut(&s, fr->p.height - 1 - box->y);
        vsPut(&s, 0);
        vsPut(&s, split ? 2 : 1); /* rowStep */
        vsPut(&s, (uint32)pass); /* rowStart */
        vsPut(&s, 0);
        vsPut(&s, (fr->p.flags & 1 /* VIRGL_RESOURCE_Y_0_TOP */) ? ~0u : 0);
        vsPut(&s, VCMD(CCMD_LAUNCH_GRID, 0, 8));
        vsPut(&s, 64);
        vsPut(&s, 1);
        vsPut(&s, 1);
        vsPut(&s, (words + 63) / 64);
        vsPut(&s, rowsThis);
        vsPut(&s, 1);
        vsPut(&s, 0);
        vsPut(&s, 0);
    }
    /* 1.29: the board's CPU paths read the result through the persistent mapping: GL asks for
       this barrier before the fence (coherent mapping or not; some host drivers need it; review
       12-13, A L3) */
    vsPut(&s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
    vsPut(&s, 1 /* PIPE_BARRIER_MAPPED_BUFFER */);
    if (s.n > s.max) {
        return 0;
    }
    return submitFenced(base->pctx, bw, s.n);
}

/* 1.12: the asynchronous GPU present reads a snapshot of the frame, not the frame: the client
   renders its next frame into the same texture while the present's shader may still run (in
   another context). The snapshot is a texture of the client's context, the copy runs there
   (RESOURCE_COPY_REGION, ordered after the frame's rendering; GPU memory to GPU memory). The
   caller has waited for the previous present, which read the snapshot. Mutex held. */
static struct Res *snapshotOf(struct VGPUSession *s, uint32 ctx, struct Res *fr) {
    struct Res *sn = s->snap ? findRes(s, s->snap) : NULL;
    if (sn && (sn->p.width != fr->p.width || sn->p.height != fr->p.height || sn->p.format != fr->p.format ||
               sn->p.flags != fr->p.flags || sn->ctx != ctx)) {
        destroyRes(sn);
        sn = NULL;
        s->snap = 0;
    }
    if (sn == NULL) {
        struct VGPUResourceParams p = fr->p;
        p.bind = (1 << 1) | (1 << 3); /* render target (copy destination), sampler view */
        p.lastLevel = 0;
        p.nrSamples = 0;
        p.size = 0; /* no backing: it lives on the host only */
        uint32 h = 0;
        if (createRes(s, ctx, &p, NULL, 0, &h) != VGPU_OK) {
            return NULL;
        }
        s->snap = h;
        sn = findRes(s, h);
        if (sn == NULL) {
            return NULL;
        }
    }
    uint32 w[14];
    struct VStream c = {w, 0, 14};
    vsPut(&c, VCMD(CCMD_RESOURCE_COPY_REGION, 0, 13));
    vsPut(&c, sn->id);
    vsPut(&c, 0);
    vsPut(&c, 0);
    vsPut(&c, 0);
    vsPut(&c, 0);
    vsPut(&c, fr->id);
    vsPut(&c, 0);
    vsPut(&c, 0);
    vsPut(&c, 0);
    vsPut(&c, 0);
    vsPut(&c, fr->p.width);
    vsPut(&c, fr->p.height);
    vsPut(&c, 1);
    return submitFenced(ctx, w, c.n) ? sn : NULL;
}
