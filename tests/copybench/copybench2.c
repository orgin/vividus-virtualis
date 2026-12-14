/* copybench2 (2026-12-04, work-list item 10): the board's CPU 2D loops against faster variants,
   on the shapes the board really gets, in RAM and in board memory (a Workbench friend bitmap).
   The chip's code is cb_chip.c (its own flags); AltiVec variants (cb_vec.c) run only when exec
   reports an AltiVec unit (QEMU -cpu 7457: G4; the default -cpu g3 has none).
     copybench2 [ROUNDS]   prints per shape and variant: us per operation, MB/s, and whether the
                           result equals the chip's (bytes compared over the whole buffer)
     copybench2 ROUNDS T   BlitTemplate only (the chip's per-pixel loop against a byte-wise one)
   Build: tests/build.sh copybench.

   Results 2026-12-04 (host guest, stock QEMU 11.0.1, blob; chip 1.28), RAM and board memory alike:
   - Copies: the chip's memmove (doubles, 8 per iteration) runs at 3.3-3.5 GB/s on every scroll
     and drag shape; nothing beats it. Doubles x16 2.6-2.9, newlib 1.4, CopyMemQuick 0.8 GB/s.
     G4 (-cpu 7457_v1.2) AltiVec lvx/stvx: same speed when both sides share the 16-byte
     alignment (QEMU 11 does a 128-bit access as two 64-bit ones), 5x slower through vperm
     otherwise. The one slow case: a backward copy whose ends are not word-aligned (16-bit
     ScrollRaster right by an odd pixel count, 8-bit drags) is a byte loop, 0.5 against 1.6 GB/s.
   - InvertRect: bytes 1.07 us for a 32-bit 8x16 cursor, words 0.49 us (16/8-bit cursors: no
     gain); 640x400 32-bit 1970 -> 560 us.
   - 8-bit fills: 640x400 265 -> 93 us in words; small ones (32x32, 8x16) slower that way.
     32/16-bit fills (doubles already): AltiVec 2x on G4 for large ones, slower for small.
   - BlitTemplate: 13-17 ns a pixel, byte-wise 7-10 ns (exact at 8, 16, 32 bits, all modes).
   With a -DVGC_OPSTATS chip timing only these loops, `List >CON:0/40/1100/800 SYS:System ALL`:
   32-bit 12.8 s, of it 1.6 s copies (~38,000 bands of ~28k pixels, graphics.library's scroll
   split under the GPU's 128 KB), 0.09 s fills, 0.02 s inverts; 16-bit 10.5 s, 0.93 s copies;
   8-bit (not composited) 4.0 s, 0.65 s copies, 0.21 s BlitTemplate, 0.07-0.1 s fills. Drawer
   scrolls and window drags: under 1% of the time in these loops. So faster CPU loops gain
   under 0.1% at 32/16 bits and about 0.15 s of the 8-bit listing (work-list item 10, CPU
   part). Built for 8 bits in vividus.chip 1.29 (BlitTemplate byte-wise, 8-bit fill rows from
   96 bytes in words; cand_template/cand_fill8 here are that code): alternating boots, 8-bit
   Workbench, the listing 4.75-5.00 -> 4.37-4.74 s (means 4.85 -> 4.58), gfx2d Text 54 chars
   4,381-4,903 -> 9,126-9,128 ops/s; RectFill 32x32 and ScrollRaster unchanged. */
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/timer.h>
#include <devices/timer.h>
#include <exec/exectags.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
void *chip_memcpy(void *d, const void *s, unsigned long n);
void *chip_memmove(void *d, const void *s, unsigned long n);
void chip_fillRow(u8 *p, u32 w, u32 bpp, u32 c);
void chip_invert(u8 *p, u32 bpr, u32 n, u32 h);
void *cand_memcpy16(void *d, const void *s, unsigned long n);
void cand_invertW(u8 *p, u32 bpr, u32 n, u32 h);
void cand_fill8(u8 *p, u32 w, u32 c);
void *vec_memcpy(void *d, const void *s, unsigned long n);
void *vec_memmove(void *d, const void *s, unsigned long n);
void vec_invert(u8 *p, u32 bpr, u32 n, u32 h);
void vec_fill32(u8 *p, u32 n, u32 c);
void chip_template(u8 *row, u32 bpr, const u8 *src, u32 sbpr, u32 xoff, u32 dm, u32 fg, u32 bg, u32 w, u32 h, u32 bpp);
void cand_template(u8 *row, u32 bpr, const u8 *src, u32 sbpr, u32 xoff, u32 dm, u32 fg, u32 bg, u32 w, u32 h, u32 bpp);
typedef void (*tfn)(u8 *, u32, const u8 *, u32, u32, u32, u32, u32, u32, u32, u32);

