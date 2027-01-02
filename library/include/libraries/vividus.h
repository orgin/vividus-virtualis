/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
#ifndef LIBRARIES_VIVIDUS_H
#define LIBRARIES_VIVIDUS_H
/*
 * vividus.library: QEMU's virtio-gpu (virgl, 3D) for AmigaOS 4.
 *
 * The interface follows the Linux virtio-gpu DRM interface that Mesa's virgl winsys uses
 * (GETPARAM, GET_CAPS, CONTEXT_INIT, RESOURCE_CREATE, MAP, RESOURCE_INFO, EXECBUFFER,
 * TRANSFER_TO_HOST, TRANSFER_FROM_HOST, WAIT), so that winsys ports with few changes.
 *
 * Byte order: everything the host reads is little-endian. Command streams given to Submit()
 * must already be little-endian words; resource contents (MapResource) are what the host sees.
 */
#include <exec/types.h>

#define VIVIDUS_NAME "vividus.library"
#define VIVIDUS_VERSION 1

/* Results of all methods: 0 is success. */
#define VGPU_OK 0
#define VGPU_ERR_NODEVICE 1   /* no virtio-gpu, or it has no 3D (start QEMU with virtio-gpu-gl-pci) */
#define VGPU_ERR_NOMEM 2
#define VGPU_ERR_INVALID 3    /* bad argument, unknown handle, not your session's object */
#define VGPU_ERR_HOST 4       /* the host answered with an error (VGPU_GetStatus: lastHostError) */
#define VGPU_ERR_BUSY 5       /* Wait() with timeout 0: still in use */
#define VGPU_ERR_TIMEOUT 6
#define VGPU_ERR_FORMAT 7     /* presentation: the resource's format does not match the bitmap */

/* GetParam(): the Linux VIRTGPU_PARAM_* numbers */
#define VGPU_PARAM_3D_FEATURES 1
#define VGPU_PARAM_CAPSET_QUERY_FIX 2
#define VGPU_PARAM_RESOURCE_BLOB 3
#define VGPU_PARAM_HOST_VISIBLE 4
#define VGPU_PARAM_CROSS_DEVICE 5
#define VGPU_PARAM_CONTEXT_INIT 6
#define VGPU_PARAM_SUPPORTED_CAPSET_IDS 7

/* Capability sets */
#define VGPU_CAPSET_VIRGL 1
#define VGPU_CAPSET_VIRGL2 2

/* A resource, as in virtio_gpu_resource_create_3d plus the backing size (Linux
   drm_virtgpu_resource_create). size 0: no backing (host-only resource). */
struct VGPUResourceParams {
    uint32 target;     /* PIPE_BUFFER 0, PIPE_TEXTURE_2D 2, ... */
    uint32 format;     /* VIRGL_FORMAT_* */
    uint32 bind;       /* VIRGL_BIND_* */
    uint32 width, height, depth;
    uint32 arraySize, lastLevel, nrSamples;
    uint32 flags;
    uint32 size;       /* backing size in bytes */
};

struct VGPUResourceInfo {
    uint32 handle;     /* also the host's resource id */
    uint32 size;       /* backing size */
    APTR backing;      /* CPU address of the backing (as MapResource) */
};

struct VGPUBox {
    uint32 x, y, z, w, h, d;
};

/* 1.5: GetDisplay() (for the display driver) */
struct VGPUDisplay {
    uint32 width, height;   /* the host's size for the scanout (0 if unknown) */
    uint32 enabled;         /* the scanout is enabled */
    uint32 edidSize;        /* bytes in edid (0: the host gives none) */
    uint8 edid[1024];
};

