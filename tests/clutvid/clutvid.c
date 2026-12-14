/* clutvid (work-list item 11 measurement, not part of Vividus): stands in for a video player
   on an 8-bit (CLUT) Workbench.
     clutvid W H FPS SECS        writes 8-bit frames (WriteChunkyPixels, 1 byte per pixel) into a
                                 W x H window on the Workbench, FPS a second (0: as fast as it can)
     clutvid cycle FPS SECS      own screen like the Workbench; rotates its whole palette FPS a
                                 second (colour cycling), no drawing
     clutvid still SECS          own 8-bit screen with a known picture (x * 7 + y * 13) and palette
                                 P1 for SECS seconds, then palette P2 for SECS seconds (the host
                                 compares screendumps: chip 1.31 check)
   A counter task at priority -100 measures the CPU left over: first 4 s without the test, then
   during it. Markers go to the debug output ([clutvid] ...) so the driver's statistics can be cut. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/timer.h>
#include <graphics/modeid.h>
#include <graphics/displayinfo.h>
#include <devices/timer.h>

struct TimerIFace *ITimer;
static volatile uint32 g_count;
static volatile int g_stop;

static void counter(void) {
    while (!g_stop) {
        g_count++;
    }
    g_stop = 2;
}

static double now(void) {
    struct TimeVal t;
    ITimer->GetUpTime(&t);
    return t.Seconds + t.Microseconds / 1e6;
}

static struct TimeRequest *tr;

static void sleepUntil(double t) {
    double d = t - now();
    if (d <= 0) {
        return;
    }
    tr->Request.io_Command = TR_ADDREQUEST;
    tr->Time.Seconds = (uint32)d;
    tr->Time.Microseconds = (uint32)((d - (uint32)d) * 1e6);
    IExec->DoIO((struct IORequest *)tr);
}

/* counts per second over secs, the main task asleep */
static double idleRate(double secs) {
    uint32 c0 = g_count;
    double t0 = now();
    sleepUntil(t0 + secs);
    return (g_count - c0) / (now() - t0);
}

static void stillPalette(uint32 *pal, int k) {
    pal[0] = 256 << 16 | 0;
    for (uint32 i = 0; i < 256; i++) {
        uint32 r = k ? 255 - i : i, g = k ? i : (i * 5) & 255, b = k ? (i * 3) & 255 : 255 - i;
        pal[1 + 3 * i] = r * 0x01010101u;
        pal[2 + 3 * i] = g * 0x01010101u;
        pal[3 + 3 * i] = b * 0x01010101u;
    }
    pal[1 + 3 * 256] = 0;
}

static int still(double secs) {
    /* an 8-bit mode of the Workbench's size (SA_LikeWorkbench keeps a 16/32-bit Workbench's depth) */
    struct Screen *wb = IIntuition->LockPubScreen(NULL);
    uint32 ww = wb ? wb->Width : 1920, wh = wb ? wb->Height : 1080;
    if (wb) {
        IIntuition->UnlockPubScreen(NULL, wb);
    }
    uint32 id = IGraphics->BestModeID(BIDTAG_NominalWidth, ww, BIDTAG_NominalHeight, wh, BIDTAG_Depth, 8, TAG_DONE);
    printf("8-bit mode 0x%08lx for %lux%lu\n", (unsigned long)id, (unsigned long)ww, (unsigned long)wh);
    struct Screen *scr = IIntuition->OpenScreenTags(NULL, SA_DisplayID, id, SA_Width, ww, SA_Height, wh, SA_Depth, 8,
                                                    SA_Title, "clutvid still", SA_ShowTitle, FALSE, SA_Quiet, TRUE,
                                                    TAG_DONE);
    if (!scr) {
        printf("no screen\n");
        return 20;
    }
    int W = scr->Width, H = scr->Height;
    uint8 *f = IExec->AllocVecTags(W * H, AVT_Type, MEMF_SHARED, TAG_DONE);
    uint32 *pal = IExec->AllocVecTags((256 * 3 + 2) * 4, AVT_Type, MEMF_SHARED, TAG_DONE);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            f[y * W + x] = (uint8)(x * 7 + y * 13);
        }
    }
    stillPalette(pal, 0);
    IGraphics->LoadRGB32(&scr->ViewPort, pal);
    IGraphics->WriteChunkyPixels(&scr->RastPort, 0, 0, W - 1, H - 1, f, W);
    printf("still %dx%d depth %ld: palette 1\n", W, H, (long)IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH));
    IExec->DebugPrintF("[clutvid] still palette 1\n");
    sleepUntil(now() + secs);
    stillPalette(pal, 1);
    IGraphics->LoadRGB32(&scr->ViewPort, pal);
    printf("palette 2\n");
    IExec->DebugPrintF("[clutvid] still palette 2\n");
    sleepUntil(now() + secs);
    IIntuition->CloseScreen(scr);
    IExec->FreeVec(f);
    IExec->FreeVec(pal);
    return 0;
}

