/* Copyright 2026 the vividus.library authors (see library/LICENSE). SPDX-License-Identifier: MIT */
/* vgpu_clut.c -- part of vividus.library, included by vgpu.c (see there): presents to 8-bit screens (1.36): the host GPU turns the frame into pens. */

/* Up to 1.35 a present to an 8-bit (CLUT) RastPort returned VGPU_ERR_FORMAT, and the caller's own
   way, WritePixelArray with true-colour pixels, draws nothing into an 8-bit bitmap: OpenGL windows
   stayed grey there.

   Now one draw on the host writes the frame as pens, one byte a pixel, into an R8 texture (out),
   which then goes the way of every other present (its bytes are the 8-bit bitmap's). The colours are
   a cube of 6 x 6 x 6, dithered with an 8 x 8 pattern; a small texture (tab) holds the pen of each
   cube colour (row 0) and the pattern (row 1). The guest's CPU only makes that table: when the
   session first presents to the screen, and when the screen's palette changes.

   Vertex and fragment shaders only (macOS hosts have no compute shaders). Each session has its own
   virgl context for it: a host that rejects a command stops that context, and with it only this
   program's 8-bit windows. The context is checked once, with a small picture whose pens are known
   (clutVerify); wrong: VGPU_ERR_FORMAT as before. */

#define CLUT_CUBE 216
#define CLUT_TAB_W 256 /* tab: 256 x 2 */
#define CLUT_VB_BYTES (6 * 8 * 4) /* six vertices: position, then 0..1 over the picture */
#define CL_VS 1
#define CL_FS 2
#define CL_BLEND 3
#define CL_DSA 4
#define CL_RAST 5
#define CL_VE 6
#define CL_SAMP 7
#define CL_VIEW(id) (0x10000 + (id))
#define CL_SURF(id) (0x20000 + (id))

struct ClutPres {
    uint32 ctx;              /* its context (the session's: goes with it) */
    uint32 vb, tab, out;     /* resources: the vertices, the table, the frame as pens */
    int state;               /* 0 not checked yet, 1 right, -1 not on this host */
    uint32 tries;            /* set-ups that did not get as far as a checked picture */
    uint64 againUs;          /* the next one not before this */
    int flip;                /* the host's rows came out upside down in the check */
    int tabSent;             /* tab holds pen[] */
    struct Screen *scr;      /* the screen the pens are for, its colour map, and whether it is a public one */
    struct ColorMap *cm;
    int pub;
    uint32 ncol;
    uint32 held;             /* pens held there (0, or the marked one and others) */
    uint32 left;             /* free pens it had left after that */
    int missing;             /* cube colours without a pen of their own */
    uint32 mark, markCol[3]; /* the marked pen and its colour (clutObtain) */
    uint8 mine[256];         /* this pen is held: to be released once */
    uint8 got[CLUT_CUBE], own[CLUT_CUBE]; /* this cube colour has a held pen of exactly its colour: own */
    uint8 pen[CLUT_CUBE];    /* the cube's pens as drawn: r * 36 + g * 6 + b */
    uint32 pal[256 * 3], now[256 * 3]; /* the screen's colours that pen[] was made for, and as they are (GetRGB32) */
};

static const uint8 clutBayer[64] = {0,  32, 8,  40, 2,  34, 10, 42, 48, 16, 56, 24, 50, 18, 58, 26, 12, 44, 4,  36, 14, 46,
                                    6,  38, 60, 28, 52, 20, 62, 30, 54, 22, 3,  35, 11, 43, 1,  33, 9,  41, 51, 19, 59, 27,
                                    49, 17, 57, 25, 15, 47, 7,  39, 13, 45, 5,  37, 63, 31, 55, 23, 61, 29, 53, 21};

static const char vsClutP[] = "VERT\n"
                              "DCL IN[0]\n"
                              "DCL IN[1]\n"
                              "DCL OUT[0], POSITION\n"
                              "DCL OUT[1], GENERIC[0]\n"
                              "MOV OUT[0], IN[0]\n"
                              "MOV OUT[1], IN[1]\n"
                              "END\n";

/* CONST[0]: the picture's width and height (floats; height negative: rows the other way round) and
   the row offset that goes with it; CONST[1]: the frame's first column, first row, row step (1, or
   -1 for a VIRGL_RESOURCE_Y_0_TOP frame). Each channel's level is floor(c * 5 + (b + 0.25) / 64), b
   the pattern's 0..63: never near a whole number for 8-bit channels, so every host rounds alike. */
