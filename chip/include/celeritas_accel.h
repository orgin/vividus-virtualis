/*
 * Celeritas accelerator device: work the guest hands to the host. Shared by
 * QEMU and the guest's celaccel.library; plain C, no QEMU types.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: MIT
 *
 * A PCI function with one 4 KB memory BAR (BAR0); 32-bit big-endian
 * registers:
 *
 *   CA_REG_MAGIC    R   CA_MAGIC
 *   CA_REG_VERSION  R   CA_VERSION
 *   CA_REG_COPY     W   guest virtual address of a struct CACopy: the copy
 *                       is done (or refused) before the write returns
 *
 * struct CACopy (big-endian words): dest, src, len, status. The device
 * copies len bytes from src to dest like memmove (overlap allowed), with
 * the guest CPU's own MMU translating both. status is CA_DONE, or
 * CA_REFUSED when a page could not be translated or is not RAM: then
 * nothing was written and the guest copies by itself.
 *
 * Version 2 adds 2D drawing for an AmigaOS board driver ("host 2D"):
 *
 *   CA_REG_CAPS     R   CA_CAP_* bits
 *   CA_REG_REGION   W   guest virtual address of a struct CARegion {base, size,
 *                       status}: the board memory. It must be RAM to the guest
 *                       CPU (writable, mapped now) and one block of guest
 *                       physical memory. Up to 8 regions (one per program);
 *                       registering the same base again replaces it, size 0
 *                       removes it. Regions are also dropped when the device is
 *                       reset, when their memory leaves the address space, and
 *                       at a new boot.
 *   CA_REG_BLIT     W   guest virtual address of a 2D request (CA_B_* words):
 *                       done before the write returns, status CA_DONE, or
 *                       CA_REFUSED with nothing written (then the guest draws
 *                       it itself).
 *
 * A request works in the region that holds its destination: the destination
 * rectangle (and copy sources, composite sources and masks) must lie in it; templates and patterns may be anywhere in RAM. Pixels are
 * 1, 2, 3 or 4 bytes, colours already in the destination's format, stored the
 * way the big-endian guest CPU stores them. Every operation draws exactly what
 * the guest's own code would (the reference is the board driver's C code).
 */
#ifndef CELERITAS_ACCEL_H
#define CELERITAS_ACCEL_H

#define CA_VENDOR_ID     0x1b36
#define CA_DEVICE_ID     0x00cf

#define CA_MAGIC         0x43454c41 /* "CELA" */
#define CA_VERSION       2

#define CA_REG_MAGIC     0x00
#define CA_REG_VERSION   0x04
#define CA_REG_COPY      0x08
#define CA_REG_CAPS      0x0c
#define CA_REG_REGION    0x10
#define CA_REG_BLIT      0x14

#define CA_CAP_COPY      (1u << 0)
#define CA_CAP_2D        (1u << 1)

/* struct CARegion */
#define CA_RG_BASE       0
#define CA_RG_SIZE       1
#define CA_RG_STATUS     2
#define CA_RG_WORDS      3

/* 2D request words */
#define CA_B_OP          0  /* CA_OP_* | bytes per pixel << 8 | CA_F_* << 16 */
#define CA_B_STATUS      1
#define CA_B_DST         2  /* address of the first pixel (LINE: of the surface) */
#define CA_B_DBPR        3
#define CA_B_W           4
#define CA_B_H           5
#define CA_B_SRC         6  /* COPY/TEMPLATE/PATTERN/COMPOSITE source; FILL colour */
#define CA_B_SBPR        7  /* COPY/COMPOSITE source and TEMPLATE bytes per row */
#define CA_B_A           8  /* COPY: 4-bit operation; TEMPLATE/PATTERN/LINE: FgPen;
                               COMPOSITE: mask address */
#define CA_B_B           9  /* TEMPLATE/PATTERN/LINE: BgPen; COMPOSITE: mask bytes per row */
#define CA_B_C           10 /* TEMPLATE: XOffset; PATTERN: XOffset | YOffset << 16;
                               COMPOSITE: mode | alpha << 8 */
#define CA_B_D           11 /* TEMPLATE/PATTERN/LINE: draw mode; PATTERN: rows << 8 */
#define CA_B_LX          12 /* LINE: X, Y, Length, dX, dY, sDelta, lDelta,
                               twoSDminusLD, LinePtrn, PatternShift, Horizontal */
#define CA_B_LY          13
#define CA_B_LLEN        14
#define CA_B_LDX         15
#define CA_B_LDY         16
#define CA_B_LSD         17
#define CA_B_LLD         18
#define CA_B_LERR        19
#define CA_B_LPTRN       20
#define CA_B_LSHIFT      21
#define CA_B_LHORIZ      22
#define CA_B_BOX         23 /* LINE, out: min x, min y, max x, max y (4 words) */
#define CA_B_WORDS       27

#define CA_OP_NOP        0  /* nothing (for timing the request) */
#define CA_OP_FILL       1
#define CA_OP_INVERT     2  /* every byte inverted */
#define CA_OP_COPY       3  /* with a 4-bit operation over (S, D): bit 3 S&D, 2 S&~D, 1 ~S&D, 0 ~S&~D */
#define CA_OP_TEMPLATE   4  /* 1-bit template, MSB first */
#define CA_OP_PATTERN    5  /* 16-pixel pattern rows (big-endian words) */
#define CA_OP_LINE       6
#define CA_OP_COMPOSITE  7  /* 32-bit Src_Over_Dest, the destination keeps its alpha */

#define CA_F_SAME        0x01 /* COPY: source and destination are one surface */
#define CA_F_UP          0x02 /* COPY: rows from the last up */
#define CA_F_BACK        0x04 /* COPY: bytes of a row from the last back (operations other than 0xC) */

/* draw mode bits (TEMPLATE, PATTERN, LINE), as AmigaOS's */
#define CA_DM_JAM2       1
#define CA_DM_COMPLEMENT 2
#define CA_DM_INVERSVID  4

/* COMPOSITE mode bits: 1 constant alpha, 2 an 8-bit mask, 4 IgnoreDestAlpha (required) */

#define CA_CP_DEST       0
#define CA_CP_SRC        1
#define CA_CP_LEN        2
#define CA_CP_STATUS     3
#define CA_CP_WORDS      4

#define CA_DONE          0
#define CA_REFUSED       1

#endif
