/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * flush.c -- the flush task: shows the screen bitmap graphics.library drew on the host.
 *
 * The scanout is a virgl resource whose backing is the visible origin of the screen bitmap
 * itself (X8R8G8B8 for A8R8G8B8 screens, B5G6R5 for R5G6B5PC: the same bytes). CLUT screens
 * (1.31): the host draws the scanout from the screen's bytes and the palette (clut.c); where
 * that path's self-test failed, a 32-bit shadow filled through the palette by the CPU.
 *
 * What changed: the 2D functions in blit.c report the rectangles they drew (BIF_BLITTER); the
 * soft pointer's rectangles when it moved (bi->MouseRect); the compositor's areas (compose.c);
 * those of vividus.library's GL presents (VGPUDisplayShare: their WaitBlitter calls do not
 * count, the library hands over what they changed, and no update runs while a direct present
 * is between its write and its pointer repair). A WaitBlitter that counts (a program about to
 * write into board memory itself, as into a locked bitmap) has the whole visible screen shown,
 * in that update and the next, and the whole screen once a second anyway. 1.39: an update sends
 * up to four rectangles (addBox) and one flush of the box around them. -DVGC_DIRECTACCESS: the
 * older regime (GRANTDIRECTACCESS: graphics.library draws everything with the CPU and only calls
 * WaitBlitter first), whole screens after each WaitBlitter. Each tick is the mode's refresh rate.
 *
 * Updates are paced: they get at most half of the host's time (paceOpen). QEMU's main thread copies each
 * rectangle into the scanout, a flush may read the display back (stock egl-headless reads it
 * whole for every flush, Celeritas only the flushed box and only for a VNC client, SDL never),
 * and the GL work waits behind them in the same queue: updating at every change made Seascape
 * drop from 35 to 9 fps. What changes meanwhile is collected for the next update.
 *
 * The tick is also the vblank: GetVSyncState toggles, WaitVerticalSync waiters wake, and
 * bi->SoftInterrupt is caused while SetInterrupt has enabled it. 1.36: while this task waits for
 * the host (seconds when it stalls), the "vividus vblank" task makes them (vblankTask).
 *
 * Lessons: priority 10 (lower starves under 2D load),
 * CreateTaskTags (not AllocVec + AddTask), never AbortIO the timer request (races
 * timer.device's reply), let it run out instead.
 */
#include "vgc.h"
#include <proto/exec.h>

extern struct ExecIFace *g_IExec;
#ifdef VGC_TIMING
extern uint64 g_tTransfer, g_tFlush;
#ifdef VGC_TIMING
extern uint64 g_gpuWaitUs[4];
extern uint32 g_gpuWaitN[4];
#endif
#endif

static uint64 upTime(struct VGC *v) {
    struct TimeVal tv;
    v->ITimer->GetUpTime(&tv);
    return (uint64)tv.Seconds * 1000000 + tv.Microseconds;
}

static uint64 readTB(void) {
    uint32 hi, lo, hi2;
    do {
        __asm__ volatile("mftbu %0" : "=r"(hi));
        __asm__ volatile("mftb %0" : "=r"(lo));
        __asm__ volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64)hi << 32) | lo;
}

/* Microseconds since boot (GetUpTime's clock). 1.38: from the CPU's time base, as vividus.library
   does since 1.17: GetUpTime is a system call, slow under emulation, and the flush task, the
   composites and WaitTOF read the clock 1-2 thousand times a second (review 12-13, D L1). Set up
   against GetUpTime and checked against it once a second later; only on CPU families with the
   classic mftb/mftbu (QEMU's AmigaOne and Pegasos II); Book E cores (Sam460ex) keep GetUpTime. */
uint64 vgc_UsNow(void) {
    struct VGC *v = g_vgc;
    if (v == NULL || v->ITimer == NULL) {
        return 0;
    }
    if (v->tbState > 0) {
        uint64 d = readTB() - v->tbTb0;
        uint64 us = v->tbUp0 + d / v->tbSpeed * 1000000 + d % v->tbSpeed * 1000000 / v->tbSpeed;
        if (v->tbState == 1 && us - v->tbUp0 >= 1000000) {
            uint64 up = upTime(v), a = us - v->tbUp0, b = up - v->tbUp0;
            if ((a > b ? a - b : b - a) > b / 100) {
                v->tbState = -1;
                v->IExec->DebugPrintF("[vividus.chip] time base (%lu Hz) does not match GetUpTime: GetUpTime kept\n",
                                      (uint32)v->tbSpeed);
                return up;
            }
            v->tbState = 2;
        }
        return us;
    }
    if (v->tbState == 0) {
        struct ExecIFace *IExec = v->IExec;
        uint64 speed = 0;
        uint32 family = CPUFAMILY_UNKNOWN;
        IExec->Forbid();
        if (v->tbState == 0) {
            IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, GCIT_Family, &family, TAG_DONE);
            int classic = family == CPUFAMILY_60X || family == CPUFAMILY_7X0 || family == CPUFAMILY_74XX ||
                          family == CPUFAMILY_E300 || family == CPUFAMILY_PA6T;
            if (classic && speed >= 1000000 && speed <= 10000000000ULL) {
                v->tbSpeed = speed;
                v->tbUp0 = upTime(v);
                v->tbTb0 = readTB();
                v->tbState = 1;
            } else {
                v->tbState = -1;
            }
        }
        IExec->Permit();
        if (v->tbState > 0) {
            return vgc_UsNow();
        }
    }
    return upTime(v);
}

static void findTimer(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    IExec->Forbid();
    struct Library *tb = (struct Library *)IExec->FindName(&((struct ExecBase *)IExec->Data.LibBase)->DeviceList,
                                                          "timer.device");
    struct TimerIFace *t = tb ? (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL) : NULL;
    if (t && t->GetUpTime == NULL) { /* listed before its interface is filled in (boot) */
        IExec->DropInterface((struct Interface *)t);
        t = NULL;
    }
    v->ITimer = t;
    IExec->Permit();
}

void vgc_WaitVblank(void) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = v->IExec;
    if (!v->flushRunning) {
        return;
    }
    BYTE sig = IExec->AllocSignal(-1);
    if (sig < 0) {
        return;
    }
    uint32 mask = 1UL << sig;
    int slot = -1;
    IExec->Forbid();
    for (int i = 0; i < MAX_WAITERS && slot < 0; i++) {
        if (v->waiters[i] == NULL) {
            slot = i;
            v->waiterSig[i] = mask;
            v->waiters[i] = IExec->FindTask(NULL);
        }
    }
    IExec->Permit();
    if (slot >= 0) {
        IExec->Wait(mask);
    } else {
        /* 1.17: every slot taken (returning at once made such callers spin): wait for the next
           tick on a timer, a millisecond at a time, at most 100 ms */
        IExec->FreeSignal(sig);
        sig = -1;
        uint32 count = v->vblankCount;
        struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
        struct TimeRequest *tr = port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                                  ASOIOR_ReplyPort, port, TAG_DONE)
                                      : NULL;
        if (tr && IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) == 0) {
            for (int i = 0; i < 100 && v->vblankCount == count && v->flushRunning; i++) {
                tr->Request.io_Command = TR_ADDREQUEST;
                tr->Time.Seconds = 0;
                tr->Time.Microseconds = 1000;
                IExec->DoIO((struct IORequest *)tr);
            }
            IExec->CloseDevice((struct IORequest *)tr);
        }
        if (tr) {
            IExec->FreeSysObject(ASOT_IOREQUEST, tr);
        }
        if (port) {
            IExec->FreeSysObject(ASOT_PORT, port);
        }
    }
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
}

