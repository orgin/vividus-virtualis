/* lockbm: locks and unlocks the Workbench screen's bitmap N times (default 1000), for
   counting what a lock costs the board driver (WaitBlitter calls, sprite handling). */
#include <stdio.h>
#include <stdlib.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 1000;
    struct Screen *s = IIntuition->LockPubScreen(NULL);
    if (!s)
        return 20;
    APTR addr = NULL;
    ULONG bpr = 0;
    int ok = 0;
    for (int i = 0; i < n; i++) {
        APTR l = IGraphics->LockBitMapTags(s->RastPort.BitMap, LBM_BaseAddress, &addr, LBM_BytesPerRow, &bpr, TAG_DONE);
        if (l) {
            ok++;
            IGraphics->UnlockBitMap(l);
        }
    }
    printf("%d of %d locks, base %p, bpr %lu\n", ok, n, addr, (unsigned long)bpr);
    IIntuition->UnlockPubScreen(NULL, s);
    return 0;
}
