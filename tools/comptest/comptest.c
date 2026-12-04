/* comptest: checks a board's CompositeTags (slot 50) against graphics.library's software.

     comptest            run every case, compare the board with the software result
     comptest dump N     case N in software only: print the first pixels (src, dst, mask, result)
     comptest time N     case N: time 100 runs through the board and 100 in software

   Each case composites a pattern source (all alpha values, varied colours) over a pattern
   destination, both ARGB32 bitmaps in board memory (friends of the Workbench screen's
   bitmap), sometimes through an 8-bit alpha mask, once with COMPFLAG_ForceSoftware
   (graphics.library itself) and once without (the board, or graphics.library when the board
   answers COMPERR_SoftwareFallback). All 32 bits of every destination pixel are compared. */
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
    uint32 flags;
    int alphaTag;     /* 0: no COMPTAG_SrcAlpha */
    uint32 alpha;     /* 16.16 */
    int mask;
    int sx, sy, sw, sh, ox, oy; /* source rectangle and where it goes */
    uint32 scaleX, scaleY;      /* 16.16, 0: none */
    int destAlphaTag;
    uint32 destAlpha;
};

static const struct Case cases[] = {
    {"opaque 0x11 a1.0", 0x11, 1, 0x10000, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"override 0x11 a.5", 0x11, 1, 0x8000, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"override 0x11 a.35", 0x11, 1, 0x5A3C, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"src alpha 0x10 a1.0", 0x10, 1, 0x10000, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"src alpha 0x10 a.61", 0x10, 1, 0x9C40, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"mask 0x10 a1.0", 0x10, 1, 0x10000, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"mask 0x10 a.4", 0x10, 1, 0x6666, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"plain 0x0", 0x00, 0, 0, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"plain 0x0 a.25", 0x00, 1, 0x4000, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"mask 0x0 a.8", 0x00, 1, 0xCCCC, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"override+mask 0x11", 0x11, 1, 0xB000, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"sub rect 0x10 a.75", 0x10, 1, 0xC000, 0, 13, 5, 101, 37, 37, 11, 0, 0, 0, 0},
    {"sub rect mask 0x10", 0x10, 1, 0xA000, 1, 7, 3, 133, 59, 101, 29, 0, 0, 0, 0},
    {"sub rect opaque 0x11", 0x11, 1, 0x10000, 0, 1, 1, 77, 81, 3, 7, 0, 0, 0, 0},
    {"dest alpha 0x2", 0x02, 0, 0, 0, 0, 0, W, H, 0, 0, 0, 0, 1, 0x8000},
    {"scaled 0x10 a.9", 0x10, 1, 0xE666, 0, 0, 0, 150, 48, 0, 0, 0x18000, 0x14000, 0, 0},
    {"scaled down 0x10", 0x10, 1, 0x10000, 0, 0, 0, W, H, 0, 0, 0x8000, 0xC000, 0, 0},
    /* chip 1.27 takes scaled composites: the Workbench's kinds (a theme strip stretched across or
       down, translucent), both axes, downscales, clipping at the bitmap's edges, scales next to
       1.0; SrcFilter stays graphics.library's */
    {"scaled x 2.34 a.5", 0x10, 1, 0x7F7F, 0, 0, 10, 128, 16, 0, 20, 0x25666, 0x10000, 0, 0},
    {"scaled y 4.5 a.75", 0x10, 1, 0xBFBF, 0, 34, 0, 18, 20, 100, 2, 0x10000, 0x48000, 0, 0},
    {"scaled both 0x11 a.7", 0x11, 1, 0xB333, 0, 5, 3, 100, 40, 10, 5, 0x2A000, 0x1A000, 0, 0},
    {"scaled both 0x11 a1", 0x11, 1, 0x10000, 0, 5, 3, 100, 40, 10, 5, 0x2A000, 0x1A000, 0, 0},
    {"scaled down 0x10 a.45", 0x10, 1, 0x7333, 0, 0, 0, W, H, 3, 1, 0x6000, 0x9000, 0, 0},
    {"scaled clip 0x10 a.6", 0x10, 1, 0x9999, 0, 7, 2, 120, 40, -17, -9, 0x30000, 0x24000, 0, 0},
    {"scaled near 1 0x10", 0x10, 1, 0xF000, 0, 0, 0, 299, 95, 0, 0, 0x10001, 0xFFFF, 0, 0},
    {"scaled x 14.5 a.5", 0x10, 1, 0x7F7F, 0, 0, 30, 20, 16, 2, 40, 0xE8800, 0x10000, 0, 0},
    {"scaled filter 0x14", 0x14, 1, 0xC000, 0, 0, 0, 150, 48, 0, 0, 0x18000, 0x14000, 0, 0},
    {"scaled both 0x10 B3B3", 0x10, 1, 0xB3B3, 0, 5, 3, 100, 40, 10, 5, 0x2A000, 0x1A000, 0, 0},
    {"scaled both 0x11 E6E6", 0x11, 1, 0xE6E6, 0, 5, 3, 100, 40, 10, 5, 0x2A000, 0x1A000, 0, 0},
    {"scaled down 0x10 7373", 0x10, 1, 0x7373, 0, 0, 0, W, H, 3, 1, 0x6000, 0x9000, 0, 0},
    /* SrcAlpha: graphics.library's factor is (alpha - 1) >> 8, and a power of two has no
       base-255 case for source alphas and masks (chip 1.27; 1.26 rounded and was off for these) */
    {"src alpha 0x10 E666", 0x10, 1, 0xE666, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"src alpha 0x10 4000", 0x10, 1, 0x4000, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"override 0x11 80FF", 0x11, 1, 0x80FF, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"mask 0x10 B333", 0x10, 1, 0xB333, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"src alpha 0x10 E6E6", 0x10, 1, 0xE6E6, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"mask 0x10 4040", 0x10, 1, 0x4040, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"override 0x11 0101", 0x11, 1, 0x0101, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"src alpha 0x10 8080", 0x10, 1, 0x8080, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"override 0x11 8080", 0x11, 1, 0x8080, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"mask 0x10 8000", 0x10, 1, 0x8000, 1, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"plain 0x0 a 2020", 0x00, 1, 0x2020, 0, 0, 0, W, H, 0, 0, 0, 0, 0, 0},
    {"sub rect 0x10 4080", 0x10, 1, 0x4080, 0, 13, 5, 101, 37, 37, 11, 0, 0, 0, 0},
    {"scaled 0x10 8080", 0x10, 1, 0x8080, 0, 0, 0, 150, 48, 0, 0, 0x18000, 0x14000, 0, 0},
};
#define NCASES (int)(sizeof(cases) / sizeof(cases[0]))