static struct TimerIFace *ITimerX;
static uint64 us(void) {
    struct TimeVal tv;
    ITimerX->GetUpTime(&tv);
    return (uint64)tv.Seconds * 1000000 + tv.Microseconds;
}

#define W 1920
#define H 1080
#define BPR (W * 4)
#define BYTES (BPR * H)
static int rounds = 3, altivec;
static u8 *ref; /* RAM copy of the chip's result */

typedef void *(*mmfn)(void *, const void *, unsigned long);
static void *cmq(void *d, const void *s, unsigned long n) { /* reference: exec, no overlap */
    IExec->CopyMemQuick(s, d, n);
    return d;
}
static void *nlib(void *d, const void *s, unsigned long n) { return memmove(d, s, n); }

/* blit.c copyRect: one call per row, bottom row first when moving down */
static void copyRect(mmfn f, u8 *base, u32 bpr, int x, int y, int dx, int dy, u32 w, u32 h, u32 bpp) {
    u32 n = w * bpp;
    u8 *s = base + y * bpr + x * bpp, *d = base + dy * bpr + dx * bpp;
    if (dy > y) {
        s += (h - 1) * bpr, d += (h - 1) * bpr;
        for (u32 r = 0; r < h; r++, s -= bpr, d -= bpr) f(d, s, n);
    } else {
        for (u32 r = 0; r < h; r++, s += bpr, d += bpr) f(d, s, n);
    }
}

static void pattern(u8 *b) {
    u32 *w = (u32 *)b;
    for (u32 i = 0; i < BYTES / 4; i++) w[i] = i * 2654435761u;
}

struct shape {
    const char *name;
    int kind; /* 0 copy, 1 invert, 2 fill */
    u32 bpp, bpr;
    int x, y, dx, dy;
    u32 w, h, reps;
};
struct variant {
    const char *name;
    mmfn copy;
    void (*inv)(u8 *, u32, u32, u32);
    int fill; /* 0 chip fillRow, 1 cand_fill8, 2 vec_fill32 */
    int vec;
};

static void op(const struct shape *sh, const struct variant *v, u8 *buf) {
    if (sh->kind == 0) {
        copyRect(v->copy, buf, sh->bpr, sh->x, sh->y, sh->dx, sh->dy, sh->w, sh->h, sh->bpp);
    } else if (sh->kind == 1) {
        v->inv(buf + sh->y * sh->bpr + sh->x * sh->bpp, sh->bpr, sh->w * sh->bpp, sh->h);
    } else {
        u8 *p = buf + sh->y * sh->bpr + sh->x * sh->bpp;
        u32 c = sh->bpp == 1 ? 0x5A : sh->bpp == 2 ? 0x5AA5 : 0x11223344;
        for (u32 r = 0; r < sh->h; r++, p += sh->bpr) {
            if (v->fill == 0) chip_fillRow(p, sh->w, sh->bpp, c);
            else if (v->fill == 1) cand_fill8(p, sh->w, c);
            else vec_fill32(p, sh->w * sh->bpp, sh->bpp == 2 ? (c << 16) | c : c);
        }
    }
}

