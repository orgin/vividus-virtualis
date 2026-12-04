/* comptest16: checks a board's CompositeTags (slot 50) on a 16-bit (R5G6B5PC) screen against
   graphics.library's software, as comptest does for 32 bits.

     comptest16            run every case, compare the board with the software result
     comptest16 dump N     case N in software only: src, dst, mask and result of the first pixels
     comptest16 time N     case N: time 100 runs through the board and 100 in software

   The kinds a 16-bit composited Workbench uses (vividus.chip's composite log, 2026-12-02):
   R5G6B5PC onto R5G6B5PC opaque (SrcAlphaOverride + IgnoreDestAlpha, SrcAlpha 1.0) and through
   an 8-bit mask (IgnoreDestAlpha); ARGB32 onto R5G6B5PC and R5G6B5PC onto ARGB32, opaque. Every
   bitmap is a friend of the Workbench screen's (board memory); results are compared bit for bit.
   Mixed cases (32 onto 16, 16 onto 32) are shown but not counted: when a board takes 16-bit
   composites, graphics.library converts such a source to the destination's format first and
   hands the board that, so its result is graphics.library's own conversion (a 32-bit source
   through a mask onto 16 bits: one step in a 5-bit channel on some pixels), not the board's. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <graphics/composite.h>
#include <proto/timer.h>
#include <exec/execbase.h>

#define W 300
#define H 96

struct Case {
    const char *name;
    int srcBits, dstBits; /* 16 or 32 */
    uint32 flags;
    int alphaTag;
    uint32 alpha; /* 16.16 */
    int mask;
    int sx, sy, sw, sh, ox, oy;
};

static const struct Case cases[] = {
    {"16>16 opaque 0x11 a1.0", 16, 16, 0x11, 1, 0x10000, 0, 0, 0, W, H, 0, 0},
    {"16>16 mask 0x10 a1.0", 16, 16, 0x10, 1, 0x10000, 1, 0, 0, W, H, 0, 0},
    {"16>16 mask 0x10 a.4", 16, 16, 0x10, 1, 0x6666, 1, 0, 0, W, H, 0, 0},
    {"16>16 override 0x11 a.5", 16, 16, 0x11, 1, 0x8000, 0, 0, 0, W, H, 0, 0},
    {"16>16 override 0x11 a.35", 16, 16, 0x11, 1, 0x5A3C, 0, 0, 0, W, H, 0, 0},
    {"16>16 plain 0x10 a1.0", 16, 16, 0x10, 1, 0x10000, 0, 0, 0, W, H, 0, 0},
    {"16>16 sub opaque 0x11", 16, 16, 0x11, 1, 0x10000, 0, 1, 1, 77, 81, 3, 7},
    {"16>16 sub mask 0x10", 16, 16, 0x10, 1, 0xA000, 1, 7, 3, 133, 59, 101, 29},
    /* chip 1.27: graphics.library's alpha factor (alpha - 1) >> 8, powers of two */
    {"16>16 plain 0x10 E666", 16, 16, 0x10, 1, 0xE666, 0, 0, 0, W, H, 0, 0},
    {"16>16 plain 0x10 8080", 16, 16, 0x10, 1, 0x8080, 0, 0, 0, W, H, 0, 0},
    {"16>16 override 0x11 4000", 16, 16, 0x11, 1, 0x4000, 0, 0, 0, W, H, 0, 0},
    {"16>16 mask 0x10 4040", 16, 16, 0x10, 1, 0x4040, 1, 0, 0, W, H, 0, 0},
    {"16>16 mask 0x10 B333", 16, 16, 0x10, 1, 0xB333, 1, 0, 0, W, H, 0, 0},
    {"16>16 mask 0x10 8000", 16, 16, 0x10, 1, 0x8000, 1, 0, 0, W, H, 0, 0},
    {"16>16 override 0x11 8080", 16, 16, 0x11, 1, 0x8080, 0, 0, 0, W, H, 0, 0},
    {"16>16 plain 0x10 2020", 16, 16, 0x10, 1, 0x2020, 0, 0, 0, W, H, 0, 0},
    {"32>16 opaque 0x11 a1.0", 32, 16, 0x11, 1, 0x10000, 0, 0, 0, W, H, 0, 0},
    {"32>16 src alpha 0x10", 32, 16, 0x10, 1, 0x10000, 0, 0, 0, W, H, 0, 0},
    {"32>16 mask 0x10 a.7", 32, 16, 0x10, 1, 0xB333, 1, 0, 0, W, H, 0, 0},
    {"16>32 opaque 0x11 a1.0", 16, 32, 0x11, 1, 0x10000, 0, 0, 0, W, H, 0, 0},
    {"16>32 mask 0x10 a1.0", 16, 32, 0x10, 1, 0x10000, 1, 0, 0, W, H, 0, 0},
};
#define NCASES (int)(sizeof(cases) / sizeof(cases[0]))

static struct BitMap *src16, *src32, *dst16[2], *dst32[2], *mask;

