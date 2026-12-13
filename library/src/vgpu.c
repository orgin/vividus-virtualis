/* Copyright 2026 the vividus.library authors. SPDX-License-Identifier: MIT (see library/LICENSE) */
/*
 * vividus.library: QEMU's virtio-gpu with virgl (3D) for AmigaOS 4.
 *
 * Built without a C library (-nostdlib): own memset/memcpy/strlen below.
 *
 * Layout:
 *   device   PCI, the BAR5 fix, virtio start-up or takeover of a live device
 *   queue    the control queue: requests with descriptor chains from DMA lists, interrupts
 *   commands virtio-gpu commands (sync or fenced)
 *   methods  the interface
 *
 * Everything the device reads or writes is little-endian: rings and commands via the put/get
 * helpers, registers via byte-reversed loads and stores.
 */
#include <exec/exec.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <exec/interrupts.h>
#include <dos/dos.h>
#include <dos/var.h>
#include <devices/timer.h>
#include <expansion/pci.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <graphics/clip.h>
#include <graphics/layers.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <intuition/intuitionbase.h>
#include <interfaces/intuition.h>
#include <interfaces/layers.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/expansion.h>
#include <interfaces/graphics.h>
#include <interfaces/timer.h>
#include <interfaces/utility.h>
#include <interfaces/vividus.h>
#include "vividus_rev.h"

#define LIBNAME VIVIDUS_NAME

struct ExecIFace *IExec;
static struct DOSIFace *IDOS;
static struct PCIIFace *IPCI;
static struct GraphicsIFace *IGraphics;
static struct TimerIFace *ITimer;
static struct MMUIFace *IMMU; /* 1.28: exec's MMU interface (physical addresses, presentOffscreen) */
static struct IntuitionIFace *IIntuition;
static struct LayersIFace *ILayers;
static struct Library *IntuitionBase, *LayersBase;
static struct UtilityIFace *IUtility;
static struct Library *UtilityBase;
static struct Library *DOSBase, *ExpansionBase, *GfxBase;
static const char verstag[] __attribute__((used)) = VERSTAG;

/* ---- small C library -------------------------------------------------------------------- */

/* 1.20: whole words where both sides allow it (Submit copies each command stream, up to 256 KB:
   the byte loop took ~4.5 instructions a byte on the emulated CPU). The loops must not become
   calls to memcpy/memset themselves (GCC's loop distribution would make them recursive). */
