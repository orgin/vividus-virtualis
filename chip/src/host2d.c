/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
/*
 * host2d.c -- the board's 2D functions done by the host CPU, when QEMU is Celeritas with its
 * accelerator device (-device celeritas-accel, version 2: include/celeritas_accel.h).
 *
 * The board memory is registered with the device once; each operation is then one register
 * write that QEMU does at once on the host, with plain C over the same memory, before the write
 * returns (no GPU, no fence, no transfer). The device draws exactly what blit.c and
 * composite.c draw on the guest CPU (Celeritas tests/celeritas-2d compares the two). Without
 * the device nothing changes: the GPU (from 128 KB, blob board memory) and the CPU as before.
 *
 * With host 2D on, copies and fills no longer go to the GPU: the host does every size, faster
 * than a GPU round trip, and the GPU stays free for GL. Composites too, except large ones while
 * GL frames are presented (a translucent inactive GL window, blended for every frame: the GPU
 * does it beside the guest CPU; on the host it took the guest's time, Seascape inactive 111 ->
 * 71 fps). Each call first waits for GPU work into board memory (GL presents and those
 * composites), as the CPU paths do.
 *
 * One request costs about 0.5 us (docs/celeritas_host2d_plan.md, phase 0); below these sizes
 * the guest CPU is as fast. Inverts, patterns and composites always go to the host.
 */
#include "vgc.h"
#include <proto/exec.h>
#include <proto/expansion.h>
#include <expansion/pci.h>
#include <interfaces/expansion.h>
#include "celeritas_accel.h"

extern struct ExecIFace *g_IExec;

#define H2D_COPY_MIN 64      /* bytes (smaller: a glyph's pieces, as fast on the guest CPU) */
#define H2D_FILL_MIN 1024    /* bytes */
#define H2D_TEMPLATE_MIN 128 /* pixels */
#define H2D_LINE_MIN 24      /* pixels */

static volatile uint32 *regs;

/* one request: a block on the caller's stack (within one page: the device's fast path) */
#ifdef VGC_OPSTATS
uint64 g_h2dTicks;
uint32 g_h2dCalls, g_h2dRefusedOps[8];
#endif
static BOOL run(uint32 *b) {
    b[CA_B_STATUS] = CA_REFUSED;
#ifdef VGC_OPSTATS
    uint32 t0 = vgc_Tb();
#endif
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_BLIT / 4] = (uint32)b;
    __asm__ volatile("sync" ::: "memory");
#ifdef VGC_OPSTATS
    g_h2dTicks += vgc_Tb() - t0;
    g_h2dCalls++;
    if (b[CA_B_STATUS] != CA_DONE) {
        g_h2dRefusedOps[b[CA_B_OP] & 7]++;
    }
#endif
    /* 1.19: the counters also in the share, for status tools (library 1.21: GetFeatures) */
    if (b[CA_B_STATUS] == CA_DONE) {
        g_vgc->h2dOps++;
        if (g_vgc->shareHost2D) {
            g_vgc->share->host2DOps = g_vgc->h2dOps;
        }
        return TRUE;
    }
    g_vgc->h2dRefused++;
    if (g_vgc->shareHost2D) {
        g_vgc->share->host2DRefused = g_vgc->h2dRefused;
    }
    return FALSE;
}

/* 1.38: cleared in words (the chip's byte memset took ~135 guest instructions per request;
   review 12-13, D L2) */
#define REQ(b)                                                                                                         \
    uint32 b[CA_B_WORDS] __attribute__((aligned(128)));                                                                \
    for (uint32 i_ = 0; i_ < CA_B_WORDS; i_++) {                                                                       \
        b[i_] = 0;                                                                                                     \
    }

static inline BOOL on(void) { return g_vgc && g_vgc->h2dOn; }

/* 1.35: a request's rectangle (n bytes per row, h rows) inside the registered board memory,
   checked as the device checks it, before the request goes out (defence in depth: the device's
   LINE check let a line write outside the region before Celeritas 7f777b5). Refused: the CPU path */
static BOOL inBoard(const uint8 *a, uint32 bpr, uint32 n, uint32 h) {
    const uint8 *m = (const uint8 *)g_vgc->mem;
    if (n == 0 || h == 0 || a < m) {
        return FALSE;
    }
    return (uint64)(uint32)(a - m) + (uint64)(h - 1) * bpr + n <= g_vgc->memSize;
}

