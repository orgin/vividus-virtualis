/* cb_chip.c: vividus.chip 1.28's own CPU loops, copied verbatim (init.c memcpy/memmove, blit.c
   fillWords/fillRow and InvertRect's byte loop), built with the chip's flags (-O2 -fno-builtin)
   so copybench times the code the board runs. Names prefixed chip_. Plus the G3-safe
   candidates (cand_*): integer/FP only, no AltiVec; cand_fill8 and cand_template are 1.29's
   8-bit fill rows and BlitTemplate rows, verbatim. */
#include <exec/types.h>

typedef unsigned char u8;
typedef unsigned int u32;

static void copyUp(u32 *dw, const u32 *sw, unsigned long words) {
    double *d = (double *)dw;
    const double *s = (const double *)sw;
    unsigned long m = words >> 1;
    for (; m >= 8; m -= 8, d += 8, s += 8) {
        double a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
        d[0] = a, d[1] = b, d[2] = c, d[3] = e, d[4] = f, d[5] = g, d[6] = h, d[7] = i;
    }
    while (m--) {
        *d++ = *s++;
    }
    if (words & 1) {
        *(u32 *)d = *(const u32 *)s;
    }
}

static void copyUpHalf(u32 *dw, const u8 *ss, unsigned long words) {
    const u32 *sw = (const u32 *)(ss - 2);
    u32 prev = *sw++;
    for (; words >= 4; words -= 4, dw += 4, sw += 4) {
        u32 a = sw[0], b = sw[1], c = sw[2], e = sw[3];
        dw[0] = (prev << 16) | (a >> 16);
        dw[1] = (a << 16) | (b >> 16);
        dw[2] = (b << 16) | (c >> 16);
        dw[3] = (c << 16) | (e >> 16);
        prev = e;
    }
    while (words--) {
        u32 a = *sw++;
        *dw++ = (prev << 16) | (a >> 16);
        prev = a;
    }
}

void *chip_memcpy(void *d, const void *s, unsigned long n) {
    u8 *dd = d;
    const u8 *ss = s;
    u32 rel = ((u32)dd ^ (u32)ss) & 3;
    if (rel == 0 || (rel == 2 && n >= 8)) {
        while (n && ((u32)dd & 3)) {
            *dd++ = *ss++;
            n--;
        }
        if (rel == 0) {
            copyUp((u32 *)dd, (const u32 *)ss, n >> 2);
        } else {
            copyUpHalf((u32 *)dd, ss, n >> 2);
        }
        dd += n & ~3UL;
        ss += n & ~3UL;
        n &= 3;
    }
    while (n--) {
        *dd++ = *ss++;
    }
    return d;
}

void *chip_memmove(void *d, const void *s, unsigned long n) {
    u8 *dd = d;
    const u8 *ss = s;
    if (dd <= ss || dd >= ss + n) {
        return chip_memcpy(d, s, n);
    }
    dd += n;
    ss += n;
    if ((((u32)dd | (u32)ss | n) & 3) == 0) {
        unsigned long words = n >> 2;
        if (words & 1) {
            dd -= 4, ss -= 4;
            *(u32 *)dd = *(const u32 *)ss;
        }
        double *dw = (double *)dd;
        const double *sw = (const double *)ss;
        unsigned long m = words >> 1;
        for (; m >= 8; m -= 8) {
            dw -= 8, sw -= 8;
            double a = sw[0], b = sw[1], c = sw[2], e = sw[3], f = sw[4], g = sw[5], h = sw[6], i = sw[7];
            dw[0] = a, dw[1] = b, dw[2] = c, dw[3] = e, dw[4] = f, dw[5] = g, dw[6] = h, dw[7] = i;
        }
        while (m--) {
            *--dw = *--sw;
        }
        return d;
    }
    while (n--) {
        *--dd = *--ss;
    }
    return d;
}

/* blit.c 1.28 */
static void fillWords(u32 *q, u32 n, u32 c) {
    union {
        u32 w[2];
        double d;
    } u;
    u.w[0] = u.w[1] = c;
    double v = u.d, *d = (double *)q;
    u32 m = n >> 1;
    for (; m >= 8; m -= 8, d += 8) {
        d[0] = v, d[1] = v, d[2] = v, d[3] = v, d[4] = v, d[5] = v, d[6] = v, d[7] = v;
    }
    while (m--) {
        *d++ = v;
    }
    if (n & 1) {
        *(u32 *)d = c;
    }
}