/* 1.16: why something is off (VGPUFeatures, VGPUChipInfo) */
#define VGPU_WHY_NONE 0
#define VGPU_WHY_SETTING 1       /* turned off in ENV:Vividus/ */
#define VGPU_WHY_NOINTSERVER 2   /* the interrupt server could not be added */
#define VGPU_WHY_NOFEATURE 3     /* the device does not offer it (QEMU's options) */
#define VGPU_WHY_NOHOSTMEM 4     /* the device has no host-visible memory (QEMU without hostmem=) */
#define VGPU_WHY_HOSTMEMSMALL 5  /* host-visible memory under 16 MB */
#define VGPU_WHY_NOMAP 6         /* the host-visible memory could not be mapped */
#define VGPU_WHY_OLDLIBRARY 7    /* vividus.library is too old for it */
#define VGPU_WHY_NOBLOBBOARD 8   /* board memory is not in host memory */
#define VGPU_WHY_SMALLBOARD 9    /* board memory under 64 MB */
#define VGPU_WHY_NOCOMPUTE 10    /* the host has no compute shaders */
#define VGPU_WHY_NOMEM 11        /* out of memory */
#define VGPU_WHY_TESTWRONG 12    /* the self-test gave wrong results */
#define VGPU_WHY_TESTFAILED 13   /* the self-test did not finish */
#define VGPU_WHY_NOTASK 14       /* a task could not be started */
#define VGPU_WHY_SETUPFAILED 15  /* the host refused the set-up */
#define VGPU_WHY_GPU2DOFF 16     /* needs the GPU's 2D, which is off */
#define VGPU_WHY_SLOWHOSTMEM 17  /* 1.29: the host memory reads far slower than RAM (vividus.chip 1.37) */

/* 1.16: the display driver's decisions (vividus.chip 1.12 or newer writes them into
   VGPUDisplayShare.chip; GetFeatures copies them). version 0: no such driver has started. */
#define VGPU_BOARDMEM_HOST 1     /* in the device's host-visible memory (blob) */
#define VGPU_BOARDMEM_RAM 2      /* in locked RAM */
struct VGPUChipInfo {
    uint32 version, revision;           /* vividus.chip's */
    uint32 boardMemory, boardMemoryWhy; /* VGPU_BOARDMEM_*; why not in host memory */
    uint32 boardMemorySize;             /* bytes */
    uint32 gpu2D, gpu2DWhy;             /* 1: large copies and fills on the host GPU */
    uint32 gpuComposite, gpuCompositeWhy; /* 1: the compositor's blending on the host GPU */
    uint32 asyncUpdates;                /* 1: screen updates without waiting for the host */
    uint32 composeHooks, composeHooksWhy; /* 1: composited windows are uploaded as they change */
};

