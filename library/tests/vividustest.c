/*
 * vividustest: tests for vividus.library, one command per milestone.
 *
 *   vividustest status            library and device state
 *   vividustest caps              parameters and capability sets (D1)
 *   vividustest clear             context, 64x64 render target, virgl clear, readback (D1)
 *   vividustest tri               triangle with shaders + vertex buffer, readback checked (D1)
 *   vividustest stress [n]        n fenced submits + transfers in flight, timed (D3)
 *   vividustest tex [size]        texture upload (scatter-gather backing), indexed textured quad,
 *                              readback compared texel by texel (D4)
 *   vividustest leak              session closed with objects still alive: library must free them (D5)
 *   vividustest hold              leaves a context and resources on the host and exits without closing
 *                              (for the warm-reboot takeover test, D2)
 *   vividustest present [frames]  spinning triangle in a window via PresentToRastPort, timed (D6)
 *   vividustest presentprof [n [w h]]  time of each step of presenting a frame (w x h window,
 *                              default 320 x 240), in microseconds
 *   vividustest presentasync [frames]  as present, with PresentToRastPortAsync (1.3); the last
 *                              picture is checked in the window after PresentFinish
 *   vividustest clutcheck         a known picture presented to 8-bit screens: to an own one with a known
 *                              palette (every pen compared, also after a palette change and under
 *                              another window), and to the Workbench when it has 8 bits (the colours
 *                              compared, and its pens free again at the session's end) (1.36)
 *   vividustest asyncclose [n]    n rounds: a window, one asynchronous present, the window closed
 *                              at once (the picture may still be in flight), then PresentFinish
 *
 * Exit code 0 = PASS. Command streams are built little-endian (the host's order) with
 * private/virgl_stream.h's vsPut (shared with the library and the chip); W() for single words.
 */
#include <exec/types.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <intuition/intuition.h>
#include <graphics/gfx.h>
#include <graphics/layers.h>
#include <graphics/modeid.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/timer.h>
#include <proto/layers.h>
#include <devices/timer.h>
#include <proto/vividus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <private/virgl_stream.h> /* the virgl command stream, shared with the library and the chip */

static const char verstag[] __attribute__((used)) = "\0$VER: vividustest 1.1 (02.01.2027)\0";

struct Library *VividusBase;
struct VividusIFace *IVividus;
struct Library *IntuitionBase, *GfxBase;
struct IntuitionIFace *IIntuition;
struct GraphicsIFace *IGraphics;

static struct VGPUSession *S;
static uint32 CTX;

/* ---- stream building -------------------------------------------------------------------- */

#define W(x) __builtin_bswap32((uint32)(x)) /* a little-endian word */
static uint32 fbits(float f) {
    uint32 u;
    memcpy(&u, &f, 4);
    return u;
}
#define FMT_B8G8R8A8 1
#define FMT_R32G32B32A32_FLOAT 31
#define FMT_R8_UNORM 64
#define BIND_RENDER_TARGET (1 << 1)
#define BIND_SAMPLER_VIEW (1 << 3)
#define BIND_VERTEX_BUFFER (1 << 4)
#define BIND_INDEX_BUFFER (1 << 5)
#define PIPE_BUFFER 0
#define PIPE_TEXTURE_2D 2
#define PIPE_TEXTURE_1D_ARRAY 6
#define PIPE_TEXTURE_2D_ARRAY 7
#define PRIM_TRIANGLES 4

static void putf(struct VStream *s, float f) { vsPut(s, fbits(f)); }
static void shader(struct VStream *s, uint32 handle, uint32 type, const char *text) {
    vsShader(s, handle, type, text, strlen(text) + 1, 256);
    vsPut(s, VCMD(CCMD_BIND_SHADER, 0, 2));
    vsPut(s, handle);
    vsPut(s, type);
}
/* sub-context, surface on rt, framebuffer */
static void begin(struct VStream *s, uint32 rt, uint32 fmt) {
    vsPut(s, VCMD(CCMD_CREATE_SUB_CTX, 0, 1));
    vsPut(s, 1);
    vsPut(s, VCMD(CCMD_SET_SUB_CTX, 0, 1));
    vsPut(s, 1);
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SURFACE, 5));
    vsPut(s, 1);
    vsPut(s, rt);
    vsPut(s, fmt);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, VCMD(CCMD_SET_FRAMEBUFFER_STATE, 0, 3));
    vsPut(s, 1);
    vsPut(s, 0);
    vsPut(s, 1);
}
static void clear(struct VStream *s, float r, float g, float b, float a) {
    vsPut(s, VCMD(CCMD_CLEAR, 0, 8));
    vsPut(s, 1 << 2);
    putf(s, r);
    putf(s, g);
    putf(s, b);
    putf(s, a);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
}
/* blend off, dsa off, rasterizer, two-attribute (vec4, vec4) vertex elements, viewport */
static void pipelineState(struct VStream *s, uint32 w, uint32 h) {
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_BLEND, 11));
    vsPut(s, 10);
    vsPut(s, 0);
    vsPut(s, 0);
    for (int i = 0; i < 8; i++) {
        vsPut(s, 0xFu << 27);
    }
    vsPut(s, VCMD(CCMD_BIND_OBJECT, OBJ_BLEND, 1));
    vsPut(s, 10);
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_DSA, 5));
    vsPut(s, 11);
    for (int i = 0; i < 4; i++) {
        vsPut(s, 0);
    }
    vsPut(s, VCMD(CCMD_BIND_OBJECT, OBJ_DSA, 1));
    vsPut(s, 11);
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_RASTERIZER, 9));
    vsPut(s, 12);
    vsPut(s, (1u << 1) | (1u << 29));
    putf(s, 1.0f);
    vsPut(s, 0);
    vsPut(s, 0);
    putf(s, 1.0f);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, VCMD(CCMD_BIND_OBJECT, OBJ_RASTERIZER, 1));
    vsPut(s, 12);
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_VE, 9));
    vsPut(s, 13);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, FMT_R32G32B32A32_FLOAT);
    vsPut(s, 16);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, FMT_R32G32B32A32_FLOAT);
    vsPut(s, VCMD(CCMD_BIND_OBJECT, OBJ_VE, 1));
    vsPut(s, 13);
    vsPut(s, VCMD(CCMD_SET_VIEWPORT_STATE, 0, 7));
    vsPut(s, 0);
    putf(s, w / 2.0f);
    putf(s, -(h / 2.0f));
    putf(s, 0.5f);
    putf(s, w / 2.0f);
    putf(s, h / 2.0f);
    putf(s, 0.5f);
}
static void inlineWrite(struct VStream *s, uint32 res, const void *data, uint32 bytes) {
    vsPut(s, VCMD(CCMD_RESOURCE_INLINE_WRITE, 0, 11 + (bytes + 3) / 4));
    vsPut(s, res);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, bytes);
    vsPut(s, 1);
    vsPut(s, 1);
    const uint32 *d = data;
    for (uint32 i = 0; i < (bytes + 3) / 4; i++, s->n++) {
        if (s->n < s->max) {
            s->w[s->n] = d[i]; /* already in host order */
        }
    }
}
static void draw(struct VStream *s, uint32 count, int indexed) {
    vsPut(s, VCMD(CCMD_DRAW_VBO, 0, 12));
    vsPut(s, 0);
    vsPut(s, count);
    vsPut(s, PRIM_TRIANGLES);
    vsPut(s, indexed);
    vsPut(s, 1);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, 0);
    vsPut(s, count - 1);
    vsPut(s, 0);
}

static const char *vsPass = "VERT\n"
                            "DCL IN[0]\n"
                            "DCL IN[1]\n"
                            "DCL OUT[0], POSITION\n"
                            "DCL OUT[1], GENERIC[0]\n"
                            "  0: MOV OUT[0], IN[0]\n"
                            "  1: MOV OUT[1], IN[1]\n"
                            "  2: END\n";
static const char *fsColour = "FRAG\n"
                              "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
                              "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
                              "DCL OUT[0], COLOR\n"
                              "  0: MOV OUT[0], IN[0]\n"
                              "  1: END\n";
static const char *fsTexture = "FRAG\n"
                               "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
                               "DCL OUT[0], COLOR\n"
                               "DCL SAMP[0]\n"
                               "DCL SVIEW[0], 2D, FLOAT\n"
                               "  0: TEX OUT[0], IN[0], SAMP[0], 2D\n"
                               "  1: END\n";

/* ---- helpers ---------------------------------------------------------------------------- */

static int check(const char *what, int32 rc) {
    if (rc != VGPU_OK) {
        struct VGPUStatus st = {sizeof(st)};
        IVividus->GetStatus(&st);
        printf("FAIL: %s: error %ld (last host error 0x%04lx)\n", what, (long)rc, (unsigned long)st.lastHostError);
        return 0;
    }
    return 1;
}

static uint32 rtCreate(uint32 w, uint32 h) {
    struct VGPUResourceParams p = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, w, h, 1, 1,
                                   0, 0, 0, w * h * 4};
    uint32 handle = 0;
    return check("CreateResource (render target)", IVividus->CreateResource(S, CTX, &p, &handle)) ? handle : 0;
}

static int submit(struct VStream *s, const uint32 *handles, uint32 nh, uint64 *fence) {
    if (s->n > s->max) {
        printf("FAIL: stream too long (%lu words)\n", (unsigned long)s->n);
        return 0;
    }
    return check("Submit", IVividus->Submit(S, CTX, s->w, s->n, handles, nh, fence));
}

static int readBack(uint32 res, uint32 w, uint32 h) {
    struct VGPUBox box = {0, 0, 0, w, h, 1};
    return check("TransferFromHost", IVividus->TransferFromHost(S, CTX, res, &box, 0, w * 4, 0, 0)) &&
           check("Wait", IVividus->Wait(S, res, 5000));
}

static uint32 ticks(void) {
    struct DateStamp ds;
    IDOS->DateStamp(&ds);
    return (uint32)ds.ds_Minute * 3000 + (uint32)ds.ds_Tick;
}

static int near3(const uint8 *bgra, int r, int g, int b, int tol) {
    return abs(bgra[2] - r) <= tol && abs(bgra[1] - g) <= tol && abs(bgra[0] - b) <= tol;
}

/* ---- tests ------------------------------------------------------------------------------ */

static int tStatus(void) {
    struct VGPUStatus st = {sizeof(st)};
    int32 rc = IVividus->GetStatus(&st);
    static const char *how[] = {"not started", "fresh start", "taken over from a live device", "reset first"};
    printf("device status 0x%02lx, %s, interrupt %lu, %s, %lu interrupts\n", (unsigned long)st.deviceStatus,
           how[st.started & 3], (unsigned long)st.irqNumber, st.pollMode ? "POLLING" : "interrupts on",
           (unsigned long)st.interrupts);
    printf("sessions %lu, contexts %lu, resources %lu, requests in flight %lu\n", (unsigned long)st.sessions,
           (unsigned long)st.contexts, (unsigned long)st.resources, (unsigned long)st.inFlight);
    printf("commands %lu, host errors %lu (last 0x%04lx), fences %llu sent / %llu done, leftovers removed %lu\n",
           (unsigned long)st.commands, (unsigned long)st.hostErrors, (unsigned long)st.lastHostError,
           (unsigned long long)st.lastFence, (unsigned long long)st.doneFence, (unsigned long)st.leftoversRemoved);
    return rc == VGPU_OK;
}

static int tCaps(void) {
    uint64 v = 0;
    static const char *names[] = {"?", "3D_FEATURES", "CAPSET_QUERY_FIX", "RESOURCE_BLOB", "HOST_VISIBLE",
                                  "CROSS_DEVICE", "CONTEXT_INIT", "SUPPORTED_CAPSET_IDS"};
    for (uint32 p = 1; p <= 7; p++) {
        IVividus->GetParam(S, p, &v);
        printf("param %-21s %llu\n", names[p], (unsigned long long)v);
    }
    int ok = 0;
    for (uint32 c = 1; c <= 2; c++) {
        uint8 buf[2048];
        uint32 size = 0;
        if (IVividus->GetCaps(S, c, c, buf, sizeof(buf), &size) == VGPU_OK) {
            uint32 glsl = __builtin_bswap32(*(uint32 *)(buf + 264));
            printf("capset %lu: %lu bytes, max_version %lu, glsl_level %lu\n", (unsigned long)c, (unsigned long)size,
                   (unsigned long)__builtin_bswap32(*(uint32 *)buf), (unsigned long)glsl);
            ok |= glsl >= 130;
            if (c == 2 && size >= 692) {
                /* fields Mesa's virgl driver decides with (struct virgl_caps_v2) */
                printf("capset 2: bset 0x%08lx (1-bit flags, little-endian bit order)\n",
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 260)));
                printf("capset 2: host_feature_check_version %lu, capability_bits 0x%08lx, capability_bits_v2 0x%08lx\n",
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 556)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 392)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 688)));
                uint32 bits = __builtin_bswap32(*(uint32 *)(buf + 392));
                printf("capset 2: compute shaders %s, invocations %lu, block %lux%lux%lu, shared memory %lu, "
                       "buffers %lu, images %lu\n",
                       (bits & (1u << 7)) ? "yes" : "no",
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 452)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 472)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 476)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 480)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 456)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 432)),
                       (unsigned long)__builtin_bswap32(*(uint32 *)(buf + 440)));
            }
        }
    }
    printf("%s\n", ok ? "PASS: capability sets read" : "FAIL: no virgl capability set");
    return ok;
}

static int tClear(void) {
    uint32 rt = rtCreate(64, 64), words[64];
    if (!rt) {
        return 0;
    }
    uint8 *px = IVividus->MapResource(S, rt);
    memset(px, 0xAA, 64 * 64 * 4);
    struct VStream s = {words, 0, 64};
    begin(&s, rt, FMT_B8G8R8A8);
    clear(&s, 1.0f, 0.4f, 0.2f, 1.0f);
    uint64 fence = 0;
    int ok = submit(&s, &rt, 1, &fence) && readBack(rt, 64, 64);
    uint32 good = 0;
    for (int i = 0; ok && i < 64 * 64; i++) {
        good += px[4 * i] == 0x33 && px[4 * i + 1] == 0x66 && px[4 * i + 2] == 0xFF && px[4 * i + 3] == 0xFF;
    }
    IVividus->DestroyResource(S, rt);
    printf("%lu of 4096 pixels right (fence %llu)\n%s\n", (unsigned long)good, (unsigned long long)fence,
           good == 4096 ? "PASS: clear read back through the library" : "FAIL");
    return good == 4096;
}

/* The triangle of the probe's stage 5, into a resource; vertices in vertex buffer vb. */
static uint32 vbCreate(uint32 bytes) {
    struct VGPUResourceParams p = {PIPE_BUFFER, FMT_R8_UNORM, BIND_VERTEX_BUFFER, bytes, 1, 1, 1, 0, 0, 0, bytes};
    uint32 h = 0;
    return check("CreateResource (vertex buffer)", IVividus->CreateResource(S, CTX, &p, &h)) ? h : 0;
}

static void triangleVertices(uint32 *v, float angle) {
    static const float base[3][8] = {{-0.8f, -0.8f, 0, 1, 1, 0, 0, 1}, {0.8f, -0.8f, 0, 1, 0, 1, 0, 1},
                                     {0.0f, 0.8f, 0, 1, 0, 0, 1, 1}};
    float c = cosf(angle), sn = sinf(angle);
    for (int i = 0; i < 3; i++) {
        float x = base[i][0], y = base[i][1];
        float out[8] = {x * c - y * sn, x * sn + y * c, 0, 1, base[i][4], base[i][5], base[i][6], 1};
        for (int k = 0; k < 8; k++) {
            v[8 * i + k] = W(fbits(out[k])); /* host order */
        }
    }
}

static void triangleStream(struct VStream *s, uint32 rt, uint32 vb, uint32 w, uint32 h, int firstFrame) {
    if (firstFrame) {
        begin(s, rt, FMT_B8G8R8A8);
        pipelineState(s, w, h);
        shader(s, 14, SHADER_VERTEX, vsPass);
        shader(s, 15, SHADER_FRAGMENT, fsColour);
        vsPut(s, VCMD(CCMD_SET_VERTEX_BUFFERS, 0, 3));
        vsPut(s, 32);
        vsPut(s, 0);
        vsPut(s, vb);
    }
    clear(s, 0.15f, 0.15f, 0.2f, 1.0f);
    draw(s, 3, 0);
}

static int uploadBuffer(uint32 res, const void *data, uint32 bytes) {
    void *p = IVividus->MapResource(S, res);
    if (!check("Wait (buffer)", IVividus->Wait(S, res, 5000))) {
        return 0;
    }
    memcpy(p, data, bytes);
    struct VGPUBox box = {0, 0, 0, bytes, 1, 1};
    return check("TransferToHost", IVividus->TransferToHost(S, CTX, res, &box, 0, 0, 0, 0));
}

static int tTri(void) {
    const uint32 w = 320, h = 200;
    uint32 rt = rtCreate(w, h), vb = vbCreate(96), words[512], verts[24];
    if (!rt || !vb) {
        return 0;
    }
    triangleVertices(verts, 0);
    struct VStream s = {words, 0, 512};
    triangleStream(&s, rt, vb, w, h, 1);
    uint32 hs[2] = {rt, vb};
    int ok = uploadBuffer(vb, verts, 96) && submit(&s, hs, 2, NULL) && readBack(rt, w, h);
    uint8 *px = IVividus->MapResource(S, rt);
    struct {
        float x, y;
        int r, g, b;
        const char *what;
    } probes[] = {{-0.99f, 0.99f, 38, 38, 51, "corner"},   {0.99f, -0.99f, 38, 38, 51, "corner"},
                  {-0.7f, -0.75f, 235, 12, 8, "red"},      {0.7f, -0.75f, 12, 235, 8, "green"},
                  {0.0f, 0.7f, 8, 8, 239, "blue"},         {0.0f, 0.0f, 64, 64, 128, "centre"}};
    for (unsigned i = 0; ok && i < sizeof(probes) / sizeof(probes[0]); i++) {
        int x = (int)((probes[i].x + 1) / 2 * w), y = (int)((1 - probes[i].y) / 2 * h);
        uint8 *p = px + 4 * (y * w + x);
        int good = near3(p, probes[i].r, probes[i].g, probes[i].b, 6);
        printf("    %-7s %3d %3d %3d (want %3d %3d %3d) %s\n", probes[i].what, p[2], p[1], p[0], probes[i].r,
               probes[i].g, probes[i].b, good ? "ok" : "WRONG");
        ok &= good;
    }
    uint32 covered = 0;
    for (uint32 i = 0; i < w * h; i++) {
        covered += !near3(px + 4 * i, 38, 38, 51, 2);
    }
    printf("    covered %lu (want 20480)\n", (unsigned long)covered);
    ok &= covered > 20000 && covered < 21000;
    IVividus->DestroyResource(S, vb);
    IVividus->DestroyResource(S, rt);
    printf("%s\n", ok ? "PASS: triangle drawn through the library" : "FAIL");
    return ok;
}