static void vblank(struct VGC *v, uint64 now) {
    struct ExecIFace *IExec = v->IExec;
    IExec->Forbid(); /* 1.36: all of it: the vblank task (below) may make one too */
    v->vblankPhase ^= 1;
    v->vblankCount++;
    v->lastVblankUs = now;
    for (int i = 0; i < MAX_WAITERS; i++) {
        if (v->waiters[i]) {
            IExec->Signal(v->waiters[i], v->waiterSig[i]);
            v->waiters[i] = NULL;
        }
    }
    struct BoardInfo *bi = v->bi;
    if (v->irqEnabled && bi->SoftInterrupt.is_Code) {
        IExec->Cause(&bi->SoftInterrupt);
    }
    IExec->Permit();
}

/* 1.36: the vblank goes on while the flush task waits for the host. The tick is the flush task's,
   which also makes slow host calls (a new scanout, a resource's destruction, the board's GPU
   wait: up to seconds when the host stalls); Intuition waits for a vblank while it holds IBase,
   so a slow host stopped the whole GUI, not only the picture (review 12-13, B L4). This task
   wakes every two periods and makes a vblank itself only when the last one is older than that;
   while the flush task ticks it does nothing else. Started by the flush task once timer.device
   is there. */
static void vblankTask(void) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = v->IExec;
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *tr = port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                              ASOIOR_ReplyPort, port, TAG_DONE)
                                  : NULL;
    if (tr && IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) == 0) {
        while (v->flushRunning) {
            uint32 period = v->refreshUs ? v->refreshUs : 16667;
            tr->Request.io_Command = TR_ADDREQUEST;
            tr->Time.Seconds = 0;
            tr->Time.Microseconds = 2 * period;
            IExec->DoIO((struct IORequest *)tr);
            uint64 now = vgc_UsNow();
            IExec->Forbid(); /* (vblank writes it under Forbid: read whole) */
            uint64 last = v->lastVblankUs;
            IExec->Permit();
            if (last && now > last && now - last > 2 * (uint64)period) {
                vblank(v, now);
                v->vblankRescues++;
            }
        }
        IExec->CloseDevice((struct IORequest *)tr);
    } else {
        IExec->DebugPrintF("[vividus.chip] vblank task: no timer.device\n");
    }
    if (tr) {
        IExec->FreeSysObject(ASOT_IOREQUEST, tr);
    }
    if (port) {
        IExec->FreeSysObject(ASOT_PORT, port);
    }
}

static void dropScanout(struct VGC *v) {
    if (v->clutIdx) { /* 1.31: the host-drawn 8-bit screen's index texture and objects */
        vgc_ClutForget(v, v->clutIdx, v->clutSet);
        v->clutIdx = 0;
    }
    if (v->scanRes) {
        v->IVGPU->DestroyResource(v->session, v->scanRes);
        v->scanRes = 0;
    }
}

/* 1.36: a task that died inside a present (a crash: the Grim Reaper suspends it) leaves the
   share's presenting set for good, and the screen stopped updating (review 12-13, B M2). With
   library 1.28 the share's presentingSerial changes at every present's begin and end: unchanged
   for PRESENT_STUCK_US while presenting stays set, the present is taken for dead and updates go
   on. Longer than a live present's waits (the library waits up to 2 s for the host); while other
   programs present, the library drops the dead one's slot itself after as long. */
#define PRESENT_STUCK_US 2500000
static int presenterStuck(struct VGC *v) {
    if (!v->sharePresSerial) {
        return 0;
    }
    uint32 s = v->share->presentingSerial;
    uint64 now = vgc_UsNow();
    if (s != v->presSerialSeen || v->presSerialSince == 0) {
        v->presSerialSeen = s;
        v->presSerialSince = now;
        v->presStuckTold = 0;
        return 0;
    }
    if (now - v->presSerialSince < PRESENT_STUCK_US) {
        return 0;
    }
    if (!v->presStuckTold) {
        v->presStuckTold = 1;
        v->IExec->DebugPrintF("[vividus.chip] a present has not ended for %lu ms (task %p): screen updates go on\n",
                              (uint32)((now - v->presSerialSince) / 1000), (APTR)v->share->presenting);
    }
    return 1;
}

/* CLUT: the palette-converted copy of a rectangle of the visible screen (at origin, bpr bytes
   per row) into the shadow (shadowW pixels per row) */
static void clutToShadow(struct VGC *v, const uint8 *origin, uint32 bpr, uint32 shadowW, uint32 x, uint32 y, uint32 w,
                         uint32 h) {
    const uint32 *pal = v->palette;
    for (uint32 j = 0; j < h; j++) {
        const uint8 *src = origin + (y + j) * bpr + x;
        uint32 *dst = (uint32 *)v->shadow + (y + j) * shadowW + x;
        uint32 i = 0;
        for (; i + 4 <= w; i += 4) { /* 1.38: four a round (the loop's overhead; review 12-13, D L12) */
            uint32 a = pal[src[i]], b = pal[src[i + 1]], c = pal[src[i + 2]], d = pal[src[i + 3]];
            dst[i] = a, dst[i + 1] = b, dst[i + 2] = c, dst[i + 3] = d;
        }
        for (; i < w; i++) {
            dst[i] = pal[src[i]];
        }
    }
}

/* A new scanout for the screen bitmap at src (w x h, format, bpr). The new one is shown
   before the old one goes. */
