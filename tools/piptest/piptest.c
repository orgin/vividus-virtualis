/*
 * piptest -- what AmigaOS 4.1 FE does with video overlays on the board (work-list item 7,
 * 2026-12-04). Run on the Workbench screen; prints one line per step.
 *
 *   piptest          all steps
 *   piptest yuv      YUV bitmaps and CompositeTags only
 *   piptest pip      PIP windows only
 *   piptest time W H DW DH N
 *                    N software YUV420P composites W x H -> DW x DH (ARGB32 board bitmap), timed
 *   piptest show W H N SECS [DW DH [DEPTH]]
 *                    (1.1) a W x H YUV422CGX PIP with N buffers, shown DW x DH, for SECS seconds
 *                    (on a new screen of DEPTH bits when given, else the Workbench):
 *                    moving colour bars (BT.601 video range) written and flipped as MPlayer's
 *                    p96_pip does, ~30 frames a second; where each buffer is, frames shown
 *   piptest screen SECS
 *                    (1.1) a screen like the Workbench's in front for SECS seconds (an overlay
 *                    playing on the Workbench must not show through it)
 *
 * YUV: AllocBitMapTags with each YUV pixel format (friend: the screen), where graphics.library
 * put it (LockBitMapTags), MPlayer's comp_yuv test (COMPOSITE_Src onto itself, HardwareOnly), a
 * scaled composite onto an ARGB32 bitmap with and without HardwareOnly and its time.
 * PIP: graphics.library PIP_OpenTags and Picasso96API p96PIP_OpenTags with each YUV format (as
 * MPlayer's p96_pip and pip outputs open them), the error code, and the PIP's source bitmap.
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/Picasso96API.h>
#include <graphics/composite.h>
#include <graphics/gfx.h>
#include <graphics/board.h>
#include <libraries/Picasso96.h>
#include <intuition/intuition.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/time.h>

static const char *VER __attribute__((used)) = "$VER: piptest 1.1 (4.12.2026)";

struct Library *P96Base;
struct P96IFace *IP96;

static const struct {
    uint32 fmt;
    const char *name;
} yuvFormats[] = {
    {PIXF_YUV420P, "YUV420P"}, {PIXF_YUV422CGX, "YUV422CGX"}, {PIXF_YUV422, "YUV422"},
    {PIXF_YUV422PC, "YUV422PC"}, {PIXF_YUV410P, "YUV410P"}, {PIXF_YUV411, "YUV411"},
};

static double now(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec * 1e-6;
}

static void describe(struct BitMap *bm, const char *what) {
    APTR base = NULL;
    uint32 bpr = 0, pf = 0;
    BOOL onBoard = FALSE;
    struct PlanarYUVInfo yi;
    memset(&yi, 0, sizeof(yi));
    APTR lock = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, LBM_PixelFormat, &pf,
                                          LBM_PlanarYUVInfo, &yi, LBM_IsOnBoard, &onBoard, TAG_DONE);
    if (lock == NULL) {
        printf("  %s: LockBitMapTags failed\n", what);
        return;
    }
    IGraphics->UnlockBitMap(lock);
    printf("  %s: %lux%lu fmt %lu base %p bpr %lu onboard %d Y %p/%lu U %p/%lu V %p/%lu\n", what,
           IGraphics->GetBitMapAttr(bm, BMA_WIDTH), IGraphics->GetBitMapAttr(bm, BMA_HEIGHT), pf, base, bpr,
           (int)onBoard, yi.YMemory, yi.YBytesPerRow, yi.UMemory, yi.UBytesPerRow, yi.VMemory, yi.VBytesPerRow);
}

static struct BitMap *yuvBitMap(struct Screen *scr, uint32 fmt, uint32 w, uint32 h) {
    return IGraphics->AllocBitMapTags(w, h, 32, BMATags_Displayable, TRUE, BMATags_PixelFormat, fmt, BMATags_Friend,
                                      scr->RastPort.BitMap, BMATags_Clear, TRUE, TAG_DONE);
}

static void yuvSteps(struct Screen *scr) {
    struct BitMap *dst = IGraphics->AllocBitMapTags(640, 480, 32, BMATags_Displayable, TRUE, BMATags_PixelFormat,
                                                    PIXF_A8R8G8B8, BMATags_Friend, scr->RastPort.BitMap, TAG_DONE);
    if (dst) {
        describe(dst, "ARGB32 640x480 target");
    }
    for (unsigned i = 0; i < sizeof(yuvFormats) / sizeof(yuvFormats[0]); i++) {
        struct BitMap *bm = yuvBitMap(scr, yuvFormats[i].fmt, 320, 240);
        printf("yuv %s: AllocBitMapTags %s\n", yuvFormats[i].name, bm ? "ok" : "FAILED");
        if (bm == NULL) {
            continue;
        }
        describe(bm, yuvFormats[i].name);
        uint32 r = IGraphics->CompositeTags(COMPOSITE_Src, bm, bm, COMPTAG_Flags,
                                           COMPFLAG_SrcFilter | COMPFLAG_IgnoreDestAlpha | COMPFLAG_HardwareOnly,
                                           TAG_END);
        printf("  comp_yuv test (Src onto itself, HardwareOnly): %lu\n", r);
        if (dst) {
            for (int hw = 1; hw >= 0; hw--) {
                double t = now();
                r = IGraphics->CompositeTags(
                    COMPOSITE_Src, bm, dst, COMPTAG_SrcWidth, 320, COMPTAG_SrcHeight, 240, COMPTAG_ScaleX,
                    COMP_FLOAT_TO_FIX(2.0), COMPTAG_ScaleY, COMP_FLOAT_TO_FIX(2.0), COMPTAG_DestX, 0, COMPTAG_DestY, 0,
                    COMPTAG_DestWidth, 640, COMPTAG_DestHeight, 480, COMPTAG_Flags,
                    COMPFLAG_SrcFilter | COMPFLAG_IgnoreDestAlpha | (hw ? COMPFLAG_HardwareOnly : 0), TAG_END);
                t = now() - t;
                printf("  scaled x2 onto ARGB32%s: %lu (%.2f ms)\n", hw ? " (HardwareOnly)" : "", r, t * 1e3);
            }
        }
        IGraphics->FreeBitMap(bm);
    }
    if (dst) {
        IGraphics->FreeBitMap(dst);
    }
}

static struct Screen *g_scr;

static void pipOpen(int p96, uint32 fmt, const char *name, uint32 type) {
    LONG err = -1;
    struct Window *w;
    const char *api = p96 ? "p96PIP_OpenTags" : "PIP_OpenTags";
    if (p96) {
        if (IP96 == NULL) {
            printf("pip %s %s: no Picasso96API\n", api, name);
            return;
        }
        w = IP96->p96PIP_OpenTags(P96PIP_SourceFormat, fmt, P96PIP_SourceWidth, 320, P96PIP_SourceHeight, 240,
                                  P96PIP_Type, type, P96PIP_ErrorCode, &err, P96PIP_NumberOfBuffers, 2,
                                  P96PIP_AllowCropping, TRUE, WA_Title, (ULONG) "piptest", WA_InnerWidth, 320,
                                  WA_InnerHeight, 240, WA_Left, 40, WA_Top, 40, WA_DragBar, TRUE, WA_PubScreen, (ULONG)g_scr, TAG_DONE);
    } else {
        w = IGraphics->PIP_OpenTags(P96PIP_SourceFormat, fmt, P96PIP_SourceWidth, 320, P96PIP_SourceHeight, 240,
                                    P96PIP_Type, type, P96PIP_ErrorCode, &err, P96PIP_NumberOfBuffers, 2,
                                    P96PIP_AllowCropping, TRUE, WA_Title, (ULONG) "piptest", WA_InnerWidth, 320,
                                    WA_InnerHeight, 240, WA_Left, 40, WA_Top, 40, WA_DragBar, TRUE, WA_PubScreen, (ULONG)g_scr, TAG_DONE);
    }
    printf("pip %s %s type %lu: %s (error %ld)\n", api, name, type, w ? "OPENED" : "failed", (long)err);
    if (w == NULL) {
        return;
    }
    struct BitMap *bm = NULL;
    ULONG nbuf = 0;
    if (p96) {
        IP96->p96PIP_GetTags(w, P96PIP_SourceBitMap, &bm, P96PIP_NumberOfBuffers, &nbuf, TAG_DONE);
    } else {
        IGraphics->PIP_GetTags(w, P96PIP_SourceBitMap, &bm, P96PIP_NumberOfBuffers, &nbuf, TAG_DONE);
    }
    printf("  buffers %lu source bitmap %p\n", nbuf, bm);
    if (bm) {
        describe(bm, "PIP source");
    }
    IDOS->Delay(25);
    if (p96) {
        IP96->p96PIP_Close(w);
    } else {
        IGraphics->PIP_Close(w);
    }
}

static void pipSteps(void) {
    static const struct {
        uint32 fmt;
        const char *name;
    } f[] = {{RGBFB_YUV422CGX, "YUV422CGX"}, {RGBFB_YUV420P, "YUV420P"}, {RGBFB_YUV410P, "YUV410P"},
             {RGBFB_R5G6B5PC, "R5G6B5PC"}};
    for (int p96 = 0; p96 < 2; p96++) {
        for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
            pipOpen(p96, f[i].fmt, f[i].name, PIPT_MemoryWindow);
        }
        pipOpen(p96, RGBFB_YUV422CGX, "YUV422CGX", PIPT_VideoWindow);
    }
}


/* 1.1: a PIP showing moving colour bars, flipped like MPlayer's p96_pip */
static const uint8 bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                 {106, 202, 222}, {81, 90, 240},  {41, 240, 110}, {16, 128, 128}};

