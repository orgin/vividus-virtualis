/* gfxtest: checks a board's 2D drawing against graphics.library's own.

     gfxtest record FILE    draw the tests into a window, save what each shows
     gfxtest compare FILE   draw them again, compare with FILE

   Record with a board that leaves drawing to graphics.library (direct access), compare with
   one that draws through its own functions (a blitter board: BlitTemplate, BlitPattern,
   DrawLine, InvertRect, planar blits, minterm blits), on the same screen mode: the window
   opens at the same place, so pattern phases and the palette are the same. Each test prints
   the number of differing pixels and the first difference. Colours are set as ARGB where
   they can be (RPTAG_APenColor/BPenColor). Needs a 15/16/24/32-bit screen. */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <graphics/gfxmacros.h>
#include <graphics/rpattr.h>

#define W 320
#define H 160

static uint32 bufA[W * H], bufB[W * H];
static UWORD areaPat[4] = {0xF0F0, 0x0F0F, 0xAAAA, 0x5555};

typedef void (*DrawFn)(struct RastPort *rp, int x0, int y0);

static void colours(struct RastPort *rp, uint32 a, uint32 b, uint32 mode) {
    IGraphics->SetRPAttrs(rp, RPTAG_APenColor, a, RPTAG_BPenColor, b, RPTAG_DrMd, mode, TAG_DONE);
}

static struct TextFont *topaz;

static void textAt(struct RastPort *rp, int x, int y, const char *s, uint32 mode) {
    IGraphics->SetFont(rp, topaz);
    colours(rp, 0xFFFFD000, 0xFF2040C0, mode);
    IGraphics->Move(rp, x, y + rp->TxBaseline);
    IGraphics->Text(rp, s, strlen(s));
}

static void tJam1(struct RastPort *rp, int x0, int y0) { textAt(rp, x0 + 5, y0 + 5, "Template JAM1 0123 gfxtest", JAM1); }
static void tJam2(struct RastPort *rp, int x0, int y0) { textAt(rp, x0 + 7, y0 + 30, "Template JAM2 ABCD xyz!?", JAM2); }
static void tCompl(struct RastPort *rp, int x0, int y0) {
    colours(rp, 0xFF808080, 0, JAM1);
    IGraphics->RectFill(rp, x0 + 2, y0 + 50, x0 + 200, y0 + 70);
    textAt(rp, x0 + 9, y0 + 55, "COMPLEMENT text", COMPLEMENT);
}
static void tInv(struct RastPort *rp, int x0, int y0) { textAt(rp, x0 + 3, y0 + 80, "JAM2 INVERSVID", JAM2 | INVERSVID); }
static void tPat1(struct RastPort *rp, int x0, int y0) {
    colours(rp, 0xFF00C000, 0xFF400040, JAM1);
    SetAfPt(rp, areaPat, 2);
    IGraphics->RectFill(rp, x0 + 13, y0 + 7, x0 + 150, y0 + 90);
    SetAfPt(rp, NULL, 0);
}
static void tPat2(struct RastPort *rp, int x0, int y0) {
    colours(rp, 0xFF00C000, 0xFF400040, JAM2);
    SetAfPt(rp, areaPat, 2);
    IGraphics->RectFill(rp, x0 + 101, y0 + 33, x0 + 290, y0 + 140);
    SetAfPt(rp, NULL, 0);
}
static void tLines(struct RastPort *rp, int x0, int y0) {
    colours(rp, 0xFFE0E0E0, 0, JAM1);
    for (int i = 0; i < 12; i++) {
        IGraphics->Move(rp, x0 + 160, y0 + 80);
        IGraphics->Draw(rp, x0 + 10 + i * 27, y0 + (i & 1 ? 5 : 150));
    }
    IGraphics->Move(rp, x0 + 5, y0 + 79);
    IGraphics->Draw(rp, x0 + 310, y0 + 79);
    IGraphics->Move(rp, x0 + 70, y0 + 3);
    IGraphics->Draw(rp, x0 + 70, y0 + 155);
}
static void tLinePat(struct RastPort *rp, int x0, int y0) {
    colours(rp, 0xFFFF4040, 0xFF4040FF, JAM2);
    SetDrPt(rp, 0xF0C3);
    for (int i = 0; i < 6; i++) {
        IGraphics->Move(rp, x0 + 3, y0 + 10 + i * 20);
        IGraphics->Draw(rp, x0 + 300 - i * 30, y0 + 140 - i * 7);
    }
    SetDrPt(rp, 0xFFFF);
}
static void tInvert(struct RastPort *rp, int x0, int y0) {
    colours(rp, 0xFF305070, 0, JAM1);
    IGraphics->RectFill(rp, x0 + 0, y0 + 0, x0 + 200, y0 + 100);
    colours(rp, 0xFFFFFFFF, 0, COMPLEMENT);
    IGraphics->RectFill(rp, x0 + 50, y0 + 30, x0 + 300, y0 + 150);
}