static BOOL buildScanout(struct VGC *v, uint8 *src, uint8 *base, uint32 w, uint32 h, uint32 format, uint32 bpr) {
    struct ExecIFace *IExec = v->IExec;
    /* 1.37: the board's GPU context still draws (else the CPU from now on), checked for each newly
       seen screen bitmap (its base: panning and screen drags move src within it): not at every
       rebuild (flips between the last few rebuild too). After two checks in a row that did not
       finish, the bitmap counts as seen. */
    {
        uint32 key[4] = {(uint32)base, w, h, format};
        int seen = 0;
        for (int i = 0; i < 3 && !seen; i++) {
            seen = v->canarySeen[i][0] == key[0] && v->canarySeen[i][1] == key[1] && v->canarySeen[i][2] == key[2] &&
                   v->canarySeen[i][3] == key[3];
        }
        if (!seen) {
            /* (canaryTries: checks in a row that did not finish, whatever the bitmap: flips
               between two bitmaps on a host whose fences take over 2 s stall only twice) */
            int done = vgc_GpuCanary(v);
            v->canaryTries = done ? 0 : v->canaryTries + 1;
            if (done || v->canaryTries >= 2) {
                for (int i = 0; i < 4; i++) {
                    v->canarySeen[v->canaryNext][i] = key[i];
                }
                v->canaryNext = (v->canaryNext + 1) % 3;
            }
        }
    }
    if (format == RGBFB_CLUT && v->clutOn && !v->clutCpu) {
        /* 1.31: drawn on the host from the screen's bytes (clut.c); else the CPU's shadow below
           (1.34: also when ENV:Vividus/GpuClut is 0) */
        uint32 sc = 0, idx = 0, set = 0;
        if (vgc_ClutScanout(v, src, base, w, h, bpr, &sc, &idx, &set)) {
            struct VGPUBox box = {0, 0, 0, w, h, 1};
            if (v->IVGPU->SetScanout(v->session, 0, sc, &box) == VGPU_OK) {
                v->IVGPU->FlushResource(v->session, sc, &box);
                dropScanout(v); /* the old one, with its objects when it was drawn like this */
                v->clutIdx = idx;
                v->clutSet = set;
                v->scanRes = sc;
                v->scanMem = NULL;
                v->scanSrc = src;
                v->scanW = w;
                v->scanH = h;
                v->scanFormat = format;
                v->scanBpr = bpr;
                v->palettePending = 0;
                IExec->DebugPrintF("[vividus.chip] scanout %ldx%ld 8-bit at %p (bpr %ld), drawn by the host\n", w, h, src,
                                   bpr);
                return TRUE;
            }
            vgc_ClutForget(v, idx, set);
            v->IVGPU->DestroyResource(v->session, sc);
        }
        static int told;
        if (told++ < 3) {
            IExec->DebugPrintF("[vividus.chip] 8-bit scanout on the host failed: the CPU converts it\n");
        }
    }
    struct VGPUResourceParams p;
    memset(&p, 0, sizeof(p));
    p.target = PIPE_TEXTURE_2D;
    p.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_SCANOUT;
    p.width = w;
    p.height = h;
    p.depth = 1;
    p.arraySize = 1;
    uint8 *mem;
    uint32 size;
    /* 1.17: a larger shadow replaces the old one only once the new scanout shows: the old
       scanout's resource still has the old shadow as its backing (it was freed first) */
    uint8 *oldShadow = NULL;
    uint32 oldShadowSize = 0;
    if (format == RGBFB_CLUT) {
        uint32 need = w * h * 4;
        if (v->shadowSize < need) {
            uint8 *ns = IExec->AllocVecTags(need, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE,
                                            AVT_Alignment, 4096, AVT_ClearWithValue, 0, TAG_DONE);
            if (ns == NULL) {
                return FALSE;
            }
            oldShadow = v->shadow;
            oldShadowSize = v->shadowSize;
            v->shadow = ns;
            v->shadowSize = need;
        }
        p.format = VIRGL_FORMAT_B8G8R8X8_UNORM;
        mem = v->shadow;
        size = need;
    } else if (format == RGBFB_A8R8G8B8) {
        /* bytes A,R,G,B = X8R8G8B8 (32-bit screens were B8G8R8A8 first: graphics.library's
           alpha compositing drew icons white on them) */
        p.format = VIRGL_FORMAT_X8R8G8B8_UNORM;
        mem = src;
        size = (h - 1) * bpr + w * 4;
    } else if (format == RGBFB_R5G6B5PC) {
        p.format = VIRGL_FORMAT_B5G6R5_UNORM;
        mem = src;
        size = (h - 1) * bpr + w * 2;
    } else {
        static uint32 told;
        if (told != format) {
            told = format;
            IExec->DebugPrintF("[vividus.chip] screen format %ld not supported\n", format);
        }
        return FALSE;
    }
    uint32 handle = 0;
    int32 rc = v->IVGPU->CreateResourceOn(v->session, v->ctx, &p, mem, size, &handle);
    if (rc != VGPU_OK) {
        IExec->DebugPrintF("[vividus.chip] scanout %ldx%ld format %ld: error %ld\n", w, h, format, rc);
        if (oldShadow || oldShadowSize) { /* the old scanout stays, with its shadow */
            IExec->FreeVec(v->shadow);
            v->shadow = oldShadow;
            v->shadowSize = oldShadowSize;
        }
        return FALSE;
    }
    /* the host's texture starts empty: filled before it is shown (else black until the next
       whole-screen update) */
    struct VGPUBox box = {0, 0, 0, w, h, 1};
    uint32 stride = bpr;
    vgc_GpuWait(v);
    if (format == RGBFB_CLUT) {
        clutToShadow(v, src, bpr, w, 0, 0, w, h);
        stride = w * 4;
    }
    rc = v->IVGPU->TransferToHost(v->session, v->ctx, handle, &box, 0, stride, 0, 0);
    if (rc == VGPU_OK) {
        rc = v->IVGPU->SetScanout(v->session, 0, handle, &box);
    }
    if (rc != VGPU_OK) {
        IExec->DebugPrintF("[vividus.chip] set scanout: error %ld\n", rc);
        v->IVGPU->DestroyResource(v->session, handle);
        if (oldShadow || oldShadowSize) {
            IExec->FreeVec(v->shadow);
            v->shadow = oldShadow;
            v->shadowSize = oldShadowSize;
        }
        return FALSE;
    }
    v->IVGPU->FlushResource(v->session, handle, &box);
    dropScanout(v);
    if (oldShadow) {
        IExec->FreeVec(oldShadow); /* no scanout uses it now */
    }
    v->scanRes = handle;
    v->scanMem = mem;
    v->scanSrc = src;
    v->scanW = w;
    v->scanH = h;
    v->scanFormat = format;
    v->scanBpr = bpr;
    IExec->DebugPrintF("[vividus.chip] scanout %ldx%ld format %ld at %p (bpr %ld)\n", w, h, format, src, bpr);
    return TRUE;
}

/* Makes the scanout show the screen bitmap graphics.library shows now (built again when it
   moved, changed size or format; dropped when the display stays off). FALSE: nothing to show. */
static BOOL scanoutReady(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    IExec->MutexObtain(v->stateLock);
    uint8 *pan = v->panMem;
    uint32 panW = v->panWidth, fmt = v->panFormat, w = v->modeW, h = v->modeH;
    int32 px = v->panX, py = v->panY;
    int on = v->displayOn && !v->dpmsOff, dpmsOff = v->dpmsOff;
    IExec->MutexRelease(v->stateLock);
    /* graphics.library turns the display off around setting a mode, also the one already
       shown (programs such as WBPattern and ScreenMode do that when they start), and waits for
       a vblank meanwhile: the last picture stays (no updates while off) and goes only when the
       display stays off (VGC_OFFGRACE) or DPMS turns it off */
    uint64 now = vgc_UsNow();
    if (on) {
        v->offSinceUs = 0;
    } else if (v->offSinceUs == 0) {
        v->offSinceUs = now; /* 0 before timer.device: then off at once */
    }
    if (!on || pan == NULL || w == 0 || h == 0) {
        if (!on && v->scanRes && (dpmsOff || now == 0 || now - v->offSinceUs >= VGC_OFFGRACE)) {
#ifdef VGC_DISPDEBUG
            IExec->DebugPrintF("[vgcdisp] scanout off: displayOn %ld dpmsOff %ld\n", v->displayOn, v->dpmsOff);
#endif
            struct VGPUBox none = {0, 0, 0, 0, 0, 0};
            v->IVGPU->SetScanout(v->session, 0, 0, &none);
            dropScanout(v);
        }
        return FALSE;
    }
    uint32 bpp = vgc_Bpp(fmt);
    uint32 bpr = panW * bpp;
    if (px < 0) {
        px = 0;
    }
    if (py < 0) {
        py = 0;
    }
    uint8 *src = pan + (uint32)py * bpr + (uint32)px * bpp;
    if (src < v->mem || src + (h - 1) * bpr + w * bpp > v->mem + v->memSize) {
        return FALSE; /* not in board memory: not a screen of ours */
    }
    if (v->scanRes == 0 || v->scanSrc != src || v->scanW != w || v->scanH != h || v->scanFormat != fmt ||
        v->scanBpr != bpr || v->scanRebuild) {
#ifdef VGC_DISPDEBUG
        IExec->DebugPrintF("[vgcdisp] rebuild: res %ld src %p/%p w %ld/%ld h %ld/%ld fmt %ld/%ld bpr %ld/%ld\n", v->scanRes,
                           v->scanSrc, src, v->scanW, w, v->scanH, h, v->scanFormat, fmt, v->scanBpr, bpr);
#endif
        if (!buildScanout(v, src, pan, w, h, fmt, bpr)) {
            return FALSE;
        }
        v->scanRebuild = 0;
    }
    return TRUE;
}

/* 1.34: ENV:Vividus/GpuClut, which vividus.library 1.26 passes in the share (its settings
   process reads it at each new scanout and when it changes). An 8-bit screen shown now changes
   its way with the next update: a new scanout from its bytes, made and shown by this task
   before the old one goes, as when the screen moves or changes size, so the switch is safe
   at any time (pixel-identical either way). Once per tick. */
static void clutSettingTick(struct VGC *v) {
    if (!v->shareClutCpu) {
        return;
    }
    int cpu = v->share->clutCpu != 0;
    if (cpu == v->clutCpu) {
        return;
    }
    v->clutCpu = cpu;
    vgc_ShareInfo(v);
    if (!v->clutOn) {
        return; /* the CPU converts them anyway */
    }
    v->IExec->DebugPrintF("[vividus.chip] 8-bit screens %s (ENV:Vividus/GpuClut)\n",
                          cpu ? "converted by the CPU" : "drawn by the host GPU");
    if (v->scanRes && v->scanFormat == RGBFB_CLUT && (v->clutIdx != 0) == cpu) {
        v->scanRebuild = 1;
        if (v->fullPending == 0) {
            v->fullPending = 1;
        }
    }
}