static int tStress(int n) {
    uint32 rt = rtCreate(64, 64), words[64];
    if (!rt) {
        return 0;
    }
    struct VGPUStatus a = {sizeof(a)}, b = {sizeof(b)};
    IVividus->GetStatus(&a);
    uint32 t0 = ticks();
    uint64 fence = 0;
    int ok = 1;
    for (int i = 0; ok && i < n; i++) {
        struct VStream s = {words, 0, 64};
        if (i == 0) {
            begin(&s, rt, FMT_B8G8R8A8);
        }
        float f = (float)(i % 256) / 255.0f;
        clear(&s, f, 1.0f - f, 0.5f, 1.0f);
        ok = submit(&s, &rt, 1, &fence);
    }
    uint32 t1 = ticks();
    ok = ok && check("WaitFence", IVividus->WaitFence(S, fence, 10000));
    uint32 t2 = ticks();
    /* the last clear's colour must be what comes back */
    ok = ok && readBack(rt, 64, 64);
    uint8 *px = IVividus->MapResource(S, rt);
    float f = (float)((n - 1) % 256) / 255.0f;
    int r = (int)(f * 255 + 0.5f), g = (int)((1 - f) * 255 + 0.5f);
    int good = ok && near3(px, r, g, 128, 1) && near3(px + 4 * 4095, r, g, 128, 1);
    IVividus->GetStatus(&b);
    printf("%d submits: queued in %lu ticks, all done after %lu ticks; interrupts %lu; fence %llu, done %llu; "
           "in flight now %lu\n",
           n, (unsigned long)(t1 - t0), (unsigned long)(t2 - t0), (unsigned long)(b.interrupts - a.interrupts),
           (unsigned long long)fence, (unsigned long long)b.doneFence, (unsigned long)b.inFlight);
    printf("last clear read back: %d %d %d (want %d %d 128)\n", px[2], px[1], px[0], r, g);
    IVividus->DestroyResource(S, rt);
    ok = good && b.hostErrors == a.hostErrors;
    printf("%s\n", ok ? "PASS: all fences signalled, last result right" : "FAIL");
    return ok;
}

static void texel(uint32 x, uint32 y, uint8 *p) {
    p[0] = (uint8)x;                                       /* B */
    p[1] = (uint8)y;                                       /* G */
    p[2] = (uint8)((x >> 8) * 16 + (y >> 8) * 64 + ((x ^ y) & 15)); /* R */
    p[3] = 0xFF;
}

static int tTex(uint32 size) {
    struct VGPUResourceParams tp = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_SAMPLER_VIEW, size, size, 1, 1, 0, 0, 0,
                                    size * size * 4};
    struct VGPUResourceParams ip = {PIPE_BUFFER, FMT_R8_UNORM, BIND_INDEX_BUFFER, 12, 1, 1, 1, 0, 0, 0, 12};
    uint32 tex = 0, ib = 0, rt = rtCreate(size, size), vb = vbCreate(128), words[600];
    if (!rt || !vb || !check("CreateResource (texture)", IVividus->CreateResource(S, CTX, &tp, &tex)) ||
        !check("CreateResource (index buffer)", IVividus->CreateResource(S, CTX, &ip, &ib))) {
        return 0;
    }
    uint32 t0 = ticks();
    uint8 *t = IVividus->MapResource(S, tex);
    for (uint32 y = 0; y < size; y++) {
        for (uint32 x = 0; x < size; x++) {
            texel(x, y, t + 4 * (y * size + x));
        }
    }
    struct VGPUBox box = {0, 0, 0, size, size, 1};
    int ok = check("TransferToHost (texture)", IVividus->TransferToHost(S, CTX, tex, &box, 0, size * 4, 0, 0));
    /* quad: position, texcoord (v = 0 at NDC y = +1, memory row 0) */
    const float q[4][8] = {{-1, 1, 0, 1, 0, 0, 0, 1}, {1, 1, 0, 1, 1, 0, 0, 1},
                           {-1, -1, 0, 1, 0, 1, 0, 1}, {1, -1, 0, 1, 1, 1, 0, 1}};
    uint32 vq[32];
    for (int i = 0; i < 32; i++) {
        vq[i] = W(fbits(q[i / 8][i % 8]));
    }
    const uint16 idx[6] = {0, 1, 2, 2, 1, 3};
    uint16 ile[6];
    for (int i = 0; i < 6; i++) {
        ile[i] = __builtin_bswap16(idx[i]);
    }
    ok = ok && uploadBuffer(vb, vq, sizeof(vq)) && uploadBuffer(ib, ile, sizeof(ile));
    struct VStream s = {words, 0, 600};
    begin(&s, rt, FMT_B8G8R8A8);
    pipelineState(&s, size, size);
    shader(&s, 14, SHADER_VERTEX, vsPass);
    shader(&s, 16, SHADER_FRAGMENT, fsTexture);
    vsPut(&s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6));
    vsPut(&s, 20);
    vsPut(&s, tex);
    vsPut(&s, FMT_B8G8R8A8 | (PIPE_TEXTURE_2D << 24));
    vsPut(&s, 0);
    vsPut(&s, 0);
    vsPut(&s, 0 | (1 << 3) | (2 << 6) | (3 << 9));
    vsPut(&s, VCMD(CCMD_SET_SAMPLER_VIEWS, 0, 3));
    vsPut(&s, SHADER_FRAGMENT);
    vsPut(&s, 0);
    vsPut(&s, 20);
    vsPut(&s, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_STATE, 9));
    vsPut(&s, 21);
    vsPut(&s, 2 | (2 << 3) | (2 << 6) | (2 << 11)); /* clamp to edge, nearest, no mipmaps */
    for (int i = 0; i < 7; i++) {
        vsPut(&s, 0);
    }
    vsPut(&s, VCMD(CCMD_BIND_SAMPLER_STATES, 0, 3));
    vsPut(&s, SHADER_FRAGMENT);
    vsPut(&s, 0);
    vsPut(&s, 21);
    vsPut(&s, VCMD(CCMD_SET_VERTEX_BUFFERS, 0, 3));
    vsPut(&s, 32);
    vsPut(&s, 0);
    vsPut(&s, vb);
    vsPut(&s, VCMD(CCMD_SET_INDEX_BUFFER, 0, 3));
    vsPut(&s, ib);
    vsPut(&s, 2);
    vsPut(&s, 0);
    clear(&s, 1, 0, 1, 1);
    draw(&s, 6, 1);
    uint32 hs[4] = {rt, vb, ib, tex};
    uint8 *px = IVividus->MapResource(S, rt);
    memset(px, 0xAA, size * size * 4);
    ok = ok && submit(&s, hs, 4, NULL) && readBack(rt, size, size);
    uint32 t1 = ticks();
    uint32 good = 0, first = 0xFFFFFFFF;
    for (uint32 y = 0; ok && y < size; y++) {
        for (uint32 x = 0; x < size; x++) {
            uint8 want[4];
            texel(x, y, want);
            if (memcmp(px + 4 * (y * size + x), want, 4) == 0) {
                good++;
            } else if (first == 0xFFFFFFFF) {
                first = y * size + x;
            }
        }
    }
    struct VGPUResourceInfo info;
    IVividus->ResourceInfo(S, tex, &info);
    printf("%lux%lu texture (%lu KB backing), %lu of %lu texels right after upload, draw, readback (%lu ticks)\n",
           (unsigned long)size, (unsigned long)size, (unsigned long)(info.size >> 10), (unsigned long)good,
           (unsigned long)(size * size), (unsigned long)(t1 - t0));
    if (first != 0xFFFFFFFF) {
        uint8 *p = px + 4 * first;
        printf("    first wrong at %lu,%lu: %02x %02x %02x %02x\n", (unsigned long)(first % size),
               (unsigned long)(first / size), p[0], p[1], p[2], p[3]);
    }
    IVividus->DestroyResource(S, ib);
    IVividus->DestroyResource(S, tex);
    IVividus->DestroyResource(S, vb);
    IVividus->DestroyResource(S, rt);
    ok = ok && good == size * size;
    printf("%s\n", ok ? "PASS: texture upload, indexed textured draw, readback exact" : "FAIL");
    return ok;
}

static int tLeak(void) {
    /* a second session with objects, closed without destroying them */
    struct VGPUSession *s2 = NULL;
    struct VGPUStatus a = {sizeof(a)}, b = {sizeof(b)}, c = {sizeof(c)};
    IVividus->GetStatus(&a);
    if (!check("OpenSession", IVividus->OpenSession(&s2))) {
        return 0;
    }
    uint32 ctx = 0, h = 0;
    struct VGPUResourceParams p = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_RENDER_TARGET, 256, 256, 1, 1, 0, 0, 0,
                                   256 * 256 * 4};
    int ok = check("CreateContext", IVividus->CreateContext(s2, "leak", &ctx));
    for (int i = 0; ok && i < 5; i++) {
        ok = check("CreateResource", IVividus->CreateResource(s2, ctx, &p, &h));
    }
    IVividus->GetStatus(&b);
    IVividus->CloseSession(s2);
    IVividus->GetStatus(&c);
    printf("before: %lu contexts, %lu resources; with the session: %lu, %lu; after closing it: %lu, %lu\n",
           (unsigned long)a.contexts, (unsigned long)a.resources, (unsigned long)b.contexts,
           (unsigned long)b.resources, (unsigned long)c.contexts, (unsigned long)c.resources);
    ok = ok && b.resources == a.resources + 5 && c.resources == a.resources && c.contexts == a.contexts &&
         c.hostErrors == a.hostErrors;
    printf("%s\n", ok ? "PASS: closing a session frees what it held" : "FAIL");
    return ok;
}

static int tHold(void) {
    uint32 h;
    struct VGPUResourceParams p = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_RENDER_TARGET, 64, 64, 1, 1, 0, 0, 0,
                                   64 * 64 * 4};
    for (int i = 0; i < 3; i++) {
        if (!check("CreateResource", IVividus->CreateResource(S, CTX, &p, &h))) {
            return 0;
        }
    }
    printf("left context %lu and 3 resources on the host; not closing the library (reboot now)\n",
           (unsigned long)CTX);
    return 1;
}

static int asyncMode; /* presentasync: PresentToRastPortAsync instead of PresentToRastPort */

static int needs13(void) {
    if (VividusBase->lib_Version == 1 && VividusBase->lib_Revision < 3) {
        printf("FAIL: needs %s 1.3 (this is %u.%u)\n", VIVIDUS_NAME, VividusBase->lib_Version,
               VividusBase->lib_Revision);
        return 0;
    }
    return 1;
}

/* 1.27: values the host must never see. Each row must be refused by the library (error 3) with
   no command sent (the host's error count stays); flush boxes are cut to the resource instead.
   A triangle must still draw afterwards. Never run this against an older library: its rows reach
   the host (a huge scanout box ends QEMU, the strides make it read 2-4 GB past a backing) or the
   guest heap (Submit's length wrap). The blob row passes trivially without blob; the host's
   error count is global, so another program's errors during the run show here too. */
static int tBad(void) {
    if (VividusBase->lib_Version == 1 && VividusBase->lib_Revision < 27) {
        printf("FAIL: needs %s 1.27 (this is %u.%u): older ones send these values on\n", VIVIDUS_NAME,
               VividusBase->lib_Version, VividusBase->lib_Revision);
        return 0;
    }
    const uint32 w = 64, h = 32, stride = w * 4, size = stride * h;
    uint32 rt = rtCreate(w, h), words[8] = {0};
    if (!rt) {
        return 0;
    }
    struct VGPUStatus st0 = {sizeof(st0)}, st1 = {sizeof(st1)};
    IVividus->GetStatus(&st0);
    int ok = 1;
#define BAD(what, call)                                                                                                \
    do {                                                                                                               \
        int32 rc_ = (call);                                                                                            \
        if (rc_ != VGPU_ERR_INVALID) {                                                                                 \
            printf("FAIL: %s: %ld, not refused\n", what, (long)rc_);                                                  \
            ok = 0;                                                                                                    \
        }                                                                                                              \
    } while (0)
    /* a 2D array of 3 layers, for the layer strides (a 2D texture's d > 1 the host refuses anyway) */
    struct VGPUResourceParams ap = {PIPE_TEXTURE_2D_ARRAY, FMT_B8G8R8A8, BIND_SAMPLER_VIEW, w, h, 1, 3, 0, 0, 0, size * 3};
    uint32 arr = 0;
    if (!check("CreateResource (2D array)", IVividus->CreateResource(S, CTX, &ap, &arr))) {
        IVividus->DestroyResource(S, rt);
        return 0;
    }
    struct VGPUBox b3 = {0, 0, 0, 1, 3, 1}, one = {0, 0, 0, 1, 1, 1}, deep = {0, 0, 0, 1, 1, 3}, flat = {0, 0, 0, 1, 0, 3};
    BAD("TransferToHost stride 0x80000000 x 3 rows", IVividus->TransferToHost(S, CTX, rt, &b3, 0, 0x80000000u, 0, 0));
    BAD("TransferFromHost stride 0x80000000 x 3 rows",
        IVividus->TransferFromHost(S, CTX, rt, &b3, 0, 0x80000000u, 0, 0));
    BAD("TransferToHost offset at the backing's end", IVividus->TransferToHost(S, CTX, rt, &one, 0, stride, 0, size));
    BAD("TransferToHost offset 0xFFFFFFF0", IVividus->TransferToHost(S, CTX, rt, &one, 0, stride, 0, 0xFFFFFFF0u));
    BAD("TransferToHost layer stride 0x80000000 x 3 layers",
        IVividus->TransferToHost(S, CTX, arr, &deep, 0, stride, 0x80000000u, 0));
    BAD("TransferToHost stride 0x80000000, the host's own layer stride",
        IVividus->TransferToHost(S, CTX, arr, &deep, 0, 0x80000000u, 0, 0));
    BAD("TransferToHost h 0, 3 layers, stride 0x80000000", IVividus->TransferToHost(S, CTX, arr, &flat, 0, 0x80000000u, 0, 0));
    /* a 1D array: the host writes d rows a stride apart, whatever the layer stride says */
    struct VGPUResourceParams lp = {PIPE_TEXTURE_1D_ARRAY, FMT_B8G8R8A8, BIND_SAMPLER_VIEW, w, 1, 1, 3, 0, 0, 0, w * 4 * 3};
    uint32 arr1 = 0;
    if (check("CreateResource (1D array)", IVividus->CreateResource(S, CTX, &lp, &arr1))) {
        BAD("TransferToHost 1D array, h 0, layer stride 1, stride 0x80000000",
            IVividus->TransferToHost(S, CTX, arr1, &flat, 0, 0x80000000u, 1, 0));
        IVividus->DestroyResource(S, arr1);
    } else {
        ok = 0;
    }
    BAD("TransferToHost unknown handle", IVividus->TransferToHost(S, CTX, 0x3FF0, &one, 0, stride, 0, 0));
    struct VGPUBox huge = {0, 0, 0, 65535, 65535, 1}, wrap = {0xFFFFFFF0u, 0, 0, 0x20, 1, 1}, empty = {0, 0, 0, 0, 0, 1},
                   over = {1, 0, 0, w, h, 1};
    BAD("SetScanout 65535 x 65535", IVividus->SetScanout(S, 0, rt, &huge));
    BAD("SetScanout x + w wrapping", IVividus->SetScanout(S, 0, rt, &wrap));
    BAD("SetScanout empty box", IVividus->SetScanout(S, 0, rt, &empty));
    BAD("SetScanout one pixel past the right edge", IVividus->SetScanout(S, 0, rt, &over));
    BAD("Submit 0x3FFFFFFA words (length wrap)", IVividus->Submit(S, CTX, words, 0x3FFFFFFAu, NULL, 0, NULL));
    BAD("Submit 4 Mi + 1 words", IVividus->Submit(S, CTX, words, (4u << 20) + 1, NULL, 0, NULL));
    uint32 bh = 0;
    BAD("CreateBlobBuffer 0xFFFFF001 bytes", IVividus->CreateBlobBuffer(S, CTX, 0xFFFFF001u, 1 << 3, 1 << 1, &bh));
#undef BAD
    /* accepted: cut to the resource, or exactly inside it (the last row's start decides, not h * stride) */
    struct VGPUBox all = {0, 0, 0, w, h, 1}, lastHalf = {w / 2, h - 1, 0, w / 2, 1, 1}, part = {60, 30, 0, 100, 100, 1};
    ok &= check("FlushResource x + w wrapping (cut to nothing)", IVividus->FlushResource(S, rt, &wrap));
    ok &= check("FlushResource past the corner (cut)", IVividus->FlushResource(S, rt, &part));
    ok &= check("TransferToHost the whole resource", IVividus->TransferToHost(S, CTX, rt, &all, 0, stride, 0, 0));
    ok &= check("TransferToHost the right half of the last row",
                IVividus->TransferToHost(S, CTX, rt, &lastHalf, 0, stride, 0, (h - 1) * stride + (w / 2) * 4));
    struct VGPUBox allLayers = {0, 0, 0, w, h, 3};
    ok &= check("TransferToHost all 3 layers (the host's own layer stride)",
                IVividus->TransferToHost(S, CTX, arr, &allLayers, 0, stride, 0, 0));
    ok &= check("Wait", IVividus->Wait(S, rt, 5000)) && check("Wait", IVividus->Wait(S, arr, 5000));
    IVividus->GetStatus(&st1);
    if (st1.hostErrors != st0.hostErrors) {
        printf("FAIL: the host answered %lu errors (last 0x%04lx)\n", (unsigned long)(st1.hostErrors - st0.hostErrors),
               (unsigned long)st1.lastHostError);
        ok = 0;
    }
    IVividus->DestroyResource(S, arr);
    IVividus->DestroyResource(S, rt);
    printf("bad values: %s\n", ok ? "all refused or cut" : "NOT all refused");
    return ok && tTri();
}

