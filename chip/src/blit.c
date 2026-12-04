/*
 * blit.c -- board memory (AllocCardMem/FreeCardMem) and the 2D drawing functions, all on the
 * CPU over board memory. Colours arrive already in the destination's pixel format. In the
 * blitter regime (the default) graphics.library draws through them: each reports the
 * rectangle it changed on the visible screen (damage()) for the flush task's next update.
 * All of them draw exactly what graphics.library's own code draws: tools/gfxtest record /
 * compare, at 8, 16 and 32 bits.
 *
 * Contracts worth knowing:
 *  - DrawMode carries extra high bits: test bits, never compare for equality.
 *  - BlitRectNoMaskComplete gets either a minterm byte (> 0x0F: use the high nibble, the
 *    truth table for A=1) or a bare 4-bit operation (screen dragging sends 0x0C).
 */
#include "vgc.h"
#include <proto/exec.h>
#include "celeritas_accel.h"

extern struct ExecIFace *g_IExec;

/* ---- board memory: first fit, blocks sorted by offset ---- */

APTR vgc_AllocCardMem(struct BoardInfo *bi, ULONG size, BOOL force, BOOL nocache) {
    (void)bi;
    (void)force;
    (void)nocache;
    struct VGC *v = g_vgc;
    if (size == 0) {
        return NULL;
    }
    size = (size + 63) & ~63U;
    APTR result = NULL;
    g_IExec->MutexObtain(v->allocLock);
    if (v->numAllocs < MAX_ALLOCS) {
        uint32 at = 0, i = 0;
        for (; i < v->numAllocs; i++) {
            if (v->allocs[i].off - at >= size) {
                break;
            }
            at = (v->allocs[i].off + v->allocs[i].size + 63) & ~63U;
        }
        if (at + size <= v->allocSize) { /* above: gpu.c's scratch area */
            for (uint32 j = v->numAllocs; j > i; j--) {
                v->allocs[j] = v->allocs[j - 1];
            }
            v->allocs[i].off = at;
            v->allocs[i].size = size;
            v->numAllocs++;
            result = v->mem + at;
        }
    } else {
        static int told;
        if (!told++) {
            g_IExec->DebugPrintF("[vividus.chip] board memory: all %ld slots used\n", (int32)MAX_ALLOCS);
        }
    }
    g_IExec->MutexRelease(v->allocLock);
    return result;
}

BOOL vgc_FreeCardMem(struct BoardInfo *bi, APTR mem) {
    (void)bi;
    struct VGC *v = g_vgc;
    BOOL ok = FALSE;
    vgc_GpuWait(v); /* a queued GPU copy may still write the block */
    uint32 off = (uint8 *)mem - v->mem;
    g_IExec->MutexObtain(v->allocLock);
    for (uint32 i = 0; i < v->numAllocs; i++) {
        if (v->allocs[i].off == off) {
            for (uint32 j = i; j + 1 < v->numAllocs; j++) {
                v->allocs[j] = v->allocs[j + 1];
            }
            v->numAllocs--;
            ok = TRUE;
            break;
        }
    }
    g_IExec->MutexRelease(v->allocLock);
    return ok;
}

/* ---- pixel helpers ---- */

static void damage(const void *mem, uint32 bpr, int32 x, int32 y, uint32 w, uint32 h, uint32 bpp);
/* 1.17: for slot 50 (composite.c) */
void vgc_Damage(const void *mem, uint32 bpr, int32 x, int32 y, uint32 w, uint32 h, uint32 bpp) {
    damage(mem, bpr, x, y, w, h, bpp);
}

static inline uint32 bppOf(RGBFTYPE f) { return vgc_Bpp(f); }

/* A 2D function changed w x h pixels at x,y of the surface at mem (bytes per row bpr):
   on the visible screen, that rectangle goes to the next update; elsewhere in board memory
   (off-screen bitmaps) nothing, unless it overlaps the visible rows (then a full update). */
static void damage(const void *mem, uint32 bpr, int32 x, int32 y, uint32 w, uint32 h, uint32 bpp) {
    struct VGC *v = g_vgc;
    const uint8 *src = v->scanSrc;
    if (src == NULL || bpr == 0 || bpp == 0) {
        vgc_Signal();
        return;
    }
    const uint8 *first = (const uint8 *)mem + (int32)y * (int32)bpr + x * (int32)bpp;
    const uint8 *end = first + (h - 1) * bpr + w * bpp;
    const uint8 *scanEnd = src + (v->scanH - 1) * v->scanBpr + v->scanW * bpp;
    if (end <= src || first >= scanEnd) {
        return; /* not on the visible screen */
    }
    if (bpr != v->scanBpr) {
        vgc_Signal(); /* overlaps the screen in another layout: whole screen */
        return;
    }
    int32 off = (int32)(first - src);
    int32 sy = off >= 0 ? off / (int32)bpr : -((-off + (int32)bpr - 1) / (int32)bpr);
    int32 sx = (off - sy * (int32)bpr) / (int32)bpp;
    WORD r[4] = {(WORD)sx, (WORD)sy, (WORD)(sx + (int32)w - 1), (WORD)(sy + (int32)h - 1)};
    v->IExec->Forbid();
    WORD *d = v->drawDirty;
    if (d[2] < d[0]) {
        d[0] = r[0], d[1] = r[1], d[2] = r[2], d[3] = r[3];
    } else {
        d[0] = r[0] < d[0] ? r[0] : d[0];
        d[1] = r[1] < d[1] ? r[1] : d[1];
        d[2] = r[2] > d[2] ? r[2] : d[2];
        d[3] = r[3] > d[3] ? r[3] : d[3];
    }
    v->IExec->Permit();
}