static struct BitMap *planar, *srcRtg;

static void tPlanar(struct RastPort *rp, int x0, int y0) {
    IGraphics->BltBitMapRastPort(planar, 3, 2, rp, x0 + 11, y0 + 9, 290, 140, 0xC0);
}
static void minterm(struct RastPort *rp, int x0, int y0, UBYTE mt) {
    colours(rp, 0xFF20A0E0, 0, JAM1);
    IGraphics->RectFill(rp, x0 + 0, y0 + 0, x0 + 319, y0 + 79);
    IGraphics->BltBitMapRastPort(srcRtg, 5, 3, rp, x0 + 17, y0 + 21, 260, 120, mt);
}
static void tMtCopy(struct RastPort *rp, int x0, int y0) { minterm(rp, x0, y0, 0xC0); }
static void tMtXor(struct RastPort *rp, int x0, int y0) { minterm(rp, x0, y0, 0x60); }
static void tMtNotS(struct RastPort *rp, int x0, int y0) { minterm(rp, x0, y0, 0x30); }
static void tMtNotD(struct RastPort *rp, int x0, int y0) { minterm(rp, x0, y0, 0x50); }
static void tMtAnd(struct RastPort *rp, int x0, int y0) { minterm(rp, x0, y0, 0x80); }
static void tScroll(struct RastPort *rp, int x0, int y0) {
    tLines(rp, x0, y0);
    IGraphics->ScrollRaster(rp, 13, -7, x0 + 20, y0 + 10, x0 + 290, y0 + 140);
}

static const struct {
    const char *name;
    DrawFn fn;
} tests[] = {
    {"text JAM1", tJam1},          {"text JAM2", tJam2},     {"text COMPLEMENT", tCompl}, {"text INVERSVID", tInv},
    {"pattern JAM1", tPat1},       {"pattern JAM2", tPat2},  {"lines", tLines},          {"line pattern", tLinePat},
    {"COMPLEMENT fill", tInvert},  {"planar blit", tPlanar}, {"minterm copy", tMtCopy},  {"minterm xor", tMtXor},
    {"minterm not src", tMtNotS},  {"minterm not dst", tMtNotD}, {"minterm and", tMtAnd}, {"scroll", tScroll},
};

/* gfxtest lines: single lines, each printed as the pixels it set ('F' foreground, 'B'
   background) in drawing order of x within each row, to compare two boards' DrawLine */