/* library 1.13: the flush, not waited for; the flush task gets flushDoneSig when it is shown */
static int32 flushAsync(struct VGC *v, const struct VGPUBox *box) {
    /* (only the flush task updates; v->flushTask may not be set yet when it starts) */
    int32 rc = v->IVGPU->FlushResourceAsync(v->session, v->scanRes, box, v->IExec->FindTask(NULL), v->flushDoneSig);
    v->flushInFlight = rc == VGPU_OK;
    return rc;
}

/* One rectangle of an update into the scanout (1.39: from presentBoxes, once per rectangle):
   8-bit screens drawn by the host: the rectangle's bytes (none for a palette change), the
   palette when it changed, the draw (vgc_ClutUpdate); else a transfer from the screen bitmap,
   or from the 32-bit shadow the CPU fills through the palette. */
static int32 sendBox(struct VGC *v, uint32 x, uint32 y, uint32 w, uint32 h, int indices) {
    if (v->clutIdx) {
        struct VGPUBox ib = {x, y, 0, w, h, 1};
        VGC_COUNT(23);
        return vgc_ClutUpdate(v, indices ? &ib : NULL);
    }
    uint32 stride = v->scanBpr, offset;
    if (v->scanFormat == RGBFB_CLUT) {
        clutToShadow(v, v->scanSrc, v->scanBpr, v->scanW, x, y, w, h);
        stride = v->scanW * 4;
        offset = y * stride + x * 4;
    } else {
        offset = y * stride + x * vgc_Bpp(v->scanFormat);
    }
#ifdef VGC_NOUPLOAD
    /* measurement only (phase 4 estimate): the update without its copy up (the display goes stale) */
    (void)offset;
    return VGPU_OK;
#else
    struct VGPUBox box = {x, y, 0, w, h, 1};
    return v->IVGPU->TransferToHost(v->session, v->ctx, v->scanRes, &box, 0, stride, 0, offset);
#endif
}

/* Shows rectangles of the visible screen (scanout coordinates, clipped): each into the scanout
   (sendBox), then one flush of the box around them all (QEMU's display shows a flush's box;
   review 12-13, D M4: before 1.39 one transfer of that whole box). With library 1.13 the flush
   is not waited for and one update is in flight at most: FALSE when the previous one has not
   been shown yet (nothing sent; the caller keeps what changed and tries again after its answer). */
static BOOL presentBoxes(struct VGC *v, WORD (*boxes)[4], int n, int indices) {
    WORD c[VGC_BOXES][4];
    int m = 0;
    int32 ux0 = 0x7FFF, uy0 = 0x7FFF, ux1 = -1, uy1 = -1;
    for (int i = 0; i < n && m < VGC_BOXES; i++) {
        int32 x0 = boxes[i][0] > 0 ? boxes[i][0] : 0;
        int32 y0 = boxes[i][1] > 0 ? boxes[i][1] : 0;
        int32 x1 = boxes[i][2] < (int32)v->scanW - 1 ? boxes[i][2] : (int32)v->scanW - 1;
        int32 y1 = boxes[i][3] < (int32)v->scanH - 1 ? boxes[i][3] : (int32)v->scanH - 1;
        if (x0 > x1 || y0 > y1) {
            continue;
        }
        c[m][0] = x0, c[m][1] = y0, c[m][2] = x1, c[m][3] = y1;
        m++;
        ux0 = x0 < ux0 ? x0 : ux0;
        uy0 = y0 < uy0 ? y0 : uy0;
        ux1 = x1 > ux1 ? x1 : ux1;
        uy1 = y1 > uy1 ? y1 : uy1;
    }
    if (m == 0) {
        return TRUE;
    }
    if (v->clutIdx && !v->clutScissor) {
        /* each draw of an 8-bit screen covers it whole where the host's scissor failed the
           self-test: one rectangle around them all, one draw */
        c[0][0] = ux0, c[0][1] = uy0, c[0][2] = ux1, c[0][3] = uy1;
        m = 1;
    }
    if (v->clutIdx && v->palettePending) {
        /* a new palette changes every pixel: vgc_ClutUpdate draws the whole screen, and the flush
           shows it whole (QEMU's display and its readback show the flushed box only); the
           indices still go up for the rectangles only */
        ux0 = 0, uy0 = 0, ux1 = (int32)v->scanW - 1, uy1 = (int32)v->scanH - 1;
    }
    if (v->asyncFlush && v->flushInFlight) {
        if (vgc_UsNow() - v->flushSentUs < 500000) {
            VGC_COUNT(17);
            v->flushBusy++;
            return FALSE; /* the host is still on the previous update (its answer signals us) */
        }
        v->flushInFlight = 0; /* no answer in half a second: do not stop showing updates */
        /* 1.41: its answer, should it still come, is not the next update's: that one uses another
           signal (it was taken for the next one's: two updates on their way from then on, each
           booked with too little of the host's time). In turn: a signal comes round again only
           after VGC_DONESIGS timeouts, half a second each, so a stall may last 4 s. */
        v->flushSigAt = (v->flushSigAt + 1) % VGC_DONESIGS;
        if (v->flushSigs[v->flushSigAt]) {
            v->flushDoneSig = v->flushSigs[v->flushSigAt];
            v->IExec->SetSignal(0, v->flushDoneSig);
        }
        static int told;
        if (told++ < 3) {
            v->IExec->DebugPrintF("[vividus.chip] update not answered after 0.5 s\n");
        }
    }
    /* the pause after the update counts from here, as with the waiting flush: the wait for a GL
       present's copy below is part of what the update cost (fewer updates while GL frames come) */
    v->flushSentUs = vgc_UsNow();
    vgc_GpuWaitBoard(v); /* the host's transfer reads board memory (the screen: no GL present writes it) */
#ifdef VGC_TIMING
    uint64 ta = vgc_UsNow();
#endif
    int32 rc = VGPU_OK;
    for (int i = 0; i < m && rc == VGPU_OK; i++) {
        rc = sendBox(v, (uint32)c[i][0], (uint32)c[i][1], (uint32)(c[i][2] - c[i][0] + 1),
                     (uint32)(c[i][3] - c[i][1] + 1), indices);
    }
#ifdef VGC_TIMING
    uint64 tb = vgc_UsNow();
    g_tTransfer += tb - ta;
#endif
    if (rc == VGPU_OK) {
        struct VGPUBox fb = {(uint32)ux0, (uint32)uy0, 0, (uint32)(ux1 - ux0 + 1), (uint32)(uy1 - uy0 + 1), 1};
        rc = v->asyncFlush ? flushAsync(v, &fb) : v->IVGPU->FlushResource(v->session, v->scanRes, &fb);
    }
#ifdef VGC_TIMING
    g_tFlush += vgc_UsNow() - tb;
#endif
    if (rc != VGPU_OK) {
        v->flushErrors++;
        if (v->flushErrors < 5) {
            v->IExec->DebugPrintF("[vividus.chip] present failed\n");
        }
        return TRUE;
    }
    if (v->clutIdx) {
        v->palettePending = 0;
    }
    v->flushes++;
    v->boxesSent += (uint32)m;
#ifdef VGC_FLUSHSTATS
    {
        uint64 now = vgc_UsNow();
        if (v->lastUpdateUs) {
            uint32 gap = (uint32)(now - v->lastUpdateUs);
            v->gaps30 += gap > 30000;
            v->gapMax = gap > v->gapMax ? gap : v->gapMax;
        }
        v->lastUpdateUs = now;
    }
#endif
    return TRUE;
}

/* the whole visible screen (indices: with the 8-bit screen's bytes; 0: its palette only) */
static BOOL presentScreen(struct VGC *v, int indices) {
    WORD all[1][4] = {{0, 0, (WORD)(v->scanW - 1), (WORD)(v->scanH - 1)}};
    return presentBoxes(v, all, 1, indices);
}

