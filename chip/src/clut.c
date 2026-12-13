/*
 * clut.c -- 8-bit (CLUT) screens converted on the host GPU (1.31).
 *
 * Up to 1.30 the flush task converted each update of an 8-bit screen through the palette into
 * a 32-bit shadow on the emulated CPU and sent that, 4 bytes a pixel. A non-composited 8-bit
 * screen does not tell the driver what changed, so nearly every update is the whole screen:
 * at 1920x1080 2 Mpx converted (6-7 ms of the guest CPU) and 8.3 MB sent per update, and the
 * screen showed 19-28 pictures a second (work-list item 11, measured).
 *
 * Now the screen's own bytes go to the host as they are (an R8 texture whose backing is the
 * screen bitmap: 1 byte a pixel), the palette as a 256x1 texture when it has changed, and one
 * draw writes the 32-bit scanout: index = texelFetch(screen), colour = texelFetch(palette,
 * index). Vertex and fragment shaders only (no compute shaders, no blob board): any host with
 * virgl. The draw covers the whole screen (one pass on the host GPU), so a palette change is
 * only the palette's 1 KB and a draw, with no indices sent.
 *
 * Its own virgl context: a host that rejects a command puts the whole context into an error
 * state, and the board's 2D kernels (in the main context) must not go with it.
 *
 * At board start a self-test draws a small picture (with a partial index update at an odd
 * offset and stride) and reads it back; if it is not exact (or comes out upside down and is not
 * exact the other way round either), the CPU conversion stays. vividusprobe shows which.
 *
 * 1.33: no rewrite of what an earlier draw may still be using (a Windows host's AMD OpenGL
 * driver waited in the draws' commands, work-list 8-bit test 0030): the vertex buffer is
 * written only when the size or the row order changes, and the palette goes into three
 * textures in turn.
 *
 * 1.34: ENV:Vividus/GpuClut 0 (vividus.library 1.26 reads it and passes it in the share) has the
 * CPU convert 8-bit screens even when the self-test passed (a Windows host with an AMD card
 * paid more for these draws than for the CPU conversion), at boot and while a screen is shown
 * (flush.c, clutSettingTick). The context and textures are set up and tested at start-up all
 * the same: the chip starts before ENV: can be read, and the setting can change later.
 */
#include "vgc.h"
#include <proto/exec.h>

#define CCMD_CREATE_OBJECT 1
#define CCMD_BIND_OBJECT 2
#define CCMD_DESTROY_OBJECT 3
#define CCMD_SET_VIEWPORT_STATE 4
#define CCMD_SET_FRAMEBUFFER_STATE 5
#define CCMD_SET_VERTEX_BUFFERS 6
#define CCMD_DRAW_VBO 8
#define CCMD_RESOURCE_INLINE_WRITE 9
#define CCMD_SET_SAMPLER_VIEWS 10
#define CCMD_BIND_SAMPLER_STATES 18
#define CCMD_BIND_SHADER 31
#define OBJ_BLEND 1
#define OBJ_RASTERIZER 2
#define OBJ_DSA 3
#define OBJ_SHADER 4
#define OBJ_VE 5
#define OBJ_SAMPLER_VIEW 6
#define OBJ_SAMPLER_STATE 7
#define OBJ_SURFACE 8
#define SHADER_VERTEX 0
#define SHADER_FRAGMENT 1
#define PIPE_BUFFER 0
#define PRIM_TRIANGLES 4
#define FMT_R32G32B32A32_FLOAT 31
#define BIND_VERTEX_BUFFER (1 << 4)
#define VCMD(cmd, obj, len) (((uint32)(len) << 16) | ((uint32)(obj) << 8) | (uint32)(cmd))

/* object handles in the clut context: fixed state, and per screen a surface (the scanout) and a
   sampler view (its index texture) in one of two sets (a new screen's set is made before the
   old one goes); set 2 is the self-test's */
#define H_VS 1
#define H_FS 2
#define H_BLEND 3
#define H_DSA 4
#define H_RAST 5
#define H_RAST_SC 12 /* 1.38: the same with the scissor on (an update's box only) */
#define H_VE 6
#define H_SAMP 7
#define H_PALVIEW(i) (8 + (i)) /* 1.33: one per palette texture (8-10) */
#define CLUT_PALS 3
#define H_SURF(set) (16 + 2 * (set))
#define H_VIEW(set) (17 + 2 * (set))
#define CLUT_CMD_WORDS 512
#define VB_BYTES (6 * 8 * 4) /* six vertices: position, then texture coordinates in pixels */

#define F_ONE 0x3F800000u
#define F_MONE 0xBF800000u
#define F_HALF 0x3F000000u

static const char vsPass[] = "VERT\n"
                             "DCL IN[0]\n"
                             "DCL IN[1]\n"
                             "DCL OUT[0], POSITION\n"
                             "DCL OUT[1], GENERIC[0]\n"
                             "MOV OUT[0], IN[0]\n"
                             "MOV OUT[1], IN[1]\n"
                             "END\n";

/* IN[0].xy: the pixel's centre in screen pixels (x + 0.5, y + 0.5): the index texel at the
   truncated position, then the palette's texel at the index (an R8_UNORM texel is index / 255) */
