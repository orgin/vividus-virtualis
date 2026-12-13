/*
 * flush.c -- the flush task: shows the screen bitmap graphics.library drew on the host.
 *
 * The scanout is a virgl resource whose backing is the visible origin of the screen bitmap
 * itself (X8R8G8B8 for A8R8G8B8 screens, B5G6R5 for R5G6B5PC: the same bytes). CLUT screens
 * (1.31): the host draws the scanout from the screen's bytes and the palette (clut.c); where
 * that path's self-test failed, a 32-bit shadow filled through the palette by the CPU.
 *
 * What changed: with GRANTDIRECTACCESS graphics.library draws everything with the CPU (the 2D
 * functions in blit.c are not called without BIF_BLITTER) and only calls WaitBlitter before
 * touching board memory. After a WaitBlitter the whole visible screen is transferred and
 * flushed, in that update and the next; otherwise only rectangles: the soft pointer's when it
 * moved (bi->MouseRect) and those of vividus.library's GL presents (VGPUDisplayShare: their
 * WaitBlitter calls do not count, the library hands over what they changed, and no update
 * runs while a direct present is between its write and its pointer repair). A whole screen
 * once a second anyway. Each tick is the mode's refresh rate.
 *
 * Updates are paced: after one, none for as long as it took. Each flush costs the host about
 * the same whatever its size (QEMU's egl-headless display reads the whole display back), and
 * the GL work waits behind it in the same queue: updating at every change made Seascape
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

/* Shows a rectangle of the visible screen (scanout coordinates, clipped): one transfer from
   the screen bitmap (or the CLUT shadow) and a flush. With library 1.13 the flush is not
   waited for and one update is in flight at most: FALSE when the previous one has not been
   shown yet (nothing sent; the caller keeps what changed for the next tick). */
