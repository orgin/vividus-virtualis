/* copybench: copy speeds on the emulated CPU, for the board's memcpy (2026-11-25). Copies 2.4 MB
   (a 1000x600x4 window) RAM to RAM and inside board memory (a bitmap the board allocated),
   three ways: words unrolled 8 (the board's copyUp), doubles unrolled 8 (lfd/stfd: 8 bytes per
   instruction), exec CopyMemQuick. */
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/timer.h>
#include <devices/timer.h>
#include <stdio.h>
#include <string.h>

static struct TimerIFace *ITimerX;
static uint64 us(void) {
    struct TimeVal tv;
    ITimerX->GetUpTime(&tv);
    return (uint64)tv.Seconds * 1000000 + tv.Microseconds;
}
static void copyWords(uint32 *d, const uint32 *s, uint32 n) {
    for (; n >= 8; n -= 8, d += 8, s += 8) {
        uint32 a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
        d[0] = a, d[1] = b, d[2] = c, d[3] = e, d[4] = f, d[5] = g, d[6] = h, d[7] = i;
    }
    while (n--) {
        *d++ = *s++;
    }
}
static void copyDoubles(uint32 *dw, const uint32 *sw, uint32 n) { /* n words, both 4-aligned */
    double *d = (double *)dw;
    const double *s = (const double *)sw;
    uint32 m = n / 2;
    for (; m >= 8; m -= 8, d += 8, s += 8) {
        double a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
        d[0] = a, d[1] = b, d[2] = c, d[3] = e, d[4] = f, d[5] = g, d[6] = h, d[7] = i;
    }
    while (m--) {
        *d++ = *s++;
    }
    if (n & 1) {
        *(uint32 *)d = *(const uint32 *)s;
    }
}
static void run(const char *what, uint32 *dst, uint32 *src, uint32 bytes) {
    uint32 words = bytes / 4;
    for (uint32 i = 0; i < words; i++) {
        src[i] = i * 2654435761u;
    }
    for (int k = 0; k < 3; k++) {
        uint64 t0 = us();
        for (int r = 0; r < 5; r++) {
            if (k == 0) copyWords(dst, src, words);
            else if (k == 1) copyDoubles(dst, src, words);
            else IExec->CopyMemQuick(src, dst, bytes);
        }
        uint64 t = (us() - t0) / 5;
        uint32 bad = 0;
        for (uint32 i = 0; i < words; i++) {
            bad += dst[i] != src[i];
        }
        printf("%-12s %-14s %6lu us  %5lu MB/s%s\n", what, k == 0 ? "words x8" : k == 1 ? "doubles x8" : "CopyMemQuick",
               (unsigned long)t, (unsigned long)(t ? (uint64)bytes / t : 0), bad ? "  WRONG" : "");
        memset(dst, 0, bytes);
    }
}
int main(void) {
    struct Library *tb = (struct Library *)IExec->FindName(&((struct ExecBase *)IExec->Data.LibBase)->DeviceList, "timer.device");
    ITimerX = (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL);
    const uint32 bytes = 1000 * 600 * 4;
    uint32 *a = IExec->AllocVecTags(bytes, AVT_Type, MEMF_SHARED, TAG_DONE);
    uint32 *b = IExec->AllocVecTags(bytes, AVT_Type, MEMF_SHARED, TAG_DONE);
    run("RAM", b, a, bytes);
    /* board memory: two friend bitmaps of the Workbench screen, locked for their addresses */
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    struct BitMap *m1 = IGraphics->AllocBitMapTags(1000, 600, 32, BMATags_Friend, scr->RastPort.BitMap,
                                                   BMATags_Displayable, TRUE, TAG_DONE);
    struct BitMap *m2 = IGraphics->AllocBitMapTags(1000, 600, 32, BMATags_Friend, scr->RastPort.BitMap,
                                                   BMATags_Displayable, TRUE, TAG_DONE);
    APTR p1 = NULL, p2 = NULL;
    uint32 bpr1 = 0, bpr2 = 0;
    APTR l1 = m1 ? IGraphics->LockBitMapTags(m1, LBM_BaseAddress, &p1, LBM_BytesPerRow, &bpr1, TAG_DONE) : NULL;
    APTR l2 = m2 ? IGraphics->LockBitMapTags(m2, LBM_BaseAddress, &p2, LBM_BytesPerRow, &bpr2, TAG_DONE) : NULL;
    if (l1 && l2 && bpr1 * 600 >= bytes && bpr2 * 600 >= bytes) {
        printf("board bitmaps at %p and %p\n", p1, p2);
        run("board memory", p2, p1, bytes);
    } else {
        printf("no board bitmaps (%p %p, bpr %lu)\n", p1, p2, (unsigned long)bpr1);
    }
    if (l1) IGraphics->UnlockBitMap(l1);
    if (l2) IGraphics->UnlockBitMap(l2);
    if (m1) IGraphics->FreeBitMap(m1);
    if (m2) IGraphics->FreeBitMap(m2);
    IIntuition->UnlockPubScreen(NULL, scr);
    IExec->FreeVec(a);
    IExec->FreeVec(b);
    return 0;
}