/* The whole visible screen. FALSE: deferred (see presentBoxes). */
static BOOL presentFull(struct VGC *v) {
    return scanoutReady(v) ? presentScreen(v, 1) : TRUE;
}

#ifdef VGC_TIMING
uint32 g_calls[24];
uint64 g_tTransfer, g_tFlush;
/* host answer: from sending an update until the host says it was shown (async flush) */
uint64 g_tAnswer, g_tAnswerMax;
uint32 g_nAnswer;
/* every 128 updates: their average and longest time, and the call counts since */
static void timingNote(struct VGC *v, BOOL full, uint64 d) {
    static uint64 sum[2], mx[2];
    static uint32 n[2], total;
    static uint64 since;
    uint64 now = vgc_UsNow();
    if (since == 0) {
        since = now;
    }
    sum[full] += d;
    mx[full] = d > mx[full] ? d : mx[full];
    n[full]++;
    if (++total < 128) {
        return;
    }
    v->IExec->DebugPrintF("[vividus.chip] %lu updates in %lu ms: %lu full avg %lu max %lu us, %lu boxes avg %lu max %lu us; "
                          "waits %lu, presenting %lu, held %lu, box %lu, composes %lu, damage %lu\n",
                          total, (uint32)((now - since) / 1000), n[1], n[1] ? (uint32)(sum[1] / n[1]) : 0,
                          (uint32)mx[1], n[0], n[0] ? (uint32)(sum[0] / n[0]) : 0, (uint32)mx[0], g_calls[9],
                          g_calls[14], g_calls[16], g_calls[15], g_calls[17], g_calls[18]);
    v->IExec->DebugPrintF("[vividus.chip]   2D calls: fill %lu inv %lu blit %lu blitnm %lu tmpl %lu pat %lu line %lu p2c %lu p2d %lu; slot50 %lu; "
                          "rectangles sent %lu (in %lu updates)\n",
                          g_calls[0], g_calls[1], g_calls[2], g_calls[3], g_calls[4], g_calls[5], g_calls[6], g_calls[7],
                          g_calls[8], g_calls[19], v->boxesSent, v->flushes);
    v->IExec->DebugPrintF("[vividus.chip]   per update: transfer call %lu us, flush call %lu us; host answer "
                          "avg %lu max %lu us (%lu); 8-bit host draws %lu, palette uploads %lu\n",
                          (uint32)(g_tTransfer / total), (uint32)(g_tFlush / total),
                          g_nAnswer ? (uint32)(g_tAnswer / g_nAnswer) : 0, (uint32)g_tAnswerMax, g_nAnswer,
                          g_calls[23], g_calls[22]);
    g_tAnswer = g_tAnswerMax = 0;
    g_nAnswer = 0;
    v->IExec->DebugPrintF("[vividus.chip]   GPU copies %lu fills %lu; waits (n / us): flush %lu/%lu compose %lu/%lu present %lu/%lu "
                          "other %lu/%lu\n",
                          v->gpuCopies, v->gpuFills, g_gpuWaitN[0], (uint32)g_gpuWaitUs[0], g_gpuWaitN[1], (uint32)g_gpuWaitUs[1],
                          g_gpuWaitN[2], (uint32)g_gpuWaitUs[2], g_gpuWaitN[3], (uint32)g_gpuWaitUs[3]);
    v->gpuCopies = v->gpuFills = 0;
    for (int i = 0; i < 4; i++) {
        g_gpuWaitUs[i] = 0;
        g_gpuWaitN[i] = 0;
    }
    g_tTransfer = g_tFlush = 0;
    for (int i = 0; i < 24; i++) {
        g_calls[i] = 0;
    }
    for (int i = 0; i < 2; i++) {
        sum[i] = mx[i] = 0;
        n[i] = 0;
    }
    total = 0;
    since = now;
}
#endif

void vgc_Unite(WORD *a, const WORD *b) {
    if (b[2] < b[0]) {
        return; /* b empty */
    }
    if (a[2] < a[0]) {
        a[0] = b[0], a[1] = b[1], a[2] = b[2], a[3] = b[3];
        return;
    }
    a[0] = b[0] < a[0] ? b[0] : a[0];
    a[1] = b[1] < a[1] ? b[1] : a[1];
    a[2] = b[2] > a[2] ? b[2] : a[2];
    a[3] = b[3] > a[3] ? b[3] : a[3];
}

static void empty(WORD *a) {
    a[0] = a[1] = 0;
    a[2] = a[3] = -1;
}

static uint32 boxArea(const WORD *b) { return (uint32)(b[2] - b[0] + 1) * (uint32)(b[3] - b[1] + 1); }

/* 1.39: what the next update shows, as up to VGC_BOXES rectangles (review 12-13, D M4: one box
   around everything, as before, made a pointer in one corner and a clock in another a near
   full-screen transfer per tick, copied by QEMU's main thread). A rectangle joins the box whose
   union with it adds the least area, when that is little (at most a quarter of the two, or 64x64
   pixels: a box inside another always joins it; touching or crossing ones only when their union
   adds little, else both are sent) or no slot is free; else it takes a free slot. A joined box is added again: it may now
   join another. */
#define BOX_SLACK_MIN (64 * 64)
static void addBox(struct VGC *v, const WORD *r) {
    if (r[2] < r[0] || r[3] < r[1]) {
        return; /* empty */
    }
    WORD b[4] = {r[0], r[1], r[2], r[3]};
    for (;;) {
        int best = -1;
        uint32 bestGrow = 0xFFFFFFFF, bestSum = 0;
        for (int i = 0; i < v->nPending; i++) {
            WORD u[4] = {v->pending[i][0], v->pending[i][1], v->pending[i][2], v->pending[i][3]};
            vgc_Unite(u, b);
            uint32 sum = boxArea(v->pending[i]) + boxArea(b), ua = boxArea(u);
            uint32 grow = ua > sum ? ua - sum : 0;
            if (grow < bestGrow) {
                bestGrow = grow, bestSum = sum, best = i;
            }
        }
        uint32 slack = bestSum / 4 > BOX_SLACK_MIN ? bestSum / 4 : BOX_SLACK_MIN;
        if (best < 0 || (bestGrow > slack && v->nPending < VGC_BOXES)) {
            WORD *p = v->pending[v->nPending++];
            p[0] = b[0], p[1] = b[1], p[2] = b[2], p[3] = b[3];
            return;
        }
        vgc_Unite(b, v->pending[best]);
        v->nPending--;
        for (int k = 0; k < 4; k++) {
            v->pending[best][k] = v->pending[v->nPending][k];
        }
    }
}

#define TICK_SLACK_US 2000 /* 1.15: a tick this much past its deadline is made by any wake */
static uint32 refreshPeriod(const struct VGC *v) { return v->refreshUs ? v->refreshUs : 16667; }

/* Several things are shown in two updates, because they may still have been drawn while the first
   one was read: up to 1.40 the second came a tick later, in most cases. 1.41: updates may follow
   each other within a few milliseconds; the second showing counts only about a tick after the
   first (at since). */
static int secondDue(const struct VGC *v, uint64 now, uint64 since) {
    /* (now 0: no timer.device yet, every wake is a tick) */
    return now == 0 || now < since || now - since >= refreshPeriod(v) - TICK_SLACK_US;
}

/* The soft pointer: graphics.library draws it into the screen without calling the driver,
   but keeps its rectangle in bi->MouseRect (display coordinates = scanout coordinates). When
   it moved or changed image, the old and new rectangles go into the next update, and once
   more into the one after it (the pointer may be drawn after we looked). */
