/* Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT */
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
 * Their results equal graphics.library's own bit for bit (tests/comptest). 1.23: the same kinds
 * with R5G6B5PC onto R5G6B5PC (16-bit screens) on the CPU (cpuComposite16; tests/comptest16);
 * 1.26: on the GPU too (vgc_GpuComposite16), with the CPU as the fallback.
 * Everything else
 * (scaling, colours, destination alpha or masks, other operators, bitmaps in RAM, overlapping
 * source and destination) stays graphics.library's.
 *
 * 1.13: the IgnoreDestAlpha kinds the GPU does not take (no GPU 2D, small calls, GL frames being
 * presented) are blended here on the CPU, two channels per multiply: graphics.library's own
 * software blend took about 60 ns per pixel, so a translucent inactive GL window (a whole-window
 * blend through its 8-bit mask for every frame, after an opaque copy of what is behind it)
 * dropped from ~170 to ~16 fps. Opaque copies (SrcAlphaOverride with SrcAlpha 1.0) too: they keep
 * the destination's alpha, and graphics.library's copy took as long as its blend.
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
    uint32 scaleX, scaleY; /* 1.27: 16.16 */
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
        case COMPTAG_ScaleX: a->scaleX = d; break; /* 1.27: scaled composites (cpuCompositeScaled) */
        case COMPTAG_ScaleY: a->scaleY = d; break;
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

/* The CPU blend (1.13) for IgnoreDestAlpha (mode has 4): per pixel ea = mul(base, a8) with base
   255 (mode 1), the mask byte (mode 2) or the source's alpha; ea 255 takes the source's colour,
   else each channel is (s * ea >> 8) + (d * (255 - ea) >> 8); the destination keeps its alpha
   (gpu.c compRef, which is graphics.library's arithmetic). Red and blue go through one multiply
   (their products cannot overlap: each is < 2^16), green through another; no sum carries
   (each is at most 254). */
static inline uint32 blendPx(uint32 s, uint32 d, uint32 ea) {
    if (ea == 255) {
        return (d & 0xFF000000) | (s & 0x00FFFFFF);
    }
    uint32 ie = 255 - ea;
    uint32 rb = ((((s & 0x00FF00FF) * ea) >> 8) & 0x00FF00FF) + ((((d & 0x00FF00FF) * ie) >> 8) & 0x00FF00FF);
    uint32 g = ((((s & 0x0000FF00) * ea) >> 8) & 0x0000FF00) + ((((d & 0x0000FF00) * ie) >> 8) & 0x0000FF00);
    return (d & 0xFF000000) | rb | g;
}

/* 1.27: the factor for base 255 (a source alpha or mask byte of 255): a8, but (255 * a8) >> 8
   when a8 is a power of two (graphics.library then multiplies without its base-255 case) */
static inline uint32 compQuirk(uint32 a8) { return a8 && !(a8 & (a8 - 1)) && a8 != 255 ? (255 * a8) >> 8 : a8; }