static BOOL presentBox(struct VGC *v, int32 x0, int32 y0, int32 x1, int32 y1, int indices) {
    x0 = x0 > 0 ? x0 : 0;
    y0 = y0 > 0 ? y0 : 0;
    x1 = x1 < (int32)v->scanW - 1 ? x1 : (int32)v->scanW - 1;
    y1 = y1 < (int32)v->scanH - 1 ? y1 : (int32)v->scanH - 1;
    if (x0 > x1 || y0 > y1) {
        return TRUE;
    }
    if (v->asyncFlush && v->flushInFlight) {
        if (vgc_UsNow() - v->flushSentUs < 500000) {
            VGC_COUNT(17);
            v->flushBusy++;
            return FALSE; /* the host is still on the previous update (its answer signals us) */
        }
        v->flushInFlight = 0; /* no answer in half a second: do not stop showing updates */
        static int told;
        if (told++ < 3) {
            v->IExec->DebugPrintF("[vividus.chip] update not answered after 0.5 s\n");
        }
    }
    /* the pause after the update counts from here, as with the waiting flush: the wait for a GL
       present's copy below is part of what the update cost (fewer updates while GL frames come) */
    v->flushSentUs = vgc_UsNow();
    uint32 x = x0, y = y0, w = x1 - x0 + 1, h = y1 - y0 + 1;
    uint32 stride = v->scanBpr, offset;
    vgc_GpuWaitBoard(v); /* the host's transfer reads board memory (the screen: no GL present writes it) */
    if (v->clutIdx) {
        /* 1.31: an 8-bit screen drawn by the host: the box's bytes (none for a palette change),
           the palette when it changed, the draw; then the flush as below */
        struct VGPUBox ib = {x, y, 0, w, h, 1};
        struct VGPUBox fb = {x, y, 0, w, h, 1};
#ifdef VGC_TIMING
        uint64 ta = vgc_UsNow();
        int32 crc = vgc_ClutUpdate(v, indices ? &ib : NULL);
        uint64 tb = vgc_UsNow();
        int32 cfrc = crc == VGPU_OK ? (v->asyncFlush ? flushAsync(v, &fb) : v->IVGPU->FlushResource(v->session, v->scanRes, &fb))
                                    : crc;
        g_tTransfer += tb - ta;
        g_tFlush += vgc_UsNow() - tb;
        VGC_COUNT(23);
        if (crc != VGPU_OK || cfrc != VGPU_OK) {
#else
        if (vgc_ClutUpdate(v, indices ? &ib : NULL) != VGPU_OK ||
            (v->asyncFlush ? flushAsync(v, &fb) : v->IVGPU->FlushResource(v->session, v->scanRes, &fb)) != VGPU_OK) {
#endif
            v->flushErrors++;
            if (v->flushErrors < 5) {
                v->IExec->DebugPrintF("[vividus.chip] present failed\n");
            }
            return TRUE;
        }
        v->palettePending = 0;
        v->flushes++;
        return TRUE;
    }
    if (v->scanFormat == RGBFB_CLUT) {
        clutToShadow(v, v->scanSrc, v->scanBpr, v->scanW, x, y, w, h);
        stride = v->scanW * 4;
        offset = y * stride + x * 4;
    } else {
        offset = y * stride + x * vgc_Bpp(v->scanFormat);
    }
    struct VGPUBox box = {x, y, 0, w, h, 1};
#ifdef VGC_TIMING
    uint64 ta = vgc_UsNow();
    int32 trc = v->IVGPU->TransferToHost(v->session, v->ctx, v->scanRes, &box, 0, stride, 0, offset);
    uint64 tb = vgc_UsNow();
    int32 frc = trc == VGPU_OK ? (v->asyncFlush ? flushAsync(v, &box) : v->IVGPU->FlushResource(v->session, v->scanRes, &box))
                               : trc;
    g_tTransfer += tb - ta;
    g_tFlush += vgc_UsNow() - tb;
    if (trc != VGPU_OK || frc != VGPU_OK) {
#elif defined(VGC_NOUPLOAD)
    /* measurement only (phase 4 estimate): the update without its copy up (the display goes stale) */
    if ((v->asyncFlush ? flushAsync(v, &box) : v->IVGPU->FlushResource(v->session, v->scanRes, &box)) != VGPU_OK) {
#else
    if (v->IVGPU->TransferToHost(v->session, v->ctx, v->scanRes, &box, 0, stride, 0, offset) != VGPU_OK ||
        (v->asyncFlush ? flushAsync(v, &box) : v->IVGPU->FlushResource(v->session, v->scanRes, &box)) != VGPU_OK) {
#endif
        v->flushErrors++;
        if (v->flushErrors < 5) {
            v->IExec->DebugPrintF("[vividus.chip] present failed\n");
        }
        return TRUE;
    }
    v->flushes++;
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

/* The whole visible screen. FALSE: deferred (see presentBox). */
static BOOL presentFull(struct VGC *v) {
    return scanoutReady(v) ? presentBox(v, 0, 0, v->scanW - 1, v->scanH - 1, 1) : TRUE;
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
    v->IExec->DebugPrintF("[vividus.chip]   2D calls: fill %lu inv %lu blit %lu blitnm %lu tmpl %lu pat %lu line %lu p2c %lu p2d %lu; slot50 %lu; host copies %lu\n",
                          g_calls[0], g_calls[1], g_calls[2], g_calls[3], g_calls[4], g_calls[5], g_calls[6], g_calls[7],
                          g_calls[8], g_calls[19], g_calls[20]);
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

static void unite(WORD *a, const WORD *b) {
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
        unite(now, v->mouseRect);
        unite(now, r);
        for (int i = 0; i < 4; i++) {
            v->mouseRect[i] = r[i];
        }
        v->mouseImage = img;
        unite(v->pending, now);
        if (!v->mousePending) {
            empty(v->mouseDirty);
        }
        unite(v->mouseDirty, now);
        v->mousePending = 1;
    }
}

/* After an update: what the next one must show again. The pointer's last change (see
   pointerTick), and after a full update the pointer's square, twice: the full update may have
   caught it taken off for drawing nearby (the host reads the screen later than we ask, while
   the CPU goes on drawing). */
static void afterUpdate(struct VGC *v, BOOL full) {
    if (v->mousePending) {
        unite(v->pending, v->mouseDirty);
        v->mousePending = 0;
    }
    if (full) {
        v->ptrRepaint = 2;
    }
    if (v->ptrRepaint) {
        v->ptrRepaint--;
        unite(v->pending, v->mouseRect);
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
    unite(v->pending, r);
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
    unite(v->pending, r);
}

#ifdef VGC_FLUSHSTATS
#define VGC_STAT(f) (v->f++)
#else
#define VGC_STAT(f) ((void)0)
#endif
#define TICK_SLACK_US 2000 /* 1.15: a tick this much past its deadline is made by any wake */
/* 1.16: an update put off while compose.task was interrupted: tried again this soon, this many times */
#define COMPOSE_RETRY_US 1000
#define COMPOSE_BUSY_MAX 8

static void flushTask(void) {
    struct VGC *v = g_vgc;
    struct ExecIFace *IExec = v->IExec;
    BYTE sig = IExec->AllocSignal(-1);
    v->flushSig = sig >= 0 ? 1UL << sig : 0;
    BYTE dsig = IExec->AllocSignal(-1);
    v->flushDoneSig = dsig >= 0 ? 1UL << dsig : 0; /* library 1.13: an update was shown */
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *tr = port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                              ASOIOR_ReplyPort, port, TAG_DONE)
                                  : NULL;
    /* 1.16: a short wait after an update put off because compose.task was interrupted (below) */
    struct TimeRequest *rt = NULL; /* (a copy of tr once it is open) */
    int retryPending = 0, composeWait = 0, composeBusy = 0;
    int timerOpen = 0, timerPending = 0;
    uint32 ticks = 0, lateTicks = 0;
    uint32 rescuesSeen = 0; /* 1.36: the vblank task's count at the last tick */
#ifdef VGC_FLUSHSTATS
    uint32 wakeLate5 = 0, wakeLateMax = 0, workMax = 0, work5 = 0;
    uint64 tickStart = 0;
#endif
    uint64 nextTick = 0; /* 1.14: when the pending tick is due (vgc_UsNow) */
    uint64 lastTickDue = 0; /* 1.15: the deadline of the last tick made (by the timer or another wake) */
    int deferred = 0; /* this tick's update waits for a present to end */
    int afterCompose = 0; /* 1.15: a tick found the compositor writing: the update follows its end */
    v->mouseRect[2] = v->mouseRect[3] = -1;
    empty(v->pending);
    v->composeDirty[2] = v->composeDirty[3] = -1;
    v->composeAgain[2] = v->composeAgain[3] = -1;
    v->drawDirty[2] = v->drawDirty[3] = -1;
    v->drawSeen = v->drawSerial - 1; /* a full present first */
    if (v->shareDirty && v->flushSig) {
        v->share->driverSignal = v->flushSig;
        v->share->driverTask = IExec->FindTask(NULL);
    }
    v->flushRunning = 1;
    IExec->DebugPrintF("[vividus.chip] flush task running\n");
    for (;;) {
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
        if ((got & v->flushDoneSig) && v->flushInFlight) {
            /* the host has shown the update: none for as long as it took (its display updates
               take turns with GL in QEMU's main thread; the waiting flush paced like this) */
            uint64 now = vgc_UsNow();
            v->flushInFlight = 0;
            v->holdUntil = now + (now - v->flushSentUs);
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
            deferred = 0; /* the present this tick waited for has ended (the library woke us) */
        } else if (composeWait && retried) {
            composeWait = 0; /* 1.16: the update put off for compose.task, again */
        } else {
            continue; /* changes are presented at the next tick */
        }
        /* With GRANTDIRECTACCESS we never learn what changed, only that the CPU is about to
           draw (WaitBlitter, state changes): then the whole screen, in this update and the
           next (drawing that began after WaitBlitter ends within them); else only the
           pointer's rectangles and those of the library's GL presents. Once a second the
           whole screen anyway, for anything drawn unannounced.
           Paced: after an update, none for as long as it took (the host is busy with it: it
           reads the whole display back for each flush, whatever its size, so updates as fast
           as the CPU draws would leave nothing for GL; what changed meanwhile is collected). */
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
        if (v->composeTask && v->composeTask->tc_State == TS_READY && composeBusy < COMPOSE_BUSY_MAX) {
            /* 1.16: compose.task was interrupted, by this task (which runs above it) or another: it may be
               writing the screen with the soft pointer taken off for it, outside a compose hook (the 1.11
               wait and the composing skip see only the hooks). An update now showed the pointer gone for
               one or two of the host's pictures, over every GL window (a 3D game: in 3-7% of the updates,
               the pointer flickered). Tried again in a millisecond, at most COMPOSE_BUSY_MAX times in a row
               (a compositor starved by busier tasks does not stop the picture). */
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
        vgc_TakeComposed(v, v->pending);
        takeDrawn(v);
        pointerTick(v);
        uint64 t0 = vgc_UsNow();
        if (t0 < v->holdUntil) {
            VGC_COUNT(16);
            VGC_STAT(holdSkips);
            continue;
        }
        /* (the whole screen once a second stays: programs that draw into a locked bitmap
           (LockBitMap, software renderers) report no damage, and this is how their pictures
           appear; review 12-13, D L12 checked) */
        BOOL full = v->fullPending > 0 || ticks - v->lastFull >= second;
        if (full) {
            if (!presentFull(v)) {
                continue; /* the previous update is still on its way: next tick */
            }
            if (v->fullPending) {
                v->fullPending--;
            }
            v->lastFull = ticks;
        } else if (v->pending[2] >= v->pending[0]) {
            VGC_COUNT(15);
            if (scanoutReady(v) && !presentBox(v, v->pending[0], v->pending[1], v->pending[2], v->pending[3], 1)) {
                continue;
            }
        } else if (v->palettePending) {
            /* 1.31: only the palette changed (8-bit screen drawn by the host): 1 KB and a draw */
            if (scanoutReady(v) && v->clutIdx && !presentBox(v, 0, 0, v->scanW - 1, v->scanH - 1, 0)) {
                continue;
            }
            v->palettePending = 0;
        } else {
            continue;
        }
        empty(v->pending);
        afterUpdate(v, full);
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