static void pointerTick(struct VGC *v) {
    struct BoardInfo *bi = v->bi;
    WORD r[4] = {bi->MouseRect[0], bi->MouseRect[1], bi->MouseRect[2], bi->MouseRect[3]};
    APTR img = bi->MouseRendered ? bi->MouseRendered : bi->MouseImage;
    if (r[0] != v->mouseRect[0] || r[1] != v->mouseRect[1] || r[2] != v->mouseRect[2] || r[3] != v->mouseRect[3] ||
        img != v->mouseImage) {
        WORD now[4];
        empty(now);
        vgc_Unite(now, v->mouseRect);
        vgc_Unite(now, r);
        for (int i = 0; i < 4; i++) {
            v->mouseRect[i] = r[i];
        }
        v->mouseImage = img;
        addBox(v, now);
        uint64 us = vgc_UsNow();
        if (!v->mousePending && (!v->mouseTwice || secondDue(v, us, v->mouseSentUs) ||
                                 us - v->mouseSinceUs >= 2 * refreshPeriod(v))) {
            /* (1.41: while a change is still due its second showing the area grows, but not without
               end: a pointer that moves on and on) */
            empty(v->mouseDirty);
            v->mouseSinceUs = us;
        }
        vgc_Unite(v->mouseDirty, now);
        v->mousePending = 1;
    }
}

/* After an update: what the next one must show again. The pointer's last change (see
   pointerTick), and after a full update the pointer's square, twice: the full update may have
   caught it taken off for drawing nearby (the host reads the screen later than we ask, while
   the CPU goes on drawing). */
static void afterUpdate(struct VGC *v, BOOL full, uint64 now) {
    if (v->mousePending) {
        addBox(v, v->mouseDirty);
        v->mousePending = 0;
        v->mouseTwice = 1;
        v->mouseSentUs = now;
    } else if (v->mouseTwice) {
        /* 1.41: this update was the second one: a tick after the first, else once more */
        if (secondDue(v, now, v->mouseSentUs)) {
            v->mouseTwice = 0;
        } else {
            addBox(v, v->mouseDirty);
        }
    }
    if (full) {
        v->ptrRepaint = 2;
        v->ptrSentUs = now;
    }
    if (v->ptrRepaint) {
        if (full || secondDue(v, now, v->ptrSentUs)) {
            v->ptrRepaint--;
            v->ptrSentUs = now;
        }
        addBox(v, v->mouseRect);
    }
}

/* what the 2D functions drew on the visible screen (blitter regime) */
static void takeDrawn(struct VGC *v) {
    WORD r[4];
    v->IExec->Forbid();
    WORD *d = v->drawDirty;
    r[0] = d[0], r[1] = d[1], r[2] = d[2], r[3] = d[3];
    d[0] = d[1] = 0;
    d[2] = d[3] = -1;
    v->IExec->Permit();
    addBox(v, r);
}

/* vividus.library 1.7: the rectangles its GL presents changed */
static void takeShared(struct VGC *v) {
    volatile WORD *d = v->share->dirty;
    WORD r[4];
    v->IExec->Forbid();
    r[0] = d[0], r[1] = d[1], r[2] = d[2], r[3] = d[3];
    d[0] = d[1] = 0;
    d[2] = d[3] = -1;
    v->IExec->Permit();
    addBox(v, r);
}

#ifdef VGC_FLUSHSTATS
#define VGC_STAT(f) (v->f++)
#else
#define VGC_STAT(f) ((void)0)
#endif
/* 1.41: when the next update may go (us). Two limits:
   - none for as long as the CPU worked on the last one (holdUntil; 8-bit screens converted by the CPU);
   - over time at most half of the host's time for updates: each books twice what the host needed
     for it (paceFree: booked until then), and the next may go one refresh period before that ends.
   Up to 1.40 a pause as long as the host's answer took followed every update, and a tick that fell
   into it, or found the last update still on its way, was lost. A full-screen game's frame was often
   ready just before the pause ended, and far fewer of its frames were shown than it drew. The limit
   over time is the same now, but one late answer costs no tick, and an update put off goes as soon
   as it may (owed, in flushTask).
   holdUntil: with a library older than 1.13 the flush is waited for, and the task's own time is the
   host's too. */
static uint64 paceOpen(const struct VGC *v) {
    uint32 period = refreshPeriod(v);
    uint64 at = v->paceFree > period ? v->paceFree - period : 0;
    return at > v->holdUntil ? at : v->holdUntil;
}

/* the host has answered an update sent at v->flushSentUs */
static void paceCharge(struct VGC *v, uint64 now) {
    if (v->flushSentUs == 0 || now < v->flushSentUs) {
        return; /* sent before timer.device was there, or the clock changed (vgc_UsNow) */
    }
    uint64 from = v->paceFree > v->flushSentUs ? v->paceFree : v->flushSentUs;
    v->paceFree = from + 2 * (now - v->flushSentUs);
}

/* 1.16: an update put off while compose.task was interrupted: tried again this soon, this many times */
#define COMPOSE_RETRY_US 1000
#define COMPOSE_BUSY_MAX 8

static void flushTask(void) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = v->IExec;
    BYTE sig = IExec->AllocSignal(-1);
    v->flushSig = sig >= 0 ? 1UL << sig : 0;
    for (int i = 0; i < VGC_DONESIGS; i++) {
        BYTE dsig = IExec->AllocSignal(-1);
        v->flushSigs[i] = dsig >= 0 ? 1UL << dsig : 0;
    }
    v->flushSigAt = 0;
    v->flushDoneSig = v->flushSigs[0]; /* library 1.13: an update was shown */
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *tr = port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                              ASOIOR_ReplyPort, port, TAG_DONE)
                                  : NULL;
    /* 1.16: a short wait after an update put off because compose.task was interrupted (below) */
    struct TimeRequest *rt = NULL; /* (a copy of tr once it is open) */
    int retryPending = 0, composeWait = 0, composeBusy = 0;
    int owed = 0; /* 1.41: an update put off by the pause (its end: rt) or by the one in flight (its answer) */
    int timerOpen = 0, timerPending = 0;
    uint32 ticks = 0, lateTicks = 0;
    uint32 rescuesSeen = 0; /* 1.36: the vblank task's count at the last tick */
#ifdef VGC_FLUSHSTATS
    uint32 wakeLate5 = 0, wakeLateMax = 0, workMax = 0, work5 = 0;
    uint64 tickStart = 0;