static void drawFrame(uint8 *base, uint32 bpr, uint32 w, uint32 h, uint32 frame) {
    for (uint32 y = 0; y < h; y++) {
        uint8 *row = base + y * bpr;
        for (uint32 x = 0; x + 1 < w; x += 2) {
            uint8 y0, y1, u, v;
            if (y < h * 3 / 4) {
                uint32 b = ((x + frame * 4) % w) * 8 / w;
                y0 = y1 = bars[b][0];
                u = bars[b][1];
                v = bars[b][2];
            } else {
                /* a grey ramp 16..235 under them, and a white square moving across it */
                y0 = (uint8)(16 + x * 219 / w);
                y1 = (uint8)(16 + (x + 1) * 219 / w);
                u = v = 128;
                uint32 sx = (frame * 6) % w;
                if (x >= sx && x < sx + h / 8) {
                    y0 = y1 = 235;
                }
            }
            row[2 * x] = y0;
            row[2 * x + 1] = u;
            row[2 * x + 2] = y1;
            row[2 * x + 3] = v;
        }
    }
}

static void showSteps(uint32 w, uint32 h, uint32 n, uint32 secs, uint32 dw, uint32 dh, uint32 depth) {
    LONG err = -1;
    struct Screen *own = NULL, *wb = g_scr;
    if (depth) {
        ULONG id = IGraphics->BestModeID(BIDTAG_NominalWidth, g_scr->Width, BIDTAG_NominalHeight, g_scr->Height,
                                         BIDTAG_Depth, depth, TAG_DONE);
        own = id == INVALID_ID ? NULL
                               : IIntuition->OpenScreenTags(NULL, SA_DisplayID, id, SA_Depth, depth, SA_Width,
                                                            g_scr->Width, SA_Height, g_scr->Height, SA_Title,
                                                            (ULONG) "piptest show screen", TAG_DONE);
        printf("show: %lu-bit screen (mode %08lx) %s, pixel format %lu\n", depth, id, own ? "opened" : "FAILED",
               own ? IGraphics->GetBitMapAttr(own->RastPort.BitMap, BMA_PIXELFORMAT) : 0);
        if (own == NULL) {
            return;
        }
        g_scr = own;
    }
    if (IP96 == NULL) {
        printf("show: no Picasso96API\n");
        return;
    }
    struct Window *win = IP96->p96PIP_OpenTags(
        P96PIP_SourceFormat, RGBFB_YUV422CGX, P96PIP_SourceWidth, w, P96PIP_SourceHeight, h, P96PIP_ErrorCode, &err,
        P96PIP_NumberOfBuffers, n, P96PIP_AllowCropping, TRUE, WA_Title, (ULONG) "piptest show", WA_InnerWidth, dw,
        WA_InnerHeight, dh, WA_Left, 60, WA_Top, 60, WA_DragBar, TRUE, WA_DepthGadget, TRUE, WA_PubScreen,
        (ULONG)g_scr, TAG_DONE);
    printf("show %lux%lu x%lu buffers -> %lux%lu: %s (error %ld)\n", w, h, n, dw, dh, win ? "OPENED" : "failed",
           (long)err);
    if (win == NULL) {
        if (own) {
            IIntuition->CloseScreen(own);
            g_scr = wb;
        }
        return;
    }
    ULONG nbuf = 0;
    IP96->p96PIP_GetTags(win, P96PIP_NumberOfBuffers, &nbuf, TAG_DONE);
    printf("  window at %d,%d inner %dx%d (border %d,%d), %lu buffers\n", win->LeftEdge, win->TopEdge,
           win->Width - win->BorderLeft - win->BorderRight, win->Height - win->BorderTop - win->BorderBottom,
           win->BorderLeft, win->BorderTop, nbuf);
    double t0 = now(), next = t0;
    uint32 frames = 0;
    while (now() - t0 < secs) {
        struct BitMap *bm = NULL;
        ULONG work = 0, disp = 0;
        IP96->p96PIP_GetTags(win, P96PIP_SourceBitMap, &bm, P96PIP_WorkBuffer, &work, P96PIP_DisplayedBuffer, &disp,
                             TAG_DONE);
        APTR base = NULL;
        uint32 bpr = 0;
        BOOL onBoard = FALSE;
        APTR lock = bm ? IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, LBM_IsOnBoard,
                                                   &onBoard, TAG_DONE)
                       : NULL;
        if (lock) {
            drawFrame(base, bpr, w, h, frames);
            IGraphics->UnlockBitMap(lock);
        }
        if (frames < (uint32)nbuf + 1) {
            printf("  frame %lu: work %lu displayed %lu bitmap %p base %p bpr %lu onboard %d\n", frames, work, disp, bm,
                   base, bpr, (int)onBoard);
        }
        if (nbuf > 1) {
            IP96->p96PIP_SetTags(win, P96PIP_VisibleBuffer, work, P96PIP_WorkBuffer, (work + 1) % nbuf, TAG_DONE);
        }
        frames++;
        next += 1.0 / 30;
        double d = next - now();
        if (d > 0.02) {
            IDOS->Delay((LONG)(d * 50));
        }
    }
    double t = now() - t0;
    printf("  %lu frames in %.2f s (%.1f a second)\n", frames, t, frames / t);
    IP96->p96PIP_Close(win);
    if (own) {
        IIntuition->CloseScreen(own);
        g_scr = wb;
    }
}