typedef uint32 __attribute__((may_alias)) u32a;
__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memcpy(void *d, const void *s, unsigned long n) {
    uint8 *dd = d;
    const uint8 *ss = s;
    if (n >= 16 && (((uint32)dd ^ (uint32)ss) & 3) == 0) {
        while ((uint32)dd & 3) {
            *dd++ = *ss++;
            n--;
        }
        u32a *dw = (u32a *)dd;
        const u32a *sw = (const u32a *)ss;
        for (; n >= 32; n -= 32, dw += 8, sw += 8) {
            uint32 a = sw[0], b = sw[1], c = sw[2], e = sw[3], f = sw[4], g = sw[5], h = sw[6], i = sw[7];
            dw[0] = a, dw[1] = b, dw[2] = c, dw[3] = e, dw[4] = f, dw[5] = g, dw[6] = h, dw[7] = i;
        }
        for (; n >= 4; n -= 4) {
            *dw++ = *sw++;
        }
        dd = (uint8 *)dw;
        ss = (const uint8 *)sw;
    }
    while (n--) {
        *dd++ = *ss++;
    }
    return d;
}
__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memset(void *d, int c, unsigned long n) {
    uint8 *dd = d;
    if (n >= 16) {
        while ((uint32)dd & 3) {
            *dd++ = (uint8)c;
            n--;
        }
        uint32 v = (uint8)c * 0x01010101u;
        u32a *dw = (u32a *)dd;
        for (; n >= 16; n -= 16, dw += 4) {
            dw[0] = v, dw[1] = v, dw[2] = v, dw[3] = v;
        }
        for (; n >= 4; n -= 4) {
            *dw++ = v;
        }
        dd = (uint8 *)dw;
    }
    while (n--) {
        *dd++ = (uint8)c;
    }
    return d;
}
static uint32 strLen(const char *s) {
    uint32 n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

/* ---- little-endian access ---------------------------------------------------------------- */

static inline uint32 rd32le(volatile void *p) {
    uint32 v;
    __asm__ volatile("lwbrx %0,0,%1\n\teieio" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static inline uint16 rd16le(volatile void *p) {
    uint32 v;
    __asm__ volatile("lhbrx %0,0,%1\n\teieio" : "=r"(v) : "r"(p) : "memory");
    return (uint16)v;
}
static inline uint8 rd8(volatile void *p) {
    uint8 v = *(volatile uint8 *)p;
    __asm__ volatile("eieio" ::: "memory");
    return v;
}
static inline void wr32le(volatile void *p, uint32 v) {
    __asm__ volatile("stwbrx %0,0,%1\n\teieio" : : "r"(v), "r"(p) : "memory");
}
static inline void wr16le(volatile void *p, uint16 v) {
    __asm__ volatile("sthbrx %0,0,%1\n\teieio" : : "r"((uint32)v), "r"(p) : "memory");
}
static inline void wr8(volatile void *p, uint8 v) {
    *(volatile uint8 *)p = v;
    __asm__ volatile("eieio" ::: "memory");
}
static inline void put16(volatile void *p, uint16 v) { *(volatile uint16 *)p = __builtin_bswap16(v); }
static inline void put32(volatile void *p, uint32 v) { *(volatile uint32 *)p = __builtin_bswap32(v); }
static inline void put64(volatile void *p, uint64 v) {
    put32(p, (uint32)v);
    put32((volatile uint8 *)p + 4, (uint32)(v >> 32));
}
static inline uint16 get16(const volatile void *p) { return __builtin_bswap16(*(const volatile uint16 *)p); }
static inline uint32 get32(const volatile void *p) { return __builtin_bswap32(*(const volatile uint32 *)p); }
static inline void barrier(void) { __asm__ volatile("sync" ::: "memory"); }

/* ---- virtio and virtio-gpu definitions --------------------------------------------------- */

#define VIRTIO_VENDOR 0x1AF4
#define VIRTIO_GPU_ID 0x1050
enum { CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_ISR = 3, CAP_DEVICE = 4, CAP_SHM = 8, CAP_MAX = 9 };

#define CC_DFSELECT 0x00
#define CC_DF 0x04
#define CC_GFSELECT 0x08
#define CC_GF 0x0C
#define CC_STATUS 0x14
#define CC_QSELECT 0x16
#define CC_QSIZE 0x18
#define CC_QMSIX 0x1A
#define CC_QENABLE 0x1C
#define CC_QNOTIFYOFF 0x1E
#define CC_QDESC 0x20
#define CC_QDRIVER 0x28
#define CC_QDEVICE 0x30
#define CC_QRESET 0x3A
#define ST_ACKNOWLEDGE 1
#define ST_DRIVER 2
#define ST_DRIVER_OK 4
#define ST_FEATURES_OK 8
#define ST_NEEDS_RESET 64
#define ST_FAILED 128
#define F_VIRGL 0             /* bit in the low word */
#define F_EDID 1
#define F_RESOURCE_BLOB 3   /* 1.9: blob resources (QEMU blob=true) */
#define F_VERSION_1 (32 - 32) /* bits in the high word */
#define F_RING_RESET (40 - 32)
#define DESC_F_NEXT 1
#define DESC_F_WRITE 2

#define CMD_GET_DISPLAY_INFO 0x0100
#define CMD_RESOURCE_UNREF 0x0102
#define CMD_SET_SCANOUT 0x0103
#define CMD_RESOURCE_FLUSH 0x0104
#define CMD_GET_EDID 0x010a
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define CMD_RESOURCE_DETACH_BACKING 0x0107
#define CMD_GET_CAPSET_INFO 0x0108
#define CMD_GET_CAPSET 0x0109
#define CMD_CTX_CREATE 0x0200
#define CMD_CTX_DESTROY 0x0201
#define CMD_CTX_ATTACH_RESOURCE 0x0202
#define CMD_CTX_DETACH_RESOURCE 0x0203
#define CMD_RESOURCE_CREATE_3D 0x0204
#define CMD_TRANSFER_TO_HOST_3D 0x0205
#define CMD_TRANSFER_FROM_HOST_3D 0x0206
#define CMD_SUBMIT_3D 0x0207
#define CMD_RESOURCE_CREATE_BLOB 0x010c
#define CMD_RESOURCE_MAP_BLOB 0x0208
#define CMD_RESOURCE_UNMAP_BLOB 0x0209
#define RESP_OK_MAP_INFO 0x1106
#define RESP_OK_NODATA 0x1100
#define RESP_OK_CAPSET_INFO 0x1102
#define RESP_OK_CAPSET 0x1103
#define RESP_OK_DISPLAY_INFO 0x1101
#define RESP_OK_EDID 0x1104
#define RESP_ERR_FIRST 0x1200
#define RESP_ERR_INVALID_RESOURCE_ID 0x1203
#define FLAG_FENCE 1
#define HDR 24

#define QSIZE 256
#define RING_DESC 0x0000
#define RING_AVAIL 0x1000
#define RING_USED 0x2000
#define RING_BYTES 0x3000

#define MAX_CTX 64
#define MAX_RES 16384
#define MAX_SUBMIT_WORDS (4u << 20) /* 1.27: 16 MB of command words per Submit */
#define MAX_WAITERS 32
#define MAX_CAPSETS 4
/* request pool (1.3): reused request/response buffers instead of three locked allocations and
   a DMA mapping per command */
#define POOL_SMALL 4096   /* request bytes, class 1 */
#define POOL_LARGE 65536  /* class 2 (command streams) */
#define POOL_RESP 256     /* response bytes of a pooled request */
#define POOL_KEEP_SMALL 32
#define POOL_KEEP_LARGE 8
/* waiting: spin this long for a quick answer before sleeping on the interrupt */
#define SPIN_US 100
#define LEFTOVER_GAP 256 /* takeover: stop the resource scan after this many unknown ids */
/* 1.20: a command the host has not answered after this long is given up (the caller gets an
   error instead of waiting forever: a host that stopped answering hung every client, the
   display driver too) */
#define CMD_TIMEOUT_MS 10000
/* 1.10: blobs take their ids from the top. Textures whose backing lies in a mapped blob hold
   it on the host (QEMU's DMA map references the memory region), and unmapping a held blob
   stops QEMU's command queue until the region is free: so blobs go last, at takeover too. */
#define BLOB_FIRST (MAX_RES - 64)
/* 1.28: resources whose backing lies in the host-visible memory (vividus.chip's scanout and 8-bit
   index textures on blob board memory) take their ids from this window below the blobs, which the
   takeover always scans in full. Made while a GL program held a few hundred ids, such a resource
   sat above a gap once those were freed; the scan stopped at the gap, the blob's unref then waited
   for the resource's reference forever, and QEMU's renderer stopped for good (review 12-13, B H2) */
#define BACKED_FIRST (BLOB_FIRST - 64)

/* ---- state ------------------------------------------------------------------------------- */

struct Req {
    struct Req *next; /* in flight */
    uint16 head, ndesc;
    uint8 *buf;       /* request, then (in its own block) the response */
    uint32 len;
    uint8 *resp;
    uint32 respLen;
    uint64 fence;
    int wantFence;    /* 1.30: queueDescs numbers its fence once its descriptors are taken */
    struct Task *waiter;
    uint32 sigmask;
    volatile uint32 done;
    uint32 async; /* reaped by anyone; nobody waits for it */
    /* pooled requests: buffers of fixed size, allocated once, physical addresses known */
    struct Req *poolNext;
    uint8 *poolBuf, *poolResp;
    uint32 poolClass, bufPhys, respPhys;
};

struct Res {
    struct MinNode node; /* in its session */
    struct VGPUSession *session;
    uint32 id, ctx;      /* ctx: attached to (0 none) */
    struct VGPUResourceParams p;
    uint8 *backing;
    uint32 size;
    struct DMAEntry *dma;
    uint32 ndma;
    uint64 lastFence;
    uint32 readBack;     /* a transfer from the host is pending: invalidate the cache after it */
    uint32 foreign;      /* 1.5: the backing is the caller's memory (CreateResourceOn) */
    uint32 blob;         /* 1.9: a host blob (CreateBlobBuffer): no backing */
    uint32 mapOffset, mapSize; /* 1.9: where MapBlob put it in the host memory region (mapSize 0: not mapped) */
    uint32 mapInfo;      /* 1.9: the host's caching of the mapping (RESOURCE_MAP_BLOB's answer) */
    uint32 pview;        /* 1.11: attached to the present context with a sampler view (gpuPresent) */
};

struct VGPUSession {
    struct MinNode node;
    struct MinList resources;
    uint64 contexts; /* bit n: context n + 1 */
    struct Task *owner;
    uint32 ownerPid;  /* 1.29: owner's DOS process id (0: a plain task, or the session is shared) */
    int shared;       /* 1.29: SetSessionOwner(NULL): a library's session, never reclaimed */
    int system;       /* 1.29: the display driver's (SetScanout, GetDisplay): never reclaimed */
    int reclaiming;   /* 1.29: reclaimDeadSessions is closing it (mutex) */
    int closing;      /* 1.29: CloseSession is closing it: never reclaimed (mutex) */
    /* presentation: an off-screen bitmap in video memory, friend of the last RastPort's */
    struct BitMap *presentBm;
    uint32 presentW, presentH;
    APTR presentLock; /* the bitmap stays locked to the board while it exists (1.3) */
    uint32 presentAddr, presentBpr;
    /* 1.4: boards whose driver cannot lock a bitmap to the board (some board drivers):
       the host copies into this locked RAM instead, WritePixelArray puts it on the RastPort */
    APTR presentRam;
    uint32 presentPixf;
    /* 1.6: the soft pointer's square, copied out of the screen after a direct present */
    uint8 *ptrBuf;
    uint32 ptrBufSize;
    /* 1.8: the DMA mapping of the rows of a window's off-screen bitmap the frames go to
       (presentOffscreen): kept while they stay the same; never released at session end
       (the window may be gone: a lock count left on pages that may be freed) */
    uint8 *offAddr;
    uint32 offLen, offN, offCap;
    struct DMAEntry *offList;
    struct BitMap *offBm; /* the bitmap and its memory the mapping belongs to */
    APTR offBase;
    /* the asynchronous present still in flight (1.3): its requests, then where to blit it */
    volatile int pending;
    struct Req *pq[5];
    int pn, plast, prc;
    struct Layer *pLayer;
    struct Screen *pScreen;
    int32 pdx, pdy;
    uint32 pw, ph;
    struct Task *finTask; /* waiting in presentFinish */
    uint32 finMask;
    /* 1.12: the asynchronous GPU present's snapshot of the frame (a texture of the client's
       context) and the fence of the last such present */
    uint32 snap;
    uint64 lastPresentFence;
    /* 1.18: the GPU present's damage call (the compositor copies the window into the screen),
       made by the helper once the present is done, so the caller does not wait for the host
       GPU; a newer present before it is made only updates it (see deferDamage) */
    /* 1.28: one call per window (up to four): a GL library may present every program's windows
       through one session, and with one call per session a second window's call replaced the
       first one's, whose frame was then never composed (review 12-13, B M1). dmgPending counts
       the calls waiting; dmgBusy: the helper is making one */
    volatile int dmgPending, dmgBusy;
    struct DmgCall {
        struct Layer *layer;     /* the window's layer (kept after the call: its gap, see last) */
        struct Screen *scr;
        struct BitMap *obm;
        int32 dx, dy;
        uint32 w, h;
        uint64 fence;
        uint64 last;             /* 1.22: when the helper last took this window's call */
        int pending;
    } dmg[4];
    uint32 dmgNext;              /* 1.28: where the helper's next look at dmg[] starts (round robin) */
    uint64 lastOffPresentUs; /* when presentOffscreen began the last time (for deferDamage) */
    uint32 presentAllocPixf;  /* 1.20: the pixel format the present bitmap / RAM copy was made for */
};

struct Capset {
    uint32 id, version, size;
    uint8 *data;
};

struct VGPUBase {
    struct Library lib;
    BPTR seglist;
    APTR mutex;
    struct MinList sessions;
    int ready, broken;
    struct PCIDevice *pci;
    int locked;
    volatile uint8 *common, *notify, *isr, *devcfg;
    uint32 notifyMult;
    /* queue */
    uint8 *ring;
    uint32 ringPhys;
    volatile uint8 *desc, *avail, *used, *qnotify;
    uint16 availIdx, lastUsed, freeHead, numFree;
    /* 1.18: the screen update's transfer waits for its flush's notify (see kick) */
    volatile uint32 notifyPending;
    uint32 noDefer, holdForFlush, heldForFlush, xferScan;
    uint32 noDeferDamage, damagesDeferred, damagesDropped, damagesMerged, damagesSync; /* 1.18 */
    uint64 presentersSince[4]; /* 1.28: when each share.presenters slot was taken (stale ones dropped) */
    uint32 presentersDropped;  /* 1.28: slots of presents that never ended */
    int settingsSkipped;       /* 1.28: readSettings was called from a plain task: read again later */
    int dmaMovedTold;          /* 1.28: presentOffscreen found a bitmap's pages moved (logged once) */
    int backedFullTold;        /* 1.28: the window of ids for host-memory resources was full (logged once) */
    uint32 damageGapUs, damageGapSet; /* 1.22: ENV:Vividus/ComposeHz (damageGap) */
    uint32 cpuFamily; /* 1.19: GCIT_Family, for the time base (usNow) */
    uint32 isrReads, isrSlow; /* -DVGPU_NOTIFY_TIMING */
    uint64 isrTb;
    uint32 ntKind;            /* -DVGPU_NOTIFY_TIMING: the kind of request being notified */
    uint32 kN[6], kSlow[6];
    uint64 kTb[6];
    uint16 nextDesc[QSIZE];
    struct Req *slot[QSIZE];
    struct Req *inFlight;
    /* interrupts */
    struct Interrupt irq;
    struct Interrupt resetCb; /* 1.5: quiets the device at a reboot */
    int resetAdded;
    uint32 irqNum;
    int irqAdded, pollMode, nudge;
    uint32 nudgeUs;
    /* 1.23: waits that ended without sleeping but took long (the vCPU stalled meanwhile, see
       waitUntil): their time since the waiting task last slept, and the yields it made */
    uint32 yieldAfterUs, yieldUs;
    struct Task *unsleptTask[4];
    uint64 unsleptUs[4];
    uint32 yields;
    int holdNotify; /* commandBatch: one notify for the whole batch */
    volatile uint32 irqCount;
    /* fences and waiters */
    uint64 nextFence;
    volatile uint64 doneFence;
    struct Task *waitTask[MAX_WAITERS];
    uint32 waitMask[MAX_WAITERS];
    /* ids */
    uint64 ctxUsed;
    struct Res **res; /* MAX_RES entries, allocated apart: the base must stay under 64 KB */
    uint32 numRes;
    /* host */
    struct Capset caps[MAX_CAPSETS];
    uint32 numCaps;
    uint32 started, commands, hostErrors, lastHostError, leftovers, debug;
    /* request pool, per class (index 1 small, 2 large) */
    struct Req *poolFree[3];
    uint32 poolCount[3];
    /* the present helper (1.3): blits asynchronous presents once the host has copied them */
    struct Task *helper;
    uint32 helperNew, helperDone; /* its signals: a present was queued / one was answered */
    volatile int helperStop;
    struct Task *helperAckTask;
    uint32 helperAckMask;
    uint32 asyncPresents, asyncDropped;
    /* timing of asynchronous presents (debug >= 2: a summary every 100) */
    uint64 tQueued, sumFinishWait, sumAnswer, sumBlit, sumQueue;
    uint32 nTimed;
    int syncPresent; /* ENV:Vividus/SyncPresent=1: the asynchronous present waits like 1.2 */
    int edid;        /* 1.5: VIRTIO_GPU_F_EDID negotiated */
    /* 1.6: the resource on scanout 0 (vividus.chip's screen, backed by the screen bitmap):
       presents to windows on that screen go straight into the screen (presentDirect) */
    struct Res *scanRes;
    struct VGPUDisplayShare share;
    int noDirect; /* ENV:Vividus/Direct=0: always the 1.5 present */
    int noGpuDirect; /* 1.24: direct presents written by the host GPU only with ENV:Vividus/GpuDirect=1 */
    uint32 gpuDirect; /* 1.24: direct presents written by the host GPU */
    int directMode; /* ENV:Vividus/DirectMode (tests): 1 no scanout update */
    /* ENV:Vividus/CacheOps=1 (tests; 1.7): cache operations on resource data again. The device is
       always emulated by the hypervisor on the same CPU and reads and writes guest memory
       through the CPU's own caches (QEMU's emulation has no cache model; KVM shares the
       physical caches): they are not needed, and under emulation they cost about 1 ms per
       MB (8 ms for each full 1920x1080x32 screen update, 4 ms per GL frame read back).
       1.17: also those on pooled requests (three per command; each is a system call). */
    int cacheOps;
    /* 1.17: usNow() from the CPU's time base (see there) */
    int tbState;               /* 0 not set up, 1 set up (checked after a second), 2 checked, -1 GetUpTime */
    uint64 tbSpeed, tb0, up0;  /* time base Hz; the time base and GetUpTime (us) at the set-up */
    int noOffscreen; /* ENV:Vividus/Offscreen=0 (tests; 1.8): no presents into off-screen bitmaps */
    int noReadback;  /* ENV:Vividus/Readback=0 (measurements; 1.11): off-screen presents skip the transfer */
    /* 1.11: GL frames written by the host GPU into bitmaps in blob board memory (gpuPresent) */
    int noGpuPresent;   /* ENV:Vividus/GpuPresent=0 (1.12: on by default) */
    int syncGpuPresent; /* ENV:Vividus/GpuPresent=2: wait for each GPU present */
    uint32 pctx;        /* the library's own context for it (0: none yet; in no session) */
    uint32 pReady;      /* its shaders and sampler state exist */
    uint32 pBlob;       /* the blob bound as its shader buffer */
    int pVerified, pVerifying; /* 1.29: the GPU present checked on this blob's first frame (gpuPresentVerify) */
    int gpuPresentWrong;       /* 1.29: its check failed: off for this boot */
    int reclaiming;            /* 1.29: reclaimDeadSessions runs (one task at a time) */
    uint32 pVerifyTries;       /* 1.29: checks that could not run (no test texture) */
    uint32 gpuPresents;
    /* 1.9 (experimental): the device's host-visible memory (QEMU hostmem=, virtio shared memory
       region 1), where MapBlob maps blob resources; blob: RESOURCE_BLOB negotiated */
    uint8 *hostmem;
    uint32 hostmemSize, blob, nextBlobId;
    uint32 mapsUsed;
    struct { uint32 off, size; } maps[64]; /* mapped ranges, sorted by offset */
    uint32 offPresents;
    uint32 directPresents, directFallbacks;
    /* 1.16: for GetFeatures */
    uint32 pollWhy;            /* why pollMode: VGPU_WHY_SETTING or _NOINTSERVER */
    uint32 offeredLo, offeredHi; /* the device's feature bits */
    uint32 ringReset;          /* RING_RESET negotiated */
    uint32 gpuPresentFailed;   /* the GPU present's set-up failed (until one works) */
    uint32 offTransfers, showBoard, showRam, formatRefused;
    /* 1.20 */
    int starting;              /* startDevice runs (it waits for the host with the mutex released) */
    int ringMapped;            /* StartDMA was done on the ring */
    int helperStopping;        /* helperStopNow waits for the old helper to leave */
    int helperStarting;        /* 1.28: helperStart waits for a new helper's start without the mutex */
    int pSetup;                /* gpuPresentReady sets the present context up (mutex released meanwhile) */
    uint32 timeouts;           /* commands the host did not answer in time */
    struct TimerSlot { struct MsgPort *port; struct TimeRequest *tr; int used; } timers[8]; /* waitUntil's */
    /* 1.26: the settings process (settingsKick): ENV:Vividus/GpuClut for the display driver */
    struct Library *setDOSBase;
    struct DOSIFace *setDOS;   /* its own dos.library interface (IDOS stays lateLibs') */
    struct Task *volatile setProc;
    volatile uint32 setSig;    /* its signal: read the variable again */
    int setTried;              /* started once (or the start failed: not again) */
    struct Hook setHook;       /* NotifyVar's: called in the process that changed the variable */
};

static struct VGPUBase *base;

/* the device's queue notify (notifyDev, with the time base); -DVGPU_NOTIFY_TIMING times it by
   call site (test builds) */
enum { NT_QUEUE, NT_FULL, NT_NUDGE, NT_BATCH, NT_DEFER, NT_SITES };
static uint64 readTB(void);
#ifdef VGPU_NOTIFY_TIMING
static void notifyDev(int site);
#define NOTIFY(site) notifyDev(site)
#else
static void notifyDev(void);
#define NOTIFY(site) notifyDev()
#endif

#define LOG(level, ...)                                                                                              \
    do {                                                                                                             \
        if ((int32)base->debug >= (level)) {                                                                              \
            IExec->DebugPrintF("[vividus.library] " __VA_ARGS__);                                                          \
        }                                                                                                            \
    } while (0)

/* ---- memory ------------------------------------------------------------------------------ */

static void *allocDma(uint32 size, int contiguous) {
    return IExec->AllocVecTags(size, AVT_Type, MEMF_SHARED, AVT_Lock, TRUE, AVT_Contiguous, contiguous,
                               AVT_Alignment, 64, AVT_ClearWithValue, 0, TAG_DONE);
}

/* ---- the used ring (interrupt or task with interrupts off) ------------------------------- */

static void processUsed(void) {
    if (base->used == NULL) {
        return;
    }
    for (uint16 idx = get16(base->used + 2); base->lastUsed != idx; idx = get16(base->used + 2)) {
        /* 1.29: the entries are read only after the index (virtio asks for a read barrier here;
           on an ARM64 host the device's writes could otherwise be seen out of order; review
           12-13, C L5) */
        __asm__ volatile("sync" ::: "memory");
        while (base->lastUsed != idx) {
            uint32 id = get32(base->used + 4 + 8 * (base->lastUsed % QSIZE));
            base->lastUsed++;
            struct Req *r = id < QSIZE ? base->slot[id] : NULL;
            if (r == NULL) {
                continue;
            }
            base->slot[id] = NULL;
            if (r->fence > base->doneFence) {
                base->doneFence = r->fence; /* QEMU retires fences in order */
            }
            r->done = 1;
            if (r->waiter) {
                IExec->Signal(r->waiter, r->sigmask);
            }
        }
    }
    for (int i = 0; i < MAX_WAITERS; i++) {
        if (base->waitTask[i]) {
            IExec->Signal(base->waitTask[i], base->waitMask[i]);
        }
    }
}

static uint32 irqHandler(APTR ctx, struct ExecBase *sysBase, APTR data) {
    if (base->isr == NULL) {
        return 0;
    }
#ifdef VGPU_NOTIFY_TIMING
    uint64 t0 = base->tbSpeed ? readTB() : 0;
#endif
    uint8 isr = rd8(base->isr); /* reading clears it */
#ifdef VGPU_NOTIFY_TIMING
    if (base->tbSpeed) {
        uint64 dt = readTB() - t0;
        base->isrReads++;
        base->isrTb += dt;
        base->isrSlow += dt > base->tbSpeed / 20000; /* over 50 us */
    }
#endif
    if (isr & 3) {
        base->irqCount++;
        processUsed();
    }
    return 0; /* the line may be shared: let the other servers run too */
}

/* The device's used index moved past what processUsed has taken (read without Disable: a
   stale answer only means one more look) */
static int usedChanged(void) {
    return base->used != NULL && base->lastUsed != get16(base->used + 2);
}

/* 1.17: only when the device has answered something new. Otherwise processUsed finds nothing,
   and Disable and Enable are two system calls, slow under emulation (reap() polls before
   every request and after every wait). A stale "nothing new" only means the interrupt, or the
   next look, takes the answer. */
static void poll(void) {
    if (!usedChanged()) {
        return;
    }
    IExec->Disable();
    processUsed();
    IExec->Enable();
}

/* Libraries that are not there yet when the library starts at boot from the Kickstart (1.5:
   the display driver opens it during graphics.library's own start-up, before DOS): each is
   opened on first use, and only once it is in the system's list, so nothing tries to load
   from disk before DOS runs. */
static struct Library *openIfThere(CONST_STRPTR name, uint32 version) {
    struct ExecBase *eb = (struct ExecBase *)IExec->Data.LibBase;
    IExec->Forbid();
    struct Node *n = IExec->FindName(&eb->LibList, name);
    IExec->Permit();
    return n ? IExec->OpenLibrary(name, version) : NULL;
}

static void readSettings(void);

static void lateLibs(void) {
    if (IMMU == NULL) { /* 1.28: exec's own interface, there from the start */
        IMMU = (struct MMUIFace *)IExec->GetInterface((struct Library *)IExec->Data.LibBase, "mmu", 1, NULL);
    }
    if (ITimer == NULL) {
        /* timer.device is resident and never expunged: its interface for GetUpTime, without
           an I/O request */
        IExec->Forbid();
        struct Library *tb = (struct Library *)IExec->FindName(
            &((struct ExecBase *)IExec->Data.LibBase)->DeviceList, "timer.device");
        ITimer = tb ? (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL) : NULL;
        if (ITimer && ITimer->GetUpTime == NULL) {
            /* at boot timer.device can be in the list before its interface is filled in
               (a warm reboot showed it: a call through the NULL vector); try again later */
            IExec->DropInterface((struct Interface *)ITimer);
            ITimer = NULL;
        }
        IExec->Permit();
    }
    if (IDOS == NULL && (DOSBase = openIfThere("dos.library", 53)) != NULL) {
        IDOS = (struct DOSIFace *)IExec->GetInterface(DOSBase, "main", 1, NULL);
        /* the device started before DOS: settings now (1.28: from a task, readSettings leaves
           them for the next OpenSession of a process) */
        if (IDOS && base->ready) {
            readSettings();
        }
    }
    if (IGraphics == NULL && (GfxBase = openIfThere("graphics.library", 54)) != NULL) {
        IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL);
    }
    if (IIntuition == NULL && (IntuitionBase = openIfThere("intuition.library", 50)) != NULL) {
        IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL);
    }
    if (ILayers == NULL && (LayersBase = openIfThere("layers.library", 50)) != NULL) {
        ILayers = (struct LayersIFace *)IExec->GetInterface(LayersBase, "main", 1, NULL);
    }
    if (IUtility == NULL && (UtilityBase = openIfThere("utility.library", 50)) != NULL) {
        IUtility = (struct UtilityIFace *)IExec->GetInterface(UtilityBase, "main", 1, NULL);
    }
}

static uint64 upTime(void) {
    struct TimeVal tv;
    ITimer->GetUpTime(&tv);
    return (uint64)tv.Seconds * 1000000 + tv.Microseconds;
}

/* The CPU's time base (user mode may read it); the upper word twice, for a carry between */
static uint64 readTB(void) {
    uint32 hi, lo, hi2;
    do {
        __asm__ volatile("mftbu %0" : "=r"(hi));
        __asm__ volatile("mftb %0" : "=r"(lo));
        __asm__ volatile("mftbu %0" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64)hi << 32) | lo;
}

static uint64 tbToUs(uint64 tb) {
    return tb / base->tbSpeed * 1000000 + tb % base->tbSpeed * 1000000 / base->tbSpeed;
}

/* Tells the device that the control queue has new requests. Under TCG the write takes QEMU's
   big lock, which its main thread holds while it runs the commands before (virgl, the display):
   the whole guest CPU waits here then. -DVGPU_NOTIFY_TIMING (test builds) times it. */
#ifdef VGPU_NOTIFY_TIMING
static uint32 ntCount, ntN[NT_SITES], ntSlow[NT_SITES];
static uint64 ntTb[NT_SITES];
static void notifyDev(int site) {
    uint64 t0 = base->tbSpeed ? readTB() : 0;
    base->notifyPending = 0; /* a notify covers every request in the ring */
    wr16le(base->qnotify, 0);
    if (base->tbSpeed) {
        uint64 dt = readTB() - t0;
        ntN[site]++;
        ntTb[site] += dt;
        ntSlow[site] += tbToUs(dt) > 50;
        if (site == NT_QUEUE || site == NT_BATCH) {
            uint32 k = base->ntKind < 6 ? base->ntKind : 5;
            base->kN[k]++;
            base->kTb[k] += dt;
            base->kSlow[k] += tbToUs(dt) > 50;
        }
        static uint32 nextPrint = 500;
        if (++ntCount >= nextPrint && site != NT_DEFER) { /* NT_DEFER: maybe in the interrupt */
            nextPrint = ntCount + 500;
            IExec->DebugPrintF("[vividus.library] notify kinds (count us slow): flush %lu %lu %lu scanxfer %lu %lu %lu "
                               "xfer %lu %lu %lu glsubmit %lu %lu %lu present %lu %lu %lu other %lu %lu %lu dmg %lu %lu %lu tb %lu\n",
                               base->kN[0], (uint32)tbToUs(base->kTb[0]), base->kSlow[0], base->kN[1],
                               (uint32)tbToUs(base->kTb[1]), base->kSlow[1], base->kN[2], (uint32)tbToUs(base->kTb[2]),
                               base->kSlow[2], base->kN[3], (uint32)tbToUs(base->kTb[3]), base->kSlow[3], base->kN[4],
                               (uint32)tbToUs(base->kTb[4]), base->kSlow[4], base->kN[5], (uint32)tbToUs(base->kTb[5]),
                               base->kSlow[5], base->damagesDeferred, base->damagesDropped, base->damagesMerged,
                               (uint32)(readTB() / (base->tbSpeed / 1000)));
            IExec->DebugPrintF("[vividus.library] notify sites (count us slow): queue %lu %lu %lu full %lu %lu %lu "
                               "nudge %lu %lu %lu batch %lu %lu %lu defer %lu %lu %lu held %lu forflush %lu isr %lu %lu %lu irqs %lu "
                               "tb %lu\n",
                               ntN[0], (uint32)tbToUs(ntTb[0]), ntSlow[0], ntN[1], (uint32)tbToUs(ntTb[1]), ntSlow[1],
                               ntN[2], (uint32)tbToUs(ntTb[2]), ntSlow[2], ntN[3], (uint32)tbToUs(ntTb[3]), ntSlow[3],
                               ntN[4], (uint32)tbToUs(ntTb[4]), ntSlow[4], 0UL, base->heldForFlush,
                               base->isrReads, (uint32)tbToUs(base->isrTb), base->isrSlow, base->irqCount,
                               (uint32)(readTB() / (base->tbSpeed / 1000)));
        }
    }
}
#else
static void notifyDev(void) {
    base->notifyPending = 0; /* a notify covers every request in the ring */
    wr16le(base->qnotify, 0);
}
#endif

/* 1.18: under TCG every guest access to a device register takes QEMU's big lock, which QEMU's
   main thread holds while it runs the device's commands: a notify meanwhile stops the whole
   guest CPU until they are done. The board's screen update is a transfer into the scanout
   (about 1 ms of the main thread for a 960x624 window) and then a flush: the flush's notify
   waited for the transfer, 1.5-1.7 ms each, 7% of the guest's time with a 3D game. So the
   transfer's notify is held (notifyPending) and the flush's notify sends both; if no flush
   follows, the next request or a wait sends it. ENV:Vividus/DeferNotify=0 turns it off.
   Mutex held. */
static void kick(int site) {
    if (base->holdForFlush) {
        base->notifyPending = 1;
        base->heldForFlush++;
        return;
    }
    NOTIFY(site);
}

/* Microseconds since boot (timer.device's GetUpTime clock).
   1.17: from the CPU's time base instead of a GetUpTime call each time: GetUpTime is a system
   call, slow under emulation, and every wait reads the clock in each round of its spin. Set up
   once against GetUpTime (the same clock, so the values do not jump) and checked against it
   once a second later; an unknown speed or a time base more than 1% off keeps GetUpTime.
   1.19: only on CPU families with the classic mftb/mftbu instructions (603/604, 750, 74xx, e300,
   PA6T: QEMU's AmigaOne and Pegasos II). Book E cores (the Sam460ex's 460EX, e500, e5500) read
   the time base differently; there GetUpTime is kept, as before 1.17. */
static uint64 usNow(void) {
    if (ITimer == NULL) {
        lateLibs();
    }
    if (ITimer == NULL) {
        /* boot, before timer.device: a stand-in clock that only moves forward */
        static uint64 fake;
        return fake += 50;
    }
    if (base->tbState > 0) {
        uint64 us = base->up0 + tbToUs(readTB() - base->tb0);
        if (base->tbState == 1 && us - base->up0 >= 1000000) {
            uint64 up = upTime(), a = us - base->up0, b = up - base->up0;
            if ((a > b ? a - b : b - a) > b / 100) {
                base->tbState = -1;
                LOG(1, "time base (%lu Hz) does not match GetUpTime: %lu against %lu us; GetUpTime kept\n",
                    (uint32)base->tbSpeed, (uint32)a, (uint32)b);
                return up;
            }
            base->tbState = 2;
            LOG(2, "time base %lu Hz: %lu us against GetUpTime's %lu\n", (uint32)base->tbSpeed, (uint32)a, (uint32)b);
        }
        return us;
    }
    if (base->tbState == 0) {
        uint64 speed = 0;
        IExec->Forbid();
        if (base->tbState == 0) {
            uint32 family = CPUFAMILY_UNKNOWN;
            IExec->GetCPUInfoTags(GCIT_TimeBaseSpeed, &speed, GCIT_Family, &family, TAG_DONE);
            int classic = family == CPUFAMILY_60X || family == CPUFAMILY_7X0 || family == CPUFAMILY_74XX ||
                          family == CPUFAMILY_E300 || family == CPUFAMILY_PA6T;
            base->cpuFamily = family;
            if (classic && speed >= 1000000 && speed <= 10000000000ULL) {
                base->tbSpeed = speed;
                base->up0 = upTime();
                base->tb0 = readTB();
                base->tbState = 1;
            } else {
                base->tbState = -1;
                LOG(1, "CPU family %lu, time base %lu Hz: the clock stays GetUpTime\n", family, (uint32)speed);
            }
        }
        IExec->Permit();
        if (base->tbState > 0) {
            return usNow();
        }
    }
    return upTime();
}

/* About one tick (20 ms): Delay() once DOS runs; before that (boot) a busy wait. */
static void sleepTick(void) {
    if (IDOS) {
        IDOS->Delay(1);
        return;
    }
    if (ITimer) {
        const uint64 end = usNow() + 20000;
        while (usNow() < end) {
        }
        return;
    }
    for (volatile uint32 i = 0; i < 2000000; i++) {
    }
}

/* 1.20: the timer requests of waitUntil, opened once and reused (each wait allocated a port and
   a request and opened and closed timer.device: slow calls under emulation, on every fence and
   present wait). A slot's port signals the task that holds the slot, with a signal of its own. */
static struct TimerSlot *timerGet(void) {
    int n = sizeof(base->timers) / sizeof(base->timers[0]);
    IExec->Forbid();
    for (int i = 0; i < n; i++) {
        struct TimerSlot *t = &base->timers[i];
        if (t->tr && !t->used) {
            t->used = 1;
            IExec->Permit();
            return t;
        }
    }
    int freeSlot = -1;
    for (int i = 0; i < n && freeSlot < 0; i++) {
        if (base->timers[i].tr == NULL && !base->timers[i].used) {
            freeSlot = i;
            base->timers[i].used = 1; /* reserved while it is opened */
        }
    }
    IExec->Permit();
    if (freeSlot < 0) {
        return NULL; /* all in use: the caller opens one for itself */
    }
    struct TimerSlot *t = &base->timers[freeSlot];
    t->port = IExec->AllocSysObjectTags(ASOT_PORT, ASOPORT_AllocSig, FALSE, ASOPORT_Action, PA_IGNORE, TAG_DONE);
    t->tr = t->port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                ASOIOR_ReplyPort, t->port, TAG_DONE)
                    : NULL;
    if (t->tr == NULL || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)t->tr, 0) != 0) {
        if (t->tr) {
            IExec->FreeSysObject(ASOT_IOREQUEST, t->tr);
        }
        if (t->port) {
            IExec->FreeSysObject(ASOT_PORT, t->port);
        }
        t->tr = NULL;
        t->port = NULL;
        IExec->Forbid();
        t->used = 0;
        IExec->Permit();
        return NULL;
    }
    return t;
}