static int tPresent(int frames) {
    if ((IntuitionBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL)) == NULL ||
        (GfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL)) == NULL) {
        return 0;
    }
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    uint32 pixf = IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_PIXELFORMAT);
    uint32 fmt = pixf == PIXF_R5G6B5PC ? 7 : pixf == PIXF_B8G8R8A8 ? 1 : pixf == PIXF_A8R8G8B8 ? 3 : 0;
    const uint32 w = 320, h = 240;
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr, WA_Left, 200, WA_Top, 150, WA_InnerWidth,
                                                    w, WA_InnerHeight, h, WA_Title, "vividustest present", WA_DragBar,
                                                    TRUE, WA_DepthGadget, TRUE, WA_CloseGadget, TRUE, WA_IDCMP,
                                                    IDCMP_CLOSEWINDOW, TAG_DONE);
    int ok = win != NULL && fmt != 0;
    if (!ok) {
        printf("FAIL: no window, or screen format %lu not supported\n", (unsigned long)pixf);
    }
    struct VGPUResourceParams p = {PIPE_TEXTURE_2D, fmt, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, w, h, 1, 1, 0, 0, 0,
                                   0 /* no backing: presentation reads into video memory */};
    uint32 rt = 0, vb = vbCreate(96), words[512], verts[24];
    ok = ok && vb && check("CreateResource (colour buffer)", IVividus->CreateResource(S, CTX, &p, &rt));
    uint32 t0 = ticks();
    int f = 0;
    for (; ok && f < frames; f++) {
        struct VStream s = {words, 0, 512};
        triangleVertices(verts, f * 0.05f);
        if (f == 0) {
            begin(&s, rt, fmt);
            pipelineState(&s, w, h);
            shader(&s, 14, SHADER_VERTEX, vsPass);
            shader(&s, 15, SHADER_FRAGMENT, fsColour);
            vsPut(&s, VCMD(CCMD_SET_VERTEX_BUFFERS, 0, 3));
            vsPut(&s, 32);
            vsPut(&s, 0);
            vsPut(&s, vb);
        }
        inlineWrite(&s, vb, verts, 96);
        clear(&s, 0.15f, 0.15f, 0.2f, 1.0f);
        draw(&s, 3, 0);
        uint32 hs[2] = {rt, vb};
        struct VGPUBox box = {0, 0, 0, w, h, 1};
        ok = submit(&s, hs, 2, NULL) &&
             (asyncMode ? check("PresentToRastPortAsync",
                                IVividus->PresentToRastPortAsync(S, CTX, rt, &box, win->RPort, win->BorderLeft,
                                                                   win->BorderTop))
                        : check("PresentToRastPort", IVividus->PresentToRastPort(S, CTX, rt, &box, win->RPort,
                                                                                   win->BorderLeft, win->BorderTop)));
        struct IntuiMessage *m;
        while ((m = (struct IntuiMessage *)IExec->GetMsg(win->UserPort)) != NULL) {
            if (m->Class == IDCMP_CLOSEWINDOW) {
                frames = f + 1;
            }
            IExec->ReplyMsg((struct Message *)m);
        }
    }
    if (ok && asyncMode) {
        IVividus->PresentFinish(S);
    }
    uint32 t1 = ticks();
    if (ok) {
        printf("%d frames of %lux%lu in %lu ticks: %.1f frames per second\n", f, (unsigned long)w, (unsigned long)h,
               (unsigned long)(t1 - t0), t1 > t0 ? f * 50.0 / (t1 - t0) : 0.0);
        /* the last picture must be in the window: background in a corner, not in the centre */
        uint32 corner = IGraphics->ReadPixelColor(win->RPort, win->BorderLeft + 4, win->BorderTop + 4);
        uint32 centre = IGraphics->ReadPixelColor(win->RPort, win->BorderLeft + w / 2, win->BorderTop + h / 2);
        int cr = (corner >> 16) & 255, cg = (corner >> 8) & 255, cb = corner & 255;
        int bgOk = cr >= 30 && cr <= 46 && cg >= 30 && cg <= 46 && cb >= 43 && cb <= 59;
        printf("window: corner %02x%02x%02x (background %s), centre %06lx (%s)\n", cr, cg, cb, bgOk ? "ok" : "WRONG",
               (unsigned long)(centre & 0xffffff), (centre & 0xffffff) != (corner & 0xffffff) ? "drawn" : "EMPTY");
        ok = bgOk && (centre & 0xffffff) != (corner & 0xffffff);
        IDOS->Delay(100); /* last frame stays for a screenshot */
    }
    if (rt) {
        IVividus->DestroyResource(S, rt);
    }
    if (vb) {
        IVividus->DestroyResource(S, vb);
    }
    if (win) {
        IIntuition->CloseWindow(win);
    }
    IIntuition->UnlockPubScreen(NULL, scr);
    printf("%s\n", ok ? "PASS: frames presented into the window" : "FAIL");
    return ok;
}

/* ---- directcheck [16|32] (1.24): a known picture presented straight into the screen, read back
   with ReadPixelArray. 0 or nothing: on the Workbench; 16 / 32: on an own screen of that depth
   (the Workbench's size and monitor, no compositing), as a fullscreen program has it. The window
   (simple refresh, odd place and size) has a borderless window over its middle, so the frame
   goes in several pieces. Twice: a resource without and with VIRGL_RESOURCE_Y_0_TOP. Checks:
   every visible pixel is the picture, the covering window and the pixels beside the frame are
   untouched (16-bit edge words). Prints which way the frames went and a checksum of what was
   read: run once with ENV:Vividus/GpuDirect=0 and once without, the checksums must match. On a
   composited screen the frame goes into the window's own bitmap and the compositor blends it:
   the way is reported, the pixels are not compared. */
static uint32 pat32(uint32 x, uint32 y) {
    return 0xFF000000u | ((x * 7 + y * 3) & 255) << 16 | (((x * 13) ^ (y * 5)) & 255) << 8 | ((x + y * 11) & 255);
}
static uint16 pat16(uint32 x, uint32 y) { return (uint16)(x * 37 + y * 101 + (x ^ y) * 7); }

/* a screen of the Workbench's monitor and size with that depth (32: 24 or 32 planes); NULL
   (said) when there is none. pub: a public one with free pens */
static struct Screen *openDepthScreen(struct Screen *wb, int depth, BOOL compositing, const char *title, BOOL pub) {
    uint32 wbId = IGraphics->GetVPModeID(&wb->ViewPort), id = INVALID_ID, m = INVALID_ID;
    while ((m = IGraphics->NextDisplayInfo(m)) != INVALID_ID && id == INVALID_ID) {
        struct DimensionInfo dims;
        if ((m & MONITOR_ID_MASK) == (wbId & MONITOR_ID_MASK) &&
            IGraphics->GetDisplayInfoData(NULL, (UBYTE *)&dims, sizeof(dims), DTAG_DIMS, m) &&
            dims.Nominal.MaxX - dims.Nominal.MinX + 1 == wb->Width &&
            dims.Nominal.MaxY - dims.Nominal.MinY + 1 == wb->Height &&
            (dims.MaxDepth == (uint32)depth || (depth == 32 && dims.MaxDepth == 24))) {
            id = m;
        }
    }
    struct Screen *scr =
        id == INVALID_ID ? NULL
                         : IIntuition->OpenScreenTags(NULL, SA_DisplayID, id, SA_Depth, depth, SA_Compositing, compositing,
                                                      SA_Title, title, SA_ShowTitle, TRUE, SA_Type, pub ? PUBLICSCREEN : CUSTOMSCREEN,
                                                      pub ? SA_PubName : TAG_IGNORE, "VIVIDUSTEST", pub ? SA_SharePens : TAG_IGNORE,
                                                      TRUE, TAG_DONE);
    if (scr == NULL) {
        printf("FAIL: no %d-bit screen (mode 0x%08lx)\n", depth, (unsigned long)id);
        return NULL;
    }
    IDOS->Delay(25);
    return scr;
}

static int tDirectCheck(int depth) {
    if ((IntuitionBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL)) == NULL ||
        (GfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL)) == NULL) {
        return 0;
    }
    struct Screen *wb = IIntuition->LockPubScreen(NULL), *own = NULL, *scr = wb;
    if (depth == 16 || depth == 32) {
        own = openDepthScreen(wb, depth, FALSE, "vividustest directcheck", FALSE);
        if (own == NULL) {
            IIntuition->UnlockPubScreen(NULL, wb);
            return 0;
        }
        scr = own;
    }
    uint32 pixf = IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_PIXELFORMAT);
    uint32 fmt = pixf == PIXF_R5G6B5PC ? 7 : pixf == PIXF_A8R8G8B8 ? 3 : 0;
    uint32 bpp = fmt == 7 ? 2 : 4;
    const uint32 w = 301, h = 157, cw = 61, ch = 47;
    struct Window *win =
        fmt ? IIntuition->OpenWindowTags(NULL, own ? WA_CustomScreen : WA_PubScreen, scr, WA_Left, 201, WA_Top, 101,
                                         WA_InnerWidth, w, WA_InnerHeight, h, WA_SimpleRefresh, TRUE, WA_DragBar, TRUE,
                                         WA_Title, "vividustest directcheck", TAG_DONE)
            : NULL;
    int ok = win != NULL;
    if (!ok) {
        printf("FAIL: no window, or screen format %lu (needs R5G6B5PC or A8R8G8B8)\n", (unsigned long)pixf);
    }
    int32 sx = win ? win->LeftEdge + win->BorderLeft : 0, sy = win ? win->TopEdge + win->BorderTop : 0;
    int32 cx = sx + 120, cy = sy + 40; /* the covering window, in screen coordinates */
    struct Window *cover =
        ok ? IIntuition->OpenWindowTags(NULL, own ? WA_CustomScreen : WA_PubScreen, scr, WA_Left, cx, WA_Top, cy,
                                        WA_Width, cw, WA_Height, ch, WA_Borderless, TRUE, WA_SimpleRefresh, TRUE, TAG_DONE)
           : NULL;
    if (cover) {
        IGraphics->SetAPen(cover->RPort, 1);
        IGraphics->RectFill(cover->RPort, 0, 0, cw - 1, ch - 1);
    }
    int composited = win && win->WLayer && (win->WLayer->Flags & LAYEROFFSCREEN);
    printf("screen %s: %lu-bit, %s; window inner at %ld,%ld, %lux%lu, a %lux%lu window over it at %ld,%ld\n",
           own ? "own" : "Workbench", (unsigned long)(bpp * 8), composited ? "composited" : "not composited", (long)sx,
           (long)sy, (unsigned long)w, (unsigned long)h, (unsigned long)cw, (unsigned long)ch, (long)cx, (long)cy);
    ok = ok && cover;
    const uint32 rw = w + 4, rbpr = rw * bpp; /* read: two pixels either side */
    uint8 *before = ok ? IExec->AllocVecTags(rbpr * h, AVT_Type, MEMF_SHARED, TAG_DONE) : NULL;
    uint8 *after = ok ? IExec->AllocVecTags(rbpr * h, AVT_Type, MEMF_SHARED, TAG_DONE) : NULL;
    ok = ok && before && after;
    int have124 = VividusBase->lib_Version > 1 || VividusBase->lib_Revision >= 24;
    int have116 = VividusBase->lib_Version > 1 || VividusBase->lib_Revision >= 16;
    for (uint32 flags = 0; ok && flags <= 1; flags++) {
        struct VGPUResourceParams p = {PIPE_TEXTURE_2D, fmt, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, w, h, 1, 1, 0, 0,
                                       flags, w * h * bpp};
        uint32 rt = 0;
        ok = check("CreateResource", IVividus->CreateResource(S, CTX, &p, &rt));
        uint8 *t = ok ? IVividus->MapResource(S, rt) : NULL;
        ok = ok && t;
        for (uint32 y = 0; ok && y < h; y++) {
            for (uint32 x = 0; x < w; x++) {
                if (bpp == 4) {
                    ((uint32 *)t)[y * w + x] = pat32(x, y);
                } else {
                    uint16 v = pat16(x, y);
                    t[2 * (y * w + x)] = (uint8)v;
                    t[2 * (y * w + x) + 1] = (uint8)(v >> 8);
                }
            }
        }
        struct VGPUBox box = {0, 0, 0, w, h, 1};
        ok = ok && check("TransferToHost", IVividus->TransferToHost(S, CTX, rt, &box, 0, w * bpp, 0, 0)) &&
             check("Wait", IVividus->Wait(S, rt, 5000));
        IGraphics->ReadPixelArray(&scr->RastPort, sx - 2, sy, before, 0, 0, rbpr, pixf, rw, h);
        struct VGPUFeatures f0, f1;
        memset(&f0, 0, sizeof(f0));
        memset(&f1, 0, sizeof(f1));
        f0.structSize = f1.structSize = sizeof(f0);
        if (have116) {
            IVividus->GetFeatures(&f0);
        }
        ok = ok && check("PresentToRastPort",
                         IVividus->PresentToRastPort(S, CTX, rt, &box, win->RPort, win->BorderLeft, win->BorderTop));
        if (have116) {
            IVividus->GetFeatures(&f1);
        }
        if (composited) {
            IDOS->Delay(10); /* the compositor copies the window into the screen */
        }
        IGraphics->ReadPixelArray(&scr->RastPort, sx - 2, sy, after, 0, 0, rbpr, pixf, rw, h);
        uint32 badPic = 0, badFlip = 0, badCover = 0, badSide = 0, sum = 2166136261u;
        for (uint32 y = 0; ok && y < h; y++) {
            for (uint32 x = 0; x < rw; x++) {
                int32 X = sx - 2 + (int32)x, Y = sy + (int32)y;
                const uint8 *a = after + y * rbpr + x * bpp, *b = before + y * rbpr + x * bpp;
                int same = memcmp(a, b, bpp) == 0;
                if (X >= cx && X < cx + (int32)cw && Y >= cy && Y < cy + (int32)ch) {
                    badCover += !same;
                } else if (x < 2 || x >= w + 2) {
                    badSide += !same;
                } else {
                    uint32 px = x - 2;
                    uint8 want[4], flip[4];
                    if (bpp == 4) {
                        uint32 v = pat32(px, y), u = pat32(px, h - 1 - y);
                        memcpy(want, &v, 4);
                        memcpy(flip, &u, 4);
                        want[0] = flip[0] = a[0]; /* alpha as the screen keeps it */
                    } else {
                        uint16 v = pat16(px, y), u = pat16(px, h - 1 - y);
                        want[0] = (uint8)v;
                        want[1] = (uint8)(v >> 8);
                        flip[0] = (uint8)u;
                        flip[1] = (uint8)(u >> 8);
                    }
                    if (memcmp(a, want, bpp) && badPic++ < 3 && !composited) {
                        printf("  pixel %lu,%lu: got %02x%02x%02x%02x, want %02x%02x%02x%02x\n", (unsigned long)px,
                               (unsigned long)y, a[0], a[1], bpp == 4 ? a[2] : 0, bpp == 4 ? a[3] : 0, want[0],
                               want[1], bpp == 4 ? want[2] : 0, bpp == 4 ? want[3] : 0);
                    }
                    badFlip += memcmp(a, flip, bpp) != 0;
                    for (uint32 k = bpp == 4 ? 1 : 0; k < bpp; k++) {
                        sum = (sum ^ a[k]) * 16777619u;
                    }
                }
            }
        }
        uint32 dDirect = f1.presentsDirect - f0.presentsDirect, dGpu = f1.presentsDirectGpu - f0.presentsDirectGpu;
        uint32 dWin = (f1.presentsGpu - f0.presentsGpu) + (f1.presentsTransfer - f0.presentsTransfer);
        char pic[48];
        if (composited) {
            snprintf(pic, sizeof(pic), "not compared");
        } else {
            snprintf(pic, sizeof(pic), "%s (%lu wrong)",
                     badPic == 0 ? "right" : badFlip == 0 ? "upside down" : "WRONG", (unsigned long)badPic);
        }
        printf("flags %lu: %s; picture %s, covering window %lu changed, beside the frame %lu changed; "
               "checksum %08lx\n",
               (unsigned long)flags,
               !have116  ? "way unknown (library before 1.16)"
               : dDirect ? (dGpu ? "into the screen by the host GPU" : have124 ? "into the screen, copied by the host"
                                                                              : "into the screen")
               : dWin    ? "into the window's bitmap (composited)"
                         : "another way",
               pic, (unsigned long)badCover, (unsigned long)badSide, (unsigned long)sum);
        if (composited) {
            /* the compositor blends inactive windows (and fades new ones) into the screen: the
               pixels are not the picture's; only the way is reported */
            printf("  (composited screen: the compositor blends inactive windows into it)\n");
        } else {
            ok = ok && (badPic == 0 || badFlip == 0) && badCover == 0 && badSide == 0;
        }
        if (rt) {
            IVividus->DestroyResource(S, rt);
        }
    }
    if (before) {
        IExec->FreeVec(before);
    }
    if (after) {
        IExec->FreeVec(after);
    }
    if (cover) {
        IIntuition->CloseWindow(cover);
    }
    if (win) {
        IIntuition->CloseWindow(win);
    }
    if (own) {
        IIntuition->CloseScreen(own);
    }
    IIntuition->UnlockPubScreen(NULL, wb);
    printf("%s\n", ok ? "PASS: the picture is in the window, nothing beside it changed" : "FAIL");
    return ok;
}

/* ---- clutcheck (1.36): the host turns a frame into the pens of an 8-bit screen: a 6 x 6 x 6 cube,
   ordered dither. The expected level of a channel, as the library's shader has it:
   floor(v / 255 * 5 + (b + 0.25) / 64), b from the 8 x 8 pattern (here times 65280). */
static const uint8 cbayer[8][8] = {{0, 32, 8, 40, 2, 34, 10, 42},  {48, 16, 56, 24, 50, 18, 58, 26},
                                   {12, 44, 4, 36, 14, 46, 6, 38}, {60, 28, 52, 20, 62, 30, 54, 22},
                                   {3, 35, 11, 43, 1, 33, 9, 41},  {51, 19, 59, 27, 49, 17, 57, 25},
                                   {15, 47, 7, 39, 13, 45, 5, 37}, {63, 31, 55, 23, 61, 29, 53, 21}};
static uint32 cubeOf(uint32 argb, uint32 x, uint32 y) {
    uint32 b = 1020 * cbayer[y & 7][x & 7] + 255;
    return (1280 * (argb >> 16 & 255) + b) / 65280 * 36 + (1280 * (argb >> 8 & 255) + b) / 65280 * 6 +
           (1280 * (argb & 255) + b) / 65280;
}

