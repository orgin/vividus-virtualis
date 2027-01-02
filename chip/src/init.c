/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * init.c -- HardwareInit: vividus.library session, the host's display, board memory,
 * BoardInfo and the screen modes.
 *
 * Runs during graphics.library's start-up (before DOS and timer.device): no DOS calls.
 */
#include "vgc.h"
#include <proto/exec.h>
#include <stdarg.h>

struct VGC *g_vgc;
extern struct ExecIFace *g_IExec;

/* The board's own screen sizes. AmigaOS offers the modes of the monitor's MODE tool types and
   numbers them after these (13 sizes here: the first MODE line's modes are 0x500d1x00), so this
   list must not change: a size added here moves every saved mode ID by one.
   1.25: the host's size and the EDID's sizes are no longer added. They follow the QEMU window
   (a maximized one, 1700x1000 or any other size missing here added a 14th size), so a saved
   mode ID named the next smaller mode after such a boot. */
static const struct {
    UWORD w, h;
} modes[] = {{640, 480},   {800, 600},   {1024, 768},  {1280, 720},  {1280, 800},  {1280, 1024},
             {1440, 900},  {1600, 900},  {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200},
             {2560, 1440}};

static const struct {
    int modeClass;
    UBYTE depth;
} depths[] = {{MC_CHUNKY, 8}, {MC_HICOLOR, 16}, {MC_TRUEALPHA, 32}};

static BOOL resolutionExists(struct BoardInfo *bi, UWORD w, UWORD h) {
    struct ExecIFace *IExec = g_IExec;
    for (struct Node *n = IExec->GetHead((struct List *)&bi->ResolutionsList); n; n = IExec->GetSucc(n)) {
        struct Resolution *r = (struct Resolution *)n;
        if (r->Width == w && r->Height == h) {
            return TRUE;
        }
    }
    return FALSE;
}

static uint32 countRes(struct BoardInfo *bi) {
    struct ExecIFace *IExec = g_IExec;
    uint32 n = 0;
    for (struct Node *x = IExec->GetHead((struct List *)&bi->ResolutionsList); x; x = IExec->GetSucc(x)) {
        n++;
    }
    return n;
}

static char *putNum(char *p, uint32 v) {
    char d[10];
    int n = 0;
    do {
        d[n++] = '0' + v % 10;
        v /= 10;
    } while (v);
    while (n) {
        *p++ = d[--n];
    }
    return p;
}

/* One screen size with a ModeInfo per depth (8, 16, 32 bits). Timing: CVT reduced blanking at
   60 Hz; the virtio-gpu has no timing, but graphics.library and the refresh tick use it (1.21:
   the tick follows the host screen's rate instead when the EDID gives it, v->hostMilliHz;
   the modes stay nominal 60 Hz: the monitor file allows 50-75 Hz and lists its modes at 60,
   and a 144/240 Hz timing would be filtered by graphics.library against it. So WaitTOF follows
   the host screen while the modes say 60 Hz; README.txt says so, review 12-13, C L3) */
