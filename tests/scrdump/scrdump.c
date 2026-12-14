/* scrdump FILE: writes the frontmost screen's bitmap as the host reads it (board memory, not
   converted) for the round's scanout check (tools/rounds/scancheck.py; review 12-13, D M2):
     "SCRD", then big-endian longs width, height, kind (1: CLUT, 2: R5G6B5PC, 4: A8R8G8B8),
     for CLUT 256 x R G B (the screen's palette), then the rows, width x kind bytes each.
   The host's picture (a VNC capture) is taken first: the lock below makes vividus.chip show the
   whole screen, and graphics.library takes its soft pointer off the bitmap while it is locked. */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <intuition/intuitionbase.h>

static void be32(FILE *f, ULONG v) {
    UBYTE b[4] = {(UBYTE)(v >> 24), (UBYTE)(v >> 16), (UBYTE)(v >> 8), (UBYTE)v};
    fwrite(b, 1, 4, f);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: scrdump FILE\n");
        return 20;
    }
    ULONG ib = IIntuition->LockIBase(0);
    struct Screen *s = ((struct IntuitionBase *)IntuitionBase)->FirstScreen;
    IIntuition->UnlockIBase(ib);
    if (s == NULL) {
        printf("FAIL: no screen\n");
        return 10;
    }
    struct BitMap *bm = s->RastPort.BitMap;
    ULONG pixf = IGraphics->GetBitMapAttr(bm, BMA_PIXELFORMAT);
    ULONG kind = pixf == PIXF_CLUT ? 1 : pixf == PIXF_R5G6B5PC ? 2 : pixf == PIXF_A8R8G8B8 ? 4 : 0;
    ULONG w = s->Width, h = s->Height;
    if (kind == 0) {
        printf("FAIL: pixel format %lu not handled\n", pixf);
        return 10;
    }
    FILE *f = fopen(argv[1], "wb");
    if (f == NULL) {
        printf("FAIL: cannot write %s\n", argv[1]);
        return 10;
    }
    fwrite("SCRD", 1, 4, f);
    be32(f, w);
    be32(f, h);
    be32(f, kind);
    if (kind == 1) {
        ULONG rgb[3 * 256];
        IGraphics->GetRGB32(s->ViewPort.ColorMap, 0, 256, rgb);
        for (int i = 0; i < 256 * 3; i++) {
            fputc((int)(rgb[i] >> 24), f);
        }
    }
    APTR base = NULL;
    ULONG bpr = 0;
    APTR lock = IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr, TAG_DONE);
    if (lock == NULL) {
        fclose(f);
        printf("FAIL: cannot lock the screen's bitmap\n");
        return 10;
    }
    for (ULONG y = 0; y < h; y++) {
        fwrite((UBYTE *)base + y * bpr, 1, w * kind, f);
    }
    IGraphics->UnlockBitMap(lock);
    fclose(f);
    printf("%lux%lu, %lu bytes a pixel\n", w, h, kind);
    return 0;
}