static const char fsClutP[] = "FRAG\n"
                              "DCL IN[0], GENERIC[0], LINEAR\n"
                              "DCL OUT[0], COLOR\n"
                              "DCL SAMP[0]\n"
                              "DCL SAMP[1]\n"
                              "DCL SVIEW[0], 2D, FLOAT\n"
                              "DCL SVIEW[1], 2D, FLOAT\n"
                              "DCL CONST[0][0..1]\n"
                              "DCL TEMP[0..4]\n"
                              "IMM[0] FLT32 {255.0000, 5.0000, 0.015625, 0.00390625}\n"
                              "IMM[1] INT32 {0, 1, 7, 8}\n"
                              "IMM[2] INT32 {36, 6, 5, 0}\n"
                              "MAD TEMP[0].xy, IN[0].xyyy, CONST[0][0].xyyy, CONST[0][0].zwww\n"
                              "F2I TEMP[0].xy, TEMP[0].xyyy\n"
                              "AND TEMP[1].xy, TEMP[0].xyyy, IMM[1].zzzz\n"
                              "UMAD TEMP[1].x, TEMP[1].yyyy, IMM[1].wwww, TEMP[1].xxxx\n"
                              "MOV TEMP[1].y, IMM[1].yyyy\n"
                              "MOV TEMP[1].zw, IMM[1].xxxx\n"
                              "TXF TEMP[2], TEMP[1], SAMP[1], 2D\n"
                              "MUL TEMP[2].x, TEMP[2].xxxx, IMM[0].xxxx\n"
                              "MAD TEMP[2].x, TEMP[2].xxxx, IMM[0].zzzz, IMM[0].wwww\n"
                              "UADD TEMP[3].x, TEMP[0].xxxx, CONST[0][1].xxxx\n"
                              "UMAD TEMP[3].y, TEMP[0].yyyy, CONST[0][1].zzzz, CONST[0][1].yyyy\n"
                              "MOV TEMP[3].zw, IMM[1].xxxx\n"
                              "TXF TEMP[4], TEMP[3], SAMP[0], 2D\n"
                              "MAD TEMP[4].xyz, TEMP[4].xyzz, IMM[0].yyyy, TEMP[2].xxxx\n"
                              "F2I TEMP[4].xyz, TEMP[4].xyzz\n"
                              "IMAX TEMP[4].xyz, TEMP[4].xyzz, IMM[1].xxxx\n"
                              "IMIN TEMP[4].xyz, TEMP[4].xyzz, IMM[2].zzzz\n"
                              "UMAD TEMP[0].x, TEMP[4].xxxx, IMM[2].xxxx, TEMP[4].zzzz\n"
                              "UMAD TEMP[0].x, TEMP[4].yyyy, IMM[2].yyyy, TEMP[0].xxxx\n"
                              "MOV TEMP[0].yzw, IMM[1].xxxx\n"
                              "TXF OUT[0], TEMP[0], SAMP[1], 2D\n"
                              "END\n";

/* n (< 2^24) as a float's bits, and n / 2 (the library uses no floating point) */
#define F_SIGN 0x80000000u
static uint32 floatOf(uint32 n) {
    if (n == 0) {
        return 0;
    }
    uint32 e = 31 - __builtin_clz(n);
    uint32 m = e > 23 ? n >> (e - 23) : n << (23 - e);
    return (e + 127) << 23 | (m & 0x7FFFFF);
}
static uint32 floatHalf(uint32 n) { return n ? floatOf(n) - (1u << 23) : 0; }

/* ---- the screen's pens (graphics.library: the mutex is NOT held) ---- */

/* pen[] for the colours in pal: the held pens (while they have their colours), else the nearest of all */
static void clutNearest(struct ClutPres *c) {
    uint8 col[256][3];
    for (uint32 p = 0; p < c->ncol; p++) {
        for (int k = 0; k < 3; k++) {
            col[p][k] = c->pal[3 * p + k] >> 24;
        }
    }
    for (int i = 0; i < CLUT_CUBE; i++) {
        int r = i / 36 * 51, g = i / 6 % 6 * 51, b = i % 6 * 51, best = 1 << 30;
        const uint8 *o = col[c->own[i]];
        if (c->got[i] && o[0] == r && o[1] == g && o[2] == b) {
            c->pen[i] = c->own[i];
            continue;
        }
        for (uint32 p = 0; p < c->ncol; p++) {
            int dr = r - col[p][0], dg = g - col[p][1], db = b - col[p][2];
            int d = dr * dr + dg * dg + db * db;
            if (d < best) {
                best = d;
                c->pen[i] = p;
            }
        }
    }
    c->tabSent = 0;
}

static uint32 clutLook(struct ColorMap *cm, uint32 *out) {
    uint32 n = cm->Count < 256 ? cm->Count : 256;
    memset(out, 0, 256 * 3 * sizeof(uint32));
    IGraphics->GetRGB32(cm, 0, n, (ULONG *)out);
    return n;
}