static void timerPut(struct TimerSlot *t) {
    IExec->Forbid();
    t->used = 0;
    IExec->Permit();
}

static void timersFree(void) {
    for (uint32 i = 0; i < sizeof(base->timers) / sizeof(base->timers[0]); i++) {
        struct TimerSlot *t = &base->timers[i];
        if (t->tr) {
            IExec->CloseDevice((struct IORequest *)t->tr);
            IExec->FreeSysObject(ASOT_IOREQUEST, t->tr);
            IExec->FreeSysObject(ASOT_PORT, t->port);
        }
        t->tr = NULL;
        t->port = NULL;
        t->used = 0;
    }
}

/* The fence the device has finished (written by the interrupt: a 64-bit value is two loads on
   this CPU, so read until two reads agree) */
static uint64 doneNow(void) {
    uint64 a, b;
    do {
        a = base->doneFence;
        b = base->doneFence;
    } while (a != b);
    return a;
}

/* Waits (task context, mutex NOT held) until cond() is true, or timeoutMs has passed (< 0: no
   limit). First polls a few times (the host often answers within microseconds), then sleeps on
   sig (the interrupt) and a timer.device request.
   Nudge: QEMU before 11.0 signals fences only when it polls virglrenderer, which it does after
   every queue notify and otherwise every 10 ms. While waiting, a notify every millisecond makes
   it poll (cuts a fence wait from ~22 ms to about a millisecond). QEMU 11 signals fences at
   once and just ignores the empty notify. ENV:Vividus/Nudge = 0 turns it off.
   1.20: the first nudge only after one timer step without an answer: under TCG each notify
   takes QEMU's big lock, and with QEMU 11 nearly every wait ends within that step. */
/* 1.23: sleeps once for base->yieldUs (timer.device), so that lower priorities run */
static void yieldOnce(void) {
    struct TimerSlot *ts = timerGet();
    if (ts == NULL) {
        return;
    }
    BYTE bit = IExec->AllocSignal(-1);
    if (bit < 0) {
        timerPut(ts);
        return;
    }
    struct TimeRequest *tr = ts->tr;
    struct MsgPort *port = ts->port;
    port->mp_SigTask = IExec->FindTask(NULL);
    port->mp_SigBit = bit;
    port->mp_Flags = PA_SIGNAL;
    tr->Request.io_Command = TR_ADDREQUEST;
    tr->Time.Seconds = base->yieldUs / 1000000;
    tr->Time.Microseconds = base->yieldUs % 1000000;
    IExec->DoIO((struct IORequest *)tr);
    port->mp_Flags = PA_IGNORE;
    port->mp_SigTask = NULL;
    IExec->SetSignal(0, 1UL << bit);
    IExec->FreeSignal(bit);
    timerPut(ts);
}

/* 1.23: a wait that got its answer without sleeping. A wait that nevertheless took longer than
   the spin means the vCPU was stalled in it: under TCG, stock QEMU takes its big lock for every
   exception entry and return of the guest CPU (AmigaOS's system calls are exceptions) and for
   the queue notify, and while QEMU's main thread holds that lock (rendering, a fullscreen GL
   program's scanout: ~90% of its time) each such step waits for it. The host has answered by
   the time the CPU runs again, so a GL program that presents back to back never sleeps, and
   no task below its priority got any CPU (fullscreen Seascape: Echo at priority -1 or -2 no
   answer in 60 s, a screen-mode change by IPrefs hung). Such stalled time, counted since the
   task last slept here, makes it sleep once briefly when it reaches base->yieldAfterUs and
   another task is ready to run. Waits that sleep (normal: the host takes longer than the
   spin) start the count again. */
/* the task's slot in the table (a few waiting tasks at once: a GL program, the display
   driver's tasks); an unknown task takes the slot with the least time. No lock: a race only
   puts two tasks' times together or starts one again. */
static uint32 unsleptSlot(struct Task *me) {
    uint32 k = 0;
    for (uint32 i = 0; i < 4; i++) {
        if (base->unsleptTask[i] == me) {
            return i;
        }
        if (base->unsleptUs[i] < base->unsleptUs[k]) {
            k = i;
        }
    }
    base->unsleptTask[k] = me;
    base->unsleptUs[k] = 0;
    return k;
}

static void noteUnslept(uint64 t0) {
    if (base->yieldAfterUs == 0) {
        return;
    }
    uint64 d = usNow() - t0;
    if (d <= SPIN_US) {
        return;
    }
    uint32 k = unsleptSlot(IExec->FindTask(NULL));
    base->unsleptUs[k] += d;
    if (base->unsleptUs[k] >= base->yieldAfterUs) {
        base->unsleptUs[k] = 0;
        /* only when another task than idle.task (-128, always ready) is ready to run: the
           list is sorted by priority (read without Forbid: a stale answer only skips or makes
           one short sleep). A fullscreen program alone loses nothing. */
        struct Node *top = ((struct ExecBase *)IExec->Data.LibBase)->TaskReady.lh_Head;
        if (top->ln_Succ == NULL || top->ln_Pri <= -128) {
            return;
        }
        if (base->yields++ == 0) {
            LOG(1, "waits answered only after stalls: a short sleep after each %lu us of them\n", base->yieldAfterUs);
        }
        yieldOnce();
    }
}

static int waitUntil(int (*cond)(void *), void *arg, uint32 sigmask, int32 timeoutMs) {
    const uint64 t0 = usNow();
    /* spin briefly (the host often answers within microseconds); under emulation each round is
       slow, so the limit is time, not rounds (1.2 spun 50 rounds: up to 14 ms of busy CPU) */
    const uint64 spinEnd = usNow() + SPIN_US;
    for (int spin = 0; spin < 20000; spin++) {
        if (cond(arg)) {
            if (timeoutMs != 0) {
                noteUnslept(t0);
            }
            return 1;
        }
        /* 1.13: poll() only when the device has answered something new: Disable and Enable
           are system calls, slow under emulation, and the interrupt does the work anyway.
           Rounds are cheap now, so the spin is limited by time (up to 1.12 the 50 rounds,
           each with a poll, took about SPIN_US; 50 cheap ones end within microseconds and
           every short wait went to the timer) */
        if (spin == 0 || usedChanged()) {
            poll();
        }
        if (cond(arg)) {
            if (timeoutMs != 0) {
                noteUnslept(t0);
            }
            return 1;
        }
        if (timeoutMs == 0) {
            return 0;
        }
        if (usNow() >= spinEnd) {
            break;
        }
    }
    struct TimerSlot *ts = timerGet(), own = {NULL, NULL, 0};
    BYTE tbit = IExec->AllocSignal(-1);
    if (ts == NULL && tbit >= 0) {
        /* every pooled request in use: one for this wait */
        own.port = IExec->AllocSysObjectTags(ASOT_PORT, ASOPORT_AllocSig, FALSE, ASOPORT_Action, PA_IGNORE, TAG_DONE);
        own.tr = own.port ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                      ASOIOR_ReplyPort, own.port, TAG_DONE)
                          : NULL;
        if (own.tr && IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)own.tr, 0) == 0) {
            ts = &own;
        } else {
            if (own.tr) {
                IExec->FreeSysObject(ASOT_IOREQUEST, own.tr);
            }
            if (own.port) {
                IExec->FreeSysObject(ASOT_PORT, own.port);
            }
        }
    }
    if (ts == NULL || tbit < 0) {
        if (ts && ts != &own) {
            timerPut(ts);
        }
        if (tbit >= 0) {
            IExec->FreeSignal(tbit);
        }
        /* no timer: tick-sized steps */
        for (int32 ticks = timeoutMs < 0 ? -1 : (timeoutMs + 19) / 20;; ) {
            if (cond(arg)) {
                return 1;
            }
            poll();
            if (cond(arg)) {
                return 1;
            }
            if (ticks == 0) {
                return 0;
            }
            sleepTick();
            if (ticks > 0) {
                ticks--;
            }
        }
    }
    struct TimeRequest *tr = ts->tr;
    struct MsgPort *port = ts->port;
    port->mp_SigTask = IExec->FindTask(NULL);
    port->mp_SigBit = tbit;
    port->mp_Flags = PA_SIGNAL;
    const int irqs = !base->pollMode && base->irqCount != 0 && sigmask != 0;
    const uint32 step = base->nudge ? base->nudgeUs : !irqs ? 1000 : 20000; /* with interrupts: only a safety net */
    const uint64 end = timeoutMs < 0 ? 0 : usNow() + (uint64)timeoutMs * 1000;
    const uint32 tsig = 1UL << tbit;
    int ok = 0;
    for (int round = 0;; round++) {
        if (cond(arg)) {
            ok = 1;
            break;
        }
        poll();
        if (cond(arg)) {
            ok = 1;
            break;
        }
        if (end && usNow() >= end) {
            break;
        }
        if (base->notifyPending) {
            NOTIFY(NT_DEFER); /* 1.18: a held notify without its flush (see kick) */
        } else if (base->nudge && base->qnotify && round > 0) {
            NOTIFY(NT_NUDGE);
        }
        /* 1.30: never past the deadline (a 2 ms wait slept a whole 20 ms step) */
        uint32 st = step;
        if (end) {
            uint64 now = usNow();
            st = end > now && end - now < st ? (uint32)(end - now) : st;
        }
        tr->Request.io_Command = TR_ADDREQUEST;
        tr->Time.Seconds = st / 1000000;
        tr->Time.Microseconds = st % 1000000;
        IExec->SendIO((struct IORequest *)tr);
        IExec->Wait((irqs ? sigmask : 0) | tsig);
        if (!IExec->CheckIO((struct IORequest *)tr)) {
            IExec->AbortIO((struct IORequest *)tr);
        }
        IExec->WaitIO((struct IORequest *)tr);
    }
    for (uint32 i = 0; i < 4; i++) {
        if (base->unsleptTask[i] == port->mp_SigTask) {
            base->unsleptUs[i] = 0; /* 1.23: it slept */
        }
    }
    port->mp_Flags = PA_IGNORE;
    port->mp_SigTask = NULL;
    IExec->SetSignal(0, tsig);
    IExec->FreeSignal(tbit);
    if (ts == &own) {
        IExec->CloseDevice((struct IORequest *)own.tr);
        IExec->FreeSysObject(ASOT_IOREQUEST, own.tr);
        IExec->FreeSysObject(ASOT_PORT, own.port);
    } else {
        timerPut(ts);
    }
    return ok;
}

