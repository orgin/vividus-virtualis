/*
 * composite.c -- slot 50 (graphics.library's CompositeTags on a BIF_BLITTER board) on the host
 * GPU.
 *
 * graphics.library calls slot 50 with (bi, operator, source and destination BitMap, their
 * 64-byte records, the source and destination alpha mask records, the caller's tag list).
 * Answering 0 means done; 3 (COMPERR_SoftwareFallback) makes graphics.library composite itself.
 *
 * Done here, with the kernel in gpu.c, are the kinds the Workbench uses (window moves and fades,
 * the dock, menus): Src_Over_Dest, ARGB32 onto ARGB32, both in board memory, with
 *   - SrcAlphaOverride + IgnoreDestAlpha (a constant alpha, no mask),
 *   - IgnoreDestAlpha with the source's alpha or an 8-bit mask, times SrcAlpha,
 *   - no flags with a mask (times SrcAlpha), or with the source's alpha and no SrcAlpha.
 * Their results equal graphics.library's own bit for bit (tools/comptest). Everything else
 * (scaling, colours, destination alpha or masks, other operators, bitmaps in RAM, overlapping
 * source and destination) stays graphics.library's.
 */
#include "vgc.h"
#include <proto/exec.h>
#include <graphics/composite.h>
#include <utility/tagitem.h>

extern struct ExecIFace *g_IExec;

/* the records graphics.library hands over (64 bytes each) */
#define REC_MEMORY 28 /* +24 is one row less for some bitmaps (not the screen's): +28 is the first pixel */
#define REC_BPR 32    /* bytes per row << 16 */
#define REC_FORMAT 36 /* RGBFTYPE */
#define REC_SIZE 40   /* width << 16 | height */
#define PIXF_ALPHA8_ 21

struct CompArgs {
    int32 sx, sy, sw, sh, dx, dy, dw, dh, ox, oy, mx, my;
    uint32 flags, alpha;
    int haveAlpha, haveMask, haveMaskXY[2], haveSW, haveSH, haveDW, haveDH;
    int unsupported;
};

/* the caller's tags; anything not understood makes the call graphics.library's */
static void parseTags(const struct TagItem *t, struct CompArgs *a) {
    for (int guard = 0; t && guard < 256; guard++, t++) {
        uint32 d = t->ti_Data;
        switch (t->ti_Tag) {
        case TAG_DONE:
            return;
        case TAG_IGNORE:
            break;
        case TAG_MORE:
            t = (const struct TagItem *)d;
            if (t == NULL) {
                return;
            }
            t--;
            break;
        case TAG_SKIP:
            t += d;
            break;
        case COMPTAG_SrcX: a->sx = (int32)d; break;
        case COMPTAG_SrcY: a->sy = (int32)d; break;
        case COMPTAG_SrcWidth: a->sw = (int32)d, a->haveSW = 1; break;
        case COMPTAG_SrcHeight: a->sh = (int32)d, a->haveSH = 1; break;
        case COMPTAG_DestX: a->dx = (int32)d; break;
        case COMPTAG_DestY: a->dy = (int32)d; break;
        case COMPTAG_DestWidth: a->dw = (int32)d, a->haveDW = 1; break;
        case COMPTAG_DestHeight: a->dh = (int32)d, a->haveDH = 1; break;
        case COMPTAG_OffsetX: a->ox = (int32)d; break;
        case COMPTAG_OffsetY: a->oy = (int32)d; break;
        case COMPTAG_Flags: a->flags = d; break;
        case COMPTAG_SrcAlpha: a->alpha = d, a->haveAlpha = 1; break;
        case COMPTAG_SrcAlphaMask: a->haveMask = d != 0; break;
        case COMPTAG_SrcAlphaX: a->mx = (int32)d, a->haveMaskXY[0] = 1; break;
        case COMPTAG_SrcAlphaY: a->my = (int32)d, a->haveMaskXY[1] = 1; break;
        case COMPTAG_ScaleX:
        case COMPTAG_ScaleY:
            if (d != COMP_FIX_ONE) {
                a->unsupported = 1;
            }
            break;
        case COMPTAG_DestAlphaMask:
            if (d) {
                a->unsupported = 1;
            }
            break;
        case COMPTAG_FriendBitMap:
        case COMPTAG_DisplayID:
        case COMPTAG_DestAlphaX:
        case COMPTAG_DestAlphaY:
            break;
        default: /* DestAlpha, colours, vertex arrays, YUV, private ones */
            a->unsupported = 1;
            break;
        }
    }
}

static int32 imax(int32 a, int32 b) { return a > b ? a : b; }
static int32 imin(int32 a, int32 b) { return a < b ? a : b; }