static int clutCol(const uint32 *a, const uint32 *b) { return a[0] == b[0] && a[1] == b[1] && a[2] == b[2]; }

/* The public screen scr with colour map cm, locked (UnlockPubScreen), or NULL: closed, or another one
   at its address, or not public (any more). */
static struct Screen *clutPublic(struct Screen *scr, struct ColorMap *cm) {
    char name[MAXPUBSCREENNAME + 1];
    name[0] = 0;
    struct List *l = IIntuition->LockPubScreenList();
    for (struct Node *n = l ? IExec->GetHead(l) : NULL; n; n = IExec->GetSucc(n)) {
        struct PubScreenNode *p = (struct PubScreenNode *)n;
        if (p->psn_Screen == scr && !(p->psn_Flags & PSNF_PRIVATE) && n->ln_Name) {
            uint32 k = 0;
            for (; k < MAXPUBSCREENNAME && n->ln_Name[k]; k++) {
                name[k] = n->ln_Name[k];
            }
            name[k] = 0;
            break;
        }
    }
    IIntuition->UnlockPubScreenList();
    struct Screen *x = name[0] ? IIntuition->LockPubScreen(name) : NULL;
    if (x && (x != scr || x->ViewPort.ColorMap != cm)) {
        IIntuition->UnlockPubScreen(NULL, x);
        x = NULL;
    }
    return x;
}

static void clutForgetPens(struct ClutPres *c) {
    memset(c->got, 0, sizeof(c->got));
    memset(c->mine, 0, sizeof(c->mine));
    c->held = c->left = 0;
    c->cm = NULL;
    c->scr = NULL;
}

/* Gives the pens back: the session ends, or presents to another screen now. The screen may have
   closed (then they went with it), and another one may have its address and colour map: the marked
   pen tells. */
static void clutPensFree(struct ClutPres *c) {
    struct Screen *x = c->held && c->cm && IGraphics && IIntuition ? clutPublic(c->scr, c->cm) : NULL;
    if (x) {
        clutLook(c->cm, c->now);
        if (clutCol(c->now + 3 * c->mark, c->markCol)) {
            for (uint32 p = 0; p < 256; p++) {
                if (c->mine[p]) {
                    IGraphics->ReleasePen(c->cm, p);
                }
            }
        }
        IIntuition->UnlockPubScreen(NULL, x);
    }
    clutForgetPens(c);
}

/* Takes pens with exactly the cube's colours, free ones and other programs' (each pen is held once:
   graphics.library counts in bytes), in a spread order, so that what is missing is not all of one
   colour. The first is a pen for a colour made up for this session: as long as it is there, this is
   the screen the others are from. A screen without a free pen for it: none are held. */
static void clutObtain(struct ClutPres *c, struct ColorMap *cm, struct PaletteExtra *pe) {
    uint32 v[3];
    IExec->ObtainSemaphore(&pe->pe_Semaphore);
    if (c->held == 0) {
        uint32 t = (uint32)usNow() * 0x9E3779B1u;
        int32 m = -1;
        for (int n = 128; n >= 15 && m < 0 && pe->pe_NFree; n--) { /* away from the system's pens at both ends; else any */
            m = IGraphics->ObtainPen(cm, n > 15 ? (ULONG)n : (ULONG)-1, (t >> 24) * 0x01010101u, (t >> 16 & 255) * 0x01010101u,
                                     (t >> 8 & 255) * 0x01010101u, PENF_EXCLUSIVE);
        }
        if (m >= 0 && m < 256) {
            c->mark = m;
            IGraphics->GetRGB32(cm, m, 1, (ULONG *)c->markCol);
            c->mine[m] = 1;
            c->held = 1;
        }
    }
    for (int k = 0; k < CLUT_CUBE && c->held; k++) {
        int i = k * 85 % CLUT_CUBE; /* (85 and 216 have no common factor: each once) */
        if (c->got[i]) {
            continue;
        }
        uint32 r = i / 36 * 51, g = i / 6 % 6 * 51, b = i % 6 * 51;
        int32 p = IGraphics->ObtainBestPen(cm, r * 0x01010101u, g * 0x01010101u, b * 0x01010101u, OBP_Precision,
                                           PRECISION_EXACT, TAG_DONE);
        if (p < 0 || p > 255) {
            continue;
        }
        IGraphics->GetRGB32(cm, p, 1, (ULONG *)v);
        if (v[0] >> 24 == r && v[1] >> 24 == g && v[2] >> 24 == b) {
            c->got[i] = 1;
            c->own[i] = p;
            if (!c->mine[p]) {
                c->mine[p] = 1;
                c->held++;
                continue;
            }
        }
        IGraphics->ReleasePen(cm, p);
    }
    c->left = pe->pe_NFree;
    IExec->ReleaseSemaphore(&pe->pe_Semaphore);
}

