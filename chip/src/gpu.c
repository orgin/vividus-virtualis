/*
 * gpu.c -- the board's 2D work on the host GPU.
 *
 * With board memory in the device's host-visible region (init.c sharedMemory), the host GPU
 * reaches the same pixels as the CPU. Large copies (BlitRect, BlitRectNoMaskComplete) then run
 * as one compute dispatch each instead of on the emulated CPU; the board is an asynchronous
 * blitter: vgc_GpuCopy queues the work and returns, vgc_GpuWait waits for it. Everything that
 * touches board memory with the CPU waits first: the CPU 2D functions, WaitBlitter (and so
 * every graphics.library caller that locks a bitmap or draws itself), FreeCardMem, and the
 * flush task before it uploads (the host's transfer reads the memory with its CPU at once).
 *
 * The kernel (TGSI, one thread per 32-bit destination word of a row) works on bytes: unaligned
 * sources are read as two words and shifted, edge words merged under a byte mask, the 4-bit op
 * over (S, D) applied with four all-or-nothing masks; so one kernel serves 8, 16 and 32 bits
 * and every op. Checked against the CPU on random rectangles (vividustest gpucopy).
 * Pitfalls: a buffer LOAD into .y reads the word at address + 4 (the component counts), so
 * every load goes into an .x; rows less than a word apart share their edge words, so then even
 * and odd rows go in two dispatches; overlapping source and destination go through a scratch
 * area at the top of board memory (only with -DVGC_GPUSCROLL since 1.24: scrolls are faster on
 * the CPU; since 1.28 the area is 64 KB without it).
 */
#include "vgc.h"
#include <proto/exec.h>

extern struct ExecIFace *g_IExec;
#ifdef VGC_TIMING
uint64 g_gpuWaitUs[4]; /* time in vgc_GpuWait: flush task, compose.task, presenting task, others */
uint32 g_gpuWaitN[4];
#endif

#define CCMD_CREATE_OBJECT 1
#define CCMD_SET_CONSTANT_BUFFER 12
#define CCMD_BIND_SHADER 31
#define CCMD_SET_SHADER_BUFFERS 34
#define CCMD_SET_SHADER_IMAGES 35
#define CCMD_MEMORY_BARRIER 36
#define CCMD_LAUNCH_GRID 37
#define OBJ_SHADER 4
#define SHADER_COMPUTE 5
#define BARRIER_SHADER_BUFFER 2
#define BARRIER_MAPPED_BUFFER 1
#define COPY_SHADER 0x7001 /* object handle in the board's context */
#define VCMD(cmd, obj, len) (((uint32)(len) << 16) | ((uint32)(obj) << 8) | (uint32)(cmd))
/* 1.28: the scratch area at the top of board memory holds only the start-up self-tests (the copy
   test at 0, compSelfTest at +8192, comp16SelfTest at +16384: under 24 KB) since GPU scrolls went
   back to the CPU in 1.24; 64 KB leaves bitmaps 16 MB more before they spill into RAM. The old
   ways (-DVGC_GPUSCROLL: overlapping copies through it; -DVGC_GPUDELAY: 8 MB busy copies) keep
   16 MB. */
#if defined(VGC_GPUSCROLL) || defined(VGC_GPUDELAY)
#define SCRATCH_SIZE (16 * 1024 * 1024)
#else
#define SCRATCH_SIZE (64 * 1024)
#endif
#ifndef VGC_GPU2DMIN
#define VGC_GPU2DMIN (128 * 1024) /* bytes per copy from which the GPU does it */
#endif

/* constants: [0] d0 dp s0 sp, [1] wb lim needD fill, [2] k8 k4 k2 k1, [3] rowStep rowStart pattern - */
static const char csCopy[] =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..3]\n"
    "DCL TEMP[0..11]\n"
    "IMM[0] UINT32 {64, 4294967292, 4, 3}\n"
    "IMM[1] UINT32 {3, 32, 4294967295, 0}\n"
    /* i = word in the row, y = row, drow / srow = the row's first byte */
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][3].xxxx, CONST[0][3].yyyy\n"
    "UMAD TEMP[0].z, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "UMAD TEMP[0].w, TEMP[0].yyyy, CONST[0][0].wwww, CONST[0][0].zzzz\n"
    /* A = the word's address, inside the row? */
    "AND TEMP[1].x, TEMP[0].zzzz, IMM[0].yyyy\n"
    "UMAD TEMP[1].x, TEMP[0].xxxx, IMM[0].zzzz, TEMP[1].xxxx\n"
    "UADD TEMP[1].y, TEMP[0].zzzz, CONST[0][1].xxxx\n"
    "USLT TEMP[1].z, TEMP[1].xxxx, TEMP[1].yyyy\n"
    "UIF TEMP[1].zzzz\n"
    /* S = the fill pattern, or the source bytes for A: q = A + srow - drow, two words shifted
       by (q & 3) bytes */
    "UIF CONST[0][1].wwww\n"
    "MOV TEMP[5].x, CONST[0][3].zzzz\n"
    "ELSE\n"
    "INEG TEMP[2].y, TEMP[0].zzzz\n"
    "UADD TEMP[2].x, TEMP[1].xxxx, TEMP[0].wwww\n"
    "UADD TEMP[2].x, TEMP[2].xxxx, TEMP[2].yyyy\n"
    "AND TEMP[2].y, TEMP[2].xxxx, IMM[0].yyyy\n"
    "AND TEMP[2].z, TEMP[2].xxxx, IMM[0].wwww\n"
    "SHL TEMP[2].z, TEMP[2].zzzz, IMM[1].xxxx\n"
    "UMIN TEMP[3].x, TEMP[2].yyyy, CONST[0][1].yyyy\n"
    "LOAD TEMP[4].x, BUFFER[0], TEMP[3].xxxx\n"
    "MOV TEMP[5].x, TEMP[4].xxxx\n"
    "UIF TEMP[2].zzzz\n"
    "UADD TEMP[3].y, TEMP[2].yyyy, IMM[0].zzzz\n"
    "UMIN TEMP[3].y, TEMP[3].yyyy, CONST[0][1].yyyy\n"
    "LOAD TEMP[10].x, BUFFER[0], TEMP[3].yyyy\n"
    "USHR TEMP[5].x, TEMP[4].xxxx, TEMP[2].zzzz\n"
    "INEG TEMP[3].w, TEMP[2].zzzz\n"
    "UADD TEMP[3].z, IMM[1].yyyy, TEMP[3].wwww\n"
    "SHL TEMP[3].z, TEMP[10].xxxx, TEMP[3].zzzz\n"
    "OR TEMP[5].x, TEMP[5].xxxx, TEMP[3].zzzz\n"
    "ENDIF\n"
    "ENDIF\n"
    /* m = the bytes of A inside the row */
    "MOV TEMP[6].x, IMM[1].zzzz\n"
    "USLT TEMP[6].y, TEMP[1].xxxx, TEMP[0].zzzz\n"
    "UIF TEMP[6].yyyy\n"
    "INEG TEMP[6].z, TEMP[1].xxxx\n"
    "UADD TEMP[6].z, TEMP[0].zzzz, TEMP[6].zzzz\n"
    "SHL TEMP[6].z, TEMP[6].zzzz, IMM[1].xxxx\n"
    "SHL TEMP[6].x, TEMP[6].xxxx, TEMP[6].zzzz\n"
    "ENDIF\n"
    "UADD TEMP[6].y, TEMP[1].xxxx, IMM[0].zzzz\n"
    "USLT TEMP[6].z, TEMP[1].yyyy, TEMP[6].yyyy\n"
    "UIF TEMP[6].zzzz\n"
    "INEG TEMP[6].w, TEMP[1].yyyy\n"
    "UADD TEMP[6].w, TEMP[6].yyyy, TEMP[6].wwww\n"
    "SHL TEMP[6].w, TEMP[6].wwww, IMM[1].xxxx\n"
    "USHR TEMP[6].w, IMM[1].zzzz, TEMP[6].wwww\n"
    "AND TEMP[6].x, TEMP[6].xxxx, TEMP[6].wwww\n"
    "ENDIF\n"
    /* D = the destination word, read when the op or the mask needs it */
    "MOV TEMP[7].y, IMM[1].wwww\n"
    "USNE TEMP[7].x, TEMP[6].xxxx, IMM[1].zzzz\n"
    "OR TEMP[7].x, TEMP[7].xxxx, CONST[0][1].zzzz\n"
    "UIF TEMP[7].xxxx\n"
    "LOAD TEMP[11].x, BUFFER[0], TEMP[1].xxxx\n"
    "MOV TEMP[7].y, TEMP[11].xxxx\n"
    "ENDIF\n"
    /* R = op(S, D); A = D outside m, R inside */
    "NOT TEMP[8].x, TEMP[5].xxxx\n"
    "NOT TEMP[8].y, TEMP[7].yyyy\n"
    "AND TEMP[9].x, TEMP[5].xxxx, TEMP[7].yyyy\n"
    "AND TEMP[9].x, TEMP[9].xxxx, CONST[0][2].xxxx\n"
    "AND TEMP[9].y, TEMP[5].xxxx, TEMP[8].yyyy\n"
    "AND TEMP[9].y, TEMP[9].yyyy, CONST[0][2].yyyy\n"
    "OR TEMP[9].x, TEMP[9].xxxx, TEMP[9].yyyy\n"
    "AND TEMP[9].y, TEMP[8].xxxx, TEMP[7].yyyy\n"
    "AND TEMP[9].y, TEMP[9].yyyy, CONST[0][2].zzzz\n"
    "OR TEMP[9].x, TEMP[9].xxxx, TEMP[9].yyyy\n"
    "AND TEMP[9].y, TEMP[8].xxxx, TEMP[8].yyyy\n"
    "AND TEMP[9].y, TEMP[9].yyyy, CONST[0][2].wwww\n"
    "OR TEMP[9].x, TEMP[9].xxxx, TEMP[9].yyyy\n"
    "NOT TEMP[9].z, TEMP[6].xxxx\n"
    "AND TEMP[9].z, TEMP[7].yyyy, TEMP[9].zzzz\n"
    "AND TEMP[9].w, TEMP[9].xxxx, TEMP[6].xxxx\n"
    "OR TEMP[9].x, TEMP[9].zzzz, TEMP[9].wwww\n"
    "STORE BUFFER[0].x, TEMP[1].xxxx, TEMP[9].xxxx\n"
    "ENDIF\n"
    "END\n";