ULONG vgc_Composite(ULONG op, ULONG srcBm, ULONG dstBm, ULONG srec, ULONG drec, ULONG smrec, ULONG dmrec,
                    const struct TagItem *tags) {
    struct VGC *v = g_vgc;
    (void)dstBm;
    if (v == NULL || !v->compOn || op != COMPOSITE_Src_Over_Dest || srcBm <= 1 || !srec || !drec || dmrec) {
        return COMPERR_SoftwareFallback;
    }
    const uint8 *sr = (const uint8 *)srec, *dr = (const uint8 *)drec, *mr = (const uint8 *)smrec;
    if (*(const uint32 *)(sr + REC_FORMAT) != RGBFB_A8R8G8B8 || *(const uint32 *)(dr + REC_FORMAT) != RGBFB_A8R8G8B8) {
        return COMPERR_SoftwareFallback;
    }
    struct CompArgs a;
    memset(&a, 0, sizeof(a));
    a.alpha = COMP_FIX_ONE;
    parseTags(tags, &a);
    if (a.unsupported || (a.flags & ~(COMPFLAG_SrcAlphaOverride | COMPFLAG_IgnoreDestAlpha | COMPFLAG_SrcFilter |
                                      COMPFLAG_HardwareOnly))) {
        return COMPERR_SoftwareFallback;
    }
    int override = (a.flags & COMPFLAG_SrcAlphaOverride) != 0, ignore = (a.flags & COMPFLAG_IgnoreDestAlpha) != 0;
    int mask = a.haveMask;
    if (mask != (mr != NULL) || (override && (mask || !ignore)) || (!ignore && !override && !mask && a.haveAlpha) ||
        a.alpha > COMP_FIX_ONE) {
        return COMPERR_SoftwareFallback; /* kinds whose arithmetic was not matched */
    }
    uint32 a8 = (a.alpha * 255 + 0x7FFF) >> 16;
    uint32 sSize = *(const uint32 *)(sr + REC_SIZE), dSize = *(const uint32 *)(dr + REC_SIZE);
    int32 sW = sSize >> 16, sH = sSize & 0xFFFF, dW = dSize >> 16, dH = dSize & 0xFFFF;
    if (!a.haveSW) {
        a.sw = sW - a.sx;
    }
    if (!a.haveSH) {
        a.sh = sH - a.sy;
    }
    if (!a.haveDW) {
        a.dw = dW - a.dx;
    }
    if (!a.haveDH) {
        a.dh = dH - a.dy;
    }
    if (!a.haveMaskXY[0]) {
        a.mx = a.sx;
    }
    if (!a.haveMaskXY[1]) {
        a.my = a.sy;
    }
    /* destination pixels: the source rectangle placed at Offset, inside the Dest rectangle and
       both bitmaps (and the mask) */
    int32 x0 = imax(imax(a.ox, a.dx), 0), x1 = imin(imin(a.ox + a.sw, a.dx + a.dw), dW);
    int32 y0 = imax(imax(a.oy, a.dy), 0), y1 = imin(imin(a.oy + a.sh, a.dy + a.dh), dH);
    x0 = imax(x0, a.ox - a.sx), x1 = imin(x1, a.ox - a.sx + sW);
    y0 = imax(y0, a.oy - a.sy), y1 = imin(y1, a.oy - a.sy + sH);
    if (mask) {
        uint32 mSize = *(const uint32 *)(mr + REC_SIZE), mf = *(const uint32 *)(mr + REC_FORMAT);
        if (mf != RGBFB_CLUT && mf != PIXF_ALPHA8_) {
            return COMPERR_SoftwareFallback;
        }
        x0 = imax(x0, a.ox - a.mx), x1 = imin(x1, a.ox - a.mx + (int32)(mSize >> 16));
        y0 = imax(y0, a.oy - a.my), y1 = imin(y1, a.oy - a.my + (int32)(mSize & 0xFFFF));
    }
    if (x1 <= x0 || y1 <= y0) {
        return COMPERR_Success; /* nothing to do */
    }
    uint32 w = (uint32)(x1 - x0), h = (uint32)(y1 - y0);
    uint32 sp = *(const uint32 *)(sr + REC_BPR) >> 16, dp = *(const uint32 *)(dr + REC_BPR) >> 16;
    const uint8 *src = *(uint8 *const *)(sr + REC_MEMORY) + (uint32)(a.sy + y0 - a.oy) * sp + (uint32)(a.sx + x0 - a.ox) * 4;
    uint8 *dst = *(uint8 *const *)(dr + REC_MEMORY) + (uint32)y0 * dp + (uint32)x0 * 4;
    const uint8 *msk = NULL;
    uint32 mp = 0;
    if (mask) {
        mp = *(const uint32 *)(mr + REC_BPR) >> 16;
        msk = *(uint8 *const *)(mr + REC_MEMORY) + (uint32)(a.my + y0 - a.oy) * mp + (uint32)(a.mx + x0 - a.ox);
    }
#ifdef VGC_COMPDEBUG
    {
        static int told;
        if (told < 40) {
            told++;
            const uint32 *S = (const uint32 *)sr, *D = (const uint32 *)dr;
            g_IExec->DebugPrintF("[comp] src rec %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx | +32 %08lx %08lx %08lx %08lx\n",
                                 S[0], S[1], S[2], S[3], S[4], S[5], S[6], S[7], S[8], S[9], S[10], S[11]);
            g_IExec->DebugPrintF("[comp] dst rec %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx | +32 %08lx %08lx %08lx %08lx\n",
                                 D[0], D[1], D[2], D[3], D[4], D[5], D[6], D[7], D[8], D[9], D[10], D[11]);
            g_IExec->DebugPrintF("[comp] tags s %ld,%ld %ldx%ld d %ld,%ld %ldx%ld o %ld,%ld f %lx a %lx -> %ld,%ld %lux%lu\n", a.sx,
                                 a.sy, a.sw, a.sh, a.dx, a.dy, a.dw, a.dh, a.ox, a.oy, a.flags, a.alpha, x0, y0, w, h);
        }
    }
#endif
    uint32 mode = (override ? 1 : 0) | (mask ? 2 : 0) | (ignore ? 4 : 0);
    return vgc_GpuComposite(v, dst, dp, src, sp, msk, mp, w, h, mode, a8) ? COMPERR_Success : COMPERR_SoftwareFallback;
}