/* The pens of the cube on screen scr. The Workbench and other public screens: pens are held for the
   cube's colours as long as there are any (clutObtain; again when many more have become free). For
   the rest the nearest of all the screen's colours, which are not held: the palette is looked at with
   every present, and a change makes a new table. A program's private screen: the nearest only, for
   its pens look free even when the program has set their colours (LoadRGB32), and obtaining them
   would change those. */
#define CLUT_MORE 32
static void clutPens(struct ClutPres *c, struct Screen *scr) {
    struct ColorMap *cm = scr->ViewPort.ColorMap;
    struct PaletteExtra *pe = cm->PalExtra;
    int pub = pe && (scr->Flags & SCREENTYPE) != CUSTOMSCREEN;
    if (c->cm && (c->scr != scr || c->cm != cm || c->pub != pub)) {
        clutPensFree(c);
    }
    uint32 ncol = clutLook(cm, c->now);
    /* the marked pen has another colour: another screen at the same address (surely, when it has more
       free pens than with the held ones taken), or a program changed the whole palette (a fade): the
       nearest colours for now, the held pens again when it is back */
    int other = c->held && !clutCol(c->now + 3 * c->mark, c->markCol);
    if (other && pe->pe_NFree + c->held > ncol) {
        clutForgetPens(c);
        other = 0;
    }
    int first = c->cm == NULL;
    if (first || (pub && !other && c->missing && pe->pe_NFree >= c->left + CLUT_MORE)) {
        c->scr = scr;
        c->cm = cm;
        c->pub = pub;
        if (pub) {
            clutObtain(c, cm, pe);
        }
        c->missing = 0;
        for (int i = 0; i < CLUT_CUBE; i++) {
            c->missing += !c->got[i];
        }
        ncol = clutLook(cm, c->now);
        LOG(1, "8-bit screen: %ld of %ld colours have a pen of their own, the others the nearest there is\n",
            (int32)(CLUT_CUBE - c->missing), (int32)CLUT_CUBE);
    } else {
        int changed = ncol != c->ncol;
        for (uint32 p = 0; p < 256 && !changed; p++) {
            changed = !clutCol(c->now + 3 * p, c->pal + 3 * p);
        }
        if (!changed) {
            return;
        }
    }
    c->ncol = ncol;
    memcpy(c->pal, c->now, sizeof(c->pal));
    clutNearest(c);
}

/* ---- the host's side (mutex held) ---- */

static void clutInline(struct VStream *s, uint32 id, uint32 y, const uint8 *bytes, uint32 n) { /* n: a multiple of 4 */
    vsPut(s, VCMD(CCMD_RESOURCE_INLINE_WRITE, 0, 11 + n / 4));
    vsPut(s, id);
    for (int i = 0; i < 5; i++) {
        vsPut(s, 0); /* level, usage, stride, layer stride, x */
    }
    vsPut(s, y);
    vsPut(s, 0);
    vsPut(s, n); /* bytes are the width, of a buffer and of an R8 texture */
    vsPut(s, 1);
    vsPut(s, 1);
    vsText(s, (const char *)bytes, n);
}

static void clutView(struct VStream *s, const struct Res *r) {
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6));
    vsPut(s, CL_VIEW(r->id));
    vsPut(s, r->id);
    vsPut(s, r->p.format | (2 /* PIPE_TEXTURE_2D */ << 24));
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0 | (1 << 3) | (2 << 6) | (3 << 9)); /* swizzle r g b a */
}