int main(int argc, char **argv) {
    int cycle = argc >= 2 && strcmp(argv[1], "cycle") == 0;
    if (argc >= 3 && strcmp(argv[1], "still") == 0) {
        struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
        tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest), ASOIOR_ReplyPort, port,
                                       TAG_DONE);
        if (!tr || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) != 0) {
            return 20;
        }
        ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr->Request.io_Device, "main", 1, NULL);
        int rc = still(atof(argv[2]));
        IExec->DropInterface((struct Interface *)ITimer);
        IExec->CloseDevice((struct IORequest *)tr);
        IExec->FreeSysObject(ASOT_IOREQUEST, tr);
        IExec->FreeSysObject(ASOT_PORT, port);
        return rc;
    }
    if ((!cycle && argc < 5) || (cycle && argc < 4)) {
        printf("usage: clutvid W H FPS SECS | clutvid cycle FPS SECS\n");
        return 10;
    }
    int W = cycle ? 0 : atoi(argv[1]), H = cycle ? 0 : atoi(argv[2]);
    double fps = atof(argv[cycle ? 2 : 3]), secs = atof(argv[cycle ? 3 : 4]);
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest), ASOIOR_ReplyPort, port,
                                   TAG_DONE);
    if (!tr || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) != 0) {
        return 20;
    }
    ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr->Request.io_Device, "main", 1, NULL);

    struct Screen *scr = NULL;
    struct Window *win = NULL;
    struct RastPort *rp;
    int x0, y0;
    uint8 *frame[2] = {NULL, NULL};
    uint32 *pal = NULL;
    if (cycle) {
        scr = IIntuition->OpenScreenTags(NULL, SA_LikeWorkbench, TRUE, SA_Depth, 8, SA_Title, "clutvid cycle",
                                         SA_ShowTitle, FALSE, SA_Quiet, TRUE, TAG_DONE);
        if (!scr) {
            printf("no screen\n");
            return 20;
        }
        W = scr->Width;
        H = scr->Height;
        rp = &scr->RastPort;
        x0 = y0 = 0;
        frame[0] = IExec->AllocVecTags(W * H, AVT_Type, MEMF_SHARED, TAG_DONE);
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                frame[0][y * W + x] = (uint8)((x / 4 + y / 4) & 255);
            }
        }
        IGraphics->WriteChunkyPixels(rp, 0, 0, W - 1, H - 1, frame[0], W);
        pal = IExec->AllocVecTags((256 * 3 + 2) * 4, AVT_Type, MEMF_SHARED, TAG_DONE);
    } else {
        win = IIntuition->OpenWindowTags(NULL, WA_Title, "clutvid", WA_InnerWidth, W, WA_InnerHeight, H, WA_Left, 20,
                                         WA_Top, 40, WA_DragBar, TRUE, WA_RMBTrap, TRUE, WA_Activate, FALSE, TAG_DONE);
        if (!win) {
            printf("no window\n");
            return 20;
        }
        rp = win->RPort;
        x0 = win->BorderLeft;
        y0 = win->BorderTop;
        for (int f = 0; f < 2; f++) {
            frame[f] = IExec->AllocVecTags(W * H, AVT_Type, MEMF_SHARED, TAG_DONE);
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x++) {
                    frame[f][y * W + x] = (uint8)(((x + f * 64) / 8 ^ y / 8) & 255);
                }
            }
        }
    }
    printf("screen depth %ld, %s %dx%d, %.0f fps, %.0f s\n",
           (long)IGraphics->GetBitMapAttr(rp->BitMap, BMA_DEPTH), cycle ? "cycle" : "window", W, H, fps, secs);

    struct Task *ct = IExec->CreateTaskTags("clutvid counter", -100, (CONST_APTR)counter, 16384, TAG_DONE);
    sleepUntil(now() + 1.0);
    double base = idleRate(4.0);

    IExec->DebugPrintF("[clutvid] start %s %ldx%ld fps %ld\n", cycle ? "cycle" : "window", W, H, (int32)fps);
    uint32 c0 = g_count;
    double t0 = now(), tEnd = t0 + secs, next = t0, wmax = 0, wsum = 0;
    int n = 0, late = 0;
    while (now() < tEnd) {
        double a = now();
        if (cycle) {
            pal[0] = 256 << 16 | 0;
            for (int i = 0; i < 256; i++) {
                int k = (i + n) & 255;
                pal[1 + 3 * i] = (uint32)(k * 0x01010101u);
                pal[2 + 3 * i] = (uint32)((255 - k) * 0x01010101u);
                pal[3 + 3 * i] = (uint32)(((k * 3) & 255) * 0x01010101u);
            }
            pal[1 + 3 * 256] = 0;
            IGraphics->LoadRGB32(&scr->ViewPort, pal);
        } else {
            IGraphics->WriteChunkyPixels(rp, x0, y0, x0 + W - 1, y0 + H - 1, frame[n & 1], W);
        }
        double d = now() - a;
        wsum += d;
        wmax = d > wmax ? d : wmax;
        n++;
        if (fps > 0) {
            next += 1.0 / fps;
            if (now() > next) {
                late++;
            } else {
                sleepUntil(next);
            }
        }
    }
    double el = now() - t0;
    double busy = (g_count - c0) / el;
    IExec->DebugPrintF("[clutvid] end\n");
    g_stop = 1;
    while (g_stop != 2) {
        sleepUntil(now() + 0.01);
    }
    (void)ct;
    double used = base > 0 ? 1.0 - busy / base : 0;
    printf("RESULT %s %dx%d target %.0f: %d frames in %.2f s = %.1f fps; write avg %.2f ms max %.2f ms; late %d; "
           "CPU used %.1f%% = %.2f ms per frame (idle %.0f/s, during %.0f/s)\n",
           cycle ? "cycle" : "window", W, H, fps, n, el, n / el, wsum / n * 1000, wmax * 1000, late, used * 100,
           n ? used * el * 1000 / n : 0, base, busy);
    if (win) {
        IIntuition->CloseWindow(win);
    }
    if (scr) {
        IIntuition->CloseScreen(scr);
    }
    for (int f = 0; f < 2; f++) {
        IExec->FreeVec(frame[f]);
    }
    IExec->FreeVec(pal);
    IExec->DropInterface((struct Interface *)ITimer);
    IExec->CloseDevice((struct IORequest *)tr);
    IExec->FreeSysObject(ASOT_IOREQUEST, tr);
    IExec->FreeSysObject(ASOT_PORT, port);
    return 0;
}
