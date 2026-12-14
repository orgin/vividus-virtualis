/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
#ifndef INTERFACES_VIVIDUS_H
#define INTERFACES_VIVIDUS_H
/* vividus.library "main" interface, version 1. */
#include <exec/types.h>
#include <exec/exec.h>
#include <exec/interfaces.h>
#include <graphics/rastport.h>
#include <libraries/vividus.h>

struct VividusIFace {
    struct InterfaceData Data;

    uint32 APICALL (*Obtain)(struct VividusIFace *Self);
    uint32 APICALL (*Release)(struct VividusIFace *Self);
    void APICALL (*Expunge)(struct VividusIFace *Self);
    struct Interface *APICALL (*Clone)(struct VividusIFace *Self);

    /* A session owns contexts and resources; closing it destroys them. */
    int32 APICALL (*OpenSession)(struct VividusIFace *Self, struct VGPUSession **session);
    void APICALL (*CloseSession)(struct VividusIFace *Self, struct VGPUSession *session);

    int32 APICALL (*GetParam)(struct VividusIFace *Self, struct VGPUSession *s, uint32 param, uint64 *value);
    /* Copies up to size bytes of the capability set; *actual gets its full size. */
    int32 APICALL (*GetCaps)(struct VividusIFace *Self, struct VGPUSession *s, uint32 capset, uint32 version,
                             APTR buffer, uint32 size, uint32 *actual);

