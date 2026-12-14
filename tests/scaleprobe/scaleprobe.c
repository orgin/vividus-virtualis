/* scaleprobe: which source pixel graphics.library's software CompositeTags samples for each
   destination pixel of a scaled composite (32-bit screens). The source's pixels hold their own
   coordinates (R = x, G = y, B = x ^ y, A = 255); an opaque composite (SrcAlphaOverride +
   IgnoreDestAlpha, SrcAlpha 1.0, ForceSoftware) then shows the sample per destination pixel,
   and B shows whether pixels were blended (filtering) instead of picked.

     scaleprobe SX SY SRCX SRCY SRCW SRCH OFFX OFFY [FLAGS ALPHA [DESTX DESTY DESTW DESTH]]\n       (scales and alpha 16.16, hex ok)

   Prints the destination's covered rectangle, then for row OFFY+1 the source x of each covered
   destination x, and for column OFFX+1 the source y of each covered destination y; "?" marks a
   pixel whose B does not match its R and G (blended). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <graphics/composite.h>

#define SW 256
#define SH 256
#define DW 2000
#define DH 600
#define FILL 0xFF0102FFu /* B != R ^ G: no source pixel looks like it */

static int fill(struct BitMap *bm, int w, int h, int coords) {
    APTR base = NULL;
    uint32 bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    if (!lock) return 0;
    for (int y = 0; y < h; y++) {
        uint32 *row = (uint32 *)((uint8 *)base + y * bpr);
        for (int x = 0; x < w; x++) row[x] = coords ? 0xFF000000u | x << 16 | y << 8 | ((x ^ y) & 255) : FILL;
    }
    IGraphics->UnlockBitMap(lock);
    return 1;
}

/* scaleprobe ea SX SY ALPHA [FLAGS]: the blend factor graphics.library's software uses for each
   source alpha 0..255 (a 256x1 source of alpha x, R 255, G 0 over a destination of R 0, G 255):
   R = (255 * ea) >> 8 and G = (255 * (255 - ea)) >> 8 give ea; prints them in rows of 16 */