static const char fsClut[] = "FRAG\n"
                             "DCL IN[0], GENERIC[0], LINEAR\n"
                             "DCL OUT[0], COLOR\n"
                             "DCL SAMP[0]\n"
                             "DCL SAMP[1]\n"
                             "DCL SVIEW[0], 2D, FLOAT\n"
                             "DCL SVIEW[1], 2D, FLOAT\n"
                             "DCL TEMP[0..1]\n"
                             "IMM[0] FLT32 {255.0000, 0.5000, 0.0000, 0.0000}\n"
                             "IMM[1] INT32 {0, 0, 0, 0}\n"
                             "F2I TEMP[0].xy, IN[0].xyyy\n"
                             "MOV TEMP[0].zw, IMM[1].xxxx\n"
                             "TXF TEMP[1], TEMP[0], SAMP[0], 2D\n"
                             "MAD TEMP[1].x, TEMP[1].xxxx, IMM[0].xxxx, IMM[0].yyyy\n"
                             "F2I TEMP[0].x, TEMP[1].xxxx\n"
                             "MOV TEMP[0].yzw, IMM[1].xxxx\n"
                             "TXF OUT[0], TEMP[0], SAMP[1], 2D\n"
                             "END\n";

struct Stream {
    uint32 *w;
    uint32 n, max;
};
static void put(struct Stream *s, uint32 v) {
    if (s->n < s->max) {
        s->w[s->n] = __builtin_bswap32(v); /* little-endian words */
    }
    s->n++;
}

/* n (< 2^24) as a float's bits, and n / 2 (no floating point in the driver) */
static uint32 fU(uint32 n) {
    if (n == 0) {
        return 0;
    }
    uint32 e = 31 - __builtin_clz(n);
    uint32 m = e > 23 ? n >> (e - 23) : n << (23 - e);
    return (e + 127) << 23 | (m & 0x7FFFFF);
}
static uint32 fHalf(uint32 n) { return n ? fU(n) - (1u << 23) : 0; }

static void putShader(struct Stream *s, uint32 handle, uint32 type, const char *text, uint32 len) {
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SHADER, 5 + (len + 3) / 4));
    put(s, handle);
    put(s, type);
    put(s, len);
    put(s, 1024); /* token budget */
    put(s, 0);    /* no stream output */
    for (uint32 i = 0; i < len; i += 4) {
        uint32 v = 0;
        for (uint32 b = 0; b < 4 && i + b < len; b++) {
            v |= (uint32)(uint8)text[i + b] << (8 * b);
        }
        put(s, v);
    }
}

/* the fixed objects: shaders, blending off, depth/stencil off, rasterizer, two vec4 vertex
   attributes, nearest sampling clamped to the edge, the palette textures' views */
static void putState(struct VGC *v, struct Stream *s) {
    putShader(s, H_VS, SHADER_VERTEX, vsPass, sizeof(vsPass)); /* with the NUL */
    putShader(s, H_FS, SHADER_FRAGMENT, fsClut, sizeof(fsClut));
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_BLEND, 11));
    put(s, H_BLEND);
    put(s, 0);
    put(s, 0);
    for (int i = 0; i < 8; i++) {
        put(s, 0xFu << 27); /* colour mask: all channels */
    }
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_DSA, 5));
    put(s, H_DSA);
    for (int i = 0; i < 4; i++) {
        put(s, 0);
    }
    for (int sc = 0; sc < 2; sc++) { /* 1.38: H_RAST_SC also cuts to the scissor (bit 14) */
        put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_RASTERIZER, 9));
        put(s, sc ? H_RAST_SC : H_RAST);
        put(s, (1u << 1) | (1u << 29) | (sc ? 1u << 14 : 0)); /* depth clip, half-pixel centres; no culling */
        put(s, F_ONE);                                      /* point size */
        put(s, 0);
        put(s, 0);
        put(s, F_ONE); /* line width */
        put(s, 0);
        put(s, 0);
        put(s, 0);
    }
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_VE, 9));
    put(s, H_VE);
    put(s, 0);
    put(s, 0);
    put(s, 0);
    put(s, FMT_R32G32B32A32_FLOAT);
    put(s, 16);
    put(s, 0);
    put(s, 0);
    put(s, FMT_R32G32B32A32_FLOAT);
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_STATE, 9));
    put(s, H_SAMP);
    put(s, 2 | (2 << 3) | (2 << 6) | (2 << 11)); /* clamp to edge, nearest, no mipmaps */
    for (int i = 0; i < 7; i++) {
        put(s, 0);
    }
    for (uint32 i = 0; i < CLUT_PALS; i++) {
        put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6));
        put(s, H_PALVIEW(i));
        put(s, v->clutPal[i]);
        put(s, VIRGL_FORMAT_B8G8R8X8_UNORM | (PIPE_TEXTURE_2D << 24));
        put(s, 0);
        put(s, 0);
        put(s, 0 | (1 << 3) | (2 << 6) | (3 << 9)); /* swizzle r g b a */
    }
}