#endif
    uint64 nextTick = 0; /* 1.14: when the pending tick is due (vgc_UsNow) */
    uint64 lastTickDue = 0; /* 1.15: the deadline of the last tick made (by the timer or another wake) */
    int deferred = 0; /* this tick's update waits for a present to end (1.41: or had nothing new, and waits for the next one's) */
    int afterCompose = 0; /* 1.15: a tick found the compositor writing: the update follows its end */
    v->mouseRect[2] = v->mouseRect[3] = -1;
    v->nPending = 0;
    v->composeDirty[2] = v->composeDirty[3] = -1;
    v->composeAgain[2] = v->composeAgain[3] = -1;
    v->composeNext[2] = v->composeNext[3] = -1;
    v->drawDirty[2] = v->drawDirty[3] = -1;
    v->drawSeen = v->drawSerial - 1; /* a full present first */
    if (v->shareDirty && v->flushSig) {
        v->share->driverSignal = v->flushSig;
        v->share->driverTask = IExec->FindTask(NULL);
    }
    v->flushRunning = 1;
    IExec->DebugPrintF("[vividus.chip] flush task running\n");
    for (;;) {
        if (v->shareUpdating) {
            v->share->updating = 0; /* (its flush is queued, or there was nothing to send) */
        }
        if (!timerOpen && tr && IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) == 0) {
            timerOpen = 1;
            findTimer(v);
            if (v->vblankTask == NULL) { /* 1.36: vblanks while this task waits for the host */
                v->vblankTask = IExec->CreateTaskTags("vividus vblank", 11, (CONST_APTR)vblankTask, 8192, TAG_DONE);
            }
        }
        if (timerOpen && v->ITimer == NULL) {
            findTimer(v);
        }
        if (timerOpen && rt == NULL) {
            rt = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Duplicate, tr, TAG_DONE);
        }
        if (timerOpen && !timerPending) {
            /* 1.14: the ticks keep to a fixed rhythm: each one is due a refresh period after the
               last one was due, not after the last one's work ended. The request used to be a
               period from here, after the tick's update (and its wait for a GL present): with
               a 3D game running the ticks, which are also the vblank WaitTOF waits for, came at
               49-55 Hz instead of 60. More than a period behind: from now on. */
            uint32 period = v->refreshUs ? v->refreshUs : 16667;
            uint64 now = vgc_UsNow();
#ifdef VGC_FLUSHSTATS
            if (tickStart) {
                uint32 w = (uint32)(now - tickStart);
                workMax = w > workMax ? w : workMax;
                work5 += w > 5000;
                tickStart = 0;
            }
#endif
            nextTick += period;
            if (nextTick <= lastTickDue) {
                nextTick = lastTickDue + period; /* 1.15: that one was made already, by another wake */
            }
            if (nextTick <= now || nextTick > now + period) {
                if (nextTick != period) {
                    lateTicks++;
                }
                nextTick = now + period;
            }
            v->tickOverdueUs = nextTick + TICK_SLACK_US; /* 1.38: the compose hook's overdue point */
            uint32 wait = now ? (uint32)(nextTick - now) : period;
            tr->Request.io_Command = TR_ADDREQUEST;
            tr->Time.Seconds = 0;
            tr->Time.Microseconds = wait ? wait : 1;
            IExec->SendIO((struct IORequest *)tr);
            timerPending = 1;
        }
        uint32 got = IExec->Wait(v->flushSig | v->flushDoneSig | (timerOpen ? 1UL << port->mp_SigBit : 0));
        int answered = 0;
        if ((got & v->flushDoneSig) && v->flushInFlight) {
            /* the host has shown the update (its display updates take turns with GL in QEMU's
               main thread: paceOpen) */
            uint64 now = vgc_UsNow();
            v->flushInFlight = 0;
            answered = 1;
            paceCharge(v, now);
#ifdef VGC_TIMING
            {
                uint64 a = now - v->flushSentUs;
                g_tAnswer += a;
                g_tAnswerMax = a > g_tAnswerMax ? a : g_tAnswerMax;
                g_nAnswer++;
            }
#endif
        }
#ifdef VGC_FLUSHSTATS
        {
            static uint32 wakes, lastTicks, lastFlushes, lastBusy, lastLate, lastEarly;
            static uint64 since;
            wakes++;
            uint64 now = vgc_UsNow();
            if (since == 0) {
                since = now;
            } else if (now - since >= 5000000) {
                IExec->DebugPrintF("[vgcstat] 5 s: %lu wakes, %lu ticks (%lu late by a period, %lu made early), %lu "
                                   "updates, %lu put off (busy); woke late >5 ms %lu (max %lu us), tick work >5 ms %lu "
                                   "(max %lu us); update gaps >30 ms %lu (max %lu us); skipped: composing %lu (sent after "
                                   "it %lu), compose.task busy %lu, presenting %lu, paced %lu, vblanks by the vblank task %lu\n",
                                   wakes, ticks - lastTicks, lateTicks - lastLate, v->earlyTicks - lastEarly,
                                   v->flushes - lastFlushes, v->flushBusy - lastBusy, wakeLate5, wakeLateMax, work5,
                                   workMax, v->gaps30, v->gapMax, v->composeSkips, v->afterCompose, v->composeBusySkips,
                                   v->presentSkips, v->holdSkips, v->vblankRescues);
                wakeLate5 = wakeLateMax = work5 = workMax = 0;
                v->gaps30 = v->gapMax = 0;
                v->composeSkips = v->afterCompose = v->composeBusySkips = v->presentSkips = v->holdSkips = 0;
                lastEarly = v->earlyTicks;
                wakes = 0, lastTicks = ticks, lastFlushes = v->flushes, lastBusy = v->flushBusy, lastLate = lateTicks;
                since = now;
            }
        }
#endif
        int retried = 0;
        if (retryPending && IExec->CheckIO((struct IORequest *)rt)) {
            IExec->WaitIO((struct IORequest *)rt);
            retryPending = 0;
            retried = 1;
        }
        int tick = !timerOpen; /* before timer.device: every wake is a tick */
        if (timerPending && IExec->CheckIO((struct IORequest *)tr)) {
            IExec->WaitIO((struct IORequest *)tr);
            timerPending = 0;
            if (nextTick > lastTickDue) { /* (the tick request's answer) */
                tick = 1;
                lastTickDue = nextTick;
            }
        }
#ifndef VGC_NO_EARLY_TICK /* (measurement: 1.14's ticks) */
        if (!tick && timerOpen && lastTickDue) {
            /* 1.15: timer.device sometimes answers 35-50 ms late (about every 2-4 s, on an idle
               machine too, with no Vividus in it): the tick, and with it the screen's picture
               and the vblank, stopped for that long ("the whole emulation stops, the mouse
               too"). Any other wake past the deadline (a GL frame or a pointer move through the
               compositor, an update's answer) makes the tick now; the late answer, when it
               comes, only sends the next request. More than a period behind: from now on. */
            uint32 period = v->refreshUs ? v->refreshUs : 16667;
            uint64 now = vgc_UsNow(), due = lastTickDue + period;
            if (now >= due + TICK_SLACK_US) {
                tick = 1;
                v->earlyTicks++;
                lastTickDue = now - due >= period ? now : due;
                v->tickOverdueUs = lastTickDue + period + TICK_SLACK_US; /* 1.38: the next one's */
            }
        }