/* the fixed state, the vertices, the pattern */
static void clutState(struct VStream *s, const struct ClutPres *c, const struct Res *tab) {
    vsShader(s, CL_VS, SHADER_VERTEX, vsClutP, sizeof(vsClutP), 1024);
    vsShader(s, CL_FS, SHADER_FRAGMENT, fsClutP, sizeof(fsClutP), 1024);
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_BLEND, 11));
    vsPut(s, CL_BLEND);
    vsPut(s, 0);
    vsPut(s, 0);
    for (int i = 0; i < 8; i++) {
        vsPut(s, 0xFu << 27); /* colour mask: all channels */
    }
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_DSA, 5));
    vsPut(s, CL_DSA);
    for (int i = 0; i < 4; i++) {
        vsPut(s, 0);
    }
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_RASTERIZER, 9));
    vsPut(s, CL_RAST);
    vsPut(s, (1u << 1) | (1u << 29)); /* depth clip, half-pixel centres; no culling */
    vsPut(s, floatOf(1));             /* point size */
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, floatOf(1)); /* line width */
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_VE, 9));
    vsPut(s, CL_VE);
    for (int i = 0; i < 2; i++) { /* two vec4 of floats (R32G32B32A32_FLOAT) */
        vsPut(s, 16 * i);
        vsPut(s, 0);
        vsPut(s, 0);
        vsPut(s, 31);
    }
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_STATE, 9));
    vsPut(s, CL_SAMP);
    vsPut(s, 2 | (2 << 3) | (2 << 6) | (2 << 11)); /* clamp to edge, nearest, no mipmaps */
    for (int i = 0; i < 7; i++) {
        vsPut(s, 0);
    }
    clutView(s, tab);
    clutInline(s, c->tab, 1, clutBayer, sizeof(clutBayer));
    /* two triangles over the picture; clip-space y = +1 is row 0 (the viewport's negative scale) */
    static const int8 corner[6][4] = {{-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}, {-1, -1, 0, 1}, {1, 1, 1, 0}, {1, -1, 1, 1}};
    vsPut(s, VCMD(CCMD_RESOURCE_INLINE_WRITE, 0, 11 + CLUT_VB_BYTES / 4));
    vsPut(s, c->vb);
    for (int i = 0; i < 7; i++) {
        vsPut(s, 0);
    }
    vsPut(s, CLUT_VB_BYTES);
    vsPut(s, 1);
    vsPut(s, 1);
    for (int i = 0; i < 6; i++) {
        for (int k = 0; k < 4; k++) {
            vsPut(s, corner[i][k] < 0 ? floatOf(1) | F_SIGN : floatOf(corner[i][k]));
            if (k & 1) { /* z 0, w 1 */
                vsPut(s, 0);
                vsPut(s, floatOf(1));
            }
        }
    }
}

/* Draws box of frame fr as pens into the first rows of out (a resource of the 8-bit context). The frame's and the picture's objects are
   made the first time. FALSE: not sent. Mutex held. */
static int clutDraw(struct ClutPres *c, struct Res *fr, struct Res *out, const struct VGPUBox *box) {
    uint32 bw[192];
    struct VStream s = {bw, 0, 192};
    int newView = !fr->cview, newSurf = !out->csurf;
    if (newView) {
        if (ctxAttach(c->ctx, fr->id, 1) != VGPU_OK) {
            return 0;
        }
        clutView(&s, fr);
        fr->cview = 1;
    }
    if (newSurf) {
        vsPut(&s, VCMD(CCMD_CREATE_OBJECT, OBJ_SURFACE, 5));
        vsPut(&s, CL_SURF(out->id));
        vsPut(&s, out->id);
        vsPut(&s, out->p.format);
        vsPut(&s, 0);
        vsPut(&s, 0);
        out->csurf = 1;
    }
    if (!c->tabSent) {
        clutInline(&s, c->tab, 0, c->pen, CLUT_CUBE);
        c->tabSent = 1;
    }
    uint32 w = box->w, h = box->h;
    vsPut(&s, VCMD(CCMD_SET_FRAMEBUFFER_STATE, 0, 3));
    vsPut(&s, 1);
    vsPut(&s, 0);
    vsPut(&s, CL_SURF(out->id));
    static const uint8 bind[4][2] = {{OBJ_BLEND, CL_BLEND}, {OBJ_DSA, CL_DSA}, {OBJ_RASTERIZER, CL_RAST}, {OBJ_VE, CL_VE}};
    for (int i = 0; i < 4; i++) {
        vsPut(&s, VCMD(CCMD_BIND_OBJECT, bind[i][0], 1));
        vsPut(&s, bind[i][1]);
    }
    vsPut(&s, VCMD(CCMD_BIND_SHADER, 0, 2));
    vsPut(&s, CL_VS);
    vsPut(&s, SHADER_VERTEX);
    vsPut(&s, VCMD(CCMD_BIND_SHADER, 0, 2));
    vsPut(&s, CL_FS);
    vsPut(&s, SHADER_FRAGMENT);
    vsPut(&s, VCMD(CCMD_SET_VIEWPORT_STATE, 0, 7));
    vsPut(&s, 0);
    vsPut(&s, floatHalf(w));
    vsPut(&s, floatHalf(h) | F_SIGN);
    vsPut(&s, floatHalf(1));
    vsPut(&s, floatHalf(w));
    vsPut(&s, floatHalf(h));
    vsPut(&s, floatHalf(1));
    vsPut(&s, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 8));
    vsPut(&s, SHADER_FRAGMENT);
    vsPut(&s, 0);
    vsPut(&s, floatOf(w));
    vsPut(&s, c->flip ? floatOf(h) | F_SIGN : floatOf(h));
    vsPut(&s, 0);
    vsPut(&s, c->flip ? floatOf(h) : 0);
    int top = fr->p.flags & 1; /* VIRGL_RESOURCE_Y_0_TOP */
    vsPut(&s, box->x);
    vsPut(&s, top ? fr->p.height - 1 - box->y : box->y);
    vsPut(&s, top ? ~0u : 1);
    vsPut(&s, 0);
    vsPut(&s, VCMD(CCMD_SET_SAMPLER_VIEWS, 0, 4));
    vsPut(&s, SHADER_FRAGMENT);
    vsPut(&s, 0);
    vsPut(&s, CL_VIEW(fr->id));
    vsPut(&s, CL_VIEW(c->tab));
    vsPut(&s, VCMD(CCMD_BIND_SAMPLER_STATES, 0, 4));
    vsPut(&s, SHADER_FRAGMENT);
    vsPut(&s, 0);
    vsPut(&s, CL_SAMP);
    vsPut(&s, CL_SAMP);
    vsPut(&s, VCMD(CCMD_SET_VERTEX_BUFFERS, 0, 3));
    vsPut(&s, 32);
    vsPut(&s, 0);
    vsPut(&s, c->vb);
    vsPut(&s, VCMD(CCMD_DRAW_VBO, 0, 12));
    vsPut(&s, 0); /* start */
    vsPut(&s, 6); /* count */
    vsPut(&s, 4); /* triangles */
    vsPut(&s, 0); /* not indexed */
    vsPut(&s, 1); /* instances */
    for (int i = 0; i < 5; i++) {
        vsPut(&s, 0);
    }
    vsPut(&s, 5); /* max index */
    vsPut(&s, 0);
    if (s.n <= s.max && submitFenced(c->ctx, bw, s.n) != 0) {
        return 1;
    }
    fr->cview = !newView; /* (not sent: what it would have made is not there) */
    out->csurf = !newSurf;
    c->tabSent = 0;
    return 0;
}