/* a screen's surface (scanout) and index view in object set set */
static void putSet(struct Stream *s, uint32 set, uint32 scan, uint32 idx) {
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SURFACE, 5));
    put(s, H_SURF(set));
    put(s, scan);
    put(s, VIRGL_FORMAT_B8G8R8X8_UNORM);
    put(s, 0);
    put(s, 0);
    put(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6));
    put(s, H_VIEW(set));
    put(s, idx);
    put(s, VIRGL_FORMAT_R8_UNORM | (PIPE_TEXTURE_2D << 24));
    put(s, 0);
    put(s, 0);
    put(s, 0 | (1 << 3) | (2 << 6) | (3 << 9));
}

static void putUnset(struct Stream *s, uint32 set) {
    put(s, VCMD(CCMD_DESTROY_OBJECT, OBJ_SURFACE, 1)); /* length 1 (2 puts the context in error) */
    put(s, H_SURF(set));
    put(s, VCMD(CCMD_DESTROY_OBJECT, OBJ_SAMPLER_VIEW, 1));
    put(s, H_VIEW(set));
}

/* the vertex buffer's six vertices for a w x h target (1.33: own function, sent only when
   they change) */
static void putVertices(struct VGC *v, struct Stream *s, uint32 w, uint32 h) {
    uint32 t0 = v->clutFlip ? fU(h) : 0, t1 = v->clutFlip ? 0 : fU(h), fw = fU(w);
    const uint32 vx[6][4] = {{F_MONE, F_ONE, 0, t0}, {F_ONE, F_ONE, fw, t0},   {F_MONE, F_MONE, 0, t1},
                             {F_MONE, F_MONE, 0, t1}, {F_ONE, F_ONE, fw, t0}, {F_ONE, F_MONE, fw, t1}};
    put(s, VCMD(CCMD_RESOURCE_INLINE_WRITE, 0, 11 + VB_BYTES / 4));
    put(s, v->clutVb);
    put(s, 0); /* level */
    put(s, 0); /* usage */
    put(s, 0); /* stride */
    put(s, 0); /* layer stride */
    put(s, 0); /* x */
    put(s, 0);
    put(s, 0);
    put(s, VB_BYTES); /* w */
    put(s, 1);
    put(s, 1);
    for (int i = 0; i < 6; i++) {
        put(s, vx[i][0]);
        put(s, vx[i][1]);
        put(s, 0);
        put(s, F_ONE);
        put(s, vx[i][2]);
        put(s, vx[i][3]);
        put(s, 0);
        put(s, F_ONE);
    }
    v->clutVbW = w;
    v->clutVbH = h;
    v->clutVbFlip = v->clutFlip;
}

/* The whole w x h target of set from its index texture and the palette. The viewport's negative
   y scale puts clip-space y = +1 at row 0 (as vividustest's textured quad, exact); texture
   coordinates are pixels, so each fragment gets its own texel's centre. flip: rows the other
   way round (a host whose rows came out upside down in the self-test). */
/* box (1.38): draw only that part of the screen (the rest of the scanout stays); NULL: all of it */
static void putDraw(struct VGC *v, struct Stream *s, uint32 set, uint32 w, uint32 h, const struct VGPUBox *box) {
    put(s, VCMD(CCMD_SET_FRAMEBUFFER_STATE, 0, 3));
    put(s, 1);
    put(s, 0);
    put(s, H_SURF(set));
    put(s, VCMD(CCMD_BIND_OBJECT, OBJ_BLEND, 1));
    put(s, H_BLEND);
    put(s, VCMD(CCMD_BIND_OBJECT, OBJ_DSA, 1));
    put(s, H_DSA);
    put(s, VCMD(CCMD_BIND_OBJECT, OBJ_RASTERIZER, 1));
    put(s, box ? H_RAST_SC : H_RAST);
    if (box) { /* framebuffer rows run as the screen's (the canary's readback relies on it too) */
        put(s, VCMD(15 /* SET_SCISSOR_STATE */, 0, 3));
        put(s, 0);
        put(s, box->x | box->y << 16);
        put(s, (box->x + box->w) | (box->y + box->h) << 16);
    }
    put(s, VCMD(CCMD_BIND_OBJECT, OBJ_VE, 1));
    put(s, H_VE);
    put(s, VCMD(CCMD_BIND_SHADER, 0, 2));
    put(s, H_VS);
    put(s, SHADER_VERTEX);
    put(s, VCMD(CCMD_BIND_SHADER, 0, 2));
    put(s, H_FS);
    put(s, SHADER_FRAGMENT);
    put(s, VCMD(CCMD_SET_VIEWPORT_STATE, 0, 7));
    put(s, 0);
    put(s, fHalf(w));
    put(s, fHalf(h) | 0x80000000u);
    put(s, F_HALF);
    put(s, fHalf(w));
    put(s, fHalf(h));
    put(s, F_HALF);
    put(s, VCMD(CCMD_SET_SAMPLER_VIEWS, 0, 4));
    put(s, SHADER_FRAGMENT);
    put(s, 0);
    put(s, H_VIEW(set));
    put(s, H_PALVIEW(v->clutPalCur));
    put(s, VCMD(CCMD_BIND_SAMPLER_STATES, 0, 4));
    put(s, SHADER_FRAGMENT);
    put(s, 0);
    put(s, H_SAMP);
    put(s, H_SAMP);
    /* two triangles over the target: top left, top right, bottom left; bottom left, top right,
       bottom right. 1.33: written only when they change (submit forgets them if it fails). */
    if (v->clutVbW != w || v->clutVbH != h || v->clutVbFlip != v->clutFlip) {
        putVertices(v, s, w, h);
    }
    put(s, VCMD(CCMD_SET_VERTEX_BUFFERS, 0, 3));
    put(s, 32);
    put(s, 0);
    put(s, v->clutVb);
    put(s, VCMD(CCMD_DRAW_VBO, 0, 12));
    put(s, 0); /* start */
    put(s, 6); /* count */
    put(s, PRIM_TRIANGLES);
    put(s, 0); /* not indexed */
    put(s, 1); /* instances */
    put(s, 0);
    put(s, 0);
    put(s, 0);
    put(s, 0);
    put(s, 0);
    put(s, 5); /* max index */
    put(s, 0);
}