void vgc_H2DInit(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    struct Library *expansion = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI = expansion ? (struct PCIIFace *)IExec->GetInterface(expansion, "pci", 1, NULL) : NULL;
    struct PCIDevice *dev =
        IPCI ? IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE) : NULL;
    if (dev == NULL) {
        return; /* not Celeritas (expansion.library stays open: harmless) */
    }
    if (!dev->Lock(PCI_LOCK_SHARED)) {
        IExec->DebugPrintF("[vividus.chip] host 2D: the Celeritas device is locked by another driver\n");
        return;
    }
    dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
    struct PCIResourceRange *rr = dev->GetResourceRange(0);
    volatile uint32 *r = NULL;
    if (rr) {
        r = (volatile uint32 *)rr->BaseAddress;
        dev->FreeResourceRange(rr);
    }
    if (r == NULL || r[CA_REG_MAGIC / 4] != CA_MAGIC || r[CA_REG_VERSION / 4] < 2 ||
        !(r[CA_REG_CAPS / 4] & CA_CAP_2D)) {
        IExec->DebugPrintF("[vividus.chip] host 2D: Celeritas device without 2D (version %ld)\n",
                           r ? (int32)r[CA_REG_VERSION / 4] : 0);
        dev->Unlock();
        return;
    }
    uint32 rg[CA_RG_WORDS] __attribute__((aligned(16)));
    rg[CA_RG_BASE] = (uint32)v->mem;
    rg[CA_RG_SIZE] = v->memSize;
    rg[CA_RG_STATUS] = CA_REFUSED;
    __asm__ volatile("sync" ::: "memory");
    r[CA_REG_REGION / 4] = (uint32)rg;
    __asm__ volatile("sync" ::: "memory");
    if (rg[CA_RG_STATUS] != CA_DONE) {
        IExec->DebugPrintF("[vividus.chip] host 2D: board memory %p (%ld MB) refused\n", v->mem, v->memSize >> 20);
        dev->Unlock();
        return;
    }
    regs = r;
    v->h2dOn = 1; /* gpu.c: no GPU copies and fills from now on; GPU composites only during GL presents */
    IExec->DebugPrintF("[vividus.chip] host 2D on (Celeritas): board memory %p, %ld MB\n", v->mem, v->memSize >> 20);
}

BOOL vgc_H2DFill(uint8 *p, uint32 bpr, uint32 w, uint32 h, uint32 bpp, uint32 color) {
    if (!on() || w * h * bpp < H2D_FILL_MIN || !inBoard(p, bpr, w * bpp, h)) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_FILL | bpp << 8;
    b[CA_B_DST] = (uint32)p, b[CA_B_DBPR] = bpr, b[CA_B_W] = w, b[CA_B_H] = h, b[CA_B_SRC] = color;
    vgc_GpuWait(g_vgc);
    return run(b);
}

BOOL vgc_H2DInvert(uint8 *p, uint32 bpr, uint32 w, uint32 h, uint32 bpp) {
    if (!on() || !inBoard(p, bpr, w * bpp, h)) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_INVERT | bpp << 8;
    b[CA_B_DST] = (uint32)p, b[CA_B_DBPR] = bpr, b[CA_B_W] = w, b[CA_B_H] = h;
    vgc_GpuWait(g_vgc);
    return run(b);
}

/* flags: CA_F_SAME (one surface), CA_F_UP (rows from the last), CA_F_BACK (bytes from the last) */
BOOL vgc_H2DCopy(const uint8 *s, uint32 sb, uint8 *d, uint32 db, uint32 w, uint32 h, uint32 bpp, uint32 op,
                 uint32 flags) {
    if (!on() || w * h * bpp < H2D_COPY_MIN || !inBoard(d, db, w * bpp, h) || !inBoard(s, sb, w * bpp, h)) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_COPY | bpp << 8 | flags << 16;
    b[CA_B_DST] = (uint32)d, b[CA_B_DBPR] = db, b[CA_B_W] = w, b[CA_B_H] = h;
    b[CA_B_SRC] = (uint32)s, b[CA_B_SBPR] = sb, b[CA_B_A] = op;
    vgc_GpuWait(g_vgc);
    return run(b);
}