static uint32 srcPix32(int x, int y) {
    uint32 a = (x * 255 / (W - 1)) & 255;
    uint32 r = (y * 4 + x * 3) & 255, g = (x * 7 + y * 11) & 255, b = (255 - x + y * 5) & 255;
    return a << 24 | r << 16 | g << 8 | b;
}
static uint32 dstPix32(int x, int y) {
    uint32 a = (x * 13 + y * 7) & 255, r = (y * 5) & 255, g = (255 - y * 3) & 255, b = (x * 9) & 255;
    return a << 24 | r << 16 | g << 8 | b;
}
/* 16-bit patterns: every 5/6-bit value appears (the value as the CPU reads it, before the PC
   byte swap) */
static uint16 srcPix16(int x, int y) { return (uint16)(((x * 3 + y * 7) & 31) << 11 | ((x * 5 + y) & 63) << 5 | ((31 - x + y * 3) & 31)); }
static uint16 dstPix16(int x, int y) { return (uint16)(((y * 5) & 31) << 11 | ((63 - y * 3 + x) & 63) << 5 | ((x * 9) & 31)); }
static uint8 maskPix(int x, int y) { return (uint8)((x * 5 + y * 17) & 255); }

static APTR lockBm(struct BitMap *bm, uint8 **base, uint32 *bpr) {
    APTR b = NULL;
    APTR l = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &b, LBM_BytesPerRow, bpr, TAG_DONE);
    *base = b;
    return l;
}
static int fill(struct BitMap *bm, int bits, int isSrc) {
    uint8 *base;
    uint32 bpr;
    APTR l = lockBm(bm, &base, &bpr);
    if (!l) {
        return 0;
    }
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            if (bits == 32) {
                ((uint32 *)(base + y * bpr))[x] = isSrc ? srcPix32(x, y) : dstPix32(x, y);
            } else {
                uint16 v = isSrc ? srcPix16(x, y) : dstPix16(x, y);
                ((uint16 *)(base + y * bpr))[x] = (uint16)(v << 8 | v >> 8); /* PC: little-endian */
            }
        }
    }
    IGraphics->UnlockBitMap(l);
    return 1;
}
static int fillMask(void) {
    uint8 *base;
    uint32 bpr;
    APTR l = lockBm(mask, &base, &bpr);
    if (!l) {
        return 0;
    }
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            base[y * bpr + x] = maskPix(x, y);
        }
    }
    IGraphics->UnlockBitMap(l);
    return 1;
}

static uint32 bufA[W * H], bufB[W * H];

/* the result as 32-bit values (16-bit pixels: the CPU's view after the PC byte swap) */
static int readOut(struct BitMap *bm, int bits, uint32 *buf) {
    uint8 *base;
    uint32 bpr;
    APTR l = lockBm(bm, &base, &bpr);
    if (!l) {
        return 0;
    }
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            if (bits == 32) {
                buf[y * W + x] = ((uint32 *)(base + y * bpr))[x];
            } else {
                uint16 v = ((uint16 *)(base + y * bpr))[x];
                buf[y * W + x] = (uint16)(v << 8 | v >> 8);
            }
        }
    }
    IGraphics->UnlockBitMap(l);
    return 1;
}

static uint32 run(const struct Case *c, struct BitMap *dst, uint32 extraFlags) {
    struct TagItem tags[24];
    int n = 0;
#define TAG(t, d) (tags[n].ti_Tag = (t), tags[n].ti_Data = (uint32)(d), n++)
    TAG(COMPTAG_SrcX, c->sx);
    TAG(COMPTAG_SrcY, c->sy);
    TAG(COMPTAG_SrcWidth, c->sw);
    TAG(COMPTAG_SrcHeight, c->sh);
    TAG(COMPTAG_DestX, 0);
    TAG(COMPTAG_DestY, 0);
    TAG(COMPTAG_DestWidth, W);
    TAG(COMPTAG_DestHeight, H);
    TAG(COMPTAG_OffsetX, c->ox);
    TAG(COMPTAG_OffsetY, c->oy);
    TAG(COMPTAG_Flags, c->flags | extraFlags);
    if (c->alphaTag) {
        TAG(COMPTAG_SrcAlpha, c->alpha);
    }
    if (c->mask) {
        TAG(COMPTAG_SrcAlphaMask, mask);
    }
    TAG(TAG_DONE, 0);
    return IGraphics->CompositeTagList(COMPOSITE_Src_Over_Dest, c->srcBits == 32 ? src32 : src16, dst, tags);
}

static struct BitMap *dstOf(const struct Case *c, int k) { return c->dstBits == 32 ? dst32[k] : dst16[k]; }