/* 1.6: GetDisplayShare() (for the display driver): state the library shares with it */
struct VGPUDisplayShare {
    /* the task inside a direct present (PresentToRastPort straight into the screen) while it
       holds the screen bitmap's lock: the driver's WaitBlitter call from that task is the
       library's own, and the library has already shown what it wrote */
    struct Task *volatile presenting;
    volatile uint32 directPresents;
    /* set by the display driver: its soft pointer's rectangle (display coordinates: MinX, MinY,
       MaxX, MaxY), which a direct present must not write under; NULL: no soft pointer */
    const WORD *volatile pointerRect;
    /* 1.7: a rectangle of scanout 0 (MinX, MinY, MaxX, MaxY; empty while MaxX < MinX) that the
       library's presents changed and the driver has not shown yet: the library adds to it, the
       driver takes it (both under Forbid) and shows it with its next update, so the display
       is updated at the driver's pace, not once per GL frame */
    volatile WORD dirty[4];
    /* 1.7, set by the driver: its update task waits for a present to end (its update fell
       while presenting was set; vividus.chip 1.41 also with no present running, when it found
       nothing new on a full-screen program's screen); the library signals it then */
    struct Task *volatile driverTask;
    volatile uint32 driverSignal;
    volatile uint32 driverWaiting;
    /* 1.12: GL frames written into windows' off-screen bitmaps by the host GPU without waiting
       (by default; ENV:Vividus/GpuPresent 0 off, 2 waiting): the fence of the latest such present (read and written
       under Forbid) and a serial that changes with it. Whoever reads or frees board memory
       waits for presentFence first. The library presents this way only while the driver has
       set driverWaitsPresents (it waits in its WaitBlitter and FreeCardMem). */
    volatile uint32 presentSerial;
    uint64 presentFence;
    volatile uint32 driverWaitsPresents;
    /* 1.16: written by the driver (only with library 1.16 or newer: older shares end above) */
    struct VGPUChipInfo chip;
    /* 1.20: every task inside a present (presenting holds one of them, for older drivers), as
       (uint32)task, with bit 0 set when the task blits the picture through graphics.library: its
       WaitBlitter calls are not drawing to upload, but must still wait for the driver's own GPU
       work; 0: free slot. Written under Forbid by the library. */
    volatile uint32 presenters[4];
    /* 1.21: written by the driver (only with library 1.21 or newer: older shares end above):
       host2D 1 while its 2D functions and window blends are drawn by the host CPU (vividus.chip
       1.19 on Celeritas with its accelerator device, "host 2D"), and the requests it sent there
       since start-up: done, and refused (those were drawn by the AmigaOS CPU) */
    volatile uint32 host2D, host2DOps, host2DRefused;
    /* 1.22: written by the driver (only with library 1.22 or newer): how often it sends its
       screen to the host, in microseconds a picture (0: not known). The library makes the
       compositor's copies of GL windows at most about that often. */
    volatile uint32 refreshUs;
    /* 1.25: written by the driver (only with library 1.25 or newer): clutGpu 1 while its 8-bit
       screens are drawn by the host GPU from their bytes and palette (vividus.chip 1.31), else
       the CPU converts them (clutGpuWhy: VGPU_WHY_*; vividus.chip 1.34: VGPU_WHY_SETTING when
       clutCpu below turned it off) */
    volatile uint32 clutGpu, clutGpuWhy;
    /* 1.26: written by the library (the driver reads it only with library 1.26 or newer):
       1 when ENV:Vividus/GpuClut is 0: the driver converts 8-bit screens on the AmigaOS CPU
       even where the host GPU could draw them (vividus.chip 1.34 switches a shown 8-bit screen
       at its next update). The library reads the variable at each new scanout, when it
       changes (SetEnv, UnSetEnv) and at each OpenSession. */
    volatile uint32 clutCpu;
    /* 1.28: written by the library (the driver reads it only with library 1.28 or newer): changes
       at every present's begin and end. presenting set while this stays the same for long means
       the presenting task died inside its present (a crash: the Grim Reaper suspends it); the
       driver then stops putting its screen updates off for it (vividus.chip 1.36). */
    volatile uint32 presentingSerial;
    /* 1.34: written by the driver (only with library 1.34 or newer): 1 while it makes a screen
       update, from before its look at presenting until the update's flush is queued. A present
       straight into the screen takes the soft pointer off it, so it waits until the host has
       shown such an update (vividus.chip 1.40). */
    volatile uint32 updating;
};

/* 1.16: GetFeatures(): what the library uses on this system and why not where something is
   off, its present counters since it started, and the display driver's decisions (for status
   tools such as vividusprobe). Settings as of the last OpenSession. */