/* ---- requests ---------------------------------------------------------------------------- */

static int poolPut(struct Req *r) {
    if (r->poolClass == 0) {
        return 0;
    }
    uint32 c = r->poolClass, keep = c == 1 ? POOL_KEEP_SMALL : POOL_KEEP_LARGE;
    if (base->poolCount[c] >= keep) {
        IExec->FreeVec(r->poolBuf);
        IExec->FreeVec(r->poolResp);
        IExec->FreeVec(r);
        return 1;
    }
    r->poolNext = base->poolFree[c];
    base->poolFree[c] = r;
    base->poolCount[c]++;
    return 1;
}

static void freeReq(struct Req *r) {
    if (poolPut(r)) {
        return;
    }
    if (r->buf) {
        IExec->EndDMA(r->buf, r->len, DMAF_ReadFromRAM);
        IExec->FreeVec(r->buf);
    }
    if (r->resp) {
        IExec->EndDMA(r->resp, r->respLen, 0);
        IExec->FreeVec(r->resp);
    }
    IExec->FreeVec(r);
}

/* Frees a request that was never queued. */
static void discardReq(struct Req *r) {
    if (poolPut(r)) {
        return;
    }
    IExec->FreeVec(r->buf);
    IExec->FreeVec(r->resp);
    IExec->FreeVec(r);
}

/* Returns the descriptors of finished requests and frees finished async ones. Mutex held. */
static void reap(void) {
    poll();
    struct Req **pp = &base->inFlight;
    while (*pp) {
        struct Req *r = *pp;
        if (!r->done) {
            pp = &r->next;
            continue;
        }
        *pp = r->next;
        uint16 d = r->head;
        for (int i = 0; i < r->ndesc; i++) {
            uint16 nx = base->nextDesc[d];
            base->nextDesc[d] = base->freeHead;
            base->freeHead = d;
            base->numFree++;
            d = nx;
        }
        r->ndesc = 0;
        if (r->async) {
            uint32 type = get32(r->resp);
            if (type >= RESP_ERR_FIRST) {
                base->hostErrors++;
                base->lastHostError = type;
                LOG(1, "fenced command failed: 0x%04lx\n", type);
            }
            freeReq(r);
        }
    }
}

/* A request of len bytes and a response of respLen bytes. */
/* Physical address of a locked, contiguous block (it never moves). */
static uint32 physOf(void *p, uint32 len, uint32 flags) {
    struct DMAEntry e[1];
    if (IExec->StartDMA(p, len, flags) != 1) {
        return 0;
    }
    IExec->GetDMAList(p, len, flags, e);
    IExec->EndDMA(p, len, flags);
    return (uint32)e[0].PhysicalAddress;
}

/* A pooled request of class c (mutex held). */
static struct Req *poolGet(uint32 c) {
    struct Req *r = base->poolFree[c];
    if (r) {
        base->poolFree[c] = r->poolNext;
        base->poolCount[c]--;
    } else {
        uint32 cap = c == 1 ? POOL_SMALL : POOL_LARGE;
        r = IExec->AllocVecTags(sizeof(struct Req), AVT_ClearWithValue, 0, TAG_DONE);
        uint8 *b = allocDma(cap, TRUE), *rs = allocDma(POOL_RESP, TRUE);
        uint32 pb = b ? physOf(b, cap, DMAF_ReadFromRAM) : 0, pr = rs ? physOf(rs, POOL_RESP, 0) : 0;
        if (r == NULL || pb == 0 || pr == 0) {
            IExec->FreeVec(b);
            IExec->FreeVec(rs);
            IExec->FreeVec(r);
            return NULL;
        }
        r->poolBuf = b;
        r->poolResp = rs;
        r->poolClass = c;
        r->bufPhys = pb;
        r->respPhys = pr;
    }
    uint8 *b = r->poolBuf, *rs = r->poolResp;
    uint32 cl = r->poolClass, pb = r->bufPhys, pr = r->respPhys;
    memset(r, 0, sizeof(*r));
    r->poolBuf = r->buf = b;
    r->poolResp = r->resp = rs;
    r->poolClass = cl;
    r->bufPhys = pb;
    r->respPhys = pr;
    return r;
}

static void poolFreeAll(void) {
    for (int c = 1; c <= 2; c++) {
        struct Req *r;
        while ((r = base->poolFree[c]) != NULL) {
            base->poolFree[c] = r->poolNext;
            IExec->FreeVec(r->poolBuf);
            IExec->FreeVec(r->poolResp);
            IExec->FreeVec(r);
        }
        base->poolCount[c] = 0;
    }
}

static struct Req *newReq(uint32 len, uint32 respLen) {
    if (respLen <= POOL_RESP && len <= POOL_LARGE) {
        struct Req *p = poolGet(len <= POOL_SMALL ? 1 : 2);
        if (p) {
            p->len = len;
            p->respLen = respLen;
            return p;
        }
    }
    struct Req *r = IExec->AllocVecTags(sizeof(struct Req), AVT_ClearWithValue, 0, TAG_DONE);
    if (r == NULL) {
        return NULL;
    }
    r->len = len;
    r->respLen = respLen;
    r->buf = allocDma(len, len <= 65536);
    r->resp = allocDma(respLen, TRUE);
    if (r->buf == NULL || r->resp == NULL) {
        if (r->buf) {
            IExec->FreeVec(r->buf);
        }
        if (r->resp) {
            IExec->FreeVec(r->resp);
        }
        IExec->FreeVec(r);
        return NULL;
    }
    return r;
}

static int notDone(void *a) { return ((struct Req *)a)->done; }

static void waitProgress(uint16 seen);

/* Queues the request (mutex held). The request buffer may be scattered; the response must be
   one piece. */
/* Puts a request on the ring: n buffer pieces (bufs/lens) then the one-piece response. Mutex held. */
static int queueDescs(struct Req *r, uint32 n, const uint32 *bufs, const uint32 *lens, uint32 respPhys) {
    uint32 need = n + 1;
    for (uint16 seen = base->used ? get16(base->used + 2) : 0; reap(), base->numFree < need;
         seen = base->used ? get16(base->used + 2) : 0) {
        NOTIFY(NT_FULL); /* a batch may still hold its notify */
        IExec->MutexRelease(base->mutex);
        waitProgress(seen); /* 1.30: until the device uses something (was a whole tick; review 12-13, D L8) */
        IExec->MutexObtain(base->mutex);
    }
    /* 1.30: a fence is numbered only now that the descriptors are this request's: the wait above
       releases the mutex, and a later-numbered request queued meanwhile went first, so the
       device's in-order answer for it marked the earlier, unqueued fence done too */
    if (r->wantFence) {
        r->fence = ++base->nextFence;
        put32(r->buf + 4, FLAG_FENCE);
        put64(r->buf + 8, r->fence);
        if (base->cacheOps) {
            IExec->CacheClearE(r->buf, HDR, CACRF_ClearD);
        }
    }
    uint16 head = base->freeHead, d = head, last = head;
    for (uint32 i = 0; i < need; i++) {
        volatile uint8 *e = base->desc + 16 * d;
        last = d;
        if (i < n) {
            put64(e, (uint32)bufs[i]);
            put32(e + 8, lens[i]);
            put16(e + 12, DESC_F_NEXT);
        } else {
            put64(e, respPhys);
            put32(e + 8, r->respLen);
            put16(e + 12, DESC_F_WRITE);
        }
        d = base->nextDesc[d];
        if (i + 1 < need) {
            put16(e + 14, d);
        } else {
            put16(e + 14, 0);
        }
    }
    (void)last;
    base->freeHead = d;
    base->numFree -= need;
    /* keep nextDesc linking the chain, for reap() */
    r->head = head;
    r->ndesc = need;
    r->done = 0;
    r->next = base->inFlight;
    base->inFlight = r;
    base->slot[head] = r;
    put16(base->avail + 4 + 2 * (base->availIdx % QSIZE), head);
    barrier();
    base->availIdx++;
    put16(base->avail + 2, base->availIdx);
    barrier();
#ifdef VGPU_NOTIFY_TIMING
    {
        uint32 t = get32(r->buf), c = get32(r->buf + 16);
        base->ntKind = t == CMD_RESOURCE_FLUSH                                     ? 0
                       : base->xferScan                                           ? 1
                       : t == CMD_TRANSFER_TO_HOST_3D || t == CMD_TRANSFER_FROM_HOST_3D ? 2
                       : t == CMD_SUBMIT_3D && c != base->pctx                    ? 3
                       : t == CMD_SUBMIT_3D                                       ? 4
                                                                                   : 5;
    }
#endif
    if (!base->holdNotify) {
        kick(NT_QUEUE);
    }
    base->commands++;
    return 1;
}

/* A pooled request: its buffers are contiguous and their addresses known. */
static int queuePooled(struct Req *r) {
    if (base->cacheOps) { /* 1.17: as for resource data (see cacheOps) */
        IExec->CacheClearE(r->buf, r->len, CACRF_ClearD);
        IExec->CacheClearE(r->resp, r->respLen, CACRF_ClearD); /* 1.28: the 0 type reaches memory */
    }
    uint32 b = r->bufPhys, l = r->len;
    return queueDescs(r, 1, &b, &l, r->respPhys);
}

static int queueReq(struct Req *r) {
    /* 1.28: the answer's type 0 until the device writes it. QEMU's virtio-gpu has no queue_reset
       handler: requests it still held at a takeover are completed into the new ring with their
       old descriptor ids, and one that matched a new request's head completed it early, with a
       pooled answer buffer's previous type read as success; now that reads as no answer (0,
       VGPU_ERR_NODEVICE; review 12-13, B L5). Left: such a request is still freed and its
       descriptors reused, so the host's real answer can land in a reused buffer later; without a
       queue_reset handler in QEMU the guest cannot tell the two answers apart. */
    put32(r->resp, 0);
    if (r->poolClass) {
        return queuePooled(r);
    }
    uint32 n = IExec->StartDMA(r->buf, r->len, DMAF_ReadFromRAM);
    uint32 m = IExec->StartDMA(r->resp, r->respLen, 0);
    if (n == 0 || m != 1 || n + 1 > QSIZE / 2) {
        if (n) {
            IExec->EndDMA(r->buf, r->len, DMAF_ReadFromRAM);
        }
        if (m) {
            IExec->EndDMA(r->resp, r->respLen, 0);
        }
        return 0;
    }
    struct DMAEntry rl[1];
    struct DMAEntry *list = IExec->AllocSysObjectTags(ASOT_DMAENTRY, ASODMAE_NumEntries, n, TAG_DONE);
    if (list == NULL) {
        IExec->EndDMA(r->buf, r->len, DMAF_ReadFromRAM);
        IExec->EndDMA(r->resp, r->respLen, 0);
        return 0;
    }
    IExec->GetDMAList(r->buf, r->len, DMAF_ReadFromRAM, list);
    IExec->GetDMAList(r->resp, r->respLen, 0, rl);
    uint32 bufs[QSIZE / 2], lens[QSIZE / 2];
    for (uint32 i = 0; i < n; i++) {
        bufs[i] = (uint32)list[i].PhysicalAddress;
        lens[i] = list[i].BlockLength;
    }
    IExec->FreeSysObject(ASOT_DMAENTRY, list);
    return queueDescs(r, n, bufs, lens, (uint32)rl[0].PhysicalAddress);
}

static void header(uint8 *req, uint32 type, uint32 ctx) {
    memset(req, 0, HDR);
    put32(req, type);
    put32(req + 16, ctx);
}

/* 1.20: a request the host has not answered in time. The device may still write its answer,
   so it stays queued: nobody is signalled for it any more and reap() frees it if the answer
   comes. Mutex held. */
static void abandonReq(struct Req *r) {
    IExec->Disable();
    r->waiter = NULL;
    r->sigmask = 0;
    r->async = 1;
    IExec->Enable();
    base->timeouts++;
    if (base->timeouts <= 4) {
        uint32 st = base->common ? rd8(base->common + CC_STATUS) : 0;
        LOG(0, "command 0x%04lx not answered after %lu ms (device status 0x%02lx%s)\n", get32(r->buf),
            (uint32)CMD_TIMEOUT_MS, st, (st & ST_NEEDS_RESET) ? ": the device needs a reset" : "");
    }
}

/* Sends and waits. Mutex held on entry and exit (released while waiting). Returns the response
   type (0: not sent or not answered in time); the response is copied to out (outLen bytes) if
   given. */
static uint32 commandSync(struct Req *r, void *out, uint32 outLen) {
    BYTE sig = IExec->AllocSignal(-1);
    r->waiter = sig >= 0 ? IExec->FindTask(NULL) : NULL;
    r->sigmask = sig >= 0 ? 1UL << sig : 0;
    if (sig >= 0) {
        IExec->SetSignal(0, r->sigmask);
    }
    uint32 type = 0;
    if (queueReq(r)) {
        IExec->MutexRelease(base->mutex);
        int answered = waitUntil(notDone, r, r->sigmask, CMD_TIMEOUT_MS);
        IExec->MutexObtain(base->mutex);
        reap(); /* returns its descriptors (not freed: not async) */
        if (!answered && !r->done) {
            abandonReq(r); /* type 0: no device */
        } else {
            if (base->cacheOps || !r->poolClass) {
                IExec->CacheClearE(r->resp, r->respLen, CACRF_InvalidateD);
            }
            type = get32(r->resp);
            if (out) {
                memcpy(out, r->resp, outLen < r->respLen ? outLen : r->respLen);
            }
            if (type >= RESP_ERR_FIRST) {
                base->hostErrors++;
                base->lastHostError = type;
                LOG(1, "command 0x%04lx failed: 0x%04lx\n", get32(r->buf), type);
            }
            freeReq(r);
        }
    } else {
        LOG(1, "could not queue a request of %lu bytes\n", r->len);
        discardReq(r);
    }
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    return type;
}

/* A simple command: request of len bytes (filled by fill), answer OK_NODATA. */
static int simpleCmd(uint8 *reqData, uint32 len) {
    struct Req *r = newReq(len, HDR);
    if (r == NULL) {
        return VGPU_ERR_NOMEM;
    }
    memcpy(r->buf, reqData, len);
    uint32 t = commandSync(r, NULL, 0);
    return t == RESP_OK_NODATA ? VGPU_OK : t == 0 ? VGPU_ERR_NODEVICE : VGPU_ERR_HOST;
}

/* Queues n unfenced commands back to back with one notify; the last one signals waiter/mask
   when answered. Returns the index of the last request queued (-1: none); *rc gets
   VGPU_ERR_NOMEM if a request is missing or could not be queued. Mutex held. */
static int batchQueue(struct Req **q, int n, struct Task *waiter, uint32 mask, int *rc) {
    int last = -1;
    *rc = VGPU_OK;
    for (int i = 0; i < n; i++) {
        if (q[i] == NULL) {
            *rc = VGPU_ERR_NOMEM;
        }
    }
    base->holdNotify = 1;
    for (int i = 0; *rc == VGPU_OK && i < n; i++) {
        if (i == n - 1 && mask) {
            q[i]->waiter = waiter;
            q[i]->sigmask = mask;
        }
        if (queueReq(q[i])) {
            last = i;
        } else {
            *rc = VGPU_ERR_NOMEM;
        }
    }
    base->holdNotify = 0;
    if (last >= 0) {
        kick(NT_BATCH);
    }
    return last;
}