static int submit(struct VGC *v, struct Stream *s, uint64 *fence) {
    uint64 f = 0;
    if (s->n > s->max || v->IVGPU->Submit(v->session, v->clutCtx, s->w, s->n, NULL, 0, &f) != VGPU_OK) {
        v->clutVbW = 0; /* the vertices it may have carried: send them again */
        return 0;
    }
    if (fence) {
        *fence = f;
    }
    return 1;
}

/* the palette, when it changed since the last upload, into the next of the palette textures
   (1.33: not the one the last draws use); the draws after it use that one */
static int32 palette(struct VGC *v) {
    uint32 serial = v->paletteSerial;
    if (serial == v->clutPalSeen && v->clutPalValid) {
        return VGPU_OK;
    }
    uint32 next = v->clutPalCur + 1 < CLUT_PALS ? v->clutPalCur + 1 : 0;
    struct ExecIFace *IExec = v->IExec;
    IExec->MutexObtain(v->stateLock);
    serial = v->paletteSerial;
    memcpy(v->clutPalBuf + 256 * next, v->palette, 1024); /* B,G,R,X per entry = the texture's bytes */
    IExec->MutexRelease(v->stateLock);
    struct VGPUBox box = {0, 0, 0, 256, 1, 1};
    int32 rc = v->IVGPU->TransferToHost(v->session, v->clutCtx, v->clutPal[next], &box, 0, 1024, 0, 0);
    VGC_COUNT(22);
    if (rc == VGPU_OK) {
        v->clutPalCur = next;
        v->clutPalSeen = serial;
        v->clutPalValid = 1;
    }
    return rc;
}

/* self-test picture: index patterns before and after a partial update, palette entries */
#define TW 61
#define TH 7
#define TBPR 72
static uint8 patA(uint32 x, uint32 y) { return (uint8)(x * 5 + y * 61 + 3); }
static uint8 patB(uint32 x, uint32 y) { return (uint8)(x * 11 + y * 29 + 128); }
static uint8 patC(uint32 x, uint32 y) { return (uint8)(x * 3 + y * 7 + 17); } /* 1.38: the scissor test's new indices (inside and outside the box) */
static uint32 palTest(uint32 i) { return (i << 24) | (((i * 7 + 13) & 255) << 16) | ((255 - i) << 8) | 0xFF; }
static int inBox(uint32 x, uint32 y) { return x >= 5 && x < 41 && y >= 2 && y < 6; }

/* the test target's pixels as expected: 0 wrong, else how many are wrong (flip: upside down) */
/* in (1.38): the pattern expected inside the box (patB, or patC for the scissor test) */
static uint32 testWrongIn(const uint8 *px, int flip, uint8 (*in)(uint32, uint32)) {
    uint32 bad = 0;
    for (uint32 y = 0; y < TH; y++) {
        uint32 sy = flip ? TH - 1 - y : y;
        for (uint32 x = 0; x < TW; x++) {
            uint32 c = palTest(inBox(x, sy) ? in(x, sy) : patA(x, sy));
            const uint8 *p = px + 4 * (y * TW + x);
            bad += p[0] != (uint8)(c >> 24) || p[1] != (uint8)(c >> 16) || p[2] != (uint8)(c >> 8);
        }
    }
    return bad;
}
static uint32 testWrong(const uint8 *px, int flip) { return testWrongIn(px, flip, patB); }

static void clutOff(struct VGC *v, uint32 why, const char *what, uint32 n) {
    v->clutWhy = why;
    v->IExec->DebugPrintF("[vividus.chip] 8-bit screens converted by the CPU: %s (%ld)\n", what, n);
}

/* At board start: the context, the palette texture, the vertex buffer, the fixed objects and the
   self-test. clutOn when it passed. */