/* Slot 50 (CompositeTags, Src_Over_Dest) on ARGB32, one thread per destination pixel, with
   graphics.library's own integer arithmetic (found by comparing with its software results,
   tools/comptest): mul(x, y) = y when x is 255, x when y is 255, else (x * y) >> 8;
   ea = mul(base, A8) with base 255 (SrcAlphaOverride), the mask byte, or the source alpha;
   ea 255: the source's colour; else per channel (s * ea >> 8) + (d' * (255 - ea) >> 8), d' = d
   with IgnoreDestAlpha or a destination alpha of 255, else (d * da) >> 8; the alpha written:
   the destination's with IgnoreDestAlpha, else ea + (da * (255 - ea) >> 8) (255 when ea is).
   A word as the GPU reads it holds the bytes A R G B (memory order) as A | R << 8 | G << 16 | B << 24.
   constants: [0] d0 dp s0 sp, [1] m0 mp w mode (1 override, 2 mask, 4 ignore dest alpha), [2] A8 - - - */
static const char csComp[] =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..2]\n"
    "DCL TEMP[0..9]\n"
    "IMM[0] UINT32 {64, 4, 255, 8}\n"
    "IMM[1] UINT32 {0, 8, 16, 24}\n"
    "IMM[2] UINT32 {1, 2, 4, 4294967292}\n"
    "IMM[3] UINT32 {3, 0, 0, 0}\n"
    /* x = pixel in the row, y = row */
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "MOV TEMP[0].y, SV[1].yyyy\n"
    "USLT TEMP[0].z, TEMP[0].xxxx, CONST[0][1].zzzz\n"
    "UIF TEMP[0].zzzz\n"
    /* daddr, saddr */
    "UMAD TEMP[1].x, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "UMAD TEMP[1].x, TEMP[0].xxxx, IMM[0].yyyy, TEMP[1].xxxx\n"
    "UMAD TEMP[1].y, TEMP[0].yyyy, CONST[0][0].wwww, CONST[0][0].zzzz\n"
    "UMAD TEMP[1].y, TEMP[0].xxxx, IMM[0].yyyy, TEMP[1].yyyy\n"
    "LOAD TEMP[2].x, BUFFER[0], TEMP[1].yyyy\n"
    "LOAD TEMP[3].x, BUFFER[0], TEMP[1].xxxx\n"
    /* channels a r g b of S (TEMP[4]) and D (TEMP[5]) */
    "USHR TEMP[4], TEMP[2].xxxx, IMM[1]\n"
    "AND TEMP[4], TEMP[4], IMM[0].zzzz\n"
    "USHR TEMP[5], TEMP[3].xxxx, IMM[1]\n"
    "AND TEMP[5], TEMP[5], IMM[0].zzzz\n"
    /* base: 255, the mask byte, or the source alpha */
    "MOV TEMP[6].x, TEMP[4].xxxx\n"
    "AND TEMP[6].y, CONST[0][1].wwww, IMM[2].xxxx\n"
    "UIF TEMP[6].yyyy\n"
    "MOV TEMP[6].x, IMM[0].zzzz\n"
    "ENDIF\n"
    "AND TEMP[6].y, CONST[0][1].wwww, IMM[2].yyyy\n"
    "UIF TEMP[6].yyyy\n"
    "UMAD TEMP[6].z, TEMP[0].yyyy, CONST[0][1].yyyy, CONST[0][1].xxxx\n"
    "UADD TEMP[6].z, TEMP[6].zzzz, TEMP[0].xxxx\n"
    "AND TEMP[6].w, TEMP[6].zzzz, IMM[2].wwww\n"
    "LOAD TEMP[7].x, BUFFER[0], TEMP[6].wwww\n"
    "AND TEMP[6].w, TEMP[6].zzzz, IMM[3].xxxx\n"
    "SHL TEMP[6].w, TEMP[6].wwww, IMM[3].xxxx\n"
    "USHR TEMP[7].x, TEMP[7].xxxx, TEMP[6].wwww\n"
    "AND TEMP[6].x, TEMP[7].xxxx, IMM[0].zzzz\n"
    "ENDIF\n"
    /* ea = mul(base, A8) in TEMP[6].x */
    "USEQ TEMP[6].y, TEMP[6].xxxx, IMM[0].zzzz\n"
    "UIF TEMP[6].yyyy\n"
    "MOV TEMP[6].x, CONST[0][2].xxxx\n"
    "ELSE\n"
    "USNE TEMP[6].y, CONST[0][2].xxxx, IMM[0].zzzz\n"
    "UIF TEMP[6].yyyy\n"
    "UMUL TEMP[6].x, TEMP[6].xxxx, CONST[0][2].xxxx\n"
    "USHR TEMP[6].x, TEMP[6].xxxx, IMM[0].wwww\n"
    "ENDIF\n"
    "ENDIF\n"
    "AND TEMP[6].z, CONST[0][1].wwww, IMM[2].zzzz\n" /* ignore dest alpha */
    "USEQ TEMP[6].y, TEMP[6].xxxx, IMM[0].zzzz\n"
    "UIF TEMP[6].yyyy\n"
    /* opaque: the source's colour; alpha da (ignore) or 255 */
    "MOV TEMP[8], TEMP[4]\n"
    "MOV TEMP[8].x, IMM[0].zzzz\n"
    "UIF TEMP[6].zzzz\n"
    "MOV TEMP[8].x, TEMP[5].xxxx\n"
    "ENDIF\n"
    "ELSE\n"
    /* d' = d, or (d * da) >> 8 when the destination alpha counts and is not 255 */
    "MOV TEMP[7], TEMP[5]\n"
    "USNE TEMP[6].w, TEMP[5].xxxx, IMM[0].zzzz\n"
    "UIF TEMP[6].zzzz\n"
    "MOV TEMP[6].w, IMM[1].xxxx\n"
    "ENDIF\n"
    "UIF TEMP[6].wwww\n"
    "UMUL TEMP[7], TEMP[5], TEMP[5].xxxx\n"
    "USHR TEMP[7], TEMP[7], IMM[0].wwww\n"
    "ENDIF\n"
    /* (s * ea >> 8) + (d' * (255 - ea) >> 8) */
    "INEG TEMP[6].y, TEMP[6].xxxx\n"
    "UADD TEMP[6].y, TEMP[6].yyyy, IMM[0].zzzz\n"
    "UMUL TEMP[8], TEMP[4], TEMP[6].xxxx\n"
    "USHR TEMP[8], TEMP[8], IMM[0].wwww\n"
    "UMUL TEMP[9], TEMP[7], TEMP[6].yyyy\n"
    "USHR TEMP[9], TEMP[9], IMM[0].wwww\n"
    "UADD TEMP[8], TEMP[8], TEMP[9]\n"
    /* alpha: da (ignore), else ea + (da * (255 - ea) >> 8) */
    "UIF TEMP[6].zzzz\n"
    "MOV TEMP[8].x, TEMP[5].xxxx\n"
    "ELSE\n"
    "UMUL TEMP[9].x, TEMP[5].xxxx, TEMP[6].yyyy\n"
    "USHR TEMP[9].x, TEMP[9].xxxx, IMM[0].wwww\n"
    "UADD TEMP[8].x, TEMP[6].xxxx, TEMP[9].xxxx\n"
    "ENDIF\n"
    "ENDIF\n"
    /* pack a r g b back into the word */
    "SHL TEMP[8], TEMP[8], IMM[1]\n"
    "OR TEMP[8].x, TEMP[8].xxxx, TEMP[8].yyyy\n"
    "OR TEMP[8].z, TEMP[8].zzzz, TEMP[8].wwww\n"
    "OR TEMP[8].x, TEMP[8].xxxx, TEMP[8].zzzz\n"
    "STORE BUFFER[0].x, TEMP[1].xxxx, TEMP[8].xxxx\n"
    "ENDIF\n"
    "END\n";

/* 1.26: slot 50 on R5G6B5PC (16-bit screens), the kinds cpuComposite16 takes (IgnoreDestAlpha;
   ea = a8, or mul(mask byte, a8) through a mask), with its arithmetic: each 5/6-bit channel
   widened to 8 bits by bit replication, ea 255 takes the source pixel, else per channel
   (s * ea >> 8) + (d * (255 - ea) >> 8), narrowed back by truncation (vgc_Comp16Ref). One thread
   per destination word (two pixels, little-endian halves): a half outside the row keeps the
   destination's pixel, so rows less than a word apart go in two dispatches (even rows, then odd
   rows), as for copies. Buffer stores are whole words: no thread writes another's.
   constants: [0] d0 dp s0 sp, [1] m0 mp w mode (2 mask), [2] A8 rowStep rowStart - */