/* Waits until the queued ones (0..last) are answered (normally all are once the last one is:
   the host handles the control queue in order), checks the answers and uses up every request.
   Mutex held on entry and exit (released while waiting). */
static int batchFinish(struct Req **q, int n, int last, int rc) {
    if (last >= 0) {
        IExec->MutexRelease(base->mutex);
        /* 1.20: the last one first, on its signal: the earlier ones are answered by then (the
           host takes the queue in order), where waiting for each in turn polled the timer */
        int ok = waitUntil(notDone, q[last], q[last]->sigmask, CMD_TIMEOUT_MS);
        for (int i = 0; ok && i < last; i++) {
            ok = waitUntil(notDone, q[i], 0, 1000);
        }
        IExec->MutexObtain(base->mutex);
        reap();
    }
    for (int i = 0; i < n; i++) {
        if (q[i] == NULL) {
            continue;
        }
        if (i <= last && !q[i]->done) {
            abandonReq(q[i]);
            rc = VGPU_ERR_TIMEOUT;
        } else if (i <= last) {
            if (base->cacheOps || !q[i]->poolClass) {
                IExec->CacheClearE(q[i]->resp, q[i]->respLen, CACRF_InvalidateD);
            }
            uint32 t = get32(q[i]->resp);
            if (t != RESP_OK_NODATA) {
                rc = VGPU_ERR_HOST;
                base->hostErrors++;
                base->lastHostError = t;
                LOG(1, "command 0x%04lx failed: 0x%04lx\n", get32(q[i]->buf), t);
            }
            freeReq(q[i]);
        } else {
            discardReq(q[i]);
        }
    }
    return rc;
}

/* Sends n unfenced commands back to back and waits only for the last answer. Mutex held on
   entry and exit. Every request is used up. OK when all answered OK_NODATA; a NULL request =
   out of memory. */
static int commandBatch(struct Req **q, int n) {
    BYTE sig = IExec->AllocSignal(-1);
    uint32 mask = sig >= 0 ? 1UL << sig : 0;
    if (mask) {
        IExec->SetSignal(0, mask);
    }
    int rc;
    uint64 tq = usNow();
    int last = batchQueue(q, n, IExec->FindTask(NULL), mask, &rc);
    rc = batchFinish(q, n, last, rc);
    LOG(3, "batch: %lu us\n", (uint32)(usNow() - tq));
    if (sig >= 0) {
        IExec->FreeSignal(sig);
    }
    return rc;
}

/* A fenced command that is not waited for. */
static int fencedCmd(uint8 *reqData, uint32 len, uint64 *fence) {
    struct Req *r = newReq(len, HDR);
    if (r == NULL) {
        return VGPU_ERR_NOMEM;
    }
    memcpy(r->buf, reqData, len);
    r->wantFence = 1; /* 1.30: numbered when queued (queueDescs) */
    r->async = 1;
    if (!queueReq(r)) {
        discardReq(r);
        return VGPU_ERR_NOMEM;
    }
    *fence = r->fence;
    return VGPU_OK;
}

/* ---- device ------------------------------------------------------------------------------ */

struct VCap {
    int present;
    uint8 bar, id;
    uint32 offset, notifyMult, length;
};

static int resetDevice(volatile uint8 *cc) {
    wr8(cc + CC_STATUS, 0);
    for (int i = 0; i < 100; i++) {
        if (rd8(cc + CC_STATUS) == 0) {
            return 1;
        }
        sleepTick();
    }
    return 0;
}

static int setUpQueue(void) {
    volatile uint8 *cc = base->common;
    wr16le(cc + CC_QSELECT, 0);
    uint16 max = rd16le(cc + CC_QSIZE);
    if (max < QSIZE) {
        LOG(0, "control queue too small (%lu)\n", (uint32)max);
        return 0;
    }
    memset(base->ring, 0, RING_BYTES);
    for (int i = 0; i < QSIZE; i++) {
        base->nextDesc[i] = (uint16)((i + 1) % QSIZE);
        base->slot[i] = NULL;
    }
    base->freeHead = 0;
    base->numFree = QSIZE;
    base->availIdx = base->lastUsed = 0;
    base->notifyPending = 0;
    put16(base->avail, base->pollMode ? 1 : 0); /* VIRTQ_AVAIL_F_NO_INTERRUPT in poll mode */
    wr16le(cc + CC_QSIZE, QSIZE);
    wr16le(cc + CC_QMSIX, 0xFFFF);
    uint16 noff = rd16le(cc + CC_QNOTIFYOFF);
    wr32le(cc + CC_QDESC, base->ringPhys + RING_DESC);
    wr32le(cc + CC_QDESC + 4, 0);
    wr32le(cc + CC_QDRIVER, base->ringPhys + RING_AVAIL);
    wr32le(cc + CC_QDRIVER + 4, 0);
    wr32le(cc + CC_QDEVICE, base->ringPhys + RING_USED);
    wr32le(cc + CC_QDEVICE + 4, 0);
    base->qnotify = base->notify + noff * base->notifyMult;
    wr16le(cc + CC_QENABLE, 1);
    return 1;
}

/* Removes contexts and resources a previous session left on the host (after a warm reboot the
   device is still live). Mutex held. */
static void removeLeftovers(void) {
    uint8 req[HDR + 8];
    uint32 n = 0, saved = base->debug;
    base->debug = 0; /* the misses are expected */
    for (uint32 c = 1; c <= MAX_CTX; c++) {
        header(req, CMD_CTX_DESTROY, c);
        simpleCmd(req, HDR); /* not counted: QEMU answers OK for any context (1.20) */
    }
    uint32 gap = 0;
    for (uint32 id = 1; id < BACKED_FIRST && gap < LEFTOVER_GAP; id++) {
        header(req, CMD_RESOURCE_UNREF, 0);
        put32(req + HDR, id);
        put32(req + HDR + 4, 0);
        if (simpleCmd(req, HDR + 8) == VGPU_OK) {
            n++;
            gap = 0;
        } else {
            gap++;
        }
    }
    for (uint32 id = BACKED_FIRST; id < MAX_RES; id++) { /* all of these: what blobs back, then the blobs */
        header(req, CMD_RESOURCE_UNREF, 0);
        put32(req + HDR, id);
        put32(req + HDR + 4, 0);
        if (simpleCmd(req, HDR + 8) == VGPU_OK) {
            n++;
        }
    }
    base->debug = saved;
    base->hostErrors = 0;
    base->lastHostError = 0;
    base->leftovers = n;
    LOG(1, "takeover: removed %lu leftover resources\n", n);
}

/* 1.15: sends a command that creates resource id (RESOURCE_CREATE_3D or _BLOB). If the host
   already has a resource of that id, a previous session left it there and the takeover's scan
   did not reach it (it stops after LEFTOVER_GAP unknown ids, and ids are not always dense: a
   resource made while a large block below it was in use stays above a gap once the block is
   freed). Every id this library does not hold is such a leftover (nothing else on the guest
   talks to the device), so it is removed and the command sent again. Before 1.15 every later
   create picked the same lowest free id and failed (and QEMU 11.0.1 crashed soon after).
   Mutex held. */
static int createCmd(uint8 *req, uint32 len, uint32 id) {
    uint32 errors = base->hostErrors, last = base->lastHostError;
    int rc = simpleCmd(req, len);
    if (rc != VGPU_ERR_HOST || base->lastHostError != RESP_ERR_INVALID_RESOURCE_ID) {
        return rc;
    }
    uint8 unref[HDR + 8];
    header(unref, CMD_RESOURCE_UNREF, 0);
    put32(unref + HDR, id);
    put32(unref + HDR + 4, 0);
    if (simpleCmd(unref, HDR + 8) != VGPU_OK || (rc = simpleCmd(req, len)) != VGPU_OK) {
        return rc == VGPU_OK ? VGPU_ERR_HOST : rc;
    }
    base->hostErrors = errors; /* handled: not a host error */
    base->lastHostError = last;
    base->leftovers++;
    LOG(1, "removed leftover resource %lu (left on the host by an earlier session)\n", id);
    return VGPU_OK;
}

/* 1.28: GetVar needs a process; the first callers can be the display driver's tasks (its init and
   flush tasks open sessions and start the device). From those the settings are left for the next
   process (review 12-13, B L2) */
static int isProcess(void) { return IExec->FindTask(NULL)->tc_Node.ln_Type == NT_PROCESS; }