static void *chip_memset(void *d, int c, unsigned long n) {
    u8 *dd = d;
    while (n--) {
        *dd++ = (u8)c;
    }
    return d;
}

void chip_fillRow(u8 *p, u32 w, u32 bpp, u32 c) {
    if (bpp == 2 && !((u32)p & 2) && w >= 2) {
        c = (c & 0xFFFF) | (c << 16);
        fillWords((u32 *)p, w >> 1, c);
        if (w & 1) {
            *(unsigned short *)(p + (w & ~1U) * 2) = (unsigned short)c;
        }
    } else if (bpp == 4) {
        fillWords((u32 *)p, w, c);
    } else if (bpp == 2) {
        unsigned short *q = (unsigned short *)p;
        while (w--) {
            *q++ = (unsigned short)c;
        }
    } else if (bpp == 1) {
        chip_memset(p, (int)(c & 0xFF), w);
    }
}

/* InvertRect's loop (n bytes per row) */
void chip_invert(u8 *p, u32 bpr, u32 n, u32 h) {
    for (u32 r = 0; r < h; r++, p += bpr) {
        for (u32 i = 0; i < n; i++) {
            p[i] ^= 0xFF;
        }
    }
}

/* ---- G3-safe candidates ---- */

/* forward copy, 16 doubles per iteration (else as chip_memcpy) */
static void copyUp16(u32 *dw, const u32 *sw, unsigned long words) {
    double *d = (double *)dw;
    const double *s = (const double *)sw;
    unsigned long m = words >> 1;
    for (; m >= 16; m -= 16, d += 16, s += 16) {
        double a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
        double a2 = s[8], b2 = s[9], c2 = s[10], e2 = s[11], f2 = s[12], g2 = s[13], h2 = s[14], i2 = s[15];
        d[0] = a, d[1] = b, d[2] = c, d[3] = e, d[4] = f, d[5] = g, d[6] = h, d[7] = i;
        d[8] = a2, d[9] = b2, d[10] = c2, d[11] = e2, d[12] = f2, d[13] = g2, d[14] = h2, d[15] = i2;
    }
    while (m--) {
        *d++ = *s++;
    }
    if (words & 1) {
        *(u32 *)d = *(const u32 *)s;
    }
}

void *cand_memcpy16(void *d, const void *s, unsigned long n) {
    u8 *dd = d;
    const u8 *ss = s;
    if ((((u32)dd ^ (u32)ss) & 3) == 0) {
        while (n && ((u32)dd & 3)) {
            *dd++ = *ss++;
            n--;
        }
        copyUp16((u32 *)dd, (const u32 *)ss, n >> 2);
        dd += n & ~3UL;
        ss += n & ~3UL;
        n &= 3;
        while (n--) {
            *dd++ = *ss++;
        }
        return d;
    }
    return chip_memcpy(d, s, n);
}

/* invert in words (8 per iteration), bytes at the edges */
void cand_invertW(u8 *p, u32 bpr, u32 n, u32 h) {
    for (u32 r = 0; r < h; r++, p += bpr) {
        u8 *q = p;
        u32 k = n;
        while (k && ((u32)q & 3)) {
            *q++ ^= 0xFF;
            k--;
        }
        u32 *w = (u32 *)q;
        u32 m = k >> 2;
        for (; m >= 8; m -= 8, w += 8) {
            u32 a = w[0], b = w[1], c = w[2], e = w[3], f = w[4], g = w[5], hh = w[6], i = w[7];
            w[0] = ~a, w[1] = ~b, w[2] = ~c, w[3] = ~e, w[4] = ~f, w[5] = ~g, w[6] = ~hh, w[7] = ~i;
        }
        while (m--) {
            *w = ~*w;
            w++;
        }
        q = (u8 *)w;
        k &= 3;
        while (k--) {
            *q++ ^= 0xFF;
        }
    }
}

/* 8-bit fill: 1.29 blit.c fillRow's bpp 1 branches, verbatim */
void cand_fill8(u8 *p, u32 w, u32 c) {
    if (0) {
    } else if (w >= 96) {
        /* 1.29: four pixels per word, in doubles (tools/copybench2: a 640x400 fill 265 -> 93 us
           under QEMU, 1100x16 18 -> 5.7 us); byte stores are as fast up to ~70 bytes, so
           narrower rows stay bytes */
        c = (c & 0xFF) * 0x01010101u;
        while ((u32)p & 3) {
            *p++ = (u8)c;
            w--;
        }
        fillWords((u32 *)p, w >> 2, c);
        p += w & ~3U;
        for (w &= 3; w; w--) {
            *p++ = (u8)c;
        }
    } else {
        chip_memset(p, (int)(c & 0xFF), w);
    }
}