/* pens 0-215: the cube in another order (pen = cube colour * mul + 3); the others: greys of none of its colours */
static void cubePalette(struct Screen *scr, uint32 mul) {
    static ULONG t[256 * 3 + 2];
    t[0] = 256 << 16;
    for (uint32 i = 0; i < 216; i++) {
        uint32 p = (i * mul + 3) % 216;
        t[1 + 3 * p] = (i / 36 * 51) * 0x01010101u;
        t[2 + 3 * p] = (i / 6 % 6 * 51) * 0x01010101u;
        t[3 + 3 * p] = (i % 6 * 51) * 0x01010101u;
    }
    for (uint32 p = 216; p < 256; p++) {
        t[1 + 3 * p] = t[2 + 3 * p] = t[3 + 3 * p] = (25 + (p - 216) * 5) * 0x01010101u;
    }
    t[1 + 3 * 256] = 0;
    IGraphics->LoadRGB32(&scr->ViewPort, t);
}

/* presents the picture to win and compares: mul: with the pens of cubePalette (0: the colours, within
   tol of the cube's, each channel). cover: this window lies over it (its pixels are not compared). */
static int clutRound(struct Window *win, struct Window *cover, uint32 mul, int tol, uint32 flags, int async) {
    const uint32 rw = 347, rh = 229, w = 301, h = 197;
    struct VGPUBox all = {0, 0, 0, rw, rh, 1}, box = {31, 17, 0, w, h, 1};
    struct VGPUResourceParams p = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, rw, rh, 1, 1,
                                   0, 0, flags, rw * rh * 4};
    uint32 rt = 0, bad = 0, seen = 0, far = 0;
    int ok = check("CreateResource", IVividus->CreateResource(S, CTX, &p, &rt));
    uint8 *t = ok ? IVividus->MapResource(S, rt) : NULL;
    ok = ok && t;
    for (uint32 y = 0; ok && y < rh; y++) {
        for (uint32 x = 0; x < rw; x++) {
            uint32 v = pat32(x, y);
            t[4 * (y * rw + x)] = v;
            t[4 * (y * rw + x) + 1] = v >> 8;
            t[4 * (y * rw + x) + 2] = v >> 16;
            t[4 * (y * rw + x) + 3] = v >> 24;
        }
    }
    ok = ok && check("TransferToHost", IVividus->TransferToHost(S, CTX, rt, &all, 0, rw * 4, 0, 0));
    struct RastPort *rp = win->RPort;
    int32 x0 = win->BorderLeft + 3, y0 = win->BorderTop + 5;
    /* first one pen all over (own screen: none of the picture's): what is not drawn is seen */
    const uint32 fill = mul ? 250 : 1;
    IGraphics->SetAPen(rp, fill);
    IGraphics->RectFill(rp, win->BorderLeft, win->BorderTop, win->BorderLeft + 309, win->BorderTop + 204);
    ok = ok && check(async ? "PresentToRastPortAsync" : "PresentToRastPort",
                     async ? IVividus->PresentToRastPortAsync(S, CTX, rt, &box, rp, x0, y0)
                           : IVividus->PresentToRastPort(S, CTX, rt, &box, rp, x0, y0));
    if (async) {
        IVividus->PresentFinish(S);
    }
    for (int32 y = -2; ok && y < (int32)h + 2; y++) { /* two pixels around it: still the one pen */
        for (int32 x = -2; x < (int32)w + 2; x++) {
            if (x < 0 || y < 0 || x >= (int32)w || y >= (int32)h) {
                seen++;
                bad += IGraphics->ReadPixel(rp, x0 + x, y0 + y) != (LONG)fill;
            }
        }
    }
    static ULONG pal[256 * 3];
    IGraphics->GetRGB32(win->WScreen->ViewPort.ColorMap, 0, 256, pal);
    struct RastPort *srp = &win->WScreen->RastPort; /* (read from the screen: the covering window too) */
    for (uint32 y = 0; ok && y < h; y++) {
        for (uint32 x = 0; x < w; x++) {
            int32 X = win->LeftEdge + x0 + x, Y = win->TopEdge + y0 + y;
            int over = cover && X >= cover->LeftEdge && X < cover->LeftEdge + cover->Width && Y >= cover->TopEdge &&
                       Y < cover->TopEdge + cover->Height;
            uint32 pen = IGraphics->ReadPixel(srp, X, Y), i = cubeOf(pat32(x + box.x, y + box.y), x, y), wrong;
            if (over) {
                wrong = pen != 1;
            } else if (mul) {
                wrong = pen != (i * mul + 3) % 216;
            } else {
                int d = 0, c[3] = {i / 36 * 51, i / 6 % 6 * 51, i % 6 * 51};
                for (int k = 0; k < 3; k++) {
                    int e = abs(c[k] - (int)(pal[3 * (pen & 255) + k] >> 24));
                    d = e > d ? e : d;
                }
                far = (uint32)d > far ? (uint32)d : far;
                wrong = d > tol;
            }
            seen++;
            if (wrong && bad++ < 3) {
                printf("  pixel %lu,%lu%s: pen %lu, cube colour %lu\n", (unsigned long)x, (unsigned long)y,
                       over ? " (covered)" : "", (unsigned long)pen, (unsigned long)i);
            }
        }
    }
    if (rt) {
        IVividus->DestroyResource(S, rt);
    }
    printf("flags %lu, %s%s: %lu of %lu pixels wrong", (unsigned long)flags, async ? "asynchronous" : "synchronous",
           cover ? ", under a window" : "", (unsigned long)bad, (unsigned long)seen);
    printf(mul ? "\n" : " (the farthest colour %lu of 255 away)\n", (unsigned long)far);
    return ok && seen && bad == 0;
}

/* a public 8-bit screen scr: its free pens before, the picture twice, and after the session's end */
static int clutPublic(struct Screen *scr, const char *name) {
    struct PaletteExtra *pe = scr->ViewPort.ColorMap->PalExtra;
    uint32 f0 = pe->pe_NFree;
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr, WA_Left, 120, WA_Top, 90, WA_InnerWidth, 310,
                                                    WA_InnerHeight, 205, WA_Title, "vividustest clutcheck", WA_DragBar,
                                                    TRUE, WA_SmartRefresh, TRUE, WA_Activate, TRUE, TAG_DONE);
    printf("%s: 8-bit, %lu pens free\n", name, (unsigned long)f0);
    IDOS->Delay(25);
    /* (how near the colours are depends on the pens that were free: reported; right: all within 51, one level) */
    int ok = win != NULL && clutRound(win, NULL, 0, 51, 0, 0) && clutRound(win, NULL, 0, 51, 1, 1);
    uint32 f1 = pe->pe_NFree;
    IVividus->CloseSession(S);
    S = NULL;
    uint32 f2 = pe->pe_NFree;
    if (win) {
        IIntuition->CloseWindow(win);
    }
    printf("pens free with the pictures %lu, after the session's end %lu: %s\n", (unsigned long)f1, (unsigned long)f2,
           f2 == f0 ? "all given back" : "NOT all given back");
    return check("OpenSession", IVividus->OpenSession(&S)) &&
           check("CreateContext", IVividus->CreateContext(S, "vividustest", &CTX)) && ok && f2 == f0;
}

/* public screens closed while the session holds pens of them: the library must not touch those any more, and
   give back those of the next screen (often at the same address) */
static int clutReopen(struct Screen *wb) {
    int ok = 1;
    for (int k = 0; ok && k < 3; k++) {
        struct Screen *scr = openDepthScreen(wb, 8, FALSE, "vividustest clutcheck", TRUE);
        if (scr == NULL) {
            return 0;
        }
        IIntuition->PubScreenStatus(scr, 0);
        struct PaletteExtra *pe = scr->ViewPort.ColorMap->PalExtra;
        uint32 f0 = pe->pe_NFree;
        struct Window *win = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr, WA_Left, 120, WA_Top, 90, WA_InnerWidth, 310,
                                                        WA_InnerHeight, 205, WA_Title, "vividustest clutcheck", WA_DragBar,
                                                        TRUE, WA_SmartRefresh, TRUE, WA_Activate, TRUE, TAG_DONE);
        IDOS->Delay(10);
        if (k == 1) { /* another program has most pens (greys): the cube gets 100 of its colours, no channel of them short */
            while (pe->pe_NFree > 100 && IGraphics->ObtainPen(scr->ViewPort.ColorMap, -1, 0x66000000, 0x66000000, 0x66000000,
                                                              PENF_EXCLUSIVE) >= 0) {
            }
            f0 = pe->pe_NFree;
            printf("only %lu pens free:\n", (unsigned long)f0);
        }
        ok = win != NULL && clutRound(win, NULL, 0, k == 1 ? 102 : 51, 0, k & 1);
        if (ok && k == 2) { /* the palette preferences change colours of the system's: not of the pens held */
            IGraphics->SetRGB32(&scr->ViewPort, 2, 0xFFFFFFFF, 0x33333333, 0x33333333);
            IGraphics->SetRGB32(&scr->ViewPort, 1, 0x80808080, 0x80808080, 0x80808080);
            uint32 f = pe->pe_NFree;
            ok = clutRound(win, NULL, 0, 51, 1, 1);
            printf("two of the system's colours changed: %lu pens free, %lu after it\n", (unsigned long)f,
                   (unsigned long)pe->pe_NFree);
            ok = ok && f == pe->pe_NFree;
        }
        if (win) {
            IIntuition->CloseWindow(win);
        }
        if (k == 2) { /* the last: the session ends first */
            IVividus->CloseSession(S);
            S = NULL;
            printf("public screen %d at %p: %lu pens free before, %lu after the session's end: %s\n", k + 1, scr,
                   (unsigned long)f0, (unsigned long)pe->pe_NFree, pe->pe_NFree == f0 ? "all given back" : "NOT all given back");
            ok = ok && pe->pe_NFree == f0;
        } else {
            printf("public screen %d at %p closed with %lu of its pens obtained\n", k + 1, scr,
                   (unsigned long)(f0 - pe->pe_NFree));
        }
        IIntuition->PubScreenStatus(scr, PSNF_PRIVATE);
        IIntuition->CloseScreen(scr);
    }
    if (S == NULL) {
        ok = check("OpenSession", IVividus->OpenSession(&S)) &&
             check("CreateContext", IVividus->CreateContext(S, "vividustest", &CTX)) && ok;
    }
    return ok;
}

/* two sessions (two OpenGL programs) on one public screen: the second keeps its pens when the first ends
   and another program takes what has become free; then programs that change pens they do not have: one,
   and the whole palette and back (a fade) */
static int clutShare(struct Screen *wb) {
    struct Screen *scr = openDepthScreen(wb, 8, FALSE, "vividustest clutcheck", TRUE);
    if (scr == NULL) {
        return 0;
    }
    IIntuition->PubScreenStatus(scr, 0);
    struct ColorMap *cm = scr->ViewPort.ColorMap;
    struct PaletteExtra *pe = cm->PalExtra;
    uint32 f0 = pe->pe_NFree, taken = 0;
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr, WA_Left, 120, WA_Top, 90, WA_InnerWidth, 310,
                                                    WA_InnerHeight, 205, WA_Title, "vividustest clutcheck", WA_DragBar,
                                                    TRUE, WA_SmartRefresh, TRUE, WA_Activate, TRUE, TAG_DONE);
    IDOS->Delay(10);
    int ok = win != NULL && clutRound(win, NULL, 0, 51, 0, 0);
    struct VGPUSession *first = S;
    uint32 f1 = pe->pe_NFree;
    S = NULL;
    ok = ok && check("OpenSession", IVividus->OpenSession(&S)) &&
         check("CreateContext", IVividus->CreateContext(S, "vividustest", &CTX)) && clutRound(win, NULL, 0, 51, 0, 1);
    IVividus->CloseSession(first);
    uint32 f2 = pe->pe_NFree;
    while (pe->pe_NFree && IGraphics->ObtainPen(cm, -1, 0x66000000, 0x66000000, 0x66000000, PENF_EXCLUSIVE) >= 0) {
        taken++;
    }
    printf("two sessions: %lu pens free, %lu with one's pictures, %lu when it has ended; those taken:\n", (unsigned long)f0,
           (unsigned long)f1, (unsigned long)f2);
    ok = ok && clutRound(win, NULL, 0, 0, 1, 1);
    if (ok) {
        static ULONG t[256 * 3 + 2], u[256 * 3 + 2];
        IGraphics->GetRGB32(cm, 0, 256, t + 1);
        t[0] = u[0] = 256 << 16;
        t[1 + 256 * 3] = u[1 + 256 * 3] = 0;
        for (uint32 i = 1; i <= 256 * 3; i++) {
            u[i] = (t[i] >> 25) * 0x01010101u;
        }
        printf("the whole palette darker, then back, then one pen changed:\n");
        IGraphics->LoadRGB32(&scr->ViewPort, u);
        ok = clutRound(win, NULL, 0, 255, 0, 0);
        IGraphics->LoadRGB32(&scr->ViewPort, t);
        ok = ok && clutRound(win, NULL, 0, 0, 0, 0);
        LONG pen = 0; /* (one of the picture's, not one of the system's) */
        for (int32 x = 20; x < 300 && (pen < 8 || pen > 247); x++) {
            pen = IGraphics->ReadPixel(win->RPort, win->BorderLeft + x, win->BorderTop + 100);
        }
        printf("(pen %ld)\n", (long)pen);
        IGraphics->SetRGB32(&scr->ViewPort, pen, 0x12121212, 0x34343434, 0x56565656);
        ok = ok && clutRound(win, NULL, 0, 51, 0, 1);
    }
    IVividus->CloseSession(S);
    S = NULL;
    uint32 f3 = pe->pe_NFree;
    printf("%lu pens free after both have ended, and %lu taken: %s\n", (unsigned long)f3, (unsigned long)taken,
           f3 + taken == f0 ? "all given back" : "NOT all given back");
    ok = ok && f3 + taken == f0;
    if (win) {
        IIntuition->CloseWindow(win);
    }
    IIntuition->PubScreenStatus(scr, PSNF_PRIVATE);
    IIntuition->CloseScreen(scr);
    return check("OpenSession", IVividus->OpenSession(&S)) &&
           check("CreateContext", IVividus->CreateContext(S, "vividustest", &CTX)) && ok;
}

static int tClutCheck(void) {
    if ((IntuitionBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL)) == NULL ||
        (GfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL)) == NULL) {
        return 0;
    }
    if (VividusBase->lib_Version == 1 && VividusBase->lib_Revision < 36) {
        printf("needs vividus.library 1.36 (this is 1.%u)\n", VividusBase->lib_Revision);
        return 0;
    }
    struct Screen *wb = IIntuition->LockPubScreen(NULL);
    int ok = 1;
    if (IGraphics->GetBitMapAttr(wb->RastPort.BitMap, BMA_PIXELFORMAT) == PIXF_CLUT) {
        ok = clutPublic(wb, "Workbench");
    } else {
        printf("Workbench: not 8-bit (that part left out)\n");
    }
    /* a public screen whose pens are free */
    struct Screen *own = ok ? openDepthScreen(wb, 8, FALSE, "vividustest clutcheck", TRUE) : NULL;
    ok = own != NULL;
    if (own) {
        IIntuition->PubScreenStatus(own, 0);
        ok = clutPublic(own, "a public screen");
        IIntuition->PubScreenStatus(own, PSNF_PRIVATE);
        IIntuition->CloseScreen(own);
        ok = ok && clutReopen(wb) && clutShare(wb);
    }
    /* an own screen with the program's palette */
    own = ok ? openDepthScreen(wb, 8, FALSE, "vividustest clutcheck", FALSE) : NULL;
    if (own) {
        cubePalette(own, 7);
        IDOS->Delay(5);
        static ULONG c0[256 * 3], c1[256 * 3];
        IGraphics->GetRGB32(own->ViewPort.ColorMap, 0, 256, c0);
        struct Window *win = IIntuition->OpenWindowTags(NULL, WA_CustomScreen, own, WA_Left, 101, WA_Top, 81, WA_InnerWidth,
                                                        310, WA_InnerHeight, 205, WA_Title, "vividustest clutcheck",
                                                        WA_DragBar, TRUE, WA_SmartRefresh, TRUE, WA_Activate, TRUE, TAG_DONE);
        ok = win != NULL;
        printf("own 8-bit screen, the program's palette:\n");
        for (int k = 0; ok && k < 4; k++) {
            ok = clutRound(win, NULL, 7, 0, k & 1, k >> 1);
        }
        IGraphics->GetRGB32(own->ViewPort.ColorMap, 0, 256, c1);
        int kept = memcmp(c0, c1, sizeof(c0)) == 0;
        printf("its palette is %s\n", kept ? "as the program set it" : "CHANGED");
        ok = ok && kept;
        cubePalette(own, 11);
        printf("another palette:\n");
        ok = ok && clutRound(win, NULL, 11, 0, 0, 1);
        struct Window *cover = ok ? IIntuition->OpenWindowTags(NULL, WA_CustomScreen, own, WA_Left, 181, WA_Top, 141, WA_Width,
                                                               77, WA_Height, 53, WA_Borderless, TRUE, WA_SimpleRefresh, TRUE,
                                                               TAG_DONE)
                                  : NULL;
        if (cover) {
            IGraphics->SetAPen(cover->RPort, 1);
            IGraphics->RectFill(cover->RPort, 0, 0, 76, 52);
            ok = clutRound(win, cover, 11, 0, 0, 0) && clutRound(win, cover, 11, 0, 1, 1);
            IIntuition->CloseWindow(cover);
        } else {
            ok = 0;
        }
        if (win) {
            IIntuition->CloseWindow(win);
        }
        IIntuition->CloseScreen(own); /* before the session: the library must not touch its pens any more */
    } else {
        ok = 0;
    }
    IIntuition->UnlockPubScreen(NULL, wb);
    printf("%s\n", ok ? "PASSED" : "FAILED");
    return ok;
}

/* ---- offcheck [16|32] (review 12-13, A M1): a known picture presented by the host GPU into a
   composited window of odd width, read back from the window's own bitmap. At 16 bits, rows less
   than 2 x width + 4 bytes apart are written in two passes (1.29: where two rows share a word, one
   dispatch lost pixels); the width is chosen for that, and the PASS line says which way it went.
   The library's counters are its own for the whole system: run it alone. */