void vgc_ClutInit(struct VGC *v) {
    struct ExecIFace *IExec = v->IExec;
    v->clutWhy = VGPU_WHY_TESTFAILED;
#ifdef VGC_NOCLUTGPU
    clutOff(v, VGPU_WHY_SETTING, "built without it", 0);
    return;
#endif
    v->clutCmd = IExec->AllocVecTags(CLUT_CMD_WORDS * 4, AVT_Type, MEMF_SHARED, TAG_DONE);
    v->clutPalBuf = IExec->AllocVecTags(CLUT_PALS * 1024, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE,
                                        AVT_Alignment, 1024, AVT_ClearWithValue, 0, TAG_DONE);
    v->clutPalCur = 0; /* the self-test's palette is the first texture's */
    v->clutVbW = 0;
    uint8 *tIdx = IExec->AllocVecTags(4096, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE,
                                      AVT_Alignment, 4096, AVT_ClearWithValue, 0, TAG_DONE);
    uint32 tIdxRes = 0, tRt = 0;
    if (!v->clutCmd || !v->clutPalBuf || !tIdx) {
        clutOff(v, VGPU_WHY_NOMEM, "out of memory", 0);
        goto fail;
    }
#ifdef VGC_CLUTMAINCTX
    /* test build: the board's own context instead of one of its own (object handles 1-21 here,
       the board's kernels use 0x7001-0x7003 and bind compute state only) */
    v->clutCtx = v->ctx;
#else
    if (v->IVGPU->CreateContext(v->session, "vividus.chip clut", &v->clutCtx) != VGPU_OK) {
        v->clutCtx = 0;
        clutOff(v, VGPU_WHY_SETUPFAILED, "no context", 0);
        goto fail;
    }
#endif
    struct VGPUStatus st0, st1;
    memset(&st0, 0, sizeof(st0));
    memset(&st1, 0, sizeof(st1));
    st0.structSize = st1.structSize = sizeof(st0);
    v->IVGPU->GetStatus(&st0);
    struct VGPUResourceParams p;
    memset(&p, 0, sizeof(p));
    p.target = PIPE_TEXTURE_2D;
    p.format = VIRGL_FORMAT_B8G8R8X8_UNORM;
    p.bind = VIRGL_BIND_SAMPLER_VIEW;
    p.width = 256;
    p.height = 1;
    p.depth = 1;
    p.arraySize = 1;
    for (uint32 i = 0; i < CLUT_PALS; i++) {
        if (v->IVGPU->CreateResourceOn(v->session, v->clutCtx, &p, v->clutPalBuf + 256 * i, 1024, &v->clutPal[i]) != VGPU_OK) {
            v->clutPal[i] = 0;
            clutOff(v, VGPU_WHY_SETUPFAILED, "no palette texture", i);
            goto fail;
        }
    }
    memset(&p, 0, sizeof(p));
    p.target = PIPE_BUFFER;
    p.format = VIRGL_FORMAT_R8_UNORM;
    p.bind = BIND_VERTEX_BUFFER;
    p.width = VB_BYTES;
    p.height = 1;
    p.depth = 1;
    p.arraySize = 1;
    if (v->IVGPU->CreateResource(v->session, v->clutCtx, &p, &v->clutVb) != VGPU_OK) {
        v->clutVb = 0;
        clutOff(v, VGPU_WHY_SETUPFAILED, "no vertex buffer", 0);
        goto fail;
    }
    /* the test's index texture (stride TBPR, in tIdx) and its target (library backing, read back) */
    memset(&p, 0, sizeof(p));
    p.target = PIPE_TEXTURE_2D;
    p.format = VIRGL_FORMAT_R8_UNORM;
    p.bind = VIRGL_BIND_SAMPLER_VIEW;
    p.width = TW;
    p.height = TH;
    p.depth = 1;
    p.arraySize = 1;
    int ok = v->IVGPU->CreateResourceOn(v->session, v->clutCtx, &p, tIdx, (TH - 1) * TBPR + TW, &tIdxRes) == VGPU_OK;
    p.format = VIRGL_FORMAT_B8G8R8X8_UNORM;
    p.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
    p.size = TW * TH * 4;
    ok = ok && v->IVGPU->CreateResource(v->session, v->clutCtx, &p, &tRt) == VGPU_OK;
    if (!ok) {
        clutOff(v, VGPU_WHY_SETUPFAILED, "no test textures", 0);
        goto fail;
    }
    for (uint32 i = 0; i < 256; i++) {
        v->clutPalBuf[i] = palTest(i);
    }
    struct VGPUBox pb = {0, 0, 0, 256, 1, 1};
    for (uint32 y = 0; y < TH; y++) {
        for (uint32 x = 0; x < TW; x++) {
            tIdx[y * TBPR + x] = patA(x, y);
        }
    }
    struct VGPUBox all = {0, 0, 0, TW, TH, 1}, part = {5, 2, 0, 36, 4, 1};
    ok = v->IVGPU->TransferToHost(v->session, v->clutCtx, v->clutPal[0], &pb, 0, 1024, 0, 0) == VGPU_OK &&
         v->IVGPU->TransferToHost(v->session, v->clutCtx, tIdxRes, &all, 0, TBPR, 0, 0) == VGPU_OK;
    for (uint32 y = 0; y < TH; y++) {
        for (uint32 x = 0; x < TW; x++) {
            if (inBox(x, y)) {
                tIdx[y * TBPR + x] = patB(x, y);
            }
        }
    }
    ok = ok && v->IVGPU->TransferToHost(v->session, v->clutCtx, tIdxRes, &part, 0, TBPR, 0, 2 * TBPR + 5) == VGPU_OK;
    struct Stream s = {v->clutCmd, 0, CLUT_CMD_WORDS};
    putState(v, &s);
    putSet(&s, 2, tRt, tIdxRes);
    putDraw(v, &s, 2, TW, TH, NULL);
    uint64 fence = 0;
    uint8 *px = v->IVGPU->MapResource(v->session, tRt);
    uint32 bad = TW * TH, badFlip = TW * TH;
    if (ok && px) {
        memset(px, 0x55, TW * TH * 4);
    }
    ok = ok && px && submit(v, &s, &fence) && v->IVGPU->WaitFence(v->session, fence, 2000) == VGPU_OK &&
         v->IVGPU->TransferFromHost(v->session, v->clutCtx, tRt, &all, 0, TW * 4, 0, 0) == VGPU_OK &&
         v->IVGPU->Wait(v->session, tRt, 2000) == VGPU_OK;
    if (ok) {
        bad = testWrong(px, 0);
        badFlip = testWrong(px, 1);
    }
    if (ok && bad && badFlip == 0) {
        /* the host's rows came out the other way round: draw with flipped texture rows, check again */
        v->clutFlip = 1;
        s.n = 0;
        putDraw(v, &s, 2, TW, TH, NULL);
        memset(px, 0x55, TW * TH * 4);
        ok = submit(v, &s, &fence) && v->IVGPU->WaitFence(v->session, fence, 2000) == VGPU_OK &&
             v->IVGPU->TransferFromHost(v->session, v->clutCtx, tRt, &all, 0, TW * 4, 0, 0) == VGPU_OK &&
             v->IVGPU->Wait(v->session, tRt, 2000) == VGPU_OK;
        bad = ok ? testWrong(px, 0) : TW * TH;
    }
    /* 1.38: an update's box drawn alone (vgc_ClutUpdate, the scissor): every index changes, but
       only the box may be drawn: new colours inside (patC, which differs from patB at every box
       pixel), the old ones outside (patA). Wrong (a host whose scissor rows run the other way, or
       that drops the draw): updates draw the whole screen, as before */
    v->clutScissor = 0;
    if (ok && bad == 0) {
        for (uint32 y = 0; y < TH; y++) {
            for (uint32 x = 0; x < TW; x++) {
                tIdx[y * TBPR + x] = patC(x, y);
            }
        }
        memset(px, 0x55, TW * TH * 4);
        s.n = 0;
        putDraw(v, &s, 2, TW, TH, &part);
        int sok = v->IVGPU->TransferToHost(v->session, v->clutCtx, tIdxRes, &all, 0, TBPR, 0, 0) == VGPU_OK &&
                  submit(v, &s, &fence) && v->IVGPU->WaitFence(v->session, fence, 2000) == VGPU_OK &&
                  v->IVGPU->TransferFromHost(v->session, v->clutCtx, tRt, &all, 0, TW * 4, 0, 0) == VGPU_OK &&
                  v->IVGPU->Wait(v->session, tRt, 2000) == VGPU_OK;
        uint32 sbad = sok ? testWrongIn(px, 0, patC) : TW * TH;
        v->clutScissor = sok && sbad == 0;
        IExec->DebugPrintF("[vividus.chip] 8-bit updates draw %s (self-test: %ld pixels wrong)\n",
                           v->clutScissor ? "their box only" : "the whole screen", sbad);
    }
    v->IVGPU->GetStatus(&st1);
    s.n = 0;
    putUnset(&s, 2);
    submit(v, &s, NULL);
    v->IVGPU->DestroyResource(v->session, tRt);
    v->IVGPU->DestroyResource(v->session, tIdxRes);
    tRt = tIdxRes = 0;
    if (!ok || bad || st1.hostErrors != st0.hostErrors) {
        clutOff(v, ok ? VGPU_WHY_TESTWRONG : VGPU_WHY_TESTFAILED,
                !ok ? "the self-test did not finish" : bad ? "the self-test's pixels are wrong" : "the host reported errors",
                ok ? (bad ? bad : st1.hostErrors - st0.hostErrors) : 0);
        goto fail;
    }
    v->clutPalValid = 0; /* the screen's palette next */
    v->clutOn = 1;
    v->clutWhy = VGPU_WHY_NONE;
    IExec->FreeVec(tIdx);
#ifdef VGC_CLUTMAINCTX
    IExec->DebugPrintF("[vividus.chip] 8-bit screens converted on the host GPU, in the board's context%s\n",
                       v->clutFlip ? " (rows flipped for this host)" : "");
#else
    IExec->DebugPrintF("[vividus.chip] 8-bit screens converted on the host GPU%s\n",
                       v->clutFlip ? " (rows flipped for this host)" : "");
#endif
    return;
fail:
    if (tRt) {
        v->IVGPU->DestroyResource(v->session, tRt);
    }
    if (tIdxRes) {
        v->IVGPU->DestroyResource(v->session, tIdxRes);
    }
    if (v->clutVb) {
        v->IVGPU->DestroyResource(v->session, v->clutVb);
        v->clutVb = 0;
    }
    for (uint32 i = 0; i < CLUT_PALS; i++) {
        if (v->clutPal[i]) {
            v->IVGPU->DestroyResource(v->session, v->clutPal[i]);
            v->clutPal[i] = 0;
        }
    }
#ifdef VGC_CLUTMAINCTX
    v->clutCtx = 0; /* the board's context stays */
#else
    if (v->clutCtx) {
        v->IVGPU->DestroyContext(v->session, v->clutCtx);
        v->clutCtx = 0;
    }
#endif
    if (tIdx) {
        IExec->FreeVec(tIdx);
    }
    if (v->clutPalBuf) {
        IExec->FreeVec(v->clutPalBuf);
        v->clutPalBuf = NULL;
    }
    if (v->clutCmd) {
        IExec->FreeVec(v->clutCmd);
        v->clutCmd = NULL;
    }
}

