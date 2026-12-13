/* vividus.chip's -DVGC_HOSTCOPY (blit.c until chip 1.39; moved here in the 12-13 review's clean-up,
   D L15): large copies between board surfaces through a host texture. Measured 2026-11-25 as a
   loss and never built since; kept for reference only. It was called from the copy paths as
       if (!hostCopy(src, sbpr, dst, dbpr, w, h, bpp)) copyRect(...);
   with a noHostCopy field in struct VGC for comparisons. */

#if defined(VGC_HOSTCOPY) && !defined(VGC_DIRECTACCESS)
/* -DVGC_HOSTCOPY (measured 2026-11-25, a loss: kept for reference). Large copies on the host. One texture per pixel size has the whole board memory as its
   backing (one contiguous block, mapped once), so a copy between two board surfaces is two
   transfers: the source rows into the texture, the texture into the destination rows
   (offsets from the board's start). QEMU copies at native speed; the result is in board
   memory when the call returns (graphics.library may read it next). Overlapping copies
   (scrolls) are right: the first transfer completes before the second. Small copies stay
   on the CPU (a host round trip costs more). Measured on the host: a 1 MB copy takes ~2.7 ms
   this way against ~1.3 ms on the emulated CPU (the read back from the GPU into board memory,
   with its synchronisation, dominates); blits, scrolls and Seascape all slower. */
#define HOST_COPY_MIN (128 * 1024)
#define HOST_W 4096
#define HOST_H 2160
static uint32 hostTex[5];
static int hostOff;

static uint32 hostTexFor(struct VGC *v, uint32 bpp) {
    if (hostTex[bpp] == 0) {
        struct VGPUResourceParams p;
        memset(&p, 0, sizeof(p));
        p.target = PIPE_TEXTURE_2D;
        p.format = bpp == 4 ? VIRGL_FORMAT_X8R8G8B8_UNORM : bpp == 2 ? VIRGL_FORMAT_B5G6R5_UNORM : VIRGL_FORMAT_R8_UNORM;
        p.bind = VIRGL_BIND_SAMPLER_VIEW;
        p.width = HOST_W;
        p.height = HOST_H;
        p.depth = 1;
        p.arraySize = 1;
        uint32 handle = 0;
        if (v->IVGPU->CreateResourceOn(v->session, v->ctx, &p, v->mem, v->memSize, &handle) != VGPU_OK) {
            v->IExec->DebugPrintF("[vividus.chip] host copies: no %ld-byte texture, CPU only\n", (int32)bpp);
            hostOff = 1;
            return 0;
        }
        hostTex[bpp] = handle;
    }
    return hostTex[bpp];
}

static int hostCopy(const uint8 *src, uint32 sbpr, uint8 *dst, uint32 dbpr, uint32 w, uint32 h, uint32 bpp) {
    struct VGC *v = g_vgc;
    if (hostOff || v->noHostCopy || w * h * bpp < HOST_COPY_MIN || w > HOST_W || h > HOST_H ||
        (bpp != 1 && bpp != 2 && bpp != 4) || v->session == NULL) {
        return 0;
    }
    if (src < v->mem || dst < v->mem || src + (h - 1) * sbpr + w * bpp > v->mem + v->memSize ||
        dst + (h - 1) * dbpr + w * bpp > v->mem + v->memSize) {
        return 0;
    }
    uint32 tex = hostTexFor(v, bpp);
    if (tex == 0) {
        return 0;
    }
    struct VGPUBox box = {0, 0, 0, w, h, 1};
    if (v->IVGPU->TransferToHost(v->session, v->ctx, tex, &box, 0, sbpr, 0, (uint32)(src - v->mem)) != VGPU_OK ||
        v->IVGPU->TransferFromHost(v->session, v->ctx, tex, &box, 0, dbpr, 0, (uint32)(dst - v->mem)) != VGPU_OK ||
        v->IVGPU->Wait(v->session, tex, 2000) != VGPU_OK) {
        v->IExec->DebugPrintF("[vividus.chip] host copy failed: CPU from now on\n");
        hostOff = 1;
        return 0;
    }
    VGC_COUNT(20);
    return 1;
}
#endif