static void addMode(struct BoardInfo *bi, UWORD w, UWORD h, uint32 slot) {
    struct ExecIFace *IExec = g_IExec;
    if (w == 0 || h == 0 || w > 4096 || h > 4096 || slot > 15 || resolutionExists(bi, w, h)) {
        return;
    }
    struct Resolution *res = IExec->AllocVecTags(sizeof(*res), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (res == NULL) {
        return;
    }
    res->P96ID[0] = 'R';
    res->P96ID[1] = 'T';
    res->P96ID[2] = 'G';
    res->P96ID[3] = '-';
    res->P96ID[4] = '0' + bi->BoardNum % 10;
    res->P96ID[5] = ':';
    char *p = res->Name;
    for (const char *s = "VGPU:"; *s; s++) {
        *p++ = *s;
    }
    p = putNum(p, w);
    *p++ = 'x';
    p = putNum(p, h);
    *p = 0;
    res->Node.ln_Name = res->P96ID;
    /* graphics.library puts the pixel format in the low 16 bits (0x1000 CLUT, 0x1100
       RGB16PC, 0x1303 BGRA32): the resolution's index goes in bits 16-19 (as other OS4
       drivers' IDs show: 0x50001000, 0x50011000, ...) */
    res->DisplayID = 0x50000000 | ((slot & 0xF) << 16);
    res->Width = w;
    res->Height = h;
    res->Flags = P96F_FAMILY;
    res->BoardInfo = bi;
    const UWORD hTotal = w + 160, vTotal = h + 23;
    int made = 0;
    for (unsigned d = 0; d < sizeof(depths) / sizeof(depths[0]); d++) {
        if (depths[d].depth == 32 && g_vgc && g_vgc->no32) { /* 1.37: the host cannot show them */
            continue;
        }
        struct ModeInfo *mi = IExec->AllocVecTags(sizeof(*mi), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
        if (mi == NULL) {
            continue;
        }
        mi->Width = w;
        mi->Height = h;
        mi->Depth = depths[d].depth;
        mi->Flags = GMF_HPOLARITY | GMF_VPOLARITY;
        mi->HorTotal = hTotal;
        mi->HorBlankSize = hTotal - w;
        mi->HorSyncStart = 48;
        mi->HorSyncSize = 32;
        mi->VerTotal = vTotal;
        mi->VerBlankSize = vTotal - h;
        mi->VerSyncStart = 3;
        mi->VerSyncSize = 6;
        mi->PixelClock = (uint32)hTotal * vTotal * 60;
        mi->clock = 1;
        mi->clock_div = 1;
        res->Modes[depths[d].modeClass] = mi;
        made++;
    }
    if (!made) {
        IExec->FreeVec(res);
        return;
    }
    IExec->AddTail((struct List *)&bi->ResolutionsList, (struct Node *)res);
}

/* 1.21: the refresh of the EDID's first (preferred) detailed timing: QEMU puts the host screen's
   rate there when its display passes one (GTK; Celeritas's SDL), else 75 Hz, which is taken as
   not known. 1.25: the EDID's sizes are no longer screen modes (see modes[]). */
static void readEdid(struct VGC *v, const struct VGPUDisplay *d) {
    if (d->edidSize < 128) {
        return;
    }
    for (int o = 54; o <= 108; o += 18) {
        const uint8 *t = d->edid + o;
        uint32 clock = (uint32)(t[0] | (t[1] << 8)) * 10000; /* Hz */
        if (clock == 0) {
            continue; /* not a timing (a monitor descriptor) */
        }
        uint32 hTot = (t[2] | ((t[4] & 0xF0) << 4)) + (t[3] | ((t[4] & 0x0F) << 8));
        uint32 vTot = (t[5] | ((t[7] & 0xF0) << 4)) + (t[6] | ((t[7] & 0x0F) << 8));
        if (hTot && vTot) {
            v->edidMilliHz = (uint32)((uint64)clock * 1000 / ((uint64)hTot * vTot));
        }
        break;
    }
    /* A pixel clock of 655.36 MHz or more (e.g. 2560x1440 at 165 Hz) does not fit a detailed
       timing: QEMU then leaves it out and puts the timing in a DisplayID extension block (Type I
       detailed timing, data block 0x03: a 24-bit clock in 10 kHz units, sizes stored minus one) */
    uint32 blocks = d->edid[126];
    for (uint32 k = 1; v->edidMilliHz == 0 && k <= blocks && 128 * (k + 1) <= d->edidSize; k++) {
        const uint8 *x = d->edid + 128 * k;
        if (x[0] != 0x70) {
            continue; /* not DisplayID */
        }
        uint32 end = 5 + x[2];
        end = end < 127 ? end : 127;
        for (uint32 o = 5; o + 3 <= end;) {
            const uint8 *b = x + o;
            uint32 len = b[2];
            if (b[0] == 0x03 && len >= 20 && o + 3 + 20 <= end) {
                const uint8 *t = b + 3;
                /* Hz. DisplayID stores clock / 10 kHz - 1 (Linux adds 1); QEMU's generator writes it
                   without the - 1, so this reads QEMU's exactly and a real monitor's 0.0015% low
                   (no visible effect; review 12-13, A L6) */
                uint32 clock = (uint32)(t[0] | (t[1] << 8) | (t[2] << 16)) * 10000;
                uint32 hTot = (uint32)(t[4] | (t[5] << 8)) + 1 + (uint32)(t[6] | (t[7] << 8)) + 1;
                uint32 vTot = (uint32)(t[12] | (t[13] << 8)) + 1 + (uint32)(t[14] | (t[15] << 8)) + 1;
                if (clock && hTot && vTot) {
                    v->edidMilliHz = (uint32)((uint64)clock * 1000 / ((uint64)hTot * vTot));
                }
                break;
            }
            o += 3 + len;
        }
    }
}

static BOOL openLibrary(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    struct Library *lib = IExec->OpenLibrary("vividus.library", 1);
    if (lib == NULL) {
        /* in the Kickstart but not started yet (boot, before ramlib) */
        struct Resident *r = IExec->FindResident("vividus.library");
        if (r) {
            IExec->InitResident(r, 0);
            lib = IExec->OpenLibrary("vividus.library", 1);
        }
    }
    if (lib == NULL) {
        IExec->DebugPrintF("[vividus.chip] vividus.library missing (it must be in the Kickstart)\n");
        return FALSE;
    }
    if (lib->lib_Version == 1 && lib->lib_Revision < 5) {
        IExec->DebugPrintF("[vividus.chip] vividus.library %ld.%ld too old (1.5 needed)\n",
                           (int32)lib->lib_Version, (int32)lib->lib_Revision);
        IExec->CloseLibrary(lib);
        return FALSE;
    }
    v->vgpuBase = lib;
    v->IVGPU = (struct VividusIFace *)IExec->GetInterface(lib, "main", 1, NULL);
    if (v->IVGPU == NULL) {
        return FALSE;
    }
    /* 1.6: which task is presenting straight into the screen (its WaitBlitter is not drawing
       we must upload); before 1.6 every WaitBlitter counts */
    v->share = lib->lib_Version > 1 || lib->lib_Revision >= 6 ? v->IVGPU->GetDisplayShare() : NULL;
    v->shareDirty = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 7);
    /* 1.16: the share ends with our block for status tools (GetFeatures) */
    v->shareInfo = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 16);
    /* 1.20: every presenting task in the share (and which of them blit through graphics.library) */
    v->sharePresenters = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 20);
    /* 1.19: host 2D's state and counters in the share (status tools: GetFeatures) */
    v->shareHost2D = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 21);
    /* 1.20: the time per picture sent to the host (the library paces GL windows' composes by it) */
    v->shareRefresh = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 22);
    /* 1.31: whether 8-bit screens are drawn by the host GPU (status tools) */
    v->shareClut = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 25);
    /* 1.34: the library passes ENV:Vividus/GpuClut (the flush task follows it, see flush.c) */
    v->shareClutCpu = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 26);
    /* 1.36: the share's presentingSerial (a present that never ends no longer stops the screen) */
    v->sharePresSerial = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 28);
    /* 1.40: the share's updating (a present straight into the screen waits for our update) */
    v->shareUpdating = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 34);
    /* 1.41: a present straight into the screen hands over what it changed before it ends (and wakes us):
       a tick that found nothing new can wait for it (flush.c) */
    v->shareEarly = v->shareDirty && (lib->lib_Version > 1 || lib->lib_Revision >= 35);
    /* 1.13: updates without waiting for the host's answer (ENV is not readable this early) */
    v->asyncFlush = lib->lib_Version > 1 || lib->lib_Revision >= 13;