#define C16_SLOT(BADDR, VD, INSERT)                                                                    \
    BADDR "USGE TEMP[3].y, TEMP[3].xxxx, TEMP[0].zzzz\n"                                               \
          "USLT TEMP[3].z, TEMP[3].xxxx, TEMP[1].zzzz\n"                                               \
          "AND TEMP[3].y, TEMP[3].yyyy, TEMP[3].zzzz\n"                                                \
          "UIF TEMP[3].yyyy\n" /* off = B - drow, q = srow + off: the source pixel's half word */      \
          "INEG TEMP[3].z, TEMP[0].zzzz\n"                                                             \
          "UADD TEMP[3].z, TEMP[3].xxxx, TEMP[3].zzzz\n"                                               \
          "UADD TEMP[3].w, TEMP[0].wwww, TEMP[3].zzzz\n"                                               \
          "AND TEMP[4].y, TEMP[3].wwww, IMM[1].xxxx\n"                                                 \
          "LOAD TEMP[5].x, BUFFER[0], TEMP[4].yyyy\n"                                                  \
          "AND TEMP[4].z, TEMP[3].wwww, IMM[0].zzzz\n"                                                 \
          "SHL TEMP[4].z, TEMP[4].zzzz, IMM[0].wwww\n"                                                 \
          "USHR TEMP[5].x, TEMP[5].xxxx, TEMP[4].zzzz\n"                                               \
          "AND TEMP[5].x, TEMP[5].xxxx, IMM[1].yyyy\n" VD /* ea: a8, or mul(mask, a8) */               \
          "MOV TEMP[6].x, CONST[0][2].xxxx\n"                                                          \
          "AND TEMP[6].y, CONST[0][1].wwww, IMM[0].zzzz\n"                                             \
          "UIF TEMP[6].yyyy\n"                                                                         \
          "USHR TEMP[4].z, TEMP[3].zzzz, IMM[2].zzzz\n"                                                \
          "UADD TEMP[4].z, TEMP[1].xxxx, TEMP[4].zzzz\n"                                               \
          "AND TEMP[4].w, TEMP[4].zzzz, IMM[1].xxxx\n"                                                 \
          "LOAD TEMP[7].x, BUFFER[0], TEMP[4].wwww\n"                                                  \
          "AND TEMP[4].w, TEMP[4].zzzz, IMM[0].wwww\n"                                                 \
          "SHL TEMP[4].w, TEMP[4].wwww, IMM[0].wwww\n"                                                 \
          "USHR TEMP[7].x, TEMP[7].xxxx, TEMP[4].wwww\n"                                               \
          "AND TEMP[7].x, TEMP[7].xxxx, IMM[2].xxxx\n"                                                 \
          "USNE TEMP[7].y, TEMP[7].xxxx, IMM[2].xxxx\n"                                                \
          "UIF TEMP[7].yyyy\n"                                                                         \
          "USEQ TEMP[7].z, CONST[0][2].xxxx, IMM[2].xxxx\n"                                            \
          "UIF TEMP[7].zzzz\n"                                                                         \
          "MOV TEMP[6].x, TEMP[7].xxxx\n"                                                              \
          "ELSE\n"                                                                                     \
          "UMUL TEMP[6].x, TEMP[7].xxxx, CONST[0][2].xxxx\n"                                           \
          "USHR TEMP[6].x, TEMP[6].xxxx, IMM[2].yyyy\n"                                                \
          "ENDIF\n"                                                                                    \
          "ENDIF\n"                                                                                    \
          "ENDIF\n" /* ea 255: the source pixel; else the blend of the widened channels */             \
          "USEQ TEMP[7].y, TEMP[6].xxxx, IMM[2].xxxx\n"                                                \
          "UIF TEMP[7].yyyy\n"                                                                         \
          "MOV TEMP[8].x, TEMP[5].xxxx\n"                                                              \
          "ELSE\n"                                                                                     \
          "USHR TEMP[8].xyz, TEMP[5].xxxx, IMM[3]\n"                                                   \
          "AND TEMP[8].xyz, TEMP[8], IMM[4]\n"                                                         \
          "SHL TEMP[9].xyz, TEMP[8], IMM[5]\n"                                                         \
          "USHR TEMP[8].xyz, TEMP[8], IMM[6]\n"                                                        \
          "OR TEMP[8].xyz, TEMP[9], TEMP[8]\n"                                                         \
          "USHR TEMP[9].xyz, TEMP[5].yyyy, IMM[3]\n"                                                   \
          "AND TEMP[9].xyz, TEMP[9], IMM[4]\n"                                                         \
          "SHL TEMP[4].xyz, TEMP[9], IMM[5]\n"                                                         \
          "USHR TEMP[9].xyz, TEMP[9], IMM[6]\n"                                                        \
          "OR TEMP[9].xyz, TEMP[4], TEMP[9]\n"                                                         \
          "INEG TEMP[6].y, TEMP[6].xxxx\n"                                                             \
          "UADD TEMP[6].y, TEMP[6].yyyy, IMM[2].xxxx\n"                                                \
          "UMUL TEMP[8].xyz, TEMP[8], TEMP[6].xxxx\n"                                                  \
          "USHR TEMP[8].xyz, TEMP[8], IMM[2].yyyy\n"                                                   \
          "UMUL TEMP[9].xyz, TEMP[9], TEMP[6].yyyy\n"                                                  \
          "USHR TEMP[9].xyz, TEMP[9], IMM[2].yyyy\n"                                                   \
          "UADD TEMP[8].xyz, TEMP[8], TEMP[9]\n"                                                       \
          "USHR TEMP[8].xyz, TEMP[8], IMM[5]\n"                                                        \
          "SHL TEMP[8].xyz, TEMP[8], IMM[3]\n"                                                         \
          "OR TEMP[8].x, TEMP[8].xxxx, TEMP[8].yyyy\n"                                                 \
          "OR TEMP[8].x, TEMP[8].xxxx, TEMP[8].zzzz\n"                                                 \
          "ENDIF\n" INSERT "ENDIF\n"

static const char csComp16[] =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..2]\n"
    "DCL TEMP[0..9]\n"
    "IMM[0] UINT32 {64, 4, 2, 3}\n"
    "IMM[1] UINT32 {4294967292, 65535, 4294901760, 16}\n"
    "IMM[2] UINT32 {255, 8, 1, 0}\n"
    "IMM[3] UINT32 {11, 5, 0, 0}\n"
    "IMM[4] UINT32 {31, 63, 31, 0}\n"
    "IMM[5] UINT32 {3, 2, 3, 0}\n"
    "IMM[6] UINT32 {2, 4, 2, 0}\n"
    /* i = word in the row, y = row, drow / srow / mrow = the row's first byte */
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][2].yyyy, CONST[0][2].zzzz\n"
    "UMAD TEMP[0].z, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "UMAD TEMP[0].w, TEMP[0].yyyy, CONST[0][0].wwww, CONST[0][0].zzzz\n"
    "UMAD TEMP[1].x, TEMP[0].yyyy, CONST[0][1].yyyy, CONST[0][1].xxxx\n"
    /* A = (drow & ~3) + 4i, the row ends at dEnd = drow + 2w */
    "AND TEMP[1].y, TEMP[0].zzzz, IMM[1].xxxx\n"
    "UMAD TEMP[1].y, TEMP[0].xxxx, IMM[0].yyyy, TEMP[1].yyyy\n"
    "UMAD TEMP[1].z, CONST[0][1].zzzz, IMM[0].zzzz, TEMP[0].zzzz\n"
    "USLT TEMP[3].x, TEMP[1].yyyy, TEMP[1].zzzz\n"
    "UIF TEMP[3].xxxx\n"
    "LOAD TEMP[4].x, BUFFER[0], TEMP[1].yyyy\n"
    "MOV TEMP[2].x, TEMP[4].xxxx\n"
    "MOV TEMP[2].y, TEMP[4].xxxx\n"
    C16_SLOT("MOV TEMP[3].x, TEMP[1].yyyy\n", "AND TEMP[5].y, TEMP[2].yyyy, IMM[1].yyyy\n",
             "AND TEMP[2].x, TEMP[2].xxxx, IMM[1].zzzz\n"
             "OR TEMP[2].x, TEMP[2].xxxx, TEMP[8].xxxx\n")
    C16_SLOT("UADD TEMP[3].x, TEMP[1].yyyy, IMM[0].zzzz\n", "USHR TEMP[5].y, TEMP[2].yyyy, IMM[1].wwww\n",
             "AND TEMP[2].x, TEMP[2].xxxx, IMM[1].yyyy\n"
             "SHL TEMP[8].x, TEMP[8].xxxx, IMM[1].wwww\n"
             "OR TEMP[2].x, TEMP[2].xxxx, TEMP[8].xxxx\n")
    "STORE BUFFER[0].x, TEMP[1].yyyy, TEMP[2].xxxx\n"
    "ENDIF\n"
    "END\n";

/* 1.30: the video overlay (pip.c). One thread per pixel of a rectangle of the scanout (display
   coordinates): the screen's pixel there (board memory, A | R << 8 | G << 16 | B << 24 as a word)
   is written into the scanout texture as it is, or, where the screen has the key colour (or
   always when no window overlaps the PIP: keyed 0), the video: the source buffer sampled
   bilinearly (YUV422CGX: bytes Y0 U Y1 V per pixel pair) and converted (BT.601, video range).
   constants: [0] boxX boxY boxW -, [1] pipX pipY srcW-1 srcH-1, [2] srcOff srcBpr scrOff scrBpr,
   [3] keyed(~0/0) key memLimit -, [4] scaleX scaleY 0.5 -0.5 (floats) */
#define PIP_SAMPLE(T, D, ADDR, ODD)                                                                \
    "UMIN TEMP[" T "].x, " ADDR ", CONST[0][3].zzzz\n"                                             \
    "LOAD TEMP[" T "].x, BUFFER[0], TEMP[" T "].xxxx\n"                                             \
    "UMUL TEMP[" T "].y, " ODD ", IMM[1].yyyy\n"                                                   \
    "USHR TEMP[" T "].y, TEMP[" T "].xxxx, TEMP[" T "].yyyy\n"                                      \
    "AND TEMP[" T "].y, TEMP[" T "].yyyy, IMM[0].zzzz\n"                                            \
    "USHR TEMP[" T "].z, TEMP[" T "].xxxx, IMM[1].xxxx\n"                                           \
    "AND TEMP[" T "].z, TEMP[" T "].zzzz, IMM[0].zzzz\n"                                            \
    "USHR TEMP[" T "].w, TEMP[" T "].xxxx, IMM[1].zzzz\n"                                           \
    "U2F TEMP[" D "].xyz, TEMP[" T "].yzww\n"