    int32 APICALL (*CreateContext)(struct VividusIFace *Self, struct VGPUSession *s, CONST_STRPTR name,
                                   uint32 *ctx);
    int32 APICALL (*DestroyContext)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx);

    /* Creates the host resource, allocates and attaches its backing, attaches it to ctx (if not 0). */
    int32 APICALL (*CreateResource)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                    const struct VGPUResourceParams *params, uint32 *handle);
    /* Waits until the resource is idle, then detaches and frees it. */
    int32 APICALL (*DestroyResource)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle);
    APTR APICALL (*MapResource)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle);
    int32 APICALL (*ResourceInfo)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle,
                                  struct VGPUResourceInfo *info);

    /* Sends a virgl command stream (little-endian words) with a fence; the resources in handles[]
       count as busy until the fence has signalled. Does not wait. */
    int32 APICALL (*Submit)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx, const uint32 *words,
                            uint32 numWords, const uint32 *handles, uint32 numHandles, uint64 *fence);
    /* Copy between the backing and the host resource (fenced, does not wait). */
    int32 APICALL (*TransferToHost)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx, uint32 handle,
                                    const struct VGPUBox *box, uint32 level, uint32 stride, uint32 layerStride,
                                    uint32 offset);
    int32 APICALL (*TransferFromHost)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                      uint32 handle, const struct VGPUBox *box, uint32 level, uint32 stride,
                                      uint32 layerStride, uint32 offset);
    /* Until the resource is idle. timeoutMs 0: only check (VGPU_ERR_BUSY), < 0: no limit. */
    int32 APICALL (*Wait)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle, int32 timeoutMs);
    int32 APICALL (*WaitFence)(struct VividusIFace *Self, struct VGPUSession *s, uint64 fence,
                               int32 timeoutMs);

    /* Presentation: reads box of the resource (a 2D render target in the format of the
       RastPort's bitmap) into video memory and blits it to the RastPort at dx, dy. */
    int32 APICALL (*PresentToRastPort)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                       uint32 handle, const struct VGPUBox *box, struct RastPort *rp, int32 dx,
                                       int32 dy);

    int32 APICALL (*GetStatus)(struct VividusIFace *Self, struct VGPUStatus *status);

    /* Since 1.3 (check the library's version before calling these):
       PresentToRastPortAsync is PresentToRastPort that returns once the commands are queued.
       The library blits the picture when the host has copied it, unless the window has gone
       away by then. A present still in flight in the same session is waited for first.
       PresentFinish waits until the session's last asynchronous present has been shown;
       CloseSession does that too. */
    int32 APICALL (*PresentToRastPortAsync)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                            uint32 handle, const struct VGPUBox *box, struct RastPort *rp,
                                            int32 dx, int32 dy);
    void APICALL (*PresentFinish)(struct VividusIFace *Self, struct VGPUSession *s);

    /* Since 1.5, for the display driver (vividus.chip):
       CreateResourceOn is CreateResource with the caller's memory as the backing (locked,
       not freed by the library; DestroyResource only detaches it); p->size is ignored.
       1.28: memory in a mapped blob (the host-visible memory) takes an id from a window of 64
       for the whole system, which a warm reboot's takeover always clears; beyond that
       VGPU_ERR_NOMEM.
       SetScanout shows box of the resource on the scanout (handle 0: scanout off). 1.27: the box
       must lie inside the resource, at most 8192 a side (else VGPU_ERR_INVALID).
       FlushResource tells the host that box of a displayed resource changed (1.27: cut to the
       resource).
       GetDisplay reads the host's size for the scanout and its EDID. */
    int32 APICALL (*CreateResourceOn)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx,
                                      const struct VGPUResourceParams *p, APTR memory, uint32 size,
                                      uint32 *handle);
    int32 APICALL (*SetScanout)(struct VividusIFace *Self, struct VGPUSession *s, uint32 scanout,
                                uint32 handle, const struct VGPUBox *box);
    int32 APICALL (*FlushResource)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle,
                                   const struct VGPUBox *box);
    int32 APICALL (*GetDisplay)(struct VividusIFace *Self, struct VGPUSession *s, uint32 scanout,
                                struct VGPUDisplay *display);
    /* 1.6: GetDisplayShare returns the library's struct VGPUDisplayShare (never NULL; it lives
       as long as the library). Presents to a window on the screen shown on scanout 0 update
       that part of the scanout themselves (and go straight into the screen where the screen
       does not composite). */
    struct VGPUDisplayShare *APICALL (*GetDisplayShare)(struct VividusIFace *Self);
    /* 1.9 (experimental): a buffer in the host's GPU-visible memory the CPU can map: needs QEMU's
       virtio-gpu-gl blob=true,hostmem=N. CreateBlobBuffer makes it in context ctx (bind:
       VIRGL_BIND_*, flags: VIRGL_RESOURCE_FLAG_MAP_PERSISTENT | _COHERENT); MapBlob maps it into
       the device's host-visible memory and returns the CPU address (mapInfo: the host's
       caching, 1 cached, 2 uncached, 3 write-combined); UnmapBlob undoes that (DestroyResource
       too). VGPU_ERR_INVALID / NULL when the device has no blob support.
       1.10: GetParam VGPU_PARAM_RESOURCE_BLOB is 1 with blob support, VGPU_PARAM_HOST_VISIBLE
       the size of the host-visible memory in bytes (0: none). A blob that backs resources
       (CreateResourceOn on its mapping) can only be unmapped or destroyed after them
       (VGPU_ERR_BUSY): unmapping it would stop QEMU's command queue. */
    int32 APICALL (*CreateBlobBuffer)(struct VividusIFace *Self, struct VGPUSession *s, uint32 ctx, uint32 size,
                                      uint32 bind, uint32 flags, uint32 *handle);
    APTR APICALL (*MapBlob)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle, uint32 *mapInfo);
    int32 APICALL (*UnmapBlob)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle);
    /* 1.13: FlushResourceAsync is FlushResource without waiting for the host's answer; task
       notify (if not NULL) gets sigmask when the host has answered (the flush is done). Not
       fenced (a fence costs the host a GL sync). A display driver keeps one in flight and
       paces the next one by how long the host took (the host's display updates share its
       time with GL). */
    int32 APICALL (*FlushResourceAsync)(struct VividusIFace *Self, struct VGPUSession *s, uint32 handle,
                                        const struct VGPUBox *box, struct Task *notify, uint32 sigmask);
    /* 1.16: GetFeatures fills f (f->structSize set by the caller) with what the library and the
       display driver use; VGPU_ERR_NODEVICE (f->device 0) without a usable virtio-gpu. */
    int32 APICALL (*GetFeatures)(struct VividusIFace *Self, struct VGPUFeatures *f);

    /* Since 1.29: the session's owner. OpenSession makes the calling task the owner; when the
       host's contexts run out, sessions whose owner process has ended (a program that crashed
       or quit without CloseSession) are closed to free theirs. A library that keeps one session
       for many programs (a mesa.library) passes owner NULL: the session is the library's and is
       never closed for it. Check the library's version (1.29) before calling. */
    void APICALL (*SetSessionOwner)(struct VividusIFace *Self, struct VGPUSession *s, struct Task *owner);
};

#endif