static int compareCase(int i) {
    const struct Case *c = &cases[i];
    struct BitMap *a = dstOf(c, 0), *b = dstOf(c, 1);
    if (!fill(a, c->dstBits, 0) || !fill(b, c->dstBits, 0)) {
        printf("%-26s cannot lock the destination\n", c->name);
        return 1;
    }
    uint32 ra = run(c, a, COMPFLAG_ForceSoftware);
    uint32 rb = run(c, b, 0);
    IGraphics->WaitBlit();
    if (!readOut(a, c->dstBits, bufA) || !readOut(b, c->dstBits, bufB)) {
        printf("%-26s cannot read back\n", c->name);
        return 1;
    }
    int diff = 0, first = -1;
    for (int p = 0; p < W * H; p++) {
        if (bufA[p] != bufB[p] && diff++ == 0) {
            first = p;
        }
    }
    if (diff) {
        int x = first % W, y = first / W;
        printf("%-26s DIFFERS: %d pixels; first %d,%d: software %08lx, board %08lx rc %lu/%lu\n", c->name, diff, x, y,
               bufA[first], bufB[first], ra, rb);
        return 1;
    }
    printf("%-26s same (rc %lu/%lu)\n", c->name, ra, rb);
    return 0;
}

static void dumpCase(int i, int count) {
    const struct Case *c = &cases[i];
    struct BitMap *a = dstOf(c, 0);
    fill(a, c->dstBits, 0);
    run(c, a, COMPFLAG_ForceSoftware);
    IGraphics->WaitBlit();
    readOut(a, c->dstBits, bufA);
    printf("case %d %s\n", i, c->name);
    for (int p = 0; p < count && p < W * H; p++) {
        int x = p % W, y = p / W;
        int sx = x - c->ox + c->sx, sy = y - c->oy + c->sy;
        uint32 s = c->srcBits == 32 ? srcPix32(sx, sy) : srcPix16(sx, sy);
        uint32 d = c->dstBits == 32 ? dstPix32(x, y) : dstPix16(x, y);
        printf("%d %d %08lx %08lx %02x %08lx\n", x, y, s, d, maskPix(sx, sy), bufA[p]);
    }
}

static void timeCase(int i) {
    const struct Case *c = &cases[i];
    struct TimeVal t0, t1;
    struct Library *tb = (struct Library *)IExec->FindName(&((struct ExecBase *)SysBase)->DeviceList, "timer.device");
    struct TimerIFace *IT = (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL);
    for (int sw = 0; sw < 2; sw++) {
        IT->GetUpTime(&t0);
        for (int k = 0; k < 100; k++) {
            run(c, dstOf(c, 0), sw ? COMPFLAG_ForceSoftware : 0);
        }
        IGraphics->WaitBlit();
        IT->GetUpTime(&t1);
        double us = (t1.Seconds - t0.Seconds) * 1e6 + ((double)t1.Microseconds - t0.Microseconds);
        printf("%-26s %s: %.0f us per call (%dx%d)\n", c->name, sw ? "software" : "board   ", us / 100, c->sw, c->sh);
    }
    IExec->DropInterface((struct Interface *)IT);
}

int main(int argc, char **argv) {
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    if (!scr) {
        printf("no screen\n");
        return 20;
    }
    struct BitMap *sbm = scr->RastPort.BitMap;
    if (IGraphics->GetBitMapAttr(sbm, BMA_BYTESPERPIXEL) != 2) {
        printf("needs a 16-bit Workbench screen\n");
        IIntuition->UnlockPubScreen(NULL, scr);
        return 20;
    }
#define BM(bits, pf) IGraphics->AllocBitMapTags(W, H, bits, BMATags_Friend, sbm, BMATags_PixelFormat, pf, \
                                                BMATags_Displayable, TRUE, TAG_DONE)
    src16 = BM(16, PIXF_R5G6B5PC);
    src32 = BM(32, PIXF_A8R8G8B8);
    for (int k = 0; k < 2; k++) {
        dst16[k] = BM(16, PIXF_R5G6B5PC);
        dst32[k] = BM(32, PIXF_A8R8G8B8);
    }
    mask = BM(8, PIXF_ALPHA8);
    int rc = 0;
    if (!src16 || !src32 || !dst16[0] || !dst16[1] || !dst32[0] || !dst32[1] || !mask || !fill(src16, 16, 1) ||
        !fill(src32, 32, 1) || !fillMask()) {
        printf("no bitmaps\n");
        rc = 20;
    } else if (argc >= 3 && !strcmp(argv[1], "dump")) {
        dumpCase(atoi(argv[2]) % NCASES, argc >= 4 ? atoi(argv[3]) : 600);
    } else if (argc == 3 && !strcmp(argv[1], "time")) {
        timeCase(atoi(argv[2]) % NCASES);
    } else {
        int bad = 0, counted = 0;
        for (int i = 0; i < NCASES; i++) {
            int d = compareCase(i);
            if (cases[i].srcBits == cases[i].dstBits) {
                bad += d;
                counted++;
            } else if (d) {
                printf("    (mixed formats: shown, not counted)\n");
            }
        }
        printf("%s: %d of %d cases differ\n", bad ? "FAIL" : "PASS", bad, counted);
        rc = bad ? 5 : 0;
    }
    IGraphics->FreeBitMap(src16);
    IGraphics->FreeBitMap(src32);
    for (int k = 0; k < 2; k++) {
        IGraphics->FreeBitMap(dst16[k]);
        IGraphics->FreeBitMap(dst32[k]);
    }
    IGraphics->FreeBitMap(mask);
    IIntuition->UnlockPubScreen(NULL, scr);
    return rc;
}