static int lineProbe(void) {
    static const struct {
        int x0, y0, x1, y1;
        UWORD ptrn;
        uint32 mode;
    } ln[] = {{0, 0, 10, 3, 0xFFFF, JAM1}, {0, 0, 3, 10, 0xFFFF, JAM1}, {10, 0, 0, 3, 0xFFFF, JAM1},
              {0, 3, 10, 0, 0xFFFF, JAM1}, {0, 0, 7, 7, 0xFFFF, JAM1},  {0, 0, 9, 4, 0xFFFF, JAM1},
              {0, 2, 15, 2, 0xF0C3, JAM2}, {2, 0, 2, 15, 0xF0C3, JAM2}, {0, 0, 15, 6, 0xF0C3, JAM2},
              {15, 6, 0, 0, 0xF0C3, JAM2}, {20, 10, 80, 22, 0xFFFF, JAM1}, {30, 30, 30, 90, 0xFFFF, JAM1}};
    /* GimmeZeroZero: the last two lines run past the inner area and are clipped at its edge */
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_Title, "gfxtest lines", WA_InnerWidth, 40,
                                                    WA_InnerHeight, 40, WA_Left, 60, WA_Top, 80,
                                                    WA_GimmeZeroZero, TRUE, TAG_DONE);
    if (!win) {
        return 20;
    }
    struct RastPort *rp = win->RPort;
    int x0 = 0, y0 = 0;
    for (unsigned n = 0; n < sizeof(ln) / sizeof(ln[0]); n++) {
        colours(rp, 0xFF000000, 0, JAM1);
        IGraphics->RectFill(rp, x0, y0, x0 + 39, y0 + 39);
        colours(rp, 0xFFFFFFFF, 0xFF0000FF, ln[n].mode);
        SetDrPt(rp, ln[n].ptrn);
        IGraphics->Move(rp, x0 + 5 + ln[n].x0, y0 + 5 + ln[n].y0);
        IGraphics->Draw(rp, x0 + 5 + ln[n].x1, y0 + 5 + ln[n].y1);
        SetDrPt(rp, 0xFFFF);
        IGraphics->WaitBlit();
        IGraphics->ReadPixelArray(rp, x0, y0, (uint8 *)bufA, 0, 0, 40 * 4, PIXF_A8R8G8B8, 40, 40);
        printf("line %u (%d,%d)-(%d,%d) %04x:", n, ln[n].x0, ln[n].y0, ln[n].x1, ln[n].y1, ln[n].ptrn);
        for (int y = 0; y < 40; y++) {
            for (int x = 0; x < 40; x++) {
                uint32 c = bufA[y * 40 + x] & 0xFFFFFF;
                if (c) {
                    printf(" %d,%d%c", x - 5, y - 5, c == 0xFFFFFF ? 'F' : c == 0x0000FF ? 'B' : '?');
                }
            }
        }
        printf("\n");
    }
    IIntuition->CloseWindow(win);
    return 0;
}