#ifdef VGC_SYNCFLUSH
    v->asyncFlush = 0; /* test builds: the old waiting flush */
#endif
    if (v->asyncFlush) {
        IExec->DebugPrintF("[vividus.chip] screen updates without waiting for the host\n");
    }
    /* 1.12: GL presents without waiting into bitmaps in board memory; this board waits for them
       (vgc_GpuWait, from WaitBlitter and FreeCardMem) */
    v->sharePresents = v->share && (lib->lib_Version > 1 || lib->lib_Revision >= 12);
    if (v->sharePresents) {
        v->share->driverWaitsPresents = 1;
    }
    v->composeHooks = 1;
    int32 rc = v->IVGPU->OpenSession(&v->session);
    if (rc != VGPU_OK) {
        IExec->DebugPrintF("[vividus.chip] no session (error %ld): no usable virtio-gpu-gl\n", rc);
        return FALSE;
    }
    /* 1.37, library 1.29: the session is the board's, not the boot process's that opened it (that
       one ends: the library would take the session for an ended program's when its contexts run
       out) */
    if (lib->lib_Version > 1 || lib->lib_Revision >= 29) {
        v->IVGPU->SetSessionOwner(v->session, NULL);
    }
    rc = v->IVGPU->CreateContext(v->session, "vividus.chip", &v->ctx);
    if (rc != VGPU_OK) {
        IExec->DebugPrintF("[vividus.chip] no 3D context (error %ld)\n", rc);
        return FALSE;
    }
    return TRUE;
}

/* Board memory in the device's host-visible memory: the whole region up to BOARD_SHARED_MAX,
   halved until it maps. The buffer lives as long as the board (the library refuses to drop a
   blob that backs resources, and removes it last after a warm reboot). */
/* 1.37: the time of reading 1 MB of m against 1 MB of RAM, times 10 (0: not measured). Three
   rounds, each read once first (it brings both in on the host) and then timed under Forbid;
   the fastest of each counts (a task switch or a host hiccup in one round must not move
   board memory to RAM). */