/* a resource of the frame's picture destroyed: its objects in the 8-bit context. Mutex held. */
static void clutForget(struct Res *r) {
    struct ClutPres *c = r->session ? r->session->clut : NULL;
    if (c && c->ctx) {
        uint32 w[4];
        struct VStream s = {w, 0, 4};
        if (r->cview) {
            vsPut(&s, VCMD(CCMD_DESTROY_OBJECT, OBJ_SAMPLER_VIEW, 1));
            vsPut(&s, CL_VIEW(r->id));
        }
        if (r->csurf) {
            vsPut(&s, VCMD(CCMD_DESTROY_OBJECT, OBJ_SURFACE, 1));
            vsPut(&s, CL_SURF(r->id));
        }
        uint64 f = submitFenced(c->ctx, w, s.n);
        if (f) {
            waitFenceReleased(f, 2000);
        }
        if (r->ctx != c->ctx) { /* (a frame: attached by clutDraw) */
            ctxAttach(c->ctx, r->id, 0);
        }
    }
    r->cview = r->csurf = 0;
}

/* the resource for the frame as pens, at least w x h, in the 8-bit context */
static struct Res *clutOut(struct VGPUSession *s, struct ClutPres *c, uint32 w, uint32 h) {
    struct Res *o = c->out ? findRes(s, c->out) : NULL;
    if (o && (o->p.width < w || o->p.height < h)) {
        w = o->p.width > w ? o->p.width : w;
        h = o->p.height > h ? o->p.height : h;
        c->out = 0;
        destroyRes(o);
        o = NULL;
    }
    if (o == NULL) {
        struct VGPUResourceParams p = {2 /* TEXTURE_2D */, 64 /* R8 */, (1 << 1) | (1 << 3), w, h, 1, 1, 0, 0, 0, 0};
        if (createRes(s, c->ctx, &p, NULL, 0, &c->out) != VGPU_OK) {
            c->out = 0;
            return NULL;
        }
        o = findRes(s, c->out);
    }
    return o;
}

/* The check: a 24 x 9 part of a picture of known colours, as pens of a known table into a larger
   texture, read back. Mutex held (released while it waits). 1 right, 0 wrong, -1 not done. */