static int tOffCheck(int depth) {
    if ((IntuitionBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL)) == NULL ||
        (GfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL)) == NULL) {
        return 0;
    }
    if (VividusBase->lib_Version == 1 && VividusBase->lib_Revision < 29) {
        printf("FAIL: needs vividus.library 1.29 (GPU present check, GetFeatures)\n");
        return 0;
    }
    struct Library *layersBase = IExec->OpenLibrary("layers.library", 54);
    struct LayersIFace *ILayers = layersBase ? (struct LayersIFace *)IExec->GetInterface(layersBase, "main", 1, NULL) : NULL;
    if (ILayers == NULL) {
        printf("FAIL: no layers.library 54\n");
        if (layersBase) {
            IExec->CloseLibrary(layersBase);
        }
        return 0;
    }
    depth = depth == 32 ? 32 : 16;
    struct Screen *wb = IIntuition->LockPubScreen(NULL);
    struct Screen *scr = openDepthScreen(wb, depth, TRUE, "vividustest offcheck", FALSE);
    /* odd; layer bitmaps get rows padded to 32 pixels (seen 12-13: 640 bytes for 301), so 319 at
       16 bits gives 640 < 2 x 319 + 4: the library writes the rows in two passes */
    const uint32 w = 319, h = 157;
    struct Window *win =
        scr ? IIntuition->OpenWindowTags(NULL, WA_CustomScreen, scr, WA_Left, 201, WA_Top, 101, WA_Width, w,
                                         WA_Height, h, WA_Borderless, TRUE, WA_SimpleRefresh, TRUE, TAG_DONE)
            : NULL;
    uint32 pixf = scr ? IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_PIXELFORMAT) : 0;
    uint32 fmt = pixf == PIXF_R5G6B5PC ? 7 : pixf == PIXF_A8R8G8B8 ? 3 : 0;
    uint32 bpp = fmt == 7 ? 2 : 4;
    int ok = win != NULL && fmt != 0;
    if (scr && !ok) {
        printf("FAIL: no window, or screen format %lu (needs R5G6B5PC or A8R8G8B8)\n", (unsigned long)pixf);
    }
    if (ok && !(win->WLayer && (win->WLayer->Flags & LAYEROFFSCREEN))) {
        printf("FAIL: the window is not composited (no off-screen layer)\n");
        ok = 0;
    }
    /* the window's own bitmap, as the library finds it (presentOffscreen) */
    int twoPass = 0;
    struct Rectangle ob = {0, 0, -1, -1};
    struct BitMap *lbm = NULL;
    if (ok) {
        ILayers->LockLayer(0, win->WLayer);
        lbm = ILayers->GetOffScreenLayerBitMap(win->WLayer, NULL, &ob);
        ILayers->UnlockLayer(win->WLayer);
        if (lbm == NULL) {
            printf("FAIL: the window has no off-screen bitmap\n");
            ok = 0;
        }
    }
    if (ok) {
        /* (GetBitMapAttr's BMA_BYTESPERROW says 0 for these bitmaps: the lock, as the library) */
        uint32 bpr = 0;
        APTR lbase = NULL;
        APTR lock = IGraphics->LockBitMapTags(lbm, LBM_BaseAddress, &lbase, LBM_BytesPerRow, &bpr, TAG_DONE);
        if (lock) {
            IGraphics->UnlockBitMap(lock);
        } else {
            printf("FAIL: the window's bitmap cannot be locked\n");
            ok = 0;
        }
        printf("%lu-bit composited screen; window %lux%lu, its bitmap %ldx%ld, %lu bytes a row\n",
               (unsigned long)(bpp * 8), (unsigned long)w, (unsigned long)h, (long)(ob.MaxX - ob.MinX + 1),
               (long)(ob.MaxY - ob.MinY + 1), (unsigned long)bpr);
        twoPass = ok && bpp == 2 && bpr < 2 * w + 4; /* as the library decides (gpuPresentRaw) */
    }
    int way[2] = {-1, -1}; /* per flags: 0 right, 1 upside down, -1 wrong */
    uint8 *got = ok ? IExec->AllocVecTags(w * h * bpp, AVT_Type, MEMF_SHARED, TAG_DONE) : NULL;
    ok = ok && got;
    for (uint32 flags = 0; ok && flags <= 1; flags++) {
        /* the window first black, so that a pixel the present skipped shows */
        IGraphics->SetRPAttrs(win->RPort, RPTAG_APenColor, 0xFF000000, TAG_DONE);
        IGraphics->RectFill(win->RPort, 0, 0, w - 1, h - 1);
        struct VGPUResourceParams p = {PIPE_TEXTURE_2D, fmt, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, w, h, 1, 1, 0, 0,
                                       flags, w * h * bpp};
        uint32 rt = 0;
        ok = check("CreateResource", IVividus->CreateResource(S, CTX, &p, &rt));
        uint8 *t = ok ? IVividus->MapResource(S, rt) : NULL;
        ok = ok && t;
        for (uint32 y = 0; ok && y < h; y++) {
            for (uint32 x = 0; x < w; x++) {
                if (bpp == 4) {
                    ((uint32 *)t)[y * w + x] = pat32(x, y);
                } else {
                    uint16 v = pat16(x, y);
                    t[2 * (y * w + x)] = (uint8)v;
                    t[2 * (y * w + x) + 1] = (uint8)(v >> 8);
                }
            }
        }
        struct VGPUBox box = {0, 0, 0, w, h, 1};
        ok = ok && check("TransferToHost", IVividus->TransferToHost(S, CTX, rt, &box, 0, w * bpp, 0, 0)) &&
             check("Wait", IVividus->Wait(S, rt, 5000));
        struct VGPUFeatures f0, f1;
        memset(&f0, 0, sizeof(f0));
        memset(&f1, 0, sizeof(f1));
        f0.structSize = f1.structSize = sizeof(f0);
        /* the first frame of a session goes through a transfer while the library checks the
           host's GPU present on it (1.29): one present first, then the checked one */
        ok = ok && check("PresentToRastPort", IVividus->PresentToRastPort(S, CTX, rt, &box, win->RPort, 0, 0));
        IVividus->PresentFinish(S);
        IGraphics->RectFill(win->RPort, 0, 0, w - 1, h - 1);
        IVividus->GetFeatures(&f0);
        ok = ok && check("PresentToRastPort", IVividus->PresentToRastPort(S, CTX, rt, &box, win->RPort, 0, 0));
        IVividus->PresentFinish(S);
        IVividus->GetFeatures(&f1);
        if (ok) {
            IGraphics->ReadPixelArray(win->RPort, 0, 0, got, 0, 0, w * bpp, pixf, w, h);
        }
        uint32 bad = 0, badFlip = 0;
        for (uint32 y = 0; ok && y < h; y++) {
            for (uint32 x = 0; x < w; x++) {
                const uint8 *a = got + (y * w + x) * bpp;
                uint8 want[4], flip[4];
                if (bpp == 4) {
                    uint32 v = pat32(x, y), u = pat32(x, h - 1 - y);
                    memcpy(want, &v, 4);
                    memcpy(flip, &u, 4);
                    want[0] = flip[0] = a[0]; /* alpha as the bitmap keeps it */
                } else {
                    uint16 v = pat16(x, y), u = pat16(x, h - 1 - y);
                    want[0] = (uint8)v;
                    want[1] = (uint8)(v >> 8);
                    flip[0] = (uint8)u;
                    flip[1] = (uint8)(u >> 8);
                }
                if (memcmp(a, want, bpp) && bad++ < 3 && badFlip == 0) {
                    printf("  pixel %lu,%lu: got %02x%02x%02x%02x, want %02x%02x%02x%02x\n", (unsigned long)x,
                           (unsigned long)y, a[0], a[1], bpp == 4 ? a[2] : 0, bpp == 4 ? a[3] : 0, want[0], want[1],
                           bpp == 4 ? want[2] : 0, bpp == 4 ? want[3] : 0);
                }
                badFlip += memcmp(a, flip, bpp) != 0;
            }
        }
        uint32 dGpu = f1.presentsGpu - f0.presentsGpu, dXfer = f1.presentsTransfer - f0.presentsTransfer;
        printf("flags %lu: %s; picture %s (%lu wrong)\n", (unsigned long)flags,
               dGpu ? "written by the host GPU" : dXfer ? "by a transfer (no GPU present)" : "another way",
               bad == 0 ? "right" : badFlip == 0 ? "upside down" : "WRONG", (unsigned long)(bad < badFlip ? bad : badFlip));
        if (ok && dGpu == 0) {
            printf("FAIL: not written by the host GPU (needs blob board memory, ENV:Vividus/GpuPresent not 0)\n");
            ok = 0;
        }
        /* an uploaded frame comes out the right way up with either row order (virglrenderer
           turns a Y_0_TOP texture's rows over going in and coming out; the GPU present matches
           the transfer) */
        way[flags] = bad == 0 ? 0 : badFlip == 0 ? 1 : -1;
        ok = ok && way[flags] == 0;
        if (rt) {
            IVividus->DestroyResource(S, rt);
        }
    }
    if (got) {
        IExec->FreeVec(got);
    }
    if (win) {
        IIntuition->CloseWindow(win);
    }
    if (scr) {
        IIntuition->CloseScreen(scr);
    }
    IIntuition->UnlockPubScreen(NULL, wb);
    IExec->DropInterface((struct Interface *)ILayers);
    IExec->CloseLibrary(layersBase);
    printf("%s%s\n", ok ? "PASS: the picture is in the window's bitmap" : "FAIL",
           ok && bpp == 2 ? (twoPass ? " (rows written in two passes)" : " (one pass: the two-pass case not reached)") : "");
    return ok;
}

/* A window closed while its picture may still be in flight: the library must drop the picture
   and carry on (no blit into the closed window, no hang). */
static int tAsyncClose(int rounds) {
    if (!needs13()) {
        return 0;
    }
    if ((IntuitionBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL)) == NULL ||
        (GfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL)) == NULL) {
        return 0;
    }
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    uint32 pixf = IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_PIXELFORMAT);
    uint32 fmt = pixf == PIXF_R5G6B5PC ? 7 : pixf == PIXF_B8G8R8A8 ? 1 : pixf == PIXF_A8R8G8B8 ? 3 : 0;
    if (pixf == PIXF_CLUT && (VividusBase->lib_Version > 1 || VividusBase->lib_Revision >= 36)) {
        fmt = 1; /* (the host turns it into the screen's pens) */
    }
    const uint32 w = 320, h = 240;
    struct VGPUResourceParams p = {PIPE_TEXTURE_2D, fmt, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, w, h, 1, 1, 0, 0, 0, 0};
    uint32 rt = 0, words[64];
    if (fmt == 0) {
        printf("FAIL: screen format %lu not supported\n", (unsigned long)pixf); /* (as tPresent: rig_tests knows it) */
    }
    int ok = fmt != 0 && check("CreateResource (colour buffer)", IVividus->CreateResource(S, CTX, &p, &rt));
    int r = 0;
    for (; ok && r < rounds; r++) {
        struct Window *win = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr, WA_Left, 220 + (r % 8) * 10, WA_Top,
                                                        160, WA_InnerWidth, w, WA_InnerHeight, h, WA_Title,
                                                        "vividustest asyncclose", TAG_DONE);
        if (win == NULL) {
            printf("FAIL: no window\n");
            ok = 0;
            break;
        }
        struct VStream s = {words, 0, 64};
        begin(&s, rt, fmt);
        clear(&s, (r & 1) ? 0.8f : 0.1f, 0.3f, 0.5f, 1.0f);
        uint32 hs[1] = {rt};
        struct VGPUBox box = {0, 0, 0, w, h, 1};
        ok = submit(&s, hs, 1, NULL) &&
             check("PresentToRastPortAsync", IVividus->PresentToRastPortAsync(S, CTX, rt, &box, win->RPort,
                                                                              win->BorderLeft, win->BorderTop));
        IIntuition->CloseWindow(win); /* at once: the picture is most likely still in flight */
        if (r % 3 == 2) {
            IVividus->PresentFinish(S); /* else the next present waits for it */
        }
    }
    IVividus->PresentFinish(S);
    if (rt) {
        IVividus->DestroyResource(S, rt);
    }
    IIntuition->UnlockPubScreen(NULL, scr);
    printf("%d rounds\n%s\n", r, ok ? "PASS: windows closed under in-flight presents, no harm" : "FAIL");
    return ok;
}

/* Microseconds since boot (timer.device), for presentprof and blob. timer.device is resident:
   its interface is taken from the device list when no test opened it. */
struct TimerIFace *ITimer;
static uint64 usNow(void) {
    struct TimeVal tv;
    if (ITimer == NULL) {
        IExec->Forbid();
        struct Library *tb = (struct Library *)IExec->FindName(
            &((struct ExecBase *)IExec->Data.LibBase)->DeviceList, "timer.device");
        ITimer = tb ? (struct TimerIFace *)IExec->GetInterface(tb, "main", 1, NULL) : NULL;
        IExec->Permit();
        if (ITimer == NULL) {
            return 0;
        }
    }
    ITimer->GetUpTime(&tv);
    return (uint64)tv.Seconds * 1000000 + tv.Microseconds;
}

/* Where a presented frame's time goes: each step alone, n times, average in microseconds. */
static uint32 profW = 320, profH = 240;  /* presentprof window size (argv[3], argv[4]) */

static int tPresentProf(int n) {
    struct MsgPort *tport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct TimeRequest *treq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                         ASOIOR_ReplyPort, tport, TAG_DONE);
    if (treq == NULL || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)treq, 0) != 0) {
        printf("FAIL: timer.device\n");
        return 0;
    }
    ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)treq->Request.io_Device, "main", 1, NULL);
    if ((IntuitionBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL)) == NULL ||
        (GfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL)) == NULL) {
        return 0;
    }
    struct Screen *scr = IIntuition->LockPubScreen(NULL);
    uint32 pixf = IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_PIXELFORMAT);
    uint32 fmt = pixf == PIXF_R5G6B5PC ? 7 : pixf == PIXF_B8G8R8A8 ? 1 : pixf == PIXF_A8R8G8B8 ? 3 : 0;
    const uint32 w = profW, h = profH;
    struct Window *win = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr, WA_Left, 40, WA_Top, 40, WA_InnerWidth,
                                                    w, WA_InnerHeight, h, WA_Title, "vividustest presentprof",
                                                    WA_DragBar, TRUE, TAG_DONE);
    int ok = win != NULL && fmt != 0;
    /* rt0: no backing (as in "present"); rt1: with its own backing (as Mesa's colour buffers). */
    struct VGPUResourceParams p0 = {PIPE_TEXTURE_2D, fmt, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, w, h, 1, 1, 0, 0, 0, 0};
    struct VGPUResourceParams p1 = p0;
    p1.size = w * h * 4;
    uint32 rt0 = 0, rt1 = 0, vb = vbCreate(96), words[512], verts[24];
    ok = ok && vb && check("CreateResource", IVividus->CreateResource(S, CTX, &p0, &rt0)) &&
         check("CreateResource", IVividus->CreateResource(S, CTX, &p1, &rt1));
    struct VGPUBox box = {0, 0, 0, w, h, 1};
    struct BitMap *bm = ok ? IGraphics->AllocBitMapTags(w, h, IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH),
                                                        BMATags_Friend, scr->RastPort.BitMap, BMATags_Displayable, TRUE,
                                                        TAG_DONE)
                            : NULL;
    ok = ok && bm;
    uint64 t[8] = {0};
    const char *what[8] = {"submit (clear + draw) + WaitFence",
                           "fenced 1-pixel TransferToHost + WaitFence",
                           "TransferFromHost whole frame into own backing + Wait",
                           "PresentToRastPort, idle resource without backing",
                           "PresentToRastPort, idle resource with own backing",
                           "BltBitMapRastPort alone (window size)",
                           "whole frame: submit + Present (as \"present\")",
                           "WritePixelArray from main memory (window size)"};
    for (int i = 0; ok && i < n; i++) {
        struct VStream s = {words, 0, 512};
        triangleVertices(verts, i * 0.05f);
        if (i == 0) {
            begin(&s, rt0, fmt);
            pipelineState(&s, w, h);
            shader(&s, 14, SHADER_VERTEX, vsPass);
            shader(&s, 15, SHADER_FRAGMENT, fsColour);
            vsPut(&s, VCMD(CCMD_SET_VERTEX_BUFFERS, 0, 3));
            vsPut(&s, 32);
            vsPut(&s, 0);
            vsPut(&s, vb);
        }
        inlineWrite(&s, vb, verts, 96);
        clear(&s, 0.15f, 0.15f, 0.2f, 1.0f);
        draw(&s, 3, 0);
        uint32 hs[2] = {rt0, vb};
        uint64 fence = 0, a = usNow();
        ok = ok && submit(&s, hs, 2, &fence) && check("WaitFence", IVividus->WaitFence(S, fence, 5000));
        uint64 b = usNow();
        t[0] += b - a;
        struct VGPUBox one = {0, 0, 0, 1, 1, 1};
        ok = ok && check("TransferToHost", IVividus->TransferToHost(S, CTX, rt1, &one, 0, w * 4, 0, 0)) &&
             check("Wait", IVividus->Wait(S, rt1, 5000));
        uint64 c = usNow();
        t[1] += c - b;
        ok = ok && check("TransferFromHost", IVividus->TransferFromHost(S, CTX, rt1, &box, 0, w * 2, 0, 0)) &&
             check("Wait", IVividus->Wait(S, rt1, 5000));
        uint64 d = usNow();
        t[2] += d - c;
        ok = ok && check("Present", IVividus->PresentToRastPort(S, CTX, rt0, &box, win->RPort, win->BorderLeft,
                                                                  win->BorderTop));
        uint64 e = usNow();
        t[3] += e - d;
        ok = ok && check("Present", IVividus->PresentToRastPort(S, CTX, rt1, &box, win->RPort, win->BorderLeft,
                                                                  win->BorderTop));
        uint64 f = usNow();
        t[4] += f - e;
        IGraphics->BltBitMapRastPort(bm, 0, 0, win->RPort, win->BorderLeft, win->BorderTop, w, h, 0xC0);
        IGraphics->WaitBlit();
        uint64 g = usNow();
        t[5] += g - f;
        s.n = 0;
        inlineWrite(&s, vb, verts, 96);
        clear(&s, 0.15f, 0.15f, 0.2f, 1.0f);
        draw(&s, 3, 0);
        ok = ok && submit(&s, hs, 2, NULL) &&
             check("Present", IVividus->PresentToRastPort(S, CTX, rt0, &box, win->RPort, win->BorderLeft,
                                                            win->BorderTop));
        uint64 hh = usNow();
        t[6] += hh - g;
        IGraphics->WritePixelArray(IVividus->MapResource(S, rt1), 0, 0, w * 2, PIXF_R5G6B5PC, win->RPort,
                                   win->BorderLeft, win->BorderTop, w, h);
        t[7] += usNow() - hh;
    }
    if (ok) {
        printf("%d rounds, %lux%lu window, average microseconds per step:\n", n, (unsigned long)w,
               (unsigned long)h);
        for (int i = 0; i < 8; i++) {
            printf("  %7lu  %s\n", (unsigned long)(t[i] / n), what[i]);
        }
    }
    if (bm) {
        IGraphics->FreeBitMap(bm);
    }
    if (rt0) {
        IVividus->DestroyResource(S, rt0);
    }
    if (rt1) {
        IVividus->DestroyResource(S, rt1);
    }
    if (vb) {
        IVividus->DestroyResource(S, vb);
    }
    if (win) {
        IIntuition->CloseWindow(win);
    }
    IIntuition->UnlockPubScreen(NULL, scr);
    IExec->DropInterface((struct Interface *)ITimer);
    IExec->CloseDevice((struct IORequest *)treq);
    IExec->FreeSysObject(ASOT_IOREQUEST, treq);
    IExec->FreeSysObject(ASOT_PORT, tport);
    printf("%s\n", ok ? "PASS: timings above" : "FAIL");
    return ok;
}