static inline void putPixel(uint8 *p, uint32 bpp, uint32 c) {
    if (bpp == 4) {
        *(uint32 *)p = c;
    } else if (bpp == 2) {
        *(uint16 *)p = (uint16)c;
    } else if (bpp == 1) {
        *p = (uint8)c;
    } else { /* 3 */
        p[0] = (uint8)(c >> 16);
        p[1] = (uint8)(c >> 8);
        p[2] = (uint8)c;
    }
}

static inline void xorPixel(uint8 *p, uint32 bpp) {
    for (uint32 i = 0; i < bpp; i++) {
        p[i] ^= 0xFF;
    }
}

/* n words of c from q (4-aligned), in doubles (stfd: 8 bytes per instruction; see copyUp) */
static void fillWords(uint32 *q, uint32 n, uint32 c) {
    union {
        uint32 w[2];
        double d;
    } u;
    u.w[0] = u.w[1] = c;
    double v = u.d, *d = (double *)q;
    uint32 m = n >> 1;
    for (; m >= 8; m -= 8, d += 8) {
        d[0] = v, d[1] = v, d[2] = v, d[3] = v, d[4] = v, d[5] = v, d[6] = v, d[7] = v;
    }
    while (m--) {
        *d++ = v;
    }
    if (n & 1) {
        *(uint32 *)d = c;
    }
}

static void fillRow(uint8 *p, uint32 w, uint32 bpp, uint32 c) {
    if (bpp == 2 && !((uint32)p & 2) && w >= 2) { /* two pixels per word */
        c = (c & 0xFFFF) | (c << 16);
        fillWords((uint32 *)p, w >> 1, c);
        if (w & 1) {
            *(uint16 *)(p + (w & ~1U) * 2) = (uint16)c;
        }
    } else if (bpp == 4) {
        fillWords((uint32 *)p, w, c);
    } else if (bpp == 2) {
        uint16 *q = (uint16 *)p;
        while (w--) {
            *q++ = (uint16)c;
        }
    } else if (bpp == 1 && w >= 96) {
        /* 1.29: four pixels per word, in doubles (tools/copybench2: a 640x400 fill 265 -> 93 us
           under QEMU, 1100x16 18 -> 5.7 us); byte stores are as fast up to ~70 bytes, so
           narrower rows stay bytes */
        c = (c & 0xFF) * 0x01010101u;
        while ((uint32)p & 3) {
            *p++ = (uint8)c;
            w--;
        }
        fillWords((uint32 *)p, w >> 2, c);
        p += w & ~3U;
        for (w &= 3; w; w--) {
            *p++ = (uint8)c;
        }
    } else if (bpp == 1) {
        memset(p, (int)(c & 0xFF), w);
    } else {
        for (; w; w--, p += bpp) {
            putPixel(p, bpp, c);
        }
    }
}

/* ---- drawing functions ---- */