static void bench(const char *where, u8 *buf, const struct shape *sh, const struct variant *vs, int nv) {
    for (int i = 0; i < nv; i++) {
        const struct variant *v = &vs[i];
        if (v->vec && !altivec) continue;
        /* correctness: one operation on the pattern, against the chip's (variant 0) result */
        pattern(buf);
        op(sh, v, buf);
        const char *ok = "";
        if (i == 0) memcpy(ref, buf, BYTES);
        else if (memcmp(ref, buf, BYTES)) ok = "  DIFFERS";
        uint64 best = ~0ULL;
        for (int r = 0; r < rounds; r++) {
            uint64 t0 = us();
            for (u32 k = 0; k < sh->reps; k++) op(sh, v, buf);
            uint64 t = us() - t0;
            if (t < best) best = t;
        }
        double per = (double)best / sh->reps;
        double mb = per > 0 ? (double)sh->w * sh->h * sh->bpp / per : 0;
        printf("%-6s %-30s %-14s %9.2f us %6.0f MB/s%s\n", where, sh->name, v->name, per, mb, ok);
    }
}

/* text: a template of 1100 x 16 (glyph-like bits), drawn like the console's line of text */
static u8 tmpl[140 * 16];
static void templates(u8 *buf, u32 reps) {
    for (u32 i = 0; i < sizeof(tmpl); i++) tmpl[i] = (u8)((i * 37) ^ (i >> 3) ^ ((i & 1) ? 0x18 : 0x3C));
    static const char *const dmn[4] = {"JAM1", "JAM2", "COMPLEMENT", "JAM2|INVERSVID"};
    static const u32 dms[4] = {0, 1, 2, 5};
    static const u32 bpps[3] = {1, 2, 4};
    for (int b = 0; b < 3; b++)
        for (int d = 0; d < 4; d++)
            for (u32 xi = 0; xi < 8; xi++) {
                static const u32 xos[8] = {0, 3, 7, 12, 0, 1, 7, 9};
                u32 xo = xos[xi], tw = xi < 4 ? 1100 - xo : 5 + xi; /* also narrow ones (5-12 px) */
                u32 bpp = bpps[b];
                u32 bpr = W * bpp, fg = bpp == 1 ? 0x21 : bpp == 2 ? 0x1234 : 0x00FF8040, bg = bpp == 1 ? 0x07 : bpp == 2 ? 0xF0F0 : 0x00102030;
                uint64 best[2];
                for (int v = 0; v < 2; v++) {
                    tfn f = v ? cand_template : chip_template;
                    pattern(buf);
                    f(buf + 100 * bpr + 101 * bpp, bpr, tmpl, 140, xo, dms[d], fg, bg, tw, 16, bpp);
                    const char *ok = "";
                    if (v == 0) memcpy(ref, buf, BYTES);
                    else if (memcmp(ref, buf, BYTES)) ok = "  DIFFERS";
                    best[v] = ~0ULL;
                    for (int r = 0; r < rounds; r++) {
                        uint64 t0 = us();
                        for (u32 k = 0; k < reps; k++) f(buf + 100 * bpr + 101 * bpp, bpr, tmpl, 140, xo, dms[d], fg, bg, tw, 16, bpp);
                        uint64 t = us() - t0;
                        if (t < best[v]) best[v] = t;
                    }
                    printf("RAM    template %4lux16 %db %-14s xoff %2lu %-10s %8.2f us %6.1f ns/px%s\n", (unsigned long)tw, (int)bpp * 8, dmn[d],
                           (unsigned long)xo, v ? "byte-wise" : "chip", (double)best[v] / reps, best[v] * 1000.0 / reps / (tw * 16), ok);
                }
            }
}