/* blob [MB]: a buffer in the host's GPU-visible memory mapped into ours (library 1.9, QEMU
   virtio-gpu-gl blob=true,hostmem=N): CPU write/read speed on it (against plain RAM), CPU
   writes seen by the GPU (GPU copy into a normal buffer, read back), GPU writes seen by the
   CPU (GPU copy from a normal buffer into the blob, read through the mapping). */
static uint32 timeFill(volatile uint32 *p, uint32 words, uint32 seed, uint64 *us) {
    uint64 a = usNow();
    for (uint32 i = 0; i < words; i++) {
        p[i] = (i + seed) * 2654435761u;
    }
    *us = usNow() - a;
    return 0;
}
static uint32 timeSum(volatile uint32 *p, uint32 words, uint64 *us) {
    uint64 a = usNow();
    uint32 sum = 0;
    for (uint32 i = 0; i < words; i++) {
        sum += p[i];
    }
    *us = usNow() - a;
    return sum;
}
static uint32 badWords(volatile uint32 *p, uint32 words, uint32 seed) {
    uint32 bad = 0;
    for (uint32 i = 0; i < words; i++) {
        if (p[i] != (i + seed) * 2654435761u) {
            bad++;
        }
    }
    return bad;
}
static void copyRegion(struct VStream *st, uint32 dst, uint32 src, uint32 bytes) {
    vsPut(st, VCMD(17 /* RESOURCE_COPY_REGION */, 0, 13));
    vsPut(st, dst);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, src);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, bytes);
    vsPut(st, 1);
    vsPut(st, 1);
}
static void copyAt(struct VStream *st, uint32 dst, uint32 dx, uint32 src, uint32 sx, uint32 bytes) {
    vsPut(st, VCMD(17 /* RESOURCE_COPY_REGION */, 0, 13));
    vsPut(st, dst);
    vsPut(st, 0);
    vsPut(st, dx);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, src);
    vsPut(st, 0);
    vsPut(st, sx);
    vsPut(st, 0);
    vsPut(st, 0);
    vsPut(st, bytes);
    vsPut(st, 1);
    vsPut(st, 1);
}
/* Numbers for the shared-memory board design: a GPU round trip, a large copy inside the blob,
   the same copy row by row, and the blob as the backing of a texture (the display path). */
static int blobTimings(uint32 blob, volatile uint32 *p, uint32 size) {
    static uint32 big[400 * 14 + 16];
    struct VStream st = {big, 0, sizeof(big) / 4};
    uint64 fence = 0, t0, t1;
    int ok = 1, n;
    t0 = usNow();
    for (n = 0; n < 200; n++) {
        st.n = 0;
        copyAt(&st, blob, 8192, blob, 0, 64);
        if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
            return 0;
        }
    }
    t1 = usNow();
    printf("round trip (submit a 64-byte copy, wait for its fence): %lu us\n", (unsigned long)((t1 - t0) / n));
    /* 1000 KB (640x400x4) from 0 to 2 MB, one command */
    for (uint32 i = 0; i < 256000; i++) {
        p[i] = i * 2654435761u;
    }
    t0 = usNow();
    for (n = 0; n < 20; n++) {
        st.n = 0;
        copyAt(&st, blob, 2u << 20, blob, 0, 1024000);
        if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
            return 0;
        }
    }
    t1 = usNow();
    uint32 bad = 0;
    for (uint32 i = 0; i < 256000; i++) {
        bad += p[(2u << 18) + i] != i * 2654435761u;
    }
    printf("copy 1000 KB inside the blob, one command: %lu us (%s)\n", (unsigned long)((t1 - t0) / n),
           bad ? "WRONG" : "exact");
    ok &= bad == 0;
    /* four of them in one submit: the copy itself without the round trip */
    t0 = usNow();
    st.n = 0;
    for (n = 0; n < 4; n++) {
        copyAt(&st, blob, 2u << 20, blob, 0, 1024000);
    }
    if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
        return 0;
    }
    t1 = usNow();
    printf("four such copies in one submit: %lu us\n", (unsigned long)(t1 - t0));
    /* the same in a normal (GPU-side) buffer, for comparison */
    uint32 gb = vbCreate(4u << 20);
    if (gb) {
        t0 = usNow();
        for (n = 0; n < 20; n++) {
            st.n = 0;
            copyAt(&st, gb, 2u << 20, gb, 0, 1024000);
            if (!submit(&st, &gb, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
                break;
            }
        }
        t1 = usNow();
        printf("copy 1000 KB inside a normal buffer, one command: %lu us\n", (unsigned long)((t1 - t0) / (n ? n : 1)));
        uint32 hs2[2] = {blob, gb};
        t0 = usNow();
        for (n = 0; n < 20; n++) {
            st.n = 0;
            copyAt(&st, gb, 0, blob, 0, 1024000);
            if (!submit(&st, hs2, 2, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
                break;
            }
        }
        t1 = usNow();
        printf("copy 1000 KB blob -> normal buffer: %lu us\n", (unsigned long)((t1 - t0) / (n ? n : 1)));
        IVividus->DestroyResource(S, gb);
    }
    /* the same as 400 rows of 2560 bytes, pitch 4096 (a 640x400 rectangle in a wider bitmap) */
    for (uint32 i = 0; i < 400 * 1024; i++) {
        p[i] = i * 2654435761u;
        p[(2u << 18) + i] = 0;
    }
    t0 = usNow();
    for (n = 0; n < 10; n++) {
        st.n = 0;
        for (uint32 y = 0; y < 400; y++) {
            copyAt(&st, blob, (2u << 20) + y * 4096, blob, y * 4096, 2560);
        }
        if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
            return 0;
        }
    }
    t1 = usNow();
    bad = 0;
    for (uint32 y = 0; y < 400; y++) {
        for (uint32 x = 0; x < 640; x++) {
            uint32 i = y * 1024 + x;
            bad += p[(2u << 18) + i] != i * 2654435761u;
        }
    }
    printf("copy 640x400x4 as 400 row commands: %lu us (%s, %lu words in the stream)\n",
           (unsigned long)((t1 - t0) / n), bad ? "WRONG" : "exact", (unsigned long)st.n);
    ok &= bad == 0;
    /* the blob as the backing of a 640x400 texture: upload from it, clear it, read back into it */
    struct VGPUResourceParams tp = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, 640, 400, 1,
                                    1, 0, 0, 0, 640 * 400 * 4};
    uint32 tex = 0;
    if (!check("CreateResourceOn (texture on the blob)",
               IVividus->CreateResourceOn(S, CTX, &tp, (APTR)p, 640 * 400 * 4, &tex))) {
        return 0;
    }
    struct VGPUBox box = {0, 0, 0, 640, 400, 1};
    t0 = usNow();
    int up = check("TransferToHost", IVividus->TransferToHost(S, CTX, tex, &box, 0, 640 * 4, 0, 0)) &&
             check("Wait", IVividus->Wait(S, tex, 5000));
    t1 = usNow();
    for (uint32 i = 0; i < 256000; i++) {
        p[i] = 0;
    }
    int down = up && check("TransferFromHost", IVividus->TransferFromHost(S, CTX, tex, &box, 0, 640 * 4, 0, 0)) &&
               check("Wait", IVividus->Wait(S, tex, 5000));
    bad = 0;
    for (uint32 i = 0; i < 256000; i++) {
        bad += p[i] != i * 2654435761u;
    }
    printf("texture backed by the blob: upload %lu us, read back %s\n", (unsigned long)(t1 - t0),
           !down ? "FAILED" : bad ? "WRONG" : "exact");
    ok &= down && bad == 0;
    IVividus->DestroyResource(S, tex);
    /* the board's display and present paths: a texture backed by the blob against one backed by
       RAM, 1280x720x4 (Seascape's window), upload and read back, 5 of each */
    uint8 *ram = IExec->AllocVecTags(1280 * 720 * 4, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE,
                                     AVT_Alignment, 4096, AVT_ClearWithValue, 0, TAG_DONE);
    if (ram && size >= 1280 * 720 * 4) {
        struct VGPUResourceParams bp = {PIPE_TEXTURE_2D, FMT_B8G8R8A8, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, 1280,
                                        720, 1, 1, 0, 0, 0, 1280 * 720 * 4};
        struct VGPUBox bb = {0, 0, 0, 1280, 720, 1};
        for (int which = 0; which < 2; which++) {
            uint32 t = 0;
            APTR mem = which ? (APTR)ram : (APTR)p;
            if (!check("CreateResourceOn", IVividus->CreateResourceOn(S, CTX, &bp, mem, 1280 * 720 * 4, &t))) {
                break;
            }
            uint64 up = 0, down2 = 0;
            for (n = 0; n < 5; n++) {
                t0 = usNow();
                IVividus->TransferToHost(S, CTX, t, &bb, 0, 1280 * 4, 0, 0);
                IVividus->Wait(S, t, 5000);
                t1 = usNow();
                up += t1 - t0;
                IVividus->TransferFromHost(S, CTX, t, &bb, 0, 1280 * 4, 0, 0);
                IVividus->Wait(S, t, 5000);
                down2 += usNow() - t1;
            }
            printf("1280x720x4 texture backed by %s: upload %lu us, read back %lu us\n", which ? "RAM     " : "the blob",
                   (unsigned long)(up / 5), (unsigned long)(down2 / 5));
            IVividus->DestroyResource(S, t);
        }
    }
    if (ram) {
        IExec->FreeVec(ram);
    }
    return ok;
}
/* ---- gpucopy: the shared-memory board's copy kernel (blob_board_design.md, phase 2) ----
   One thread per 32-bit destination word of a row, byte-granular: unaligned sources are read as
   two words and shifted, edge words merged under a byte mask, the 4-bit op over (S, D) applied
   with four all-or-nothing masks. A buffer LOAD into .y reads the word at address + 4 (the
   component counts), so every load goes into an .x. Rows less than a word apart share their edge
   words: then even and odd rows go in two dispatches (row = block y * step + start). Constants: [0] d0 dp s0 sp, [1] wb lim needD -, [2] k8 k4 k2 k1, [3] step start - -. */
static const char *csCopy =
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
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][3].xxxx, CONST[0][3].yyyy\n"
    "UMAD TEMP[0].z, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "UMAD TEMP[0].w, TEMP[0].yyyy, CONST[0][0].wwww, CONST[0][0].zzzz\n"
    "AND TEMP[1].x, TEMP[0].zzzz, IMM[0].yyyy\n"
    "UMAD TEMP[1].x, TEMP[0].xxxx, IMM[0].zzzz, TEMP[1].xxxx\n"
    "UADD TEMP[1].y, TEMP[0].zzzz, CONST[0][1].xxxx\n"
    "USLT TEMP[1].z, TEMP[1].xxxx, TEMP[1].yyyy\n"
    "UIF TEMP[1].zzzz\n"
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
    "MOV TEMP[7].y, IMM[1].wwww\n"
    "USNE TEMP[7].x, TEMP[6].xxxx, IMM[1].zzzz\n"
    "OR TEMP[7].x, TEMP[7].xxxx, CONST[0][1].zzzz\n"
    "UIF TEMP[7].xxxx\n"
    "LOAD TEMP[11].x, BUFFER[0], TEMP[1].xxxx\n"
    "MOV TEMP[7].y, TEMP[11].xxxx\n"
    "ENDIF\n"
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

/* one rectangle: d0/s0 byte offsets of the first pixel, pitches, width in bytes, rows, op */
static uint32 gpuBarrier = 3; /* MEMORY_BARRIER after each dispatch (0: none) */
static void gpuCopyCmd(struct VStream *st, uint32 size, uint32 d0, uint32 dp, uint32 s0, uint32 sp, uint32 wb,
                       uint32 h, uint32 op) {
    uint32 k8 = op & 8 ? ~0u : 0, k4 = op & 4 ? ~0u : 0, k2 = op & 2 ? ~0u : 0, k1 = op & 1 ? ~0u : 0;
    uint32 split = h > 1 && dp - wb < 4; /* rows share edge words: even rows, then odd rows */
    uint32 words = (3 + wb + 3) / 4;
    for (uint32 pass = 0; pass <= split; pass++) {
        uint32 rows = split ? (h + 1 - pass) / 2 : h;
        vsPut(st, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 16));
        vsPut(st, SHADER_COMPUTE);
        vsPut(st, 0);
        vsPut(st, d0);
        vsPut(st, dp);
        vsPut(st, s0);
        vsPut(st, sp);
        vsPut(st, wb);
        vsPut(st, size - 8);
        vsPut(st, (k8 != k4 || k2 != k1) ? 1 : 0);
        vsPut(st, 0);
        vsPut(st, k8);
        vsPut(st, k4);
        vsPut(st, k2);
        vsPut(st, k1);
        vsPut(st, split ? 2 : 1);
        vsPut(st, pass);
        vsPut(st, 0);
        vsPut(st, 0);
        vsPut(st, VCMD(CCMD_LAUNCH_GRID, 0, 8));
        vsPut(st, 64);
        vsPut(st, 1);
        vsPut(st, 1);
        vsPut(st, (words + 63) / 64);
        vsPut(st, rows);
        vsPut(st, 1);
        vsPut(st, 0);
        vsPut(st, 0);
        if (gpuBarrier) {
            vsPut(st, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
            vsPut(st, gpuBarrier); /* 2 shader buffers, 1 mapped buffers */
        }
    }
}

static uint32 rng = 2463534242u;
static uint32 rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}
static inline uint8 rop8(uint32 op, uint8 s, uint8 d) {
    uint8 r = 0;
    if (op & 8) r |= s & d;
    if (op & 4) r |= s & ~d;
    if (op & 2) r |= ~s & d;
    if (op & 1) r |= ~s & ~d;
    return r;
}