static int32 readEnvNum(CONST_STRPTR name, int32 dflt) {
    char buf[12];
    if (IDOS && isProcess() && IDOS->GetVar(name, buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0) {
        int32 v = 0;
        for (char *c = buf; *c >= '0' && *c <= '9'; c++) {
            v = v * 10 + (*c - '0');
        }
        return v;
    }
    return dflt;
}

static int readEnvFlag(CONST_STRPTR name) {
    char buf[8];
    if (IDOS && isProcess() && IDOS->GetVar(name, buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0) {
        return buf[0] - '0';
    }
    return -1;
}

/* 1.23: ENV:Vividus/YieldMs (stalled wait time before a short sleep, 0: never; default 20) and
   ENV:Vividus/YieldUs (that sleep; default 1000) */
static void readYieldSettings(void) {
    int32 ms = readEnvNum("Vividus/YieldMs", 20);
    base->yieldAfterUs = ms <= 0 ? 0 : (uint32)(ms > 1000 ? 1000 : ms) * 1000;
    int32 us = readEnvNum("Vividus/YieldUs", 1000);
    base->yieldUs = us < 1 ? 1 : us > 20000 ? 20000 : (uint32)us;
}

/* 1.26: ENV:Vividus/GpuClut 0: the display driver converts 8-bit screens on the AmigaOS CPU
   (vividus.chip 1.34 reads the share; not set or anything else: the host GPU draws them, as
   since vividus.chip 1.31). flag: readEnvFlag's value. */
static void clutSetting(int flag, const char *from) {
    uint32 cpu = flag == 0;
    if (cpu != base->share.clutCpu) {
        base->share.clutCpu = cpu;
        LOG(1, "8-bit screens: %s (ENV:Vividus/GpuClut, read %s)\n", cpu ? "the AmigaOS CPU converts them" : "host GPU",
            from);
    }
}

/* The ENV:Vividus/ settings (needs DOS and a process: from a task they wait for the next
   OpenSession of a process, 1.28). */
static void readSettings(void) {
    if (!isProcess()) {
        base->settingsSkipped = 1;
        return;
    }
    base->settingsSkipped = 0;
    int d = readEnvFlag("Vividus/Debug");
    base->debug = d < 0 ? 0 : (uint32)d;
    base->pollMode = readEnvFlag("Vividus/Poll") == 1;
    base->pollWhy = base->pollMode ? VGPU_WHY_SETTING : VGPU_WHY_NONE;
    base->nudge = readEnvFlag("Vividus/Nudge") != 0;
    int32 nu = readEnvNum("Vividus/NudgeUs", 1000); /* 1.20: 100 us to 100 ms (0 made every wait a busy loop) */
    base->nudgeUs = nu < 100 ? 100 : nu > 100000 ? 100000 : (uint32)nu;
    base->syncPresent = readEnvFlag("Vividus/SyncPresent") == 1;
    base->noDirect = readEnvFlag("Vividus/Direct") == 0;
    readYieldSettings();
    clutSetting(readEnvFlag("Vividus/GpuClut"), "when DOS started"); /* 1.26 */
}

/* The settings that may change while running, read again for each new session (DOS needed). */
static void readSessionSettings(void) {
    if (IDOS && base->settingsSkipped) {
        readSettings(); /* 1.28: left by a task at boot (a no-op from a task again) */
    }
    if (IDOS && isProcess()) {
        int d = readEnvFlag("Vividus/Debug");
        base->debug = d < 0 ? 0 : (uint32)d;
        base->syncPresent = readEnvFlag("Vividus/SyncPresent") == 1;
        base->noDirect = readEnvFlag("Vividus/Direct") == 0;
        readYieldSettings(); /* 1.23 */
        base->nudge = readEnvFlag("Vividus/Nudge") != 0; /* 1.18: also when set after the boot */
        base->noDefer = readEnvFlag("Vividus/DeferNotify") == 0;
        base->noDeferDamage = readEnvFlag("Vividus/AsyncDamage") == 0;
        /* 1.22: ENV:Vividus/ComposeHz: the compositor copies a GL window into the screen at
           most this often (0: after every frame); not set: from the display (damageGap) */
        int32 hz = readEnvNum("Vividus/ComposeHz", -1);
        base->damageGapSet = hz >= 0;
        base->damageGapUs = hz <= 0 ? 0 : 1000000 / (uint32)(hz > 1000 ? 1000 : hz);
        int m = readEnvFlag("Vividus/DirectMode");
        base->directMode = m < 0 ? 0 : m;
        base->cacheOps = readEnvFlag("Vividus/CacheOps") == 1;
        base->noOffscreen = readEnvFlag("Vividus/Offscreen") == 0;
        base->noReadback = readEnvFlag("Vividus/Readback") == 0;
        int gp = readEnvFlag("Vividus/GpuPresent");
        base->noGpuPresent = gp == 0; /* on by default (asynchronous where the driver waits) */
        base->noGpuDirect = readEnvFlag("Vividus/GpuDirect") != 1; /* 1.24: off unless 1 (presentDirect) */
        base->syncGpuPresent = gp == 2;
        clutSetting(readEnvFlag("Vividus/GpuClut"), "at OpenSession"); /* 1.26 */
    }
}

/* 1.26: the settings process. vividus.chip shows its screens long before a program opens a
   session (where the other settings are read again), and its tasks cannot read ENV: (GetVar is
   for processes only). So a process of the library's own, "vividus settings", reads
   ENV:Vividus/GpuClut for it: at its start, at each new scanout (settingsKick, from SetScanout:
   a screen opened, closed or brought to the front), and whenever the variable changes:
   dos.library's NotifyVar calls our hook in the process that changed it (SetEnv, UnSetEnv),
   which only signals ours. It is started at the first new scanout once dos.library is there
   (CreateNewProc may be called from a task, such as the driver's flush task), waits otherwise,
   and stays as long as the library (the driver keeps it open; lm_Expunge leaves the library
   while it runs). Requesters are off (NP_WindowPtr -1): early at boot ENV: may not be there yet;
   the next scanout reads it again. */
static uint32 setHookFunc(struct Hook *h, APTR userdata, CONST_STRPTR name) {
    struct Task *t = base->setProc;
    if (t) {
        IExec->Signal(t, base->setSig);
    }
    return 0;
}

static int32 settingsMain(STRPTR args, int32 len, struct ExecBase *sysBase) {
    struct DOSIFace *dos = base->setDOS;
    BYTE sig = IExec->AllocSignal(-1);
    uint32 mask = sig >= 0 ? 1UL << sig : SIGBREAKF_CTRL_F;
    IExec->Forbid();
    base->setSig = mask;
    base->setProc = IExec->FindTask(NULL);
    IExec->Permit();
    base->setHook.h_Entry = (HOOKFUNC)setHookFunc;
    int notify = dos->NotifyVar("Vividus/GpuClut", &base->setHook, NV_ADD_NOTIFY, NULL);
    LOG(1, "settings process started (ENV:Vividus/GpuClut %s)\n",
        notify ? "followed as it changes" : "read at each new scanout only: no NotifyVar");
    for (;;) {
        char buf[8];
        int flag = dos->GetVar("Vividus/GpuClut", buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0 ? buf[0] - '0' : -1;
        clutSetting(flag, "by the settings process");
        IExec->Wait(mask);
    }
    return 0;
}

/* SetScanout's: the settings process reads ENV:Vividus/GpuClut again (it is started the first
   time dos.library is there) */
static void settingsKick(void) {
    struct Task *t = base->setProc;
    if (t) {
        IExec->Signal(t, base->setSig);
        return;
    }
    IExec->Forbid();
    int tried = base->setTried;
    struct Library *db = NULL;
    if (!tried) {
        struct Node *n = IExec->FindName(&((struct ExecBase *)IExec->Data.LibBase)->LibList, "dos.library");
        if (n) {
            base->setTried = 1;
            db = (struct Library *)n;
        }
    }
    IExec->Permit();
    if (db == NULL || (db = IExec->OpenLibrary("dos.library", 53)) == NULL) {
        return;
    }
    struct DOSIFace *dos = (struct DOSIFace *)IExec->GetInterface(db, "main", 1, NULL);
    struct Process *p = NULL;
    if (dos) {
        base->setDOSBase = db;
        base->setDOS = dos;
        p = dos->CreateNewProcTags(NP_Entry, settingsMain, NP_Name, "vividus settings", NP_Priority, 1, NP_Child, FALSE,
                                   NP_StackSize, 16384, NP_Input, ZERO, NP_Output, ZERO, NP_CloseInput, FALSE,
                                   NP_CloseOutput, FALSE, NP_WindowPtr, (APTR)-1, TAG_DONE);
    }
    if (p == NULL) {
        IExec->DebugPrintF("[vividus.library] no settings process: ENV:Vividus/GpuClut is read at OpenSession only\n");
        if (dos) {
            IExec->DropInterface((struct Interface *)dos);
        }
        IExec->CloseLibrary(db);
        base->setDOS = NULL;
        base->setDOSBase = NULL;
    }
}

static void addResetCallback(void);

/* 1.20: undoes what a start that failed had set up. permanent: the device is missing or in a
   state this library cannot use (no new try until the library is loaded again); else (memory)
   the next OpenSession tries again. Mutex held. */
static void stopDevice(void);
static int startFailed(int rc, int permanent) {
    stopDevice();
    base->common = base->notify = base->isr = base->devcfg = NULL;
    base->broken = permanent;
    return rc;
}

/* Finds and starts the device (once; tasks that come meanwhile wait). Mutex held. */
static int startDeviceNow(void);
static int startDevice(void) {
    /* 1.20: startDeviceNow waits for the host with the mutex released (capsets, the takeover's
       scan): a session opened meanwhile could create resources the scan then removed, or find
       the capsets not read yet */
    while (base->starting) {
        IExec->MutexRelease(base->mutex);
        sleepTick();
        IExec->MutexObtain(base->mutex);
    }
    if (base->ready) {
        return VGPU_OK;
    }
    if (base->broken) {
        return VGPU_ERR_NODEVICE;
    }
    base->starting = 1;
    int rc = startDeviceNow();
    base->starting = 0;
    return rc;
}

static int startDeviceNow(void) {
    lateLibs();
    if (IDOS && isProcess()) {
        readSettings();
    } else {
        /* boot, before DOS: defaults; ENV: is read once DOS runs (lateLibs). 1.28: also when a
           plain task starts the device (the display driver's), the next process reads them */
        base->debug = 0;
        base->pollMode = 0;
        base->nudge = 1;
        base->nudgeUs = 1000;
        base->syncPresent = 0;
        base->yieldAfterUs = 20000; /* readYieldSettings' defaults */
        base->yieldUs = 1000;
        base->settingsSkipped = IDOS != NULL;
    }

    struct PCIDevice *dev =
        IPCI->FindDeviceTags(FDT_VendorID, VIRTIO_VENDOR, FDT_DeviceID, VIRTIO_GPU_ID, TAG_DONE);
    if (dev == NULL) {
        LOG(0, "no virtio-gpu (1af4:1050)\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    base->pci = dev;
    if (!dev->Lock(PCI_LOCK_EXCLUSIVE)) {
        LOG(0, "the device is locked by someone else\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    base->locked = 1;

    struct VCap caps[CAP_MAX];
    memset(caps, 0, sizeof(caps));
    uint8 ptr = dev->ReadConfigByte(PCI_CAPABILITY_LIST) & 0xFC;
    for (int i = 0; ptr != 0 && i < 48; i++) {
        uint8 id = dev->ReadConfigByte(ptr), next = dev->ReadConfigByte(ptr + 1) & 0xFC;
        if (id == PCI_CAPABILITYID_VENDOR) {
            uint8 type = dev->ReadConfigByte(ptr + 3);
            uint8 capId = dev->ReadConfigByte(ptr + 5);
            if (type < CAP_MAX && !caps[type].present && (type != CAP_SHM || capId == 1 /* host visible */)) {
                caps[type].present = 1;
                caps[type].bar = dev->ReadConfigByte(ptr + 4);
                caps[type].id = capId;
                caps[type].offset = dev->ReadConfigLong(ptr + 8);
                caps[type].length = dev->ReadConfigLong(ptr + 12);
                caps[type].notifyMult = type == CAP_NOTIFY ? dev->ReadConfigLong(ptr + 16) : 0;
            }
        }
        ptr = next;
    }
    if (!caps[CAP_COMMON].present || !caps[CAP_NOTIFY].present || !caps[CAP_ISR].present) {
        LOG(0, "no virtio 1.x capabilities\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    int bar = caps[CAP_COMMON].bar;
    /* AmigaOS leaves the upper half of the 64-bit BAR at 0xffffffff */
    uint32 lo = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * bar);
    uint16 cmd = dev->ReadConfigWord(PCI_COMMAND);
    if ((lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64 &&
        dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1)) != 0) {
        dev->WriteConfigWord(PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
        dev->WriteConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1), 0);
    }
    /* 1.9: the host-visible memory BAR (QEMU hostmem=) is 64-bit too: same fix */
    if (caps[CAP_SHM].present && caps[CAP_SHM].bar != bar && caps[CAP_SHM].bar < 5) {
        uint32 hb = caps[CAP_SHM].bar;
        uint32 hlo = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * hb);
        if ((hlo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64 &&
            dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * (hb + 1)) != 0) {
            dev->WriteConfigWord(PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
            dev->WriteConfigLong(PCI_BASE_ADDRESS_0 + 4 * (hb + 1), 0);
        }
    }
    /* INTx stays off until our interrupt server is in and the device's pending interrupt is
       cleared (1.5): after a warm reboot the device may still hold its line from before, and
       the interrupt controller can still have the line unmasked from the earlier boot; with
       no server to read the ISR the interrupt would repeat forever (seen with the display
       driver at boot) */
    dev->WriteConfigWord(PCI_COMMAND, cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | 0x0400 /* INTx off */);
    uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * bar) & PCI_BASE_ADDRESS_MEM_MASK;
    struct PCIResourceRange *rr = dev->GetResourceRange(bar);
    uint32 virt = 0;
    if (rr != NULL) {
        if (rr->Physical == phys) {
            virt = rr->BaseAddress;
        }
        dev->FreeResourceRange(rr);
    }
    if (virt == 0) {
        LOG(0, "no CPU mapping for BAR%ld at 0x%08lx\n", (int32)bar, phys);
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }
    volatile uint8 *win = (volatile uint8 *)virt;
    base->common = win + caps[CAP_COMMON].offset;
    base->notify = win + caps[CAP_NOTIFY].offset;
    base->notifyMult = caps[CAP_NOTIFY].notifyMult;
    base->isr = win + caps[CAP_ISR].offset;
    base->devcfg = caps[CAP_DEVICE].present ? win + caps[CAP_DEVICE].offset : NULL;
    base->hostmem = NULL;
    base->hostmemSize = 0;
    if (caps[CAP_SHM].present) {
        uint32 hb = caps[CAP_SHM].bar;
        uint32 hphys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * hb) & PCI_BASE_ADDRESS_MEM_MASK;
        struct PCIResourceRange *hr = dev->GetResourceRange(hb);
        if (hr != NULL) {
            if (hr->Physical == hphys && hr->Size >= caps[CAP_SHM].offset + caps[CAP_SHM].length) {
                base->hostmem = (uint8 *)hr->BaseAddress + caps[CAP_SHM].offset;
                base->hostmemSize = caps[CAP_SHM].length;
            }
            dev->FreeResourceRange(hr);
        }
        LOG(1, "host-visible memory: BAR%ld, %lu MB at %p\n", (int32)hb, base->hostmemSize >> 20, base->hostmem);
    }
    volatile uint8 *cc = base->common;

    wr32le(cc + CC_DFSELECT, 0);
    uint32 dlo = rd32le(cc + CC_DF);
    wr32le(cc + CC_DFSELECT, 1);
    uint32 dhi = rd32le(cc + CC_DF);
    base->offeredLo = dlo;
    base->offeredHi = dhi;
    if (!(dlo & (1 << F_VIRGL)) || !(dhi & (1 << F_VERSION_1))) {
        LOG(0, "no virgl (3D) on this virtio-gpu\n");
        return startFailed(VGPU_ERR_NODEVICE, 1);
    }

    base->ring = allocDma(RING_BYTES, TRUE);
    uint32 rn = base->ring ? IExec->StartDMA(base->ring, RING_BYTES, 0) : 0;
    base->ringMapped = rn != 0;
    if (rn != 1) {
        return startFailed(VGPU_ERR_NOMEM, 0); /* tried again by the next OpenSession (1.20) */
    }
    struct DMAEntry e;
    IExec->GetDMAList(base->ring, RING_BYTES, 0, &e);
    base->ringPhys = (uint32)e.PhysicalAddress;
    base->desc = base->ring + RING_DESC;
    base->avail = base->ring + RING_AVAIL;
    base->used = base->ring + RING_USED;

    /* Interrupts first, so the first commands can already use them. */
    base->irqNum = dev->MapInterrupt();
    if (!base->pollMode) {
        base->irq.is_Node.ln_Type = NT_INTERRUPT;
        base->irq.is_Node.ln_Pri = 0;
        base->irq.is_Node.ln_Name = (STRPTR)LIBNAME;
        base->irq.is_Data = base;
        base->irq.is_Code = (VOID(*)())irqHandler;
        base->irqAdded = IExec->AddIntServer(base->irqNum, &base->irq);
        if (!base->irqAdded) {
            LOG(0, "no interrupt server on %lu: polling\n", base->irqNum);
            base->pollMode = 1;
            base->pollWhy = VGPU_WHY_NOINTSERVER;
        }
    }
    rd8(base->isr); /* clears what is pending from before */
    if (!base->pollMode) {
        dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) & ~0x0400 /* INTx on */);
    }

    uint8 st = rd8(cc + CC_STATUS);
    wr32le(cc + CC_GFSELECT, 1);
    uint32 ghi = rd32le(cc + CC_GF);
    if (st != 0 && (st & ST_DRIVER_OK) && !(st & (ST_NEEDS_RESET | ST_FAILED)) && (ghi & (1 << F_RING_RESET))) {
        /* Taken over from an earlier session (OS4's reboot does not reset the device): reset only
           the control queue. A device reset can deadlock QEMU (up to 11.2 at least). */
        wr16le(cc + CC_QSELECT, 0);
        wr16le(cc + CC_QRESET, 1);
        int ok = 0; /* the field reads 1 while the reset runs, 0 when it is done (QEMU: at once) */
        for (int i = 0; i < 100 && !ok; i++) {
            ok = rd16le(cc + CC_QRESET) == 0;
            if (!ok) {
                sleepTick();
            }
        }
        if (!ok || !setUpQueue()) {
            LOG(0, "queue reset failed\n");
            return startFailed(VGPU_ERR_NODEVICE, 1);
        }
        rd8(base->isr);
        wr32le(cc + CC_GFSELECT, 0); /* the features the earlier start negotiated */
        uint32 gf = rd32le(cc + CC_GF);
        base->edid = (gf >> F_EDID) & 1;
        base->blob = base->hostmem && ((gf >> F_RESOURCE_BLOB) & 1);
        base->ringReset = 1;
        base->started = 2;
        base->ready = 1; /* other tasks wait in startDevice until the takeover is done (1.20) */
        addResetCallback();
        LOG(1, "took over the live device (status 0x%02lx)\n", (uint32)st);
        removeLeftovers();
    } else {
        if (st != 0) {
            LOG(0, "device live without RING_RESET (status 0x%02lx): full reset, QEMU may hang\n", (uint32)st);
            if (!resetDevice(cc)) {
                return startFailed(VGPU_ERR_NODEVICE, 1);
            }
            base->started = 3;
        } else {
            base->started = 1;
        }
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE);
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER);
        wr32le(cc + CC_GFSELECT, 0);
        uint32 blobBit = base->hostmem ? (dlo & (1 << F_RESOURCE_BLOB)) : 0;
        wr32le(cc + CC_GF, (1 << F_VIRGL) | (dlo & (1 << F_EDID)) | blobBit);
        base->edid = (dlo >> F_EDID) & 1;
        base->blob = blobBit != 0;
        wr32le(cc + CC_GFSELECT, 1);
        wr32le(cc + CC_GF, (1 << F_VERSION_1) | (dhi & (1 << F_RING_RESET)));
        base->ringReset = (dhi >> F_RING_RESET) & 1;
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK);
        if (!(rd8(cc + CC_STATUS) & ST_FEATURES_OK) || !setUpQueue()) {
            LOG(0, "feature negotiation failed\n");
            wr8(cc + CC_STATUS, rd8(cc + CC_STATUS) | ST_FAILED); /* 1.20: the driver gives up */
            return startFailed(VGPU_ERR_NODEVICE, 1);
        }
        rd8(base->isr);
        wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK | ST_DRIVER_OK);
        base->ready = 1;
        addResetCallback();
        LOG(1, "device started (features 0x%08lx%08lx)\n", ghi, dlo);
    }

    /* Capability sets, kept for GetCaps. */
    uint32 ncap = base->devcfg ? rd32le(base->devcfg + 12) : 0;
    for (uint32 i = 0; i < ncap && base->numCaps < MAX_CAPSETS; i++) {
        uint8 req[HDR + 8], resp[HDR + 16];
        header(req, CMD_GET_CAPSET_INFO, 0);
        put32(req + HDR, i);
        put32(req + HDR + 4, 0);
        struct Req *r = newReq(HDR + 8, HDR + 16);
        if (r == NULL) {
            break;
        }
        memcpy(r->buf, req, HDR + 8);
        if (commandSync(r, resp, sizeof(resp)) != RESP_OK_CAPSET_INFO) {
            continue;
        }
        struct Capset *c = &base->caps[base->numCaps];
        c->id = get32(resp + HDR);
        c->version = get32(resp + HDR + 4);
        c->size = get32(resp + HDR + 8);
        if (c->size == 0 || c->size > 65536) {
            continue;
        }
        c->data = IExec->AllocVecTags(c->size + HDR, AVT_ClearWithValue, 0, TAG_DONE);
        r = newReq(HDR + 8, HDR + c->size);
        if (c->data == NULL || r == NULL) {
            if (c->data) {
                IExec->FreeVec(c->data); /* 1.20: was left allocated */
                c->data = NULL;
            }
            if (r) {
                discardReq(r);
            }
            break;
        }
        header(r->buf, CMD_GET_CAPSET, 0);
        put32(r->buf + HDR, c->id);
        put32(r->buf + HDR + 4, c->version);
        if (commandSync(r, c->data, HDR + c->size) == RESP_OK_CAPSET) {
            memcpy(c->data, c->data + HDR, c->size);
            base->numCaps++;
            LOG(1, "capset %lu version %lu, %lu bytes\n", c->id, c->version, c->size);
        } else {
            IExec->FreeVec(c->data);
            c->data = NULL;
        }
    }
    return VGPU_OK;
}

/* At expunge: leave the device live for a takeover, but make it forget our rings. */
/* A warm reboot (ColdReboot on QEMU's AmigaOne is a software reboot) leaves the device live,
   and commands still queued complete after it: its interrupt line would be held at the next
   boot, before any driver of the device runs, and the interrupt repeats forever (seen with
   the display driver). At the reboot: INTx off (PCI command bit 10) and the pending status
   cleared, after the device has answered all requests in flight. The next start switches
   INTx on once its interrupt server is in. (1.5) */
static uint32 resetCallback(APTR ctx, struct ExecBase *sysBase, APTR data) {
    /* first let the device answer everything it was given: answers arriving after the
       reboot would be written into our ring's memory, which then belongs to someone else
       (the display driver keeps commands in flight all the time) */
    if (base->used) {
        if (base->notifyPending && base->qnotify) {
            NOTIFY(NT_DEFER); /* 1.20: a held notify: else the device never sees that request */
        }
        for (uint32 i = 0; i < 20000000 && get16(base->used + 2) != base->availIdx; i++) {
        }
    }
    if (base->pci) {
        base->pci->WriteConfigWord(PCI_COMMAND, base->pci->ReadConfigWord(PCI_COMMAND) | 0x0400);
    }
    if (base->isr) {
        rd8(base->isr);
    }
    return 0;
}

static void addResetCallback(void) {
    if (!base->resetAdded) {
        base->resetCb.is_Node.ln_Type = NT_INTERRUPT;
        base->resetCb.is_Node.ln_Pri = 0;
        base->resetCb.is_Node.ln_Name = (STRPTR)LIBNAME;
        base->resetCb.is_Data = base;
        base->resetCb.is_Code = (VOID(*)())resetCallback;
        base->resetAdded = IExec->AddResetCallback(&base->resetCb);
    }
}