/* 1.37: a canary for the CLUT context for each newly seen 8-bit screen bitmap. A context the host stopped
   (any command it rejected) stays stopped for the boot, silently: an 8-bit screen froze until
   reboot (review 12-13, C M2). The first n pixels of the new scanout are copied into a small
   texture filled first with other colours, read back and compared with the colours the draw
   used: the palette copy it drew with (pal) and the screen's bytes as they were sent (snap). A
   screen whose first bytes changed since is not judged. 1: right; 0: wrong; -1: not judged. */
static int clutCanary(struct VGC *v, uint32 sc, const uint8 *src, const uint8 *snap, const uint32 *pal, uint32 n) {
    uint32 cr = 0;
    struct VGPUResourceParams p;
    memset(&p, 0, sizeof(p));
    p.target = PIPE_TEXTURE_2D;
    p.format = VIRGL_FORMAT_B8G8R8X8_UNORM;
    p.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
    p.width = 4;
    p.height = 1;
    p.depth = 1;
    p.arraySize = 1;
    p.size = 16;
    if (v->IVGPU->CreateResource(v->session, v->clutCtx, &p, &cr) != VGPU_OK) {
        return -1; /* no texture: not judged */
    }
    uint32 *px = v->IVGPU->MapResource(v->session, cr);
    uint32 want[4] = {0, 0, 0, 0};
    for (uint32 i = 0; i < n; i++) {
        want[i] = pal[snap[i]] & 0xFFFFFF00u; /* B, G, R; X as it comes */
    }
    struct Stream s = {v->clutCmd, 0, CLUT_CMD_WORDS};
    put(&s, VCMD(17 /* RESOURCE_COPY_REGION */, 0, 13));
    put(&s, cr);
    put(&s, 0);
    put(&s, 0);
    put(&s, 0);
    put(&s, 0);
    put(&s, sc);
    put(&s, 0);
    put(&s, 0);
    put(&s, 0);
    put(&s, 0);
    put(&s, n);
    put(&s, 1);
    put(&s, 1);
    uint64 fence = 0;
    struct VGPUBox box = {0, 0, 0, n, 1, 1};
    int ok = px != NULL;
    if (ok) { /* other colours first: a copy that does not happen must not pass */
        for (uint32 i = 0; i < 4; i++) {
            px[i] = ~want[i];
        }
        ok = v->IVGPU->TransferToHost(v->session, v->clutCtx, cr, &box, 0, 16, 0, 0) == VGPU_OK;
    }
    ok = ok && submit(v, &s, &fence) && v->IVGPU->WaitFence(v->session, fence, 2000) == VGPU_OK &&
         v->IVGPU->TransferFromHost(v->session, v->clutCtx, cr, &box, 0, 16, 0, 0) == VGPU_OK &&
         v->IVGPU->Wait(v->session, cr, 2000) == VGPU_OK;
    int right = ok ? 1 : -1; /* (a check that did not finish proves nothing) */
    for (uint32 i = 0; ok && i < n; i++) {
        if (src[i] != snap[i]) { /* drawn on meanwhile: not judged */
            right = -1;
            break;
        }
        if ((px[i] & 0xFFFFFF00u) != want[i]) {
            right = 0;
        }
    }
    v->IVGPU->DestroyResource(v->session, cr);
    return right;
}