static const char csPip[] =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL BUFFER[0]\n"
    "DCL IMAGE[0], 2D, PIPE_FORMAT_R8G8B8A8_UNORM, WR\n"
    "DCL CONST[0][0..4]\n"
    "DCL TEMP[0..15]\n"
    "IMM[0] UINT32 {64, 4, 255, 4294967040}\n"
    "IMM[1] UINT32 {8, 16, 24, 1}\n"
    "IMM[2] FLT32 {0.0039215689, 1.1643835, 16.0, 128.0}\n"
    "IMM[3] FLT32 {1.5960268, -0.39176229, -0.81296766, 2.0172322}\n"
    "IMM[4] FLT32 {0.0, 1.0, 0.5, 0.058823530}\n"
    "IMM[5] UINT32 {2, 0, 17, 0}\n"
    "IMM[6] FLT32 {2.5, -0.5, 17.5, 32.5}\n"
    /* i = pixel in the row; dx dy = display position */
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "USLT TEMP[0].w, TEMP[0].xxxx, CONST[0][0].zzzz\n"
    "UIF TEMP[0].wwww\n"
    "UADD TEMP[0].y, CONST[0][0].xxxx, TEMP[0].xxxx\n"
    "UADD TEMP[0].z, CONST[0][0].yyyy, SV[1].yyyy\n"
    /* the screen's pixel R G B, and is it the key? Also the key under a grey shadow (the pointer's,
       windows' drop shadows: key * (1 - a) + g * a, so R = B (+-2: the compositor's rounding),
       G = g * a and R - G = 0x11 * (1 - a)): the video under the same shadow, video * (R - G) /
       0x11 + G. A grey pixel stays itself (R - G = 0). Only dark ones (G <= 32; measured shadows: up
       to 21): the overlay also runs while another screen is in front (graphics.library does not
       say), where only the key keeps it out, as on a card's overlay. */
    "UMAD TEMP[1].x, TEMP[0].zzzz, CONST[0][2].wwww, CONST[0][2].zzzz\n"
    "UMAD TEMP[1].x, TEMP[0].yyyy, IMM[0].yyyy, TEMP[1].xxxx\n"
    "UMIN TEMP[1].x, TEMP[1].xxxx, CONST[0][3].zzzz\n"
    "LOAD TEMP[2].x, BUFFER[0], TEMP[1].xxxx\n"
    "USHR TEMP[14].x, TEMP[2].xxxx, IMM[1].xxxx\n"
    "AND TEMP[14].x, TEMP[14].xxxx, IMM[0].zzzz\n"
    "USHR TEMP[14].y, TEMP[2].xxxx, IMM[1].yyyy\n"
    "AND TEMP[14].y, TEMP[14].yyyy, IMM[0].zzzz\n"
    "USHR TEMP[14].z, TEMP[2].xxxx, IMM[1].zzzz\n"
    "U2F TEMP[3].xyz, TEMP[14].xyzz\n"
    "ADD TEMP[1].w, TEMP[3].xxxx, -TEMP[3].zzzz\n"
    "FSGE TEMP[1].y, IMM[6].xxxx, |TEMP[1].wwww|\n"
    "ADD TEMP[1].w, TEMP[3].xxxx, TEMP[3].zzzz\n"
    "MUL TEMP[1].w, TEMP[1].wwww, IMM[4].zzzz\n"
    "ADD TEMP[1].x, TEMP[1].wwww, -TEMP[3].yyyy\n"
    "FSGE TEMP[1].z, TEMP[1].xxxx, IMM[6].yyyy\n"
    "AND TEMP[1].y, TEMP[1].yyyy, TEMP[1].zzzz\n"
    "FSGE TEMP[1].z, IMM[6].zzzz, TEMP[1].xxxx\n"
    "AND TEMP[1].y, TEMP[1].yyyy, TEMP[1].zzzz\n"
    "FSGE TEMP[1].z, IMM[6].wwww, TEMP[3].yyyy\n"
    "AND TEMP[1].z, TEMP[1].yyyy, TEMP[1].zzzz\n"
    "MUL_SAT TEMP[1].x, TEMP[1].xxxx, IMM[4].wwww\n"
    "MUL TEMP[1].y, TEMP[3].yyyy, IMM[2].xxxx\n"
    "NOT TEMP[1].w, CONST[0][3].xxxx\n"
    "OR TEMP[1].z, TEMP[1].zzzz, TEMP[1].wwww\n"
    "UIF TEMP[1].wwww\n"
    "MOV TEMP[1].x, IMM[4].yyyy\n"
    "MOV TEMP[1].y, IMM[4].xxxx\n"
    "ENDIF\n"
    "UIF TEMP[1].zzzz\n"
    /* the source position: (d - pip + 0.5) * scale - 0.5, inside the source */
    "INEG TEMP[3].x, CONST[0][1].xxxx\n"
    "INEG TEMP[3].y, CONST[0][1].yyyy\n"
    "UADD TEMP[3].x, TEMP[0].yyyy, TEMP[3].xxxx\n"
    "UADD TEMP[3].y, TEMP[0].zzzz, TEMP[3].yyyy\n"
    "U2F TEMP[3].xy, TEMP[3].xyyy\n"
    "ADD TEMP[3].xy, TEMP[3].xyyy, CONST[0][4].zzzz\n"
    "MUL TEMP[3].xy, TEMP[3].xyyy, CONST[0][4].xyyy\n"
    "ADD TEMP[3].xy, TEMP[3].xyyy, CONST[0][4].wwww\n"
    "MAX TEMP[3].xy, TEMP[3].xyyy, IMM[4].xxxx\n"
    "U2F TEMP[4].xy, CONST[0][1].zwww\n"
    "MIN TEMP[3].xy, TEMP[3].xyyy, TEMP[4].xyyy\n"
    "FLR TEMP[4].xy, TEMP[3].xyyy\n"
    "ADD TEMP[4].zw, TEMP[3].xxxy, -TEMP[4].xxxy\n"
    /* x0 y0, x1 y1 (clamped), rows r0 r1, columns c0 c1 (word offsets), odd o0 o1 */
    "F2U TEMP[5].xy, TEMP[4].xyyy\n"
    "UADD TEMP[5].zw, TEMP[5].xxxy, IMM[1].wwww\n"
    "UMIN TEMP[5].zw, TEMP[5].zzzw, CONST[0][1].zzzw\n"
    "UMAD TEMP[6].x, TEMP[5].yyyy, CONST[0][2].yyyy, CONST[0][2].xxxx\n"
    "UMAD TEMP[6].y, TEMP[5].wwww, CONST[0][2].yyyy, CONST[0][2].xxxx\n"
    "USHR TEMP[6].z, TEMP[5].xxxx, IMM[1].wwww\n"
    "SHL TEMP[6].z, TEMP[6].zzzz, IMM[5].xxxx\n"
    "USHR TEMP[6].w, TEMP[5].zzzz, IMM[1].wwww\n"
    "SHL TEMP[6].w, TEMP[6].wwww, IMM[5].xxxx\n"
    "AND TEMP[7].x, TEMP[5].xxxx, IMM[1].wwww\n"
    "AND TEMP[7].y, TEMP[5].zzzz, IMM[1].wwww\n"
    "UADD TEMP[7].z, TEMP[6].xxxx, TEMP[6].zzzz\n"
    "UADD TEMP[7].w, TEMP[6].xxxx, TEMP[6].wwww\n"
    PIP_SAMPLE("8", "9", "TEMP[7].zzzz", "TEMP[7].xxxx")
    PIP_SAMPLE("8", "10", "TEMP[7].wwww", "TEMP[7].yyyy")
    "UADD TEMP[7].z, TEMP[6].yyyy, TEMP[6].zzzz\n"
    "UADD TEMP[7].w, TEMP[6].yyyy, TEMP[6].wwww\n"
    PIP_SAMPLE("8", "11", "TEMP[7].zzzz", "TEMP[7].xxxx")
    PIP_SAMPLE("8", "12", "TEMP[7].wwww", "TEMP[7].yyyy")
    "LRP TEMP[9].xyz, TEMP[4].zzzz, TEMP[10].xyzz, TEMP[9].xyzz\n"
    "LRP TEMP[11].xyz, TEMP[4].zzzz, TEMP[12].xyzz, TEMP[11].xyzz\n"
    "LRP TEMP[12].xyz, TEMP[4].wwww, TEMP[11].xyzz, TEMP[9].xyzz\n"
    /* Y U V -> R G B */
    "ADD TEMP[12].x, TEMP[12].xxxx, -IMM[2].zzzz\n"
    "MUL TEMP[12].x, TEMP[12].xxxx, IMM[2].yyyy\n"
    "ADD TEMP[12].yz, TEMP[12].yyzz, -IMM[2].wwww\n"
    "MAD TEMP[13].x, TEMP[12].zzzz, IMM[3].xxxx, TEMP[12].xxxx\n"
    "MAD TEMP[13].y, TEMP[12].yyyy, IMM[3].yyyy, TEMP[12].xxxx\n"
    "MAD TEMP[13].y, TEMP[12].zzzz, IMM[3].zzzz, TEMP[13].yyyy\n"
    "MAD TEMP[13].z, TEMP[12].yyyy, IMM[3].wwww, TEMP[12].xxxx\n"
    "MUL_SAT TEMP[13].xyz, TEMP[13].xyzz, IMM[2].xxxx\n"
    "MAD_SAT TEMP[13].xyz, TEMP[13].xyzz, TEMP[1].xxxx, TEMP[1].yyyy\n"
    "MOV TEMP[13].w, IMM[4].yyyy\n"
    "ELSE\n"
    /* the screen's own pixel */
    "U2F TEMP[13].xyz, TEMP[14].xyzz\n"
    "MUL TEMP[13].xyz, TEMP[13].xyzz, IMM[2].xxxx\n"
    "MOV TEMP[13].w, IMM[4].yyyy\n"
    "ENDIF\n"
    "MOV TEMP[15].xy, TEMP[0].yzzz\n"
    "STORE IMAGE[0], TEMP[15].xyyy, TEMP[13], 2D, PIPE_FORMAT_R8G8B8A8_UNORM\n"
    "ENDIF\n"
    "END\n";

