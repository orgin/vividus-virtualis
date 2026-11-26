/* gfx2d: a small 2D speed test on the Workbench screen. Opens a 640x400 window and times
   rectangle fills, bitmap-to-window blits, scrolls, text and line drawing through
   graphics.library, printing operations per second for each. */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/timer.h>
#include <devices/timer.h>

#define W 640
#define H 400

static struct TimeVal t0;
struct TimerIFace *ITimer;

static void start(void) { ITimer->GetUpTime(&t0); }

static double secs(void)
{
    struct TimeVal t;
    ITimer->GetUpTime(&t);
    ITimer->SubTime(&t, &t0);
    return t.Seconds + t.Microseconds / 1e6;
}

static void report(const char *what, int n, double s, double pixelsEach)
{
    printf("%-26s %7d ops in %5.2f s = %9.0f ops/s", what, n, s, n / s);
    if (pixelsEach > 0)
        printf("  %7.1f Mpixel/s", n * pixelsEach / s / 1e6);
    printf("\n");
}

int main(void)
{
    struct TimeRequest tr;
    memset(&tr, 0, sizeof(tr));
    if (IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)&tr, 0) != 0)
        return 20;
    ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr.Request.io_Device, "main", 1, NULL);
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_Title, "gfx2d", WA_InnerWidth, W,
                                                    WA_InnerHeight, H, WA_Left, 40, WA_Top, 60,
                                                    WA_DragBar, TRUE, WA_RMBTrap, TRUE, TAG_DONE);
    if (!win) {
        printf("no window\n");
        IExec->DropInterface((struct Interface *)ITimer);
        IExec->CloseDevice((struct IORequest *)&tr);
        return 20;
    }
    struct RastPort *rp = win->RPort;
    int x0 = win->BorderLeft, y0 = win->BorderTop;
    struct BitMap *bm = IGraphics->AllocBitMapTags(W, H, 32, BMATags_Friend, rp->BitMap,
                                                   BMATags_Displayable, TRUE, TAG_DONE);
    printf("screen depth %ld, bitmap %s\n", (long)IGraphics->GetBitMapAttr(rp->BitMap, BMA_DEPTH),
           bm ? "ok" : "none");
    IGraphics->WaitBlit();

    int n;
    double s;

    /* small fills */
    start();
    for (n = 0; (s = secs()) < 2.0; n++) {
        IGraphics->SetAPen(rp, n & 7);
        IGraphics->RectFill(rp, x0 + (n * 37) % (W - 32), y0 + (n * 23) % (H - 32),
                            x0 + (n * 37) % (W - 32) + 31, y0 + (n * 23) % (H - 32) + 31);
    }
    IGraphics->WaitBlit();
    report("RectFill 32x32", n, secs(), 32 * 32);

    /* full window fills */
    start();
    for (n = 0; (s = secs()) < 2.0; n++) {
        IGraphics->SetAPen(rp, n & 7);
        IGraphics->RectFill(rp, x0, y0, x0 + W - 1, y0 + H - 1);
    }
    IGraphics->WaitBlit();
    report("RectFill 640x400", n, secs(), W * H);

    /* bitmap to window */
    if (bm) {
        struct RastPort brp;
        IGraphics->InitRastPort(&brp);
        brp.BitMap = bm;
        for (int i = 0; i < 16; i++) {
            IGraphics->SetAPen(&brp, i & 7);
            IGraphics->RectFill(&brp, i * 40, 0, i * 40 + 39, H - 1);
        }
        start();
        for (n = 0; (s = secs()) < 2.0; n++)
            IGraphics->BltBitMapRastPort(bm, 0, 0, rp, x0, y0, W, H, 0xC0);
        IGraphics->WaitBlit();
        report("BltBitMapRastPort 640x400", n, secs(), W * H);
        start();
        for (n = 0; (s = secs()) < 2.0; n++)
            IGraphics->BltBitMapRastPort(bm, (n * 7) % 600, 0, rp, x0 + (n * 13) % (W - 64),
                                         y0 + (n * 11) % (H - 64), 64, 64, 0xC0);
        IGraphics->WaitBlit();
        report("BltBitMapRastPort 64x64", n, secs(), 64 * 64);
    }

    /* scrolls (overlapping blits inside the screen) */
    start();
    for (n = 0; (s = secs()) < 2.0; n++)
        IGraphics->ScrollRaster(rp, 0, 8, x0, y0, x0 + W - 1, y0 + H - 1);
    IGraphics->WaitBlit();
    report("ScrollRaster 640x400 by 8", n, secs(), W * (H - 8));

    /* text */
    IGraphics->SetAPen(rp, 1);
    IGraphics->SetBPen(rp, 0);
    IGraphics->SetDrMd(rp, JAM2);
    const char *line = "The quick brown fox jumps over the lazy dog 0123456789";
    int len = strlen(line);
    start();
    for (n = 0; (s = secs()) < 2.0; n++) {
        IGraphics->Move(rp, x0 + 4, y0 + rp->TxBaseline + 2 + (n % ((H - 20) / rp->TxHeight)) * rp->TxHeight);
        IGraphics->Text(rp, line, len);
    }
    IGraphics->WaitBlit();
    report("Text 54 chars", n, secs(), 0);

    /* lines */
    start();
    for (n = 0; (s = secs()) < 2.0; n++) {
        IGraphics->SetAPen(rp, n & 7);
        IGraphics->Move(rp, x0 + (n * 17) % W, y0);
        IGraphics->Draw(rp, x0 + W - 1 - (n * 29) % W, y0 + H - 1);
    }
    IGraphics->WaitBlit();
    report("Line 400 px", n, secs(), 0);

    IDOS->Delay(25);
    if (bm)
        IGraphics->FreeBitMap(bm);
    IIntuition->CloseWindow(win);
    IExec->DropInterface((struct Interface *)ITimer);
    IExec->CloseDevice((struct IORequest *)&tr);
    return 0;
}