static int eaProbe(int argc, char **argv) {
    uint32 sx = strtoul(argv[2], NULL, 0), sy = strtoul(argv[3], NULL, 0), alpha = strtoul(argv[4], NULL, 0);
    uint32 flags = argc > 5 ? strtoul(argv[5], NULL, 0) : 0x10;
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    struct BitMap *sbm = scr->RastPort.BitMap;
    struct BitMap *src = IGraphics->AllocBitMapTags(256, 4, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                                    BMATags_Displayable, TRUE, TAG_DONE);
    struct BitMap *dst = IGraphics->AllocBitMapTags(1024, 16, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                                    BMATags_Displayable, TRUE, TAG_DONE);
    APTR base = NULL;
    uint32 bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(src, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 256; x++) ((uint32 *)((uint8 *)base + y * bpr))[x] = (uint32)x << 24 | 0xFF0000;
    IGraphics->UnlockBitMap(lock);
    lock = IGraphics->LockBitMapTags(dst, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 1024; x++) ((uint32 *)((uint8 *)base + y * bpr))[x] = 0x0000FF00;
    IGraphics->UnlockBitMap(lock);
    IGraphics->CompositeTags(COMPOSITE_Src_Over_Dest, src, dst, COMPTAG_ScaleX, sx, COMPTAG_ScaleY, sy, COMPTAG_SrcX, 0,
                             COMPTAG_SrcY, 0, COMPTAG_SrcWidth, 256, COMPTAG_SrcHeight, 1, COMPTAG_OffsetX, 0,
                             COMPTAG_OffsetY, 0, COMPTAG_DestX, 0, COMPTAG_DestY, 0, COMPTAG_DestWidth, 1024,
                             COMPTAG_DestHeight, 16, COMPTAG_SrcAlpha, alpha, COMPTAG_Flags, flags | COMPFLAG_ForceSoftware,
                             TAG_DONE);
    IGraphics->WaitBlit();
    lock = IGraphics->LockBitMapTags(dst, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    const uint32 *row = (const uint32 *)base;
    uint32 w = sx == 0x10000 ? 256 : (256 * sx) >> 16;
    int last = -1;
    for (uint32 x = 0; x < w; x++) {
        /* the source alpha this pixel sampled: R/G tell ea only; find it from the sampling rule */
        uint32 p = row[x], r = (p >> 16) & 255, g = (p >> 8) & 255;
        int ea = -1;
        for (int e = 0; e < 256; e++)
            if (((255 * e) >> 8) == (int)r && ((255 * (255 - e)) >> 8) == (int)g) { ea = e; break; }
        uint32 sa = sx == 0x10000 ? x : 0; /* unscaled: pixel x has alpha x */
        if (sx != 0x10000) {
            uint64 invF = (1ULL << 32) / sx;
            sa = x ? (uint32)((x * invF - 1) >> 16) : 0;
        }
        if ((int)sa == last) continue;
        last = (int)sa;
        printf("%3lu:%3d%s", sa, ea, (sa % 16) == 15 ? "\n" : " ");
    }
    printf("\n");
    IGraphics->UnlockBitMap(lock);
    IGraphics->FreeBitMap(src);
    IGraphics->FreeBitMap(dst);
    IIntuition->UnlockPubScreen(NULL, scr);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 5 && !strcmp(argv[1], "ea")) {
        return eaProbe(argc, argv);
    }
    if (argc < 9) {
        printf("usage: scaleprobe SX SY SRCX SRCY SRCW SRCH OFFX OFFY [FLAGS ALPHA]\n");
        return 5;
    }
    uint32 v[10];
    for (int i = 0; i < 8; i++) v[i] = strtoul(argv[i + 1], NULL, 0);
    uint32 flags = argc > 9 ? strtoul(argv[9], NULL, 0) : 0x11, alpha = argc > 10 ? strtoul(argv[10], NULL, 0) : 0x10000;
    int32 dx = argc > 14 ? strtol(argv[11], NULL, 0) : 0, dy = argc > 14 ? strtol(argv[12], NULL, 0) : 0;
    int32 dw = argc > 14 ? strtol(argv[13], NULL, 0) : DW, dh = argc > 14 ? strtol(argv[14], NULL, 0) : DH;
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    struct BitMap *sbm = scr->RastPort.BitMap;
    struct BitMap *src = IGraphics->AllocBitMapTags(SW, SH, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                                    BMATags_Displayable, TRUE, TAG_DONE);
    struct BitMap *dst = IGraphics->AllocBitMapTags(DW, DH, 32, BMATags_Friend, sbm, BMATags_PixelFormat, PIXF_A8R8G8B8,
                                                    BMATags_Displayable, TRUE, TAG_DONE);
    if (!src || !dst || !fill(src, SW, SH, 1) || !fill(dst, DW, DH, 0)) {
        printf("no bitmaps\n");
        return 20;
    }
    uint32 rc = IGraphics->CompositeTags(COMPOSITE_Src_Over_Dest, src, dst, COMPTAG_ScaleX, v[0], COMPTAG_ScaleY, v[1],
                                         COMPTAG_SrcX, v[2], COMPTAG_SrcY, v[3], COMPTAG_SrcWidth, v[4],
                                         COMPTAG_SrcHeight, v[5], COMPTAG_OffsetX, v[6], COMPTAG_OffsetY, v[7],
                                         COMPTAG_DestX, dx, COMPTAG_DestY, dy, COMPTAG_DestWidth, dw, COMPTAG_DestHeight, dh,
                                         COMPTAG_SrcAlpha, alpha, COMPTAG_Flags, flags | COMPFLAG_ForceSoftware, TAG_DONE);
    IGraphics->WaitBlit();
    APTR base = NULL;
    uint32 bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(dst, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    int x0 = DW, y0 = DH, x1 = -1, y1 = -1;
    for (int y = 0; y < DH; y++) {
        const uint32 *row = (const uint32 *)((uint8 *)base + y * bpr);
        for (int x = 0; x < DW; x++) {
            if (row[x] != FILL) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }
    printf("rc %lu covered x %d..%d (%d) y %d..%d (%d)\n", rc, x0, x1, x1 - x0 + 1, y0, y1, y1 - y0 + 1);
    if (x1 >= 0) {
        int ry = y0 + 1 <= y1 ? y0 + 1 : y0, cx = x0 + 1 <= x1 ? x0 + 1 : x0;
        const uint32 *row = (const uint32 *)((uint8 *)base + ry * bpr);
        printf("row %d sx:", ry);
        for (int x = x0; x <= x1; x++) {
            uint32 p = row[x], sx = (p >> 16) & 255, sy = (p >> 8) & 255;
            printf(" %lu%s", sx, (p & 255) == ((sx ^ sy) & 255) ? "" : "?");
        }
        printf("\ncol %d sy:", cx);
        for (int y = y0; y <= y1; y++) {
            uint32 p = ((const uint32 *)((uint8 *)base + y * bpr))[cx], sx = (p >> 16) & 255, sy = (p >> 8) & 255;
            printf(" %lu%s", sy, (p & 255) == ((sx ^ sy) & 255) ? "" : "?");
        }
        printf("\n");
        uint32 p = row[x0 + (x1 - x0) / 2];
        printf("middle pixel %08lx\n", p);
    }
    IGraphics->UnlockBitMap(lock);
    IGraphics->FreeBitMap(src);
    IGraphics->FreeBitMap(dst);
    IIntuition->UnlockPubScreen(NULL, scr);
    return 0;
}