BOOL vgc_H2DTemplate(uint8 *p, uint32 bpr, const uint8 *t, int32 tbpr, uint32 xo, uint32 dm, uint32 fg, uint32 bg,
                     uint32 w, uint32 h, uint32 bpp) {
    if (!on() || w * h < H2D_TEMPLATE_MIN || !inBoard(p, bpr, w * bpp, h)) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_TEMPLATE | bpp << 8;
    b[CA_B_DST] = (uint32)p, b[CA_B_DBPR] = bpr, b[CA_B_W] = w, b[CA_B_H] = h;
    b[CA_B_SRC] = (uint32)t, b[CA_B_SBPR] = (uint32)tbpr, b[CA_B_A] = fg, b[CA_B_B] = bg, b[CA_B_C] = xo,
    b[CA_B_D] = dm;
    /* (the caller in blit.c has waited for queued GPU work: 1.38, one wait per call) */
    return run(b);
}

BOOL vgc_H2DPattern(uint8 *p, uint32 bpr, const uint16 *pat, uint32 rows, uint32 xo, uint32 yo, uint32 dm, uint32 fg,
                    uint32 bg, uint32 w, uint32 h, uint32 bpp) {
    if (!on() || !inBoard(p, bpr, w * bpp, h)) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_PATTERN | bpp << 8;
    b[CA_B_DST] = (uint32)p, b[CA_B_DBPR] = bpr, b[CA_B_W] = w, b[CA_B_H] = h;
    b[CA_B_SRC] = (uint32)pat, b[CA_B_A] = fg, b[CA_B_B] = bg, b[CA_B_C] = (xo & 0xFFFF) | yo << 16,
    b[CA_B_D] = (dm & 0xFF) | rows << 8;
    /* (the caller in blit.c has waited for queued GPU work: 1.38, one wait per call) */
    return run(b);
}

/* box: min x, min y, max x, max y of the pixels drawn (for damage()) */
BOOL vgc_H2DLine(uint8 *base, uint32 bpr, const struct ChipLine *l, uint32 bpp, int32 *box) {
    /* the device checks the line's whole box; here only its first pixel (the box needs a walk
       of the line, which the device does on the host) */
    if (!on() || (uint32)l->Length + 1 < H2D_LINE_MIN || l->X < 0 || l->Y < 0 ||
        !inBoard(base + (uint32)l->Y * bpr + (uint32)l->X * bpp, bpr, bpp, 1)) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_LINE | bpp << 8;
    b[CA_B_DST] = (uint32)base, b[CA_B_DBPR] = bpr, b[CA_B_W] = 1, b[CA_B_H] = 1;
    b[CA_B_A] = l->FgPen, b[CA_B_B] = l->BgPen, b[CA_B_D] = l->DrawMode;
    b[CA_B_LX] = (uint16)l->X, b[CA_B_LY] = (uint16)l->Y, b[CA_B_LLEN] = l->Length;
    b[CA_B_LDX] = (uint16)l->dX, b[CA_B_LDY] = (uint16)l->dY, b[CA_B_LSD] = (uint16)l->sDelta;
    b[CA_B_LLD] = (uint16)l->lDelta, b[CA_B_LERR] = (uint16)l->twoSDminusLD;
    b[CA_B_LPTRN] = l->LinePtrn, b[CA_B_LSHIFT] = l->PatternShift, b[CA_B_LHORIZ] = l->Horizontal;
    /* (the caller in blit.c has waited for queued GPU work: 1.38, one wait per call) */
    if (!run(b)) {
        return FALSE;
    }
    box[0] = (int32)b[CA_B_BOX], box[1] = (int32)b[CA_B_BOX + 1], box[2] = (int32)b[CA_B_BOX + 2],
    box[3] = (int32)b[CA_B_BOX + 3];
    return TRUE;
}

/* slot 50's CPU kinds (composite.c cpuComposite): mode 4 required */
BOOL vgc_H2DComposite(uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp, uint32 w,
                      uint32 h, uint32 mode, uint32 a8) {
    if (!on() || !(mode & 4) || !inBoard(dst, dp, w * 4, h) || !inBoard(src, sp, w * 4, h) ||
        ((mode & 2) && !inBoard(msk, mp, w, h))) {
        return FALSE;
    }
    REQ(b);
    b[CA_B_OP] = CA_OP_COMPOSITE | 4 << 8;
    b[CA_B_DST] = (uint32)dst, b[CA_B_DBPR] = dp, b[CA_B_W] = w, b[CA_B_H] = h;
    b[CA_B_SRC] = (uint32)src, b[CA_B_SBPR] = sp, b[CA_B_A] = (uint32)msk, b[CA_B_B] = mp,
    b[CA_B_C] = (mode & 7) | (a8 & 0xFF) << 8;
    vgc_GpuWait(g_vgc);
    return run(b);
}