static struct BitMap *src, *dstA, *dstB, *mask;

static uint32 srcPix(int x, int y) {
    uint32 a = (x * 255 / (W - 1)) & 255;
    uint32 r = (y * 4 + x * 3) & 255, g = (x * 7 + y * 11) & 255, b = (255 - x + y * 5) & 255;
    return a << 24 | r << 16 | g << 8 | b;
}
static uint32 dstPix(int x, int y) {
    uint32 a = (x * 13 + y * 7) & 255, r = (y * 5) & 255, g = (255 - y * 3) & 255, b = (x * 9) & 255;
    return a << 24 | r << 16 | g << 8 | b;
}
static uint8 maskPix(int x, int y) { return (uint8)((x * 5 + y * 17) & 255); }

static int fill32(struct BitMap *bm, uint32 (*f)(int, int)) {
    APTR base = NULL;
    uint32 bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    if (!lock) {
        return 0;
    }
    for (int y = 0; y < H; y++) {
        uint32 *row = (uint32 *)((uint8 *)base + y * bpr);
        for (int x = 0; x < W; x++) {
            row[x] = f(x, y);
        }
    }
    IGraphics->UnlockBitMap(lock);
    return 1;
}

static int fillMask(void) {
    APTR base = NULL;
    uint32 bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(mask, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    if (!lock) {
        return 0;
    }
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            ((uint8 *)base)[y * bpr + x] = maskPix(x, y);
        }
    }
    IGraphics->UnlockBitMap(lock);
    return 1;
}

static uint32 bufA[W * H], bufB[W * H];

static int read32(struct BitMap *bm, uint32 *buf) {
    APTR base = NULL;
    uint32 bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    if (!lock) {
        return 0;
    }
    for (int y = 0; y < H; y++) {
        memcpy(buf + y * W, (uint8 *)base + y * bpr, W * 4);
    }
    IGraphics->UnlockBitMap(lock);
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
    if (c->destAlphaTag) {
        TAG(COMPTAG_DestAlpha, c->destAlpha);
    }
    if (c->mask) {
        TAG(COMPTAG_SrcAlphaMask, mask);
    }
    if (c->scaleX) {
        TAG(COMPTAG_ScaleX, c->scaleX);
        TAG(COMPTAG_ScaleY, c->scaleY);
    }
    TAG(TAG_DONE, 0);
    return IGraphics->CompositeTagList(COMPOSITE_Src_Over_Dest, src, dst, tags);
}

