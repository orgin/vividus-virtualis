/* readpix TITLE: reads the centre pixel of the window whose title starts with TITLE three
   ways: ReadPixelColor through the window's RastPort, through the screen's, and straight from
   the screen bitmap's memory (LockBitMapTags). For finding where graphics.library reads from. */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/layers.h>
#include <intuition/intuitionbase.h>
#include <graphics/clip.h>

int main(int argc, char **argv)
{
    if (argc < 2)
        return 20;
    struct Screen *s = IIntuition->LockPubScreen(NULL);
    struct Window *w = NULL;
    ULONG ib = IIntuition->LockIBase(0);
    for (struct Window *x = s->FirstWindow; x; x = x->NextWindow)
        if (x->Title && strncmp((char *)x->Title, argv[1], strlen(argv[1])) == 0)
            w = x;
    IIntuition->UnlockIBase(ib);
    if (!w) {
        printf("no window\n");
        IIntuition->UnlockPubScreen(NULL, s);
        return 5;
    }
    int lx = w->Width / 2, ly = w->Height / 2;
    int sx = w->LeftEdge + lx, sy = w->TopEdge + ly;
    ULONG cw = IGraphics->ReadPixelColor(w->RPort, lx, ly);
    ULONG cs = IGraphics->ReadPixelColor(&s->RastPort, sx, sy);
    APTR addr = NULL;
    ULONG bpr = 0, pf = 0;
    ULONG cm = 0;
    APTR l = IGraphics->LockBitMapTags(s->RastPort.BitMap, LBM_BaseAddress, &addr, LBM_BytesPerRow, &bpr,
                                       LBM_PixelFormat, &pf, TAG_DONE);
    if (l) {
        cm = *(ULONG *)((UBYTE *)addr + sy * bpr + sx * 4);
        IGraphics->UnlockBitMap(l);
    }
    struct Layer *ly2 = w->RPort->Layer;
    printf("window rp %08lx, screen rp %08lx, memory %08lx; window rp bitmap %p, screen bitmap %p\n", cw, cs, cm,
           w->RPort->BitMap, s->RastPort.BitMap);
    if (ly2) {
        for (struct ClipRect *cr = ly2->ClipRect; cr; cr = cr->Next)
            printf("  cliprect %d,%d-%d,%d lobs %p bitmap %p\n", cr->bounds.MinX, cr->bounds.MinY, cr->bounds.MaxX,
                   cr->bounds.MaxY, cr->lobs, cr->BitMap);
        printf("  layer %d,%d-%d,%d flags %04x super %p\n", ly2->bounds.MinX, ly2->bounds.MinY, ly2->bounds.MaxX,
               ly2->bounds.MaxY, ly2->Flags, ly2->SuperBitMap);
    }
    struct Layer_Info *li = &s->LayerInfo;
    struct BitMap *off = NULL;
    struct Hook *hook = NULL;
    ILayers->GetLayerInfoAttrs(li, LAYERINFO_OffScreenBitMap, &off, LAYERINFO_ComposeHook, &hook, TAG_DONE);
    printf("layerinfo flags %04x, offscreen bitmap %p (%ldx%ld), compose hook %p\n", li->Flags, off,
           off ? (long)IGraphics->GetBitMapAttr(off, BMA_WIDTH) : 0L, off ? (long)IGraphics->GetBitMapAttr(off, BMA_HEIGHT) : 0L,
           hook);
    if (ly2) {
        struct Rectangle b = {0, 0, 0, 0};
        struct BitMap *lb = ILayers->GetOffScreenLayerBitMap(ly2, NULL, &b);
        printf("window layer offscreen bitmap %p bounds %d,%d-%d,%d\n", lb, b.MinX, b.MinY, b.MaxX, b.MaxY);
        for (struct ClipRect *cr = ly2->ClipRect; cr; cr = cr->Next)
            printf("  cliprect off %d,%d flags %08lx home %p\n", cr->OffX, cr->OffY, (unsigned long)cr->Flags, cr->home);
        struct BitMap *src = lb ? lb : off;
        if (src) {
            APTR oa = NULL;
            ULONG obpr = 0;
            APTR ol = IGraphics->LockBitMapTags(src, LBM_BaseAddress, &oa, LBM_BytesPerRow, &obpr, TAG_DONE);
            if (ol) {
                int cand[3][2] = {{sx, sy}, {sx - b.MinX, sy - b.MinY}, {lx, ly}};
                for (int i = 0; i < 3; i++) {
                    int x = cand[i][0], y = cand[i][1];
                    if (x >= 0 && y >= 0 && x < (int)IGraphics->GetBitMapAttr(src, BMA_WIDTH) &&
                        y < (int)IGraphics->GetBitMapAttr(src, BMA_HEIGHT))
                        printf("  offscreen at %d,%d: %08lx\n", x, y, *(ULONG *)((UBYTE *)oa + y * obpr + x * 4));
                }
                printf("  offscreen base %p bpr %lu\n", oa, obpr);
                IGraphics->UnlockBitMap(ol);
            }
        }
    }
    IIntuition->UnlockPubScreen(NULL, s);
    return 0;
}