/* ---- BlitTemplate (blit.c 1.28's per-pixel loop) and a byte-wise candidate ---- */
#define JAM2 1
#define COMPLEMENT 2
#define INVERSVID 4
static inline void putPixel(u8 *p, u32 bpp, u32 c) {
    if (bpp == 4) {
        *(u32 *)p = c;
    } else if (bpp == 2) {
        *(unsigned short *)p = (unsigned short)c;
    } else if (bpp == 1) {
        *p = (u8)c;
    } else {
        p[0] = (u8)(c >> 16);
        p[1] = (u8)(c >> 8);
        p[2] = (u8)c;
    }
}
static inline void xorPixel(u8 *p, u32 bpp) {
    for (u32 i = 0; i < bpp; i++) {
        p[i] ^= 0xFF;
    }
}
void chip_template(u8 *row, u32 bpr, const u8 *src, u32 sbpr, u32 xoff, u32 dm, u32 fg, u32 bg, u32 w, u32 h, u32 bpp) {
    for (u32 r = 0; r < h; r++, row += bpr, src += sbpr) {
        u8 *p = row;
        for (u32 c = 0; c < w; c++, p += bpp) {
            u32 b = xoff + c;
            int set = (src[b >> 3] >> (7 - (b & 7))) & 1;
            if (dm & INVERSVID) {
                set = !set;
            }
            if (dm & COMPLEMENT) {
                if (set) {
                    xorPixel(p, bpp);
                }
            } else if (set) {
                putPixel(p, bpp, fg);
            } else if (dm & JAM2) {
                putPixel(p, bpp, bg);
            }
        }
    }
}

/* 1.29 blit.c templateRows, verbatim (types renamed) */
static inline void templateRows(u8 *row, u32 bpr, const u8 *src, int sbpr, u32 xoff, u32 dm,
                                u32 fg, u32 bg, u32 w, u32 h, const u32 bpp) {
    u32 inv = (dm & INVERSVID) ? 0xFF : 0, sh = xoff & 7, diff = fg ^ bg;
    for (u32 r = 0; r < h; r++, row += bpr, src += sbpr) {
        const u8 *s = src + (xoff >> 3);
        u8 *p = row;
        for (u32 c = 0; c < w; c += 8, s++, p += 8 * bpp) {
            u32 k = w - c < 8 ? w - c : 8; /* pixels in this group */
            u32 bits = (u32)s[0] << sh;
            if (sh && sh + k > 8) {
                bits |= s[1] >> (8 - sh);
            }
            bits = (bits ^ inv) & 0xFF; /* the group's pixels from bit 7 down: set = FgPen */
            if (dm & COMPLEMENT) {
                bits &= 0xFF00U >> k;
                for (u32 i = 0; bits; i++, bits = (bits << 1) & 0xFF) {
                    if (bits & 0x80) {
                        xorPixel(p + i * bpp, bpp);
                    }
                }
            } else if (dm & JAM2) {
                for (u32 i = 0; i < k; i++) {
                    putPixel(p + i * bpp, bpp, bg ^ (diff & -((bits >> (7 - i)) & 1)));
                }
            } else {
                bits &= 0xFF00U >> k;
                for (u32 i = 0; bits; i++, bits = (bits << 1) & 0xFF) {
                    if (bits & 0x80) {
                        putPixel(p + i * bpp, bpp, fg);
                    }
                }
            }
        }
    }
}

void cand_template(u8 *row, u32 bpr, const u8 *src, u32 sbpr, u32 xoff, u32 dm, u32 fg, u32 bg, u32 w, u32 h, u32 bpp) {
    if (bpp == 1) templateRows(row, bpr, src, sbpr, xoff, dm, fg, bg, w, h, 1);
    else if (bpp == 2) templateRows(row, bpr, src, sbpr, xoff, dm, fg, bg, w, h, 2);
    else if (bpp == 4) templateRows(row, bpr, src, sbpr, xoff, dm, fg, bg, w, h, 4);
    else chip_template(row, bpr, src, sbpr, xoff, dm, fg, bg, w, h, bpp);
}