/* A new scanout for the 8-bit screen at src (w x h, bpr bytes a row), drawn on the host from
   the screen's bytes, not yet shown: *scan the scanout, *idx its index texture, *set its object
   set. FALSE: not made (the CPU converts this screen). Flush task. */
BOOL vgc_ClutScanout(struct VGC *v, uint8 *src, uint8 *base, uint32 w, uint32 h, uint32 bpr, uint32 *scan, uint32 *idx,
                     uint32 *set) {
    if (!v->clutOn) {
        return FALSE;
    }
    struct VGPUResourceParams p;
    memset(&p, 0, sizeof(p));
    p.target = PIPE_TEXTURE_2D;
    p.format = VIRGL_FORMAT_B8G8R8X8_UNORM;
    p.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_SCANOUT;
    p.width = w;
    p.height = h;
    p.depth = 1;
    p.arraySize = 1;
    uint32 sc = 0, ix = 0, ns = v->clutIdx ? v->clutSet ^ 1 : 0;
    if (v->IVGPU->CreateResource(v->session, v->clutCtx, &p, &sc) != VGPU_OK) {
        return FALSE;
    }
    p.format = VIRGL_FORMAT_R8_UNORM;
    p.bind = VIRGL_BIND_SAMPLER_VIEW;
    if (v->IVGPU->CreateResourceOn(v->session, v->clutCtx, &p, src, (h - 1) * bpr + w, &ix) != VGPU_OK) {
        v->IVGPU->DestroyResource(v->session, sc);
        return FALSE;
    }
    vgc_GpuWait(v); /* the host reads the screen's bytes */
    struct VGPUBox box = {0, 0, 0, w, h, 1};
    struct Stream s = {v->clutCmd, 0, CLUT_CMD_WORDS};
    /* the palette first: the draw names the palette texture it went into (1.33) */
    uint8 snap[4];
    uint32 n = w < 4 ? w : 4;
    int ok = palette(v) == VGPU_OK;
    memcpy(snap, src, n); /* 1.37: the bytes as sent (clutCanary) */
    ok = ok && v->IVGPU->TransferToHost(v->session, v->clutCtx, ix, &box, 0, bpr, 0, 0) == VGPU_OK;
    if (ok) {
        putSet(&s, ns, sc, ix);
        putDraw(v, &s, ns, w, h, NULL);
        ok = submit(v, &s, NULL);
        v->clutPalDrawn[ns] = ok ? v->clutPalCur + 1 : 0; /* 1.38 (vgc_ClutUpdate) */
    }
    /* 1.37: checked for each newly seen screen bitmap, by its base (flips between the last few,
       panning and drags rebuild without it); after two not judged in a row it counts */
    uint32 key[3] = {(uint32)base, w, h};
    int seen = 0;
    for (int i = 0; i < 3 && !seen; i++) {
        seen = v->clutSeen[i][0] == key[0] && v->clutSeen[i][1] == key[1] && v->clutSeen[i][2] == key[2];
    }
    if (ok && !seen) {
        int c = clutCanary(v, sc, src, snap, v->clutPalBuf + 256 * v->clutPalCur, n);
        v->clutTries = c < 0 ? v->clutTries + 1 : 0; /* not judged in a row, whatever the bitmap */
        if (c == 0) {
            ok = 0; /* the CPU converts 8-bit screens from now on */
            v->clutOn = 0;
            clutOff(v, VGPU_WHY_TESTWRONG, "a new screen's first pixels are wrong (the host stopped the context?)", 0);
            vgc_ShareInfo(v);
        } else if (c > 0 || v->clutTries >= 2) {
            v->clutSeen[v->clutNext][0] = key[0];
            v->clutSeen[v->clutNext][1] = key[1];
            v->clutSeen[v->clutNext][2] = key[2];
            v->clutNext = (v->clutNext + 1) % 3;
        }
    }
    if (!ok) {
        s.n = 0;
        putUnset(&s, ns);
        submit(v, &s, NULL);
        v->IVGPU->DestroyResource(v->session, ix);
        v->IVGPU->DestroyResource(v->session, sc);
        return FALSE;
    }
    *scan = sc;
    *idx = ix;
    *set = ns;
    return TRUE;
}