#define CV_W 24
#define CV_H 9
static int clutVerify(struct VGPUSession *s, struct ClutPres *c, uint32 ctx) {
    const uint32 iw = CV_W + 5, ih = CV_H + 3, ow = 40, oh = 16;
    struct VGPUResourceParams pi = {2, 1 /* B8G8R8A8 */, (1 << 1) | (1 << 3), iw, ih, 1, 1, 0, 0, 0, iw * ih * 4};
    struct VGPUResourceParams po = {2, 64, (1 << 1) | (1 << 3), ow, oh, 1, 1, 0, 0, 0, ow * oh};
    uint32 hi = 0, ho = 0;
    int ok = -1;
    uint8 *keep = IExec->AllocVecTags(CLUT_CUBE, AVT_Type, MEMF_SHARED, TAG_DONE); /* the screen's pens meanwhile */
    if (keep && createRes(s, ctx, &pi, NULL, 0, &hi) == VGPU_OK && createRes(s, c->ctx, &po, NULL, 0, &ho) == VGPU_OK) {
        struct Res *in = findRes(s, hi), *out = findRes(s, ho);
        struct VGPUBox all = {0, 0, 0, iw, ih, 1}, part = {5, 2, 0, CV_W, CV_H, 1}, back = {0, 0, 0, CV_W, CV_H, 1};
        for (uint32 i = 0; i < iw * ih * 4; i++) {
            in->backing[i] = (uint8)(i * 73 + (i >> 5) * 29 + 11);
        }
        memset(out->backing, 0xEE, ow * oh);
        memcpy(keep, c->pen, CLUT_CUBE);
        for (int i = 0; i < CLUT_CUBE; i++) {
            c->pen[i] = (uint8)(i * 7 + 3);
        }
        c->tabSent = 0;
        uint32 bad[2] = {0, 0}; /* as it should be; upside down */
        if (transfer(s, CMD_TRANSFER_TO_HOST_3D, ctx, hi, &all, 0, iw * 4, 0, 0) == VGPU_OK && clutDraw(c, in, out, &part) &&
            transfer(s, CMD_TRANSFER_FROM_HOST_3D, c->ctx, ho, &back, 0, ow, 0, 0) == VGPU_OK && resIdle(out, 2000) == VGPU_OK) {
            for (uint32 y = 0; y < CV_H; y++) {
                for (uint32 x = 0; x < CV_W; x++) {
                    const uint8 *q = in->backing + 4 * ((y + 2) * iw + x + 5);
                    /* floor(v / 255 * 5 + (b + 0.25) / 64), all times 65280 */
                    uint32 b = 1020 * clutBayer[8 * (y & 7) + (x & 7)] + 255;
                    uint32 i = (1280 * q[2] + b) / 65280 * 36 + (1280 * q[1] + b) / 65280 * 6 + (1280 * q[0] + b) / 65280;
                    uint8 want = (uint8)(i * 7 + 3);
                    bad[0] += out->backing[y * ow + x] != want;
                    bad[1] += out->backing[(CV_H - 1 - y) * ow + x] != want;
                }
            }
            ok = bad[0] == 0 || bad[1] == 0;
            c->flip = bad[0] != 0 && bad[1] == 0;
            LOG(ok ? 1 : 0, "8-bit screens: the host's check picture: %lu of %lu pixels wrong%s\n", bad[0],
                (uint32)(CV_W * CV_H), c->flip ? " (upside down: turned)" : "");
        }
        memcpy(c->pen, keep, CLUT_CUBE);
        c->tabSent = 0;
    }
    struct Res *r;
    if (ho && (r = findRes(s, ho))) {
        destroyRes(r);
    }
    if (hi && (r = findRes(s, hi))) {
        destroyRes(r);
    }
    if (keep) {
        IExec->FreeVec(keep);
    }
    return ok;
}

/* the context's resources and objects (w: room for max words), and the check: clutVerify's answer */
static int clutMake(struct VGPUSession *s, struct ClutPres *c, uint32 ctx, uint32 *w, uint32 max) {
    struct VGPUResourceParams pv = {0 /* PIPE_BUFFER */, 64, 1 << 4 /* vertex buffer */, CLUT_VB_BYTES, 1, 1, 1, 0, 0, 0, 0};
    struct VGPUResourceParams pt = {2, 64, 1 << 3, CLUT_TAB_W, 2, 1, 1, 0, 0, 0, 0};
    int v = -1;
    IExec->MutexObtain(base->mutex);
    if (createRes(s, c->ctx, &pv, NULL, 0, &c->vb) == VGPU_OK && createRes(s, c->ctx, &pt, NULL, 0, &c->tab) == VGPU_OK) {
        struct VStream st = {w, 0, max};
        clutState(&st, c, findRes(s, c->tab));
        if (st.n <= st.max && submitFenced(c->ctx, w, st.n) != 0) {
            v = clutVerify(s, c, ctx);
        }
    }
    IExec->MutexRelease(base->mutex);
    return v;
}

/* The session's 8-bit context with its objects, checked. A wrong check picture is final; when there
   was none (no memory, no free context, a busy host) it is tried again a second later, eight times at
   most. Mutex NOT held. */