int main(int argc, char **argv) {
    int tonly = argc > 2 && argv[2][0] == 'T';
    if (argc > 1) rounds = atoi(argv[1]);
    struct Library *tb = (struct Library *)IExec->FindName(&((struct ExecBase *)IExec->Data.LibBase)->DeviceList, "timer.device");
    ITimerX = (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL);
    uint32 unit = 0;
    IExec->GetCPUInfoTags(GCIT_VectorUnit, &unit, TAG_DONE);
    altivec = unit == VECTORTYPE_ALTIVEC;
    CONST_STRPTR model = NULL;
    IExec->GetCPUInfoTags(GCIT_ModelString, &model, TAG_DONE);
    printf("CPU %s, AltiVec %s, %d rounds (best)\n", model ? (const char *)model : "?", altivec ? "yes" : "no", rounds);

    /* shapes: a console 1100x784 inside a 1920-wide screen (32-bit bpr 7680, 16-bit 3840,
       8-bit 1920), x chosen so rows start 4 bytes off a 16-byte boundary */
    static const struct shape copies[] = {
        {"scroll up 16px 1100x784 32b", 0, 4, BPR, 101, 116, 101, 100, 1100, 784, 20},
        {"scroll down 16px 32b", 0, 4, BPR, 101, 100, 101, 116, 1100, 784, 20},
        {"scroll up 16px 1100x784 16b", 0, 2, W * 2, 102, 116, 102, 100, 1100, 784, 40},
        {"scroll up 16px 1100x784 8b", 0, 1, W, 104, 116, 104, 100, 1100, 784, 60},
        {"hscroll right 8px 32b", 0, 4, BPR, 101, 100, 109, 100, 1100, 784, 20},
        {"hscroll right 1px 16b", 0, 2, W * 2, 101, 100, 102, 100, 1100, 784, 20},
        {"drag +3,+5 px 600x400 32b", 0, 4, BPR, 301, 200, 304, 205, 600, 400, 40},
        {"drag -3,-5 px 600x400 32b", 0, 4, BPR, 304, 205, 301, 200, 600, 400, 40},
        {"drag +1,+5 px 600x400 16b", 0, 2, W * 2, 301, 200, 302, 205, 600, 400, 60},
        {"copy 64x64 32b (no overlap)", 0, 4, BPR, 101, 100, 501, 300, 64, 64, 3000},
        {"glyph 8x16 32b", 0, 4, BPR, 101, 100, 701, 300, 8, 16, 30000},
    };
    static const struct variant cv[] = {
        {"chip memmove", chip_memmove, 0, 0, 0},
        {"doubles x16", cand_memcpy16, 0, 0, 0},
        {"newlib memmove", nlib, 0, 0, 0},
        {"AltiVec", vec_memmove, 0, 0, 1},
    };
    static const struct variant cvq[] = { /* non-overlapping only: exec's too */
        {"chip memmove", chip_memmove, 0, 0, 0},
        {"doubles x16", cand_memcpy16, 0, 0, 0},
        {"newlib memmove", nlib, 0, 0, 0},
        {"CopyMemQuick", cmq, 0, 0, 0},
        {"AltiVec", vec_memmove, 0, 0, 1},
    };
    static const struct shape inverts[] = {
        {"invert cursor 8x16 32b", 1, 4, BPR, 101, 100, 0, 0, 8, 16, 20000},
        {"invert cursor 8x16 16b", 1, 2, W * 2, 101, 100, 0, 0, 8, 16, 20000},
        {"invert cursor 8x16 8b", 1, 1, W, 101, 100, 0, 0, 8, 16, 20000},
        {"invert 640x400 32b", 1, 4, BPR, 101, 100, 0, 0, 640, 400, 10},
    };
    static const struct variant iv[] = {
        {"chip bytes", 0, chip_invert, 0, 0},
        {"words x8", 0, cand_invertW, 0, 0},
        {"AltiVec", 0, vec_invert, 0, 1},
    };
    static const struct shape fills8[] = {
        {"fill 640x400 8b", 2, 1, W, 101, 100, 0, 0, 640, 400, 40},
        {"fill 32x32 8b", 2, 1, W, 101, 100, 0, 0, 32, 32, 20000},
        {"fill 8x16 8b", 2, 1, W, 101, 100, 0, 0, 8, 16, 30000},
        {"fill 64x20 8b", 2, 1, W, 103, 100, 0, 0, 64, 20, 20000},
        {"fill 67x20 8b", 2, 1, W, 102, 100, 0, 0, 67, 20, 20000},
        {"fill 1100x16 8b", 2, 1, W, 100, 100, 0, 0, 1100, 16, 5000},
    };
    static const struct variant fv8[] = {
        {"chip bytes", 0, 0, 0, 0},
        {"words/doubles", 0, 0, 1, 0},
    };
    static const struct shape fills32[] = {
        {"fill 640x400 32b", 2, 4, BPR, 101, 100, 0, 0, 640, 400, 40},
        {"fill 640x400 16b", 2, 2, W * 2, 102, 100, 0, 0, 640, 400, 40},
        {"fill 32x32 32b", 2, 4, BPR, 101, 100, 0, 0, 32, 32, 20000},
    };
    static const struct variant fv32[] = {
        {"chip doubles", 0, 0, 0, 0},
        {"AltiVec", 0, 0, 2, 1},
    };

    ref = IExec->AllocVecTags(BYTES, AVT_Type, MEMF_SHARED, TAG_DONE);
    u8 *ram = IExec->AllocVecTags(BYTES + 64, AVT_Type, MEMF_SHARED, AVT_Alignment, 64, TAG_DONE);
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    struct BitMap *bm = IGraphics->AllocBitMapTags(W, H * 2, 32, BMATags_Friend, scr->RastPort.BitMap,
                                                   BMATags_Displayable, TRUE, TAG_DONE);
    APTR p = NULL;
    uint32 bpr = 0;
    APTR lk = bm ? IGraphics->LockBitMapTags(bm, LBM_BaseAddress, &p, LBM_BytesPerRow, &bpr, TAG_DONE) : NULL;
    u8 *board = NULL;
    if (lk && bpr * H * 2 >= BYTES + 64) {
        board = (u8 *)(((u32)p + 63) & ~63U);
    }
    printf("RAM %p, board %p (bitmap bpr %lu)\n", ram, board, (unsigned long)bpr);
    if (ram && ref) templates(ram, 40);
    u8 *ram0 = ram;
    if (tonly) board = NULL, ram = NULL;
    for (int pass = 0; pass < 2; pass++) {
        u8 *buf = pass ? board : ram;
        const char *where = pass ? "board" : "RAM";
        if (buf == NULL || ref == NULL) continue;
        for (u32 i = 0; i < sizeof(copies) / sizeof(copies[0]); i++) {
            int noovl = strstr(copies[i].name, "no overlap") || strstr(copies[i].name, "glyph");
            bench(where, buf, &copies[i], noovl ? cvq : cv, noovl ? 5 : 4);
        }
        for (u32 i = 0; i < sizeof(inverts) / sizeof(inverts[0]); i++) bench(where, buf, &inverts[i], iv, 3);
        for (u32 i = 0; i < sizeof(fills8) / sizeof(fills8[0]); i++) bench(where, buf, &fills8[i], fv8, 2);
        for (u32 i = 0; i < sizeof(fills32) / sizeof(fills32[0]); i++) bench(where, buf, &fills32[i], fv32, 2);
    }
    if (lk) IGraphics->UnlockBitMap(lk);
    if (bm) IGraphics->FreeBitMap(bm);
    IIntuition->UnlockPubScreen(NULL, scr);
    IExec->FreeVec(ram0);
    IExec->FreeVec(ref);
    return 0;
}
