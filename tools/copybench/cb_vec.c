/* cb_vec.c: AltiVec candidates (G4 only; built with -maltivec, called only when exec reports
   an AltiVec unit). Edges go through the chip's own code. */
#include <altivec.h>

typedef unsigned char u8;
typedef unsigned int u32;
void *chip_memcpy(void *d, const void *s, unsigned long n);
void *chip_memmove(void *d, const void *s, unsigned long n);

/* forward copy; same 16-byte alignment: lvx/stvx, 4 vectors per iteration; else lvsl/vperm */
void *vec_memcpy(void *d, const void *s, unsigned long n) {
    u8 *dd = d;
    const u8 *ss = s;
    if (n < 64) {
        return chip_memcpy(d, s, n);
    }
    u32 head = (16 - ((u32)dd & 15)) & 15;
    if (head) {
        chip_memcpy(dd, ss, head);
        dd += head, ss += head, n -= head;
    }
    if (((u32)ss & 15) == 0) {
        for (; n >= 64; n -= 64, dd += 64, ss += 64) {
            vector unsigned char a = vec_ld(0, ss), b = vec_ld(16, ss), c = vec_ld(32, ss), e = vec_ld(48, ss);
            vec_st(a, 0, dd), vec_st(b, 16, dd), vec_st(c, 32, dd), vec_st(e, 48, dd);
        }
        for (; n >= 16; n -= 16, dd += 16, ss += 16) {
            vec_st(vec_ld(0, ss), 0, dd);
        }
    } else {
        /* each 16 output bytes from two aligned source blocks; never reads a block that holds
           no needed byte (ss is not aligned here, so ss + 15 lies in the next block) */
        vector unsigned char perm = vec_lvsl(0, ss), prev = vec_ld(0, ss);
        for (; n >= 64; n -= 64, dd += 64, ss += 64) {
            vector unsigned char a = vec_ld(16, ss), b = vec_ld(32, ss), c = vec_ld(48, ss), e = vec_ld(64 - 1, ss);
            vec_st(vec_perm(prev, a, perm), 0, dd);
            vec_st(vec_perm(a, b, perm), 16, dd);
            vec_st(vec_perm(b, c, perm), 32, dd);
            vec_st(vec_perm(c, e, perm), 48, dd);
            prev = e;
        }
        for (; n >= 16; n -= 16, dd += 16, ss += 16) {
            vector unsigned char a = vec_ld(15, ss);
            vec_st(vec_perm(prev, a, perm), 0, dd);
            prev = a;
        }
    }
    if (n) {
        chip_memcpy(dd, ss, n);
    }
    return d;
}

/* memmove: backward over itself with the same 16-byte alignment in vectors, else the chip's */
void *vec_memmove(void *d, const void *s, unsigned long n) {
    u8 *dd = d;
    const u8 *ss = s;
    if (dd <= ss || dd >= ss + n) {
        return vec_memcpy(d, s, n);
    }
    if ((((u32)dd ^ (u32)ss) & 15) || n < 64) {
        return chip_memmove(d, s, n);
    }
    dd += n, ss += n;
    u32 tail = (u32)dd & 15;
    if (tail) {
        dd -= tail, ss -= tail, n -= tail;
        chip_memmove(dd, ss, tail);
    }
    for (; n >= 64; n -= 64) {
        dd -= 64, ss -= 64;
        vector unsigned char a = vec_ld(0, ss), b = vec_ld(16, ss), c = vec_ld(32, ss), e = vec_ld(48, ss);
        vec_st(a, 0, dd), vec_st(b, 16, dd), vec_st(c, 32, dd), vec_st(e, 48, dd);
    }
    for (; n >= 16; n -= 16) {
        dd -= 16, ss -= 16;
        vec_st(vec_ld(0, ss), 0, dd);
    }
    if (n) {
        chip_memmove(dd - n, ss - n, n);
    }
    return d;
}

void vec_invert(u8 *p, u32 bpr, u32 n, u32 h) {
    for (u32 r = 0; r < h; r++, p += bpr) {
        u8 *q = p;
        u32 k = n;
        while (k && ((u32)q & 15)) {
            *q++ ^= 0xFF;
            k--;
        }
        for (; k >= 64; k -= 64, q += 64) {
            vector unsigned char a = vec_ld(0, q), b = vec_ld(16, q), c = vec_ld(32, q), e = vec_ld(48, q);
            vec_st(vec_nor(a, a), 0, q), vec_st(vec_nor(b, b), 16, q);
            vec_st(vec_nor(c, c), 32, q), vec_st(vec_nor(e, e), 48, q);
        }
        for (; k >= 16; k -= 16, q += 16) {
            vector unsigned char a = vec_ld(0, q);
            vec_st(vec_nor(a, a), 0, q);
        }
        while (k--) {
            *q++ ^= 0xFF;
        }
    }
}

/* fill n bytes with the 32-bit pattern c (p 4-aligned, n a multiple of 4) */
void vec_fill32(u8 *p, u32 n, u32 c) {
    while (n && ((u32)p & 15)) {
        *(u32 *)p = c;
        p += 4, n -= 4;
    }
    vector unsigned int v = {c, c, c, c};
    for (; n >= 64; n -= 64, p += 64) {
        vec_st(v, 0, (u32 *)p), vec_st(v, 16, (u32 *)p), vec_st(v, 32, (u32 *)p), vec_st(v, 48, (u32 *)p);
    }
    for (; n >= 16; n -= 16, p += 16) {
        vec_st(v, 0, (u32 *)p);
    }
    for (; n >= 4; n -= 4, p += 4) {
        *(u32 *)p = c;
    }
}
