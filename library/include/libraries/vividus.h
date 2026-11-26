/* Copyright 2026 the vividus.library authors. SPDX-License-Identifier: MIT (see library/LICENSE) */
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
       while presenting was set); the library signals it then */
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
};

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
    uint32 leftoversRemoved; /* contexts + resources of an earlier session removed at takeover */
    uint32 irqNumber;
};

struct VGPUSession; /* opaque */

#endif