int main(int argc, char **argv) {
    if ((argc != 3 || (strcmp(argv[1], "record") && strcmp(argv[1], "compare"))) &&
        !(argc == 2 && !strcmp(argv[1], "lines"))) {
        printf("usage: gfxtest record|compare FILE | lines\n");
        return 20;
    }
    if (argc == 2 && !strcmp(argv[1], "lines")) {
        return lineProbe();
    }
    int record = !strcmp(argv[1], "record");
    BPTR fh = IDOS->FOpen(argv[2], record ? MODE_NEWFILE : MODE_OLDFILE, 0);
    if (!fh) {
        printf("cannot open %s\n", argv[2]);
        return 20;
    }
    struct TextAttr ta = {(STRPTR) "topaz.font", 8, 0, 0};
    topaz = IGraphics->OpenFont(&ta);
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_Title, "gfxtest", WA_InnerWidth, W, WA_InnerHeight, H,
                                                    WA_Left, 60, WA_Top, 80, WA_DragBar, TRUE, WA_RMBTrap, TRUE,
                                                    TAG_DONE);
    if (!win || !topaz) {
        printf("no window or no topaz.font\n");
        return 20;
    }
    struct RastPort *wrp = win->RPort;
    int x0 = win->BorderLeft, y0 = win->BorderTop;
    struct BitMap *sbm = wrp->BitMap;
    uint32 depth = IGraphics->GetBitMapAttr(sbm, BMA_DEPTH);
    uint32 pixf = IGraphics->GetBitMapAttr(sbm, BMA_PIXELFORMAT);
    planar = IGraphics->AllocBitMap(W, H, 4, BMF_CLEAR, NULL);
    srcRtg = IGraphics->AllocBitMapTags(W, H, depth, BMATags_Friend, sbm, BMATags_Displayable, TRUE, TAG_DONE);
    if (!planar || !srcRtg) {
        printf("no bitmaps\n");
        return 20;
    }
    printf("screen depth %lu pixel format %lu, %s %s\n", depth, pixf, record ? "recording to" : "comparing with",
           argv[2]);
    struct RastPort prp, srp;
    IGraphics->InitRastPort(&prp);
    prp.BitMap = planar;
    IGraphics->InitRastPort(&srp);
    srp.BitMap = srcRtg;
    /* planar source: pens 0-15 in stripes and boxes (palette of the screen when blitted) */
    for (int i = 0; i < 16; i++) {
        IGraphics->SetAPen(&prp, i);
        IGraphics->RectFill(&prp, i * 20, 0, i * 20 + 19, H - 1);
        IGraphics->SetAPen(&prp, 15 - i);
        IGraphics->RectFill(&prp, i * 20 + 3, 40 + i * 5, i * 20 + 15, 60 + i * 5);
    }
    /* RTG source: colour gradient bands and diagonal stripes */
    for (int i = 0; i < 32; i++) {
        colours(&srp, 0xFF000000 | (i * 8) << 16 | (255 - i * 8) << 8 | (i * 5), 0, JAM1);
        IGraphics->RectFill(&srp, i * 10, 0, i * 10 + 9, H - 1);
    }
    colours(&srp, 0xFFFFFFFF, 0, JAM1);
    for (int i = 0; i < 20; i++) {
        IGraphics->Move(&srp, i * 16, 0);
        IGraphics->Draw(&srp, i * 16 + 100, H - 1);
    }
    int bad = 0;
    for (unsigned t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
        colours(wrp, 0xFF000000, 0, JAM1);
        IGraphics->RectFill(wrp, x0, y0, x0 + W - 1, y0 + H - 1);
        tests[t].fn(wrp, x0, y0);
        IGraphics->WaitBlit();
        IGraphics->ReadPixelArray(wrp, x0, y0, (uint8 *)bufA, 0, 0, W * 4, PIXF_A8R8G8B8, W, H);
        if (record) {
            IDOS->FWrite(fh, bufA, sizeof(bufA), 1);
            printf("%-16s recorded\n", tests[t].name);
        } else {
            if (IDOS->FRead(fh, bufB, sizeof(bufB), 1) != 1) {
                printf("%-16s no recording\n", tests[t].name);
                bad++;
                continue;
            }
            int diff = 0, fx = -1, fy = -1;
            for (int i = 0; i < W * H; i++) {
                if ((bufA[i] & 0xFFFFFF) != (bufB[i] & 0xFFFFFF)) {
                    if (diff++ == 0) {
                        fx = i % W, fy = i / W;
                    }
                }
            }
            if (diff) {
                bad++;
                printf("%-16s DIFFERS: %d pixels, first at %d,%d: board %08lx, recorded %08lx\n", tests[t].name, diff,
                       fx, fy, bufA[fy * W + fx], bufB[fy * W + fx]);
            } else {
                printf("%-16s same\n", tests[t].name);
            }
        }
        IDOS->Delay(15);
    }
    if (!record) {
        printf("%s: %d of %d tests differ\n", bad ? "FAIL" : "PASS", bad, (int)(sizeof(tests) / sizeof(tests[0])));
    }
    IDOS->FClose(fh);
    IDOS->Delay(50);
    IIntuition->CloseWindow(win);
    IGraphics->FreeBitMap(planar);
    IGraphics->FreeBitMap(srcRtg);
    IGraphics->CloseFont(topaz);
    return bad ? 5 : 0;
}