/* the same in C, for the self-test: s and d as the CPU reads them (A << 24 | R << 16 | G << 8 | B) */
static uint32 compMul(uint32 x, uint32 y) { return x == 255 ? y : y == 255 ? x : (x * y) >> 8; }
static uint32 compRef(uint32 s, uint32 d, uint32 m, uint32 a8, uint32 mode) {
    uint32 sa = s >> 24, da = d >> 24;
    uint32 base = (mode & 1) ? 255 : (mode & 2) ? m : sa;
    uint32 ea = compMul(base, a8), r = 0;
    if (ea == 255) {
        return ((mode & 4) ? da : 255) << 24 | (s & 0xFFFFFF);
    }
    for (int k = 0; k < 24; k += 8) {
        uint32 sc = (s >> k) & 255, dc = (d >> k) & 255;
        uint32 dp = ((mode & 4) || da == 255) ? dc : (dc * da) >> 8;
        r |= (((sc * ea) >> 8) + ((dp * (255 - ea)) >> 8)) << k;
    }
    uint32 oa = (mode & 4) ? da : ea + ((da * (255 - ea)) >> 8);
    return oa << 24 | r;
}

/* the command stream: little-endian words (the library copies them as they are) */
struct Stream {
    uint32 *w;
    uint32 n, max;
};
static void put(struct Stream *s, uint32 v) {
    if (s->n < s->max) {
        s->w[s->n] = __builtin_bswap32(v);
    }
    s->n++;
}

#define COMP_SHADER 0x7002
#define COMP16_SHADER 0x7003
#define PIP_SHADER 0x7004 /* 1.30 */
static void putShaderText(struct Stream *s, uint32 handle, const char *text, uint32 len, uint32 tokens) {
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SHADER, 5 + (len + 3) / 4));
    put(s, handle);
    put(s, SHADER_COMPUTE);
    put(s, len);
    put(s, tokens); /* token budget */
    put(s, 0);    /* compute: shared memory */
    for (uint32 i = 0; i < len; i += 4) {
        uint32 v = 0;
        for (uint32 b = 0; b < 4 && i + b < len; b++) {
            v |= (uint32)(uint8)text[i + b] << (8 * b);
        }
        put(s, v);
    }
}

static void bindShader(struct Stream *s, uint32 handle) {
    put(s, VCMD(CCMD_BIND_SHADER, 0, 2));
    put(s, handle);
    put(s, SHADER_COMPUTE);
}

static void putShader(struct Stream *s) {
    putShaderText(s, COPY_SHADER, csCopy, sizeof(csCopy), 1024); /* with the NUL */
    putShaderText(s, COMP_SHADER, csComp, sizeof(csComp), 1024);
    putShaderText(s, COMP16_SHADER, csComp16, sizeof(csComp16), 8192); /* 1.26: twice the pixel code */
}

/* one rectangle, offsets in board memory; a barrier after each dispatch */
static void putCopy(struct VGC *v, struct Stream *s, uint32 d0, uint32 dp, uint32 s0, uint32 sp, uint32 wb, uint32 h,
                    uint32 op, uint32 fill, uint32 pattern) {
    uint32 k8 = op & 8 ? ~0u : 0, k4 = op & 4 ? ~0u : 0, k2 = op & 2 ? ~0u : 0, k1 = op & 1 ? ~0u : 0;
    uint32 split = h > 1 && dp - wb < 4; /* rows share edge words: even rows, then odd rows */
    uint32 words = (3 + wb + 3) / 4;
    bindShader(s, COPY_SHADER);
    for (uint32 pass = 0; pass <= split; pass++) {
        uint32 rows = split ? (h + 1 - pass) / 2 : h;
        if (rows == 0) {
            continue;
        }
        put(s, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 16));
        put(s, SHADER_COMPUTE);
        put(s, 0);
        put(s, d0);
        put(s, dp);
        put(s, s0);
        put(s, sp);
        put(s, wb);
        put(s, v->memSize - 8);
        put(s, (k8 != k4 || k2 != k1) ? 1 : 0);
        put(s, fill);
        put(s, k8);
        put(s, k4);
        put(s, k2);
        put(s, k1);
        put(s, split ? 2 : 1);
        put(s, pass);
        put(s, pattern);
        put(s, 0);
        put(s, VCMD(CCMD_LAUNCH_GRID, 0, 8));
        put(s, 64);
        put(s, 1);
        put(s, 1);
        put(s, (words + 63) / 64);
        put(s, rows);
        put(s, 1);
        put(s, 0);
        put(s, 0);
        put(s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
        put(s, BARRIER_SHADER_BUFFER);
    }
}

/* one composite rectangle: w x h pixels; offsets in board memory */
static void putComp(struct Stream *s, uint32 d0, uint32 dp, uint32 s0, uint32 sp, uint32 m0, uint32 mp, uint32 w, uint32 h,
                    uint32 mode, uint32 a8) {
    bindShader(s, COMP_SHADER);
    put(s, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 12));
    put(s, SHADER_COMPUTE);
    put(s, 0);
    put(s, d0);
    put(s, dp);
    put(s, s0);
    put(s, sp);
    put(s, m0);
    put(s, mp);
    put(s, w);
    put(s, mode);
    put(s, a8);
    put(s, 0);
    put(s, 0);
    put(s, 0);
    put(s, VCMD(CCMD_LAUNCH_GRID, 0, 8));
    put(s, 64);
    put(s, 1);
    put(s, 1);
    put(s, (w + 63) / 64);
    put(s, h);
    put(s, 1);
    put(s, 0);
    put(s, 0);
    put(s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
    put(s, BARRIER_SHADER_BUFFER);
}

/* 1.26: one 16-bit composite rectangle: w x h pixels, offsets in board memory (even) */
static void putComp16(struct Stream *s, uint32 d0, uint32 dp, uint32 s0, uint32 sp, uint32 m0, uint32 mp, uint32 w,
                      uint32 h, uint32 mode, uint32 a8) {
    uint32 split = h > 1 && dp - 2 * w < 4; /* rows share edge words: even rows, then odd rows */
    uint32 words = (2 + 2 * w + 3) / 4;
    bindShader(s, COMP16_SHADER);
    for (uint32 pass = 0; pass <= split; pass++) {
        uint32 rows = split ? (h + 1 - pass) / 2 : h;
        if (rows == 0) {
            continue;
        }
        put(s, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 12));
        put(s, SHADER_COMPUTE);
        put(s, 0);
        put(s, d0);
        put(s, dp);
        put(s, s0);
        put(s, sp);
        put(s, m0);
        put(s, mp);
        put(s, w);
        put(s, mode);
        put(s, a8);
        put(s, split ? 2 : 1);
        put(s, pass);
        put(s, 0);
        put(s, VCMD(CCMD_LAUNCH_GRID, 0, 8));
        put(s, 64);
        put(s, 1);
        put(s, 1);
        put(s, (words + 63) / 64);
        put(s, rows);
        put(s, 1);
        put(s, 0);
        put(s, 0);
        put(s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
        put(s, BARRIER_SHADER_BUFFER);
    }
}