struct VGPUFeatures {
    uint32 structSize;          /* set by the caller: sizeof(struct VGPUFeatures) */
    uint32 device;              /* 1: the virtio-gpu runs (else GetFeatures returns VGPU_ERR_NODEVICE) */
    uint32 started;             /* as VGPUStatus */
    uint32 edid, edidWhy;       /* EDID negotiated */
    uint32 blob, blobWhy;       /* RESOURCE_BLOB negotiated, with host-visible memory */
    uint32 ringReset, ringResetWhy; /* RING_RESET: a warm reboot takes the device over live */
    uint32 interrupts, interruptsWhy; /* 0: polling */
    uint32 nudge, nudgeUs;      /* the queue is notified again while waiting, every nudgeUs */
    uint64 hostVisible;         /* bytes of host-visible memory (0: none) */
    uint32 direct, directWhy;   /* presents straight into vividus.chip's screen allowed */
    uint32 offscreen, offscreenWhy; /* presents into composited windows' bitmaps allowed */
    uint32 gpuPresent, gpuPresentWhy; /* 1: the host GPU writes frames into board-memory bitmaps
                                         (without waiting where the driver waits), 2: waiting */
    uint32 asyncPresent, asyncPresentWhy; /* PresentToRastPortAsync returns before the blit */
    /* GL frames presented since the library started, by the way they went */
    uint32 presentsDirect;      /* straight into the screen */
    uint32 presentsGpu;         /* written by the host GPU into a window's bitmap */
    uint32 presentsTransfer;    /* copied by the host into a window's bitmap */
    uint32 presentsBoard;       /* copied into a bitmap on the board, then blitted */
    uint32 presentsRam;         /* copied into RAM, then WritePixelArray */
    uint32 presentsDropped;     /* asynchronous ones whose window had gone */
    uint32 presentsRefused;     /* VGPU_ERR_FORMAT (the caller converts them) */
    uint32 hostErrors;
    struct VGPUChipInfo chip;   /* chip.version 0: no vividus.chip 1.12 or newer */
    /* 1.21 (filled only when structSize covers them; 1.16-1.20 sized callers still work):
       host2D 1: vividus.chip's copies, fills and window blends are drawn by the host CPU
       (Celeritas host 2D); only its large blends while GL frames are presented stay on the host
       GPU (chip.gpuComposite). Its requests there since start-up: done, and refused (drawn by the
       AmigaOS CPU instead). */
    uint32 host2D, host2DOps, host2DRefused;
    /* 1.24 (filled only when structSize covers it): of presentsDirect, those written into the
       screen by the host GPU (blob board memory) instead of copied by the host */
    uint32 presentsDirectGpu;
    /* 1.25 (filled only when structSize covers them): vividus.chip's 8-bit screens drawn by the
       host GPU (1, vividus.chip 1.31 or newer) or converted by the AmigaOS CPU (0, why;
       1.26: VGPU_WHY_SETTING when ENV:Vividus/GpuClut is 0, with vividus.chip 1.34 or newer) */
    uint32 clutGpu, clutGpuWhy;
};
#define VGPU_FEATURES_SIZE_116 __builtin_offsetof(struct VGPUFeatures, host2D) /* 1.16-1.20 callers */
#define VGPU_FEATURES_SIZE_121 __builtin_offsetof(struct VGPUFeatures, presentsDirectGpu) /* 1.21-1.23 callers */
#define VGPU_FEATURES_SIZE_124 __builtin_offsetof(struct VGPUFeatures, clutGpu) /* 1.24 callers */

/* GetStatus(): for tests and tools */
struct VGPUStatus {
    uint32 structSize;      /* set by the caller: sizeof(struct VGPUStatus) */
    uint32 deviceStatus;    /* virtio status register */
    uint32 started;         /* 1 fresh start, 2 taken over from a live device, 3 reset first */
    uint32 interrupts;      /* interrupts seen */
    uint32 pollMode;        /* 1: no interrupts (ENV:Vividus/Poll) */
    uint32 inFlight;        /* requests sent, not answered */
    uint32 sessions, contexts, resources;
    uint32 commands;        /* commands sent in total */
    uint32 hostErrors;
    uint32 lastHostError;   /* response type of the last error */
    uint64 lastFence, doneFence;
    uint32 leftoversRemoved; /* resources of an earlier session removed at takeover (before 1.20 also 64 for the contexts) */
    uint32 irqNumber;
};

struct VGPUSession; /* opaque */

#endif