static int tGpuCopy(uint32 cases) {
    if (VividusBase->lib_Version == 1 && VividusBase->lib_Revision < 10) {
        printf("FAIL: needs vividus.library 1.10\n");
        return 0;
    }
    uint32 size = 32u << 20, blob = 0, info = 0;
    if (!check("CreateBlobBuffer", IVividus->CreateBlobBuffer(S, CTX, size, (1 << 14) | (1 << 3), (1 << 1) | (1 << 2),
                                                                &blob))) {
        return 0;
    }
    uint8 *p = IVividus->MapBlob(S, blob, &info);
    uint8 *ref = IExec->AllocVecTags(size, AVT_Type, MEMF_SHARED, TAG_DONE);
    static uint32 w[16384];
    struct VStream st = {w, 0, 16384};
    uint64 fence = 0, t0, t1;
    int ok = p && ref;
    if (ok) {
        uint32 at = st.n;
        shader(&st, 1, SHADER_COMPUTE, csCopy);
        st.w[at + 4] = W(1024); /* the token budget (shader() writes 256) */
        vsPut(&st, VCMD(CCMD_SET_SHADER_BUFFERS, 0, 5));
        vsPut(&st, SHADER_COMPUTE);
        vsPut(&st, 0);
        vsPut(&st, 0);
        vsPut(&st, size);
        vsPut(&st, blob);
        ok = submit(&st, &blob, 1, &fence) && check("WaitFence", IVividus->WaitFence(S, fence, 5000));
    }
    /* random rectangles: sources in the first half, destinations in the second */
    uint32 *pw = (uint32 *)p, bad = 0, badCases = 0, done = 0;
    for (uint32 i = 0; ok && i < size / 4; i++) {
        pw[i] = rnd();
    }
    if (ok) {
        memcpy(ref, p, size);
    }
    static const uint32 ops[] = {0xC, 0xC, 0xC, 0x3, 0x5, 0x6, 0x8, 0xE, 0x0, 0xF, 0xA, 0x9, 0x1, 0x2, 0x4, 0x7, 0xB, 0xD};
    uint32 batch = 0;
    struct {
        uint32 d0, dp, s0, sp, wb, h, op;
    } c[64];
    while (ok && done < cases) {
        uint32 n = 0;
        st.n = 0;
        for (; n < 64 && done + n < cases; n++) {
            uint32 bpp = 1u << (rnd() % 3), wpx = 4 + rnd() % 400, h = 1 + rnd() % 48; /* the board: >= 4 bytes wide */
            uint32 wb = wpx * bpp;
            uint32 sp = wb + (rnd() % 24) * bpp, dp = wb + (rnd() % 24) * bpp;
            uint32 s0 = (rnd() % ((size / 2 - h * sp) / bpp)) * bpp;
            uint32 d0 = size / 2 + (rnd() % ((size / 2 - h * dp) / bpp)) * bpp;
            c[n].d0 = d0, c[n].dp = dp, c[n].s0 = s0, c[n].sp = sp, c[n].wb = wb, c[n].h = h;
            c[n].op = ops[rnd() % (sizeof(ops) / sizeof(ops[0]))];
            gpuCopyCmd(&st, size, d0, dp, s0, sp, wb, h, c[n].op);
            for (uint32 y = 0; y < h; y++) {
                for (uint32 b = 0; b < wb; b++) {
                    uint8 *d = ref + d0 + y * dp + b;
                    *d = rop8(c[n].op, ref[s0 + y * sp + b], *d);
                }
            }
        }
        if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
            ok = 0;
            break;
        }
        done += n;
        batch++;
        /* compare each case's destination rows plus 8 bytes either side */
        for (uint32 k = 0; k < n; k++) {
            uint32 caseBad = 0;
            for (uint32 y = 0; y < c[k].h; y++) {
                uint32 a = c[k].d0 + y * c[k].dp, lo = a >= 8 ? a - 8 : 0, hi = a + c[k].wb + 8;
                for (uint32 b = lo; b < hi && b < size; b++) {
                    caseBad += p[b] != ref[b];
                }
            }
            if (caseBad && badCases == 0) {
                for (uint32 y = 0; y < c[k].h; y++) {
                    uint32 a = c[k].d0 + y * c[k].dp, lo = a >= 8 ? a - 8 : 0, hi = a + c[k].wb + 8, diff = 0;
                    for (uint32 b = lo; b < hi && b < size; b++) {
                        diff += p[b] != ref[b];
                    }
                    if (diff) {
                        uint32 sa = c[k].s0 + y * c[k].sp;
                        printf("  first wrong: row %lu, dst at %lu (mod 4 = %lu), src at %lu (mod 4 = %lu)\n",
                               (unsigned long)y, (unsigned long)a, (unsigned long)(a & 3), (unsigned long)sa,
                               (unsigned long)(sa & 3));
                        const char *nm[3] = {"src", "want", "got "};
                        for (int q = 0; q < 3; q++) {
                            printf("   %s", nm[q]);
                            for (uint32 b = 0; b < 24 && b < c[k].wb + 16; b++) {
                                uint32 at = (q == 0 ? sa : a) - 8 + b;
                                printf(" %02x", (q == 2 ? p : ref)[at]);
                            }
                            printf("\n");
                        }
                        break;
                    }
                }
            }
            if (caseBad) {
                if (badCases < 6) {
                    printf("  case %lu: op %lx, %lu bytes x %lu rows, s0 %lu (+%lu) d0 %lu (+%lu): %lu bytes differ\n",
                           (unsigned long)(done - n + k), (unsigned long)c[k].op, (unsigned long)c[k].wb,
                           (unsigned long)c[k].h, (unsigned long)c[k].s0, (unsigned long)c[k].sp,
                           (unsigned long)c[k].d0, (unsigned long)c[k].dp, (unsigned long)caseBad);
                }
                badCases++;
                bad += caseBad;
            }
        }
        if (bad) {
            memcpy(ref, p, size); /* go on from the GPU's state */
        }
    }
    if (ok) {
        uint32 whole = 0;
        for (uint32 i = 0; i < size; i++) {
            whole += p[i] != ref[i];
        }
        printf("%lu random rectangles (1/2/4 bytes per pixel, all 16 ops), %lu batches: %lu wrong, %lu bytes differ "
               "(whole buffer %lu)\n",
               (unsigned long)done, (unsigned long)batch, (unsigned long)badCases, (unsigned long)bad,
               (unsigned long)whole);
        ok = badCases == 0 && whole == 0;
    }
    /* timings: 640x400x4 and 1920x1080x4 copies, one per submit with the wait, and ten in one */
    static const uint32 dims[2][2] = {{640, 400}, {1920, 1080}};
    for (int k = 0; ok && k < 2; k++) {
        uint32 wb = dims[k][0] * 4, h = dims[k][1];
        t0 = usNow();
        for (int n = 0; n < 10; n++) {
            st.n = 0;
            gpuCopyCmd(&st, size, size / 2, wb, 0, wb, wb, h, 0xC);
            if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
                ok = 0;
                break;
            }
        }
        t1 = usNow();
        uint64 one = (t1 - t0) / 10, tens[3];
        static const uint32 bars[3] = {3, 2, 0};
        for (int v = 0; v < 3; v++) {
            gpuBarrier = bars[v];
            st.n = 0;
            for (int n = 0; n < 10; n++) {
                gpuCopyCmd(&st, size, size / 2, wb, 0, wb, wb, h, 0xC);
            }
            vsPut(&st, VCMD(CCMD_MEMORY_BARRIER, 0, 1));
            vsPut(&st, 1);
            t0 = usNow();
            ok = ok && submit(&st, &blob, 1, &fence) && check("WaitFence", IVividus->WaitFence(S, fence, 5000));
            t1 = usNow();
            tens[v] = t1 - t0;
        }
        gpuBarrier = 3;
        uint64 ten = tens[0];
        printf("  batch of 10, barrier after each: mapped+shader %lu us, shader only %lu us, none %lu us\n",
               (unsigned long)tens[0], (unsigned long)tens[1], (unsigned long)tens[2]);
        /* the emulated CPU, same copy, word loop unrolled like the board's */
        uint32 *dw = (uint32 *)(p + size / 2), *sw = (uint32 *)p, words = wb * h / 4;
        uint64 c0 = usNow();
        for (uint32 i = 0; i + 8 <= words; i += 8) {
            uint32 a = sw[i], b = sw[i + 1], c2 = sw[i + 2], d = sw[i + 3], e = sw[i + 4], f = sw[i + 5],
                   g = sw[i + 6], hh = sw[i + 7];
            dw[i] = a, dw[i + 1] = b, dw[i + 2] = c2, dw[i + 3] = d, dw[i + 4] = e, dw[i + 5] = f, dw[i + 6] = g,
            dw[i + 7] = hh;
        }
        uint64 cpu = usNow() - c0;
        printf("copy %lux%lux4: GPU %lu us with the wait, %lu us each in a batch of 10; CPU %lu us\n",
               (unsigned long)dims[k][0], (unsigned long)h, (unsigned long)one, (unsigned long)(ten / 10),
               (unsigned long)cpu);
    }
    if (ref) {
        IExec->FreeVec(ref);
    }
    if (p) {
        IVividus->UnmapBlob(S, blob);
    }
    IVividus->DestroyResource(S, blob);
    printf("%s\n", ok ? "PASSED" : "FAILED");
    return ok;
}

/* gpubind MB: the cost of one tiny dispatch with an MB-sized shader buffer bound (and rebound) */
static int tGpuBind(uint32 mb) {
    uint32 size = mb << 20, blob = 0, info = 0;
    if (!check("CreateBlobBuffer", IVividus->CreateBlobBuffer(S, CTX, size, (1 << 14) | (1 << 3), (1 << 1) | (1 << 2),
                                                                &blob))) {
        return 0;
    }
    uint8 *p = IVividus->MapBlob(S, blob, &info);
    static uint32 w[4096];
    struct VStream st = {w, 0, 4096};
    uint64 fence = 0;
    uint32 at = st.n;
    shader(&st, 1, SHADER_COMPUTE, csCopy);
    st.w[at + 4] = W(1024);
    for (int pass = 0; pass < 3; pass++) {
        uint64 t0 = usNow();
        int n = 0;
        for (; n < 50; n++) {
            if (pass > 0 || n == 0) { /* pass 0: bound once; pass 1: rebound per dispatch; pass 2: 64 KB window */
                vsPut(&st, VCMD(CCMD_SET_SHADER_BUFFERS, 0, 5));
                vsPut(&st, SHADER_COMPUTE);
                vsPut(&st, 0);
                vsPut(&st, 0);
                vsPut(&st, pass == 2 ? 65536 : size);
                vsPut(&st, blob);
            }
            gpuCopyCmd(&st, pass == 2 ? 65536 : size, 4096, 64, 0, 64, 64, 1, 0xC);
            if (!submit(&st, &blob, 1, &fence) || !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
                break;
            }
            st.n = 0;
        }
        printf("%lu MB buffer, %s: %lu us per tiny dispatch with the wait\n", (unsigned long)mb,
               pass == 0 ? "bound once" : pass == 1 ? "rebound each time" : "64 KB window", (unsigned long)((usNow() - t0) / 50));
    }
    (void)p;
    IVividus->UnmapBlob(S, blob);
    IVividus->DestroyResource(S, blob);
    return 1;
}

/* gpuswitch: tiny dispatches from one context, then alternating between two (vrend switches the
   host's GL context between them) */
static int tGpuSwitch(void) {
    uint32 size = 4u << 20, blob = 0, info = 0, ctx2 = 0;
    if (!check("CreateContext", IVividus->CreateContext(S, "second", &ctx2)) ||
        !check("CreateBlobBuffer", IVividus->CreateBlobBuffer(S, CTX, size, (1 << 14) | (1 << 3), (1 << 1) | (1 << 2),
                                                                &blob))) {
        return 0;
    }
    IVividus->MapBlob(S, blob, &info);
    static uint32 w[4096];
    struct VStream st = {w, 0, 4096};
    uint64 fence = 0;
    /* the same shader and buffer in both contexts (a blob is attached to the context that made it:
       the second gets its own small buffer) */
    struct VGPUResourceParams bp = {PIPE_BUFFER, FMT_R8_UNORM, 1 << 14, 65536, 1, 1, 1, 0, 0, 0, 65536};
    uint32 nb = 0;
    if (!check("CreateResource (second context)", IVividus->CreateResource(S, ctx2, &bp, &nb))) {
        return 0;
    }
    for (int c = 0; c < 2; c++) {
        st.n = 0;
        uint32 at = st.n;
        shader(&st, 1, SHADER_COMPUTE, csCopy);
        st.w[at + 4] = W(1024);
        vsPut(&st, VCMD(CCMD_SET_SHADER_BUFFERS, 0, 5));
        vsPut(&st, SHADER_COMPUTE);
        vsPut(&st, 0);
        vsPut(&st, 0);
        vsPut(&st, c ? 65536 : size);
        vsPut(&st, c ? nb : blob);
        uint32 h = c ? nb : blob;
        if (!check("Submit", IVividus->Submit(S, c ? ctx2 : CTX, st.w, st.n, &h, 1, &fence)) ||
            !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
            return 0;
        }
    }
    for (int mode = 0; mode < 2; mode++) {
        uint64 t0 = usNow();
        for (int n = 0; n < 60; n++) {
            int c = mode && (n & 1);
            st.n = 0;
            gpuCopyCmd(&st, c ? 65536 : size, 4096, 64, 0, 64, 64, 1, 0xC);
            uint32 h = c ? nb : blob;
            if (!check("Submit", IVividus->Submit(S, c ? ctx2 : CTX, st.w, st.n, &h, 1, &fence)) ||
                !check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
                return 0;
            }
        }
        printf("%s: %lu us per tiny dispatch with the wait\n", mode ? "alternating two contexts" : "one context",
               (unsigned long)((usNow() - t0) / 60));
    }
    IVividus->DestroyResource(S, nb);
    IVividus->UnmapBlob(S, blob);
    IVividus->DestroyResource(S, blob);
    IVividus->DestroyContext(S, ctx2);
    return 1;
}

/* ---- gpupresent: a GL frame (texture) written into a bitmap in the blob by a compute shader,
   compared with what TRANSFER_FROM_HOST gives. Constants: [0] d0 dp w h, [1] sx sy flipBase -,
   [2] rowStep rowStart lim flip. */
static const char *csPresent32 =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..2]\n"
    "DCL TEMP[0..5]\n"
    "IMM[0] UINT32 {64, 4, 0, 0}\n"
    "IMM[1] FLT32 {255.0, 0.5, 0.0, 0.0}\n"
    "IMM[2] UINT32 {8, 16, 24, 0}\n"
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "USLT TEMP[0].z, TEMP[0].xxxx, CONST[0][0].zzzz\n"
    "UIF TEMP[0].zzzz\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][2].xxxx, CONST[0][2].yyyy\n"
    "UADD TEMP[1].x, CONST[0][1].xxxx, TEMP[0].xxxx\n"
    "UADD TEMP[1].y, CONST[0][1].yyyy, TEMP[0].yyyy\n"
    "INEG TEMP[1].w, TEMP[0].yyyy\n"
    "UADD TEMP[1].z, CONST[0][1].zzzz, TEMP[1].wwww\n"
    "UCMP TEMP[1].y, CONST[0][2].wwww, TEMP[1].zzzz, TEMP[1].yyyy\n"
    "MOV TEMP[1].zw, IMM[0].wwww\n"
    "TXF TEMP[2], TEMP[1], SAMP[0], 2D\n"
    "MAD TEMP[2], TEMP[2], IMM[1].xxxx, IMM[1].yyyy\n"
    "F2U TEMP[3], TEMP[2]\n"
    "SHL TEMP[4].x, TEMP[3].xxxx, IMM[2].xxxx\n"
    "SHL TEMP[4].y, TEMP[3].yyyy, IMM[2].yyyy\n"
    "SHL TEMP[4].z, TEMP[3].zzzz, IMM[2].zzzz\n"
    "OR TEMP[4].x, TEMP[4].xxxx, TEMP[4].yyyy\n"
    "OR TEMP[4].x, TEMP[4].xxxx, TEMP[4].zzzz\n"
    "OR TEMP[4].x, TEMP[4].xxxx, TEMP[3].wwww\n"
    "UMAD TEMP[5].x, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "UMAD TEMP[5].x, TEMP[0].xxxx, IMM[0].yyyy, TEMP[5].xxxx\n"
    "STORE BUFFER[0].x, TEMP[5].xxxx, TEMP[4].xxxx\n"
    "ENDIF\n"
    "END\n";

/* R5G6B5PC: two pixels per word (low half first: little-endian 565), edges merged */
static const char *csPresent16 =
    "COMP\n"
    "PROPERTY CS_FIXED_BLOCK_WIDTH 64\n"
    "PROPERTY CS_FIXED_BLOCK_HEIGHT 1\n"
    "PROPERTY CS_FIXED_BLOCK_DEPTH 1\n"
    "DCL SV[0], THREAD_ID\n"
    "DCL SV[1], BLOCK_ID\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL BUFFER[0]\n"
    "DCL CONST[0][0..2]\n"
    "DCL TEMP[0..9]\n"
    "IMM[0] UINT32 {64, 4294967292, 4, 0}\n"
    "IMM[1] FLT32 {31.0, 63.0, 0.5, 0.0}\n"
    "IMM[2] UINT32 {11, 5, 16, 65535}\n"
    "IMM[3] INT32 {1, 0, 2, 0}\n"
    /* i = word, y = row, drow = row start, A = word address, e = drow + 2w */
    "UMAD TEMP[0].x, SV[1].xxxx, IMM[0].xxxx, SV[0].xxxx\n"
    "UMAD TEMP[0].y, SV[1].yyyy, CONST[0][2].xxxx, CONST[0][2].yyyy\n"
    "UMAD TEMP[0].z, TEMP[0].yyyy, CONST[0][0].yyyy, CONST[0][0].xxxx\n"
    "AND TEMP[0].w, TEMP[0].zzzz, IMM[0].yyyy\n"
    "UMAD TEMP[0].w, TEMP[0].xxxx, IMM[0].zzzz, TEMP[0].wwww\n"
    "UMAD TEMP[1].x, CONST[0][0].zzzz, IMM[3].zzzz, TEMP[0].zzzz\n"
    "USLT TEMP[1].y, TEMP[0].wwww, TEMP[1].xxxx\n"
    "UIF TEMP[1].yyyy\n"
    /* x0 = (A - drow) / 2 (signed), x1 = x0 + 1; valid when 0 <= x < w */
    "INEG TEMP[1].z, TEMP[0].zzzz\n"
    "UADD TEMP[1].z, TEMP[0].wwww, TEMP[1].zzzz\n"
    "ISHR TEMP[2].x, TEMP[1].zzzz, IMM[3].xxxx\n"
    "UADD TEMP[2].y, TEMP[2].xxxx, IMM[3].xxxx\n"
    "ISGE TEMP[3].x, TEMP[2].xxxx, IMM[3].yyyy\n"
    "ISLT TEMP[3].z, TEMP[2].xxxx, CONST[0][0].zzzz\n"
    "AND TEMP[3].x, TEMP[3].xxxx, TEMP[3].zzzz\n"
    "ISGE TEMP[3].y, TEMP[2].yyyy, IMM[3].yyyy\n"
    "ISLT TEMP[3].w, TEMP[2].yyyy, CONST[0][0].zzzz\n"
    "AND TEMP[3].y, TEMP[3].yyyy, TEMP[3].wwww\n"
    /* texel row: flip ? flipBase - y : sy + y */
    "UADD TEMP[4].y, CONST[0][1].yyyy, TEMP[0].yyyy\n"
    "INEG TEMP[4].w, TEMP[0].yyyy\n"
    "UADD TEMP[4].z, CONST[0][1].zzzz, TEMP[4].wwww\n"
    "UCMP TEMP[4].y, CONST[0][2].wwww, TEMP[4].zzzz, TEMP[4].yyyy\n"
    "MOV TEMP[4].zw, IMM[3].yyyy\n"
    /* the two pixels as 565 */
    "IMAX TEMP[2].x, TEMP[2].xxxx, IMM[3].yyyy\n"
    "UADD TEMP[4].x, CONST[0][1].xxxx, TEMP[2].xxxx\n"
    "TXF TEMP[5], TEMP[4], SAMP[0], 2D\n"
    "UADD TEMP[4].x, CONST[0][1].xxxx, TEMP[2].yyyy\n"
    "TXF TEMP[6], TEMP[4], SAMP[0], 2D\n"
    "MAD TEMP[5].xz, TEMP[5], IMM[1].xxxx, IMM[1].zzzz\n"
    "MAD TEMP[5].y, TEMP[5].yyyy, IMM[1].yyyy, IMM[1].zzzz\n"
    "MAD TEMP[6].xz, TEMP[6], IMM[1].xxxx, IMM[1].zzzz\n"
    "MAD TEMP[6].y, TEMP[6].yyyy, IMM[1].yyyy, IMM[1].zzzz\n"
    "F2U TEMP[5].xyz, TEMP[5]\n"
    "F2U TEMP[6].xyz, TEMP[6]\n"
    "SHL TEMP[7].x, TEMP[5].xxxx, IMM[2].xxxx\n"
    "SHL TEMP[7].y, TEMP[5].yyyy, IMM[2].yyyy\n"
    "OR TEMP[7].x, TEMP[7].xxxx, TEMP[7].yyyy\n"
    "OR TEMP[7].x, TEMP[7].xxxx, TEMP[5].zzzz\n"
    "SHL TEMP[7].z, TEMP[6].xxxx, IMM[2].xxxx\n"
    "SHL TEMP[7].w, TEMP[6].yyyy, IMM[2].yyyy\n"
    "OR TEMP[7].z, TEMP[7].zzzz, TEMP[7].wwww\n"
    "OR TEMP[7].z, TEMP[7].zzzz, TEMP[6].zzzz\n"
    /* the word: pixels where valid, the old halves elsewhere */
    "AND TEMP[8].x, TEMP[3].xxxx, TEMP[3].yyyy\n"
    "MOV TEMP[9].x, IMM[3].yyyy\n"
    "NOT TEMP[8].y, TEMP[8].xxxx\n"
    "UIF TEMP[8].yyyy\n"
    "LOAD TEMP[9].x, BUFFER[0], TEMP[0].wwww\n"
    "ENDIF\n"
    "AND TEMP[8].z, TEMP[9].xxxx, IMM[2].wwww\n"
    "UCMP TEMP[8].z, TEMP[3].xxxx, TEMP[7].xxxx, TEMP[8].zzzz\n"
    "USHR TEMP[8].w, TEMP[9].xxxx, IMM[2].zzzz\n"
    "UCMP TEMP[8].w, TEMP[3].yyyy, TEMP[7].zzzz, TEMP[8].wwww\n"
    "SHL TEMP[8].w, TEMP[8].wwww, IMM[2].zzzz\n"
    "OR TEMP[8].z, TEMP[8].zzzz, TEMP[8].wwww\n"
    "STORE BUFFER[0].x, TEMP[0].wwww, TEMP[8].zzzz\n"
    "ENDIF\n"
    "END\n";