static BOOL cpuComposite(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp,
                         uint32 w, uint32 h, uint32 mode, uint32 a8) {
    if (!(mode & 4) || w == 0 || h == 0) {
        return FALSE;
    }
    /* like the GPU's: both rectangles (and the mask) in board memory, words aligned, no overlap */
    const uint8 *lo = v->mem, *hi = v->mem + v->memSize;
    const uint8 *sEnd = src + (h - 1) * sp + w * 4, *dEnd = dst + (h - 1) * dp + w * 4;
    if (src < lo || sEnd > hi || dst < lo || dEnd > hi || ((uint32)src & 3) || ((uint32)dst & 3) || (sp & 3) ||
        (dp & 3) || (src < dEnd && dst < sEnd)) {
        return FALSE;
    }
    if ((mode & 2) && (msk < lo || msk + (h - 1) * mp + w > hi)) {
        return FALSE;
    }
    uint8 tab[256]; /* ea for each base */
    for (uint32 b = 0; b < 256; b++) {
        tab[b] = b == 255 ? compQuirk(a8) : a8 == 255 ? b : (b * a8) >> 8;
    }
    vgc_GpuWait(v); /* queued GPU copies and GL presents into these bitmaps first */
    for (uint32 y = 0; y < h; y++) {
        const uint32 *sr = (const uint32 *)(src + y * sp);
        uint32 *dr = (uint32 *)(dst + y * dp);
        if ((mode & 1) && a8 == 255) { /* opaque: the source's colour, the destination's alpha */
            for (uint32 x = 0; x < w; x++) {
                dr[x] = (dr[x] & 0xFF000000) | (sr[x] & 0x00FFFFFF);
            }
        } else if (mode & 1) {
            uint32 ea = a8;
            for (uint32 x = 0; x < w; x++) {
                dr[x] = blendPx(sr[x], dr[x], ea);
            }
        } else if (mode & 2) {
            const uint8 *mr = msk + y * mp;
            for (uint32 x = 0; x < w; x++) {
                dr[x] = blendPx(sr[x], dr[x], tab[mr[x]]);
            }
        } else {
            for (uint32 x = 0; x < w; x++) {
                uint32 sv = sr[x];
                dr[x] = blendPx(sv, dr[x], tab[sv >> 24]);
            }
        }
    }
    v->cpuComps++;
    return TRUE;
}

/* 1.23: the same kinds on 16-bit screens (R5G6B5PC onto R5G6B5PC, little-endian 16-bit words).
   graphics.library widens each pixel to 8 bits a channel by bit replication, blends with the
   32-bit arithmetic above and narrows back by truncation: equal to its software for every pixel
   of tests/comptest/comptest16 (opaque copies, masks, constant alphas). A 16-bit source has no
   alpha: mode 4 without a mask is the constant alpha a8, as with SrcAlphaOverride. Before 1.23
   these went to graphics.library's own software blend (an inactive translucent GL window on a
   16-bit screen: ~15 fps where 32 bits give ~40 without blob). */
static inline uint32 x888(uint32 le) {
    uint32 v = ((le & 0xFF) << 8) | (le >> 8); /* PC byte order */
    uint32 r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
}
static inline uint16 to565le(uint32 c) {
    uint32 v = ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
    return (uint16)(((v & 0xFF) << 8) | (v >> 8));
}

/* 1.26: one pixel of the above (gpu.c's 16-bit self-test checks the GPU kernel against it) */
uint16 vgc_Comp16Ref(uint16 s, uint16 d, uint32 ea) {
    return ea == 255 ? s : to565le(blendPx(x888(s), x888(d), ea));
}

static BOOL cpuComposite16(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk,
                           uint32 mp, uint32 w, uint32 h, uint32 mode, uint32 a8) {
    if (!(mode & 4) || w == 0 || h == 0) {
        return FALSE;
    }
    const uint8 *lo = v->mem, *hi = v->mem + v->memSize;
    const uint8 *sEnd = src + (h - 1) * sp + w * 2, *dEnd = dst + (h - 1) * dp + w * 2;
    if (src < lo || sEnd > hi || dst < lo || dEnd > hi || ((uint32)src & 1) || ((uint32)dst & 1) || (sp & 1) ||
        (dp & 1) || (src < dEnd && dst < sEnd)) {
        return FALSE;
    }
    if ((mode & 2) && (msk < lo || msk + (h - 1) * mp + w > hi)) {
        return FALSE;
    }
    uint8 tab[256];
    for (uint32 b = 0; b < 256; b++) {
        tab[b] = b == 255 ? compQuirk(a8) : a8 == 255 ? b : (b * a8) >> 8;
    }
    vgc_GpuWait(v);
    for (uint32 y = 0; y < h; y++) {
        const uint16 *sr = (const uint16 *)(src + y * sp);
        uint16 *dr = (uint16 *)(dst + y * dp);
        if (!(mode & 2) && a8 == 255) { /* opaque: the source as it is */
            memcpy(dr, sr, w * 2);
        } else if (!(mode & 2)) {
            /* 1.27: a 16-bit source has no alpha: graphics.library takes it as 255, so without
               SrcAlphaOverride a power-of-two a8 gets its base-255 quirk (compQuirk) */
            uint32 ea = (mode & 1) ? a8 : compQuirk(a8);
            for (uint32 x = 0; x < w; x++) {
                dr[x] = to565le(blendPx(x888(sr[x]), x888(dr[x]), ea));
            }
        } else {
            const uint8 *mr = msk + y * mp;
            for (uint32 x = 0; x < w; x++) {
                uint32 ea = tab[mr[x]];
                /* ea 0 too: graphics.library's arithmetic changes the destination then as well */
                dr[x] = ea == 255 ? sr[x] : to565le(blendPx(x888(sr[x]), x888(dr[x]), ea));
            }
        }
    }
    v->cpuComps++;
    return TRUE;
}