#define CLUT_TRIES 8
static void clutSetUp(struct VGPUSession *s, struct ClutPres *c, uint32 ctx) {
    const uint32 max = 400 + (sizeof(vsClutP) + sizeof(fsClutP)) / 4;
    uint32 *w = IExec->AllocVecTags(4 * max, AVT_Type, MEMF_SHARED, TAG_DONE);
    int v = -1;
    c->tries++;
    c->againUs = ~0ULL; /* (another task of this session does not start one meanwhile) */
    if (w && m_CreateContext(NULL, s, "vividus 8-bit", &c->ctx) == VGPU_OK) {
        v = clutMake(s, c, ctx, w, max);
    } else {
        c->ctx = 0;
    }
    if (w) {
        IExec->FreeVec(w);
    }
    if (v == 1) {
        c->state = 1;
        return;
    }
    if (v == 0 || c->tries >= CLUT_TRIES) {
        c->state = -1;
        LOG(0, "8-bit screens: OpenGL pictures cannot be shown there (%s)\n",
            v == 0 ? "the host drew the check picture wrong" : "the host did not draw the check picture");
        return;
    }
    LOG(1, "8-bit screens: no check picture from the host (try %lu)\n", c->tries);
    c->againUs = usNow() + 1000000;
    if (c->ctx) { /* all again then */
        struct Res *r;
        IExec->MutexObtain(base->mutex);
        if (c->vb && (r = findRes(s, c->vb))) {
            destroyRes(r);
        }
        if (c->tab && (r = findRes(s, c->tab))) {
            destroyRes(r);
        }
        IExec->MutexRelease(base->mutex);
        m_DestroyContext(NULL, s, c->ctx);
        c->ctx = c->vb = c->tab = 0;
    }
}

/* A present to an 8-bit RastPort: the frame as pens. 0: not an 8-bit one, or the resource holds pens
   already (R8): as it is. 1: *ctx, *handle and *box are now the picture of pens (nb: room for its box).
   < 0: it cannot be done (-VGPU_ERR_FORMAT, -VGPU_ERR_INVALID). The session's previous present is finished. Mutex NOT held. */
static int presentClut(struct VGPUSession *s, uint32 *ctx, uint32 *handle, const struct VGPUBox **box, struct VGPUBox *nb,
                       struct RastPort *rp) {
    if (s == NULL || rp == NULL || rp->BitMap == NULL || IGraphics == NULL ||
        IGraphics->GetBitMapAttr(rp->BitMap, BMA_PIXELFORMAT) != PIXF_CLUT) {
        return 0;
    }
    IExec->MutexObtain(base->mutex);
    struct Res *r = findRes(s, *handle);
    const struct VGPUBox *b = *box;
    int pens = r == NULL || b == NULL || r->p.format == 64;
    int picture = !pens && r->p.target == 2 /* PIPE_TEXTURE_2D */ && r->p.nrSamples <= 1;
    /* (the shader would read beside the frame: no error from the host) */
    int inside = !pens && b->w && b->h && b->w <= r->p.width && b->h <= r->p.height && b->x <= r->p.width - b->w &&
                 b->y <= r->p.height - b->h;
    IExec->MutexRelease(base->mutex);
    if (pens) {
        return 0; /* (or no such resource: the present says so) */
    }
    struct Window *win = rp->Layer ? rp->Layer->Window : NULL;
    if (!inside || !ctxOwned(s, *ctx)) {
        return -VGPU_ERR_INVALID;
    }
    if (win == NULL || IIntuition == NULL || !picture) {
        goto refused;
    }
    struct ClutPres *c = s->clut;
    if (c == NULL) {
        c = IExec->AllocVecTags(sizeof(*c), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
        if (c == NULL) {
            goto refused;
        }
        s->clut = c;
    }
    if (c->state == 0 && usNow() >= c->againUs) {
        clutSetUp(s, c, *ctx);
    }
    if (c->state != 1) {
        goto refused;
    }
    clutPens(c, win->WScreen);
    IExec->MutexObtain(base->mutex);
    struct Res *o = clutOut(s, c, b->w, b->h);
    r = findRes(s, *handle); /* (the mutex was released meanwhile) */
    int ok = o && r && clutDraw(c, r, o, b);
    if (ok) {
        nb->x = nb->y = nb->z = 0;
        nb->w = b->w;
        nb->h = b->h;
        nb->d = 1;
        *box = nb;
        *handle = o->id;
        *ctx = c->ctx;
        if (base->clutPresents++ == 0) {
            LOG(1, "present: frames for an 8-bit screen turned into its pens by the host GPU\n");
        }
    }
    IExec->MutexRelease(base->mutex);
    if (ok) {
        return 1;
    }
refused:
    base->formatRefused++;
    return -VGPU_ERR_FORMAT;
}

/* at the session's end, the mutex released */
static void clutFree(struct ClutPres *c) {
    if (c) {
        clutPensFree(c);
        IExec->FreeVec(c);
    }
}