static void presentCmd(struct VStream *st, uint32 d0, uint32 dp, uint32 w, uint32 h, uint32 sx, uint32 sy,
                       uint32 flip, uint32 texH, uint32 bpp, uint32 lim) {
    uint32 words = bpp == 4 ? w : (2 + 2 * w + 3) / 4;
    vsPut(st, VCMD(CCMD_SET_CONSTANT_BUFFER, 0, 2 + 12));
    vsPut(st, SHADER_COMPUTE);
    vsPut(st, 0);
    vsPut(st, d0);
    vsPut(st, dp);
    vsPut(st, w);
    vsPut(st, h);
    vsPut(st, sx);
    vsPut(st, sy);
    vsPut(st, texH - 1 - sy); /* flipped: texel row texH - 1 - sy - y */
    vsPut(st, 0);
    vsPut(st, 1);
    vsPut(st, 0);
    vsPut(st, lim);
    vsPut(st, flip ? ~0u : 0);
    vsPut(st, VCMD(CCMD_LAUNCH_GRID, 0, 8));
    vsPut(st, 64);
    vsPut(st, 1);
    vsPut(st, 1);
    vsPut(st, (words + 63) / 64);
    vsPut(st, h);
    vsPut(st, 1);
    vsPut(st, 0);
    vsPut(st, 0);
}

static int tGpuPresent(void) {
    uint32 size = 8u << 20, blob = 0, info = 0;
    if (!check("CreateBlobBuffer", IVividus->CreateBlobBuffer(S, CTX, size, (1 << 14) | (1 << 3), (1 << 1) | (1 << 2),
                                                                &blob))) {
        return 0;
    }
    uint8 *p = IVividus->MapBlob(S, blob, &info);
    static uint32 w[4096];
    struct VStream st = {w, 0, 4096};
    uint64 fence = 0;
    int ok = p != NULL;
    static const uint32 fmts[2] = {3 /* A8R8G8B8_UNORM */, 7 /* B5G6R5_UNORM */};
    const uint32 TW = 300, TH = 200;
    uint32 wrong = 0; /* bytes off where the kernel must match: rows flipped for a Y_0_TOP frame only */
    for (int f = 0; ok && f < 4; f++) { /* f & 1: format; f & 2: created with VIRGL_RESOURCE_Y_0_TOP */
        uint32 fmt = fmts[f & 1], bpp = (f & 1) == 0 ? 4 : 2;
        /* the "frame": a texture with its own backing, filled with a pattern and uploaded */
        struct VGPUResourceParams tp = {PIPE_TEXTURE_2D, fmt, BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, TW, TH, 1, 1, 0,
                                        0, (f & 2) ? 1u : 0u, TW * TH * bpp};
        uint32 tex = 0;
        if (!check("CreateResource (frame)", IVividus->CreateResource(S, CTX, &tp, &tex))) {
            ok = 0;
            break;
        }
        uint8 *tb = IVividus->MapResource(S, tex);
        for (uint32 i = 0; i < TW * TH * bpp; i++) {
            tb[i] = (uint8)(rnd() >> 8);
        }
        struct VGPUBox all = {0, 0, 0, TW, TH, 1};
        ok = check("TransferToHost", IVividus->TransferToHost(S, CTX, tex, &all, 0, TW * bpp, 0, 0)) &&
             check("Wait", IVividus->Wait(S, tex, 5000));
        /* a sub-box, as a window's frame: from (sx, sy), w x h */
        uint32 sx = 7, sy = 11, bw = 251, bh = 173;
        /* what the transfer gives: into the texture's own backing, pitch dp, at an odd pixel offset */
        uint32 dp = 1024 * bpp + 12, ox = 5, oy = 3;
        uint8 *ref = IExec->AllocVecTags(dp * (bh + oy + 2), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
        struct VGPUBox bx = {sx, sy, 0, bw, bh, 1};
        memset(tb, 0, TW * TH * bpp);
        ok = ok && check("TransferFromHost", IVividus->TransferFromHost(S, CTX, tex, &bx, 0, TW * bpp, 0, 0)) &&
             check("Wait", IVividus->Wait(S, tex, 5000));
        /* the transfer wrote the box's rows at pitch TW*bpp from offset 0: lay them out like a bitmap */
        for (uint32 y = 0; ok && y < bh; y++) {
            memcpy(ref + (oy + y) * dp + ox * bpp, tb + y * TW * bpp, bw * bpp);
        }
        uint32 view = 40 + f, samp = 50 + f, sh = 60 + f;
        for (int flip = 0; ok && flip < 2; flip++) {
            memset(p, 0, dp * (bh + oy + 2));
            st.n = 0;
            uint32 at = st.n;
            shader(&st, sh + flip * 10, SHADER_COMPUTE, (f & 1) == 0 ? csPresent32 : csPresent16);
            st.w[at + 4] = W(1024);
            vsPut(&st, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6));
            vsPut(&st, view + flip * 10);
            vsPut(&st, tex);
            vsPut(&st, fmt | (PIPE_TEXTURE_2D << 24));
            vsPut(&st, 0);
            vsPut(&st, 0);
            vsPut(&st, 0 | (1 << 3) | (2 << 6) | (3 << 9));
            vsPut(&st, VCMD(CCMD_SET_SAMPLER_VIEWS, 0, 3));
            vsPut(&st, SHADER_COMPUTE);
            vsPut(&st, 0);
            vsPut(&st, view + flip * 10);
            vsPut(&st, VCMD(CCMD_CREATE_OBJECT, OBJ_SAMPLER_STATE, 9));
            vsPut(&st, samp + flip * 10);
            vsPut(&st, 2 | (2 << 3) | (2 << 6) | (2 << 11));
            for (int i = 0; i < 7; i++) {
                vsPut(&st, 0);
            }
            vsPut(&st, VCMD(CCMD_BIND_SAMPLER_STATES, 0, 3));
            vsPut(&st, SHADER_COMPUTE);
            vsPut(&st, 0);
            vsPut(&st, samp + flip * 10);
            vsPut(&st, VCMD(CCMD_SET_SHADER_BUFFERS, 0, 5));
            vsPut(&st, SHADER_COMPUTE);
            vsPut(&st, 0);
            vsPut(&st, 0);
            vsPut(&st, size);
            vsPut(&st, blob);
            presentCmd(&st, oy * dp + ox * bpp, dp, bw, bh, sx, sy, flip, TH, bpp, size - 8);
            uint32 hs[2] = {blob, tex};
            ok = submit(&st, hs, 2, &fence) && check("WaitFence", IVividus->WaitFence(S, fence, 5000));
            uint32 bad = 0, firstBad = ~0u;
            for (uint32 i = 0; ok && i < dp * (bh + oy + 2); i++) {
                if (p[i] != ref[i]) {
                    bad++;
                    if (firstBad == ~0u) {
                        firstBad = i;
                    }
                }
            }
            printf("format %lu%s, %s: %lu bytes differ from the transfer", (unsigned long)fmt,
                   (f & 2) ? " Y_0_TOP" : "", flip ? "rows flipped" : "rows as they are", (unsigned long)bad);
            if (bad) {
                printf(" (first at row %lu byte %lu: got %02x want %02x)", (unsigned long)(firstBad / dp),
                       (unsigned long)(firstBad % dp), p[firstBad], ref[firstBad]);
            }
            printf("\n");
            if (flip == ((f & 2) ? 1 : 0)) {
                wrong += bad;
            }
        }
        IExec->FreeVec(ref);
        IVividus->DestroyResource(S, tex);
    }
    IVividus->UnmapBlob(S, blob);
    IVividus->DestroyResource(S, blob);
    ok = ok && wrong == 0;
    printf("%s\n", ok ? "PASS: the kernel writes what the transfer gives (flipped for Y_0_TOP frames only)" : "FAIL");
    return ok;
}

static int tBlob(uint32 mb) {
    if (VividusBase->lib_Version == 1 && VividusBase->lib_Revision < 9) {
        printf("FAIL: needs vividus.library 1.9\n");
        return 0;
    }
    uint32 size = mb << 20, words = size / 4, blob = 0, nb = 0, info = 0;
    if (!check("CreateBlobBuffer (QEMU needs blob=true,hostmem=)",
               IVividus->CreateBlobBuffer(S, CTX, size, BIND_VERTEX_BUFFER, (1 << 1) | (1 << 2), &blob))) {
        return 0;
    }
    volatile uint32 *p = IVividus->MapBlob(S, blob, &info);
    if (p == NULL) {
        printf("FAIL: MapBlob\n");
        IVividus->DestroyResource(S, blob);
        return 0;
    }
    printf("blob: %lu MB mapped at %p, host caching %lu (1 cached, 2 uncached, 3 write-combined)\n",
           (unsigned long)mb, (void *)p, (unsigned long)info);
    uint64 wus, rus, ws2, rs2;
    timeFill(p, words, 1, &wus);
    timeSum(p, words, &rus);
    uint32 *ram = IExec->AllocVecTags(size, AVT_Type, MEMF_SHARED, TAG_DONE);
    if (ram) {
        timeFill(ram, words, 1, &ws2);
        timeSum(ram, words, &rs2);
        IExec->FreeVec(ram);
        printf("CPU on the blob: write %lu MB/s, read %lu MB/s; on RAM: write %lu MB/s, read %lu MB/s\n",
               (unsigned long)(wus ? (uint64)size / wus : 0), (unsigned long)(rus ? (uint64)size / rus : 0),
               (unsigned long)(ws2 ? (uint64)size / ws2 : 0), (unsigned long)(rs2 ? (uint64)size / rs2 : 0));
    }
    int ok = 1;
    /* CPU -> GPU: the blob (pattern 1) copied by the GPU into a normal buffer, read back */
    nb = vbCreate(size);
    uint32 w[64];
    struct VStream st = {w, 0, 64};
    copyRegion(&st, nb, blob, size);
    uint32 hs[2] = {blob, nb};
    uint64 fence = 0;
    if (!nb || !submit(&st, hs, 2, &fence)) {
        ok = 0;
    } else {
        struct VGPUBox box = {0, 0, 0, size, 1, 1};
        if (check("TransferFromHost", IVividus->TransferFromHost(S, CTX, nb, &box, 0, 0, 0, 0)) &&
            check("Wait", IVividus->Wait(S, nb, 5000))) {
            uint32 bad = badWords(IVividus->MapResource(S, nb), words, 1);
            printf("CPU writes seen by the GPU: %s (%lu of %lu words differ)\n", bad ? "NO" : "yes",
                   (unsigned long)bad, (unsigned long)words);
            ok &= bad == 0;
        } else {
            ok = 0;
        }
    }
    /* GPU -> CPU: a normal buffer (pattern 2) copied by the GPU into the blob, read through the map */
    if (ok) {
        uint32 *nbp = IVividus->MapResource(S, nb);
        IVividus->Wait(S, nb, 5000);
        for (uint32 i = 0; i < words; i++) {
            nbp[i] = (i + 7) * 2654435761u;
        }
        struct VGPUBox box = {0, 0, 0, size, 1, 1};
        st.n = 0;
        copyRegion(&st, blob, nb, size);
        if (check("TransferToHost", IVividus->TransferToHost(S, CTX, nb, &box, 0, 0, 0, 0)) &&
            submit(&st, hs, 2, &fence) && check("WaitFence", IVividus->WaitFence(S, fence, 5000))) {
            uint32 bad = badWords(p, words, 7);
            printf("GPU writes seen by the CPU: %s (%lu of %lu words differ)\n", bad ? "NO" : "yes",
                   (unsigned long)bad, (unsigned long)words);
            ok &= bad == 0;
        } else {
            ok = 0;
        }
    }
    if (ok && size >= (4u << 20)) {
        ok &= blobTimings(blob, p, size);
    }
    check("UnmapBlob", IVividus->UnmapBlob(S, blob));
    IVividus->DestroyResource(S, blob);
    if (nb) {
        IVividus->DestroyResource(S, nb);
    }
    printf("%s\n", ok ? "PASSED" : "FAILED");
    return ok;
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "status";
    int arg = argc > 2 ? atoi(argv[2]) : 0;
    if (argc > 4) {
        profW = (uint32)atoi(argv[3]);
        profH = (uint32)atoi(argv[4]);
    }
    if (strcmp(cmd, "reopen") == 0) { /* D1: open/close library + session n times, memory must not drop */
        int n = arg > 0 ? arg : 100, ok = 1;
        for (int pass = 0; pass < 2 && ok; pass++) { /* pass 0 warms up (first start, caches) */
            uint32 before = IExec->AvailMem(MEMF_ANY);
            for (int i = 0; i < n && ok; i++) {
                struct Library *lb = IExec->OpenLibrary(VIVIDUS_NAME, VIVIDUS_VERSION);
                if (!lb) {
                    lb = IExec->OpenLibrary("PROGDIR:" VIVIDUS_NAME, VIVIDUS_VERSION);
                }
                struct VividusIFace *ifc = lb ? (struct VividusIFace *)IExec->GetInterface(lb, "main", 1, NULL) : NULL;
                struct VGPUSession *ss = NULL;
                uint32 c = 0;
                ok = ifc && ifc->OpenSession(&ss) == VGPU_OK && ifc->CreateContext(ss, "reopen", &c) == VGPU_OK;
                if (ifc) {
                    ifc->CloseSession(ss);
                    IExec->DropInterface((struct Interface *)ifc);
                }
                if (lb) {
                    IExec->CloseLibrary(lb);
                }
            }
            uint32 after = IExec->AvailMem(MEMF_ANY);
            if (pass == 1) {
                printf("%d open/session/context/close rounds: free memory %lu -> %lu (%ld bytes)\n", n,
                       (unsigned long)before, (unsigned long)after, (long)after - (long)before);
                ok = ok && (long)before - (long)after < 4096;
            }
        }
        printf("%s\n", ok ? "PASS: no leak over the rounds" : "FAIL");
        return ok ? 0 : 5;
    }
    if (strcmp(cmd, "expunge") == 0) { /* development: unload the library so the next open loads it again */
        IExec->Forbid();
        struct Library *lib =
            (struct Library *)IExec->FindName(&((struct ExecBase *)SysBase)->LibList, VIVIDUS_NAME);
        if (lib) {
            IExec->RemLibrary(lib);
        }
        lib = (struct Library *)IExec->FindName(&((struct ExecBase *)SysBase)->LibList, VIVIDUS_NAME);
        IExec->Permit();
        printf("%s\n", lib ? "still loaded (open?)" : "not loaded");
        return lib ? 5 : 0;
    }
    VividusBase = IExec->OpenLibrary(VIVIDUS_NAME, VIVIDUS_VERSION);
    if (VividusBase == NULL) { /* not in LIBS: try next to the program */
        VividusBase = IExec->OpenLibrary("PROGDIR:" VIVIDUS_NAME, VIVIDUS_VERSION);
    }
    if (VividusBase == NULL) {
        printf("FAIL: cannot open %s\n", VIVIDUS_NAME);
        return 20;
    }
    if ((IVividus = (struct VividusIFace *)IExec->GetInterface(VividusBase, "main", 1, NULL)) == NULL) {
        printf("FAIL: %s has no \"main\" interface version 1\n", VIVIDUS_NAME);
        IExec->CloseLibrary(VividusBase);
        return 20;
    }
    int ok = check("OpenSession", IVividus->OpenSession(&S)) &&
             check("CreateContext", IVividus->CreateContext(S, "vividustest", &CTX));
    if (ok) {
        if (strcmp(cmd, "status") == 0) {
            ok = tStatus();
        } else if (strcmp(cmd, "caps") == 0) {
            ok = tCaps();
        } else if (strcmp(cmd, "clear") == 0) {
            ok = tClear();
        } else if (strcmp(cmd, "tri") == 0) {
            ok = tTri();
        } else if (strcmp(cmd, "bad") == 0) {
            ok = tBad();
        } else if (strcmp(cmd, "stress") == 0) {
            ok = tStress(arg > 0 ? arg : 1000);
        } else if (strcmp(cmd, "tex") == 0) {
            ok = tTex(arg > 0 ? (uint32)arg : 1024);
        } else if (strcmp(cmd, "leak") == 0) {
            ok = tLeak();
        } else if (strcmp(cmd, "hold") == 0) {
            if (tHold()) {
                return 0; /* on purpose: no CloseSession, no CloseLibrary */
            }
            ok = 0;
        } else if (strcmp(cmd, "present") == 0) {
            ok = tPresent(arg > 0 ? arg : 300);
        } else if (strcmp(cmd, "presentasync") == 0) {
            asyncMode = 1;
            ok = needs13() && tPresent(arg > 0 ? arg : 300);
        } else if (strcmp(cmd, "asyncclose") == 0) {
            ok = tAsyncClose(arg > 0 ? arg : 30);
        } else if (strcmp(cmd, "blob") == 0) {
            ok = tBlob(argc > 2 ? atoi(argv[2]) : 4);
        } else if (strcmp(cmd, "offcheck") == 0) {
            ok = tOffCheck(arg);
        } else if (strcmp(cmd, "directcheck") == 0) {
            ok = tDirectCheck(arg);
        } else if (strcmp(cmd, "clutcheck") == 0) {
            ok = tClutCheck();
        } else if (strcmp(cmd, "gpupresent") == 0) {
            ok = tGpuPresent();
        } else if (strcmp(cmd, "gpuswitch") == 0) {
            ok = tGpuSwitch();
        } else if (strcmp(cmd, "gpubind") == 0) {
            ok = tGpuBind(arg > 0 ? arg : 32);
        } else if (strcmp(cmd, "gpucopy") == 0) {
            ok = tGpuCopy(arg > 0 ? arg : 500);
        } else if (strcmp(cmd, "presentprof") == 0) {
            ok = tPresentProf(arg > 0 ? arg : 100);
        } else {
            printf("usage: vividustest status|caps|clear|tri|bad|stress [n]|tex [size]|leak|hold|present [frames]|directcheck [16|32]|offcheck [16|32]|clutcheck|presentprof [n [w h]]|presentasync [frames]|asyncclose [n]|blob [MB]|gpucopy [n]|expunge\n");
            ok = 0;
        }
    }
    if (strcmp(cmd, "status") != 0) {
        tStatus();
    }
    IVividus->CloseSession(S);
    IExec->DropInterface((struct Interface *)IVividus);
    IExec->CloseLibrary(VividusBase);
    return ok ? 0 : 5;
}