/* the objects and index texture of a screen made by vgc_ClutScanout (the scanout is the
   caller's) */
void vgc_ClutForget(struct VGC *v, uint32 idx, uint32 set) {
    struct Stream s = {v->clutCmd, 0, CLUT_CMD_WORDS};
    putUnset(&s, set);
    submit(v, &s, NULL);
    v->IVGPU->DestroyResource(v->session, idx);
}

/* One update of the shown 8-bit screen: the palette when it changed, the box's indices (box
   NULL: none, a palette change only), and the draw. Its notifies go with the flush that
   follows (library 1.25: the flush task's requests). */
int32 vgc_ClutUpdate(struct VGC *v, const struct VGPUBox *box) {
    int32 rc = palette(v);
    /* 1.38: an index change alone redraws only its box (each pointer move drew the whole screen,
       two textures at 1920x1080; review 12-13, D M5): only while this screen was last drawn whole
       with the palette now current (a palette change, or an earlier update that failed after its
       upload, draws the whole screen); no box: the whole screen */
    const struct VGPUBox *drawBox =
        v->clutScissor && box && v->clutPalDrawn[v->clutSet] == v->clutPalCur + 1 ? box : NULL;
    if (rc == VGPU_OK && box) {
        rc = v->IVGPU->TransferToHost(v->session, v->clutCtx, v->clutIdx, box, 0, v->scanBpr, 0,
                                      box->y * v->scanBpr + box->x);
    }
    if (rc == VGPU_OK) {
        struct Stream s = {v->clutCmd, 0, CLUT_CMD_WORDS};
        putDraw(v, &s, v->clutSet, v->scanW, v->scanH, drawBox);
        rc = submit(v, &s, NULL) ? VGPU_OK : VGPU_ERR_NOMEM;
        if (rc == VGPU_OK && drawBox == NULL) {
            v->clutPalDrawn[v->clutSet] = v->clutPalCur + 1;
        }
    }
    return rc;
}