static uint32 sumWords(const uint32 *p, uint32 n) {
    uint32 a = 0;
    for (uint32 i = 0; i < n; i += 8) {
        a += p[i] ^ p[i + 1] ^ p[i + 2] ^ p[i + 3] ^ p[i + 4] ^ p[i + 5] ^ p[i + 6] ^ p[i + 7];
    }
    return a;
}
static uint32 readRatio10(struct VGC *v, const uint8 *m) {
    struct ExecIFace *IExec = v->IExec;
    const uint32 n = (1024 * 1024) / 4;
    uint32 *ram = IExec->AllocVecTags(1024 * 1024, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (ram == NULL) {
        return 0;
    }
    volatile uint32 sink = 0;
    uint32 tr = ~0u, tm = ~0u;
    for (int round = 0; round < 3; round++) {
        sink += sumWords(ram, n) + sumWords((const uint32 *)m, n);
        IExec->Forbid(); /* (no task switch; interrupts the minimum of three absorbs) */
        uint32 t0 = vgc_Tb();
        sink += sumWords(ram, n);
        uint32 t1 = vgc_Tb();
        sink += sumWords((const uint32 *)m, n);
        uint32 t2 = vgc_Tb();
        IExec->Permit();
        tr = t1 - t0 < tr ? t1 - t0 : tr;
        tm = t2 - t1 < tm ? t2 - t1 : tm;
        if (tr && (uint64)tm > (uint64)tr * 10) {
            break; /* clearly slow: no more slow rounds at boot */
        }
    }
    (void)sink;
    IExec->FreeVec(ram);
    return tr ? (uint32)((uint64)tm * 10 / tr) : 0;
}

static BOOL sharedMemory(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    struct Library *lib = v->vgpuBase;
    uint64 region = 0;
    if (lib->lib_Version == 1 && lib->lib_Revision < 10) {
        v->boardWhy = VGPU_WHY_OLDLIBRARY;
        return FALSE;
    }
    if (v->IVGPU->GetParam(v->session, VGPU_PARAM_HOST_VISIBLE, &region) != VGPU_OK || region == 0) {
        v->boardWhy = VGPU_WHY_NOHOSTMEM;
        return FALSE;
    }
    if (region < 16 * 1024 * 1024) {
        v->boardWhy = VGPU_WHY_HOSTMEMSMALL;
        return FALSE;
    }
    uint32 size = region > BOARD_SHARED_MAX ? BOARD_SHARED_MAX : (uint32)region & ~(1024 * 1024 - 1);
    for (; size >= 16 * 1024 * 1024; size /= 2) {
        uint32 h = 0, info = 0;
        if (v->IVGPU->CreateBlobBuffer(v->session, v->ctx, size, VIRGL_BIND_SHADER_BUFFER | VIRGL_BIND_SAMPLER_VIEW,
                                       VIRGL_RESOURCE_FLAG_MAP_PERSISTENT | VIRGL_RESOURCE_FLAG_MAP_COHERENT,
                                       &h) != VGPU_OK) {
            continue;
        }
        uint8 *m = v->IVGPU->MapBlob(v->session, h, &info);
        if (m == NULL) {
            v->IVGPU->DestroyResource(v->session, h);
            continue;
        }
        /* the host does not clear it. 1.38: in doubles (stfd: 8 bytes a store, half the stores of
           the word loop; 256 MB at every boot on the emulated CPU; review 12-13, D L6) */
        double *dz = (double *)m;
        for (uint32 i = 0; i < size / 8; i += 8) {
            dz[i] = dz[i + 1] = dz[i + 2] = dz[i + 3] = dz[i + 4] = dz[i + 5] = dz[i + 6] = dz[i + 7] = 0.0;
        }
        /* 1.37: how fast the guest CPU reads it. The host driver chooses where the buffer lives
           (write-combined on Mesa's AMD drivers, unknown on others): uncached, every CPU read of
           board memory (drawing, compositing, ReadPixelArray) would be far slower than RAM. "RAM
           speed" was measured on one host only (review 12-13, C M1). More than four times RAM's
           time: board memory in RAM instead. */
        uint32 slow = readRatio10(v, m);
        IExec->DebugPrintF("[vividus.chip] host-visible memory reads in %ld.%ld times RAM's time\n", slow / 10, slow % 10);
        if (slow > 40) {
            IExec->DebugPrintF("[vividus.chip] host-visible memory reads %ld.%ld times slower than RAM: board memory in RAM\n",
                               slow / 10, slow % 10);
            v->IVGPU->UnmapBlob(v->session, h);
            v->IVGPU->DestroyResource(v->session, h);
            v->boardWhy = VGPU_WHY_SLOWHOSTMEM;
            return FALSE;
        }
        v->mem = m;
        v->memSize = size;
        v->memBlob = h;
        IExec->DebugPrintF("[vividus.chip] board memory shared with the host: %ld of %ld MB (host caching %ld)\n",
                           size >> 20, (uint32)(region >> 20), info);
        return TRUE;
    }
    IExec->DebugPrintF("[vividus.chip] host-visible memory (%ld MB) not usable: board memory in RAM\n",
                       (uint32)(region >> 20));
    v->boardWhy = VGPU_WHY_NOMAP;
    return FALSE;
}

/* 1.12: our decisions into the library's share, for status tools (library 1.16 or newer:
   older shares end before the block). Also called when one of them changes later. */
void vgc_ShareInfo(struct VGC *v) {
    if (v == NULL || !v->shareInfo) {
        return;
    }
    struct ExecIFace *IExec = v->IExec;
    struct VGPUChipInfo c;
    memset(&c, 0, sizeof(c));
    c.version = VGC_VERSION;
    c.revision = VGC_REVISION; /* 1.17: was 13 since 1.13 */
    c.boardMemory = v->memBlob ? VGPU_BOARDMEM_HOST : VGPU_BOARDMEM_RAM;
    c.boardMemoryWhy = v->memBlob ? VGPU_WHY_NONE : v->boardWhy;
    c.boardMemorySize = v->memSize;
    c.gpu2D = v->gpuOn != 0;
    c.gpu2DWhy = v->gpuOn ? VGPU_WHY_NONE : v->gpuWhy;
    c.gpuComposite = v->compOn ? 1 | (v->comp16On ? 2 : 0) : 0; /* 1.26: bit 1, 16-bit screens too */
    c.gpuCompositeWhy = v->compOn ? VGPU_WHY_NONE : v->compWhy;
    c.asyncUpdates = v->asyncFlush != 0;
    c.composeHooks = v->composeHooks && !vgc_ComposeScanFailed();
    c.composeHooksWhy = c.composeHooks ? VGPU_WHY_NONE : VGPU_WHY_NOTASK;
    IExec->Forbid();
    v->share->chip = c;
    if (v->shareHost2D) {
        v->share->host2D = v->h2dOn != 0; /* 1.19 (host2d.c, called before) */
        v->share->host2DOps = v->h2dOps;
        v->share->host2DRefused = v->h2dRefused;
    }
    if (v->shareRefresh) {
        v->share->refreshUs = v->refreshUs;
    }
    if (v->shareClut) {
        /* 1.34: off when ENV:Vividus/GpuClut is 0 (and the self-test passed) */
        v->share->clutGpu = v->clutOn && !v->clutCpu;
        v->share->clutGpuWhy = !v->clutOn ? v->clutWhy : v->clutCpu ? VGPU_WHY_SETTING : VGPU_WHY_NONE;
    }
    IExec->Permit();
}

/* 1.17: a board start that failed gives back what it had (it kept the library's session,
   holding the device, and its memory) */
/* 1.37: can the host sample X8R8G8B8 textures (the 32-bit scanout's format)? Bit 4 of the
   capset's sampler format mask (little-endian words after max_version). Unknown: yes, as before. */
static int hostHas32(struct VGC *v) {
#ifdef VGC_TEST_NO32
    v->IExec->DebugPrintF("[vividus.chip] TEST BUILD no32\n"); /* make_lha.sh refuses this build */
    return 0; /* test builds: this path on a host that has the format */
#endif
    uint8 caps[64];
    uint32 got = 0;
    if ((v->IVGPU->GetCaps(v->session, 2, 2, caps, sizeof(caps), &got) != VGPU_OK || got < 8) &&
        (v->IVGPU->GetCaps(v->session, 1, 1, caps, sizeof(caps), &got) != VGPU_OK || got < 8)) {
        return 1;
    }
    return (__builtin_bswap32(*(uint32 *)(caps + 4)) >> 4) & 1;
}

static BOOL initFailed(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    if (v->IVGPU) {
        if (v->share) {
            v->share->driverWaitsPresents = 0;
        }
        if (v->session) {
            v->IVGPU->CloseSession(v->session); /* its context and resources (the shared board memory too) */
        }
        IExec->DropInterface((struct Interface *)v->IVGPU);
    }
    if (v->vgpuBase) {
        IExec->CloseLibrary(v->vgpuBase);
    }
    if (v->mem && !v->memBlob) {
        IExec->FreeVec(v->mem);
    }
    if (v->gpuLock) {
        IExec->FreeSysObject(ASOT_MUTEX, v->gpuLock);
    }
    if (v->gpuCmd) {
        IExec->FreeVec(v->gpuCmd);
    }
    if (v->allocLock) {
        IExec->FreeSysObject(ASOT_MUTEX, v->allocLock);
    }
    if (v->stateLock) {
        IExec->FreeSysObject(ASOT_MUTEX, v->stateLock);
    }
    IExec->FreeVec(v);
    return FALSE;
}

BOOL vgc_InitBoard(struct BoardInfo *bi) {
    struct ExecIFace *IExec = g_IExec ? g_IExec : vgc_MainIExec();
    g_IExec = IExec;
    struct VGC *v = IExec->AllocVecTags(sizeof(*v), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (v == NULL) {
        return FALSE;
    }
    v->IExec = IExec;
    v->bi = bi;
    v->pci = BI_AT(bi, BI_PCIDEVICEPTR, struct PCIDevice *);
    v->refreshUs = 16667; /* until the first mode is set (1.21: then the EDID's rate, below) */
    v->allocLock = IExec->AllocSysObjectTags(ASOT_MUTEX, ASOMUTEX_Recursive, FALSE, TAG_DONE);
    v->stateLock = IExec->AllocSysObjectTags(ASOT_MUTEX, ASOMUTEX_Recursive, FALSE, TAG_DONE);
    if (!v->allocLock || !v->stateLock || !openLibrary(v)) {
        return initFailed(v);
    }
    struct VGPUDisplay *d = IExec->AllocVecTags(sizeof(*d), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (d && v->IVGPU->GetDisplay(v->session, 0, d) == VGPU_OK) {
        v->hostW = d->width;
        v->hostH = d->height;
        readEdid(v, d);
    }
    if (d) {
        IExec->FreeVec(d);
    }
    IExec->DebugPrintF("[vividus.chip] host display %ldx%ld\n", v->hostW, v->hostH);
    /* 1.21: the board's refresh follows the host screen's (75 Hz is QEMU's own when its display
       passes no rate: SDL, VNC, egl-headless; then 60 as before) */
    uint32 mhz = v->edidMilliHz;
    if (mhz >= 74500 && mhz <= 75500) {
        IExec->DebugPrintF("[vividus.chip] display refresh 60 Hz (the EDID's 75 Hz is QEMU's default, not the host screen's)\n");
    } else if (mhz >= 30000 && mhz <= 240000) {
        v->hostMilliHz = mhz;
        IExec->DebugPrintF("[vividus.chip] display refresh %ld.%03ld Hz from the EDID\n", mhz / 1000, mhz % 1000);
    } else {
        IExec->DebugPrintF("[vividus.chip] display refresh 60 Hz (the EDID gives %ld mHz)\n", mhz);
    }
    v->refreshUs = v->hostMilliHz ? (uint32)(1000000000ULL / v->hostMilliHz) : 16667;

    /* board memory: with library 1.10 and QEMU's blob=true,hostmem=N, one mapped host buffer
       (the host GPU reaches it without transfers); else one locked,
       contiguous block of RAM. Either way every bitmap in it is one DMA range. */
    if (!sharedMemory(v)) {
        v->memSize = IExec->AvailMem(MEMF_TOTAL) >= BOARD_RAM_MIN ? BOARD_MEM_SIZE : BOARD_MEM_SMALL;
        for (; v->memSize >= 16 * 1024 * 1024 && v->mem == NULL; v->memSize /= 2) {
            v->mem = IExec->AllocVecTags(v->memSize, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE,
                                         AVT_Alignment, 4096, AVT_ClearWithValue, 0, TAG_DONE);
            if (v->mem) {
                break;
            }
        }
    }
    if (v->mem == NULL) {
        IExec->DebugPrintF("[vividus.chip] no board memory\n");
        return initFailed(v);
    }
    vgc_GpuInit(v); /* sets allocSize; the GPU's 2D on shared board memory */
    vgc_H2DInit(v); /* Celeritas: 2D by the host CPU instead (host2d.c) */
    vgc_ClutInit(v); /* 1.31: 8-bit screens drawn by the host GPU (clut.c) */
    vgc_ShareInfo(v);
    g_vgc = v;

    /* the BoardInfo (PCIGraphics.card has filled it with defaults for its own cards) */
    bi->BoardName = (STRPTR)VGC_BOARDNAME;
    bi->BoardType = BT_VIVIDUS;
    bi->PaletteChipType = 0;
    bi->GraphicsControllerType = 0;
    bi->MoniSwitch = 1;
    bi->BitsPerCannon = 8;
    bi->MemoryClock = 200000000;
    const char *vbi = "Vividus.vbi";
    unsigned i = 0;
    for (; i < sizeof(bi->VBIName) - 1 && vbi[i]; i++) {
        bi->VBIName[i] = vbi[i];
    }
    for (; i < sizeof(bi->VBIName); i++) {
        bi->VBIName[i] = 0;
    }
    bi->RegisterBase = NULL;
    bi->MemoryIOBase = NULL;
    bi->MemoryBase = v->mem;
    bi->MemorySize = v->allocSize;
    BI_AT(bi, BI_MEMORYSPACEBASE, APTR) = v->mem;
    BI_AT(bi, BI_MEMORYSPACESIZE, ULONG) = v->allocSize;
    BI_AT(bi, BI_PCIVENDOR, UWORD) = 0x1AF4;
    BI_AT(bi, BI_PCIDEVICE, UWORD) = 0x1050;
    /* CPU draws into board memory directly (GRANTDIRECTACCESS): no dirty areas are known, only
       that drawing happens (WaitBlitter); see flush.c. The pointer is the OS's soft sprite: the
       host's cursor plane drifts from where AmigaOS puts clicks. */
#ifndef VGC_DIRECTACCESS
    /* the regime of AmigaOS's RadeonRX driver: a blitter and no direct access. graphics.library
       draws through the board's 2D functions (exact rectangles, our fast copies) and keeps
       windows' bitmaps and the compositor's back buffer in board memory; it composites
       through slot 50 (display.c). -DVGC_DIRECTACCESS: the older regime (graphics.library
       draws everything with the CPU, the board only sees WaitBlitter) */
    bi->Flags = BIF_BLITTER | BIF_NOMASKBLITS | BIF_NOC2PBLITS | BIF_INDISPLAYCHAIN | BIF_HARDWARESPRITE |
                BIF_VBLANKINTERRUPT;
#else
    bi->Flags = BIF_GRANTDIRECTACCESS | BIF_NOMASKBLITS | BIF_NOC2PBLITS | BIF_INDISPLAYCHAIN | BIF_HARDWARESPRITE |
                BIF_VBLANKINTERRUPT;
#endif
    bi->RGBFormats = RGBFF_CLUT | RGBFF_R5G6B5PC | RGBFF_A8R8G8B8;
    bi->SoftSpriteFlags = RGBFF_CLUT | RGBFF_R5G6B5PC | RGBFF_A8R8G8B8;
    bi->ChipFlags = 0;
    bi->CardFlags = 0;
    bi->RGBFormat = RGBFB_A8R8G8B8;
    bi->Depth = 32;
    v->no32 = !hostHas32(v);
    if (v->no32) {
        /* 1.37: a 32-bit screen is an X8R8G8B8 texture on the host, which GL ES hosts (macOS
           through ANGLE, any gl=es) cannot make: the Workbench stayed black (review 12-13,
           C H1). Such hosts get 8- and 16-bit screens only. */
        IExec->DebugPrintF("[vividus.chip] the host cannot show 32-bit screens (no X8R8G8B8 texture: a GL ES host?): "
                           "8- and 16-bit screens only\n");
        bi->RGBFormats &= ~RGBFF_A8R8G8B8;
        bi->SoftSpriteFlags &= ~RGBFF_A8R8G8B8;
        bi->RGBFormat = RGBFB_R5G6B5PC;
        bi->Depth = 16;
    }
    bi->Mask = 0xFFFFFFFF;
    bi->Border = 0;
    for (int m = 0; m < MAXMODES; m++) {
        bi->MaxHorValue[m] = bi->MaxVerValue[m] = bi->MaxHorResolution[m] = bi->MaxVerResolution[m] = 0;
        bi->PixelClockCount[m] = 0;
    }
    const int classes[] = {MC_CHUNKY, MC_HICOLOR, MC_TRUEALPHA};
    for (int c = 0; c < (v->no32 ? 2 : 3); c++) { /* 1.37: no 32-bit class on a host without it */
        bi->MaxHorValue[classes[c]] = bi->MaxVerValue[classes[c]] = 4096;
        bi->MaxHorResolution[classes[c]] = bi->MaxVerResolution[classes[c]] = 4096;
        bi->PixelClockCount[classes[c]] = 1;
    }
    bi->MaxMemorySize = v->allocSize;
    bi->MaxChunkSize = v->allocSize;
    vgc_SetFunctions(bi);
    if (v->share) {
        v->share->pointerRect = bi->MouseRect; /* the soft pointer: direct presents keep off it */
    }

    /* modes: the fixed table only (see modes[]); at most 16 resolutions (DisplayID bits 16-19),
       the index is the count so far */
    for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        addMode(bi, modes[m].w, modes[m].h, countRes(bi));
    }
    uint32 slot = countRes(bi);
    IExec->DebugPrintF("[vividus.chip] board ready: %ld MB board memory (%s) at %p, %ld screen sizes\n",
                       v->memSize >> 20, v->memBlob ? "host-visible" : "RAM", v->mem, slot);
    return TRUE;
}

/* ---- no C library ----
   The copies are unrolled 8 words per iteration: under QEMU's emulation the loop overhead of
   a word-at-a-time copy doubles its cost, and the blitter regime's large blits (composited
   windows into the back buffer, the back buffer onto the screen) all run through here. */
static void copyUp(uint32 *dw, const uint32 *sw, unsigned long words) {
    /* 1.4: in doubles: lfd/stfd move 8 bytes as they are, and under emulation the cost is per
       instruction: 2-3x faster in board memory, 1.1-1.3x in RAM (tests/copybench). The
       compositor's copies (a GL window into the back buffer, that onto the screen) were 37% of
       the guest's samples during Seascape. Each block is loaded before it is stored, so a
       forward copy over an overlap (memmove with d < s) stays right. */
    double *d = (double *)dw;
    const double *s = (const double *)sw;
    unsigned long m = words >> 1;
    for (; m >= 8; m -= 8, d += 8, s += 8) {
        double a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
        d[0] = a, d[1] = b, d[2] = c, d[3] = e, d[4] = f, d[5] = g, d[6] = h, d[7] = i;
    }
    while (m--) {
        *d++ = *s++;
    }
    if (words & 1) {
        *(uint32 *)d = *(const uint32 *)s;
    }
}

/* source 2 bytes off the destination's word alignment (16-bit pixels at odd x): whole aligned
   source words, neighbouring halves joined (big-endian). Reads at most the rest of the aligned
   word holding the last source byte. */
static void copyUpHalf(uint32 *dw, const uint8 *ss, unsigned long words) {
    const uint32 *sw = (const uint32 *)(ss - 2);
    uint32 prev = *sw++;
    for (; words >= 4; words -= 4, dw += 4, sw += 4) {
        uint32 a = sw[0], b = sw[1], c = sw[2], e = sw[3];
        dw[0] = (prev << 16) | (a >> 16);
        dw[1] = (a << 16) | (b >> 16);
        dw[2] = (b << 16) | (c >> 16);
        dw[3] = (c << 16) | (e >> 16);
        prev = e;
    }
    while (words--) {
        uint32 a = *sw++;
        *dw++ = (prev << 16) | (a >> 16);
        prev = a;
    }
}

void *memcpy(void *d, const void *s, unsigned long n) {
    uint8 *dd = d;
    const uint8 *ss = s;
    uint32 rel = ((uint32)dd ^ (uint32)ss) & 3;
    if (rel == 0 || (rel == 2 && n >= 8)) {
        while (n && ((uint32)dd & 3)) { /* to a word boundary of the destination */
            *dd++ = *ss++;
            n--;
        }
        if (rel == 0) {
            copyUp((uint32 *)dd, (const uint32 *)ss, n >> 2);
        } else {
            copyUpHalf((uint32 *)dd, ss, n >> 2);
        }
        dd += n & ~3UL;
        ss += n & ~3UL;
        n &= 3;
    }
    while (n--) {
        *dd++ = *ss++;
    }
    return d;
}

void *memmove(void *d, const void *s, unsigned long n) {
    uint8 *dd = d;
    const uint8 *ss = s;
    if (dd <= ss || dd >= ss + n) {
        return memcpy(d, s, n);
    }
    dd += n;
    ss += n;
    if ((((uint32)dd | (uint32)ss | n) & 3) == 0) {
        unsigned long words = n >> 2;
        if (words & 1) { /* the odd word at the end first */
            dd -= 4, ss -= 4;
            *(uint32 *)dd = *(const uint32 *)ss;
        }
        double *dw = (double *)dd; /* in doubles, as copyUp */
        const double *sw = (const double *)ss;
        unsigned long m = words >> 1;
        for (; m >= 8; m -= 8) {
            dw -= 8, sw -= 8;
            double a = sw[0], b = sw[1], c = sw[2], e = sw[3], f = sw[4], g = sw[5], h = sw[6], i = sw[7];
            dw[0] = a, dw[1] = b, dw[2] = c, dw[3] = e, dw[4] = f, dw[5] = g, dw[6] = h, dw[7] = i;
        }
        while (m--) {
            *--dw = *--sw;
        }
        return d;
    }
    while (n--) {
        *--dd = *--ss;
    }
    return d;
}

void *memset(void *d, int c, unsigned long n) {
    uint8 *dd = d;
    while (n--) {
        *dd++ = (uint8)c;
    }
    return d;
}