static void timeSteps(struct Screen *scr, uint32 w, uint32 h, uint32 dw, uint32 dh, uint32 n) {
    struct BitMap *bm = yuvBitMap(scr, PIXF_YUV420P, w, h);
    struct BitMap *dst = IGraphics->AllocBitMapTags(dw, dh, 32, BMATags_Displayable, TRUE, BMATags_PixelFormat,
                                                    PIXF_A8R8G8B8, BMATags_Friend, scr->RastPort.BitMap, TAG_DONE);
    if (bm && dst) {
        describe(bm, "source");
        describe(dst, "target");
        double t = now();
        uint32 r = 0;
        for (uint32 i = 0; i < n; i++) {
            r = IGraphics->CompositeTags(COMPOSITE_Src, bm, dst, COMPTAG_SrcWidth, w, COMPTAG_SrcHeight, h,
                                         COMPTAG_ScaleX, COMP_FLOAT_TO_FIX((float)dw / w), COMPTAG_ScaleY,
                                         COMP_FLOAT_TO_FIX((float)dh / h), COMPTAG_DestX, 0, COMPTAG_DestY, 0,
                                         COMPTAG_DestWidth, dw, COMPTAG_DestHeight, dh, COMPTAG_Flags,
                                         COMPFLAG_SrcFilter | COMPFLAG_IgnoreDestAlpha, TAG_END);
        }
        t = now() - t;
        printf("time YUV420P %lux%lu -> ARGB32 %lux%lu: %lu calls, result %lu, %.2f ms each\n", w, h, dw, dh, n, r,
               t * 1e3 / n);
    } else {
        printf("time: allocation failed (%p %p)\n", bm, dst);
    }
    if (bm) {
        IGraphics->FreeBitMap(bm);
    }
    if (dst) {
        IGraphics->FreeBitMap(dst);
    }
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "all";
    P96Base = IExec->OpenLibrary("Picasso96API.library", 0);
    if (P96Base) {
        IP96 = (struct P96IFace *)IExec->GetInterface(P96Base, "main", 1, NULL);
    }
    printf("graphics.library %u.%u, Picasso96API %s %u.%u\n", GfxBase->lib_Version, GfxBase->lib_Revision,
           IP96 ? "yes" : "NO", P96Base ? P96Base->lib_Version : 0, P96Base ? P96Base->lib_Revision : 0);
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    if (scr == NULL) {
        printf("no public screen\n");
        return 20;
    }
    ULONG id = 0;
    struct DisplayInfo di;
    STRPTR chip = NULL, board = NULL;
    IIntuition->GetScreenAttr(scr, SA_DisplayID, &id, sizeof(id));
    IGraphics->GetDisplayInfoData(NULL, &di, sizeof(di), DTAG_DISP, id);
    IGraphics->GetBoardDataTags(di.RTGBoardNum, GBD_ChipDriver, &chip, GBD_BoardName, &board, TAG_END);
    printf("screen %dx%d mode %08lx board %lu %s chip %s, pixel format %lu\n", scr->Width, scr->Height, id,
           (ULONG)di.RTGBoardNum, board ? board : "?", chip ? chip : "?",
           IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_PIXELFORMAT));
    g_scr = scr;
    if (!strcmp(what, "screen") && argc >= 3) {
        struct Screen *s2 = IIntuition->OpenScreenTags(NULL, SA_LikeWorkbench, TRUE, SA_Title, (ULONG) "piptest screen",
                                                       TAG_DONE);
        printf("screen: %s\n", s2 ? "opened in front" : "FAILED");
        if (s2) {
            IDOS->Delay(50 * atoi(argv[2]));
            IIntuition->CloseScreen(s2);
        }
    } else if (!strcmp(what, "show") && argc >= 6) {
        uint32 w = atoi(argv[2]), h = atoi(argv[3]);
        showSteps(w, h, atoi(argv[4]), atoi(argv[5]), argc >= 8 ? (uint32)atoi(argv[6]) : w,
                  argc >= 8 ? (uint32)atoi(argv[7]) : h, argc >= 9 ? (uint32)atoi(argv[8]) : 0);
    } else if (!strcmp(what, "time") && argc >= 7) {
        timeSteps(scr, atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), atoi(argv[6]));
    } else {
        if (!strcmp(what, "all") || !strcmp(what, "yuv")) {
            yuvSteps(scr);
        }
        if (!strcmp(what, "all") || !strcmp(what, "pip")) {
            pipSteps();
        }
    }
    IIntuition->UnlockPubScreen(NULL, scr);
    if (IP96) {
        IExec->DropInterface((struct Interface *)IP96);
    }
    if (P96Base) {
        IExec->CloseLibrary(P96Base);
    }
    return 0;
}
