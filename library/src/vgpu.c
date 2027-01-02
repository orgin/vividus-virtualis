/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/*
 * vividus.library: QEMU's virtio-gpu with virgl (3D) for AmigaOS 4.
 *
 * Built without a C library (-nostdlib): own memset/memcpy/strlen below.
 *
 * Layout (1.31: one file per topic, all included below the state, in this order):
 *   vgpu.c             definitions, the state, status and features, the library's start-up
 *   vgpu_queue.c       the control queue: requests with descriptor chains from DMA lists,
 *                      interrupts, waits, batches
 *   vgpu_device.c      PCI, the BAR5 fix, virtio start-up or takeover of a live device, settings
 *   vgpu_objects.c     host objects: resources, backings, contexts
 *   vgpu_methods.c     the interface: sessions, resources, scanout, blob buffers, Submit, transfers
 *   vgpu_present.c     presents through a bitmap, presenting tasks, the helper task
 *   vgpu_direct.c      the direct present into the screen
 *   vgpu_gpupresent.c  GL frames into blob board memory by the host GPU
 *   vgpu_offscreen.c   the off-screen present and the PresentToRastPort calls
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
#include <graphics/view.h>
#include <interfaces/timer.h>
#include <interfaces/utility.h>
#include <interfaces/vividus.h>
#include <private/virgl_stream.h> /* 1.31: the virgl command stream (GPU present) */
#include "vividus_rev.h"

#define LIBNAME VIVIDUS_NAME

struct ExecIFace *IExec;
static struct DOSIFace *IDOS;
static struct PCIIFace *IPCI;
static struct GraphicsIFace *IGraphics;
static struct TimerIFace *ITimer;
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
    uint32 scan;  /* 1.34: an update of scanout 0 (counted in scanFlight until the host has answered) */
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
    uint32 cview, csurf; /* 1.36: attached to the session's 8-bit context, with a sampler view / a surface (vgpu_clut.c) */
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
    struct ClutPres *clut;    /* 1.36: presents to 8-bit screens (NULL: none yet) */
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
    int dmaPhysTold;           /* 1.32: presentOffscreen found no physical address for the rows (logged once) */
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
    int ramOnly;     /* ENV:Vividus/PresentRam=1 (tests; 1.36): the 1.5 present through RAM, as on boards without bitmap locks */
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
    /* 1.9: the device's host-visible memory (QEMU hostmem=, virtio shared memory
       region 1), where MapBlob maps blob resources; blob: RESOURCE_BLOB negotiated */
    uint8 *hostmem;
    uint32 hostmemSize, blob, nextBlobId;
    uint32 mapsUsed;
    struct { uint32 off, size; } maps[64]; /* mapped ranges, sorted by offset */
    uint32 offPresents;
    uint32 directPresents, directFallbacks;
    /* 1.34: the driver's updates of scanout 0 (FlushResourceAsync) the host has not answered yet;
       changed with interrupts off. Presents into the screen wait for them (waitScanShown); scanLate: how
       many gave up waiting */
    volatile int32 scanFlight;
    uint32 scanLate;
    /* 1.16: for GetFeatures */
    uint32 pollWhy;            /* why pollMode: VGPU_WHY_SETTING or _NOINTSERVER */
    uint32 offeredLo, offeredHi; /* the device's feature bits */
    uint32 ringReset;          /* RING_RESET negotiated */
    uint32 gpuPresentFailed;   /* the GPU present's set-up failed (until one works) */
    uint32 offTransfers, showBoard, showRam, formatRefused;
    uint32 clutPresents;       /* 1.36: frames turned into pens for 8-bit screens */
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

/* 1.31: the rest of the library, by topic (review 12-13, D L15). Each file is included here, in
   this order: one translation unit, so every function and the state stay static and the code
   is the same as when it was one file. */
#include "vgpu_queue.c"
#include "vgpu_device.c"
#include "vgpu_objects.c"
#include "vgpu_methods.c"
#include "vgpu_present.c"
#include "vgpu_direct.c"
#include "vgpu_gpupresent.c"
#include "vgpu_clut.c"
#include "vgpu_offscreen.c"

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