static int compareCase(int i) {
    const struct Case *c = &cases[i];
    if (!fill32(dstA, dstPix) || !fill32(dstB, dstPix)) {
        printf("%-22s cannot lock the destination\n", c->name);
        return 1;
    }
    uint32 ra = run(c, dstA, COMPFLAG_ForceSoftware);
    uint32 rb = run(c, dstB, 0);
    IGraphics->WaitBlit();
    if (!read32(dstA, bufA) || !read32(dstB, bufB)) {
        printf("%-22s cannot read back\n", c->name);
        return 1;
    }
    int diff = 0, first = -1, maxd = 0, alphaOnly = 0;
    for (int p = 0; p < W * H; p++) {
        if (bufA[p] != bufB[p]) {
            if (diff++ == 0) {
                first = p;
            }
            if ((bufA[p] & 0xFFFFFF) == (bufB[p] & 0xFFFFFF)) {
                alphaOnly++;
            }
            for (int k = 0; k < 32; k += 8) {
                int d = abs((int)((bufA[p] >> k) & 255) - (int)((bufB[p] >> k) & 255));
                if (d > maxd) {
                    maxd = d;
                }
            }
        }
    }
    if (diff) {
        int x = first % W, y = first / W;
        printf("%-22s DIFFERS: %d pixels (%d alpha only), max %d; first %d,%d: software %08lx, board %08lx "
               "(dst %08lx) rc %lu/%lu\n",
               c->name, diff, alphaOnly, maxd, x, y, bufA[first], bufB[first], dstPix(x, y), ra, rb);
        return 1;
    }
    printf("%-22s same (rc %lu/%lu)\n", c->name, ra, rb);
    return 0;
}

static void dumpCase(int i) {
    const struct Case *c = &cases[i];
    fill32(dstA, dstPix);
    run(c, dstA, COMPFLAG_ForceSoftware);
    IGraphics->WaitBlit();
    read32(dstA, bufA);
    printf("case %d %s\n", i, c->name);
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < W; x += 1) {
            int sx = x - c->ox + c->sx, sy = y - c->oy + c->sy;
            printf("%d,%d src %08lx dst %08lx mask %02x -> %08lx\n", x, y, srcPix(sx, sy), dstPix(x, y),
                   maskPix(sx, sy), bufA[y * W + x]);
        }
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
            run(c, dstA, sw ? COMPFLAG_ForceSoftware : 0);
        }
        IGraphics->WaitBlit();
        IT->GetUpTime(&t1);
        double us = (t1.Seconds - t0.Seconds) * 1e6 + ((double)t1.Microseconds - t0.Microseconds);
        printf("%-22s %s: %.0f us per call (%dx%d)\n", c->name, sw ? "software" : "board   ", us / 100, c->sw, c->sh);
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
    if (IGraphics->GetBitMapAttr(sbm, BMA_BYTESPERPIXEL) != 4) {
        printf("needs a 32-bit Workbench screen\n");
        IIntuition->UnlockPubScreen(NULL, scr);
        return 20;
    }
    src = IGraphics->AllocBitMapTags(W, H, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                     BMATags_Displayable, TRUE, TAG_DONE);
    dstA = IGraphics->AllocBitMapTags(W, H, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                      BMATags_Displayable, TRUE, TAG_DONE);
    dstB = IGraphics->AllocBitMapTags(W, H, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                      BMATags_Displayable, TRUE, TAG_DONE);
    mask = IGraphics->AllocBitMapTags(W, H, 8, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_ALPHA8,
                                      BMATags_Displayable, TRUE, TAG_DONE);
    int rc = 0;
    if (!src || !dstA || !dstB || !mask || !fill32(src, srcPix) || !fillMask()) {
        printf("no bitmaps (src %p dst %p %p mask %p)\n", src, dstA, dstB, mask);
        rc = 20;
    } else if (argc == 3 && !strcmp(argv[1], "dump")) {
        dumpCase(atoi(argv[2]) % NCASES);
    } else if (argc == 3 && !strcmp(argv[1], "time")) {
        timeCase(atoi(argv[2]) % NCASES);
    } else {
        int bad = 0;
        for (int i = 0; i < NCASES; i++) {
            bad += compareCase(i);
        }
        printf("%s: %d of %d cases differ\n", bad ? "FAIL" : "PASS", bad, NCASES);
        rc = bad ? 5 : 0;
    }
    IGraphics->FreeBitMap(src);
    IGraphics->FreeBitMap(dstA);
    IGraphics->FreeBitMap(dstB);
    IGraphics->FreeBitMap(mask);
    IIntuition->UnlockPubScreen(NULL, scr);
    return rc;
}