static void FillRect(struct BoardInfo *bi, struct RenderInfoChip *ri, WORD x, WORD y, UWORD w, UWORD h, ULONG color,
                     UBYTE mask, RGBFTYPE format) {
    VGC_COUNT(0);
    (void)bi;
    (void)mask;
    if (!ri || !ri->Memory || !w || !h) {
        return;
    }
    uint32 bpp = bppOf(format), bpr = ri->BytesPerRow;
    uint8 *p = (uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp;
    if (vgc_GpuFill(g_vgc, p, bpr, (uint32)w * bpp, h, bpp, color, 0xC) || vgc_H2DFill(p, bpr, w, h, bpp, color)) {
        damage(ri->Memory, bpr, x, y, w, h, bpp);
        return;
    }
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    for (UWORD r = 0; r < h; r++, p += bpr) {
        fillRow(p, w, bpp, color);
    }
    damage(ri->Memory, bpr, x, y, w, h, bpp);
}

static void InvertRect(struct BoardInfo *bi, struct RenderInfoChip *ri, WORD x, WORD y, UWORD w, UWORD h, UBYTE mask,
                       RGBFTYPE format) {
    VGC_COUNT(1);
    (void)bi;
    (void)mask;
    if (!ri || !ri->Memory || !w || !h) {
        return;
    }
    uint32 bpp = bppOf(format), bpr = ri->BytesPerRow, n = (uint32)w * bpp;
    uint8 *p = (uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp;
    if (vgc_GpuFill(g_vgc, p, bpr, n, h, bpp, 0, 0x5) /* op 0x5: ~D */ || vgc_H2DInvert(p, bpr, w, h, bpp)) {
        damage(ri->Memory, bpr, x, y, w, h, bpp);
        return;
    }
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    for (UWORD r = 0; r < h; r++, p += bpr) {
        for (uint32 i = 0; i < n; i++) {
            p[i] ^= 0xFF;
        }
    }
    damage(ri->Memory, bpr, x, y, w, h, bpp);
}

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

/* copies w x h pixels between two surfaces (possibly the same, overlapping) */
static void copyRect(uint8 *srcBase, uint32 srcBpr, uint8 *dstBase, uint32 dstBpr, int32 x, int32 y, int32 dx,
                     int32 dy, uint32 w, uint32 h, uint32 bpp) {
    uint32 n = w * bpp;
    uint8 *s = srcBase + (uint32)y * srcBpr + (uint32)x * bpp;
    uint8 *d = dstBase + (uint32)dy * dstBpr + (uint32)dx * bpp;
    if (srcBase == dstBase && dy > y) { /* overlapping downwards: bottom row first */
        s += (h - 1) * srcBpr;
        d += (h - 1) * dstBpr;
        for (uint32 r = 0; r < h; r++, s -= srcBpr, d -= dstBpr) {
            memmove(d, s, n);
        }
    } else {
        for (uint32 r = 0; r < h; r++, s += srcBpr, d += dstBpr) {
            memmove(d, s, n);
        }
    }
}

static void BlitRect(struct BoardInfo *bi, struct RenderInfoChip *ri, WORD x, WORD y, WORD dx, WORD dy, UWORD w,
                     UWORD h, UBYTE mask) {
    VGC_COUNT(2);
    (void)bi;
    (void)mask;
    if (!ri || !ri->Memory || !w || !h) {
        return;
    }
    uint32 bpp = bppOf(ri->RGBFormat), bpr = ri->BytesPerRow;
    if (!vgc_GpuCopy(g_vgc, (uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp, bpr,
                     (uint8 *)ri->Memory + (uint32)dy * bpr + (uint32)dx * bpp, bpr, (uint32)w * bpp, h, 0xC)) {
        if (!vgc_H2DCopy((uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp, bpr,
                         (uint8 *)ri->Memory + (uint32)dy * bpr + (uint32)dx * bpp, bpr, w, h, bpp, 0xC,
                         CA_F_SAME | (dy > y ? CA_F_UP : 0))) {
            vgc_GpuWait(g_vgc);
#if defined(VGC_HOSTCOPY) && !defined(VGC_DIRECTACCESS)
            if (!hostCopy((uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp, bpr,
                          (uint8 *)ri->Memory + (uint32)dy * bpr + (uint32)dx * bpp, bpr, w, h, bpp))
#endif
                copyRect(ri->Memory, bpr, ri->Memory, bpr, x, y, dx, dy, w, h, bpp);
        }
    }
    damage(ri->Memory, bpr, dx, dy, w, h, bpp);
}

/* op: 4-bit truth table over (S, D): bit 3 = S&D, 2 = S&~D, 1 = ~S&D, 0 = ~S&~D */
static inline uint8 rop(uint32 op, uint8 s, uint8 d) {
    uint8 r = 0;
    if (op & 8) r |= s & d;
    if (op & 4) r |= s & ~d;
    if (op & 2) r |= ~s & d;
    if (op & 1) r |= ~s & ~d;
    return r;
}

static void BlitRectNoMaskComplete(struct BoardInfo *bi, struct RenderInfoChip *src, struct RenderInfoChip *dst,
                                   WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h, UBYTE opcode,
                                   RGBFTYPE format) {
    VGC_COUNT(3);
    (void)bi;
    if (!src || !dst || !src->Memory || !dst->Memory || !w || !h) {
        return;
    }
    uint32 op = opcode > 0x0F ? opcode >> 4 : opcode;
    uint32 bpp = bppOf(format), sb = src->BytesPerRow, db = dst->BytesPerRow, n = (uint32)w * bpp;
    if (op != 0xA && vgc_GpuCopy(g_vgc, (uint8 *)src->Memory + (uint32)y * sb + (uint32)x * bpp, sb,
                                 (uint8 *)dst->Memory + (uint32)dy * db + (uint32)dx * bpp, db, n, h, op)) {
        damage(dst->Memory, db, dx, dy, w, h, bpp);
        return;
    }
    if (op != 0xA) {
        int same = src->Memory == dst->Memory;
        uint32 f = (same ? CA_F_SAME : 0) | (same && dy > y ? CA_F_UP : 0) | (same && dy == y && dx > x ? CA_F_BACK : 0);
        if (vgc_H2DCopy((uint8 *)src->Memory + (uint32)y * sb + (uint32)x * bpp, sb,
                        (uint8 *)dst->Memory + (uint32)dy * db + (uint32)dx * bpp, db, w, h, bpp, op, f)) {
            damage(dst->Memory, db, dx, dy, w, h, bpp);
            return;
        }
    }
    vgc_GpuWait(g_vgc);
    if (op == 0xC) {
#if defined(VGC_HOSTCOPY) && !defined(VGC_DIRECTACCESS)
        if (!hostCopy((uint8 *)src->Memory + (uint32)y * sb + (uint32)x * bpp, sb,
                      (uint8 *)dst->Memory + (uint32)dy * db + (uint32)dx * bpp, db, w, h, bpp))
#endif
            copyRect(src->Memory, sb, dst->Memory, db, x, y, dx, dy, w, h, bpp);
    } else if (op == 0xA) {
        /* destination unchanged */
    } else {
        uint8 *sBase = (uint8 *)src->Memory + (uint32)y * sb + (uint32)x * bpp;
        uint8 *dBase = (uint8 *)dst->Memory + (uint32)dy * db + (uint32)dx * bpp;
        int up = src->Memory == dst->Memory && dy > y;
        for (uint32 r = 0; r < h; r++) {
            uint32 row = up ? h - 1 - r : r;
            uint8 *s = sBase + row * sb, *d = dBase + row * db;
            if (src->Memory == dst->Memory && dy == y && dx > x) {
                for (uint32 i = n; i--;) {
                    d[i] = rop(op, s[i], d[i]);
                }
            } else {
                for (uint32 i = 0; i < n; i++) {
                    d[i] = rop(op, s[i], d[i]);
                }
            }
        }
    }
    damage(dst->Memory, db, dx, dy, w, h, bpp);
}

/* 1.29: BlitTemplate's rows eight pixels per template byte (bpp a constant in each caller):
   JAM2 without branches, JAM1 and COMPLEMENT skip empty bytes. Under QEMU the per-pixel loop
   took 13-17 ns a pixel, this 7-10 (tools/copybench2, same bytes at 8/16/32 bits in every mode
   and bit offset); text on 8-bit screens is drawn here (a Shell listing: 5% of the time). A
   source byte is read only when it holds a pixel of the row, as the per-pixel loop did. */
static inline void templateRows(uint8 *row, uint32 bpr, const uint8 *src, int32 sbpr, uint32 xoff, uint32 dm,
                                uint32 fg, uint32 bg, uint32 w, uint32 h, const uint32 bpp) {
    uint32 inv = (dm & INVERSVID) ? 0xFF : 0, sh = xoff & 7, diff = fg ^ bg;
    for (uint32 r = 0; r < h; r++, row += bpr, src += sbpr) {
        const uint8 *s = src + (xoff >> 3);
        uint8 *p = row;
        for (uint32 c = 0; c < w; c += 8, s++, p += 8 * bpp) {
            uint32 k = w - c < 8 ? w - c : 8; /* pixels in this group */
            uint32 bits = (uint32)s[0] << sh;
            if (sh && sh + k > 8) {
                bits |= s[1] >> (8 - sh);
            }
            bits = (bits ^ inv) & 0xFF; /* the group's pixels from bit 7 down: set = FgPen */
            if (dm & COMPLEMENT) {
                bits &= 0xFF00U >> k;
                for (uint32 i = 0; bits; i++, bits = (bits << 1) & 0xFF) {
                    if (bits & 0x80) {
                        xorPixel(p + i * bpp, bpp);
                    }
                }
            } else if (dm & JAM2) {
                for (uint32 i = 0; i < k; i++) {
                    putPixel(p + i * bpp, bpp, bg ^ (diff & -((bits >> (7 - i)) & 1)));
                }
            } else {
                bits &= 0xFF00U >> k;
                for (uint32 i = 0; bits; i++, bits = (bits << 1) & 0xFF) {
                    if (bits & 0x80) {
                        putPixel(p + i * bpp, bpp, fg);
                    }
                }
            }
        }
    }
}

/* 1-bit template: JAM1 draws FgPen where set, JAM2 also BgPen where clear, COMPLEMENT
   inverts where set; INVERSVID swaps set and clear */
static void BlitTemplate(struct BoardInfo *bi, struct RenderInfoChip *ri, struct ChipTemplate *t, WORD x, WORD y,
                         UWORD w, UWORD h, UBYTE mask, RGBFTYPE format) {
    VGC_COUNT(4);
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    (void)bi;
    (void)mask;
    if (!ri || !ri->Memory || !t || !t->Memory || !w || !h) {
        return;
    }
    uint32 bpp = bppOf(format), bpr = ri->BytesPerRow;
    uint8 dm = t->DrawMode;
    uint8 *row = (uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp;
    if (vgc_H2DTemplate(row, bpr, t->Memory, t->BytesPerRow, t->XOffset, dm, t->FgPen, t->BgPen, w, h, bpp)) {
        damage(ri->Memory, bpr, x, y, w, h, bpp);
        return;
    }
    const uint8 *src = t->Memory;
    if (bpp == 1) {
        templateRows(row, bpr, src, t->BytesPerRow, t->XOffset, dm, t->FgPen, t->BgPen, w, h, 1);
    } else if (bpp == 2) {
        templateRows(row, bpr, src, t->BytesPerRow, t->XOffset, dm, t->FgPen, t->BgPen, w, h, 2);
    } else if (bpp == 4) {
        templateRows(row, bpr, src, t->BytesPerRow, t->XOffset, dm, t->FgPen, t->BgPen, w, h, 4);
    }
    for (UWORD r = 0; bpp == 3 && r < h; r++, row += bpr, src += t->BytesPerRow) {
        uint8 *p = row;
        for (uint32 c = 0; c < w; c++, p += bpp) {
            uint32 b = t->XOffset + c;
            int set = (src[b >> 3] >> (7 - (b & 7))) & 1;
            if (dm & INVERSVID) {
                set = !set;
            }
            if (dm & COMPLEMENT) {
                if (set) {
                    xorPixel(p, bpp);
                }
            } else if (set) {
                putPixel(p, bpp, t->FgPen);
            } else if (dm & JAM2) {
                putPixel(p, bpp, t->BgPen);
            }
        }
    }
    damage(ri->Memory, bpr, x, y, w, h, bpp);
}

/* 16-pixel wide pattern of 1 << Size rows, repeated */
static void BlitPattern(struct BoardInfo *bi, struct RenderInfoChip *ri, struct ChipPattern *pt, WORD x, WORD y,
                        UWORD w, UWORD h, UBYTE mask, RGBFTYPE format) {
    VGC_COUNT(5);
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    (void)bi;
    (void)mask;
    if (!ri || !ri->Memory || !pt || !pt->Memory || !w || !h) {
        return;
    }
    uint32 bpp = bppOf(format), bpr = ri->BytesPerRow, rows = 1U << pt->Size;
    uint8 dm = pt->DrawMode;
    const uint16 *pat = pt->Memory;
    uint8 *row = (uint8 *)ri->Memory + (uint32)y * bpr + (uint32)x * bpp;
    if (vgc_H2DPattern(row, bpr, pat, rows, pt->XOffset, pt->YOffset, dm, pt->FgPen, pt->BgPen, w, h, bpp)) {
        damage(ri->Memory, bpr, x, y, w, h, bpp);
        return;
    }
    for (UWORD r = 0; r < h; r++, row += bpr) {
        uint16 bits = pat[(pt->YOffset + r) & (rows - 1)];
        uint8 *p = row;
        for (uint32 c = 0; c < w; c++, p += bpp) {
            int set = (bits >> (15 - ((pt->XOffset + c) & 15))) & 1;
            if (dm & INVERSVID) {
                set = !set;
            }
            if (dm & COMPLEMENT) {
                if (set) {
                    xorPixel(p, bpp);
                }
            } else if (set) {
                putPixel(p, bpp, pt->FgPen);
            } else if (dm & JAM2) {
                putPixel(p, bpp, pt->BgPen);
            }
        }
    }
    damage(ri->Memory, bpr, x, y, w, h, bpp);
}

/* Bresenham with graphics.library's precomputed terms and a 16-bit line pattern */
static void DrawLine(struct BoardInfo *bi, struct RenderInfoChip *ri, APTR lp, UBYTE mask, RGBFTYPE format) {
    VGC_COUNT(6);
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    (void)bi;
    (void)mask;
    struct ChipLine *l = lp;
    if (!ri || !ri->Memory || !l) {
        return;
    }
    uint32 bpp = bppOf(format), bpr = ri->BytesPerRow;
    uint8 *base = ri->Memory;
    int32 hbox[4];
    if (vgc_H2DLine(base, bpr, l, bpp, hbox)) {
        damage(base, bpr, hbox[0], hbox[1], hbox[2] - hbox[0] + 1, hbox[3] - hbox[1] + 1, bpp);
        return;
    }
    /* As graphics.library draws lines itself (checked pixel by pixel, tools/gfxtest lines):
       Length + 1 pixels (the end point too), the minor step at err >= 0 (ties round up),
       and the pattern from bit PatternShift down (the RastPort's linpatcnt, 15 at a new
       pattern: most significant bit first). */
    int32 px = l->X, py = l->Y;
    int32 sx = l->dX >= 0 ? 1 : -1, sy = l->dY >= 0 ? 1 : -1;
    int32 err = l->twoSDminusLD;
    int32 minX = px, maxX = px, minY = py, maxY = py;
    for (uint32 i = 0; i <= l->Length; i++) {
        int set = (l->LinePtrn >> ((l->PatternShift - i) & 15)) & 1;
        uint8 *p = base + (uint32)py * bpr + (uint32)px * bpp;
        if (l->DrawMode & INVERSVID) {
            set = !set;
        }
        if (l->DrawMode & COMPLEMENT) {
            if (set) {
                xorPixel(p, bpp);
            }
        } else if (set) {
            putPixel(p, bpp, l->FgPen);
        } else if (l->DrawMode & JAM2) {
            putPixel(p, bpp, l->BgPen);
        }
        minX = px < minX ? px : minX;
        maxX = px > maxX ? px : maxX;
        minY = py < minY ? py : minY;
        maxY = py > maxY ? py : maxY;
        if (l->Horizontal) {
            px += sx;
            if (err >= 0) {
                py += sy;
                err -= 2 * l->lDelta;
            }
        } else {
            py += sy;
            if (err >= 0) {
                px += sx;
                err -= 2 * l->lDelta;
            }
        }
        err += 2 * l->sDelta;
    }
    damage(base, bpr, minX, minY, maxX - minX + 1, maxY - minY + 1, bpp);
}

/* 1.17: a plane pointer of NULL is all zeros and (PLANEPTR)-1 all ones (Intuition's PlaneOnOff
   images use both; -1 was read as an address) */
static uint8 planarPixel(struct BitMap *bm, uint32 x, uint32 y, UBYTE mask) {
    uint32 off = y * bm->BytesPerRow + (x >> 3);
    uint8 bit = 0x80 >> (x & 7), v = 0;
    for (uint32 p = 0; p < bm->Depth && p < 8; p++) {
        PLANEPTR pl = bm->Planes[p];
        if ((mask & (1 << p)) && pl && (pl == (PLANEPTR)-1 || (pl[off] & bit))) {
            v |= 1 << p;
        }
    }
    return v;
}

/* Picasso96 passes (..., MinTerm, Mask) (1.17: the minterm was taken for the mask) */
static void BlitPlanar2Chunky(struct BoardInfo *bi, struct BitMap *bm, struct RenderInfoChip *ri, WORD x, WORD y,
                              WORD dx, WORD dy, UWORD w, UWORD h, UBYTE minterm, UBYTE mask) {
    VGC_COUNT(7);
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    (void)bi;
    (void)minterm; /* callers use 0xC0 (copy), as for BlitPlanar2Direct */
    if (!bm || !ri || !ri->Memory || !w || !h) {
        return;
    }
    uint32 bpr = ri->BytesPerRow;
    for (UWORD r = 0; r < h; r++) {
        uint8 *d = (uint8 *)ri->Memory + (uint32)(dy + r) * bpr + dx;
        for (UWORD c = 0; c < w; c++) {
            d[c] = planarPixel(bm, x + c, y + r, mask);
        }
    }
    damage(ri->Memory, bpr, dx, dy, w, h, 1);
}

static void BlitPlanar2Direct(struct BoardInfo *bi, struct BitMap *bm, struct RenderInfoChip *ri,
                              struct ColorIndexMapping *cim, WORD x, WORD y, WORD dx, WORD dy, WORD w, WORD h,
                              UBYTE minterm, UBYTE mask) {
    VGC_COUNT(8);
    vgc_GpuWait(g_vgc); /* queued GPU work first (gpu.c) */
    (void)bi;
    (void)minterm; /* callers use 0xC0 (copy) */
    if (!bm || !ri || !ri->Memory || !cim || w <= 0 || h <= 0) {
        return;
    }
    uint32 bpp = bppOf(ri->RGBFormat), bpr = ri->BytesPerRow;
    for (WORD r = 0; r < h; r++) {
        uint8 *d = (uint8 *)ri->Memory + (uint32)(dy + r) * bpr + (uint32)dx * bpp;
        for (WORD c = 0; c < w; c++, d += bpp) {
            putPixel(d, bpp, cim->Colors[planarPixel(bm, x + c, y + r, mask)] & cim->ColorMask);
        }
    }
    damage(ri->Memory, bpr, dx, dy, (uint32)w, (uint32)h, bpp);
}

/* 1.17: is task me inside a present of vividus.library? 0 no, 1 the library writes the frame
   through the host (its WaitBlitter calls need no GPU wait), 2 it blits the picture through
   graphics.library (library 1.20: it writes with the CPU, so it waits for the GPU's work) */
int vgc_PresenterKind(struct VGC *v, struct Task *me) {
    struct VGPUDisplayShare *sh = v->share;
    if (sh == NULL) {
        return 0;
    }
    if (v->sharePresenters) {
        for (int i = 0; i < 4; i++) {
            uint32 p = sh->presenters[i];
            if ((p & ~1u) == (uint32)me) {
                return (p & 1) ? 2 : 1;
            }
        }
        return 0;
    }
    return sh->presenting == me ? 1 : 0;
}

/* graphics.library calls this before every CPU access to board memory (drawing, LockBitMap).
   In the direct-access regime (-DVGC_DIRECTACCESS) it is the only sign we get that the
   screen is about to change (graphics.library draws everything itself); in the blitter
   regime the 2D functions above report their rectangles and this mostly marks programs
   writing into a locked bitmap. The flush task presents the whole
   screen after it. A direct present by vividus.library (its task in share->presenting)
   updates the scanout itself and is not counted. */
static void WaitBlitter(struct BoardInfo *bi) {
    VGC_COUNT(9);
    (void)bi;
    struct VGC *v = g_vgc;
    struct Task *me = v->IExec->FindTask(NULL);
    /* Every caller waits for queued GPU copies (it reads or writes board memory next), the
       compositor too; except the task presenting a GL frame: its lock is the library's, which
       then writes the window's own bitmap through the host, and the board's GPU copies (the
       compositor's back buffer onto the screen, application blits) do not write there. Its
       wait stood behind the host GPU's queue with the GL frame in it: 3.6 ms per frame.
       1.17: a present that blits its picture through graphics.library (kind 2, library 1.20)
       does write with the CPU: it waits too. */
    int kind = vgc_PresenterKind(v, me);
    if (kind != 1) {
        vgc_GpuWait(v);
    }
    if (kind) {
        v->presentSeen = vgc_UsNow(); /* GL frames come: 2D stays on the CPU for a while (gpu.c) */
    }
    if (vgc_IsCompositor(v, me)) {
        return; /* the compositor: the wrapped compose hooks say what it writes (compose.c) */
    }
    if (kind == 0) {
        v->drawSerial++;
#if defined(VGC_TIMING) && !defined(VGC_DIRECTACCESS)
        static int told;
        if (told < 12) {
            told++;
            g_IExec->DebugPrintF("[vividus.chip] WaitBlitter (full update) by %s\n",
                                 me->tc_Node.ln_Name ? me->tc_Node.ln_Name : "?");
        }
#endif
    }
}

#ifdef VGC_OPSTATS
/* phase 0 of the host 2D plan: calls by kind and size (bytes written), emulated-CPU time per
   kind (timebase ticks; converted with the microseconds of the same interval), printed every 5 s
   by the flush task */
#define OPS_BUCKETS 8 /* <64, <256, <1K, <4K, <16K, <64K, <256K, more */
static struct {
    uint32 n[OPS_KINDS][OPS_BUCKETS];
    uint64 bytes[OPS_KINDS], ticks[OPS_KINDS], ticksB[OPS_KINDS][OPS_BUCKETS];
} ops;
static uint32 opsTb0;
static uint64 opsUs0;
static const char *const opsName[OPS_KINDS] = {"FillRect", "InvertRect", "BlitRect", "BlitRectNM", "BlitTemplate",
                                               "BlitPattern", "DrawLine", "Planar2Chunky", "Planar2Direct", "Composite"};

void vgc_OpStat(int kind, uint32 bytes, uint32 tb0) {
    uint32 t = vgc_Tb() - tb0, b = 0;
    for (uint32 lim = 64; b < OPS_BUCKETS - 1 && bytes >= lim; b++, lim <<= 2) {
    }
    ops.n[kind][b]++;
    ops.bytes[kind] += bytes;
    ops.ticks[kind] += t;
    ops.ticksB[kind][b] += t;
}

void vgc_OpStatsTick(void) {
    uint64 now = vgc_UsNow();
    uint32 tb = vgc_Tb();
    if (opsUs0 == 0) {
        opsUs0 = now, opsTb0 = tb;
        return;
    }
    if (now - opsUs0 < 5000000) {
        return;
    }
    uint64 us = now - opsUs0;
    uint32 ticks = tb - opsTb0;
    struct ExecIFace *IExec = g_IExec;
    IExec->DebugPrintF("[ops] %lu us, %lu ticks\n", (uint32)us, ticks);
    for (int k = 0; k < OPS_KINDS; k++) {
        uint32 total = 0;
        for (int b = 0; b < OPS_BUCKETS; b++) {
            total += ops.n[k][b];
        }
        if (total == 0) {
            continue;
        }
        uint32 kus = (uint32)(ops.ticks[k] * us / ticks);
        IExec->DebugPrintF("[ops] %-13s n %6lu bytes %9lu us %8lu | %lu %lu %lu %lu %lu %lu %lu %lu\n", opsName[k], total,
                           (uint32)ops.bytes[k], kus, ops.n[k][0], ops.n[k][1], ops.n[k][2], ops.n[k][3], ops.n[k][4],
                           ops.n[k][5], ops.n[k][6], ops.n[k][7]);
        IExec->DebugPrintF("[ops] %-13s us/bucket       %lu %lu %lu %lu %lu %lu %lu %lu\n", opsName[k],
                           (uint32)(ops.ticksB[k][0] * us / ticks), (uint32)(ops.ticksB[k][1] * us / ticks),
                           (uint32)(ops.ticksB[k][2] * us / ticks), (uint32)(ops.ticksB[k][3] * us / ticks),
                           (uint32)(ops.ticksB[k][4] * us / ticks), (uint32)(ops.ticksB[k][5] * us / ticks),
                           (uint32)(ops.ticksB[k][6] * us / ticks), (uint32)(ops.ticksB[k][7] * us / ticks));
    }
    {
        extern uint64 g_h2dTicks;
        extern uint32 g_h2dCalls, g_h2dRefusedOps[8];
        IExec->DebugPrintF("[ops] host2d calls %lu us %lu refused fill %lu inv %lu copy %lu tmpl %lu pat %lu line %lu comp %lu\n",
                           g_h2dCalls, (uint32)(g_h2dTicks * us / ticks), g_h2dRefusedOps[1], g_h2dRefusedOps[2],
                           g_h2dRefusedOps[3], g_h2dRefusedOps[4], g_h2dRefusedOps[5], g_h2dRefusedOps[6],
                           g_h2dRefusedOps[7]);
        g_h2dTicks = 0, g_h2dCalls = 0;
        memset(g_h2dRefusedOps, 0, sizeof(g_h2dRefusedOps));
    }
    memset(&ops, 0, sizeof(ops));
    opsUs0 = now, opsTb0 = tb;
}

static void sFillRect(struct BoardInfo *bi, struct RenderInfoChip *ri, WORD x, WORD y, UWORD w, UWORD h, ULONG color,
                      UBYTE mask, RGBFTYPE format) {
    uint32 t0 = vgc_Tb();
    FillRect(bi, ri, x, y, w, h, color, mask, format);
    vgc_OpStat(OPS_FILL, (uint32)w * h * bppOf(format), t0);
}
static void sInvertRect(struct BoardInfo *bi, struct RenderInfoChip *ri, WORD x, WORD y, UWORD w, UWORD h, UBYTE mask,
                        RGBFTYPE format) {
    uint32 t0 = vgc_Tb();
    InvertRect(bi, ri, x, y, w, h, mask, format);
    vgc_OpStat(OPS_INVERT, (uint32)w * h * bppOf(format), t0);
}
static void sBlitRect(struct BoardInfo *bi, struct RenderInfoChip *ri, WORD x, WORD y, WORD dx, WORD dy, UWORD w,
                      UWORD h, UBYTE mask) {
    uint32 t0 = vgc_Tb();
    BlitRect(bi, ri, x, y, dx, dy, w, h, mask);
    vgc_OpStat(OPS_BLIT, ri ? (uint32)w * h * bppOf(ri->RGBFormat) : 0, t0);
}
static void sBlitRectNoMaskComplete(struct BoardInfo *bi, struct RenderInfoChip *src, struct RenderInfoChip *dst,
                                    WORD x, WORD y, WORD dx, WORD dy, UWORD w, UWORD h, UBYTE opcode,
                                    RGBFTYPE format) {
    uint32 t0 = vgc_Tb();
    BlitRectNoMaskComplete(bi, src, dst, x, y, dx, dy, w, h, opcode, format);
    vgc_OpStat(OPS_BLITNM, (uint32)w * h * bppOf(format), t0);
}
static void sBlitTemplate(struct BoardInfo *bi, struct RenderInfoChip *ri, struct ChipTemplate *t, WORD x, WORD y,
                          UWORD w, UWORD h, UBYTE mask, RGBFTYPE format) {
    uint32 t0 = vgc_Tb();
    BlitTemplate(bi, ri, t, x, y, w, h, mask, format);
    vgc_OpStat(OPS_TEMPLATE, (uint32)w * h * bppOf(format), t0);
}
static void sBlitPattern(struct BoardInfo *bi, struct RenderInfoChip *ri, struct ChipPattern *pt, WORD x, WORD y,
                         UWORD w, UWORD h, UBYTE mask, RGBFTYPE format) {
    uint32 t0 = vgc_Tb();
    BlitPattern(bi, ri, pt, x, y, w, h, mask, format);
    vgc_OpStat(OPS_PATTERN, (uint32)w * h * bppOf(format), t0);
}
static void sDrawLine(struct BoardInfo *bi, struct RenderInfoChip *ri, APTR lp, UBYTE mask, RGBFTYPE format) {
    uint32 t0 = vgc_Tb();
    DrawLine(bi, ri, lp, mask, format);
    vgc_OpStat(OPS_LINE, lp ? (((struct ChipLine *)lp)->Length + 1) * bppOf(format) : 0, t0);
}
static void sBlitPlanar2Chunky(struct BoardInfo *bi, struct BitMap *bm, struct RenderInfoChip *ri, WORD x, WORD y,
                               WORD dx, WORD dy, UWORD w, UWORD h, UBYTE minterm, UBYTE mask) {
    uint32 t0 = vgc_Tb();
    BlitPlanar2Chunky(bi, bm, ri, x, y, dx, dy, w, h, minterm, mask);
    vgc_OpStat(OPS_P2C, (uint32)w * h, t0);
}
static void sBlitPlanar2Direct(struct BoardInfo *bi, struct BitMap *bm, struct RenderInfoChip *ri,
                               struct ColorIndexMapping *cim, WORD x, WORD y, WORD dx, WORD dy, WORD w, WORD h,
                               UBYTE minterm, UBYTE mask) {
    uint32 t0 = vgc_Tb();
    BlitPlanar2Direct(bi, bm, ri, cim, x, y, dx, dy, w, h, minterm, mask);
    vgc_OpStat(OPS_P2D, ri && w > 0 && h > 0 ? (uint32)w * h * bppOf(ri->RGBFormat) : 0, t0);
}
#define FillRect sFillRect
#define InvertRect sInvertRect
#define BlitRect sBlitRect
#define BlitRectNoMaskComplete sBlitRectNoMaskComplete
#define BlitTemplate sBlitTemplate
#define BlitPattern sBlitPattern
#define DrawLine sDrawLine
#define BlitPlanar2Chunky sBlitPlanar2Chunky
#define BlitPlanar2Direct sBlitPlanar2Direct
#endif

void vgc_SetBlitFunctions(struct BoardInfo *bi) {
    APTR *f = bi->Functions;
    f[BIF_WaitBlitter] = (APTR)WaitBlitter;
    f[BIF_BlitPlanar2Chunky] = f[BIF_BlitPlanar2ChunkyFB] = (APTR)BlitPlanar2Chunky;
    f[BIF_FillRect] = f[BIF_FillRectFB] = (APTR)FillRect;
    f[BIF_InvertRect] = f[BIF_InvertRectFB] = (APTR)InvertRect;
    f[BIF_BlitRect] = f[BIF_BlitRectFB] = (APTR)BlitRect;
    f[BIF_BlitTemplate] = f[BIF_BlitTemplateFB] = (APTR)BlitTemplate;
    f[BIF_BlitPattern] = f[BIF_BlitPatternFB] = (APTR)BlitPattern;
    f[BIF_DrawLine] = f[BIF_DrawLineFB] = (APTR)DrawLine;
    f[BIF_BlitRectNoMaskComplete] = f[BIF_BlitRectNoMaskCompleteFB] = (APTR)BlitRectNoMaskComplete;
    f[BIF_BlitPlanar2Direct] = f[BIF_BlitPlanar2DirectFB] = (APTR)BlitPlanar2Direct;
}