static int submit(struct VGC *v, struct Stream *s) {
    uint64 fence = 0;
#ifdef VGC_MAPPEDBARRIER
    /* not needed: the buffer is coherent and the fence the board waits for means done
       (the delayed-GPU gfxtest passes without it); it cost nothing measurable either */
    put(s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
    put(s, BARRIER_MAPPED_BUFFER);
#endif
    if (s->n > s->max || v->IVGPU->Submit(v->session, v->ctx, s->w, s->n, &v->memBlob, 1, &fence) != VGPU_OK) {
        return 0;
    }
    /* 1.17: under Forbid, not gpuLock, for the readers (gpuState): see vgc_GpuWaitBoard */
    v->IExec->Forbid();
    v->gpuFence = fence;
    v->gpuSubmitted++;
    v->IExec->Permit();
    return 1;
}

/* 1.17: the last fence submitted and the submit count, read together (the fence is two words) */
static void gpuState(struct VGC *v, uint64 *fence, uint32 *serial) {
    v->IExec->Forbid();
    *fence = v->gpuFence;
    *serial = v->gpuSubmitted;
    v->IExec->Permit();
}

/* 1.17: up to serial has been waited for */
static void gpuWaitedUpTo(struct VGC *v, uint32 serial) {
    v->IExec->Forbid();
    if ((int32)(serial - v->gpuWaited) > 0) {
        v->gpuWaited = serial;
    }
    v->IExec->Permit();
}

/* Waits for every GPU operation queued so far: the library's asynchronous GL presents into
   windows' bitmaps (library 1.12: VGPUDisplayShare presentFence), then the board's own copies.
   Cheap when nothing is outstanding. */
static void presentWait(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    if (v->sharePresents && v->share->presentSerial != v->presentSerialSeen) {
        IExec->Forbid();
        uint64 pf = v->share->presentFence;
        uint32 serial = v->share->presentSerial;
        IExec->Permit();
        if (v->IVGPU->WaitFence(v->session, pf, 2000) != VGPU_OK) {
            static int told;
            if (told++ < 4) {
                IExec->DebugPrintF("[vividus.chip] GL present fence %ld not done after 2 s\n", (int32)pf);
            }
        }
        v->presentSerialSeen = serial;
    }
}

void vgc_GpuWait(struct VGC *v) {
    if (v == NULL) {
        return;
    }
    presentWait(v);
    vgc_GpuWaitBoard(v);
}

/* 1.14: only the board's own GPU copies, not the GL presents into windows' off-screen bitmaps:
   for a reader of the screen bitmap (the flush task's update), which no GL present writes. The
   update waited for each GL present (host GPU time, ms), and the tick (the vblank) waited
   with it.
   1.17: without gpuLock. The copies hold it while vividus.library queues them (Submit takes the
   library's mutex), and the library could hold its mutex while it freed a bitmap, which waits
   here (FreeCardMem): both waited for the other for ever. */
void vgc_GpuWaitBoard(struct VGC *v) {
    if (v == NULL) {
        return;
    }
    struct ExecIFace *IExec = v->IExec;
    if (!v->gpuOn || v->gpuSubmitted == v->gpuWaited) {
        return;
    }
    uint64 fence;
    uint32 serial;
    gpuState(v, &fence, &serial);
#ifdef VGC_TIMING
    uint64 t0 = vgc_UsNow();
#endif
    int32 wrc = v->IVGPU->WaitFence(v->session, fence, 2000);
#ifdef VGC_TIMING
    {
        struct Task *me = IExec->FindTask(NULL);
        int k = me == v->flushTask ? 0 : me == v->composeTask ? 1 : (v->share && me == v->share->presenting) ? 2 : 3;
        g_gpuWaitUs[k] += vgc_UsNow() - t0;
        g_gpuWaitN[k]++;
    }
#endif
    if (wrc != VGPU_OK) {
        static int told;
        if (told++ < 4) {
            IExec->DebugPrintF("[vividus.chip] GPU 2D: fence %ld not done after 2 s\n", (int32)fence);
        }
    }
    gpuWaitedUpTo(v, serial);
}

/* Queued GPU work not finished yet? (marks it waited for when it is done) */
static int gpuBusy(struct VGC *v) {
    if (v->gpuSubmitted == v->gpuWaited) {
        return 0;
    }
    uint64 fence;
    uint32 serial;
    gpuState(v, &fence, &serial); /* 1.17: without gpuLock (vgc_GpuWaitBoard) */
    if (v->IVGPU->WaitFence(v->session, fence, 0) != VGPU_OK) {
        return 1;
    }
    gpuWaitedUpTo(v, serial);
    return 0;
}

/* Should an operation of this many bytes go to the GPU? Large ones do, except while GL frames
   are being presented: the host GPU is shared, and a copy over board memory (host RAM, over
   PCIe: ~1 ms of GPU time for a 2.4 MB window) stands in the GL program's queue, where the
   emulated CPU's copy ran beside it (Seascape 32-bit lost 15-20%). Small ones go to the GPU
   only while GPU work is still queued: then they keep their order behind it instead of
   waiting for it (ScrollRaster: the exposed strip's fill after the scroll's copy). Tried again
   with the asynchronous GL present (library 1.12, no readbacks left): still 6% slower. */
static BOOL wanted(struct VGC *v, uint32 bytes) {
    if (v == NULL || !v->gpuOn) {
        return FALSE;
    }
    if (v->h2dOn) {
        /* host 2D (Celeritas) does copies and fills; only while GPU work is queued (a composite
           during GL presents) they follow it there instead of waiting for it */
        return gpuBusy(v);
    }
    if (bytes >= v->gpuMin && (v->presentSeen == 0 || vgc_UsNow() - v->presentSeen > 250000)) {
        return TRUE;
    }
    return gpuBusy(v);
}

/* A copy of wb bytes x h rows with op (4-bit, over S and D) on the GPU; FALSE: do it on the CPU.
   Both rectangles must lie in board memory. */
BOOL vgc_GpuCopy(struct VGC *v, const uint8 *src, uint32 sp, uint8 *dst, uint32 dp, uint32 wb, uint32 h, uint32 op) {
    if (v == NULL || !v->gpuOn || wb < 4 || h == 0 || !wanted(v, wb * h)) {
        return FALSE;
    }
    const uint8 *lo = v->mem, *hi = v->mem + v->allocSize;
    const uint8 *sEnd = src + (h - 1) * sp + wb, *dEnd = dst + (h - 1) * dp + wb;
    if (src < lo || sEnd > hi || dst < lo || dEnd > hi) {
        return FALSE;
    }
    uint32 s0 = (uint32)(src - v->mem), d0 = (uint32)(dst - v->mem);
    int overlap = src < dEnd && dst < sEnd;
#ifndef VGC_GPUSCROLL
    /* 1.24: overlapping copies (ScrollRaster, a window moved a little) stay on the CPU. Through
       the scratch area they are two GPU copies, and the emulated CPU on shared memory was as
       fast or faster at every size measured (gfx2d ScrollRaster, 32-bit, ops a second, GPU ->
       CPU: QEMU 11.0.1 640x400 1364-1394 -> 1833-2174, 1000x800 470-473 -> 484-503, 1600x1000
       268-277 -> 281-284; QEMU 10.2.1 640x400 1412-1443 -> 2188-2199). Plain copies and fills
       stay on the GPU (Blit 640x400 5-10% faster there). -DVGC_GPUSCROLL: the old way. */
    if (overlap) {
        return FALSE;
    }
#endif
    uint32 tp = (wb + 3) & ~3U; /* scratch pitch */
    if (overlap && tp * h > v->scratchSize) {
        return FALSE;
    }
    struct ExecIFace *IExec = v->IExec;
    presentWait(v); /* 1.17: a GL frame presented into either bitmap (another context) first, as for composites */
    IExec->MutexObtain(v->gpuLock);
    struct Stream s = {v->gpuCmd, 0, GPU_CMD_WORDS};
#ifdef VGC_GPUDELAY
    /* debug: keep the GPU busy first (scratch onto itself, VGC_GPUDELAY times 8 MB), so that
       a CPU access that does not wait reads stale pixels */
    for (int i = 0; i < VGC_GPUDELAY; i++) {
        putCopy(v, &s, v->scratchOff + v->scratchSize / 2, 4096, v->scratchOff, 4096, 4096, v->scratchSize / 8192, 0xC,
                0, 0);
    }
#endif
    if (overlap) {
        putCopy(v, &s, v->scratchOff, tp, s0, sp, wb, h, 0xC, 0, 0);
        putCopy(v, &s, d0, dp, v->scratchOff, tp, wb, h, op, 0, 0);
    } else {
        putCopy(v, &s, d0, dp, s0, sp, wb, h, op, 0, 0);
    }
    BOOL ok = submit(v, &s);
    IExec->MutexRelease(v->gpuLock);
    if (ok) {
        v->gpuCopies++;
    }
    return ok;
}

/* A fill of wb bytes x h rows with a pixel value (bpp 1, 2, 4; the bytes the CPU would write)
   and op over (pattern, D): 0xC fills, 0x5 inverts. FALSE: do it on the CPU. */
BOOL vgc_GpuFill(struct VGC *v, uint8 *dst, uint32 dp, uint32 wb, uint32 h, uint32 bpp, uint32 color, uint32 op) {
    if (v == NULL || !v->gpuOn || wb < 4 || h == 0 || !(bpp == 1 || bpp == 2 || bpp == 4) || !wanted(v, wb * h)) {
        return FALSE;
    }
    const uint8 *lo = v->mem, *hi = v->mem + v->allocSize, *dEnd = dst + (h - 1) * dp + wb;
    if (dst < lo || dEnd > hi || ((uint32)(dst - v->mem) & (bpp - 1)) || (dp & (bpp - 1))) {
        return FALSE;
    }
    /* the pattern as the GPU reads a word: memory bytes, the first in the low byte */
    uint32 b0, b1, pattern;
    if (bpp == 4) {
        pattern = __builtin_bswap32(color);
    } else if (bpp == 2) {
        b0 = (color >> 8) & 0xFF, b1 = color & 0xFF;
        pattern = b0 | b1 << 8 | b0 << 16 | b1 << 24;
    } else {
        pattern = (color & 0xFF) * 0x01010101u;
    }
    uint32 d0 = (uint32)(dst - v->mem);
    struct ExecIFace *IExec = v->IExec;
    presentWait(v); /* 1.17: a GL frame presented into the bitmap first (its writes would come after) */
    IExec->MutexObtain(v->gpuLock);
    struct Stream s = {v->gpuCmd, 0, GPU_CMD_WORDS};
    putCopy(v, &s, d0, dp, d0, dp, wb, h, op, 1, pattern);
    BOOL ok = submit(v, &s);
    IExec->MutexRelease(v->gpuLock);
    if (ok) {
        v->gpuFills++;
    }
    return ok;
}

#ifndef VGC_COMPMIN
#define VGC_COMPMIN (16 * 1024) /* bytes per composite from which the GPU does it: it costs about
                                   100-190 us per call, graphics.library 0.035-0.053 us per pixel */
#endif
#ifndef VGC_COMPGLMIN
#define VGC_COMPGLMIN (256 * 1024) /* the same while GL frames are presented (1.13) */
#endif

/* Slot 50 on the GPU (composite.c): w x h ARGB32 pixels from src over dst (through an 8-bit mask
   when mode has 2), mode and a8 as the kernel takes them. FALSE: graphics.library does it. */
BOOL vgc_GpuComposite(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp,
                      uint32 w, uint32 h, uint32 mode, uint32 a8) {
    if (v == NULL || !v->gpuOn || !v->compOn || w == 0 || h == 0) {
        return FALSE;
    }
    uint32 bytes = w * h * 4;
    /* 1.13: unlike copies, large composites go to the GPU while GL frames are presented too: a
       translucent inactive GL window is blended for every frame (4 MB at 1290x775), and the
       CPU took ~20 ms for it and the copy behind it (Seascape inactive, blob: 50 fps on the
       CPU, 94-115 on the GPU; active windows are presented straight into the screen) */
    int presenting = v->presentSeen != 0 && vgc_UsNow() - v->presentSeen <= 250000;
    if (bytes < (presenting ? VGC_COMPGLMIN : v->compMin) && !gpuBusy(v)) {
        return FALSE;
    }
    if (v->h2dOn && (!presenting || bytes < VGC_COMPGLMIN)) {
        return FALSE; /* host 2D (Celeritas), except large ones while GL frames come (host2d.c) */
    }
    const uint8 *lo = v->mem, *hi = v->mem + v->allocSize;
    const uint8 *sEnd = src + (h - 1) * sp + w * 4, *dEnd = dst + (h - 1) * dp + w * 4;
    if (src < lo || sEnd > hi || dst < lo || dEnd > hi || ((uint32)(src - lo) & 3) || ((uint32)(dst - lo) & 3) || (sp & 3) ||
        (dp & 3) || (src < dEnd && dst < sEnd)) {
        return FALSE;
    }
    uint32 m0 = 0;
    if (mode & 2) {
        const uint8 *mEnd = msk + (h - 1) * mp + w;
        if (msk < lo || mEnd > hi) {
            return FALSE;
        }
        m0 = (uint32)(msk - lo);
    }
    struct ExecIFace *IExec = v->IExec;
    presentWait(v); /* a GL frame presented into the source (another context) first */
    IExec->MutexObtain(v->gpuLock);
    struct Stream s = {v->gpuCmd, 0, GPU_CMD_WORDS};
#ifdef VGC_GPUDELAY
    for (int i = 0; i < VGC_GPUDELAY; i++) {
        putCopy(v, &s, v->scratchOff + v->scratchSize / 2, 4096, v->scratchOff, 4096, 4096, v->scratchSize / 8192, 0xC,
                0, 0);
    }
#endif
    putComp(&s, (uint32)(dst - lo), dp, (uint32)(src - lo), sp, m0, mp, w, h, mode, a8);
    BOOL ok = submit(v, &s);
    IExec->MutexRelease(v->gpuLock);
    if (ok) {
        v->gpuComps++;
    }
    return ok;
}

/* 1.26: slot 50 on R5G6B5PC (composite.c, the kinds cpuComposite16 takes: mode has 4), with
   the 32-bit thresholds in pixels. On the CPU this blend cost ~17 ns a pixel under emulation (a
   320x240 inactive window 1.3 ms per frame; Seascape inactive at 16 bits ~52 fps against ~173 at
   32, where the GPU did it). FALSE: the CPU does it. */
BOOL vgc_GpuComposite16(struct VGC *v, uint8 *dst, uint32 dp, const uint8 *src, uint32 sp, const uint8 *msk, uint32 mp,
                        uint32 w, uint32 h, uint32 mode, uint32 a8) {
    if (v == NULL || !v->gpuOn || !v->comp16On || !(mode & 4) || w == 0 || h == 0) {
        return FALSE;
    }
    uint32 px4 = w * h * 4; /* as many bytes as at 32 bits: the thresholds count pixels */
    int presenting = v->presentSeen != 0 && vgc_UsNow() - v->presentSeen <= 250000;
    if (px4 < (presenting ? VGC_COMPGLMIN : v->compMin) && !gpuBusy(v)) {
        return FALSE;
    }
    const uint8 *lo = v->mem, *hi = v->mem + v->allocSize;
    const uint8 *sEnd = src + (h - 1) * sp + w * 2, *dEnd = dst + (h - 1) * dp + w * 2;
    if (src < lo || sEnd > hi || dst < lo || dEnd > hi || ((uint32)(src - lo) & 1) || ((uint32)(dst - lo) & 1) ||
        (sp & 1) || (dp & 1) || dp < 2 * w || (src < dEnd && dst < sEnd)) {
        return FALSE;
    }
    uint32 m0 = 0;
    if (mode & 2) {
        const uint8 *mEnd = msk + (h - 1) * mp + w;
        if (msk < lo || mEnd > hi) {
            return FALSE;
        }
        m0 = (uint32)(msk - lo);
    }
    struct ExecIFace *IExec = v->IExec;
    presentWait(v); /* a GL frame presented into the source (another context) first */
    IExec->MutexObtain(v->gpuLock);
    struct Stream s = {v->gpuCmd, 0, GPU_CMD_WORDS};
    putComp16(&s, (uint32)(dst - lo), dp, (uint32)(src - lo), sp, m0, mp, w, h, mode, a8);
    BOOL ok = submit(v, &s);
    IExec->MutexRelease(v->gpuLock);
    if (ok) {
        v->gpuComps++;
    }
    return ok;
}

/* 1.26: the 16-bit kernel against vgc_Comp16Ref in the scratch area: five rectangles with
   every source/destination half-word alignment, odd widths, a mask, constant alphas, a copy,
   and rows sharing edge words; every byte of each destination area is checked (the halves
   outside a row must stay). Pixels are stored as the CPU reads them (little-endian 565). */
static uint16 c16Src(uint32 i) { return (uint16)(i * 2654435761u >> 7); }
static uint16 c16Dst(uint32 k, uint32 i) { return (uint16)((i + k * 977u) * 40503u >> 3); }
static uint8 c16Msk(uint32 i) { return (uint8)(i * 13 + 5 + (i % 7 == 0 ? 250 : 0)); }

static int comp16SelfTest(struct VGC *v, struct Stream *s, uint32 *bad) {
    static const struct {
        uint32 soff, doff, w, h, dp, mode, a8;
    } c[5] = {
        {0, 2, 64, 1, 256, 4, 127}, /* constant alpha, destination at a half word */
        {2, 0, 63, 1, 256, 6, 255}, /* the mask alone, source at a half word, odd width */
        {2, 2, 63, 2, 256, 6, 102}, /* mask times alpha, both at half words, two rows */
        {0, 2, 61, 1, 256, 5, 255}, /* opaque copy */
        {0, 0, 31, 3, 62, 6, 204},  /* rows sharing their edge words: two dispatches */
    };
    uint8 *t = v->mem + v->scratchOff + 16384;
    const uint32 srcOff = 0, mskOff = 1024, dstOff = 2048, dstSize = 1024; /* per case */
    uint16 *src = (uint16 *)(t + srcOff);
    for (uint32 i = 0; i < 300; i++) {
        src[i] = c16Src(i);
        t[mskOff + i] = c16Msk(i);
    }
    for (uint32 k = 0; k < 5; k++) {
        uint16 *d = (uint16 *)(t + dstOff + k * dstSize);
        for (uint32 i = 0; i < dstSize / 2; i++) {
            d[i] = c16Dst(k, i);
        }
        uint32 base = v->scratchOff + 16384;
        putComp16(s, base + dstOff + k * dstSize + c[k].doff, c[k].dp, base + srcOff + c[k].soff, 128,
                  base + mskOff, 64, c[k].w, c[k].h, c[k].mode, c[k].a8);
    }
    if (!submit(v, s) || v->IVGPU->WaitFence(v->session, v->gpuFence, 2000) != VGPU_OK) {
        return 0;
    }
    v->gpuWaited = v->gpuSubmitted;
    *bad = 0;
    for (uint32 k = 0; k < 5; k++) {
        const uint16 *d = (const uint16 *)(t + dstOff + k * dstSize);
        for (uint32 i = 0; i < dstSize / 2; i++) {
            uint16 want = c16Dst(k, i);
            uint32 b = 2 * i; /* byte in the area */
            if (b >= c[k].doff) {
                uint32 rel = b - c[k].doff, y = rel / c[k].dp, x = (rel % c[k].dp) / 2;
                if (y < c[k].h && x < c[k].w) {
                    uint32 si = (c[k].soff + y * 128) / 2 + x, mi = y * 64 + x;
                    uint32 ea = (c[k].mode & 2) ? (t[mskOff + mi] == 255 ? c[k].a8
                                                   : c[k].a8 == 255 ? t[mskOff + mi]
                                                                    : (t[mskOff + mi] * c[k].a8) >> 8)
                                                : c[k].a8;
                    want = vgc_Comp16Ref(src[si], want, ea);
                }
            }
            if (d[i] != want) {
                (*bad)++;
            }
        }
    }
    return 1;
}

/* the composite kernel against compRef in the scratch area: 64 pixels, four modes */
static int compSelfTest(struct VGC *v, struct Stream *s, uint32 *bad) {
    uint8 *t = v->mem + v->scratchOff + 8192;
    uint32 *sp = (uint32 *)t, *dp = (uint32 *)(t + 1024), *mk = (uint32 *)(t + 2048);
    static const uint32 modes[4] = {5, 4, 6, 2}; /* override+ignore, ignore, mask+ignore, mask */
    static const uint32 a8s[4] = {127, 255, 102, 204};
    for (uint32 i = 0; i < 64; i++) {
        sp[i] = (i * 4u) << 24 | (i * 37u & 255) << 16 | (255 - i * 3) << 8 | (i * 91u & 255);
        ((uint8 *)mk)[i] = (uint8)(i * 13 + 5);
        for (int k = 0; k < 4; k++) {
            dp[k * 64 + i] = (i * 7u & 255) << 24 | (i * 11u & 255) << 16 | (i * 5u & 255) << 8 | (200 - i);
        }
    }
    dp[3 * 64 + 9] |= 0xFF000000; /* a destination alpha of 255 */
    for (int k = 0; k < 4; k++) {
        putComp(s, v->scratchOff + 8192 + 1024 + k * 256, 256, v->scratchOff + 8192, 256, v->scratchOff + 8192 + 2048, 64, 64,
                1, modes[k], a8s[k]);
    }
    if (!submit(v, s) || v->IVGPU->WaitFence(v->session, v->gpuFence, 2000) != VGPU_OK) {
        return 0;
    }
    v->gpuWaited = v->gpuSubmitted;
    *bad = 0;
    for (int k = 0; k < 4; k++) {
        for (uint32 i = 0; i < 64; i++) {
            uint32 d = (i * 7u & 255) << 24 | (i * 11u & 255) << 16 | (i * 5u & 255) << 8 | (200 - i);
            if (k == 3 && i == 9) {
                d |= 0xFF000000;
            }
            if (dp[k * 64 + i] != compRef(sp[i], d, ((uint8 *)mk)[i], a8s[k], modes[k])) {
                (*bad)++;
            }
        }
    }
    return 1;
}

/* 1.30: the video overlay's kernel over one rectangle of the scanout (display coordinates,
   inclusive, inside the PIP rectangle and the scanout). Not waited for: the update's flush follows
   it in the device's queue. Its own fence (vgc_PipWait), so the board's readers of board memory
   do not wait for it. */
BOOL vgc_GpuPip(struct VGC *v, const struct VgcPipDraw *d, int32 x0, int32 y0, int32 x1, int32 y1) {
    if (!v->pipShader || v->scanRes == 0) {
        return FALSE;
    }
    union {
        float f;
        uint32 u;
    } sx, sy, half, mhalf;
    sx.f = (float)d->srcW / (float)(d->x1 - d->x0 + 1);
    sy.f = (float)d->srcH / (float)(d->y1 - d->y0 + 1);
    half.f = 0.5f;
    mhalf.f = -0.5f;
    struct ExecIFace *IExec = v->IExec;
    IExec->MutexObtain(v->gpuLock);
    struct Stream s = {v->gpuCmd, 0, GPU_CMD_WORDS};
    bindShader(&s, PIP_SHADER);
    put(&s, VCMD(CCMD_SET_SHADER_IMAGES, 0, 2 + 5));
    put(&s, SHADER_COMPUTE);
    put(&s, 0);
    put(&s, VIRGL_FORMAT_R8G8B8A8_UNORM);
    put(&s, 2); /* PIPE_IMAGE_ACCESS_WRITE */
    put(&s, 0); /* layers 0..0 */
    put(&s, 0); /* level 0 */
    put(&s, v->scanRes);
    put(&s, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 20));
    put(&s, SHADER_COMPUTE);
    put(&s, 0);
    put(&s, (uint32)x0);
    put(&s, (uint32)y0);
    put(&s, (uint32)(x1 - x0 + 1));
    put(&s, 0);
    put(&s, (uint32)d->x0);
    put(&s, (uint32)d->y0);
    put(&s, d->srcW - 1);
    put(&s, d->srcH - 1);
    put(&s, d->srcOff);
    put(&s, d->srcBpr);
    put(&s, (uint32)(v->scanSrc - v->mem));
    put(&s, v->scanBpr);
    put(&s, d->keyed ? ~0u : 0);
    put(&s, 0x11001100); /* the key colour R 0x11 G 0 B 0x11 as the GPU reads the screen's word */
    put(&s, v->memSize - 4);
    put(&s, 0);
    put(&s, sx.u);
    put(&s, sy.u);
    put(&s, half.u);
    put(&s, mhalf.u);
    put(&s, VCMD(CCMD_LAUNCH_GRID, 0, 8));
    put(&s, 64);
    put(&s, 1);
    put(&s, 1);
    put(&s, (uint32)(x1 - x0 + 64) / 64);
    put(&s, (uint32)(y1 - y0 + 1));
    put(&s, 1);
    put(&s, 0);
    put(&s, 0);
    put(&s, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
    put(&s, 0x3FFE); /* images, textures, framebuffers, updates: the transfer and the display follow */
    uint64 fence = 0;
    uint32 handles[2] = {v->memBlob, v->scanRes};
    BOOL ok = s.n <= s.max && v->IVGPU->Submit(v->session, v->ctx, s.w, s.n, handles, 2, &fence) == VGPU_OK;
    if (ok) {
        IExec->Forbid();
        v->pipFence = fence;
        v->pipKernels++;
        IExec->Permit();
    }
    IExec->MutexRelease(v->gpuLock);
    return ok;
}

/* until the last overlay kernel has run (its buffers are about to go) */
void vgc_PipWait(struct VGC *v) {
    if (v == NULL || v->pipKernels == 0) {
        return;
    }
    v->IExec->Forbid();
    uint64 fence = v->pipFence;
    v->IExec->Permit();
    v->IVGPU->WaitFence(v->session, fence, 2000);
}

/* the overlay's kernel, on its own: a host that cannot build it loses only the overlay */
static void pipShaderInit(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    struct VGPUStatus st0, st1;
    memset(&st0, 0, sizeof(st0));
    memset(&st1, 0, sizeof(st1));
    st0.structSize = st1.structSize = sizeof(st0);
    IExec->MutexObtain(v->gpuLock);
    v->IVGPU->GetStatus(&st0);
    uint32 max = 16 + sizeof(csPip) / 4;
    uint32 *w = IExec->AllocVecTags(max * 4, AVT_Type, MEMF_SHARED, TAG_DONE);
    int ok = 0;
    if (w) {
        struct Stream s = {w, 0, max};
        putShaderText(&s, PIP_SHADER, csPip, sizeof(csPip), 8192);
        uint64 fence = 0;
        ok = s.n <= s.max && v->IVGPU->Submit(v->session, v->ctx, s.w, s.n, &v->memBlob, 1, &fence) == VGPU_OK &&
             v->IVGPU->WaitFence(v->session, fence, 2000) == VGPU_OK;
        IExec->FreeVec(w);
    }
    v->IVGPU->GetStatus(&st1);
    IExec->MutexRelease(v->gpuLock);
    v->pipShader = ok && st1.hostErrors == st0.hostErrors;
    IExec->DebugPrintF("[vividus.chip] overlay kernel %s (host errors %ld)\n", v->pipShader ? "ready" : "failed",
                       st1.hostErrors - st0.hostErrors);
}

/* At board start, after board memory went into the host-visible region: the kernel, board
   memory as its shader buffer, the scratch area at the top, and a self-test. */
void vgc_GpuInit(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    v->allocSize = v->memSize;
    v->compWhy = VGPU_WHY_GPU2DOFF;
    if (!v->memBlob || v->memSize < 64 * 1024 * 1024) {
        v->gpuWhy = !v->memBlob ? VGPU_WHY_NOBLOBBOARD : VGPU_WHY_SMALLBOARD;
        return;
    }
    uint8 caps[512];
    uint32 got = 0;
    if (v->IVGPU->GetCaps(v->session, 2, 2, caps, sizeof(caps), &got) != VGPU_OK || got < 400 ||
        !(__builtin_bswap32(*(uint32 *)(caps + 392)) & (1u << 7))) {
        IExec->DebugPrintF("[vividus.chip] GPU 2D: the host has no compute shaders\n");
        v->gpuWhy = VGPU_WHY_NOCOMPUTE;
        return;
    }
    v->gpuLock = IExec->AllocSysObjectTags(ASOT_MUTEX, ASOMUTEX_Recursive, FALSE, TAG_DONE);
    v->gpuCmd = IExec->AllocVecTags(GPU_CMD_WORDS * 4, AVT_Type, MEMF_SHARED, TAG_DONE);
    uint32 initMax = 256 + sizeof(csCopy) / 4 + sizeof(csComp) / 4 + sizeof(csComp16) / 4;
    uint32 *init = IExec->AllocVecTags(initMax * 4, AVT_Type, MEMF_SHARED, TAG_DONE);
    if (!v->gpuLock || !v->gpuCmd || !init) {
        if (init) {
            IExec->FreeVec(init);
        }
        v->gpuWhy = VGPU_WHY_NOMEM;
        return;
    }
    v->scratchSize = SCRATCH_SIZE;
    v->scratchOff = v->memSize - SCRATCH_SIZE;
    v->allocSize = v->scratchOff;
    v->gpuMin = VGC_GPU2DMIN;
    struct VGPUStatus st0, st1;
    memset(&st0, 0, sizeof(st0));
    memset(&st1, 0, sizeof(st1));
    st0.structSize = st1.structSize = sizeof(st0);
    v->IVGPU->GetStatus(&st0);
    struct Stream s = {init, 0, initMax};
    putShader(&s);
    put(&s, VCMD(CCMD_SET_SHADER_BUFFERS, 0, 5));
    put(&s, SHADER_COMPUTE);
    put(&s, 0);
    put(&s, 0);
    put(&s, v->memSize);
    put(&s, v->memBlob);
    /* self-test in the scratch area: 64 x 4 bytes copied with an odd shift, op 0xC */
    uint8 *t = v->mem + v->scratchOff;
    for (uint32 i = 0; i < 1024; i++) {
        t[i] = (uint8)(i * 7 + 1);
        t[1024 + i] = 0;
    }
    putCopy(v, &s, v->scratchOff + 1024 + 3, 260, v->scratchOff + 1, 260, 256, 3, 0xC, 0, 0);
    int ok = submit(v, &s) && v->IVGPU->WaitFence(v->session, v->gpuFence, 2000) == VGPU_OK;
    v->gpuWaited = v->gpuSubmitted;
    v->IVGPU->GetStatus(&st1);
    uint32 bad = 0;
    for (uint32 r = 0; ok && r < 3; r++) {
        for (uint32 i = 0; i < 256; i++) {
            bad += t[1024 + 3 + r * 260 + i] != t[1 + r * 260 + i];
        }
    }
    IExec->FreeVec(init);
    if (!ok || bad || st1.hostErrors != st0.hostErrors) {
        IExec->DebugPrintF("[vividus.chip] GPU 2D off: self-test %s (%ld bytes wrong, host errors %ld)\n",
                           ok ? "wrong" : "failed", bad, st1.hostErrors - st0.hostErrors);
        v->allocSize = v->memSize;
        v->gpuWhy = ok ? VGPU_WHY_TESTWRONG : VGPU_WHY_TESTFAILED;
        return;
    }
    v->gpuOn = 1;
    IExec->DebugPrintF("[vividus.chip] GPU 2D on: copies of %ld KB and more, %ld KB scratch\n", v->gpuMin >> 10,
                       v->scratchSize >> 10);
    /* slot 50 (composite.c) */
    v->compMin = VGC_COMPMIN;
    v->gpuOn = 1;
    uint32 cbad = 0;
    struct Stream c = {v->gpuCmd, 0, GPU_CMD_WORDS};
    IExec->MutexObtain(v->gpuLock);
    int cok = compSelfTest(v, &c, &cbad);
    IExec->MutexRelease(v->gpuLock);
    if (cok && cbad == 0) {
        v->compOn = 1;
        IExec->DebugPrintF("[vividus.chip] GPU composite on: from %ld KB\n", v->compMin >> 10);
    } else {
        v->compWhy = cok ? VGPU_WHY_TESTWRONG : VGPU_WHY_TESTFAILED;
        IExec->DebugPrintF("[vividus.chip] GPU composite off: self-test %s (%ld pixels wrong)\n", cok ? "wrong" : "failed",
                           cbad);
    }
    /* 1.26: the 16-bit kernel, tested on its own (16-bit composites stay on the CPU without it) */
    if (v->compOn) {
        uint32 bad16 = 0;
        struct Stream c16 = {v->gpuCmd, 0, GPU_CMD_WORDS};
        IExec->MutexObtain(v->gpuLock);
        int ok16 = comp16SelfTest(v, &c16, &bad16);
        IExec->MutexRelease(v->gpuLock);
        v->comp16On = ok16 && bad16 == 0;
        IExec->DebugPrintF("[vividus.chip] GPU composite 16-bit %s (self-test %s, %ld half words wrong)\n",
                           v->comp16On ? "on" : "off", ok16 ? "ran" : "failed", bad16);
    }
    pipShaderInit(v); /* 1.30 */
}