#endif
        if (tick) {
            v->composesSinceTick = 0; /* 1.38 (compose.c) */
            ticks++;
#ifdef VGC_FLUSHSTATS
            {
                uint64 now = vgc_UsNow();
                uint32 late = now > nextTick ? (uint32)(now - nextTick) : 0;
                wakeLateMax = late > wakeLateMax ? late : wakeLateMax;
                wakeLate5 += late > 5000;
                if (late > 5000) {
                    IExec->DebugPrintF("[vgclate] due %lu.%06lu woke +%lu us\n", (uint32)(nextTick / 1000000),
                                       (uint32)(nextTick % 1000000), late);
                }
                tickStart = now;
            }
#endif
            /* 1.36: not right after one the vblank task made (this tick, overdue after a stall,
               came next: WaitTOF callers got two frames back to back); only then */
            {
                uint64 now = vgc_UsNow();
                IExec->Forbid();
                uint64 last = v->lastVblankUs;
                uint32 rescues = v->vblankRescues;
                IExec->Permit();
                uint32 period = v->refreshUs ? v->refreshUs : 16667;
                if (!(rescues != rescuesSeen && last && now > last && now - last < period / 2)) {
                    vblank(v, now);
                }
                rescuesSeen = rescues;
            }
#ifdef VGC_OPSTATS
            vgc_OpStatsTick();
#endif
            clutSettingTick(v);
            if (ticks % (v->refreshUs ? 1000000 / v->refreshUs : 60) == 1 || v->panMem != v->composePan) {
                v->composePan = v->panMem;
                vgc_ComposeScanLater(v); /* new composited screens: their compose hooks get wrapped */
            }
        } else if (afterCompose && !v->composing) {
            /* 1.15: the compose the tick found has ended (the compose hook woke us): its update
               now. Up to 1.14 it waited for the next tick, which a program composing ~250 times a
               second (Seascape) found composing again nearly every time: 6 updates a second, the
               picture standing still for up to a second. The next compose waits for the host to
               have read this update (compose.c), so it is not read half written. */
            afterCompose = 0;
            v->waitCompose = 0;
            VGC_STAT(afterCompose);
        } else if (deferred && !(v->share && v->share->presenting)) {
            deferred = 0; /* the present this tick waited for has ended (the library woke us), or another wake came */
        } else if (composeWait && retried) {
            composeWait = 0; /* 1.16: the update put off for compose.task, again */
        } else if (owed && (retried || answered)) {
            /* 1.41: the pause has ended, or the one in flight was shown: looked at again below (owed stays
               set until an update goes: it may have to wait for a compose or a present first) */
        } else {
            continue; /* changes are presented at the next tick */
        }
        /* A WaitBlitter that counts (drawSerial; with -DVGC_DIRECTACCESS any drawing) means
           changes we cannot see: the whole screen, in this update and the next (drawing that
           began after WaitBlitter ends within them); else the rectangles collected (addBox).
           Once a second the whole screen anyway, for anything drawn unannounced. Paced: see
           the header. */
        uint32 ds = v->drawSerial;
        if (ds != v->drawSeen) {
            v->drawSeen = ds;
            v->fullPending = 2;
        }
        /* 1.31: SetColorArray no longer wakes us (graphics.library calls it once per colour: a
           LoadRGB32 of 256 colours was 256 task switches, 4-5 ms); a changed palette is seen here.
           Drawn by the host: the palette and a draw; converted by the CPU: the whole screen. */
        uint32 ps = v->paletteSerial;
        if (ps != v->paletteSeen) {
            v->paletteSeen = ps;
            if (v->clutIdx) {
                v->palettePending = 1;
            } else if (v->scanFormat == RGBFB_CLUT && v->fullPending == 0) {
                v->fullPending = 1;
            }
        }
        uint32 second = v->refreshUs ? 1000000 / v->refreshUs : 60;
        v->waitCompose = 1; /* 1.38: before the look: a compose that ends after it wakes us */
        if (v->composing) {
            /* 1.11: the compositor is writing into the screen (the soft pointer may be off):
               the host would read it later, half drawn. 1.15: as soon as it has ended (above). */
            VGC_COUNT(21);
            VGC_STAT(composeSkips);
            afterCompose = 1; /* (waitCompose stays set: the compose hook wakes us at its end) */
            continue;
        }
        afterCompose = 0;
        v->waitCompose = 0;
        int composeReady = v->composeTask && v->composeTask->tc_State == TS_READY;
        if (composeReady && !v->composePlain && composeBusy < COMPOSE_BUSY_MAX) {
            /* 1.16: compose.task was interrupted, by this task (which runs above it) or another: it may be
               writing the screen with the soft pointer taken off for it, outside a compose hook (the 1.11
               wait and the composing skip see only the hooks). An update now showed the pointer gone for
               one or two of the host's pictures, over every GL window (a 3D game: in 3-7% of the updates,
               the pointer flickered). Tried again in a millisecond, at most COMPOSE_BUSY_MAX times in a row
               (a compositor starved by busier tasks does not stop the picture). 1.41: not on a screen that
               is not composited (a full-screen program's), which it does not draw into: the tick's own vblank
               had just woken it, and most ticks there were lost (the retry's timer is answered late while the
               host's main thread shows a picture or runs GL). */
            composeBusy++;
            composeWait = 1;
            VGC_STAT(composeBusySkips);
            if (rt && !retryPending) {
                rt->Request.io_Command = TR_ADDREQUEST;
                rt->Time.Seconds = 0;
                rt->Time.Microseconds = COMPOSE_RETRY_US;
                IExec->SendIO((struct IORequest *)rt);
                retryPending = 1;
            }
            continue;
        }
        composeBusy = 0;
        composeWait = 0;
        if (v->shareUpdating) {
            /* 1.40: before the look at presenting: a present that begins from here on waits until
               this update has been shown (it takes the soft pointer off the screen, which the host
               has still to read). Cleared at the top of the loop, whichever way this pass ends. */
            v->share->updating = 1;
        }
        if (v->share && v->share->presenting && !presenterStuck(v)) {
            /* a direct present is between its write and the pointer's repair: the screen is
               not whole now. The library wakes us when it is (library 1.7), else next tick. */
            VGC_COUNT(14);
            VGC_STAT(presentSkips);
            if (v->shareDirty) {
                v->share->driverWaiting = 1;
                deferred = v->share->presenting != NULL; /* it may have ended meanwhile */
                if (!deferred) {
                    v->share->driverWaiting = 0;
                } else {
                    continue;
                }
            } else {
                continue;
            }
        }
        deferred = 0;
        if (v->shareDirty) {
            takeShared(v);
        }
        {
            WORD composed[2][4];
            uint64 now = vgc_UsNow();
            int due = secondDue(v, now, v->composeAgainUs);
            if (due) {
                v->composeAgainUs = now;
            }
            vgc_TakeComposed(v, composed, due);
            addBox(v, composed[0]);
            addBox(v, composed[1]);
        }
        takeDrawn(v);
        pointerTick(v);
        uint64 t0 = vgc_UsNow(), open = paceOpen(v);
        if (open > t0 + 2000000) { /* (longer than any pause: the clock changed) */
            open = v->paceFree = v->holdUntil = 0;
        }
        if (t0 < open) {
            VGC_COUNT(16);
            VGC_STAT(holdSkips);
            owed = 1; /* 1.41: sent when the pause ends, not at the next tick after it */
            if (rt && !retryPending) {
                rt->Request.io_Command = TR_ADDREQUEST;
                rt->Time.Seconds = (uint32)((open - t0) / 1000000);
                rt->Time.Microseconds = (uint32)((open - t0) % 1000000);
                IExec->SendIO((struct IORequest *)rt);
                retryPending = 1;
            }
            continue;
        }
        /* (the whole screen once a second stays: programs that draw into a locked bitmap
           (LockBitMap, software renderers) report no damage, and this is how their pictures
           appear; review 12-13, D L12 checked) */
        BOOL full = v->fullPending > 0 || ticks - v->lastFull >= second;
        if (full) {
            if (!presentFull(v)) {
                owed = 1; /* the previous update is still on its way: after its answer */
                continue;
            }
            if (v->fullPending > 1) {
                v->fullPending--;
                v->fullSentUs = t0;
            } else if (v->fullPending && secondDue(v, t0, v->fullSentUs)) {
                v->fullPending = 0; /* (1.41: less than a tick after the first: one more) */
            }
            v->lastFull = ticks;
        } else if (v->nPending > 0) {
            VGC_COUNT(15);
            if (scanoutReady(v) && !presentBoxes(v, v->pending, v->nPending, 1)) {
                owed = 1;
                continue;
            }
        } else if (v->palettePending) {
            /* 1.31: only the palette changed (8-bit screen drawn by the host): 1 KB and a draw */
            if (scanoutReady(v) && v->clutIdx && !presentScreen(v, 0)) {
                owed = 1;
                continue;
            }
            v->palettePending = 0;
        } else {
            owed = 0;
            if (v->shareEarly && v->composePlain) {
                /* 1.41: nothing new: the tick keeps its turn, and the next frame of a full-screen program is
                   shown as soon as it is there (the library wakes us at the end of its present). A tick often
                   falls between an update and the program's next frame; that frame then waited for the tick
                   after, and a program about as fast as the display had drawn over it by then, so many of its
                   frames were never shown. Still at most one update a tick. */
                v->share->driverWaiting = 1;
                deferred = 1;
                if (v->share->dirty[2] >= v->share->dirty[0] && v->flushSig) {
                    IExec->Signal(v->flushTask, v->flushSig); /* a present ended since takeShared: look again */
                }
            }
            continue;
        }
        owed = 0;
        v->nPending = 0;
        afterUpdate(v, full, t0);
        uint64 t1 = vgc_UsNow();
        v->holdUntil = t1 + (t1 - t0);
#ifdef VGC_TIMING
        timingNote(v, full, t1 - t0);
#endif
    }
}

BOOL vgc_StartFlushTask(void) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = v->IExec;
    if (v->flushTask) {
        return TRUE;
    }
    v->flushTask = IExec->CreateTaskTags("vividus flush", 10, (CONST_APTR)flushTask, 32768, TAG_DONE);
    if (v->flushTask == NULL) {
        IExec->DebugPrintF("[vividus.chip] cannot start the flush task\n");
        return FALSE;
    }
    return TRUE;
}