static void stopDevice(void) {
    if (base->resetAdded) {
        IExec->RemResetCallback(&base->resetCb);
        base->resetAdded = 0;
    }
    int ringFree = 1;
    if (base->ready && base->common) {
        wr32le(base->common + CC_GFSELECT, 1);
        if (rd32le(base->common + CC_GF) & (1 << F_RING_RESET)) {
            wr16le(base->common + CC_QSELECT, 0);
            wr16le(base->common + CC_QRESET, 1);
            for (int i = 0; i < 100 && rd16le(base->common + CC_QRESET) != 0; i++) {
                sleepTick();
            }
        } else if (base->used) {
            /* 1.20: no queue reset: the device keeps the ring, so let it answer what it was given
               first (its answers are written into the ring's memory); a ring it may still write
               is not freed */
            if (base->notifyPending && base->qnotify) {
                NOTIFY(NT_DEFER);
            }
            uint64 end = usNow() + 1000000;
            while (get16(base->used + 2) != base->availIdx && usNow() < end) {
                sleepTick();
            }
            ringFree = get16(base->used + 2) == base->availIdx;
        }
    }
    if (base->pci && base->irqAdded) {
        /* 1.20: INTx off before the server goes (the line may be shared and level-triggered: an
           interrupt nobody acknowledges would repeat); the next start switches it on again */
        base->pci->WriteConfigWord(PCI_COMMAND, base->pci->ReadConfigWord(PCI_COMMAND) | 0x0400);
        if (base->isr) {
            rd8(base->isr);
        }
    }
    if (base->irqAdded) {
        IExec->RemIntServer(base->irqNum, &base->irq);
        base->irqAdded = 0;
    }
    if (base->ring) {
        if (ringFree) {
            if (base->ringMapped) {
                IExec->EndDMA(base->ring, RING_BYTES, 0);
            }
            IExec->FreeVec(base->ring);
        } else {
            LOG(0, "expunge: the device still holds requests; its ring is left allocated\n");
        }
        base->ring = NULL;
        base->used = NULL;
        base->desc = base->avail = base->qnotify = NULL;
        base->ringMapped = 0;
    }
    for (uint32 i = 0; i < base->numCaps; i++) {
        IExec->FreeVec(base->caps[i].data);
        base->caps[i].data = NULL;
    }
    base->numCaps = 0;
    if (base->pci) {
        if (base->locked) {
            base->pci->Unlock();
            base->locked = 0;
        }
        IPCI->FreeDevice(base->pci);
        base->pci = NULL;
    }
    base->ready = 0;
}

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

static void unmapBlob(struct Res *r);
static uint64 submitFenced(uint32 ctx, const uint32 *words, uint32 n);
static int ctxAttach(uint32 ctx, uint32 id, int attach);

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
};
static void presentBitsFree(struct PresentBits *b) {
    if (b->lock) {
        IGraphics->UnlockBitMapFromBoard(b->lock, TRUE);
    }
    if (b->bm) {
        IGraphics->FreeBitMap(b->bm);
    }
    b->lock = NULL;
    b->bm = NULL;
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
    struct PresentBits b = {s->presentLock, s->presentBm};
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
            struct PresentBits b = {NULL, NULL};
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
    struct PresentBits b = {NULL, NULL};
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
            if (queueReq(r)) {
                rc = VGPU_OK;
            } else {
                discardReq(r);
            }
        }
    }
    IExec->MutexRelease(base->mutex);
    return rc;
}

static struct VGPUDisplayShare *APICALL m_GetDisplayShare(struct VividusIFace *Self) { return &base->share; }

/* ---- 1.9 (experimental): blob buffers in the host's GPU-visible memory -------------------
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
    const uint32 w[12] = {48 /* VIRGL_CCMD_PIPE_RESOURCE_CREATE */ | (11 << 16), 0 /* PIPE_BUFFER */, 64 /* R8 */,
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

/* virgl format with the same bytes as an AmigaOS pixel format (see the probe, stage 4) */
static uint32 virglFormatOf(uint32 pixf) {
    switch (pixf) {
    case PIXF_B8G8R8A8: return 1;  /* B8G8R8A8_UNORM */
    case PIXF_A8R8G8B8: return 3;  /* A8R8G8B8_UNORM */
    case PIXF_R5G6B5PC: return 7;  /* B5G6R5_UNORM */
    case PIXF_R8G8B8A8: return 67; /* R8G8B8A8_UNORM */
    case PIXF_A8B8G8R8: return 121; /* A8B8G8R8_UNORM */
    }
    return 0;
}

/* Makes sure the session's present bitmap (a friend of dbm, locked to the board) or, where the
   board cannot lock one, its RAM copy holds at least bw x bh (it only grows) in pixel format
   pixf. 1.20: mutex NOT held (graphics.library calls, see presentPrepare); made again for another
   pixel format (a 16-bit window after a 32-bit one: the old bitmap's rows were too short). */