/* 1.27: scaled composites (COMPTAG_ScaleX/Y), the IgnoreDestAlpha kinds without a mask on ARGB32:
   the Workbench's window frames and title bars, a 128-pixel theme strip stretched to the window's
   width or height, translucent (SrcAlpha), during fades and for inactive windows (~13 million
   pixels in graphics.library's software in a minute of drawer and menu use). Its sampling, found
   with tests/scaleprobe (nearest pixel, no filtering) and checked against its software with
   tests/comptest: on an axis with scale 1.0 the source pixel is SrcX + i as unscaled; else, with
   invC = ceil(2^32 / scale) and invF = floor(2^32 / scale) and the destination's first covered
   pixel c (OffsetX, or where DestX / the bitmap clip it), the source origin is
   ((SrcX + c - OffsetX) * invC) >> 16 (SrcX counts in destination pixels), then pixel i after c
   takes origin + max(0, (i * invF - 1) >> 16) across and origin + ((i * invC) >> 16) down. The
   destination is (SrcWidth * ScaleX) >> 16 wide (and high). xs/ys: per axis origin, step and
   kind (0: plain, 1: across, 2: down). */
struct ScaleAxis {
    uint32 origin, step, kind;
};
static inline uint32 scaleAt(const struct ScaleAxis *s, uint32 i) {
    if (s->kind == 0) {
        return s->origin + i;
    }
    uint32 p = i * s->step; /* the caller checked that it fits */
    return s->origin + (s->kind == 1 ? (i ? (p - 1) >> 16 : 0) : p >> 16);
}

static BOOL cpuCompositeScaled(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *srcBase, uint32 sp,
                               const struct ScaleAxis *ax, const struct ScaleAxis *ay, uint32 w, uint32 h, uint32 mode,
                               uint32 a8) {
    uint8 tab[256];
    for (uint32 b = 0; b < 256; b++) {
        tab[b] = b == 255 ? compQuirk(a8) : a8 == 255 ? b : (b * a8) >> 8;
    }
    vgc_GpuWait(v); /* queued GPU copies and GL presents into these bitmaps first */
    for (uint32 y = 0; y < h; y++) {
        const uint32 *sr = (const uint32 *)(srcBase + scaleAt(ay, y) * sp);
        uint32 *dr = (uint32 *)(dst + y * dp);
        uint32 o = ax->origin, step = ax->step, p = 0;
        for (uint32 x = 0; x < w; x++, p += step) {
            uint32 sx = ax->kind == 0 ? o + x : o + (x ? (p - 1) >> 16 : 0);
            uint32 s = sr[sx];
            if (mode & 1) {
                dr[x] = a8 == 255 ? (dr[x] & 0xFF000000) | (s & 0x00FFFFFF) : blendPx(s, dr[x], a8);
            } else {
                dr[x] = blendPx(s, dr[x], tab[s >> 24]);
            }
        }
    }
    v->cpuComps++;
    return TRUE;
}

/* the axis for scale s (16.16) from source origin src, the destination's first covered pixel
   clip pixels after OffsetX, n pixels long; FALSE when the arithmetic would not fit 32 bits */