static int presentAlloc(struct VGPUSession *s, struct BitMap *dbm, uint32 pixf, uint32 bw, uint32 bh) {
    int ram = s->presentRam != NULL; /* this session already found the board path missing */
    int other = s->presentAllocPixf != pixf;
    if ((s->presentBm == NULL && s->presentRam == NULL) || s->presentW < bw || s->presentH < bh || other) {
        if (other) {
            s->presentW = s->presentH = 0; /* sized for this format alone */
            ram = 0;                        /* the board path is tried again for it */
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
    if (r->backing) {
        header(req, CMD_RESOURCE_DETACH_BACKING, 0);
        put32(req + HDR, r->id);
        put32(req + HDR + 4, 0);
        q[n++] = plainReq(req, HDR + 8);
    }
    q[n++] = attachReq(r->id, &vram, 1);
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
    header(req, CMD_RESOURCE_DETACH_BACKING, 0);
    put32(req + HDR, r->id);
    put32(req + HDR + 4, 0);
    q[n++] = plainReq(req, HDR + 8);
    if (r->backing) {
        q[n++] = attachReq(r->id, r->dma, r->ndma);
    }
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
    int ours = base->scanRes != NULL;
    if (ours) {
        presentingBegin(me, 1); /* this blit's WaitBlitter calls are ours (not drawing to upload) */
    }
    if (s->presentRam) {
        if (base->cacheOps) {
            IExec->CacheClearE(s->presentRam, s->presentBpr * h, CACRF_InvalidateD);
        }
        IGraphics->WritePixelArray(s->presentRam, 0, 0, s->presentBpr, s->presentPixf, rp, dx, dy, w, h);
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

/* 1.6: present straight into the screen, for windows on vividus.chip's screen (the one on
   scanout 0, whose resource is backed by the screen bitmap itself).

   With the window's layer and the screen bitmap locked, the host writes the frame into each
   visible ClipRect of the window (TRANSFER_FROM_HOST_3D with the screen rows as the
   resource's backing for the moment): no CPU copy. The soft pointer is the exception: the
   bitmap lock does not take it off the screen, so a write under it would erase it while
   graphics.library thinks it is still drawn. So after the write, the pointer's square (the
   display driver's bi->MouseRect, via VGPUDisplayShare) is copied out of the screen and put
   back with WritePixelArray, which takes the pointer off (restoring the old pixels), writes
   the new ones and draws the pointer again on top. No extra host command.

   Then the same rectangles go to VGPUDisplayShare.dirty: the board copies them into the
   scanout and flushes with its next update (1.7; a flush per frame cost the host as much as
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
    APTR bml = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &addr, LBM_BytesPerRow, &bpr, LBM_PixelFormat, &lpf,
                                         TAG_DONE);
    uint64 tLock = usNow();
    int rc = DIRECT_NO, nr = 0, havePtr = 0;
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
        if (r->backing) {
            header(req, CMD_RESOURCE_DETACH_BACKING, 0);
            put32(req + HDR, r->id);
            put32(req + HDR + 4, 0);
            q[n++] = plainReq(req, HDR + 8);
        }
        /* board memory is one physically contiguous block (vividus.chip): the scanout's DMA
           address gives every address of the screen bitmap (StartDMA over megabytes of rows
           per frame would cost the emulated CPU milliseconds of cache maintenance) */
        struct DMAEntry screen = {(APTR)((uint32)sc->dma[0].PhysicalAddress +
                                         (uint32)((a + (uint32)minY * bpr) - sc->backing)),
                                  (uint32)(maxY - minY + 1) * bpr};
        q[n++] = attachReq(r->id, &screen, 1);
        for (int i = 0; i < nr; i++) {
            putTransfer(req, CMD_TRANSFER_FROM_HOST_3D, ctx, r->id, box->x + (uint32)(rect[i].x0 - ox),
                        box->y + (uint32)(rect[i].y0 - oy), (uint32)(rect[i].x1 - rect[i].x0 + 1),
                        (uint32)(rect[i].y1 - rect[i].y0 + 1),
                        (uint64)(rect[i].y0 - minY) * bpr + (uint32)rect[i].x0 * bpp, bpr);
            q[n++] = plainReq(req, HDR + 48);
        }
        header(req, CMD_RESOURCE_DETACH_BACKING, 0);
        put32(req + HDR, r->id);
        put32(req + HDR + 4, 0);
        q[n++] = plainReq(req, HDR + 8);
        if (r->backing) {
            q[n++] = attachReq(r->id, r->dma, r->ndma);
        }
        rc = commandBatch(q, n);
    }
out:;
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
        /* graphics.library takes the pointer off (its saved pixels are the old frame's), writes
           the new pixels and draws the pointer again over them */
        IGraphics->WritePixelArray(s->ptrBuf, 0, 0, (pb.x1 - pb.x0 + 1) * bpp, lpf, rp, pb.x0 - l->bounds.MinX,
                                   pb.y0 - l->bounds.MinY, pb.x1 - pb.x0 + 1, pb.y1 - pb.y0 + 1);
    }
    presentingDone(me);
    ILayers->UnlockLayer(l);
    uint64 tBlit = usNow();
    IExec->MutexObtain(base->mutex);
    if (rc == VGPU_OK && (nr || havePtr) && base->scanRes == sc && !(base->directMode & 1)) {
        /* the same rectangles (scanout coordinates: its backing starts at the visible origin)
           for the board's next update (1.7; was a transfer and a flush per present) */
        for (int i = 0; i < nr; i++) {
            int32 x0 = rect[i].x0 - sx0, y0 = rect[i].y0 - sy0, x1 = rect[i].x1 - sx0, y1 = rect[i].y1 - sy0;
            x0 = x0 > 0 ? x0 : 0;
            y0 = y0 > 0 ? y0 : 0;
            x1 = x1 < (int32)sc->p.width - 1 ? x1 : (int32)sc->p.width - 1;
            y1 = y1 < (int32)sc->p.height - 1 ? y1 : (int32)sc->p.height - 1;
            shareDirty(x0, y0, x1, y1);
        }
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

#define PV_CMD(cmd, obj, len) (((uint32)(len) << 16) | ((uint32)(obj) << 8) | (uint32)(cmd))
#define PV_SHADER32 1
#define PV_SHADER16 2
#define PV_SAMPLER 3
#define PV_VIEW(id) (0x10000 + (id))
struct Words {
    uint32 *w;
    uint32 n, max;
};
static void pw(struct Words *s, uint32 v) {
    if (s->n < s->max) {
        s->w[s->n] = __builtin_bswap32(v); /* little-endian */
    }
    s->n++;
}
static void pwShader(struct Words *s, uint32 handle, const char *text, uint32 len) {
    pw(s, PV_CMD(1 /* CREATE_OBJECT */, 4 /* SHADER */, 5 + (len + 3) / 4));
    pw(s, handle);
    pw(s, 5); /* compute */
    pw(s, len);
    pw(s, 1024); /* token budget */
    pw(s, 0);
    for (uint32 i = 0; i < len; i += 4) {
        uint32 v = 0;
        for (uint32 b = 0; b < 4 && i + b < len; b++) {
            v |= (uint32)(uint8)text[i + b] << (8 * b);
        }
        pw(s, v);
    }
}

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
        struct Words s = {w, 0, 64 + (sizeof(csPresent32) + sizeof(csPresent16)) / 4};
        if (!base->pReady) {
            pwShader(&s, PV_SHADER32, csPresent32, sizeof(csPresent32));
            pwShader(&s, PV_SHADER16, csPresent16, sizeof(csPresent16));
            pw(&s, PV_CMD(1, 7 /* SAMPLER_STATE */, 9));
            pw(&s, PV_SAMPLER);
            pw(&s, 2 | (2 << 3) | (2 << 6) | (2 << 11)); /* clamp to edge, nearest, no mipmaps */
            for (int i = 0; i < 7; i++) {
                pw(&s, 0);
            }
            pw(&s, PV_CMD(18 /* BIND_SAMPLER_STATES */, 0, 3));
            pw(&s, 5);
            pw(&s, 0);
            pw(&s, PV_SAMPLER);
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
            pw(&s, PV_CMD(34 /* SET_SHADER_BUFFERS */, 0, 5));
            pw(&s, 5);
            pw(&s, 0);
            pw(&s, 0);
            pw(&s, blob->mapSize);
            pw(&s, blob->id);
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
    struct Words s = {bw, 0, 96};
    if (barrier) {
        pw(&s, PV_CMD(36 /* MEMORY_BARRIER */, 0, 1));
        pw(&s, 2 /* PIPE_BARRIER_SHADER_BUFFER */);
    }
    if (!fr->pview) {
        LOG(1, "GPU present: frame %lu: target %lu format %lu bind 0x%lx %lux%lu depth %lu array %lu levels %lu "
               "samples %lu flags 0x%lx\n", fr->id, fr->p.target, fr->p.format, fr->p.bind, fr->p.width, fr->p.height,
            fr->p.depth, fr->p.arraySize, fr->p.lastLevel, fr->p.nrSamples, fr->p.flags);
        if (ctxAttach(base->pctx, fr->id, 1) != VGPU_OK) {
            return 0;
        }
        pw(&s, PV_CMD(1, 6 /* SAMPLER_VIEW */, 6));
        pw(&s, PV_VIEW(fr->id));
        pw(&s, fr->id);
        pw(&s, fr->p.format | (2 /* PIPE_TEXTURE_2D */ << 24));
        pw(&s, 0);
        pw(&s, 0);
        pw(&s, 0 | (1 << 3) | (2 << 6) | (3 << 9));
        fr->pview = 1;
    }
    int b16 = lpf == PIXF_R5G6B5PC;
    uint32 words = b16 ? (2 + 2 * w + 3) / 4 : w;
    pw(&s, PV_CMD(10 /* SET_SAMPLER_VIEWS */, 0, 3));
    pw(&s, 5);
    pw(&s, 0);
    pw(&s, PV_VIEW(fr->id));
    pw(&s, PV_CMD(31 /* BIND_SHADER */, 0, 2));
    pw(&s, b16 ? PV_SHADER16 : PV_SHADER32);
    pw(&s, 5);
    /* 1.29: 16-bit rows that share an edge word (bpr - 2w < 4) in two passes, even rows then odd,
       with a barrier between: in one dispatch two threads stored the shared word and one row's
       pixel was lost (review 12-13, A M1); vividus.chip's kernels split them the same way */
    int split = b16 && h > 1 && bpr < 2 * w + 4;
    for (int pass = 0; pass < (split ? 2 : 1); pass++) {
        uint32 rowsThis = split ? (pass == 0 ? (h + 1) / 2 : h / 2) : h;
        if (pass) {
            pw(&s, PV_CMD(36 /* MEMORY_BARRIER */, 0, 1));
            pw(&s, 2 /* PIPE_BARRIER_SHADER_BUFFER */);
        }
        pw(&s, PV_CMD(12 /* SET_CONSTANT_BUFFER */, 0, 2 + 12));
        pw(&s, 5);
        pw(&s, 0);
        pw(&s, (uint32)(rows - (base->hostmem + blob->mapOffset)));
        pw(&s, bpr);
        pw(&s, w);
        pw(&s, h);
        pw(&s, box->x);
        pw(&s, box->y);
        pw(&s, fr->p.height - 1 - box->y);
        pw(&s, 0);
        pw(&s, split ? 2 : 1); /* rowStep */
        pw(&s, (uint32)pass); /* rowStart */
        pw(&s, 0);
        pw(&s, (fr->p.flags & 1 /* VIRGL_RESOURCE_Y_0_TOP */) ? ~0u : 0);
        pw(&s, PV_CMD(37 /* LAUNCH_GRID */, 0, 8));
        pw(&s, 64);
        pw(&s, 1);
        pw(&s, 1);
        pw(&s, (words + 63) / 64);
        pw(&s, rowsThis);
        pw(&s, 1);
        pw(&s, 0);
        pw(&s, 0);
    }
    /* 1.29: the board's CPU paths read the result through the persistent mapping: GL asks for
       this barrier before the fence (coherent mapping or not; some host drivers need it; review
       12-13, A L3) */
    pw(&s, PV_CMD(36 /* MEMORY_BARRIER */, 0, 1));
    pw(&s, 1 /* PIPE_BARRIER_MAPPED_BUFFER */);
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
    struct Words c = {w, 0, 14};
    pw(&c, PV_CMD(17 /* RESOURCE_COPY_REGION */, 0, 13));
    pw(&c, sn->id);
    pw(&c, 0);
    pw(&c, 0);
    pw(&c, 0);
    pw(&c, 0);
    pw(&c, fr->id);
    pw(&c, 0);
    pw(&c, 0);
    pw(&c, 0);
    pw(&c, 0);
    pw(&c, fr->p.width);
    pw(&c, fr->p.height);
    pw(&c, 1);
    return submitFenced(ctx, w, c.n) ? sn : NULL;
}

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
               (review 12-13, B L1); a moved bitmap is dropped without EndDMA, as above */
            if (s->offN && IMMU && (uint32)IMMU->GetPhysicalAddress(rows) != (uint32)s->offList[0].PhysicalAddress) {
                s->offN = 0;
                if (!base->dmaMovedTold) {
                    base->dmaMovedTold = 1;
                    LOG(0, "offscreen present: a window bitmap's pages moved (new mapping)\n");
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
                if (r->backing) {
                    header(req, CMD_RESOURCE_DETACH_BACKING, 0);
                    put32(req + HDR, r->id);
                    put32(req + HDR + 4, 0);
                    q[n++] = plainReq(req, HDR + 8);
                }
                q[n++] = attachReq(r->id, s->offList, s->offN);
                if (!base->noReadback) {
                    putTransfer(req, CMD_TRANSFER_FROM_HOST_3D, ctx, r->id, box->x, box->y, (uint32)w, (uint32)h, 0, bpr);
                    q[n++] = plainReq(req, HDR + 48);
                }
                header(req, CMD_RESOURCE_DETACH_BACKING, 0);
                put32(req + HDR, r->id);
                put32(req + HDR + 4, 0);
                q[n++] = plainReq(req, HDR + 8);
                if (r->backing) {
                    q[n++] = attachReq(r->id, r->dma, r->ndma);
                }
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
    int d = presentDirect(s, ctx, handle, box, rp, dx, dy);
    if (d == DIRECT_NO) {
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
    int d = presentDirect(s, ctx, handle, box, rp, dx, dy);
    if (d == DIRECT_NO) {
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

static int32 APICALL m_GetStatus(struct VividusIFace *Self, struct VGPUStatus *st) {
    if (st == NULL || st->structSize < sizeof(struct VGPUStatus)) {
        return VGPU_ERR_INVALID;
    }
    IExec->MutexObtain(base->mutex);
    reap();
    st->deviceStatus = base->common ? rd8(base->common + CC_STATUS) : 0;
    st->started = base->started;
    st->interrupts = base->irqCount;
    st->pollMode = base->pollMode;
    uint32 n = 0;
    for (struct Req *r = base->inFlight; r; r = r->next) {
        n++;
    }
    st->inFlight = n;
    n = 0;
    for (struct MinNode *m = base->sessions.mlh_Head; m->mln_Succ; m = m->mln_Succ) {
        n++;
    }
    st->sessions = n;
    st->contexts = __builtin_popcountll(base->ctxUsed);
    st->resources = base->numRes;
    st->commands = base->commands;
    st->hostErrors = base->hostErrors;
    st->lastHostError = base->lastHostError;
    st->lastFence = base->nextFence;
    st->doneFence = base->doneFence;
    st->leftoversRemoved = base->leftovers;
    st->irqNumber = base->irqNum;
    IExec->MutexRelease(base->mutex);
    return base->ready ? VGPU_OK : VGPU_ERR_NODEVICE;
}

/* 1.16: what this system uses (status tools). Nothing is started or changed here. */
static int32 APICALL m_GetFeatures(struct VividusIFace *Self, struct VGPUFeatures *f) {
    /* 1.21: callers built for 1.16-1.20 pass the smaller size; the new fields only when it covers them */
    if (f == NULL || f->structSize < VGPU_FEATURES_SIZE_116) {
        return VGPU_ERR_INVALID;
    }
    uint32 size = f->structSize;
    uint32 fill = size < sizeof(struct VGPUFeatures) ? size : sizeof(struct VGPUFeatures);
    uint8 *p = (uint8 *)f;
    for (uint32 i = 0; i < fill; i++) {
        p[i] = 0;
    }
    f->structSize = size;
    IExec->MutexObtain(base->mutex);
    f->device = base->ready;
    if (base->ready) {
        f->started = base->started;
        f->edid = base->edid;
        f->edidWhy = base->edid ? VGPU_WHY_NONE : VGPU_WHY_NOFEATURE;
        f->blob = base->blob;
        f->blobWhy = base->blob                                        ? VGPU_WHY_NONE
                     : !((base->offeredLo >> F_RESOURCE_BLOB) & 1)     ? VGPU_WHY_NOFEATURE
                     : base->hostmem == NULL                           ? VGPU_WHY_NOHOSTMEM
                                                                       : VGPU_WHY_NOFEATURE;
        f->ringReset = base->ringReset;
        f->ringResetWhy = base->ringReset ? VGPU_WHY_NONE : VGPU_WHY_NOFEATURE;
        f->interrupts = !base->pollMode;
        f->interruptsWhy = base->pollMode ? (base->pollWhy ? base->pollWhy : VGPU_WHY_SETTING) : VGPU_WHY_NONE;
        f->nudge = base->nudge;
        f->nudgeUs = base->nudgeUs;
        f->hostVisible = base->hostmem ? base->hostmemSize : 0;
        f->direct = !base->noDirect;
        f->directWhy = base->noDirect ? VGPU_WHY_SETTING : VGPU_WHY_NONE;
        f->offscreen = !base->noOffscreen;
        f->offscreenWhy = base->noOffscreen ? VGPU_WHY_SETTING : VGPU_WHY_NONE;
        if (base->gpuPresentWrong) {
            f->gpuPresentWhy = VGPU_WHY_TESTWRONG; /* 1.29: its check on the first frame */
        } else if (base->gpuPresentFailed) {
            f->gpuPresentWhy = VGPU_WHY_SETUPFAILED;
        } else if (base->noGpuPresent || base->noReadback || base->noOffscreen) {
            f->gpuPresentWhy = VGPU_WHY_SETTING;
        } else {
            f->gpuPresent = base->syncGpuPresent ? 2 : 1;
        }
        f->asyncPresent = !base->syncPresent;
        f->asyncPresentWhy = base->syncPresent ? VGPU_WHY_SETTING : VGPU_WHY_NONE;
    }
    f->presentsDirect = base->directPresents;
    f->presentsGpu = base->gpuPresents;
    f->presentsTransfer = base->offTransfers;
    f->presentsBoard = base->showBoard;
    f->presentsRam = base->showRam;
    f->presentsDropped = base->asyncDropped;
    f->presentsRefused = base->formatRefused;
    f->hostErrors = base->hostErrors;
    IExec->Forbid(); /* the driver writes its block under Forbid */
    f->chip = base->share.chip;
    if (fill >= VGPU_FEATURES_SIZE_121) {
        f->host2D = base->share.host2D;
        f->host2DOps = base->share.host2DOps;
        f->host2DRefused = base->share.host2DRefused;
    }
    if (fill >= VGPU_FEATURES_SIZE_124) {
        f->presentsDirectGpu = base->gpuDirect; /* 1.24 */
    }
    if (fill >= sizeof(struct VGPUFeatures)) {
        f->clutGpu = base->share.clutGpu; /* 1.25 */
        f->clutGpuWhy = base->share.clutGpuWhy;
        /* 1.26: vividus.chip 1.34 follows ENV:Vividus/GpuClut from its next update: what it uses
           from then on (a status tool right after a change would see the old way otherwise) */
        const struct VGPUChipInfo *c = &base->share.chip;
        if ((c->version > 1 || c->revision >= 34) && (f->clutGpu || f->clutGpuWhy == VGPU_WHY_SETTING)) {
            f->clutGpu = !base->share.clutCpu;
            f->clutGpuWhy = f->clutGpu ? VGPU_WHY_NONE : VGPU_WHY_SETTING;
        }
    }
    IExec->Permit();
    IExec->MutexRelease(base->mutex);
    return base->ready ? VGPU_OK : VGPU_ERR_NODEVICE;
}

/* ---- library ----------------------------------------------------------------------------- */

static uint32 APICALL m_Obtain(struct VividusIFace *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL m_Release(struct VividusIFace *Self) { return --Self->Data.RefCount; }

static const APTR main_vectors[] = {
    (APTR)m_Obtain,         (APTR)m_Release,        NULL,
    NULL,                   (APTR)m_OpenSession,    (APTR)m_CloseSession,
    (APTR)m_GetParam,       (APTR)m_GetCaps,        (APTR)m_CreateContext,
    (APTR)m_DestroyContext, (APTR)m_CreateResource, (APTR)m_DestroyResource,
    (APTR)m_MapResource,    (APTR)m_ResourceInfo,   (APTR)m_Submit,
    (APTR)m_TransferToHost, (APTR)m_TransferFromHost, (APTR)m_Wait,
    (APTR)m_WaitFence,      (APTR)m_PresentToRastPort, (APTR)m_GetStatus,
    (APTR)m_PresentToRastPortAsync, (APTR)m_PresentFinish,
    (APTR)m_CreateResourceOn, (APTR)m_SetScanout, (APTR)m_FlushResource,
    (APTR)m_GetDisplay, (APTR)m_GetDisplayShare, (APTR)m_CreateBlobBuffer, (APTR)m_MapBlob, (APTR)m_UnmapBlob,
    (APTR)m_FlushResourceAsync, (APTR)m_GetFeatures, (APTR)m_SetSessionOwner, (APTR)-1};

static uint32 APICALL lm_Obtain(struct LibraryManagerInterface *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL lm_Release(struct LibraryManagerInterface *Self) { return --Self->Data.RefCount; }

static void closeLibs(void) {
    if (IUtility) IExec->DropInterface((struct Interface *)IUtility);
    if (UtilityBase) IExec->CloseLibrary(UtilityBase);
    IUtility = NULL;
    UtilityBase = NULL;
    if (ILayers) IExec->DropInterface((struct Interface *)ILayers);
    if (LayersBase) IExec->CloseLibrary(LayersBase);
    if (IIntuition) IExec->DropInterface((struct Interface *)IIntuition);
    if (IntuitionBase) IExec->CloseLibrary(IntuitionBase);
    ILayers = NULL;
    LayersBase = NULL;
    IIntuition = NULL;
    IntuitionBase = NULL;
    if (ITimer) IExec->DropInterface((struct Interface *)ITimer);
    ITimer = NULL;
    if (IMMU) IExec->DropInterface((struct Interface *)IMMU);
    IMMU = NULL;
    if (IGraphics) IExec->DropInterface((struct Interface *)IGraphics);
    if (GfxBase) IExec->CloseLibrary(GfxBase);
    if (IPCI) IExec->DropInterface((struct Interface *)IPCI);
    if (ExpansionBase) IExec->CloseLibrary(ExpansionBase);
    if (IDOS) IExec->DropInterface((struct Interface *)IDOS);
    if (DOSBase) IExec->CloseLibrary(DOSBase);
    IGraphics = NULL;
    GfxBase = NULL;
    IPCI = NULL;
    ExpansionBase = NULL;
    IDOS = NULL;
    DOSBase = NULL;
}

static BPTR APICALL lm_Expunge(struct LibraryManagerInterface *Self) {
    BPTR seg = 0;
    if (base->lib.lib_OpenCnt == 0 && base->helper == NULL && base->setProc == NULL) {
        seg = base->seglist;
        IExec->Remove(&base->lib.lib_Node);
        IExec->MutexObtain(base->mutex);
        struct VGPUSession *s;
        while ((s = (struct VGPUSession *)IExec->GetHead((struct List *)&base->sessions)) != NULL) {
            closeSession(s, NULL); /* left open by a program that crashed */
        }
        reap();
        stopDevice();
        poolFreeAll();
        timersFree();
        IExec->MutexRelease(base->mutex);
        IExec->FreeSysObject(ASOT_MUTEX, base->mutex);
        IExec->FreeVec(base->res);
        closeLibs();
        IExec->DeleteLibrary(&base->lib);
    } else {
        base->lib.lib_Flags |= LIBF_DELEXP;
    }
    return seg;
}

static struct Library *APICALL lm_Open(struct LibraryManagerInterface *Self, uint32 version) {
    struct Library *lib = Self->Data.LibBase;
    lib->lib_OpenCnt++;
    lib->lib_Flags &= ~LIBF_DELEXP;
    return lib;
}

static BPTR APICALL lm_Close(struct LibraryManagerInterface *Self) {
    struct Library *lib = Self->Data.LibBase;
    lib->lib_OpenCnt--;
    if (lib->lib_OpenCnt == 0 && (lib->lib_Flags & LIBF_DELEXP)) {
        return lm_Expunge(Self);
    }
    return 0;
}

static const APTR lib_manager_vectors[] = {(APTR)lm_Obtain, (APTR)lm_Release, NULL,   NULL, (APTR)lm_Open,
                                           (APTR)lm_Close,  (APTR)lm_Expunge, NULL, (APTR)-1};

static const struct TagItem lib_managerTags[] = {{MIT_Name, (Tag) "__library"},
                                                 {MIT_VectorTable, (Tag)lib_manager_vectors},
                                                 {MIT_Version, 1},
                                                 {TAG_DONE, 0}};
static const struct TagItem main_Tags[] = {
    {MIT_Name, (Tag) "main"}, {MIT_VectorTable, (Tag)main_vectors}, {MIT_Version, 1}, {TAG_DONE, 0}};
static const CONST_APTR libInterfaces[] = {lib_managerTags, main_Tags, NULL};

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec) {
    IExec = iexec;
    /* As a Kickstart module the library's data survives a warm reboot (the Kickstart image in
       memory is started again, not loaded again): pointers from the earlier boot must not be
       taken for live ones (1.5: a stale ITimer crashed the warm boot) */
    IDOS = NULL;
    IPCI = NULL;
    IGraphics = NULL;
    ITimer = NULL;
    IMMU = NULL;
    IIntuition = NULL;
    ILayers = NULL;
    IntuitionBase = LayersBase = DOSBase = ExpansionBase = GfxBase = NULL;
    IUtility = NULL; /* 1.11: missed since 1.8: the first GL present after a warm reboot called */
    UtilityBase = NULL; /* CallHookPkt through the earlier boot's interface (ISI at 0) */
    IExec->DebugPrintF("[vividus.library] libInit %p\n", lib);
    base = (struct VGPUBase *)lib;
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Pri = 0;
    lib->lib_Node.ln_Name = (STRPTR)LIBNAME;
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = VERSION;
    lib->lib_Revision = REVISION;
    lib->lib_IdString = (STRPTR)VSTRING;
    base->seglist = seglist;
    IExec->NewMinList(&base->sessions);
    base->mutex = IExec->AllocSysObjectTags(ASOT_MUTEX, ASOMUTEX_Recursive, TRUE, TAG_DONE);
    base->share.dirty[2] = base->share.dirty[3] = -1; /* empty */
    base->noGpuPresent = 1; /* until a session reads ENV:Vividus/GpuPresent */
    base->res = IExec->AllocVecTags(MAX_RES * sizeof(struct Res *), AVT_ClearWithValue, 0, TAG_DONE);
    /* 1.5: only expansion.library (PCI) is needed to start; the rest is opened on first use
       (lateLibs), so the library also starts at boot from the Kickstart, before DOS */
    ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    IPCI = ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    if (!IPCI || !base->mutex || !base->res) {
        if (base->res) {
            IExec->FreeVec(base->res);
        }
        IExec->DebugPrintF("[vividus.library] init failed: pci %p mutex %p\n", IPCI, base->mutex);
        if (base->mutex) {
            IExec->FreeSysObject(ASOT_MUTEX, base->mutex);
        }
        closeLibs();
        return NULL;
    }
    lateLibs();
    return lib;
}

static const struct TagItem libCreateTags[] = {{CLT_DataSize, sizeof(struct VGPUBase)},
                                               {CLT_InitFunc, (Tag)libInit},
                                               {CLT_Interfaces, (Tag)libInterfaces},
                                               {TAG_DONE, 0}};

static const struct Resident lib_res __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&lib_res, (APTR)(&lib_res + 1), RTF_NATIVE | RTF_AUTOINIT, VERSION,
    NT_LIBRARY,    0, (STRPTR)LIBNAME, (STRPTR)VSTRING, (APTR)libCreateTags};

/* A library run as a program does nothing. */
int32 _start(void) { return RETURN_FAIL; }