static BOOL scaleAxis(struct ScaleAxis *a, uint32 s, int32 src, int32 clip, uint32 n, int across) {
    if (s == COMP_FIX_ONE) {
        a->kind = 0;
        a->origin = (uint32)(src + clip);
        a->step = 0;
        return src + clip >= 0;
    }
    uint64 q = (1ULL << 32) / s, invF = q, invC = q + ((1ULL << 32) % s != 0);
    uint64 o = ((uint64)(uint32)(src + clip) * invC) >> 16;
    uint64 step = across ? invF : invC;
    if (src + clip < 0 || o > 0xFFFF || (uint64)n * step > 0xFFFFFFFFULL) {
        return FALSE;
    }
    a->kind = across ? 1 : 2;
    a->origin = (uint32)o;
    a->step = (uint32)step;
    return TRUE;
}

static int32 imax(int32 a, int32 b) { return a > b ? a : b; }
static int32 imin(int32 a, int32 b) { return a < b ? a : b; }

ULONG vgc_Composite(ULONG op, ULONG srcBm, ULONG dstBm, ULONG srec, ULONG drec, ULONG smrec, ULONG dmrec,
                    const struct TagItem *tags) {
    struct VGC *v = g_vgc;
    (void)dstBm;
    if (v == NULL || op != COMPOSITE_Src_Over_Dest || srcBm <= 1 || !srec || !drec || dmrec) {
        return COMPERR_SoftwareFallback;
    }
    const uint8 *sr = (const uint8 *)srec, *dr = (const uint8 *)drec, *mr = (const uint8 *)smrec;
    uint32 sf = *(const uint32 *)(sr + REC_FORMAT), df = *(const uint32 *)(dr + REC_FORMAT);
    if (sf != df || (sf != RGBFB_A8R8G8B8 && sf != RGBFB_R5G6B5PC)) {
        return COMPERR_SoftwareFallback; /* 1.23: 16-bit too, never mixed (graphics.library's own there) */
    }
    const uint32 bpp = sf == RGBFB_R5G6B5PC ? 2 : 4;
    struct CompArgs a;
    memset(&a, 0, sizeof(a));
    a.alpha = COMP_FIX_ONE;
    a.scaleX = a.scaleY = COMP_FIX_ONE;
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
    /* 1.27: SrcAlpha as graphics.library's software turns it into its 8-bit factor, measured with
       tests/scaleprobe ea (the factor for every source alpha 0-255, 46 alphas): a8 = (alpha - 1) >> 8
       (0x4000 gives 63, 0xE666 230, 0x4040 64; 1.0 gives 255). Up to 1.26 the board rounded
       alpha * 255 / 65536 and was a step off in a channel for many alphas (not for the Workbench's
       0x7F7F, 0xBFBF, 0x7373, 0x9090). And when a8 is a power of two (1, 2, 4 ... 128), a factor
       taken from a source alpha or a mask is (base * a8) >> 8 for every base, without the case
       base 255 -> a8 of mul() (0x8080 gives 127 there, not 128): compQuirk(). The GPU kernels
       and Celeritas host 2D do not know that case, so such calls go to the CPU paths. */
    uint32 a8 = a.alpha >= COMP_FIX_ONE ? 255 : a.alpha ? (a.alpha - 1) >> 8 : 0;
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
    if (a.scaleX != COMP_FIX_ONE || a.scaleY != COMP_FIX_ONE) {
        /* 1.27: scaled (cpuCompositeScaled): ARGB32, IgnoreDestAlpha, no mask, no SrcFilter
           (filtered scaling is not nearest-pixel); everything the sampling reads inside the
           source bitmap, else graphics.library */
        if (bpp != 4 || mask || !ignore || (a.flags & COMPFLAG_SrcFilter) || a.scaleX == 0 || a.scaleY == 0 ||
            a.sx < 0 || a.sy < 0 || a.sw <= 0 || a.sh <= 0) {
            return COMPERR_SoftwareFallback;
        }
        uint64 cw = a.scaleX == COMP_FIX_ONE ? (uint64)a.sw : ((uint64)a.sw * a.scaleX) >> 16;
        uint64 ch = a.scaleY == COMP_FIX_ONE ? (uint64)a.sh : ((uint64)a.sh * a.scaleY) >> 16;
        if (cw > 8192 || ch > 8192) {
            return COMPERR_SoftwareFallback;
        }
        int32 x0 = imax(imax(a.ox, a.dx), 0), x1 = imin(imin(a.ox + (int32)cw, a.dx + a.dw), dW);
        int32 y0 = imax(imax(a.oy, a.dy), 0), y1 = imin(imin(a.oy + (int32)ch, a.dy + a.dh), dH);
        if (x1 <= x0 || y1 <= y0) {
            return COMPERR_Success; /* nothing to do */
        }
        uint32 w = (uint32)(x1 - x0), h = (uint32)(y1 - y0);
        struct ScaleAxis ax, ay;
        if (!scaleAxis(&ax, a.scaleX, a.sx, x0 - a.ox, w, 1) || !scaleAxis(&ay, a.scaleY, a.sy, y0 - a.oy, h, 0) ||
            scaleAt(&ax, w - 1) >= (uint32)sW || scaleAt(&ay, h - 1) >= (uint32)sH) {
            return COMPERR_SoftwareFallback;
        }
        uint32 sp = *(const uint32 *)(sr + REC_BPR) >> 16, dp = *(const uint32 *)(dr + REC_BPR) >> 16;
        const uint8 *srcBase = *(uint8 *const *)(sr + REC_MEMORY);
        uint8 *dst = *(uint8 *const *)(dr + REC_MEMORY) + (uint32)y0 * dp + (uint32)x0 * 4;
        const uint8 *lo = v->mem, *hi = v->mem + v->memSize;
        if (srcBase < lo || srcBase + (uint32)(sH - 1) * sp + (uint32)sW * 4 > hi || dst < lo ||
            dst + (h - 1) * dp + w * 4 > hi || ((uint32)srcBase & 3) || ((uint32)dst & 3) || (sp & 3) || (dp & 3) ||
            (srcBase < dst + (h - 1) * dp + w * 4 && dst < srcBase + (uint32)(sH - 1) * sp + (uint32)sW * 4)) {
            return COMPERR_SoftwareFallback;
        }
        uint32 mode = (override ? 1 : 0) | 4;
        cpuCompositeScaled(v, dst, dp, srcBase, sp, &ax, &ay, w, h, mode, a8);
        if (!vgc_IsCompositor(v, g_IExec->FindTask(NULL))) {
            vgc_Damage(dst, dp, 0, 0, w, h, 4);
        }
        return COMPERR_Success;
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
    const uint8 *src = *(uint8 *const *)(sr + REC_MEMORY) + (uint32)(a.sy + y0 - a.oy) * sp + (uint32)(a.sx + x0 - a.ox) * bpp;
    uint8 *dst = *(uint8 *const *)(dr + REC_MEMORY) + (uint32)y0 * dp + (uint32)x0 * bpp;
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
#ifdef VGC_OPSTATS
    uint32 opsT0 = vgc_Tb();
#endif
    /* 1.27: a factor from a source alpha or mask with a power-of-two a8: only the CPU paths */
    int quirk = compQuirk(a8) != a8 && (mask || !override);
    if (bpp == 2 ? (!quirk && vgc_GpuComposite16(v, dst, dp, src, sp, msk, mp, w, h, mode, a8)) ||
                       cpuComposite16(v, dst, dp, src, sp, msk, mp, w, h, mode, a8)
                 : (!quirk && vgc_GpuComposite(v, dst, dp, src, sp, msk, mp, w, h, mode, a8)) ||
                       (!quirk && vgc_H2DComposite(dst, dp, src, sp, msk, mp, w, h, mode, a8)) ||
                       cpuComposite(v, dst, dp, src, sp, msk, mp, w, h, mode, a8)) {
        /* 1.17: what it wrote goes to the next update, as for the 2D functions (a composite onto
           the shown screen waited for the once-a-second full update); the compositor's own are
           announced by its hooks (compose.c) */
        if (!vgc_IsCompositor(v, g_IExec->FindTask(NULL))) {
            vgc_Damage(dst, dp, 0, 0, w, h, bpp);
        }
#ifdef VGC_OPSTATS
        vgc_OpStat(OPS_COMP, w * h * bpp, opsT0);
#endif
        return COMPERR_Success;
    }
    return COMPERR_SoftwareFallback;
}
